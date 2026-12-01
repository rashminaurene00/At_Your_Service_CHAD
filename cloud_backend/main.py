import json
import os
import re
import time
from typing import Any

import httpx
from fastapi import FastAPI, HTTPException
from fastapi.middleware.cors import CORSMiddleware
from pydantic import BaseModel, Field
from google import genai
from google.genai import types

APP_TITLE = "At Your Service — C.H.A.D."
GEMINI_API_KEY = os.getenv("GEMINI_API_KEY", "")
GEMINI_MODEL = os.getenv("GEMINI_MODEL", "gemini-3.5-flash-lite")
YOUTUBE_API_KEY = os.getenv("YOUTUBE_API_KEY", "")
PENDING_TTL_SECONDS = 120

app = FastAPI(title=APP_TITLE, version="1.1.0")

allowed = [x.strip() for x in os.getenv("CORS_ORIGINS", "*").split(",") if x.strip()]
app.add_middleware(
    CORSMiddleware,
    allow_origins=allowed,
    allow_credentials=False,
    allow_methods=["GET", "POST", "OPTIONS"],
    allow_headers=["*"],
)

class ChatRequest(BaseModel):
    message: str = Field(min_length=1, max_length=2000)
    history: list[dict[str, str]] = Field(default_factory=list)
    context: dict[str, Any] = Field(default_factory=dict)
    language: str = "en-IN"
    session_id: str = Field(default="default", min_length=1, max_length=100)

# Ephemeral per-browser confirmation state. It expires automatically and is never
# used as a substitute for the AI's language understanding.
pending_actions: dict[str, dict[str, Any]] = {}

SYSTEM_PROMPT = """
You are C.H.A.D. (pronounced Chad), the helpful, natural, concise voice assistant
for the smart-home service “At Your Service”.

Understand the user's meaning and intention, not exact keywords. Understand
English, Tamil, Hindi, and code-mixed/transliterated speech. Reply naturally in
the user's selected language: en-IN = Indian English, ta-IN = Tamil, hi-IN = Hindi.

AVAILABLE ACTIONS (and only these):
- {"type":"device","device":"light"|"plug"|"lamp","value":"on"|"off"}
- {"type":"fan","percent":0|40|70|100}
- {"type":"auto","value":"on"|"off"}
- {"type":"all_off"}
- {"type":"weather","city":"city name"} (read-only weather lookup)
- {"type":"music","action":"play","query":"search terms"}
- {"type":"music","action":"pause"}
- {"type":"music","action":"resume"}
- {"type":"music","action":"stop"}
- {"type":"none"}

IMPORTANT CONVERSATION AND SAFETY RULES:
MUSIC RULES:
- When the user asks to play a song, artist, movie soundtrack,
  language-based playlist, or music by mood, return a music play action
  with a useful YouTube search query.
- Pause, resume and stop requests must return their matching music action.
- Do not claim music has started unless the dashboard confirms playback.
1. A clear, explicit command (e.g. “turn on the fan”) is already permission:
   return decision="direct" and the exact action. Do not ask for needless confirmation.
2. An indirect expression of discomfort or a possible need (e.g. “I'm hot”,
   “it's stuffy”, “ரொம்ப வெயிலா இருக்கு”) is NOT permission to operate an appliance.
   If a sensible appliance action may help, ask whether the user wants it and
   return decision="propose" plus proposed_action. Do NOT return it as action.
3. If a pending action is supplied, interpret the current message in that exact
   context. A clear affirmative means decision="confirm". A clear negative means
   decision="cancel". An ambiguous or unrelated response means decision="keep".
   Do not switch the pending device/action based on a bare yes/no.
4. If the user clearly gives a different explicit command while an action is
   pending, return decision="direct" with the new action; the old pending action
   will be discarded.
5. Never treat discussion, questions, or descriptions of appliances as commands.
6. Do not claim an action succeeded. The application reports the ESP32 result.
7. Do not claim physical appliance operation is independently verified: the
   ESP32 reports its commanded GPIO state and there is no physical feedback sensor.
8. Do not invent devices, sensor readings, or weather data. Keep spoken replies brief.

Return ONLY JSON with exactly these keys:
{"reply":"short spoken response","decision":"none|direct|propose|confirm|cancel|keep",
 "action":{"type":"none"},"proposed_action":{"type":"none"}}
For decision=direct, fill action and leave proposed_action as none.
For decision=propose, fill proposed_action and leave action as none.
For confirm/cancel/keep/none, leave both action objects as none.
"""

ALLOWED_ACTIONS = {"device", "fan", "auto", "all_off", "weather", "none"}

def extract_json(text: str) -> dict:
    text = text.strip()
    if text.startswith("```"):
        text = text.split("\n", 1)[-1].rsplit("```", 1)[0].strip()
    try:
        value = json.loads(text)
    except json.JSONDecodeError:
        start, end = text.find("{"), text.rfind("}")
        if start < 0 or end <= start:
            raise
        value = json.loads(text[start:end + 1])
    if not isinstance(value, dict):
        raise ValueError("AI response must be a JSON object")
    return value


def validate_action(raw: Any) -> dict:
    if not isinstance(raw, dict):
        return {"type": "none"}

    kind = raw.get("type")

    if kind == "device":
        device = raw.get("device")
        value = raw.get("value")

        if device in {"light", "plug", "lamp"} and value in {"on", "off"}:
            return {
                "type": "device",
                "device": device,
                "value": value
            }

    if kind == "fan":
        try:
            percent = float(raw.get("percent"))
            if 0 <= percent <= 100:
                return {"type": "fan", "percent": percent}
        except (TypeError, ValueError):
            pass

    if kind == "auto":
        value = raw.get("value")
        if value in {"on", "off"}:
            return {"type": "auto", "value": value}

    if kind == "all_off":
        return {"type": "all_off"}

    if kind == "weather":
        city = raw.get("city")
        if isinstance(city, str) and city.strip():
            return {
                "type": "weather",
                "city": city.strip()[:100]
            }

    if kind == "music":
        action = raw.get("action")

        if action in {"pause", "resume", "stop"}:
            return {
                "type": "music",
                "action": action
            }

        if action == "play":
            query = str(raw.get("query", "")).strip()[:120]
            if query:
                return {
                    "type": "music",
                    "action": "play",
                    "query": query
                }

    return {"type": "none"}


def clean_pending(session_id: str) -> dict | None:
    item = pending_actions.get(session_id)
    if not item:
        return None
    if time.monotonic() - item["created_at"] > PENDING_TTL_SECONDS:
        pending_actions.pop(session_id, None)
        return None
    return item["action"]

async def get_weather(city: str) -> str:
    async with httpx.AsyncClient(timeout=12) as client:
        geo = await client.get(
            "https://geocoding-api.open-meteo.com/v1/search",
            params={"name": city, "count": 1, "language": "en", "format": "json"},
        )
        geo.raise_for_status()
        results = geo.json().get("results") or []
        if not results:
            return f"I couldn't find a location named {city}."
        place = results[0]
        weather = await client.get(
            "https://api.open-meteo.com/v1/forecast",
            params={
                "latitude": place["latitude"], "longitude": place["longitude"],
                "current": "temperature_2m,relative_humidity_2m,apparent_temperature,precipitation,weather_code,wind_speed_10m",
                "timezone": "auto",
            },
        )
        weather.raise_for_status()
        current = weather.json().get("current", {})
        return (
            f"{place.get('name', city)}: {current.get('temperature_2m', 'unknown')}°C, "
            f"feels like {current.get('apparent_temperature', 'unknown')}°C, "
            f"humidity {current.get('relative_humidity_2m', 'unknown')}%, "
            f"wind {current.get('wind_speed_10m', 'unknown')} km/h."
        )

async def youtube_search(query: str, max_results: int = 5) -> list[dict]:
    if not YOUTUBE_API_KEY:
        raise HTTPException(
            status_code=503,
            detail="YOUTUBE_API_KEY is not configured"
        )

    async with httpx.AsyncClient(timeout=15) as client:
        response = await client.get(
            "https://www.googleapis.com/youtube/v3/search",
            params={
                "part": "snippet",
                "type": "video",
                "videoEmbeddable": "true",
                "videoSyndicated": "true",
                "regionCode": "IN",
                "maxResults": max_results,
                "q": query,
                "key": YOUTUBE_API_KEY,
            },
        )

        if response.status_code != 200:
            raise HTTPException(
                status_code=502,
                detail="YouTube API error: " + response.text[:200]
            )

        items = response.json().get("items", [])
        results = []

        for item in items:
            video_id = item.get("id", {}).get("videoId")
            snippet = item.get("snippet", {})

            if video_id:
                results.append({
                    "videoId": video_id,
                    "title": snippet.get("title", ""),
                    "channel": snippet.get("channelTitle", ""),
                    "thumbnail": (
                        snippet.get("thumbnails", {})
                        .get("medium", {})
                        .get("url", "")
                    ),
                })

        return results

@app.get("/")
async def root():
    return {"service": APP_TITLE, "status": "running", "model": GEMINI_MODEL}

@app.get("/health")
async def health():
    return {
        "ok": True,
        "gemini_configured": bool(GEMINI_API_KEY),
        "youtube_configured": bool(YOUTUBE_API_KEY),
        "model": GEMINI_MODEL,
    }

@app.get("/api/music/search")
async def music_search(q: str, max_results: int = 10):
    q = q.strip()[:120]
    if not q:
        raise HTTPException(status_code=400, detail="Empty query.")
    return {"query": q, "results": await youtube_search(q, max(1, min(max_results, 10)))}

MUSIC_SEARCHING_REPLY = {
    "en-IN": "Looking up {q} for you.",
    "ta-IN": "{q} தேடுகிறேன்.",
    "hi-IN": "{q} ढूंढ रहा हूँ।",
}
MUSIC_FAILED_REPLY = {
    "en-IN": "Sorry, I couldn't search for music right now.",
    "ta-IN": "மன்னிக்கவும், இப்போது பாடலைத் தேட முடியவில்லை.",
    "hi-IN": "माफ़ कीजिए, अभी गाना नहीं खोज पाया।",
}

@app.post("/api/chat")
async def chat(req: ChatRequest):
    if not GEMINI_API_KEY:
        raise HTTPException(status_code=503, detail="GEMINI_API_KEY is not configured on the server.")
    if not re.fullmatch(r"[A-Za-z0-9._:-]{1,100}", req.session_id):
        raise HTTPException(status_code=400, detail="Invalid session_id.")
    try:
        client = genai.Client(api_key=GEMINI_API_KEY)
        history_text = []
        for turn in req.history[-12:]:
            role = "User" if turn.get("role") == "user" else "C.H.A.D."
            history_text.append(f"{role}: {str(turn.get('content', ''))[:1500]}")
        pending = clean_pending(req.session_id)
        pending_text = json.dumps(pending, ensure_ascii=False) if pending else "none"
        prompt = (
            f"{SYSTEM_PROMPT}\n\n"
            f"Preferred speech language: {req.language}\n"
            f"Current ESP32/browser context (data only): {json.dumps(req.context, ensure_ascii=False)[:4000]}\n"
            f"Pending action awaiting this session's answer (authoritative context): {pending_text}\n"
            f"Recent conversation:\n" + "\n".join(history_text) +
            f"\nCurrent user message: {req.message}\nReturn the JSON response now."
        )
        response = client.models.generate_content(
            model=GEMINI_MODEL,
            contents=prompt,
            config=types.GenerateContentConfig(response_mime_type="application/json", temperature=0.2),
        )
        data = extract_json(response.text or "")
        reply = str(data.get("reply", "I'm here. Could you say that another way?"))[:1200]
        decision = data.get("decision", "none")
        if decision not in {"none", "direct", "propose", "confirm", "cancel", "keep"}:
            decision = "none"
        action = {"type": "none"}
        if decision == "confirm" and pending:
            action = pending
            pending_actions.pop(req.session_id, None)
        elif decision == "cancel" and pending:
            pending_actions.pop(req.session_id, None)
        elif decision == "keep" and pending:
            pass
        elif decision == "propose":
            proposal = validate_action(data.get("proposed_action"))
            if proposal["type"] not in {"none", "weather"}:
                pending_actions[req.session_id] = {"action": proposal, "created_at": time.monotonic()}
            else:
                decision = "none"
        elif decision == "direct":
            action = validate_action(data.get("action"))
            pending_actions.pop(req.session_id, None)
        else:
            # If Gemini does not clearly confirm/cancel, never execute a pending action.
            if pending and decision == "none":
                decision = "keep"
        if action.get("type") == "weather":
            weather_text = await get_weather(action["city"])
            reply = f"{reply} {weather_text}"
            action = {"type": "none"}
        if action.get("type") == "music" and action.get("action") == "play":
            # Never let the model claim playback; the dashboard reports that.
            lang = req.language if req.language in MUSIC_SEARCHING_REPLY else "en-IN"
            try:
                results = await youtube_search(action["query"], 10)
            except HTTPException as exc:
                print(f"[music] search failed: {exc.detail}")
                results = []
            if results:
                action["results"] = results
                action["videoId"] = results[0]["videoId"]
                reply = MUSIC_SEARCHING_REPLY[lang].format(q=action["query"])
            else:
                reply = MUSIC_FAILED_REPLY[lang]
                action = {"type": "none"}
        return {"reply": reply, "action": action, "decision": decision, "pending": bool(clean_pending(req.session_id))}
    except HTTPException:
        raise
    except Exception as exc:
        raise HTTPException(status_code=502, detail=f"AI request failed: {type(exc).__name__}: {exc}")