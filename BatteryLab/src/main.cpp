#define ENABLE_USER_AUTH
#define ENABLE_DATABASE

#include <Arduino.h>
#include <WiFi.h>
#include <esp_bt.h>
#include <WiFiClientSecure.h>
#include <FirebaseClient.h>
#include <esp_sleep.h>

// ==============================
// Experiment switch
// ==============================
#define EXPERIMENT_STAGES  0
#define EXPERIMENT_RATES   1

// Change to EXPERIMENT_RATES for the "5 upload rates" part
#define EXPERIMENT EXPERIMENT_STAGES

// ==============================
// 1) HARDWARE PINS
// ==============================
const int TRIG_PIN = D4;   // Trigger
const int ECHO_PIN = D5;   // Echo

// ==============================
// 2) WIFI / FIREBASE CREDS
// ==============================
const char* WIFI_SSID = "UW MPSK";
const char* WIFI_PASS = "x7j9Uk4k5WdpMNE5";

// Firebase Web API Key + Email/Password (Auth user)
UserAuth user_auth(
  "AIzaSyAYA5lQq_ESlZvv_x-LoWnI_RdFM0Eef44",                       // Web API Key
  "janicezhy77@gmail.com",  // Email
  "12345678"                        // Password
);

// RTDB URL format: https://xxxx-default-rtdb.firebaseio.com/
const char* DATABASE_URL = "https://esp-project-e2e7b-default-rtdb.firebaseio.com";

// ==============================
// 3) FIREBASE OBJECTS
// ==============================
FirebaseApp app;
WiFiClientSecure ssl_client;
using AsyncClient = AsyncClientClass;
AsyncClient async_client(ssl_client);
RealtimeDatabase Database;

// ==============================
// 4) TIMING
// ==============================
static const uint32_t STAGE_MS = 12000;          // 12s per stage
static const uint32_t UPLOAD_PERIOD_MS = 1000;  // 1 Hz upload for Stage 4 (stages experiment)

// ----- Send rate control (for EXPERIMENT_RATES) -----
const uint32_t intervals_ms[] = { 500, 1000, 2000, 3000, 4000 };   // 2Hz,1Hz,0.5Hz,0.333Hz,0.25Hz
const float rates_hz[]        = { 2.0,  1.0,  0.5,  1.0f/3.0f, 0.25f };
int rateIndex = 4;     // <-- set 0..4 for each measurement in EXPERIMENT_RATES
uint32_t lastSend = 0; // millis() timestamp of last send

// ==============================
// 5) FORWARD DECLARATIONS
// ==============================
void processData(AsyncResult &aResult);
bool connectWiFi(uint32_t timeout_ms);
float getDistanceCM();

void wifiOff();
bool wifiOnAndConnect(unsigned long timeout_ms = 15000);

void sendToFirebase(float dist_cm);

// NEW: rate test helper (must be at global scope)
void runRateTestWindow(uint32_t window_ms);

// ==============================
// 6) WIFI HELPERS
// ==============================
void wifiOff() {
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  btStop(); // optional but helps reduce background radio current
}

bool wifiOnAndConnect(unsigned long timeout_ms) {
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);

  unsigned long t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < timeout_ms) {
    delay(200);
    Serial.print(".");
  }
  Serial.println();
  return WiFi.status() == WL_CONNECTED;
}

bool connectWiFi(uint32_t timeout_ms) {
  if (WiFi.status() == WL_CONNECTED) return true;

  WiFi.disconnect(true);
  delay(100);
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);

  Serial.print("Connecting to WiFi");
  uint32_t start = millis();

  while (WiFi.status() != WL_CONNECTED && (millis() - start) < timeout_ms) {
    delay(500);
    Serial.print(".");
    app.loop(); // keep Firebase tasks alive even while connecting
  }
  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("✅ WiFi connected");
    Serial.print("IP: ");
    Serial.println(WiFi.localIP());
    Serial.print("RSSI: ");
    Serial.println(WiFi.RSSI());
    return true;
  }

  Serial.printf("❌ WiFi connect failed. status=%d RSSI=%d\n", WiFi.status(), WiFi.RSSI());
  return false;
}

// ==============================
// 7) FIREBASE SEND WRAPPER
// ==============================
void sendToFirebase(float dist_cm) {
  app.loop();
  if (!app.ready()) return;
  if (WiFi.status() != WL_CONNECTED) return;
  if (isnan(dist_cm)) return;

  // Update a path in your RTDB
  Database.set<float>(async_client, "/sensor/distance_cm", dist_cm, processData);
}

// ==============================
// 7.5) RATE TEST WINDOW (Full Active only)
// ==============================
// Keeps device in "Full Active" behavior for a stable profiler window.
// No deep sleep. No staged WiFi OFF. Only upload rate changes.
void runRateTestWindow(uint32_t window_ms) {
  // Ensure WiFi is connected
  if (WiFi.status() != WL_CONNECTED) {
    connectWiFi(60000);
  }

  // Let Firebase auth/ready settle a bit
  uint32_t settleStart = millis();
  while (millis() - settleStart < 1500) {
    app.loop();
    delay(5);
  }

  Serial.printf("RATE TEST: rateIndex=%d, rate=%.3f Hz, interval=%lu ms\n",
                rateIndex, rates_hz[rateIndex], (unsigned long)intervals_ms[rateIndex]);

  uint32_t start = millis();
  while (millis() - start < window_ms) {
    app.loop();

    uint32_t now = millis();
    if (now - lastSend >= intervals_ms[rateIndex]) {
      lastSend = now;

      float dist_cm = getDistanceCM();
      sendToFirebase(dist_cm);

      // Optional serial (small overhead, but useful)
      // Serial.printf("dist=%.2f cm\n", dist_cm);
    }

    delay(5);
  }
}

// ==============================
// 8) SETUP
// ==============================
void setup() {
  Serial.begin(115200);
  delay(500);

  pinMode(TRIG_PIN, OUTPUT);
  pinMode(ECHO_PIN, INPUT);
  digitalWrite(TRIG_PIN, LOW);

  // Print MAC
  Serial.print("STA MAC: ");
  WiFi.mode(WIFI_STA);
  Serial.println(WiFi.macAddress());

  // Firebase SSL config
  ssl_client.setInsecure();          // OK for class lab; simplest
  ssl_client.setHandshakeTimeout(5); // avoids compile error on setConnectionTimeout

  // Firebase init (authTask name helps logs)
  initializeApp(async_client, app, getAuth(user_auth), processData, "authTask");
  app.getApp<RealtimeDatabase>(Database);
  Database.url(DATABASE_URL);

#if EXPERIMENT == EXPERIMENT_STAGES
  Serial.println("✅ Setup done. Running EXPERIMENT_STAGES (5-stage power profile).");
#elif EXPERIMENT == EXPERIMENT_RATES
  Serial.println("✅ Setup done. Running EXPERIMENT_RATES (Full Active, varying upload rate).");
  Serial.printf("Current rateIndex=%d  (rate=%.3f Hz, interval=%lu ms)\n",
                rateIndex, rates_hz[rateIndex], (unsigned long)intervals_ms[rateIndex]);
#endif
}

// ==============================
// 9) LOOP
// ==============================
void loop() {

#if EXPERIMENT == EXPERIMENT_RATES

  runRateTestWindow(20000);

  // Small gap so windows don't include transitions (optional)
  delay(2000);

#elif EXPERIMENT == EXPERIMENT_STAGES


  // Stage 1: IDLE (WiFi OFF)
  Serial.println("Stage 1: IDLE (WiFi OFF)");
  wifiOff();
  delay(STAGE_MS);

  // Stage 2: ULTRASONIC ONLY (WiFi OFF)
  Serial.println("Stage 2: ULTRASONIC ONLY (WiFi OFF)");
  wifiOff();
  uint32_t t2 = millis();
  while (millis() - t2 < STAGE_MS) {
    (void)getDistanceCM();
    delay(200);
  }

  // Stage 3: WIFI ONLY
  Serial.println("Stage 3: WIFI ONLY");
  if (!wifiOnAndConnect()) {
    Serial.println("WiFi failed to connect (Stage 3)");
  }
  delay(STAGE_MS);

  // Stage 4: FULL ACTIVE (WiFi + Firebase upload @ ~1Hz)
  Serial.println("Stage 4: FULL ACTIVE (WiFi + Firebase)");
  if (!wifiOnAndConnect()) {
    Serial.println("WiFi failed to connect (Stage 4)");
  }

  uint32_t t4 = millis();
  uint32_t lastUpload = 0;
  while (millis() - t4 < STAGE_MS) {
    uint32_t now = millis();
    if (now - lastUpload >= UPLOAD_PERIOD_MS) {
      lastUpload = now;
      float dist_cm = getDistanceCM();
      sendToFirebase(dist_cm);
    }
    delay(5);
  }

  // Stage 5: DEEP SLEEP (12s)
  Serial.println("Stage 5: DEEP SLEEP (12s)");
  wifiOff();
  delay(100);

  esp_sleep_enable_timer_wakeup((uint64_t)STAGE_MS * 1000ULL); // ms -> us
  esp_deep_sleep_start();

#endif
}

// ==============================
// 10) ULTRASONIC DISTANCE (cm)
// ==============================
float getDistanceCM() {
  // Trigger pulse
  digitalWrite(TRIG_PIN, LOW);
  delayMicroseconds(2);
  digitalWrite(TRIG_PIN, HIGH);
  delayMicroseconds(10);
  digitalWrite(TRIG_PIN, LOW);

  // Timeout prevents long blocking if no echo
  unsigned long duration = pulseIn(ECHO_PIN, HIGH, 30000); // 30ms timeout
  if (duration == 0) return NAN;

  // Speed of sound ~ 0.034 cm/us, divide by 2 for round-trip
  return (duration * 0.034f) / 2.0f;
}

// ==============================
// 11) FIREBASE CALLBACK
// ==============================
void processData(AsyncResult &aResult) {
  if (!aResult.isResult()) return;

  if (aResult.isEvent()) {
    Firebase.printf("Event [%s] msg: %s code: %d\n",
      aResult.uid().c_str(),
      aResult.eventLog().message().c_str(),
      aResult.eventLog().code());
  }

  if (aResult.isDebug()) {
    Firebase.printf("Debug [%s] %s\n",
      aResult.uid().c_str(),
      aResult.debug().c_str());
  }

  if (aResult.isError()) {
    Firebase.printf("Error [%s] msg: %s code: %d\n",
      aResult.uid().c_str(),
      aResult.error().message().c_str(),
      aResult.error().code());
  }

  if (aResult.available()) {
    Firebase.printf("Payload [%s]: %s\n",
      aResult.uid().c_str(),
      aResult.c_str());
  }
}
