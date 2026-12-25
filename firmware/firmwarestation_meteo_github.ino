#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <Preferences.h>
#include <DHT.h>

// --- Capteur ---
#define DHTPIN 4
#define DHTTYPE DHT11
DHT dht(DHTPIN, DHTTYPE);

// --- Wi-Fi Etudiant (sans mot de passe) ---
const char* WIFI_SSID = "Etudiant";

// --- Endpoint backend (ex: Firebase RTDB, Worker, API REST) ---
// Exemple Firebase : "https://<projet>-default-rtdb.firebaseio.com/station.json"
const char* API_URL = "https://VOTRE-ENDPOINT/station";
const char* API_TOKEN = ""; // Optionnel (Bearer / auth query)

Preferences prefs;

// --- Structure prête pour ESP-NOW ---
typedef struct struct_message {
  float temperature;
  float humidity;
} struct_message;

struct_message sensorData = {0.0, 0.0};
bool hasValidReading = false;
bool stationActive = true;

// --- Seuils d'alerte ---
struct AlertConfig {
  bool tempMaxEnabled = true;
  float tempMax = 30.0;
  bool tempMinEnabled = false;
  float tempMin = 15.0;
  bool humMaxEnabled = true;
  float humMax = 75.0;
  bool humMinEnabled = false;
  float humMin = 30.0;
};

AlertConfig alerts;
uint8_t currentAlertMask = 0;
String lastAlertText = "Aucune";

// --- Historique circulaire (60 échantillons) ---
const int MAX_HISTORY = 60;
struct Sample {
  uint32_t tsSec;
  float temp;
  float hum;
  uint8_t alertMask;
};
Sample history[MAX_HISTORY];
int historyCount = 0;
int historyHead = 0;

// --- Journal des alertes (20 entrées) ---
const int MAX_EVENTS = 20;
struct AlertEvent {
  uint32_t tsSec;
  float temp;
  float hum;
  char reason[64];
};
AlertEvent events[MAX_EVENTS];
int eventCount = 0;
int eventHead = 0;

const unsigned long READ_INTERVAL_MS = 3000;
const unsigned long PUSH_INTERVAL_MS = 10000;
unsigned long lastRead = 0;
unsigned long lastPush = 0;
unsigned long bootMillis = 0;

String formatUptime(uint32_t sec) {
  char buf[16];
  snprintf(buf, sizeof(buf), "%02lu:%02lu:%02lu",
           (unsigned long)(sec / 3600),
           (unsigned long)((sec % 3600) / 60),
           (unsigned long)(sec % 60));
  return String(buf);
}

String jsonEscape(const String& s) {
  String out;
  out.reserve(s.length() + 8);
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '"' || c == '\\') { out += '\\'; out += c; }
    else if (c == '\n') out += "\\n";
    else out += c;
  }
  return out;
}

void loadAlerts() {
  prefs.begin("meteo_cfg", true);
  alerts.tempMaxEnabled = prefs.getBool("tmax_en", true);
  alerts.tempMax        = prefs.getFloat("tmax", 30.0f);
  alerts.tempMinEnabled = prefs.getBool("tmin_en", false);
  alerts.tempMin        = prefs.getFloat("tmin", 15.0f);
  alerts.humMaxEnabled  = prefs.getBool("hmax_en", true);
  alerts.humMax         = prefs.getFloat("hmax", 75.0f);
  alerts.humMinEnabled  = prefs.getBool("hmin_en", false);
  alerts.humMin         = prefs.getFloat("hmin", 30.0f);
  prefs.end();
}

void saveAlerts() {
  prefs.begin("meteo_cfg", false);
  prefs.putBool("tmax_en", alerts.tempMaxEnabled); prefs.putFloat("tmax", alerts.tempMax);
  prefs.putBool("tmin_en", alerts.tempMinEnabled); prefs.putFloat("tmin", alerts.tempMin);
  prefs.putBool("hmax_en", alerts.humMaxEnabled);  prefs.putFloat("hmax", alerts.humMax);
  prefs.putBool("hmin_en", alerts.humMinEnabled);  prefs.putFloat("hmin", alerts.humMin);
  prefs.end();
}

void pushEvent(uint32_t tsSec, float t, float h, const String& reason) {
  events[eventHead] = {tsSec, t, h, ""};
  snprintf(events[eventHead].reason, sizeof(events[eventHead].reason), "%s", reason.c_str());
  eventHead = (eventHead + 1) % MAX_EVENTS;
  if (eventCount < MAX_EVENTS) eventCount++;
}

uint8_t evaluateAlerts(float t, float h, String& reasonOut) {
  uint8_t mask = 0;
  reasonOut = "";
  if (alerts.tempMaxEnabled && t > alerts.tempMax) { mask |= 1; reasonOut += "T>" + String(alerts.tempMax, 1) + "C "; }
  if (alerts.tempMinEnabled && t < alerts.tempMin) { mask |= 2; reasonOut += "T<" + String(alerts.tempMin, 1) + "C "; }
  if (alerts.humMaxEnabled  && h > alerts.humMax)  { mask |= 4; reasonOut += "H>" + String(alerts.humMax, 0) + "% "; }
  if (alerts.humMinEnabled  && h < alerts.humMin)  { mask |= 8; reasonOut += "H<" + String(alerts.humMin, 0) + "% "; }
  reasonOut.trim();
  return mask;
}

void pushHistory(float t, float h, uint8_t mask) {
  history[historyHead] = {(millis() - bootMillis) / 1000, t, h, mask};
  historyHead = (historyHead + 1) % MAX_HISTORY;
  if (historyCount < MAX_HISTORY) historyCount++;
}

String buildPayloadJson() {
  String reason;
  if (hasValidReading) currentAlertMask = evaluateAlerts(sensorData.temperature, sensorData.humidity, reason);

  String json = "{";
  json += "\"ssid\":\"" + jsonEscape(WIFI_SSID) + "\",";
  json += "\"ip\":\"" + WiFi.localIP().toString() + "\",";
  json += "\"active\":" + String(stationActive ? "true" : "false") + ",";
  json += "\"hasReading\":" + String(hasValidReading ? "true" : "false") + ",";
  json += "\"temperature\":" + String(sensorData.temperature, 1) + ",";
  json += "\"humidity\":" + String(sensorData.humidity, 0) + ",";
  json += "\"alertMask\":" + String(currentAlertMask) + ",";
  json += "\"alertReason\":\"" + jsonEscape(reason) + "\",";
  json += "\"lastAlert\":\"" + jsonEscape(lastAlertText) + "\",";
  json += "\"alerts\":{\"tmax_en\":" + String(alerts.tempMaxEnabled ? "true" : "false") + ",\"tmax\":" + String(alerts.tempMax, 1) +
          ",\"tmin_en\":" + String(alerts.tempMinEnabled ? "true" : "false") + ",\"tmin\":" + String(alerts.tempMin, 1) +
          ",\"hmax_en\":" + String(alerts.humMaxEnabled ? "true" : "false") + ",\"hmax\":" + String(alerts.humMax, 0) +
          ",\"hmin_en\":" + String(alerts.humMinEnabled ? "true" : "false") + ",\"hmin\":" + String(alerts.humMin, 0) + "},";
  json += "\"history\":[";
  int startIdx = (historyCount < MAX_HISTORY) ? 0 : historyHead;
  for (int i = 0; i < historyCount; i++) {
    int idx = (startIdx + i) % MAX_HISTORY;
    if (i > 0) json += ",";
    json += "{\"ts\":\"" + formatUptime(history[idx].tsSec) + "\",\"t\":" + String(history[idx].temp, 1) +
            ",\"h\":" + String(history[idx].hum, 0) + ",\"mask\":" + String(history[idx].alertMask) + "}";
  }
  json += "],\"events\":[";
  int evStart = (eventCount < MAX_EVENTS) ? 0 : eventHead;
  for (int i = 0; i < eventCount; i++) {
    int idx = (evStart + i) % MAX_EVENTS;
    if (i > 0) json += ",";
    json += "{\"ts\":\"" + formatUptime(events[idx].tsSec) + "\",\"t\":" + String(events[idx].temp, 1) +
            ",\"h\":" + String(events[idx].hum, 0) + ",\"reason\":\"" + jsonEscape(String(events[idx].reason)) + "\"}";
  }
  json += "]}";
  return json;
}

void ensureWiFi() {
  if (WiFi.status() == WL_CONNECTED) return;
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID); // Réseau ouvert sans mot de passe
  unsigned long t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 15000) {
    delay(250);
  }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("Connecté à %s | IP: %s\n", WIFI_SSID, WiFi.localIP().toString().c_str());
  }
}

void syncWithBackend() {
  if (WiFi.status() != WL_CONNECTED) return;

  WiFiClientSecure client;
  client.setInsecure(); // Pour prototypage rapide ; remplacer par un certificat CA en prod

  HTTPClient http;
  if (!http.begin(client, API_URL)) return;
  http.addHeader("Content-Type", "application/json");
  if (strlen(API_TOKEN) > 0) {
    http.addHeader("Authorization", String("Bearer ") + API_TOKEN);
  }

  // 1) Envoi de l'état courant + historique
  String payload = buildPayloadJson();
  int code = http.PUT(payload);
  Serial.printf("[PUSH] HTTP %d\n", code);
  http.end();

  // 2) Récupération éventuelle d'une commande distante (stop/start/clear/alerts)
  if (http.begin(client, API_URL)) {
    if (strlen(API_TOKEN) > 0) http.addHeader("Authorization", String("Bearer ") + API_TOKEN);
    int gcode = http.GET();
    if (gcode == 200) {
      String body = http.getString();
      if (body.indexOf("\"cmd\":\"stop\"") >= 0) stationActive = false;
      if (body.indexOf("\"cmd\":\"start\"") >= 0) stationActive = true;
      if (body.indexOf("\"cmd\":\"clear\"") >= 0) {
        historyCount = historyHead = eventCount = eventHead = currentAlertMask = 0;
      }
    }
    http.end();
  }
}

void setup() {
  Serial.begin(115200);
  bootMillis = millis();
  loadAlerts();
  dht.begin();
  ensureWiFi();
}

void loop() {
  ensureWiFi();

  if (stationActive && (millis() - lastRead >= READ_INTERVAL_MS)) {
    lastRead = millis();
    float h = dht.readHumidity();
    float t = dht.readTemperature();
    if (!isnan(h) && !isnan(t)) {
      uint8_t prevMask = currentAlertMask;
      String reason;
      uint8_t mask = evaluateAlerts(t, h, reason);
      sensorData = {t, h};
      hasValidReading = true;
      currentAlertMask = mask;
      uint32_t nowSec = (millis() - bootMillis) / 1000;
      if (mask != 0 && mask != prevMask) {
        lastAlertText = formatUptime(nowSec) + " (" + reason + ")";
        pushEvent(nowSec, t, h, reason);
      }
      pushHistory(t, h, mask);
    }
  }

  if (millis() - lastPush >= PUSH_INTERVAL_MS) {
    lastPush = millis();
    syncWithBackend();
  }
}