/*
 * Monitoring Kualitas Air - ESP32-S3 + ADS1115 + MQTT
 * Wiring retained: ADS1115 SDA=GPIO8, SCL=GPIO9, ADDR=GND (0x48),
 * pH=A0, turbidity divider=A1, TDS/test input=A2; DS18B20 DQ=GPIO4.
 * MQTT/Wi-Fi credentials and broker CA are in mqtt_config.h.
 */
#include <Wire.h>
#include <Adafruit_ADS1X15.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <time.h>
#include <math.h>
#include <string.h>
#include "mqtt_config.h"

#define I2C_SDA        8
#define I2C_SCL        9
#define ADS_ADDRESS    0x48
#define ONE_WIRE_PIN   4
#define CH_PH          0
#define CH_TURBIDITY   1
#define CH_TDS         2
#define SAMPLE_COUNT   10
#define READ_INTERVAL  5000UL
#define WIFI_RETRY_MS  15000UL
#define MQTT_RETRY_MS  10000UL
#define MQTT_TOPIC     "kalisentinel/node/HULU"
#define NODE_ID        "HULU"

const float PH_SLOPE = 3.5f;
const float PH_OFFSET = 0.0f;
const float DEFAULT_TEMPERATURE = 25.0f;

Adafruit_ADS1115 ads;
OneWire oneWire(ONE_WIRE_PIN);
DallasTemperature ds18b20(&oneWire);
WiFiClientSecure secureClient;
PubSubClient mqtt(secureClient);

bool adsReady = false;
bool wifiAttempted = false;
bool ntpStarted = false;
bool ntpReadyLogged = false;
bool missingConfigLogged = false;
unsigned long lastRead = 0;
unsigned long lastWifiAttempt = 0;
unsigned long lastMqttAttempt = 0;
bool previousWifiConnected = false;

float latestPH = NAN;
float latestTemperature = NAN;
float latestTurbidity = NAN;
float latestTdsPpm = NAN;
time_t latestMeasurementEpoch = 0;

float readVoltage(uint8_t channel) {
  float total = 0.0f;
  for (int i = 0; i < SAMPLE_COUNT; ++i) {
    int16_t raw = ads.readADC_SingleEnded(channel);
    float volts = ads.computeVolts(raw);
    if (raw == 32767 || volts > 3.3f || volts < 0.0f) return NAN;
    total += volts;
    delay(5);
  }
  return total / SAMPLE_COUNT;
}

float readTemperature() {
  ds18b20.requestTemperatures();
  float t = ds18b20.getTempCByIndex(0);
  if (t == DEVICE_DISCONNECTED_C || t < -55.0f || t > 125.0f) return NAN;
  return t;
}

float voltageToPH(float voltage) { return PH_SLOPE * voltage + PH_OFFSET; }

float voltageToNTU(float voltage) {
  if (voltage < 2.5f) return 3000.0f;
  float ntu = -1120.4f * voltage * voltage + 5742.3f * voltage - 4352.9f;
  return ntu < 0.0f ? 0.0f : ntu;
}

float voltageToTDS(float voltage, float temperature) {
  float compensation = 1.0f + 0.02f * (temperature - 25.0f);
  float v = voltage / compensation;
  float tds = (133.42f * v * v * v - 255.86f * v * v + 857.39f * v) * 0.5f;
  return tds < 0.0f ? 0.0f : tds;
}

String phStatus(float ph) {
  if (ph < 6.5f) return "Asam";
  if (ph > 8.5f) return "Basa";
  return "Normal";
}
String tdsStatus(float tds) {
  if (tds < 300.0f) return "Baik";
  if (tds < 600.0f) return "Cukup";
  if (tds < 900.0f) return "Buruk";
  return "Tidak layak";
}
String turbidityStatus(float ntu) {
  if (ntu <= 5.0f) return "Jernih";
  if (ntu <= 50.0f) return "Agak keruh";
  return "Keruh";
}

bool configurationReady() {
  return strcmp(WIFI_SSID, "YOUR_WIFI_SSID") != 0 &&
         strcmp(MQTT_HOST, "YOUR_MQTT_HOST") != 0 &&
         strstr(MQTT_CA_CERT, "PASTE_BROKER_CA_PEM_HERE") == NULL;
}

bool clockIsValid() { return time(nullptr) > 1700000000; }

String isoTimestamp(time_t epoch) {
  if (epoch <= 1700000000) return "";
  struct tm utc;
  gmtime_r(&epoch, &utc);
  char out[25];
  if (strftime(out, sizeof(out), "%Y-%m-%dT%H:%M:%SZ", &utc) == 0) return "";
  return String(out);
}

String jsonNumber(float value, uint8_t decimals) {
  if (isnan(value) || isinf(value)) return "null";
  return String(value, (unsigned int)decimals);
}

String createPayload() {
  String stamp = isoTimestamp(latestMeasurementEpoch);
  String json;
  json.reserve(256);
  json = "{\"node_id\":\"HULU\",\"timestamp\":";
  json += stamp.length() ? String("\"") + stamp + "\"" : "null";
  json += ",\"ph\":" + jsonNumber(latestPH, 2);
  json += ",\"temperature_c\":" + jsonNumber(latestTemperature, 2);
  json += ",\"turbidity_ntu\":" + jsonNumber(latestTurbidity, 1);
  json += ",\"tds_ppm_est\":" + jsonNumber(latestTdsPpm, 0);
  json += ",\"water_level_cm\":null}";
  return json;
}

void serviceNetwork() {
  unsigned long now = millis();
  bool wifiConnected = WiFi.status() == WL_CONNECTED;

  if (wifiConnected != previousWifiConnected) {
    Serial.println(wifiConnected ? "Wi-Fi: terhubung" : "Wi-Fi: terputus");
    previousWifiConnected = wifiConnected;
    if (!wifiConnected) {
      ntpStarted = false;
      ntpReadyLogged = false;
    }
  }

  if (!configurationReady()) {
    if (!missingConfigLogged) {
      Serial.println("Wi-Fi/MQTT belum dicoba: isi placeholder di mqtt_config.h (termasuk CA PEM).");
      missingConfigLogged = true;
    }
    return;
  }

  if (!wifiConnected && (!wifiAttempted || now - lastWifiAttempt >= WIFI_RETRY_MS)) {
    wifiAttempted = true;
    lastWifiAttempt = now;
    Serial.println("Wi-Fi: mencoba koneksi...");
    WiFi.mode(WIFI_STA);
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  }
  if (!wifiConnected) return;

  if (!ntpStarted) {
    configTime(0, 0, "pool.ntp.org", "time.nist.gov");
    ntpStarted = true;
    Serial.println("Waktu: sinkronisasi NTP dimulai (UTC)");
  }
  if (!clockIsValid()) return;
  if (!ntpReadyLogged) {
    ntpReadyLogged = true;
    Serial.println("Waktu: tersinkron; validasi sertifikat TLS aktif");
  }

  if (mqtt.connected()) {
    mqtt.loop();
  } else if (now - lastMqttAttempt >= MQTT_RETRY_MS || lastMqttAttempt == 0) {
    lastMqttAttempt = now;
    Serial.printf("MQTT: menghubungkan ke %s:%d...\n", MQTT_HOST, MQTT_PORT);
    bool connected = mqtt.connect(NODE_ID, MQTT_USERNAME, MQTT_PASSWORD);
    if (connected) {
      Serial.println("MQTT: terhubung");
    } else {
      Serial.printf("MQTT: koneksi gagal, state=%d; coba lagi berkala\n", mqtt.state());
    }
  }
}

void acquireAndPrint() {
  latestMeasurementEpoch = time(nullptr);
  latestTemperature = readTemperature();
  latestPH = NAN;
  latestTurbidity = NAN;
  latestTdsPpm = NAN;

  Serial.println("----------------------------------------");
  if (!isnan(latestTemperature)) {
    Serial.printf("Suhu      : %.2f C\n", latestTemperature);
  } else {
    Serial.printf("Suhu      : tidak terbaca (pakai %.1f C)\n", DEFAULT_TEMPERATURE);
  }

  if (!adsReady) {
    Serial.println("ADS1115 tidak siap. TDS, pH, dan turbidity dilewati.");
    return;
  }

  float vTDS = readVoltage(CH_TDS);
  if (isnan(vTDS)) {
    Serial.println("TDS       : tegangan A2 di luar rentang");
  } else if (vTDS <= 0.0f) {
    Serial.println("TDS       : A2 terbaca 0 V. Periksa AO dan nilai simulasi.");
  } else {
    float tempForCompensation = isnan(latestTemperature) ? DEFAULT_TEMPERATURE : latestTemperature;
    if (tempForCompensation <= -25.0f) {
      Serial.println("TDS       : suhu di luar rentang rumus kompensasi");
    } else {
      latestTdsPpm = voltageToTDS(vTDS, tempForCompensation);
      Serial.printf("TDS       : %.0f ppm (%.3f V, A2) -> %s\n",
                    latestTdsPpm, vTDS, tdsStatus(latestTdsPpm).c_str());
    }
  }

  float vPH = readVoltage(CH_PH);
  if (isnan(vPH)) {
    Serial.println("pH        : tegangan A0 di luar rentang");
  } else {
    latestPH = voltageToPH(vPH);
    Serial.printf("pH        : %.2f (%.3f V, A0) -> %s\n",
                  latestPH, vPH, phStatus(latestPH).c_str());
  }

  float vA1 = readVoltage(CH_TURBIDITY);
  float vSensor = 2.0f * vA1;
  if (isnan(vA1) || vSensor > 5.0f) {
    Serial.println("Turbidity : pembacaan A1 di luar rentang. Periksa pembagi 10k/10k.");
  } else {
    latestTurbidity = voltageToNTU(vSensor);
    Serial.printf("Turbidity : %.1f NTU (A1 %.3f V, sensor %.3f V) -> %s\n",
                  latestTurbidity, vA1, vSensor, turbidityStatus(latestTurbidity).c_str());
  }
}

void publishLatest() {
  if (!mqtt.connected()) {
    Serial.println("MQTT publish: dilewati (broker belum terhubung); pembacaan sensor tetap berjalan.");
    return;
  }
  String payload = createPayload();
  bool ok = mqtt.publish(MQTT_TOPIC, payload.c_str());
  if (ok) {
    Serial.printf("MQTT publish OK: %s (%u byte)\n", MQTT_TOPIC, (unsigned)payload.length());
  } else {
    Serial.printf("MQTT publish gagal: %s\n", MQTT_TOPIC);
  }
}

void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println("\n=== Monitoring Kualitas Air ===");

  Wire.begin(I2C_SDA, I2C_SCL);
  adsReady = ads.begin(ADS_ADDRESS, &Wire);
  if (!adsReady) {
    Serial.println("ERROR: ADS1115 tidak terdeteksi! Cek wiring SDA/SCL/ADDR.");
  } else {
    ads.setGain(GAIN_ONE);
    Serial.println("ADS1115 OK");
  }

  ds18b20.begin();
  Serial.print("DS18B20 terdeteksi: ");
  Serial.println(ds18b20.getDeviceCount());
  Serial.println("TDS menggunakan ADS1115 A2");

  WiFi.persistent(false);
  secureClient.setCACert(MQTT_CA_CERT);
  secureClient.setTimeout(2000);
  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setSocketTimeout(2);
  mqtt.setKeepAlive(30);
  mqtt.setBufferSize(512);
}

void loop() {
  unsigned long now = millis();
  bool measurementDue = now - lastRead >= READ_INTERVAL;
  if (measurementDue) {
    lastRead = now;
    acquireAndPrint();
  }

  // Koneksi dijalankan terpisah dari akuisisi agar sensor tetap dibaca saat offline.
  serviceNetwork();

  if (measurementDue) publishLatest();
}
