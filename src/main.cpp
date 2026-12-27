#include <Arduino.h>
#include "WiFiS3.h"
#include <ArduinoJson.h>
#include <ArduinoGraphics.h>
#include <Arduino_LED_Matrix.h>
#include "arduino_secrets.h"
#include "location_config.h"

#define FETCH_INTERVAL_MS (15UL * 60UL * 1000UL)
#define CLOUD_DURATION_MS  10000UL
#define CLOUD_FRAME_MS      400UL
#define CLOUD_FRAMES           4
#define BOLT_DURATION_MS    5000UL

char ssid[] = SECRET_SSID;
char pass[] = SECRET_PASS;

const char API_HOST[] = "api.open-meteo.com";
const char API_PATH[] =
    "/v1/forecast"
    "?latitude=" LATITUDE "&longitude=" LONGITUDE
    "&current=temperature_2m,weather_code"
    "&timezone=auto";

WiFiClient       client;
ArduinoLEDMatrix matrix;

// PV REST service (port 8090)
#define PV_HOST "192.168.178.72"
#define PV_PORT 8090

float temperature = 0.0f;
float pvPowerW    = 0.0f;   // current power in W
float pvTodayKwh  = 0.0f;   // energy produced today in kWh
unsigned long lastFetch = 0;

void connectWifi() {
    if (WiFi.status() == WL_NO_MODULE) {
        Serial.println("WiFi module not found!");
        while (true) {}
    }
    while (WiFi.status() != WL_CONNECTED) {
        Serial.print("Connecting to "); Serial.println(ssid);
        WiFi.begin(ssid, pass);
        delay(10000);
    }
    Serial.print("WiFi connected. IP: "); Serial.println(WiFi.localIP());
}

void fetchWeather() {
    Serial.println("\n=== Weather Data ===");
    if (WiFi.status() != WL_CONNECTED) connectWifi();

    if (!client.connect(API_HOST, 80)) {
        Serial.println("Connection failed.");
        return;
    }

    client.print("GET "); client.print(API_PATH); client.println(" HTTP/1.0");
    client.print("Host: "); client.println(API_HOST);
    client.println("Connection: close");
    client.println();

    unsigned long t = millis();
    while (!client.available()) {
        if (millis() - t > 10000) { Serial.println("Timeout."); client.stop(); return; }
    }

    while (client.available()) {
        String line = client.readStringUntil('\n');
        line.trim();
        if (line.length() == 0) break;
    }

    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, client);
    client.stop();

    if (err) { Serial.print("JSON error: "); Serial.println(err.c_str()); return; }

    JsonObject cur = doc["current"];
    temperature = cur["temperature_2m"].as<float>();

    Serial.print("Temperature:  "); Serial.print(temperature); Serial.println(" °C");
}

void fetchPv() {
    Serial.println("\n=== PV Data ===");
    if (WiFi.status() != WL_CONNECTED) connectWifi();

    if (!client.connect(PV_HOST, PV_PORT)) {
        Serial.println("PV connection failed.");
        return;
    }

    client.println("GET /api/summary HTTP/1.0");
    client.print("Host: "); client.println(PV_HOST);
    client.println("Connection: close");
    client.println();

    unsigned long t = millis();
    while (!client.available()) {
        if (millis() - t > 10000) { Serial.println("PV timeout."); client.stop(); return; }
    }

    while (client.available()) {
        String line = client.readStringUntil('\n');
        line.trim();
        if (line.length() == 0) break;
    }

    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, client);
    client.stop();

    if (err) { Serial.print("PV JSON error: "); Serial.println(err.c_str()); return; }

    // Fields of /api/summary: power_w, today_kwh
    pvPowerW   = doc["power_w"].as<float>();
    pvTodayKwh = doc["today_kwh"].as<float>();

    Serial.print("PV power:     "); Serial.print(pvPowerW);   Serial.println(" W");
    Serial.print("PV today:     "); Serial.print(pvTodayKwh); Serial.println(" kWh");
}

// ── LED Matrix ──────────────────────────────────────────────────────────────
//
// 12×8 matrix: LED(row,col) → bit 95-(row*12+col) in the 96-bit value
// frame[0]=bits 95-64, frame[1]=bits 63-32, frame[2]=bits 31-0
static void setPixel(uint32_t f[3], int col, int row, bool on) {
    if (col < 0 || col > 11 || row < 0 || row > 7) return;
    int bit = 95 - (row * 12 + col);
    int idx = 2 - bit / 32;
    int pos = bit % 32;
    if (on) f[idx] |=  (1UL << pos);
    else    f[idx] &= ~(1UL << pos);
}

// 4 animation frames: [0] cloud body, [1-3] rain drops moving downward
static uint32_t cloudFrames[CLOUD_FRAMES][3];

static void buildCloudFrames() {
    const int rainCols[] = { 2, 6, 9 };

     for (int fr = 0; fr < CLOUD_FRAMES; fr++) {
        cloudFrames[fr][0] = cloudFrames[fr][1] = cloudFrames[fr][2] = 0;

        // Cloud body (rows 0-4)
        setPixel(cloudFrames[fr], 4, 0, true);
        setPixel(cloudFrames[fr], 5, 0, true);
        for (int c = 3; c <= 6; c++) setPixel(cloudFrames[fr], c, 1, true);
        for (int c = 2; c <= 7; c++) setPixel(cloudFrames[fr], c, 2, true);
        for (int c = 1; c <= 9; c++) setPixel(cloudFrames[fr], c, 3, true);
        for (int c = 0; c <= 10; c++) setPixel(cloudFrames[fr], c, 4, true);
    }

    // Rain frames 1-3: drops move from row 5 → 7
    for (int drop = 0; drop < 3; drop++) {
        for (int row = 5; row <= 7; row++) {
            setPixel(cloudFrames[row - 4], rainCols[drop], row, true);
        }
    }
}

void showBolt(unsigned long durationMs) {
    static const int8_t rows[8][5] = {
        {6, 7, 8, -1, -1}, {5, 6, 7, -1, -1}, {4, 5, 6, -1, -1}, {3, 4, 5, 6, 7},
        {5, 6, 7, -1, -1}, {5, 6, -1, -1, -1}, {4, 5, -1, -1, -1}, {4, -1, -1, -1, -1}
    };
    uint32_t f[3] = {0, 0, 0};
    for (int r = 0; r < 8; r++)
        for (int i = 0; i < 5; i++)
            if (rows[r][i] >= 0) setPixel(f, rows[r][i], r, true);
    matrix.loadFrame(f);
    delay(durationMs);
}

void showCloud(unsigned long durationMs) {
    unsigned long start = millis();
    int frame = 0;
    while (millis() - start < durationMs) {
        uint32_t f[3];
        memcpy(f, cloudFrames[frame], sizeof(f));
        matrix.loadFrame(f);
        frame = (frame + 1) % CLOUD_FRAMES;
        delay(CLOUD_FRAME_MS);
    }
}

void scrollText(const char* text) {
    matrix.beginDraw();
    matrix.stroke(0xFFFFFFFF);
    matrix.textFont(Font_5x7);
    matrix.beginText(0, 1, 0xFFFFFF);
    matrix.print(text);
    matrix.endText();
    matrix.endDraw();
    delay(5000);

    matrix.beginDraw();
    matrix.stroke(0xFFFFFFFF);
    matrix.textScrollSpeed(100);
    matrix.textFont(Font_5x7);
    matrix.beginText(0, 1, 0xFFFFFF);
    matrix.print(text);
    matrix.endText(SCROLL_LEFT);
    matrix.endDraw();
}

void showWeatherDisplay() {
    char buf[24];

    showCloud(CLOUD_DURATION_MS);
    // Temperature as integer, e.g. "19C"
    snprintf(buf, sizeof(buf), "%dC", (int)lroundf(temperature));
    scrollText(buf);

    // PV: lightning bolt, then current power and today's yield, e.g. "850W 4.25kWh"
    showBolt(BOLT_DURATION_MS);
    char kwh[10];
    dtostrf(pvTodayKwh, 1, 2, kwh);
    snprintf(buf, sizeof(buf), "%dW %skWh", (int)lroundf(pvPowerW), kwh);
    scrollText(buf);
}

void setup() {
    Serial.begin(9600);
    unsigned long t = millis();
    while (!Serial && millis() - t < 5000) {}

    matrix.begin();
    buildCloudFrames();

    connectWifi();
    fetchWeather();
    fetchPv();
    lastFetch = millis();
}

void loop() {
    if (millis() - lastFetch >= FETCH_INTERVAL_MS) {
        fetchWeather();
        fetchPv();
        lastFetch = millis();
    }
    showWeatherDisplay();
}
