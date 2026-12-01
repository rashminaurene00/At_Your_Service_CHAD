/*
  An Intelligent Edge-Cloud Architecture for Voice-Based Smart Home Automation
  ---------------------------------------------------------------------------
  Edge node firmware  |  ESP32 DevKit V1
  Bare IRFZ44N low-side switch, PWM  -  Off / Low / Med / High

  ==================================================================
  WIRING
  ==================================================================
  Rails
    ESP32 5V   -> red rail
    ESP32 GND  -> blue rail
    ESP32 3V3  -> row Z (an ordinary row)

  Fan stage - bare IRFZ44N in a TO-220 package
    Label facing you, metal tab at the back, legs pointing down:
      left = GATE,  middle = DRAIN,  right = SOURCE
      (the tab is connected to the drain - keep it clear of everything)

    GATE   -> 220 ohm -> GPIO 26       series resistor for the pin
    GATE   -> 10k     -> blue rail     pull-down, holds it off at boot
    DRAIN  -> fan negative
    SOURCE -> blue rail
    fan positive     -> adaptor +
    adaptor negative -> blue rail      (shared ground is essential)
    1N4007 across the fan terminals, striped end to fan +

  Plain low-side switching: GPIO high = fan on, low = fan off.
  No inversion, no pull-up to 5 V, nothing out of specification.

  Indicator LEDs
    GPIO 23 -> 220 ohm -> LED 1 anode   ("light")
    GPIO 19 -> 220 ohm -> LED 2 anode   ("plug")
    GPIO 18 -> 220 ohm -> LED 3 anode   ("night lamp")
    all three cathodes -> blue rail

  BME280  (I2C)
    VCC -> 3V3 (row Z)      SDA -> GPIO 21
    GND -> blue rail        SCL -> GPIO 22

  ==================================================================
  ABOUT THE GATE DRIVE
  ==================================================================
  The IRFZ44N is not strictly a logic-level part - its datasheet
  figures assume 10 V on the gate - but its on-resistance is roughly
  ten times lower than an IRF520's, so at 3.3 V it usually drives a
  small fan with only a small drop.

  If the fan runs weakly, or the MOSFET body feels warm after a minute
  at full speed, the gate drive is falling short. The fix is an
  IRLZ44N (the L is the logic-level version), which is a drop-in
  replacement needing no change to this code.

  ==================================================================
  IMPORTANT - SERIAL MONITOR SETTING
  ==================================================================
  Set the line-ending dropdown in the Arduino Serial Monitor to
  "New Line". With "No line ending" the commands below are never
  received, because the firmware waits for a newline character.
  The web dashboard is unaffected either way.

  SERIAL COMMANDS
    f0 f40 f70 f100   fan speed percent
    r0 .. r255        raw duty, for finding the stall point
    l1 l0 p1 p0 m1 m0 LEDs (light / plug / lamp)
    a1 a0             auto mode
    s                 print state as JSON
*/

#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <Wire.h>
#include <Adafruit_Sensor.h>
#include <Adafruit_BME280.h>

// ------------------------------------------------------------------
//  SETTINGS
// ------------------------------------------------------------------
const char* WIFI_SSID = "GUESSWHO'SBACK";
const char* WIFI_PASS = "waaazzzuuuppp";
const char* HOSTNAME  = "smarthome";

#define PIN_LIGHT   23
#define PIN_PLUG    19
#define PIN_LAMP    18
#define PIN_FAN     26        // change to 25 if your wire is still there
#define I2C_SDA     21
#define I2C_SCL     22

// Fan PWM
const int FAN_FREQ    = 1000;   // Hz. Reliable with a 220 ohm gate
                                // resistor. Raise toward 20000 to put the
                                // switching above hearing, but only if the
                                // MOSFET stays cool at that frequency.
const int FAN_RES     = 8;      // 8-bit, duty 0..255
const int FAN_CH      = 0;
const int FAN_MIN_PCT = 40;     // below this a DC fan stalls and buzzes
const int FAN_KICK_MS = 500;    // full-duty shove to start from rest

// Auto-mode thresholds, degrees C
float T_OFF = 28.0;             // below this the fan is off
float T_LOW = 30.0;             // above this -> 70 %
float T_MED = 32.0;             // above this -> 100 %
const float T_HYST = 0.5;       // keeps it from hunting at a boundary

// ------------------------------------------------------------------
//  STATE
// ------------------------------------------------------------------
WebServer       server(80);
Adafruit_BME280 bme;

bool  sensorOK   = false;
bool  stLight    = false;
bool  stPlug     = false;
bool  stLamp     = false;
int   fanPct     = 0;
int   fanDutyRaw = 0;
bool  autoMode   = false;
int   autoLevel  = 0;

float tempC = 0, humid = 0, press = 0;
String lastCmd = "none";

unsigned long tSensor = 0;
unsigned long tAuto   = 0;

// ------------------------------------------------------------------
//  FAN  -  plain PWM straight into the MOSFET gate
// ------------------------------------------------------------------
void fanWriteRaw(int duty) {          // duty is the FAN duty, 0..255
  fanDutyRaw = constrain(duty, 0, 255);
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  ledcWrite(PIN_FAN, fanDutyRaw);
#else
  ledcWrite(FAN_CH, fanDutyRaw);
#endif
}

void fanInit() {
  // Drive the gate low first, so the fan stays off during start-up.
  pinMode(PIN_FAN, OUTPUT);
  digitalWrite(PIN_FAN, LOW);
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  ledcAttach(PIN_FAN, FAN_FREQ, FAN_RES);
#else
  ledcSetup(FAN_CH, FAN_FREQ, FAN_RES);
  ledcAttachPin(PIN_FAN, FAN_CH);
#endif
  fanWriteRaw(0);
}

void setFan(int pct) {
  pct = constrain(pct, 0, 100);

  bool fromRest = (fanPct == 0 && pct > 0);
  if (pct > 0 && pct < FAN_MIN_PCT) pct = FAN_MIN_PCT;

  if (fromRest) {
    fanWriteRaw(255);                    // kick
    delay(FAN_KICK_MS);
  }

  fanPct = pct;
  fanWriteRaw(map(pct, 0, 100, 0, 255));
  Serial.printf("[fan] %d%% -> raw %d\n", fanPct, fanDutyRaw);
}

// ------------------------------------------------------------------
//  AUTO MODE  -  closed loop, runs entirely on the edge
// ------------------------------------------------------------------
void updateAuto() {
  if (!autoMode || !sensorOK) return;

  float t    = tempC;
  int   prev = autoLevel;

  if (autoLevel == 0) {
    if (t > T_OFF) autoLevel = 1;
  } else if (autoLevel == 1) {
    if (t < T_OFF - T_HYST)  autoLevel = 0;
    else if (t > T_LOW)      autoLevel = 2;
  } else if (autoLevel == 2) {
    if (t < T_LOW - T_HYST)  autoLevel = 1;
    else if (t > T_MED)      autoLevel = 3;
  } else {
    if (t < T_MED - T_HYST)  autoLevel = 2;
  }

  if (autoLevel != prev) {
    const int pctFor[4] = { 0, FAN_MIN_PCT, 70, 100 };
    Serial.printf("[auto] %.1f C -> level %d\n", t, autoLevel);
    setFan(pctFor[autoLevel]);
  }
}

// ------------------------------------------------------------------
//  SENSOR
// ------------------------------------------------------------------
void readSensor() {
  if (!sensorOK) return;
  tempC = bme.readTemperature();
  humid = bme.readHumidity();
  press = bme.readPressure() / 100.0F;
}

// ------------------------------------------------------------------
//  WEB UI
// ------------------------------------------------------------------
const char PAGE[] PROGMEM = R"HTML(<!DOCTYPE html>
<html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>At Your Service — C.H.A.D.</title>
<style>
 body{font-family:system-ui,sans-serif;margin:0;padding:18px;background:#101318;color:#e8eaed}
 h1{font-size:20px;margin:0 0 4px}.sub{color:#9aa0a6;font-size:13px;margin-bottom:18px}
 .card{background:#1b1f26;border-radius:10px;padding:14px;margin-bottom:14px}
 .row{display:flex;gap:10px;flex-wrap:wrap}.read{flex:1;min-width:88px;text-align:center}
 .read b{display:block;font-size:22px}.read span{font-size:11px;color:#9aa0a6;text-transform:uppercase}
 button,select,input{font:inherit}button{flex:1;min-width:84px;padding:12px;border:0;border-radius:8px;background:#2a2f38;color:#e8eaed;font-size:14px;cursor:pointer}
 button.on{background:#1f6f43}button:active{opacity:.7}button:disabled{opacity:.5}
 #mic{width:100%;padding:18px;font-size:16px;background:#2f4f8f;margin-bottom:8px}#mic.rec{background:#8f2f3f}
 #heard{font-size:13px;color:#c2c7ce;min-height:18px;margin-bottom:8px;overflow-wrap:anywhere}
 .lat{font-size:12px;color:#9aa0a6;text-align:right}.dbg{font-size:11px;color:#9aa0a6;margin-top:8px;font-family:monospace}
 h2{font-size:13px;color:#9aa0a6;margin:0 0 10px;text-transform:uppercase}
 input[type=range]{width:100%;margin-top:12px}select{padding:10px;border-radius:8px;background:#2a2f38;color:#e8eaed;border:1px solid #444;min-width:150px}
</style></head><body>
<h1>At Your Service</h1><div class="sub">C.H.A.D. — your multilingual smart-home assistant</div>
<div class="card">
  <h2>Talk to C.H.A.D.</h2>
  <div class="row" style="margin-bottom:10px"><select id="language" aria-label="Speech language"><option value="en-IN">English (India)</option><option value="ta-IN">தமிழ் (Tamil)</option><option value="hi-IN">हिन्दी (Hindi)</option></select></div>
  <button id="mic">🎙 Hold to speak</button><div id="heard"></div>
  <div class="dbg" id="voiceStatus">Push-to-talk is active. Always-listening will be added later when the speaker/microphone modules are ready.</div>
</div>
<div class="card"><h2>Readings</h2><div class="row">
 <div class="read"><b id="t">--</b><span>&deg;C</span></div><div class="read"><b id="h">--</b><span>% RH</span></div><div class="read"><b id="p">--</b><span>hPa</span></div>
</div></div>
<div class="card"><h2>Fan &mdash; <span id="fv">0</span>%</h2><div class="row">
 <button onclick="fan(0)">Off</button><button onclick="fan(40)">Low</button><button onclick="fan(70)">Med</button><button onclick="fan(100)">High</button>
</div><input type="range" min="0" max="100" value="0" id="sl" onchange="fan(this.value)"><div class="dbg">duty <span id="rv">0</span>/255</div></div>
<div class="card"><h2>Appliances</h2><div class="row">
 <button id="bLight" onclick="tog('light')">Light</button><button id="bPlug" onclick="tog('plug')">Plug</button><button id="bLamp" onclick="tog('lamp')">Lamp</button>
</div></div>
<div class="card"><h2>Edge automation</h2><div class="row">
 <button id="bAuto" onclick="aut()">Auto mode</button><button onclick="go('/api/alloff')">All off</button>
</div><div class="dbg">off below <span id="t0">--</span> &deg;C &middot; steps at <span id="t1">--</span> and <span id="t2">--</span> &deg;C<br>sensed, decided and driven on the ESP32 — no cloud needed</div></div>
<div class="lat">edge round trip: <span id="lat">--</span> ms</div>
<script>
// ONE-TIME SETUP: after deploying the cloud backend, replace this URL with its HTTPS URL.
// For local testing on the same computer as the browser, use http://localhost:8011
const CLOUD_API_BASE = "https://YOUR-AT-YOUR-SERVICE-BACKEND-URL";
let st={};
const history=[];
// Stable browser session ID lets the cloud backend keep a pending confirmation
// separate for each browser without changing ESP32 firmware control endpoints.
const CHAD_SESSION_ID=(()=>{try{let v=localStorage.getItem('chad_session_id');if(!v){v=(crypto.randomUUID?crypto.randomUUID():('chad-'+Date.now()+'-'+Math.random().toString(16).slice(2)));localStorage.setItem('chad_session_id',v);}return v;}catch(e){return 'chad-browser-session';}})();
async function go(ep){
 const t0=performance.now();const r=await fetch(ep);if(!r.ok)throw new Error('ESP32 request failed: '+r.status);
 document.getElementById('lat').textContent=Math.round(performance.now()-t0);st=await r.json();paint();return st;
}
function paint(){
 document.getElementById('t').textContent=st.temp!==undefined?Number(st.temp).toFixed(1):'--';
 document.getElementById('h').textContent=st.hum!==undefined?Number(st.hum).toFixed(0):'--';
 document.getElementById('p').textContent=st.pres!==undefined?Number(st.pres).toFixed(0):'--';
 document.getElementById('fv').textContent=st.fan??0;document.getElementById('rv').textContent=st.raw??0;document.getElementById('sl').value=st.fan??0;
 document.getElementById('t0').textContent=st.t0!==undefined?Number(st.t0).toFixed(1):'--';
 document.getElementById('t1').textContent=st.t1!==undefined?Number(st.t1).toFixed(1):'--';document.getElementById('t2').textContent=st.t2!==undefined?Number(st.t2).toFixed(1):'--';
 set('bLight',st.light);set('bPlug',st.plug);set('bLamp',st.lamp);set('bAuto',st.auto);
}
function set(id,on){document.getElementById(id).className=on?'on':'';}
function tog(d){go('/api/set?dev='+d+'&val='+(st[d]?0:1)).catch(showError);}
function fan(v){go('/api/fan?duty='+v).catch(showError);}
function aut(){go('/api/auto?val='+(st.auto?0:1)).catch(showError);}
function showError(e){document.getElementById('voiceStatus').textContent=e.message||String(e);}
function speak(text){
 if(!('speechSynthesis' in window))return;
 window.speechSynthesis.cancel();const u=new SpeechSynthesisUtterance(text);u.lang=document.getElementById('language').value;
 const voices=window.speechSynthesis.getVoices();const prefix=u.lang.toLowerCase().split('-')[0];const match=voices.find(v=>v.lang.toLowerCase().startsWith(prefix));if(match)u.voice=match;
 window.speechSynthesis.speak(u);
}
async function executeAction(a){
 if(!a||!a.type||a.type==='none'||a.type==='weather')return;
 let ep=null;
 if(a.type==='device'&&['light','plug','lamp'].includes(a.device)&&['on','off'].includes(a.value))ep='/api/set?dev='+encodeURIComponent(a.device)+'&val='+(a.value==='on'?1:0);
 else if(a.type==='fan'&&[0,40,70,100].includes(Number(a.percent)))ep='/api/fan?duty='+Number(a.percent);
 else if(a.type==='auto'&&['on','off'].includes(a.value))ep='/api/auto?val='+(a.value==='on'?1:0);
 else if(a.type==='all_off')ep='/api/alloff';
 if(ep){await go(ep);return 'ESP32 accepted the command. The dashboard state has been refreshed.';}
 return 'I did not send that device command because its format was not recognised.';
}
async function sendToCHAD(transcript){
 const heard=document.getElementById('heard'),status=document.getElementById('voiceStatus');heard.textContent='You: '+transcript;
 const base=CLOUD_API_BASE.replace(/\/+$/,'');
 if(base.includes('YOUR-AT-YOUR-SERVICE')){status.textContent='Cloud backend URL is not configured yet. Set CLOUD_API_BASE in the firmware after deployment.';return;}
 status.textContent='C.H.A.D. is thinking...';
 try{
  const recent=history.slice(-12);
  const res=await fetch(base+'/api/chat',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({message:transcript,history:recent,context:st,language:document.getElementById('language').value,session_id:CHAD_SESSION_ID})});
  if(!res.ok)throw new Error('Cloud backend returned '+res.status+': '+(await res.text()).slice(0,250));
  const data=await res.json();const reply=data.reply||'Sorry, I could not form a response.';
  const result=await executeAction(data.action);
  history.push({role:'user',content:transcript},{role:'assistant',content:reply});if(history.length>24)history.splice(0,history.length-24);
  heard.textContent='You: '+transcript+'\nC.H.A.D.: '+reply;speak(reply);
  if(data.decision==='propose')status.textContent='Waiting for your confirmation (expires after 2 minutes).';
  else if(data.decision==='cancel')status.textContent='Okay, I cancelled that suggestion.';
  else status.textContent=result||'Ready.';
 }catch(e){status.textContent='Connection issue: '+(e.message||e);}
}
const mic=document.getElementById('mic'),heard=document.getElementById('heard'),SR=window.SpeechRecognition||window.webkitSpeechRecognition;
if(!SR){mic.textContent='Voice recognition unavailable';mic.disabled=true;heard.textContent='Use a supported browser with microphone permission. The manual controls still work.';}
else{
 const rec=new SR();rec.interimResults=false;rec.maxAlternatives=1;
 mic.onclick=()=>{try{rec.lang=document.getElementById('language').value;mic.className='rec';mic.textContent='Listening...';rec.start();}catch(e){showError(e);}};
 rec.onresult=e=>sendToCHAD(e.results[0][0].transcript);
 rec.onerror=e=>{document.getElementById('voiceStatus').textContent='Microphone error: '+e.error+'. Check browser microphone permission and secure-context requirements.';};
 rec.onend=()=>{mic.className='';mic.textContent='🎙 Hold to speak';};
}
go('/api/state').catch(showError);setInterval(()=>go('/api/state').catch(()=>{}),3000);
</script></body></html>)HTML";


// ------------------------------------------------------------------
//  REST API
// ------------------------------------------------------------------
String stateJson() {
  String j = "{";
  j += "\"temp\":"   + String(tempC, 2) + ",";
  j += "\"hum\":"    + String(humid, 2) + ",";
  j += "\"pres\":"   + String(press, 2) + ",";
  j += "\"fan\":"    + String(fanPct) + ",";
  j += "\"raw\":"    + String(fanDutyRaw) + ",";
  j += "\"light\":"  + String(stLight ? 1 : 0) + ",";
  j += "\"plug\":"   + String(stPlug  ? 1 : 0) + ",";
  j += "\"lamp\":"   + String(stLamp  ? 1 : 0) + ",";
  j += "\"auto\":"   + String(autoMode ? 1 : 0) + ",";
  j += "\"t0\":"     + String(T_OFF, 1) + ",";
  j += "\"t1\":"     + String(T_LOW, 1) + ",";
  j += "\"t2\":"     + String(T_MED, 1) + ",";
  j += "\"sensor\":" + String(sensorOK ? 1 : 0) + ",";
  j += "\"last\":\"" + lastCmd + "\"";
  j += "}";
  return j;
}

void sendState() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.send(200, "application/json", stateJson());
}

void handleRoot()  { server.send_P(200, "text/html", PAGE); }
void handleState() { sendState(); }

void handleSet() {
  String dev = server.arg("dev");
  bool  val  = server.arg("val") == "1";

  if      (dev == "light") { stLight = val; digitalWrite(PIN_LIGHT, val); }
  else if (dev == "plug")  { stPlug  = val; digitalWrite(PIN_PLUG,  val); }
  else if (dev == "lamp")  { stLamp  = val; digitalWrite(PIN_LAMP,  val); }
  else { server.send(400, "application/json", "{\"error\":\"bad device\"}"); return; }

  lastCmd = dev + (val ? " on" : " off");
  Serial.printf("[cmd] %s\n", lastCmd.c_str());
  sendState();
}

void handleFan() {
  int duty = server.arg("duty").toInt();
  autoMode = false;
  Serial.printf("[cmd] fan %d%%\n", duty);
  setFan(duty);
  lastCmd = "fan " + String(fanPct) + "%";
  sendState();
}

void handleAuto() {
  autoMode  = (server.arg("val") == "1");
  autoLevel = 0;
  if (!autoMode) setFan(0);
  lastCmd = autoMode ? "auto on" : "auto off";
  Serial.printf("[cmd] %s\n", lastCmd.c_str());
  sendState();
}

void handleAllOff() {
  stLight = stPlug = stLamp = false;
  digitalWrite(PIN_LIGHT, LOW);
  digitalWrite(PIN_PLUG,  LOW);
  digitalWrite(PIN_LAMP,  LOW);
  autoMode  = false;
  autoLevel = 0;
  setFan(0);
  lastCmd = "all off";
  Serial.println("[cmd] all off");
  sendState();
}

void handlePing() {                  // bare endpoint for latency tests
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.send(200, "text/plain", "ok");
}

// ------------------------------------------------------------------
//  SERIAL COMMANDS
//  Accepts CR, LF or either - so the Serial Monitor's line-ending
//  setting cannot silently swallow a command.
// ------------------------------------------------------------------
String serBuf = "";
unsigned long lastSerChar = 0;

void runSerialCmd(String s) {
  s.trim();
  if (s.length() == 0) return;

  char c = s.charAt(0);
  int  v = s.substring(1).toInt();

  switch (c) {
    case 'f': autoMode = false; setFan(v); break;
    case 'r': autoMode = false; fanWriteRaw(v);
              fanPct = map(fanDutyRaw, 0, 255, 0, 100);
              Serial.printf("[ser] raw %d\n", fanDutyRaw); break;
    case 'l': stLight = v; digitalWrite(PIN_LIGHT, v); break;
    case 'p': stPlug  = v; digitalWrite(PIN_PLUG,  v); break;
    case 'm': stLamp  = v; digitalWrite(PIN_LAMP,  v); break;
    case 'a': autoMode = v; autoLevel = 0; if (!v) setFan(0); break;
    case 's': Serial.println(stateJson()); break;
    default:  Serial.println("? f0 f40 f70 f100 | r0..r255 | l1 p1 m1 | a1 | s");
  }
}

void handleSerial() {
  while (Serial.available()) {
    char ch = Serial.read();
    lastSerChar = millis();
    if (ch == '\n' || ch == '\r') {
      if (serBuf.length()) { runSerialCmd(serBuf); serBuf = ""; }
    } else {
      serBuf += ch;
      if (serBuf.length() > 16) serBuf = "";      // guard
    }
  }
  // If the monitor sends no line ending at all, a complete short command
  // still runs once nothing more has arrived for a moment.
  if (serBuf.length() && millis() - lastSerChar > 120) {
    runSerialCmd(serBuf);
    serBuf = "";
  }
}

// ------------------------------------------------------------------
//  SETUP
// ------------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println("\n== At Your Service — C.H.A.D. ==");
  Serial.println("fan: bare IRFZ44N low-side switch, plain PWM");
  Serial.printf("fan pin: GPIO %d  (HIGH = on)\n", PIN_FAN);

  fanInit();                       // gate low, fan off
  fanPct = 0;

  pinMode(PIN_LIGHT, OUTPUT); digitalWrite(PIN_LIGHT, LOW);
  pinMode(PIN_PLUG,  OUTPUT); digitalWrite(PIN_PLUG,  LOW);
  pinMode(PIN_LAMP,  OUTPUT); digitalWrite(PIN_LAMP,  LOW);

  // --- BME280 ---
  Wire.begin(I2C_SDA, I2C_SCL);
  if (bme.begin(0x76) || bme.begin(0x77)) {
    sensorOK = true;
    Serial.println("BME280 ok");
  } else {
    Serial.println("BME280 NOT FOUND - check SDA 21 / SCL 22 and 3V3");
  }
  readSensor();

  // --- Wi-Fi ---
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.print("Wi-Fi");
  unsigned long t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 20000) {
    delay(400); Serial.print(".");
  }
  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {
    Serial.print(">>> open this in your browser:  http://");
    Serial.println(WiFi.localIP());
    if (MDNS.begin(HOSTNAME)) {
      Serial.printf("    (also http://%s.local on iOS / Windows / macOS;\n"
                    "     Android usually cannot resolve .local - use the IP)\n",
                    HOSTNAME);
    }
  } else {
    Serial.println("No Wi-Fi. Local rules still run; web UI unavailable.");
    Serial.println("Note: ESP32 is 2.4 GHz only.");
  }

  // --- routes ---
  server.on("/",           handleRoot);
  server.on("/api/state",  handleState);
  server.on("/api/set",    handleSet);
  server.on("/api/fan",    handleFan);
  server.on("/api/auto",   handleAuto);
  server.on("/api/alloff", handleAllOff);
  server.on("/api/ping",   handlePing);
  server.begin();

  Serial.println("Server up.");
  Serial.println("Serial: f0 f40 f70 f100 | r0..r255 | l1 l0 p1 p0 m1 m0 | "
                 "a1 a0 | s");
}

// ------------------------------------------------------------------
//  LOOP
// ------------------------------------------------------------------
void loop() {
  server.handleClient();
  handleSerial();

  if (millis() - tSensor > 2000) {
    tSensor = millis();
    readSensor();
  }

  if (millis() - tAuto > 2000) {
    tAuto = millis();
    updateAuto();                  // closed loop, independent of network
  }
}