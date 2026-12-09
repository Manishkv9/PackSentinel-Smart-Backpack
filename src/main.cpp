// PackSentinel - Smart IoT Backpack (ESP32) - version without GPS
// Sensors: MPU6050 (I2C), reed switch (zip), water sensor (analog), RC522 RFID (SPI)
// Outputs: buzzer, LED. Phone interface: ESP32 WiFi hotspot -> http://192.168.4.1
//
// Anti-theft is ARM/DISARM based, so opening/moving the bag while YOU use it never beeps.
// Tap your RFID tag (or press the button) to arm/disarm.
// Water alert is independent and always active.

#include <Arduino.h>
#include <Wire.h>
#include <SPI.h>
#include <MFRC522.h>
#include <WiFi.h>
#include <WebServer.h>
#include <LittleFS.h>

// ---------------- Pins ----------------
const int PIN_REED      = 14;  // reed switch -> GND (INPUT_PULLUP)
const int PIN_BTN       = 4;   // push button -> GND (INPUT_PULLUP)
const int PIN_BUZZ      = 26;  // buzzer
const int PIN_LED       = 27;  // LED (with 220 ohm resistor)
const int PIN_WATER     = 34;  // water sensor analog out (ADC1)
const int PIN_WATER_PWR = 25;  // water sensor VCC (powered only when reading)
const int I2C_SDA       = 21;
const int I2C_SCL       = 22;
const int RFID_SS       = 5;
const int RFID_RST      = 13;
const int SPI_SCK       = 18;
const int SPI_MISO      = 19;
const int SPI_MOSI      = 23;

// MPU6050 I2C address: 0x68 (AD0 to GND / unconnected) or 0x69 (AD0 to 3V3)
// (the code also tries the other address automatically)
const uint8_t MPU_ADDR  = 0x68;

// ---------------- Tunables ----------------
const bool          AUTO_ARM         = true;    // arm automatically when bag is still
const unsigned long AUTO_ARM_MS      = 120000;  // 2 min of no movement -> arm
const unsigned long EXIT_DELAY_MS    = 5000;    // time to put the bag down after arming
const unsigned long ENTRY_DELAY_MS   = 10000;   // time to disarm after bag is touched
const unsigned long ALARM_MAX_MS     = 60000;   // siren length before re-arming
const float         MOVE_ACTIVE_G    = 0.20;    // movement = "bag is in use"
const float         TRIGGER_G        = 0.35;    // movement while armed = suspicious
const int           WATER_THRESHOLD  = 3500;    // your sensor: dry 4095, wet ~2300
const int           WATER_HYST       = 200;
const bool          WET_IS_HIGH      = false;   // your sensor reads LOWER when wet
const bool          CONFIRM_BEEP     = true;    // 1 chirp = armed, 2 chirps = disarmed
const bool          DEBUG_JERK       = false;   // true = print movement strength (for tuning)

// Your owner tag UID. Tap your tag once: the serial monitor prints
// "RFID_UNKNOWN,XXXXXXXX" -> copy those 4 bytes here, then re-upload.
byte OWNER_UID[4] = {0x00, 0x53, 0xB8, 0xE3};

// ---------------- Globals ----------------
enum State { DISARMED, ARMING, ARMED, ENTRY, ALARM };
const char* STATE_NAMES[] = {"DISARMED", "ARMING", "ARMED", "ENTRY_DELAY", "ALARM"};

State state = DISARMED;
unsigned long stateT = 0, lastActive = 0, wetT = 0;
bool bagOpen = false, wetAlert = false, mpuOK = false;
int waterRaw = 0, wetCount = 0;

WebServer server(80);
MFRC522 rfid(RFID_SS, RFID_RST);

// ---------------- Helpers ----------------
void logEvent(const char* type, const char* info = "") {
  char line[128];
  snprintf(line, sizeof(line), "%lu,%s,%s,%d,%s",
           millis() / 1000, type, info, waterRaw, STATE_NAMES[state]);
  Serial.println(line);

  File f = LittleFS.open("/events.csv", "a");
  if (f) {
    if (f.size() > 100000) { f.close(); LittleFS.remove("/events.csv"); return; }
    f.println(line);
    f.close();
  }
}

void chirp(int n) {
  for (int i = 0; i < n; i++) {
    digitalWrite(PIN_BUZZ, HIGH); delay(70);
    digitalWrite(PIN_BUZZ, LOW);  delay(90);
  }
}

void setState(State s) {
  if (s == state) return;
  state = s;
  stateT = millis();
  if (s == DISARMED) lastActive = millis();
  logEvent("STATE", STATE_NAMES[s]);
  if (CONFIRM_BEEP) {
    if (s == ARMED) chirp(1);
    else if (s == DISARMED) chirp(2);
  }
}

// ---------------- RFID ----------------
bool rfidTapped() {  // true when the OWNER tag is tapped
  static unsigned long lastPoll = 0, lastTap = 0;
  if (millis() - lastPoll < 100) return false;
  lastPoll = millis();
  if (!rfid.PICC_IsNewCardPresent() || !rfid.PICC_ReadCardSerial()) return false;

  bool ok = (rfid.uid.size >= 4 && memcmp(rfid.uid.uidByte, OWNER_UID, 4) == 0);
  char buf[24];
  snprintf(buf, sizeof(buf), "%02X%02X%02X%02X",
           rfid.uid.uidByte[0], rfid.uid.uidByte[1], rfid.uid.uidByte[2], rfid.uid.uidByte[3]);
  rfid.PICC_HaltA();

  if (!ok) { logEvent("RFID_UNKNOWN", buf); return false; }
  if (millis() - lastTap < 1500) return false;  // ignore double reads
  lastTap = millis();
  return true;
}

// ---------------- MPU6050 (raw I2C, no library) ----------------
uint8_t mpuAddr = MPU_ADDR;

void mpuInit(int tries = 5) {
  static bool begun = false;
  if (!begun) { Wire.begin(I2C_SDA, I2C_SCL); Wire.setClock(100000); begun = true; }
  uint8_t addrs[2] = {MPU_ADDR, (uint8_t)(MPU_ADDR == 0x68 ? 0x69 : 0x68)};
  for (int attempt = 0; attempt < tries && !mpuOK; attempt++) {
    for (int k = 0; k < 2 && !mpuOK; k++) {
      Wire.beginTransmission(addrs[k]);
      Wire.write(0x6B);  // PWR_MGMT_1
      Wire.write(0x00);  // wake up
      if (Wire.endTransmission() == 0) { mpuAddr = addrs[k]; mpuOK = true; }
    }
    if (!mpuOK) delay(100);
  }
}

bool mpuRead(float &ax, float &ay, float &az) {
  Wire.beginTransmission(mpuAddr);
  Wire.write(0x3B);  // ACCEL_XOUT_H
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom((int)mpuAddr, 6) != 6) return false;
  int16_t v[3];
  for (int i = 0; i < 3; i++) {
    int hi = Wire.read();
    int lo = Wire.read();
    v[i] = (int16_t)((hi << 8) | lo);
  }
  ax = v[0] / 16384.0f; ay = v[1] / 16384.0f; az = v[2] / 16384.0f;
  return true;
}

float readJerk() {  // change in acceleration since last sample (g)
  static float px = 0, py = 0, pz = 0;
  static bool first = true;
  float x, y, z;
  if (!mpuOK || !mpuRead(x, y, z)) return 0;
  float j = first ? 0 : (fabsf(x - px) + fabsf(y - py) + fabsf(z - pz));
  px = x; py = y; pz = z; first = false;
  return j;
}

// ---------------- Inputs ----------------
int pollButton() {  // 0 none, 1 short press, 2 long press (1.5 s)
  static bool down = false, longFired = false;
  static unsigned long t = 0;
  bool d = (digitalRead(PIN_BTN) == LOW);
  unsigned long now = millis();
  int ev = 0;
  if (d && !down) { down = true; t = now; longFired = false; }
  else if (d && down && !longFired && now - t >= 1500) { longFired = true; ev = 2; }
  else if (!d && down) { down = false; if (!longFired && now - t > 30) ev = 1; }
  return ev;
}

bool rawOpen = false;
unsigned long rawT = 0;
bool updateReed(unsigned long now) {  // true when debounced state changes
  bool r = (digitalRead(PIN_REED) == HIGH);  // HIGH = magnet away = zip open
  if (r != rawOpen) { rawOpen = r; rawT = now; }
  if (rawOpen != bagOpen && now - rawT >= 50) { bagOpen = rawOpen; return true; }
  return false;
}

int readWater() {
  digitalWrite(PIN_WATER_PWR, HIGH);
  delay(10);
  int v = analogRead(PIN_WATER);
  digitalWrite(PIN_WATER_PWR, LOW);
  return v;
}

// ---------------- Web interface ----------------
const char PAGE[] PROGMEM = R"rawliteral(
<!DOCTYPE html><html><head>
<meta charset=utf-8>
<meta name=viewport content="width=device-width,initial-scale=1">
<meta name=theme-color content="#0f172a">
<meta name=apple-mobile-web-app-capable content=yes>
<title>PackSentinel</title>
<style>
:root{--bg:#f4f6f8;--card:#fff;--tx:#14202b;--mut:#64748b;--bd:#e2e8f0}
@media(prefers-color-scheme:dark){:root{--bg:#0b1220;--card:#131c2e;--tx:#e6edf5;--mut:#8da0b8;--bd:#233049}}
*{box-sizing:border-box}
body{margin:0;font-family:system-ui,sans-serif;background:var(--bg);color:var(--tx)}
header{padding:14px 16px;font-size:18px;font-weight:700;max-width:520px;margin:auto}
main{padding:0 14px 90px;max-width:520px;margin:auto}
.card{background:var(--card);border:1px solid var(--bd);border-radius:14px;padding:14px;margin-bottom:12px}
#hero{text-align:center;color:#fff;border:0;transition:background .3s;padding:26px 14px}
#st{font-size:30px;font-weight:800;letter-spacing:.5px}
#sub{opacity:.9;font-size:14px;margin-top:6px}
.row{display:flex;justify-content:space-between;padding:9px 0;border-bottom:1px solid var(--bd)}
.row:last-child{border:0}
.btns{display:flex;gap:10px}
button{flex:1;padding:14px;font-size:16px;font-weight:700;border:0;border-radius:12px;color:#fff;cursor:pointer}
#bArm{background:#16a34a}#bDis{background:#dc2626}.sec{background:#2563eb}
.tabs{position:fixed;bottom:0;left:0;right:0;display:flex;background:var(--card);border-top:1px solid var(--bd)}
.tabs a{flex:1;text-align:center;padding:15px 0;color:var(--mut);font-weight:600;cursor:pointer}
.tabs a.on{color:#2563eb}
table{width:100%;border-collapse:collapse;font-size:13px}
td,th{padding:6px 4px;border-bottom:1px solid var(--bd);text-align:left}
.bar{height:10px;background:#2563eb;border-radius:5px}
.cr{display:flex;align-items:center;gap:8px;margin:6px 0;font-size:14px}
.cr span:first-child{width:130px}
label.chk{display:flex;gap:10px;padding:11px 0;border-bottom:1px solid var(--bd);font-size:16px}
.hide{display:none}a{color:#2563eb}
</style></head><body>
<header>PackSentinel</header>
<main>
<section id=t1>
  <div class=card id=hero><div id=st>...</div><div id=sub>connecting</div></div>
  <div class=card><div class=btns>
    <button id=bArm onclick="cmd('arm')">ARM</button>
    <button id=bDis onclick="cmd('disarm')">DISARM</button>
  </div></div>
  <div class=card>
    <div class=row><span>Zip</span><b id=zip>-</b></div>
    <div class=row><span>Water</span><b id=wat>-</b></div>
    <div class=row><span>Location</span><b id=gps>-</b></div>
  </div>
</section>
<section id=t2 class=hide>
  <div class=card><b>Checklist</b> <span id=cnt></span><div id=list></div>
  <br><button class=sec onclick="resetList()">Reset</button></div>
</section>
<section id=t3 class=hide>
  <div class=card><b>Event summary</b><div id=counts>Loading...</div></div>
  <div class=card><b>Latest events</b><div style="overflow-x:auto"><table id=tbl></table></div>
  <br><div class=btns><button class=sec onclick="loadLog()">Refresh</button>
  <button class=sec onclick="location.href='/log.csv'">Download CSV</button></div></div>
</section>
</main>
<nav class=tabs>
  <a id=k1 class=on onclick="tab(1)">Home</a>
  <a id=k2 onclick="tab(2)">Checklist</a>
  <a id=k3 onclick="tab(3)">History</a>
</nav>
<script>
const $=id=>document.getElementById(id);
const COL={DISARMED:'#475569',ARMING:'#d97706',ARMED:'#16a34a',ENTRY_DELAY:'#ea580c',ALARM:'#dc2626'};
const SUB={DISARMED:'You are using the bag. Alerts off.',ARMING:'Put the bag down...',ARMED:'Guarding your bag',ENTRY_DELAY:'Bag touched! Disarm now',ALARM:'THEFT ALARM!'};
let last='';

function tab(n){
  for(let i=1;i<=3;i++){$('t'+i).classList.toggle('hide',i!=n);$('k'+i).classList.toggle('on',i==n);}
  if(n==3)loadLog();
}

async function poll(){
  try{
    const s=await (await fetch('/status')).json();
    $('st').textContent=s.state.replace('_',' ');
    $('sub').textContent=SUB[s.state]||'';
    $('hero').style.background=COL[s.state]||'#475569';
    $('zip').textContent=s.open?'OPEN':'closed';
    $('wat').textContent=(s.wet?'WET':'dry')+' ('+s.water+')';
    if(s.lat==null){
      $('gps').textContent=(s.sats===undefined)?'not installed':'no fix ('+s.sats+' sats)';
    }else{
      $('gps').innerHTML='<a href="https://maps.google.com/?q='+s.lat+','+s.lng+'">'+s.lat+', '+s.lng+'</a>';
    }
    if((s.state=='ALARM'||s.state=='ENTRY_DELAY')&&last!=s.state&&navigator.vibrate)navigator.vibrate([300,150,300]);
    last=s.state;
  }catch(e){
    $('st').textContent='OFFLINE';
    $('sub').textContent='Connect your phone to the PackSentinel WiFi';
    $('hero').style.background='#475569';
  }
}
async function cmd(c){try{await fetch('/'+c);}catch(e){} poll();}

const items=["Laptop","Charger","ID card","Notebook","Water bottle","Keys"];
let saved={};
try{saved=JSON.parse(localStorage.getItem('chk')||'{}');}catch(e){}
function render(){
  $('list').innerHTML=items.map(function(i){
    return '<label class=chk><input type=checkbox '+(saved[i]?'checked':'')+' onchange="tog(\''+i+'\',this.checked)"> '+i+'</label>';
  }).join('');
  $('cnt').textContent='('+items.filter(function(i){return saved[i];}).length+'/'+items.length+')';
}
function tog(i,v){saved[i]=v;try{localStorage.setItem('chk',JSON.stringify(saved));}catch(e){}render();}
function resetList(){saved={};try{localStorage.setItem('chk','{}');}catch(e){}render();}

async function loadLog(){
  try{
    const t=await (await fetch('/log.csv')).text();
    const L=t.split('\n').map(function(x){return x.trim();}).filter(function(x){return x;});
    const H=L[0].split(',');
    const R=L.slice(1).map(function(l){
      const c=l.split(','),o={};
      H.forEach(function(h,i){o[h]=c[i];});
      return o;
    });
    const cnt={};
    R.forEach(function(r){
      if(r.event=='STATE'||r.event=='BOOT'||!r.event)return;
      cnt[r.event]=(cnt[r.event]||0)+1;
    });
    const keys=Object.keys(cnt);
    const mx=Math.max.apply(null,keys.map(function(k){return cnt[k];}).concat([1]));
    $('counts').innerHTML=keys.length?keys.map(function(k){
      return '<div class=cr><span>'+k+'</span><div class=bar style="width:'+(cnt[k]/mx*100)+'%"></div><b>'+cnt[k]+'</b></div>';
    }).join(''):'No events yet';
    const last25=R.slice(-25).reverse();
    $('tbl').innerHTML='<tr><th>Time</th><th>Event</th><th>Info</th><th>State</th></tr>'+last25.map(function(r){
      const u=parseInt(r.uptime_s)||0;
      return '<tr><td>'+Math.floor(u/60)+'m '+(u%60)+'s</td><td>'+(r.event||'')+'</td><td>'+(r.info||'')+'</td><td>'+(r.state||'')+'</td></tr>';
    }).join('');
  }catch(e){$('counts').textContent='Could not load log';}
}

render();poll();setInterval(poll,2000);
</script></body></html>
)rawliteral";

void handleStatus() {
  String s = "{\"state\":\"";
  s += STATE_NAMES[state];
  s += "\",\"water\":"; s += waterRaw;
  s += ",\"wet\":"; s += (wetAlert ? "true" : "false");
  s += ",\"open\":"; s += (bagOpen ? "true" : "false");
  s += "}";
  server.send(200, "application/json", s);
}

void handleLog() {
  File f = LittleFS.open("/events.csv", "r");
  if (!f) { server.send(404, "text/plain", "no log yet"); return; }
  server.streamFile(f, "text/csv");
  f.close();
}

// ---------------- Setup / Loop ----------------
void setup() {
  Serial.begin(115200);
  delay(300);
  pinMode(PIN_REED, INPUT_PULLUP);
  pinMode(PIN_BTN, INPUT_PULLUP);
  pinMode(PIN_BUZZ, OUTPUT);
  pinMode(PIN_LED, OUTPUT);
  pinMode(PIN_WATER_PWR, OUTPUT);
  digitalWrite(PIN_BUZZ, LOW);
  digitalWrite(PIN_LED, LOW);

  mpuInit();
  if (mpuOK) Serial.printf("MPU6050 OK at 0x%02X\n", mpuAddr);
  else Serial.println("MPU6050 NOT FOUND at boot - will keep retrying");

  SPI.begin(SPI_SCK, SPI_MISO, SPI_MOSI, RFID_SS);
  rfid.PCD_Init();
  byte ver = rfid.PCD_ReadRegister(MFRC522::VersionReg);
  Serial.printf("RC522 version: 0x%02X %s\n", ver,
                (ver == 0x00 || ver == 0xFF) ? "(NO RESPONSE - CHECK WIRING)" : "(responding)");

  if (LittleFS.begin(true) && !LittleFS.exists("/events.csv")) {
    File f = LittleFS.open("/events.csv", "w");
    if (f) { f.println("uptime_s,event,info,water_raw,state"); f.close(); }
  }

  rawOpen = bagOpen = (digitalRead(PIN_REED) == HIGH);

  WiFi.softAP("PackSentinel", "manish09");
  server.on("/", []() { server.send_P(200, "text/html", PAGE); });
  server.on("/status", handleStatus);
  server.on("/arm", []() { if (state == DISARMED) setState(ARMING); server.send(200, "text/plain", "ok"); });
  server.on("/disarm", []() { setState(DISARMED); server.send(200, "text/plain", "ok"); });
  server.on("/log.csv", handleLog);
  server.begin();

  lastActive = millis();
  logEvent("BOOT", "");
}

void loop() {
  unsigned long now = millis();

  server.handleClient();

  int btn = pollButton();
  if (rfidTapped()) btn = (state == ALARM) ? 2 : 1;   // owner tag acts like the button
  bool zipChanged = updateReed(now);

  static unsigned long lastMpu = 0, lastWater = 0, lastMpuTry = 0;

  // retry the MPU if it was missed at boot
  if (!mpuOK && now - lastMpuTry > 3000) {
    lastMpuTry = now;
    mpuInit(1);
    if (mpuOK) Serial.printf("MPU6050 recovered at 0x%02X\n", mpuAddr);
  }

  float jerk = 0;
  if (now - lastMpu >= 50) {
    lastMpu = now;
    jerk = readJerk();
    if (DEBUG_JERK && jerk > 0.15) Serial.printf("jerk=%.2f\n", jerk);
  }

  // ---- water alert: always active, independent of arming ----
  if (now - lastWater >= 1000) {
    lastWater = now;
    waterRaw = readWater();
    bool wetNow = WET_IS_HIGH ? (waterRaw > WATER_THRESHOLD) : (waterRaw < WATER_THRESHOLD);
    bool dryNow = WET_IS_HIGH ? (waterRaw < WATER_THRESHOLD - WATER_HYST)
                              : (waterRaw > WATER_THRESHOLD + WATER_HYST);
    if (wetNow) {
      if (wetCount < 100) wetCount++;
      if (wetCount >= 3 && !wetAlert) { wetAlert = true; wetT = now; logEvent("WATER", "wet"); }
    } else wetCount = 0;
    if (wetAlert && dryNow) { wetAlert = false; logEvent("WATER", "dry"); }
  }

  // ---- anti-theft state machine ----
  switch (state) {
    case DISARMED:  // owner is using the bag: zip + movement IGNORED (only logged)
      if (jerk > MOVE_ACTIVE_G) lastActive = now;
      if (zipChanged) { logEvent("ZIP", bagOpen ? "opened_by_owner" : "closed_by_owner"); lastActive = now; }
      if (btn == 1) setState(ARMING);
      else if (AUTO_ARM && now - lastActive > AUTO_ARM_MS) setState(ARMING);
      break;

    case ARMING:  // exit delay: put the bag down
      if (btn) setState(DISARMED);
      else if (now - stateT >= EXIT_DELAY_MS) setState(ARMED);
      break;

    case ARMED:
      if (btn) setState(DISARMED);
      else if (jerk > TRIGGER_G) { logEvent("MOVEMENT", "while_armed"); setState(ENTRY); }
      else if (zipChanged && bagOpen) { logEvent("ZIP_OPEN", "while_armed"); setState(ENTRY); }
      break;

    case ENTRY:  // grace period with soft chirps; tap tag / press button to disarm
      if (btn) setState(DISARMED);
      else if (now - stateT >= ENTRY_DELAY_MS) { logEvent("ALARM", "theft_suspected"); setState(ALARM); }
      break;

    case ALARM:  // tap tag or long-press (1.5 s) to disarm; auto re-arms after ALARM_MAX_MS
      if (btn == 2) setState(DISARMED);
      else if (now - stateT >= ALARM_MAX_MS) setState(ARMED);
      break;
  }

  // ---- outputs ----
  bool buzz = false, led = false;
  switch (state) {
    case DISARMED: break;
    case ARMING:   led = (now % 200) < 100; break;
    case ARMED:    led = (now % 2000) < 60; break;
    case ENTRY:    led = (now % 250) < 125; buzz = (now % 1000) < 80; break;
    case ALARM:    led = true; buzz = (now % 400) < 250; break;
  }
  if (wetAlert && state != ALARM && state != ENTRY) {
    led = true;
    if (now - wetT < 5000) buzz = (now % 500) < 250;
  }
  digitalWrite(PIN_BUZZ, buzz);
  digitalWrite(PIN_LED, led);
}