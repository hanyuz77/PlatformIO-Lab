
#define ENABLE_USER_AUTH
#define ENABLE_DATABASE

#include <Arduino.h>
#include <WiFi.h>
#include <esp_bt.h>
#include <WiFiClientSecure.h>
#include <FirebaseClient.h>
#include <esp_sleep.h>

// --------------------
// Logging (set 0 for final power measurement)
// --------------------
#define ENABLE_LOGS 1
#if ENABLE_LOGS
  #define LOG(...)   Serial.printf(__VA_ARGS__)
  #define LOGLN(x)   Serial.println(x)
#else
  #define LOG(...)
  #define LOGLN(x)
#endif

// --------------------
// 1) PINS
// --------------------
const int TRIG_PIN = D4; // Trigger
const int ECHO_PIN = D5; // Echo


const int SENSOR_PWR_PIN = -1;

// --------------------
// 2) WIFI / FIREBASE CREDS (FILL THESE)
// --------------------
const char* WIFI_SSID = "UW MPSK";
const char* WIFI_PASS = "";

UserAuth user_auth(
  "",            
  "janicezhy77@gmail.com",
  ""                
);

const char* DATABASE_URL = "https://esp-project-e2e7b-default-rtdb.firebaseio.com";

// --------------------
// 3) FIREBASE OBJECTS
// --------------------
FirebaseApp app;
WiFiClientSecure ssl_client;
using AsyncClient = AsyncClientClass;
AsyncClient async_client(ssl_client);
RealtimeDatabase Database;

// --------------------
// 4) POLICY PARAMETERS (tune these)
// --------------------
// Occupancy thresholds with hysteresis
static const float OCCUPIED_ENTER_CM = 45.0f;  // becomes occupied when dist < this
static const float OCCUPIED_EXIT_CM  = 55.0f;  // becomes unoccupied when dist > this

// Movement threshold (only used if movement uploads enabled)
static const float MOVE_DELTA_CM = 10.0f;

// Median sampling
static const uint8_t SAMPLES_PER_WAKE = 3;     // median-of-3

// Sleep schedule (adaptive)
static const uint32_t SLEEP_SHORT_S = 5;       // after activity/state change
static const uint32_t SLEEP_LONG_S  = 120;     // default idle interval (2 min)
static const uint32_t SLEEP_MAX_S   = 600;     // long idle interval (10 min)

// Upload rules
static const uint32_t MIN_UPLOAD_GAP_MS = 120000;  // min 2 minutes between uploads (same boot)
static const uint32_t WIFI_CONNECT_TIMEOUT_MS = 6000; // recommended ~6s

// Optional movement uploads (set to 1 if you want extra events)
#define UPLOAD_MOVEMENT_EVENTS 0

// --------------------
// 5) RTC STATE (persists across deep sleep resets)
// --------------------
RTC_DATA_ATTR float    lastDist = NAN;
RTC_DATA_ATTR bool     lastOccupied = false;
RTC_DATA_ATTR uint32_t idleStreak = 0;
RTC_DATA_ATTR uint64_t bootCount = 0;
RTC_DATA_ATTR uint32_t lastUploadMs_mod = 0; // millis() based throttle within a boot

// --------------------
// 6) Forward Declarations
// --------------------
void processData(AsyncResult &aResult);

void  wifiOff();
bool  wifiOnAndConnect(uint32_t timeout_ms);

bool  firebaseInitIfNeeded();
bool  uploadEvent(float dist_cm, bool occupied, const char* reason);

float readDistanceCM_once();
float readDistanceCM_median3();

bool  computeOccupiedWithHysteresis(float dist_cm);
bool  movementDetected(float dist_cm);

void  goToDeepSleepSeconds(uint32_t seconds);

// --------------------
// 7) WiFi Helpers
// --------------------
void wifiOff() {
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  btStop(); // reduces background radio current
}

bool wifiOnAndConnect(uint32_t timeout_ms) {
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);

  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && (millis() - t0) < timeout_ms) {
    delay(100);
  }
  return (WiFi.status() == WL_CONNECTED);
}

// --------------------
// 8) Firebase Helpers
// --------------------
bool firebaseInitIfNeeded() {
  ssl_client.setInsecure();          // for class lab convenience
  ssl_client.setHandshakeTimeout(5);

  static bool initialized = false;
  if (!initialized) {
    initializeApp(async_client, app, getAuth(user_auth), processData, "authTask");
    app.getApp<RealtimeDatabase>(Database);
    Database.url(DATABASE_URL);
    initialized = true;
  }
  return true;
}

bool uploadEvent(float dist_cm, bool occupied, const char* reason) {
  // Throttle within the same boot
  uint32_t nowMs = millis();
  if (nowMs - lastUploadMs_mod < MIN_UPLOAD_GAP_MS) return false;

  // Turn on WiFi only for upload
  if (!wifiOnAndConnect(WIFI_CONNECT_TIMEOUT_MS)) {
    wifiOff();
    return false;
  }

  firebaseInitIfNeeded();

  // Let auth progress briefly (keep short to save power)
  uint32_t t0 = millis();
  while (!app.ready() && (millis() - t0) < 3000) {
    app.loop();
    delay(5);
  }
  if (!app.ready()) {
    wifiOff();
    return false;
  }

  // Write compact payload
  app.loop();
  Database.set<float>(async_client, "/event/distance_cm", dist_cm, processData);
  Database.set<bool>(async_client, "/event/occupied", occupied, processData);
  Database.set<String>(async_client, "/event/reason", String(reason), processData);

  bootCount++;
  Database.set<uint64_t>(async_client, "/event/bootCount", bootCount, processData);

  // Drain async briefly
  uint32_t t1 = millis();
  while (millis() - t1 < 150) {
    app.loop();
    delay(5);
  }

  lastUploadMs_mod = nowMs;
  wifiOff();
  return true;
}

// --------------------
// 9) Ultrasonic Helpers
// --------------------
float readDistanceCM_once() {
  digitalWrite(TRIG_PIN, LOW);
  delayMicroseconds(2);
  digitalWrite(TRIG_PIN, HIGH);
  delayMicroseconds(10);
  digitalWrite(TRIG_PIN, LOW);

  unsigned long duration = pulseIn(ECHO_PIN, HIGH, 30000); // 30ms timeout
  if (duration == 0) return NAN;

  return (duration * 0.034f) / 2.0f;
}

static void sort3(float &a, float &b, float &c) {
  if (a > b) { float t=a; a=b; b=t; }
  if (b > c) { float t=b; b=c; c=t; }
  if (a > b) { float t=a; a=b; b=t; }
}

float readDistanceCM_median3() {
  float a = readDistanceCM_once(); delay(15);
  float b = readDistanceCM_once(); delay(15);
  float c = readDistanceCM_once();

  // Fallbacks if NAN occurs
  if (isnan(a) && !isnan(b)) return b;
  if (isnan(b) && !isnan(a)) return a;
  if (isnan(c) && !isnan(b)) return b;
  if (isnan(a) && isnan(b) && !isnan(c)) return c;
  if (isnan(a) && isnan(b) && isnan(c)) return NAN;

  sort3(a,b,c);
  return b;
}

// --------------------
// 10) Occupancy & Movement Logic
// --------------------
bool computeOccupiedWithHysteresis(float dist_cm) {
  bool occupied = lastOccupied;

  if (!isnan(dist_cm)) {
    if (!lastOccupied && dist_cm < OCCUPIED_ENTER_CM) occupied = true;
    if ( lastOccupied && dist_cm > OCCUPIED_EXIT_CM ) occupied = false;
  }

  return occupied;
}

bool movementDetected(float dist_cm) {
  if (isnan(dist_cm)) return false;
  if (isnan(lastDist)) return true; // first valid reading counts as "movement"
  return (fabsf(dist_cm - lastDist) > MOVE_DELTA_CM);
}

// --------------------
// 11) Deep Sleep
// --------------------
void goToDeepSleepSeconds(uint32_t seconds) {
  wifiOff();

  if (SENSOR_PWR_PIN != -1) {
    digitalWrite(SENSOR_PWR_PIN, LOW);
  }

  delay(30);
  esp_sleep_enable_timer_wakeup((uint64_t)seconds * 1000000ULL);
  esp_deep_sleep_start();
}

// --------------------
// 12) setup()
// --------------------
void setup() {
#if ENABLE_LOGS
  Serial.begin(115200);
  delay(50);
#endif

  pinMode(TRIG_PIN, OUTPUT);
  pinMode(ECHO_PIN, INPUT);
  digitalWrite(TRIG_PIN, LOW);

  if (SENSOR_PWR_PIN != -1) {
    pinMode(SENSOR_PWR_PIN, OUTPUT);
    digitalWrite(SENSOR_PWR_PIN, HIGH);
    delay(50);
  }

  wifiOff();

  LOGLN("=== Newest 24h Battery Policy Boot ===");
  LOG("bootCount=%llu  idleStreak=%lu  lastOccupied=%d  lastDist=%.2f\n",
      (unsigned long long)bootCount,
      (unsigned long)idleStreak,
      (int)lastOccupied,
      lastDist);
}

// --------------------
// 13) loop() — runs once per wake then sleeps
// --------------------
void loop() {
  // Take median distance sample
  float dist = readDistanceCM_median3();

  // Decide occupancy & movement
  bool occupied = computeOccupiedWithHysteresis(dist);
  bool moved = movementDetected(dist);
  bool occupancyChanged = (occupied != lastOccupied);

  // Upload policy
  bool didUpload = false;

  if (occupancyChanged) {
    didUpload = uploadEvent(dist, occupied, "occupancy_changed");
    idleStreak = 0;
  } else if (UPLOAD_MOVEMENT_EVENTS && occupied && moved) {
    didUpload = uploadEvent(dist, occupied, "movement_detected");
    idleStreak = 0;
  } else {
    idleStreak++;
  }

  // Update RTC state
  lastDist = dist;
  lastOccupied = occupied;

  // Adaptive sleep
  uint32_t sleepS;
  if (occupancyChanged || (occupied && moved)) {
    sleepS = SLEEP_SHORT_S;
  } else {
    sleepS = (idleStreak > 10) ? SLEEP_MAX_S : SLEEP_LONG_S;
  }

  LOG("dist=%.2f cm  occupied=%d moved=%d changed=%d idleStreak=%lu didUpload=%d sleep=%lus\n",
      dist, (int)occupied, (int)moved, (int)occupancyChanged,
      (unsigned long)idleStreak, (int)didUpload, (unsigned long)sleepS);

  goToDeepSleepSeconds(sleepS);
}

// --------------------
// 14) Firebase callback
// --------------------
void processData(AsyncResult &aResult) {
  if (!aResult.isResult()) return;

#if ENABLE_LOGS
  if (aResult.isError()) {
    Firebase.printf("Error [%s] msg: %s code: %d\n",
      aResult.uid().c_str(),
      aResult.error().message().c_str(),
      aResult.error().code());
  }
#endif
}
