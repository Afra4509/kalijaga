/*
 * Monitoring Kualitas Air - ESP32-S3 + ADS1115
 * ------------------------------------------------------------
 * Wiring:
 *   ADS1115  VDD  -> 3V3        GND -> GND
 *            SCL  -> GPIO 9     SDA -> GPIO 8
 *            ADDR -> GND  (alamat I2C 0x48)
 *            A0   <- pH meter (pin A)
 *            A1   <- titik tengah pembagi: AO turbidity -- 10k -- A1 -- 10k -- GND
 *
 *   TDS Meter AO  -> ADS1115 A2 (maksimum 3.3 V)
 *   DS18B20 DQ    -> GPIO 4, resistor 4.7k dari DQ ke 3V3
 *   DS18B20 VDD   -> 3V3
 *   DS18B20 GND   -> GND
 *
 * Library:
 *   - Adafruit ADS1X15
 *   - OneWire
 *   - DallasTemperature
 *   - PubSubClient
 *   - ArduinoJson (v7)
 */

#include <Wire.h>
#include <Adafruit_ADS1X15.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include <math.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <time.h>
#include "config.h"

// ---------------- Pin & konfigurasi ----------------

#define I2C_SDA        8
#define I2C_SCL        9
#define ADS_ADDRESS    0x48
#define ONE_WIRE_PIN   4

#define CH_PH          0   // ADS1115 A0
#define CH_TURBIDITY   1   // ADS1115 A1

#define CH_TDS         2   // ADS1115 A2

#define SAMPLE_COUNT   10
#define READ_INTERVAL  2000

// Kalibrasi pH
const float PH_SLOPE  = 3.5;
const float PH_OFFSET = 0.0;

// Suhu cadangan jika DS18B20 tidak terbaca
const float DEFAULT_TEMPERATURE = 25.0;

// ---------------- Objek ----------------

Adafruit_ADS1115 ads;
OneWire oneWire(ONE_WIRE_PIN);
DallasTemperature ds18b20(&oneWire);

bool adsReady = false;
unsigned long lastRead = 0;
WiFiClientSecure tls;
PubSubClient mqtt(tls);
const char telemetryTopic[] = "kalisentinel/node/HULU";

void serviceMqtt() {
  if (WiFi.status() != WL_CONNECTED || time(nullptr) < 1704067200) return;
  if (mqtt.connected()) {
    mqtt.loop();
    return;
  }
  static unsigned long lastAttempt = 0;
  if (lastAttempt && millis() - lastAttempt < 10000) return;
  lastAttempt = millis();
  String clientId = "hulu-" + WiFi.macAddress();
  if (mqtt.connect(clientId.c_str(), MQTT_USERNAME, MQTT_PASSWORD)) {
    Serial.println("MQTT terhubung");
  } else {
    Serial.printf("MQTT gagal, status %d\n", mqtt.state());
  }
}

void publishReading(float temperature, float ph, float tds, float turbidity) {
  static unsigned long lastPublish = 0;
  if (!mqtt.connected() || (lastPublish && millis() - lastPublish < 5000)) return;
  time_t now = time(nullptr);
  struct tm utc;
  gmtime_r(&now, &utc);
  char timestamp[24];
  strftime(timestamp, sizeof(timestamp), "%Y-%m-%dT%H:%M:%SZ", &utc);
  JsonDocument doc;
  doc["node_id"] = "HULU";
  doc["timestamp"] = timestamp;
  doc["temperature_c"] = nullptr;
  doc["ph"] = nullptr;
  doc["tds_ppm_est"] = nullptr;
  doc["turbidity_ntu"] = nullptr;
  doc["water_level_cm"] = nullptr;
  if (isfinite(temperature)) doc["temperature_c"] = temperature;
  if (isfinite(ph)) doc["ph"] = ph;
  if (isfinite(tds)) doc["tds_ppm_est"] = tds;
  if (isfinite(turbidity)) doc["turbidity_ntu"] = turbidity;
  char payload[384];
  serializeJson(doc, payload, sizeof(payload));
  lastPublish = millis();
  Serial.println(mqtt.publish(telemetryTopic, payload) ? "MQTT publish OK" : "MQTT publish gagal");
}

// ---------------- Fungsi bantu ----------------

// Baca tegangan rata-rata ADS1115
float readVoltage(uint8_t channel) {

  float total = 0;

  for (int i = 0; i < SAMPLE_COUNT; i++) {

    int16_t raw = ads.readADC_SingleEnded(channel);

    // VDD ADS1115 = 3.3 V. Tolak sampel di luar tegangan kerja atau jenuh.
    float volts = ads.computeVolts(raw);
    if (raw == 32767 || volts > 3.3f) return NAN;
    total += volts;

    delay(5);
  }

  return total / SAMPLE_COUNT;
}

// Baca suhu DS18B20
float readTemperature() {

  ds18b20.requestTemperatures();

  float t = ds18b20.getTempCByIndex(0);

  if (t == DEVICE_DISCONNECTED_C || t < -55 || t > 125) {
    return NAN;
  }

  return t;
}

// Konversi tegangan ke pH
float voltageToPH(float voltage) {

  return PH_SLOPE * voltage + PH_OFFSET;
}

// Konversi tegangan ke NTU
float voltageToNTU(float voltage) {

  if (voltage < 2.5) return 3000.0;

  float ntu =
    -1120.4 * voltage * voltage
    + 5742.3 * voltage
    - 4352.9;

  return ntu < 0 ? 0 : ntu;
}

// Konversi tegangan ke TDS dengan kompensasi suhu
float voltageToTDS(float voltage, float temperature) {

  float compensationCoefficient =
    1.0 + 0.02 * (temperature - 25.0);

  float v = voltage / compensationCoefficient;

  float tds =
    (133.42 * v * v * v
    - 255.86 * v * v
    + 857.39 * v) * 0.5;

  return tds < 0 ? 0 : tds;
}

// Status pH
String phStatus(float ph) {

  if (ph < 6.5) return "Asam";
  if (ph > 8.5) return "Basa";

  return "Normal";
}

// Status TDS
String tdsStatus(float tds) {

  if (tds < 300) return "Baik";
  if (tds < 600) return "Cukup";
  if (tds < 900) return "Buruk";

  return "Tidak layak";
}

// Status turbidity
String turbidityStatus(float ntu) {

  if (ntu <= 5) return "Jernih";
  if (ntu <= 50) return "Agak keruh";

  return "Keruh";
}

// ---------------- Setup ----------------

void setup() {

  Serial.begin(115200);

  delay(500);

  Serial.println("\n=== Monitoring Kualitas Air ===");

  // Initialize I2C
  Wire.begin(I2C_SDA, I2C_SCL);

  // Initialize ADS1115
  adsReady = ads.begin(ADS_ADDRESS, &Wire);

  if (!adsReady) {

    Serial.println(
      "ERROR: ADS1115 tidak terdeteksi! Cek wiring SDA/SCL/ADDR."
    );

  } else {

    ads.setGain(GAIN_ONE);

    Serial.println("ADS1115 OK");
  }

  // Initialize DS18B20
  ds18b20.begin();

  Serial.print("DS18B20 terdeteksi: ");

  Serial.println(ds18b20.getDeviceCount());

  Serial.println("TDS menggunakan ADS1115 A2");
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  configTime(0, 0, "pool.ntp.org", "time.google.com");
  tls.setCACert(MQTT_CA_CERT);
  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setBufferSize(512);
}

// ---------------- Loop ----------------

void loop() {
  serviceMqtt();
  if (millis() - lastRead < READ_INTERVAL) return;

  lastRead = millis();

  // --- Suhu DS18B20 ---

  float temperature = readTemperature();

  bool tempValid = !isnan(temperature);

  float tempForCompensation =
    tempValid ? temperature : DEFAULT_TEMPERATURE;

  Serial.println("----------------------------------------");

  if (tempValid) {

    Serial.printf(
      "Suhu      : %.2f C\n",
      temperature
    );

  } else {

    Serial.printf(
      "Suhu      : tidak terbaca (pakai %.1f C)\n",
      DEFAULT_TEMPERATURE
    );
  }

  if (!adsReady) {
    Serial.println("ADS1115 tidak siap. TDS, pH, dan turbidity dilewati.");
    publishReading(temperature, NAN, NAN, NAN);
    return;
  }

  float vTDS = readVoltage(CH_TDS);
  float tds = NAN, ph = NAN, ntu = NAN;
  if (isnan(vTDS)) {
    Serial.println("TDS       : tegangan A2 di luar rentang");
  } else if (vTDS <= 0.0f) {
    Serial.println("TDS       : A2 terbaca 0 V. Periksa AO dan nilai simulasi.");
  } else if (tempForCompensation <= -25.0f) {
    Serial.println("TDS       : suhu di luar rentang rumus kompensasi");
  } else {
    tds = voltageToTDS(vTDS, tempForCompensation);
    Serial.printf("TDS       : %.0f ppm (%.3f V, A2) -> %s\n",
                  tds, vTDS, tdsStatus(tds).c_str());
  }

  float vPH = readVoltage(CH_PH);
  if (isnan(vPH)) {
    Serial.println("pH        : tegangan A0 di luar rentang");
  } else {
    ph = voltageToPH(vPH);
    Serial.printf("pH        : %.2f (%.3f V, A0) -> %s\n",
                  ph, vPH, phStatus(ph).c_str());
  }

  // Dua resistor sama besar membagi tegangan AO menjadi setengah pada A1.
  float vA1 = readVoltage(CH_TURBIDITY);
  float vSensor = 2.0f * vA1;
  if (isnan(vA1) || vSensor > 5.0f) {
    Serial.println("Turbidity : pembacaan A1 di luar rentang. Periksa pembagi 10k/10k.");
  } else {
    ntu = voltageToNTU(vSensor);
    Serial.printf("Turbidity : %.1f NTU (A1 %.3f V, sensor %.3f V) -> %s\n",
                  ntu, vA1, vSensor, turbidityStatus(ntu).c_str());
  }
  publishReading(temperature, ph, tds, ntu);
}
