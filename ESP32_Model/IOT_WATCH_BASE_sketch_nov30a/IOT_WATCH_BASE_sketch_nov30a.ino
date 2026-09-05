#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7735.h>

#include <MAX30105.h>
#include "spo2_algorithm.h"

#include <TinyGPSPlus.h>
#include <HardwareSerial.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>   // for polygon JSON

// ---------- CUSTOM COLORS ----------
#define COLOR_DARKGREY 0x4208  // 16-bit RGB565 dark grey

// ---------------- TFT PINS ----------------
#define TFT_CS   5
#define TFT_DC   2     // A0 pin
#define TFT_RST  4

Adafruit_ST7735 tft = Adafruit_ST7735(TFT_CS, TFT_DC, TFT_RST);

// --------------- MAX30102 -----------------
MAX30105 sensor;

#define BUFFER_SIZE 100
uint32_t irBuffer[BUFFER_SIZE];
uint32_t redBuffer[BUFFER_SIZE];

int32_t spo2;
int8_t validSPO2;
int32_t heartRate;
int8_t validHeartRate;

bool sensorFound = false;
bool heartSensorOn = false;

// --------------- GPS (GP-02) -------------
TinyGPSPlus gps;
HardwareSerial GPS_Serial(2);   // UART2

#define GPS_RX   16  // ESP32 RX2  (connect to GP-02 TX)
#define GPS_TX   17  // ESP32 TX2  (connect to GP-02 RX)
#define GPS_BAUD 9600

// --------------- TOUCH SENSOR (TTP223) -------------------
#define TOUCH_PIN 14  // SIG pin of TTP223 touch sensor
int currentScreen = 0; // 0 = home, 1 = attendance, 2 = HR, 3 = SOS
int lastTouchState = HIGH;
unsigned long lastTouchTime = 0;
const unsigned long touchDebounceDelay = 300; // ms (increased for touch sensor)

// SOS long-press detection
unsigned long sosTouchStart = 0;
bool sosSent = false;
bool touchCurrentlyActive = false;

// --------------- WIFI + SERVER ------------
const char* WIFI_SSID = "Yoga_5g1";
const char* WIFI_PASS = "yvs280919";
const char* SERVER_URL = "http://10.66.189.198:5000"; // Raspberry Pi IP + port
const char* DEVICE_ID  = "ESP01"; // unique device ID

// >>> STATIC IP CONFIG FOR ESP32 <<<
IPAddress local_IP(10, 66, 189, 40);      // ESP32 fixed IP
IPAddress gateway(10, 66, 189, 156);      // your router / gateway
IPAddress subnet(255, 255, 255, 0);       // subnet mask

// --------------- GEOFENCE POLYGON (DYNAMIC) ---------
#define MAX_POLY_POINTS 10

int polyCount = 0;                       // how many points loaded
double polyLat[MAX_POLY_POINTS];
double polyLon[MAX_POLY_POINTS];
bool zoneLoaded = false;

// --------------- TIMERS -------------------
unsigned long lastAttendanceMillis = 0;
// send attendance every 60s for stats (change to 10000UL for 10s while testing)
const unsigned long ATTENDANCE_INTERVAL = 60000UL;

// --------------- FORWARD DECLS ------------
void drawStatusBar();
void drawHomeStatic();
void drawAttendanceStatic();
void drawHeartStatic();
void drawSOSStatic();
void updateHeartData();
void readGPS();
void handleTouch();
void enableHeartSensor();
void disableHeartSensor();
bool pointInPolygon(double lat, double lon);
void sendAttendanceToServer(bool isPresent, double lat, double lon, int hr, int spo2);
void sendSOS(double lat, double lon, const char* msg);
void utcToIST(int utcHour, int utcMinute, int utcSecond,
              int &istHour, int &istMinute, int &istSecond);
void fetchPolygonFromServer();

// ---------- IST TIME CONVERSION ----------
void utcToIST(int utcHour, int utcMinute, int utcSecond,
              int &istHour, int &istMinute, int &istSecond) {
  long totalSeconds = utcHour * 3600L + utcMinute * 60L + utcSecond;
  long offsetSeconds = 5 * 3600L + 30 * 60L; // +5:30
  long localSeconds = totalSeconds + offsetSeconds;
  localSeconds = (localSeconds % (24L * 3600L) + 24L * 3600L) % (24L * 3600L);
  istHour = localSeconds / 3600L;
  istMinute = (localSeconds % 3600L) / 60L;
  istSecond = localSeconds % 60L;
}

// ------------- HEART SENSOR POWER ----------
void enableHeartSensor() {
  if (!sensorFound) return;
  if (heartSensorOn) return;

  sensor.wakeUp();
  sensor.setPulseAmplitudeRed(0x2F);
  sensor.setPulseAmplitudeIR(0x2F);
  heartSensorOn = true;
}

void disableHeartSensor() {
  if (!sensorFound) return;
  if (!heartSensorOn) return;

  sensor.setPulseAmplitudeRed(0x00);
  sensor.setPulseAmplitudeIR(0x00);
  sensor.shutDown();
  heartSensorOn = false;
}

// ------------- POINT IN POLYGON -----------
bool pointInPolygon(double lat, double lon) {
  if (polyCount < 3) {
    // no valid polygon loaded → treat as absent
    return false;
  }

  bool inside = false;
  for (int i = 0, j = polyCount - 1; i < polyCount; j = i++) {
    double xi = polyLat[i], yi = polyLon[i];
    double xj = polyLat[j], yj = polyLon[j];
    bool intersect = ((yi > lon) != (yj > lon)) &&
                     (lat < (xj - xi) * (lon - yi) / (yj - yi + 1e-12) + xi);
    if (intersect)
      inside = !inside;
  }
  return inside;
}

// ------------- GPS READ -------------------
void readGPS() {
  while (GPS_Serial.available() > 0) {
    char c = GPS_Serial.read();
    gps.encode(c);
  }
}

// ------------- WIFI + HTTP ----------------
void sendAttendanceToServer(bool isPresent, double lat, double lon, int hr, int spo2) {
  if (WiFi.status() != WL_CONNECTED) return;

  HTTPClient http;
  String url = String(SERVER_URL) + "/api/attendance";
  http.begin(url);
  http.addHeader("Content-Type", "application/json");

  String body = "{";
  body += "\"device_id\":\"" + String(DEVICE_ID) + "\",";
  body += "\"status\":\"" + String(isPresent ? "present" : "absent") + "\",";
  body += "\"lat\":" + String(lat, 6) + ",";
  body += "\"lon\":" + String(lon, 6) + ",";
  body += "\"heart_rate\":" + String(hr) + ",";
  body += "\"spo2\":" + String(spo2);
  body += "}";

  http.POST(body);
  http.end();
}

void sendSOS(double lat, double lon, const char* msg) {
  if (WiFi.status() != WL_CONNECTED) return;

  HTTPClient http;
  String url = String(SERVER_URL) + "/api/sos";
  http.begin(url);
  http.addHeader("Content-Type", "application/json");

  String body = "{";
  body += "\"device_id\":\"" + String(DEVICE_ID) + "\",";
  body += "\"lat\":" + String(lat, 6) + ",";
  body += "\"lon\":" + String(lon, 6) + ",";
  body += "\"message\":\"" + String(msg) + "\"";
  body += "}";

  http.POST(body);
  http.end();
}

// --------- FETCH POLYGON FROM SERVER ----------
void fetchPolygonFromServer() {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("Cannot fetch zone: WiFi not connected");
    zoneLoaded = false;
    polyCount = 0;
    return;
  }

  HTTPClient http;
  String url = String(SERVER_URL) + "/api/zone/" + DEVICE_ID;
  Serial.print("Fetching zone from: ");
  Serial.println(url);

  http.begin(url);
  int code = http.GET();
  if (code != 200) {
    Serial.print("Zone GET failed, code: ");
    Serial.println(code);
    zoneLoaded = false;
    polyCount = 0;
    http.end();
    return;
  }

  String payload = http.getString();
  http.end();

  Serial.println("Zone JSON:");
  Serial.println(payload);

  StaticJsonDocument<1024> doc;
  DeserializationError err = deserializeJson(doc, payload);
  if (err) {
    Serial.print("JSON parse error: ");
    Serial.println(err.c_str());
    zoneLoaded = false;
    polyCount = 0;
    return;
  }

  JsonArray poly = doc["polygon"].as<JsonArray>();
  if (poly.isNull() || poly.size() < 3) {
    Serial.println("Invalid polygon data");
    zoneLoaded = false;
    polyCount = 0;
    return;
  }

  polyCount = 0;
  for (JsonVariant v : poly) {
    if (!v.is<JsonArray>()) continue;
    JsonArray pt = v.as<JsonArray>();
    if (pt.size() < 2) continue;

    if (polyCount >= MAX_POLY_POINTS) break;

    double lat = pt[0].as<double>();
    double lon = pt[1].as<double>();
    polyLat[polyCount] = lat;
    polyLon[polyCount] = lon;
    polyCount++;
  }

  if (polyCount >= 3) {
    zoneLoaded = true;
    Serial.print("Loaded zone with points: ");
    Serial.println(polyCount);
  } else {
    zoneLoaded = false;
    Serial.println("Not enough points after parsing");
  }
}

// ------------- TOUCH SENSOR HANDLING ------------
void handleTouch() {
  int touchReading = digitalRead(TOUCH_PIN);
  
  // Touch sensors typically go LOW when touched (active LOW)
  bool touchDetected = (touchReading == LOW);

  // Detect touch press (falling edge)
  if (touchDetected && !touchCurrentlyActive) {
    touchCurrentlyActive = true;
    
    // Check debounce
    if (millis() - lastTouchTime > touchDebounceDelay) {
      lastTouchTime = millis();

      // Screen navigation (short touch)
      currentScreen = (currentScreen + 1) % 4;  // 0,1,2,3

      if (currentScreen == 2) {
        enableHeartSensor();
      } else {
        disableHeartSensor();
      }
      sosSent = false;

      tft.fillScreen(ST77XX_BLACK);
      drawStatusBar();
      if (currentScreen == 0)      drawHomeStatic();
      else if (currentScreen == 1) drawAttendanceStatic();
      else if (currentScreen == 2) drawHeartStatic();
      else if (currentScreen == 3) drawSOSStatic();
    }
  }
  
  // Touch release
  if (!touchDetected && touchCurrentlyActive) {
    touchCurrentlyActive = false;
    sosTouchStart = 0; // Reset SOS timer on release
  }

  // SOS long-press detection (only on SOS screen)
  if (currentScreen == 3 && touchDetected && !sosSent) {
    if (sosTouchStart == 0) {
      sosTouchStart = millis();
    } else if (millis() - sosTouchStart > 3000) { // 3 seconds hold
      double lat = gps.location.isValid() ? gps.location.lat() : 0.0;
      double lon = gps.location.isValid() ? gps.location.lng() : 0.0;
      sendSOS(lat, lon, "SOS button pressed");
      sosSent = true;
    }
  }
}

// ------------- STATUS BAR -----------------
void drawStatusBar() {
  // Top bar height ~14px, full width 128
  tft.fillRect(0, 0, 128, 14, ST77XX_BLACK);

  // Separator line
  tft.drawLine(0, 14, 128, 14, COLOR_DARKGREY);

  tft.setTextSize(1);
  tft.setCursor(2, 3);
  tft.setTextColor(ST77XX_WHITE);

  // Screen label
  if (currentScreen == 0)      tft.print("HOME");
  else if (currentScreen == 1) tft.print("ATT");
  else if (currentScreen == 2) tft.print("HR");
  else if (currentScreen == 3) tft.print("SOS");

  // WiFi indicator
  tft.setCursor(55, 3);
  if (WiFi.status() == WL_CONNECTED) {
    tft.setTextColor(ST77XX_GREEN);
    tft.print("Wi");
  } else {
    tft.setTextColor(ST77XX_RED);
    tft.print("Wi");
  }

  // GPS indicator
  tft.setCursor(70, 3);
  if (gps.location.isValid() && gps.satellites.isValid() && gps.satellites.value() >= 3) {
    tft.setTextColor(ST77XX_GREEN);
    tft.print("GPS");
  } else {
    tft.setTextColor(ST77XX_RED);
    tft.print("GPS");
  }

  // Tiny time HH:MM
  tft.setCursor(98, 3);
  tft.setTextColor(ST77XX_YELLOW);
  if (gps.time.isValid()) {
    int utcH = gps.time.hour();
    int utcM = gps.time.minute();
    int utcS = gps.time.second();
    int istH, istM, istS;
    utcToIST(utcH, utcM, utcS, istH, istM, istS);
    if (istH < 10) tft.print("0");
    tft.print(istH);
    tft.print(":");
    if (istM < 10) tft.print("0");
    tft.print(istM);
  } else {
    tft.print("--:--");
  }
}

// ------------- STATIC SCREENS -------------
void drawHomeStatic() {
  // Clear area below status bar (width 128, height 145)
  tft.fillRect(0, 15, 128, 145, ST77XX_BLACK);

  // Title
  tft.setTextSize(1);
  tft.setCursor(8, 18);
  tft.setTextColor(ST77XX_CYAN);
  tft.print("Worker Watch");

  // Card for time: x=8, w=112 (8px margin each side)
  tft.drawRoundRect(8, 35, 112, 60, 8, COLOR_DARKGREY);

  tft.setCursor(14, 40);
  tft.setTextColor(ST77XX_WHITE);
  tft.print("Time (IST)");
}

void drawAttendanceStatic() {
  tft.fillRect(0, 15, 128, 145, ST77XX_BLACK);
  tft.setTextSize(1);
  tft.setCursor(8, 18);
  tft.setTextColor(ST77XX_CYAN);
  tft.print("Attendance");

  // Status card
  tft.drawRoundRect(8, 35, 112, 40, 8, COLOR_DARKGREY);
  tft.setCursor(14, 40);
  tft.setTextColor(ST77XX_WHITE);
  tft.print("Status");

  // GPS card
  tft.drawRoundRect(8, 80, 112, 70, 8, COLOR_DARKGREY);
  tft.setCursor(14, 85);
  tft.setTextColor(ST77XX_WHITE);
  tft.print("GPS");
}

void drawHeartStatic() {
  tft.fillRect(0, 15, 128, 145, ST77XX_BLACK);
  tft.setTextSize(1);
  tft.setCursor(8, 18);
  tft.setTextColor(ST77XX_RED);
  tft.print("Heart & SpO2");

  // HR card
  tft.drawRoundRect(8, 35, 112, 40, 8, COLOR_DARKGREY);
  tft.setCursor(14, 40);
  tft.setTextColor(ST77XX_WHITE);
  tft.print("Heart Rate");

  // SpO2 card
  tft.drawRoundRect(8, 80, 112, 40, 8, COLOR_DARKGREY);
  tft.setCursor(14, 85);
  tft.setTextColor(ST77XX_WHITE);
  tft.print("SpO2");

  // Heart icon positioned inside HR card
  tft.fillCircle(104, 50, 5, ST77XX_RED);
  tft.fillCircle(112, 50, 5, ST77XX_RED);
  tft.fillTriangle(100, 53, 116, 53, 108, 65, ST77XX_RED);
}

void drawSOSStatic() {
  tft.fillRect(0, 15, 128, 145, ST77XX_BLACK);
  tft.setTextSize(1);
  tft.setCursor(8, 18);
  tft.setTextColor(ST77XX_MAGENTA);
  tft.print("SOS");

  tft.drawRoundRect(8, 35, 112, 70, 8, COLOR_DARKGREY);
  tft.setCursor(14, 40);
  tft.setTextColor(ST77XX_WHITE);
  tft.print("Touch & hold 3s");
  tft.setCursor(14, 55);
  tft.print("to send SOS with");
  tft.setCursor(14, 70);
  tft.print("current location.");
}

// ------------- HEART UPDATE ---------------
void updateHeartData() {
  if (!sensorFound || !heartSensorOn) return;

  int i = 0;
  while (i < BUFFER_SIZE) {
    readGPS();
    handleTouch();
    drawStatusBar();
    if (currentScreen != 2) {
      disableHeartSensor();
      return;
    }

    if (!sensor.available()) {
      sensor.check();
      delay(1);
      continue;
    }

    redBuffer[i] = sensor.getRed();
    irBuffer[i]  = sensor.getIR();
    sensor.nextSample();
    i++;
  }

  maxim_heart_rate_and_oxygen_saturation(
    irBuffer, BUFFER_SIZE,
    redBuffer,
    &spo2, &validSPO2,
    &heartRate, &validHeartRate
  );

  // HR card content area (inside 8,35,112,40)
  tft.fillRect(12, 50, 104, 20, ST77XX_BLACK);
  tft.setTextSize(2);
  tft.setCursor(14, 50);
  tft.setTextColor(ST77XX_GREEN);
  if (validHeartRate && heartRate > 30 && heartRate < 220) {
    tft.print(heartRate);
    tft.print(" bpm");
  } else {
    tft.print("-- bpm");
  }

  // SpO2 card content area (inside 8,80,112,40)
  tft.fillRect(12, 95, 104, 20, ST77XX_BLACK);
  tft.setCursor(14, 95);
  tft.setTextColor(ST77XX_CYAN);
  if (validSPO2 && spo2 > 70 && spo2 <= 100) {
    tft.print(spo2);
    tft.print(" %");
  } else {
    tft.print("-- %");
  }
}

// ------------- SETUP ----------------------
void setup() {
  Serial.begin(115200);
  Wire.begin();

  // TFT
  tft.initR(INITR_BLACKTAB);
  tft.setRotation(2);  // 180° portrait, 128x160
  tft.fillScreen(ST77XX_BLACK);
  tft.setTextColor(ST77XX_WHITE);
  tft.setTextSize(1);
  tft.setCursor(10, 30);
  tft.println("Worker Watch Booting...");
  
  // Touch Sensor (TTP223) - INPUT mode (no pullup needed, TTP223 has internal)
  pinMode(TOUCH_PIN, INPUT);

  // GPS (GP-02)
  GPS_Serial.begin(GPS_BAUD, SERIAL_8N1, GPS_RX, GPS_TX);

  // WiFi
  tft.setCursor(10, 45);
  tft.print("WiFi: ");

  if (!WiFi.config(local_IP, gateway, subnet)) {
    Serial.println("WiFi config failed");
  }

  WiFi.begin(WIFI_SSID, WIFI_PASS);

  int tries = 0;
  while (WiFi.status() != WL_CONNECTED && tries < 20) { // ~10 seconds
    delay(500);
    tft.print(".");
    tries++;
  }

  if (WiFi.status() == WL_CONNECTED) {
    tft.println("OK");
    Serial.print("WiFi connected, IP: ");
    Serial.println(WiFi.localIP());
  } else {
    tft.println("FAIL");
    Serial.println("WiFi connect failed");
  }

  // Fetch polygon from server
  fetchPolygonFromServer();
  tft.setCursor(10, 60);
  if (zoneLoaded) {
    tft.setTextColor(ST77XX_GREEN);
    tft.println("Zone OK");
  } else {
    tft.setTextColor(ST77XX_RED);
    tft.println("No Zone");
  }

  // MAX30102
  if (sensor.begin(Wire, I2C_SPEED_FAST)) {
    sensorFound = true;
    sensor.setup(60, 4, 2, 100, 411, 16384);
    sensor.setPulseAmplitudeRed(0x00);
    sensor.setPulseAmplitudeIR(0x00);
    sensor.shutDown();
    heartSensorOn = false;
  } else {
    sensorFound = false;
    tft.setCursor(10, 72);
    tft.setTextColor(ST77XX_WHITE);
    tft.println("MAX30102 NOT FOUND");
  }

  delay(1500);
  tft.fillScreen(ST77XX_BLACK);
  drawStatusBar();
  drawHomeStatic();
}

// ------------- LOOP -----------------------
void loop() {
  readGPS();
  handleTouch();
  drawStatusBar();

  // HOME SCREEN: show big time IST
  if (currentScreen == 0) {
    if (gps.time.isValid()) {
      int utcH = gps.time.hour();
      int utcM = gps.time.minute();
      int utcS = gps.time.second();
      int istH, istM, istS;
      utcToIST(utcH, utcM, utcS, istH, istM, istS);

      tft.fillRect(12, 55, 104, 35, ST77XX_BLACK);
      tft.setTextSize(3);
      tft.setCursor(16, 58);
      tft.setTextColor(ST77XX_YELLOW);

      if (istH < 10) tft.print("0");
      tft.print(istH);
      tft.print(":");
      if (istM < 10) tft.print("0");
      tft.print(istM);
    } else {
      tft.fillRect(12, 55, 104, 35, ST77XX_BLACK);
      tft.setTextSize(2);
      tft.setCursor(16, 60);
      tft.setTextColor(ST77XX_RED);
      tft.print("GPS...");
    }

    delay(200);
  }

  // ATTENDANCE SCREEN
  else if (currentScreen == 1) {
    tft.fillRect(12, 50, 104, 20, ST77XX_BLACK);
    tft.setTextSize(2);
    tft.setCursor(14, 50);

    if (!gps.location.isValid() || !gps.satellites.isValid() || gps.satellites.value() < 3) {
      tft.setTextColor(ST77XX_RED);
      tft.print("NO GPS");

      tft.fillRect(12, 95, 104, 50, ST77XX_BLACK);
      tft.setTextSize(1);
      tft.setCursor(14, 95);
      tft.setTextColor(ST77XX_RED);
      tft.println("Initializing...");
      tft.setCursor(14, 110);
      tft.setTextColor(ST77XX_WHITE);
      tft.println("Connecting to");
      tft.setCursor(14, 120);
      tft.println("satellites...");
    } else {
      double lat = gps.location.lat();
      double lon = gps.location.lng();
      bool inside = pointInPolygon(lat, lon);

      if (!zoneLoaded) {
        tft.setTextColor(ST77XX_YELLOW);
        tft.print("NO ZONE");
      } else if (inside) {
        tft.setTextColor(ST77XX_GREEN);
        tft.print("PRESENT");
      } else {
        tft.setTextColor(ST77XX_RED);
        tft.print("ABSENT");
      }

      // send snapshot to server every time we refresh attendance screen
      int hrSend = (validHeartRate ? heartRate : 0);
      int spSend = (validSPO2 ? spo2 : 0);
      sendAttendanceToServer(inside, lat, lon, hrSend, spSend);

      tft.fillRect(12, 95, 104, 50, ST77XX_BLACK);
      tft.setTextSize(1);
      tft.setCursor(14, 95);
      tft.setTextColor(ST77XX_WHITE);
      tft.print("Lat: ");
      tft.println(lat, 5);
      tft.setCursor(14, 107);
      tft.print("Lon: ");
      tft.println(lon, 5);
      tft.setCursor(14, 119);
      tft.print("Sats: ");
      tft.println((int)gps.satellites.value());
    }

    delay(250);
  }

  // HEART SCREEN
  else if (currentScreen == 2) {
    updateHeartData();
  }

  // SOS SCREEN
  else if (currentScreen == 3) {
    if (!sosSent) {
      tft.fillRect(12, 50, 104, 83, ST77XX_BLACK);
      tft.setTextSize(1);
      tft.setCursor(14, 55);
      tft.setTextColor(ST77XX_WHITE);
      tft.println("Touch & hold 3s");
      tft.setCursor(14, 68);
      tft.println("to send SOS with");
      tft.setCursor(14, 83);
      tft.println("GPS location.");
    } else {
      tft.fillRect(12, 50, 104, 60, ST77XX_BLACK);
      tft.setTextSize(1);
      tft.setCursor(14, 60);
      tft.setTextColor(ST77XX_GREEN);
      tft.println("SOS SENT!");
      tft.setCursor(14, 75);
      tft.setTextColor(ST77XX_WHITE);
      tft.println("Control room alerted.");
    }

    delay(150);
  }

  // PERIODIC ATTENDANCE (for background logging, even if not on ATT screen)
  if (millis() - lastAttendanceMillis > ATTENDANCE_INTERVAL) {
    lastAttendanceMillis = millis();
    if (gps.location.isValid()) {
      double lat = gps.location.lat();
      double lon = gps.location.lng();
      bool inside = pointInPolygon(lat, lon);
      int hr = (validHeartRate ? heartRate : 0);
      int sp = (validSPO2 ? spo2 : 0);
      sendAttendanceToServer(inside, lat, lon, hr, sp);
    }
  }
}
