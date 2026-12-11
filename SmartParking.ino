#include <WiFi.h>
#include <WebServer.h>
#include <Preferences.h>
#include <time.h>
#include <math.h>

// ---------------- إعدادات الشبكة (AP Mode على 192.168.4.1) ----------------
const char* AP_SSID = "SmartParking-Setup";
const char* AP_PASS = "12345678";

WebServer server(80);
Preferences prefs;

// ---------------- تعريف البنز (Pins) ----------------
#define TRIG_PIN   5
#define ECHO_PIN   18

#define GREEN_LED  25
#define YELLOW_LED 33
#define RED_LED    32
#define BUZZER_PIN 23

// ---------------- إعدادات الحساس والركنة ----------------
const float OCCUPIED_THRESHOLD_CM = 15.0;
const float MOVE_DELTA_CM = 0.8;
const int MAX_HISTORY = 15;

struct ParkingRecord {
  String entryTime;
  String exitTime;
  String duration;
};

ParkingRecord historyList[MAX_HISTORY];
int historyCount = 0;

bool isOccupied = false;
bool hasInitialReading = false;
float currentDistance = 0.0;
float lastReportedDistance = 0.0;

unsigned long parkingStartMillis = 0;
unsigned long emptyStartMillis = 0;
unsigned long lastExitMillis = 0;

time_t entryEpoch = 0;
time_t exitEpoch = 0;
time_t emptyStartEpoch = 0;

String currentEntryStr = "--";
String currentExitStr = "--";
String currentDurationStr = "00:00:00";
String currentEmptyDurationStr = "00:00:00";

// ---------------- دوال مساعدة للوقت ----------------
String formatTimeFromEpoch(time_t t) {
  if (t <= 1700000000) return "--";
  struct tm timeinfo;
  localtime_r(&t, &timeinfo);
  char buf[20];
  strftime(buf, sizeof(buf), "%I:%M:%S %p", &timeinfo);
  return String(buf);
}

String formatDurationSeconds(long totalSec) {
  if (totalSec < 0) totalSec = 0;
  int hrs = totalSec / 3600;
  int mins = (totalSec % 3600) / 60;
  int secs = totalSec % 60;
  char buf[16];
  snprintf(buf, sizeof(buf), "%02d:%02d:%02d", hrs, mins, secs);
  return String(buf);
}

void reconcileTimesIfClockSynced(time_t now) {
  if (now <= 1700000000) return;

  unsigned long nowMs = millis();

  if (isOccupied && (currentEntryStr == "Active" || entryEpoch <= 1700000000)) {
    long elapsedSec = (parkingStartMillis > 0 && nowMs >= parkingStartMillis)
                        ? (long)((nowMs - parkingStartMillis) / 1000)
                        : 0;
    entryEpoch = now - elapsedSec;
    currentEntryStr = formatTimeFromEpoch(entryEpoch);
  }

  if (!isOccupied && historyCount > 0 &&
      (historyList[0].exitTime == "Exited" || historyList[0].entryTime == "Active")) {
    long exitAgoSec = (lastExitMillis > 0 && nowMs >= lastExitMillis)
                        ? (long)((nowMs - lastExitMillis) / 1000)
                        : 0;
    long durSec = (parkingStartMillis > 0 && lastExitMillis >= parkingStartMillis)
                    ? (long)((lastExitMillis - parkingStartMillis) / 1000)
                    : 0;

    time_t computedExit = now - exitAgoSec;
    time_t computedEntry = computedExit - durSec;

    if (historyList[0].exitTime == "Exited") {
      historyList[0].exitTime = formatTimeFromEpoch(computedExit);
      currentExitStr = historyList[0].exitTime;
    }
    if (historyList[0].entryTime == "Active") {
      historyList[0].entryTime = formatTimeFromEpoch(computedEntry);
      currentEntryStr = historyList[0].entryTime;
    }
  }
}

String escapeJson(const String& s) {
  String out = s;
  out.replace("\\", "\\\\");
  out.replace("\"", "\\\"");
  return out;
}

// ---------------- حفظ واسترجاع السجل من الذاكرة الدائمة ----------------
void saveHistoryToFlash() {
  prefs.begin("parking_db", false);
  prefs.putInt("count", historyCount);
  for (int i = 0; i < historyCount; i++) {
    String prefix = "r" + String(i) + "_";
    prefs.putString((prefix + "in").c_str(), historyList[i].entryTime);
    prefs.putString((prefix + "out").c_str(), historyList[i].exitTime);
    prefs.putString((prefix + "dur").c_str(), historyList[i].duration);
  }
  prefs.end();
}

void loadHistoryFromFlash() {
  prefs.begin("parking_db", true);
  historyCount = prefs.getInt("count", 0);
  if (historyCount < 0) historyCount = 0;
  if (historyCount > MAX_HISTORY) historyCount = MAX_HISTORY;

  for (int i = 0; i < historyCount; i++) {
    String prefix = "r" + String(i) + "_";
    historyList[i].entryTime = prefs.getString((prefix + "in").c_str(), "--");
    historyList[i].exitTime  = prefs.getString((prefix + "out").c_str(), "--");
    historyList[i].duration  = prefs.getString((prefix + "dur").c_str(), "00:00:00");
  }
  prefs.end();
}

void addHistoryRecord(const String& entryT, const String& exitT, const String& dur) {
  int newCount = (historyCount < MAX_HISTORY) ? (historyCount + 1) : MAX_HISTORY;
  for (int i = newCount - 1; i > 0; i--) {
    historyList[i] = historyList[i - 1];
  }
  historyList[0] = {entryT, exitT, dur};
  historyCount = newCount;
  saveHistoryToFlash();
}

// ---------------- قراءة مسافة HC-SR04 ----------------
float readDistanceCM() {
  digitalWrite(TRIG_PIN, LOW);
  delayMicroseconds(2);
  digitalWrite(TRIG_PIN, HIGH);
  delayMicroseconds(10);
  digitalWrite(TRIG_PIN, LOW);

  long durationUs = pulseIn(ECHO_PIN, HIGH, 30000);
  if (durationUs == 0) {
    return -1.0;
  }
  float d = (durationUs * 0.0343f) / 2.0f;
  if (d < 2.0f || d > 400.0f) {
    return -1.0;
  }
  return d;
}

// ---------------- تحديث حالة الركنة والمدد ----------------
void updateParkingLogic() {
  float rawD = readDistanceCM();

  if (rawD >= 0) {
    if (!hasInitialReading) {
      hasInitialReading = true;
      currentDistance = rawD;
      lastReportedDistance = rawD;
      emptyStartMillis = millis();
      time_t now = time(nullptr);
      if (now > 1700000000) emptyStartEpoch = now;
    } else {
      currentDistance = rawD;
      if (fabs(currentDistance - lastReportedDistance) >= MOVE_DELTA_CM) {
        lastReportedDistance = currentDistance;
      }
    }
  }

  if (!hasInitialReading) {
    return;
  }

  bool detectedNow = (currentDistance <= OCCUPIED_THRESHOLD_CM);
  unsigned long nowMs = millis();
  time_t now = time(nullptr);

  reconcileTimesIfClockSynced(now);

  if (detectedNow && !isOccupied) {
    isOccupied = true;
    parkingStartMillis = nowMs;

    if (emptyStartMillis > 0) {
      currentEmptyDurationStr = formatDurationSeconds((nowMs - emptyStartMillis) / 1000);
    }

    if (now > 1700000000) {
      entryEpoch = now;
      currentEntryStr = formatTimeFromEpoch(now);
    } else {
      currentEntryStr = "Active";
    }
    currentExitStr = "--";
    currentDurationStr = "00:00:00";

    digitalWrite(BUZZER_PIN, HIGH);
    delay(120);
    digitalWrite(BUZZER_PIN, LOW);
  }
  else if (!detectedNow && isOccupied) {
    isOccupied = false;
    emptyStartMillis = nowMs;
    lastExitMillis = nowMs;

    long durSec = (parkingStartMillis > 0) ? ((nowMs - parkingStartMillis) / 1000) : 0;
    currentDurationStr = formatDurationSeconds(durSec);

    if (now > 1700000000) {
      exitEpoch = now;
      currentExitStr = formatTimeFromEpoch(now);
      if (currentEntryStr == "Active" || entryEpoch <= 1700000000) {
        entryEpoch = exitEpoch - durSec;
        currentEntryStr = formatTimeFromEpoch(entryEpoch);
      }
    } else {
      currentExitStr = "Exited";
    }

    addHistoryRecord(currentEntryStr, currentExitStr, currentDurationStr);
    digitalWrite(BUZZER_PIN, LOW);
  }

  if (isOccupied) {
    long durSec = (parkingStartMillis > 0) ? ((nowMs - parkingStartMillis) / 1000) : 0;
    currentDurationStr = formatDurationSeconds(durSec);

    digitalWrite(GREEN_LED, LOW);
    digitalWrite(YELLOW_LED, LOW);
    digitalWrite(RED_LED, HIGH);
    digitalWrite(BUZZER_PIN, (currentDistance < 7.0f) ? HIGH : LOW);
  } else {
    long emptySec = (emptyStartMillis > 0) ? ((nowMs - emptyStartMillis) / 1000) : 0;
    currentEmptyDurationStr = formatDurationSeconds(emptySec);

    digitalWrite(GREEN_LED, HIGH);
    digitalWrite(YELLOW_LED, (currentDistance < 35.0f) ? HIGH : LOW);
    digitalWrite(RED_LED, LOW);
    digitalWrite(BUZZER_PIN, LOW);
  }
}

// ---------------- ملفات الويب (وردي وأبيض) ----------------
const char INDEX_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="en">
<head>
    <meta charset="UTF-8">
    <meta name="viewport" content="width=device-width, initial-scale=1.0">
    <title>Track Your Parking</title>
    <link rel="stylesheet" href="style.css">
</head>
<body>
<header class="header">
    <div class="logo">PARK<span>SMART</span></div>
    <div class="connection">
        <span class="dot" id="connectionDot"></span>
        <span id="connectionStatus">Connecting...</span>
    </div>
</header>
<main class="container">
    <section class="welcome">
        <p class="subtitle">SMART PARKING SYSTEM</p>
        <h1>Track Your Parking</h1>
        <p>Live real-time parking monitoring dashboard</p>
    </section>
    <section class="status-card">
        <p class="card-label">CURRENT PARKING STATUS</p>
        <div id="parkingStatus" class="status available">AVAILABLE</div>
        <p id="statusDescription">Parking space is currently free</p>
    </section>
    <section class="dashboard">
        <div class="card">
            <div class="card-icon">📏</div>
            <p>Distance</p>
            <h2 id="distance">0.0 cm</h2>
            <small>Centimeters (Live)</small>
        </div>
        <div class="card">
            <div class="card-icon">🚗</div>
            <p>Parking Duration</p>
            <h2 id="duration">00:00:00</h2>
            <small>HH : MM : SS</small>
        </div>
        <div class="card">
            <div class="card-icon">⏳</div>
            <p>Empty Duration</p>
            <h2 id="emptyDuration">00:00:00</h2>
            <small>HH : MM : SS</small>
        </div>
        <div class="card">
            <div class="card-icon">🟢</div>
            <p>Entry Time</p>
            <h3 id="entryTime">--</h3>
        </div>
        <div class="card">
            <div class="card-icon">🔴</div>
            <p>Exit Time</p>
            <h3 id="exitTime">--</h3>
        </div>
    </section>
    <section class="history-section">
        <div class="section-heading">
            <div>
                <p class="subtitle">PARKING RECORDS</p>
                <h2>Parking History</h2>
            </div>
            <button id="refreshButton">Refresh</button>
        </div>
        <div id="historyList">
            <p class="empty">No parking records available yet.</p>
        </div>
    </section>
    <footer>
        <p>Track Your Parking © 2026</p>
        <p>ESP32 Smart Parking Monitoring System</p>
    </footer>
</main>
<script src="script.js"></script>
</body>
</html>
)rawliteral";

const char STYLE_CSS[] PROGMEM = R"rawliteral(
* { margin: 0; padding: 0; box-sizing: border-box; }
body { font-family: 'Segoe UI', Tahoma, Geneva, Verdana, sans-serif; background: #fff7fa; color: #2c1622; min-height: 100vh; }
.header { padding: 20px 7%; display: flex; justify-content: space-between; align-items: center; background: #fff; border-bottom: 1px solid #f6d5e3; box-shadow: 0 4px 18px rgba(219,39,119,.06); }
.logo { font-size: 23px; font-weight: 800; letter-spacing: 1px; color: #2c1622; }
.logo span { color: #db2777; }
.connection { display: flex; align-items: center; gap: 9px; font-size: 13px; font-weight: 600; background: #fff0f6; padding: 7px 14px; border-radius: 999px; border: 1px solid #fbcfe8; }
.dot { width: 10px; height: 10px; border-radius: 50%; background: #9ca3af; }
.dot.connected { background: #16a34a; }
.dot.disconnected { background: #e11d48; }
.container { width: 90%; max-width: 1100px; margin: 40px auto; }
.welcome { margin-bottom: 28px; }
.subtitle { color: #db2777; font-size: 12px; font-weight: 700; letter-spacing: 2px; margin-bottom: 10px; }
.welcome h1 { font-size: clamp(28px,5vw,40px); margin-bottom: 10px; color: #24101b; }
.welcome > p:last-child { color: #7c5268; }
.status-card { background: linear-gradient(135deg,#fff 0%,#ffe4ef 100%); border: 1.5px solid #f9a8d4; border-radius: 20px; padding: 30px; text-align: center; margin-bottom: 26px; box-shadow: 0 10px 28px rgba(219,39,119,.08); }
.card-label { font-size: 12px; font-weight: 700; color: #be185d; letter-spacing: 2px; }
.status { font-size: 32px; font-weight: 800; margin: 18px 0; }
.available { color: #0d9488; }
.occupied { color: #db2777; }
#statusDescription { color: #6b4558; font-size: 15px; }
.dashboard { display: grid; grid-template-columns: repeat(3,1fr); gap: 18px; margin-bottom: 34px; }
.card { background: #fff; border: 1px solid #f5d0e1; border-radius: 16px; padding: 24px; box-shadow: 0 6px 20px rgba(219,39,119,.05); }
.card-icon { font-size: 26px; margin-bottom: 12px; }
.card p { color: #7c5268; font-size: 14px; font-weight: 600; margin-bottom: 10px; }
.card h2 { font-size: 25px; color: #be185d; overflow-wrap: anywhere; }
.card h3 { font-size: 17px; color: #2c1622; overflow-wrap: anywhere; }
.card small { display: block; color: #9d7589; margin-top: 8px; }
.history-section { background: #fff; border: 1px solid #f5d0e1; padding: 26px; border-radius: 18px; box-shadow: 0 6px 20px rgba(219,39,119,.05); }
.section-heading { display: flex; justify-content: space-between; align-items: center; gap: 12px; margin-bottom: 22px; }
.section-heading h2 { font-size: 24px; color: #24101b; }
button { background: #ec4899; border: none; padding: 11px 22px; border-radius: 10px; color: #fff; cursor: pointer; font-weight: 700; transition: background .2s ease; }
button:hover { background: #db2777; }
.history-item { background: #fff5f9; border: 1px solid #fbcfe8; border-radius: 13px; padding: 18px; margin-bottom: 12px; }
.history-item h4 { color: #be185d; margin-bottom: 10px; font-size: 16px; }
.history-item p { color: #4a2b3b; margin: 6px 0; font-size: 14px; overflow-wrap: anywhere; }
.empty { color: #8c6478; padding: 14px 0; }
footer { text-align: center; color: #9a7387; padding: 32px 0; font-size: 12px; line-height: 2; }
@media (max-width:900px) { .dashboard { grid-template-columns: repeat(2,1fr); } }
@media (max-width:600px) { .dashboard { grid-template-columns: 1fr; } .header { padding: 18px 5%; } .container { width: 92%; margin: 28px auto; } .status-card { padding: 22px 14px; } .section-heading h2 { font-size: 20px; } }
)rawliteral";

const char SCRIPT_JS[] PROGMEM = R"rawliteral(
const ESP32_URL = "";
const $ = (id) => document.getElementById(id);
let statusTimer = null;
let historyTimer = null;
let timeSyncTimer = null;
let historyLoaded = false;
let lastState = { occupied: null, distance: null, duration: null, emptyDuration: null, entryTime: null, exitTime: null };

function setConnection(connected) {
    $("connectionStatus").textContent = connected ? "Connected" : "Disconnected";
    $("connectionDot").className = connected ? "dot connected" : "dot disconnected";
}
async function synchronizeTime() {
    try {
        const timestamp = Math.floor(Date.now() / 1000);
        const response = await fetch(`${ESP32_URL}/api/time?ts=${timestamp}`, { cache: "no-store" });
        if (!response.ok) throw new Error("Time synchronization failed");
    } catch (error) { console.error("Time Sync:", error); }
}
async function getParkingStatus() {
    try {
        const response = await fetch(`${ESP32_URL}/api/status`, { cache: "no-store" });
        if (!response.ok) throw new Error("Status request failed");
        const data = await response.json();
        setConnection(true);
        const occupiedBool = Boolean(data.occupied);
        if (lastState.occupied !== occupiedBool) {
            lastState.occupied = occupiedBool;
            $("parkingStatus").textContent = occupiedBool ? "OCCUPIED" : "AVAILABLE";
            $("parkingStatus").className = occupiedBool ? "status occupied" : "status available";
            $("statusDescription").textContent = occupiedBool ? "A vehicle is currently parked" : "Parking space is currently free";
        }
        if (typeof data.distance === "number" && !Number.isNaN(data.distance)) {
            const formattedDist = data.distance.toFixed(1) + " cm";
            if (lastState.distance !== formattedDist) { lastState.distance = formattedDist; $("distance").textContent = formattedDist; }
        }
        if (data.duration && lastState.duration !== data.duration) { lastState.duration = data.duration; $("duration").textContent = data.duration; }
        if (data.emptyDuration && lastState.emptyDuration !== data.emptyDuration) { lastState.emptyDuration = data.emptyDuration; $("emptyDuration").textContent = data.emptyDuration; }
        if (data.entryTime && lastState.entryTime !== data.entryTime) { lastState.entryTime = data.entryTime; $("entryTime").textContent = data.entryTime; }
        if (data.exitTime && lastState.exitTime !== data.exitTime) { lastState.exitTime = data.exitTime; $("exitTime").textContent = data.exitTime; }
    } catch (error) { setConnection(false); console.error("Parking Status:", error); }
}
async function getParkingHistory() {
    try {
        const response = await fetch(`${ESP32_URL}/api/history`, { cache: "no-store" });
        if (!response.ok) throw new Error("History request failed");
        const data = await response.json();
        displayHistory(data.history || []);
    } catch (error) {
        console.error("History:", error);
        if (!historyLoaded) $("historyList").innerHTML = '<p class="empty">No parking records available yet.</p>';
    }
}
function displayHistory(records) {
    const container = $("historyList");
    historyLoaded = true;
    if (!records.length) { container.innerHTML = '<p class="empty">No parking records available yet.</p>'; return; }
    container.innerHTML = records.map((record, index) => `
        <div class="history-item">
            <h4>Parking Session ${records.length - index}</h4>
            <p><strong>Entry Time:</strong> ${record.entryTime}</p>
            <p><strong>Exit Time:</strong> ${record.exitTime}</p>
            <p><strong>Duration:</strong> ${record.duration}</p>
        </div>`).join("");
}
async function refreshDashboard() { await getParkingStatus(); await getParkingHistory(); }
async function startSystem() {
    await synchronizeTime();
    await refreshDashboard();
    statusTimer = setInterval(getParkingStatus, 1000);
    historyTimer = setInterval(getParkingHistory, 5000);
    timeSyncTimer = setInterval(synchronizeTime, 30 * 60 * 1000);
}
document.addEventListener("DOMContentLoaded", () => {
    $("refreshButton").addEventListener("click", refreshDashboard);
    startSystem();
});
)rawliteral";

// ---------------- معالجات مسارات HTTP ----------------
void addCorsHeaders() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
}

void handleRoot() {
  addCorsHeaders();
  server.send_P(200, "text/html", INDEX_HTML);
}

void handleStyle() {
  addCorsHeaders();
  server.send_P(200, "text/css", STYLE_CSS);
}

void handleScript() {
  addCorsHeaders();
  server.send_P(200, "application/javascript", SCRIPT_JS);
}

void handleApiTime() {
  addCorsHeaders();
  if (server.hasArg("ts")) {
    time_t ts = (time_t)server.arg("ts").toInt();
    if (ts > 1700000000) {
      struct timeval tv = { .tv_sec = ts, .tv_usec = 0 };
      settimeofday(&tv, nullptr);
      setenv("TZ", "EET-2", 1);
      tzset();
      reconcileTimesIfClockSynced(time(nullptr));
    }
  }
  server.send(200, "application/json", "{\"ok\":true}");
}

void handleApiStatus() {
  addCorsHeaders();
  reconcileTimesIfClockSynced(time(nullptr));
  String json = "{";
  json += "\"occupied\":" + String(isOccupied ? "true" : "false") + ",";
  json += "\"distance\":" + String(currentDistance, 1) + ",";
  json += "\"entryTime\":\"" + escapeJson(currentEntryStr) + "\",";
  json += "\"exitTime\":\"" + escapeJson(currentExitStr) + "\",";
  json += "\"duration\":\"" + escapeJson(currentDurationStr) + "\",";
  json += "\"emptyDuration\":\"" + escapeJson(currentEmptyDurationStr) + "\"";
  json += "}";
  server.send(200, "application/json", json);
}

void handleApiHistory() {
  addCorsHeaders();
  reconcileTimesIfClockSynced(time(nullptr));
  String json = "{\"history\":[";
  for (int i = 0; i < historyCount; i++) {
    if (i > 0) json += ",";
    json += "{";
    json += "\"entryTime\":\"" + escapeJson(historyList[i].entryTime) + "\",";
    json += "\"exitTime\":\"" + escapeJson(historyList[i].exitTime) + "\",";
    json += "\"duration\":\"" + escapeJson(historyList[i].duration) + "\"";
    json += "}";
  }
  json += "]}";
  server.send(200, "application/json", json);
}

void setup() {
  Serial.begin(115200);
  pinMode(TRIG_PIN, OUTPUT);
  pinMode(ECHO_PIN, INPUT);
  pinMode(GREEN_LED, OUTPUT);
  pinMode(YELLOW_LED, OUTPUT);
  pinMode(RED_LED, OUTPUT);
  pinMode(BUZZER_PIN, OUTPUT);
  digitalWrite(GREEN_LED, LOW);
  digitalWrite(YELLOW_LED, LOW);
  digitalWrite(RED_LED, LOW);
  digitalWrite(BUZZER_PIN, LOW);

  loadHistoryFromFlash();

  WiFi.mode(WIFI_AP);
  WiFi.softAP(AP_SSID, AP_PASS);
  Serial.print("AP IP address: ");
  Serial.println(WiFi.softAPIP());

  server.on("/", handleRoot);
  server.on("/index.html", handleRoot);
  server.on("/style.css", handleStyle);
  server.on("/script.js", handleScript);
  server.on("/api/time", handleApiTime);
  server.on("/api/status", handleApiStatus);
  server.on("/api/history", handleApiHistory);

  server.begin();
  Serial.println("HTTP Server started");
}

void loop() {
  server.handleClient();
  static unsigned long lastRead = 0;
  if (millis() - lastRead >= 250) {
    lastRead = millis();
    updateParkingLogic();
  }
}
