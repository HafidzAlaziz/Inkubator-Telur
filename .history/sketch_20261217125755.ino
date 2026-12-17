#include <WiFi.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <DHT.h>
#include <ESP32Servo.h>
#include <Preferences.h>

// ===================== KONFIGURASI JARINGAN & MQTT =====================
// Di Wokwi gunakan "Wokwi-GUEST" tanpa password.
// Untuk ESP32 asli, ganti dengan SSID & password Wi-Fi Anda.
const char* WIFI_SSID = "Wokwi-GUEST";
const char* WIFI_PASS = "";

const char* MQTT_BROKER = "broker.emqx.io";
const int   MQTT_PORT   = 1883;
const char* MQTT_USER   = ""; // Kosongkan jika memakai broker publik
const char* MQTT_PASS   = "";

// Samakan dengan "ID Perangkat MQTT" di halaman Pengaturan dashboard (index.html)
const char* TOPIC_ID    = "inkubator-telur-001-pizz";

// ===================== PIN HARDWARE (SESUAI diagram.json) =====================
#define DHT_PIN       23
#define DHT_TYPE      DHT22
#define RELAY_PIN     18
#define FAN_PIN       19
#define SERVO_PIN     26
#define BUZZER_PIN    27
#define BTN_PIN       14
#define STATUS_LED    2

// Ubah ke false jika modul relay fisik Anda aktif-LOW (LOW = nyala)
#define RELAY_ACTIVE_HIGH true

// ===================== KONSTANTA WAKTU =====================
const unsigned long SENSOR_INTERVAL_MS    = 2000;
const unsigned long TELEMETRY_INTERVAL_MS = 1000; // Kirim tiap 1 dtk alat agar tetap responsif di Wokwi lambat
const unsigned long MANUAL_TIMEOUT_MS    = 300000UL; // Pengaman 5 menit kembali ke AUTO
const unsigned long DAY_DURATION_MS      = 86400000UL;

DHT dht(DHT_PIN, DHT_TYPE);
WiFiClient espClient;
PubSubClient mqtt(espClient);
Servo eggServo;
Preferences prefs;

String topicTelemetry;
String topicControl;
String topicStatus;

// ===================== STATE INKUBATOR =====================
float currentTemp = 37.5f;
float currentHum  = 58.0f;
bool  sensorOk    = false;

bool   lampOn     = false;
bool   fanOn      = false;
String opMode     = "AUTO";
unsigned long manualStartMs = 0;

float  minT       = 37.5f;
float  maxT       = 38.0f;
String phase      = "1-18";
int    dayCount   = 1;
int    totalDays  = 21;

int    turnCount     = 0;
int    turnTarget    = 3;
bool   autoTurn      = true;
int    turnIntervalH = 8;
long   nextTurnSec   = 8L * 3600L;

float  tempOffset = 0.0f;
float  humOffset  = 0.0f;
bool   alarmMuted = false;

// ===================== STATE INTERNAL NON-BLOCKING =====================
unsigned long lastSensorMs     = 0;
unsigned long lastTelemetryMs  = 0;
unsigned long lastSecTickMs    = 0;
unsigned long lastDayTickMs    = 0;
unsigned long lastMqttRetryMs  = 0;
unsigned long lastBeepMs       = 0;
bool          beepingNow       = false;

// Servo non-blocking sweep
bool          servoMoving      = false;
int           servoAngle       = 45;
int           servoTargetAngle = 45;
unsigned long lastServoStepMs  = 0;

// Debounce tombol fisik
int           lastBtnRead      = HIGH;
int           stableBtnState   = HIGH;
unsigned long lastBtnChangeMs  = 0;

void applyOutputs() {
  bool relaySignal = RELAY_ACTIVE_HIGH ? lampOn : !lampOn;
  digitalWrite(RELAY_PIN, relaySignal ? HIGH : LOW);
  digitalWrite(FAN_PIN, fanOn ? HIGH : LOW);
}

void saveSettings() {
  prefs.begin("inkubator", false);
  prefs.putFloat("minT", minT);
  prefs.putFloat("maxT", maxT);
  prefs.putString("phase", phase);
  prefs.putInt("day", dayCount);
  prefs.putInt("totalDays", totalDays);
  prefs.putInt("turnCnt", turnCount);
  prefs.putBool("autoTurn", autoTurn);
  prefs.putInt("turnIntH", turnIntervalH);
  prefs.putFloat("tOff", tempOffset);
  prefs.putFloat("hOff", humOffset);
  prefs.end();
}

void loadSettings() {
  prefs.begin("inkubator", true);
  minT          = prefs.getFloat("minT", 37.5f);
  maxT          = prefs.getFloat("maxT", 38.0f);
  phase         = prefs.getString("phase", "1-18");
  dayCount      = prefs.getInt("day", 1);
  totalDays     = prefs.getInt("totalDays", 21);
  turnCount     = prefs.getInt("turnCnt", 0);
  autoTurn      = prefs.getBool("autoTurn", true);
  turnIntervalH = prefs.getInt("turnIntH", 8);
  tempOffset    = prefs.getFloat("tOff", 0.0f);
  humOffset     = prefs.getFloat("hOff", 0.0f);
  prefs.end();

  if (minT >= maxT) { minT = 37.5f; maxT = 38.0f; }
  if (dayCount < 1 || dayCount > totalDays) dayCount = 1;
  if (turnIntervalH < 1 || turnIntervalH > 24) turnIntervalH = 8;
  nextTurnSec = (long)turnIntervalH * 3600L;
}

void startEggTurn() {
  if (servoMoving) return;
  if (phase == "19-21") {
    Serial.println("[TURN] Ditolak: sedang fase Lockdown.");
    return;
  }
  noTone(BUZZER_PIN);
  beepingNow = false;

  servoTargetAngle = (servoAngle <= 90) ? 135 : 45;
  eggServo.setPeriodHertz(50);
  eggServo.attach(SERVO_PIN, 500, 2400);
  servoMoving = true;
  lastServoStepMs = millis();

  turnCount++;
  nextTurnSec = (long)turnIntervalH * 3600L;
  saveSettings();
  Serial.printf("[TURN] Memutar rak telur ke %d° (total: %d)\n", servoTargetAngle, turnCount);
}

void updateServo() {
  if (!servoMoving) return;
  unsigned long now = millis();
  if (now - lastServoStepMs < 20) return;
  lastServoStepMs = now;

  if (servoAngle < servoTargetAngle) servoAngle += 3;
  else if (servoAngle > servoTargetAngle) servoAngle -= 3;

  if (abs(servoAngle - servoTargetAngle) <= 3) {
    servoAngle = servoTargetAngle;
    eggServo.write(servoAngle);
    eggServo.detach();
    servoMoving = false;
  } else {
    eggServo.write(servoAngle);
  }
}

void publishTelemetry() {
  if (!mqtt.connected()) return;

#if defined(ARDUINOJSON_VERSION_MAJOR) && ARDUINOJSON_VERSION_MAJOR >= 7
  JsonDocument doc;
#else
  StaticJsonDocument<512> doc;
#endif

  if (sensorOk) {
    doc["temp"] = roundf(currentTemp * 100.0f) / 100.0f;
    doc["hum"]  = roundf(currentHum * 10.0f) / 10.0f;
  } else {
    doc["temp"] = nullptr;
    doc["hum"]  = nullptr;
  }
  doc["sensorOk"] = sensorOk;
  doc["lamp"] = lampOn;
  doc["fan"]  = fanOn;
  doc["mode"] = opMode;

  long remain = 0;
  if (opMode == "MANUAL") {
    unsigned long elapsed = millis() - manualStartMs;
    remain = (elapsed < MANUAL_TIMEOUT_MS) ? (long)((MANUAL_TIMEOUT_MS - elapsed) / 1000UL) : 0;
  }
  doc["manualRemainSec"] = remain;

  doc["minT"]          = minT;
  doc["maxT"]          = maxT;
  doc["phase"]         = phase;
  doc["day"]           = dayCount;
  doc["totalDays"]     = totalDays;
  doc["turnCount"]     = turnCount;
  doc["turnTarget"]    = turnTarget;
  doc["nextTurnSec"]   = nextTurnSec;
  doc["autoTurn"]      = autoTurn;
  doc["turnIntervalH"] = turnIntervalH;
  doc["tempOffset"]    = tempOffset;
  doc["humOffset"]     = humOffset;
  doc["alarmMuted"]    = alarmMuted;

  char buf[512];
  size_t len = serializeJson(doc, buf, sizeof(buf));
  bool pubOk = mqtt.publish(topicTelemetry.c_str(), (const uint8_t*)buf, len, false);
  Serial.printf("[TEL] T=%.1fC H=%.1f%% Lamp=%s Fan=%s (%s)\n",
    currentTemp, currentHum, lampOn ? "ON" : "OFF", fanOn ? "ON" : "OFF",
    pubOk ? "OK" : "GAGAL");
}

void onMqttMessage(char* topic, byte* payload, unsigned int length) {
  String msg;
  msg.reserve(length + 1);
  for (unsigned int i = 0; i < length; i++) msg += (char)payload[i];
  Serial.println("[CMD] " + msg);

#if defined(ARDUINOJSON_VERSION_MAJOR) && ARDUINOJSON_VERSION_MAJOR >= 7
  JsonDocument doc;
#else
  StaticJsonDocument<512> doc;
#endif
  DeserializationError err = deserializeJson(doc, msg);
  if (err) {
    Serial.print("[CMD] JSON error: ");
    Serial.println(err.c_str());
    return;
  }

  bool needSave = false;

  const char* newMode = doc["mode"].as<const char*>();
  if (newMode) {
    if (strcmp(newMode, "MANUAL") == 0) {
      opMode = "MANUAL";
      manualStartMs = millis();
    } else if (strcmp(newMode, "AUTO") == 0) {
      opMode = "AUTO";
    }
  }

  if (!doc["lamp"].isNull()) {
    opMode = "MANUAL";
    manualStartMs = millis();
    lampOn = doc["lamp"].as<bool>();
  }

  if (!doc["fan"].isNull()) {
    opMode = "MANUAL";
    manualStartMs = millis();
    fanOn = doc["fan"].as<bool>();
  }

  if (!doc["minT"].isNull() && !doc["maxT"].isNull()) {
    float mn = doc["minT"].as<float>();
    float mx = doc["maxT"].as<float>();
    if (mn < mx && mn >= 25.0f && mx <= 45.0f) {
      minT = mn;
      maxT = mx;
      needSave = true;
    }
  }

  const char* newPhase = doc["phase"].as<const char*>();
  if (newPhase) {
    if (strcmp(newPhase, "19-21") == 0) {
      phase = "19-21";
      needSave = true;
    } else if (strcmp(newPhase, "1-18") == 0) {
      phase = "1-18";
      needSave = true;
    }
  }

  if (!doc["totalDays"].isNull()) {
    int td = doc["totalDays"].as<int>();
    if (td >= 10 && td <= 45) {
      totalDays = td;
      if (dayCount > totalDays) dayCount = totalDays;
      needSave = true;
    }
  }

  if (!doc["day"].isNull()) {
    int d = doc["day"].as<int>();
    if (d >= 1 && d <= totalDays) {
      dayCount = d;
      int lockDay = max(2, totalDays - 2);
      phase = (dayCount >= lockDay) ? "19-21" : "1-18";
      needSave = true;
    }
  }

  if (!doc["autoTurn"].isNull()) {
    autoTurn = doc["autoTurn"].as<bool>();
    needSave = true;
  }

  if (!doc["turnIntervalH"].isNull()) {
    int h = doc["turnIntervalH"].as<int>();
    if (h >= 1 && h <= 24) {
      turnIntervalH = h;
      nextTurnSec = (long)h * 3600L;
      needSave = true;
    }
  }

  if (!doc["tempOffset"].isNull()) {
    tempOffset = doc["tempOffset"].as<float>();
    needSave = true;
  }
  if (!doc["humOffset"].isNull()) {
    humOffset = doc["humOffset"].as<float>();
    needSave = true;
  }
  if (!doc["alarmMuted"].isNull()) {
    alarmMuted = doc["alarmMuted"].as<bool>();
    if (alarmMuted) { noTone(BUZZER_PIN); beepingNow = false; }
  }

  const char* cmd = doc["cmd"].as<const char*>();
  if (cmd) {
    if (strcmp(cmd, "turned") == 0) {
      startEggTurn();
    } else if (strcmp(cmd, "resetTurn") == 0) {
      turnCount = 0;
      needSave = true;
    }
  }

  if (needSave) saveSettings();
  applyOutputs();
  publishTelemetry();
  lastTelemetryMs = millis();
}

unsigned long lastWifiRetryMs  = 0;
bool          wasMqttConnected = false;

void connectWifiInitial() {
  Serial.printf("[WIFI] Menghubungkan ke %s...\n", WIFI_SSID);
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);

  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 10000) {
    delay(250);
    Serial.print(".");
  }
  Serial.println();
  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("[WIFI] Terhubung! IP: ");
    Serial.println(WiFi.localIP());
  } else {
    Serial.println("[WIFI] Belum terhubung, lanjut di latar belakang.");
  }
}

void ensureWifi() {
  if (WiFi.status() == WL_CONNECTED) return;
  unsigned long now = millis();
  if (now - lastWifiRetryMs < 15000) return;
  lastWifiRetryMs = now;
  Serial.println("[WIFI] Koneksi terputus, mencoba reconnect...");
  WiFi.reconnect();
}

void ensureMqtt() {
  if (WiFi.status() != WL_CONNECTED) return;
  if (mqtt.connected()) {
    wasMqttConnected = true;
    return;
  }
  if (wasMqttConnected) {
    wasMqttConnected = false;
    digitalWrite(STATUS_LED, LOW);
    Serial.printf("[MQTT] Koneksi terputus! rc=%d\n", mqtt.state());
  }
  unsigned long now = millis();
  if (now - lastMqttRetryMs < 3000) return;
  lastMqttRetryMs = now;

  String clientId = "esp32-ink-" + String((uint32_t)esp_random(), HEX);
  Serial.printf("[MQTT] Menghubungkan (%s) ke %s:%d...\n", clientId.c_str(), MQTT_BROKER, MQTT_PORT);

  bool ok;
  if (strlen(MQTT_USER) > 0) {
    ok = mqtt.connect(clientId.c_str(), MQTT_USER, MQTT_PASS, topicStatus.c_str(), 1, true, "offline");
  } else {
    ok = mqtt.connect(clientId.c_str(), topicStatus.c_str(), 1, true, "offline");
  }

  if (ok) {
    wasMqttConnected = true;
    Serial.println("[MQTT] Terhubung!");
    digitalWrite(STATUS_LED, HIGH);
    mqtt.publish(topicStatus.c_str(), "online", true);
    mqtt.subscribe(topicControl.c_str());
    publishTelemetry();
  } else {
    digitalWrite(STATUS_LED, LOW);
    Serial.printf("[MQTT] Gagal rc=%d\n", mqtt.state());
  }
}

void updateThermostat() {
  if (opMode == "MANUAL" && (millis() - manualStartMs >= MANUAL_TIMEOUT_MS)) {
    opMode = "AUTO";
    Serial.println("[SAFETY] Mode MANUAL > 5 menit, kembali ke AUTO.");
  }

  if (!sensorOk) {
    // Fail-safe: matikan pemanas jika sensor DHT22 gagal membaca
    lampOn = false;
    fanOn  = false;
    applyOutputs();
    return;
  }

  if (opMode == "AUTO") {
    // Histeresis thermostat mencegah relay cepat on/off
    if (currentTemp < minT) lampOn = true;
    else if (currentTemp >= maxT) lampOn = false;

    // Kipas nyala otomatis bila suhu mulai overheat
    if (currentTemp > maxT + 0.3f) fanOn = true;
    else if (currentTemp <= maxT) fanOn = false;

    applyOutputs();
  }
}

void updateAlarm() {
  bool danger = !sensorOk || (currentTemp > maxT + 0.5f) || (currentTemp < minT - 1.0f);
  if (!danger) {
    alarmMuted = false;
    if (beepingNow) { noTone(BUZZER_PIN); beepingNow = false; }
    return;
  }
  if (alarmMuted || servoMoving) {
    if (beepingNow) { noTone(BUZZER_PIN); beepingNow = false; }
    return;
  }

  unsigned long now = millis();
  if (!beepingNow && now - lastBeepMs >= 2000) {
    tone(BUZZER_PIN, 1800);
    beepingNow = true;
    lastBeepMs = now;
  } else if (beepingNow && now - lastBeepMs >= 160) {
    noTone(BUZZER_PIN);
    beepingNow = false;
    lastBeepMs = now;
  }
}

void checkPhysicalButton() {
  int reading = digitalRead(BTN_PIN);
  if (reading != lastBtnRead) {
    lastBtnChangeMs = millis();
    lastBtnRead = reading;
  }
  if ((millis() - lastBtnChangeMs) > 40 && reading != stableBtnState) {
    stableBtnState = reading;
    if (stableBtnState == LOW) {
      bool danger = !sensorOk || (currentTemp > maxT + 0.5f) || (currentTemp < minT - 1.0f);
      if (danger && !alarmMuted) {
        alarmMuted = true;
        noTone(BUZZER_PIN);
        beepingNow = false;
        Serial.println("[BTN] Alarm dibisukan.");
      } else {
        startEggTurn();
      }
      publishTelemetry();
      lastTelemetryMs = millis();
    }
  }
}

void setup() {
  Serial.begin(115200);
  pinMode(RELAY_PIN, OUTPUT);
  pinMode(FAN_PIN, OUTPUT);
  pinMode(BUZZER_PIN, OUTPUT);
  pinMode(BTN_PIN, INPUT_PULLUP);
  pinMode(STATUS_LED, OUTPUT);

  applyOutputs();
  dht.begin();
  ESP32PWM::allocateTimer(2); // Pisahkan timer servo dari timer default tone()

  loadSettings();

  String base = String(TOPIC_ID);
  topicTelemetry = base + "/telemetry";
  topicControl   = base + "/control";
  topicStatus    = base + "/status";

  mqtt.setServer(MQTT_BROKER, MQTT_PORT);
  mqtt.setBufferSize(512); // Wajib >= 512 agar JSON telemetry tidak terpotong
  mqtt.setKeepAlive(60);   // Toleransi 60 dtk agar Wokwi lambat (~10%) tidak putus
  mqtt.setSocketTimeout(15);
  mqtt.setCallback(onMqttMessage);

  lastSecTickMs = millis();
  lastDayTickMs = millis();

  connectWifiInitial();
  ensureMqtt();
}

void loop() {
  ensureWifi();
  ensureMqtt();
  mqtt.loop();

  updateServo();
  checkPhysicalButton();

  unsigned long now = millis();

  // Hitung mundur jadwal putar & hari inkubasi tiap 1 detik
  if (now - lastSecTickMs >= 1000) {
    unsigned long elapsedSec = (now - lastSecTickMs) / 1000UL;
    lastSecTickMs += elapsedSec * 1000UL;
    if (phase != "19-21") {
      if (nextTurnSec > (long)elapsedSec) nextTurnSec -= (long)elapsedSec;
      else nextTurnSec = 0;
      if (autoTurn && nextTurnSec <= 0 && !servoMoving) {
        startEggTurn();
      }
    }
  }

  // Tambah hari otomatis tiap 24 jam aktif
  if (now - lastDayTickMs >= DAY_DURATION_MS) {
    lastDayTickMs += DAY_DURATION_MS;
    if (dayCount < totalDays) {
      dayCount++;
      int lockDay = max(2, totalDays - 2);
      if (dayCount >= lockDay) phase = "19-21";
      turnCount = 0;
      saveSettings();
    }
  }

  // Baca sensor DHT22 berkala
  if (now - lastSensorMs >= SENSOR_INTERVAL_MS) {
    lastSensorMs = now;
    float t = dht.readTemperature();
    float h = dht.readHumidity();
    if (isnan(t) || isnan(h)) {
      sensorOk = false;
      Serial.println("[DHT22] Gagal membaca sensor!");
    } else {
      sensorOk = true;
      currentTemp = t + tempOffset;
      currentHum  = constrain(h + humOffset, 0.0f, 100.0f);
    }
    updateThermostat();
  }

  updateAlarm();

  // Kirim data ke dashboard MQTT
  if (now - lastTelemetryMs >= TELEMETRY_INTERVAL_MS) {
    lastTelemetryMs = now;
    publishTelemetry();
  }
}
