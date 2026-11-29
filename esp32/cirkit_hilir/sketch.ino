/*
 * Monitoring Kualitas Air - ESP32-S3 + ADS1115 + MQTT
 * Wiring retained: ADS1115 SDA=GPIO8, SCL=GPIO9, ADDR=GND (0x48),
 * pH=A0, turbidity divider=A1, TDS/test input=A2; DS18B20 DQ=GPIO4.
 * MQTT/Wi-Fi credentials and broker CA are in mqtt_config.h.
 */
#include <Wire.h>
#include <Preferences.h>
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
#define NODE_ID        "HILIR"
#define MQTT_TOPIC     "kalisentinel/node/" NODE_ID
const int TRIG_PIN = 5;
const int ECHO_PIN = 18;
const float REFERENCE_HEIGHT_CM = 200.0f;

const float PH_SLOPE = 3.5f;
const float PH_OFFSET = 0.0f;
const float DEFAULT_TEMPERATURE = 25.0f;

OneWire oneWire(ONE_WIRE_PIN);
DallasTemperature ds18b20(&oneWire);
WiFiClientSecure secureClient;
PubSubClient mqtt(secureClient);

bool adsReady = false;
enum VoltageReadError : uint8_t { VOLTAGE_READ_OK, VOLTAGE_READ_I2C_ERROR, VOLTAGE_READ_RANGE_ERROR };
VoltageReadError lastVoltageReadError = VOLTAGE_READ_OK;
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
float latestTurbidityA1 = NAN;
const char *latestTurbidityFailure = "belum diukur";
float latestTdsPpm = NAN;
float latestWaterLevel = NAN;
time_t latestMeasurementEpoch = 0;

float readVoltage(uint8_t channel) {
  lastVoltageReadError = VOLTAGE_READ_OK;
  float total = 0.0f;
  for (int i = 0; i < SAMPLE_COUNT; ++i) {
    // Single-shot, AINx terhadap GND, rentang ±4.096 V, 128 sampel/detik.
    uint16_t config = 0x8383 | ((4 + channel) << 12);
    Wire.beginTransmission(ADS_ADDRESS);
    Wire.write(0x01);
    Wire.write(static_cast<uint8_t>(config >> 8));
    Wire.write(static_cast<uint8_t>(config));
    if (Wire.endTransmission() != 0) { lastVoltageReadError = VOLTAGE_READ_I2C_ERROR; return NAN; }
    delay(10);
    Wire.beginTransmission(ADS_ADDRESS);
    Wire.write(0x00);
    if (Wire.endTransmission() != 0) { lastVoltageReadError = VOLTAGE_READ_I2C_ERROR; return NAN; }
    if (Wire.requestFrom(static_cast<uint8_t>(ADS_ADDRESS), static_cast<size_t>(2)) != 2) { lastVoltageReadError = VOLTAGE_READ_I2C_ERROR; return NAN; }
    uint16_t highByteValue = Wire.read();
    int16_t raw = static_cast<int16_t>((highByteValue << 8) | Wire.read());
    float volts = raw * 0.000125f;
    if (raw == 32767 || volts > 3.3f || volts < 0.0f) { lastVoltageReadError = VOLTAGE_READ_RANGE_ERROR; return NAN; }
    total += volts;
    delay(5);
  }
  return total / SAMPLE_COUNT;
}

float readWaterLevel() {
  digitalWrite(TRIG_PIN, LOW);
  delayMicroseconds(2);
  digitalWrite(TRIG_PIN, HIGH);
  delayMicroseconds(10);
  digitalWrite(TRIG_PIN, LOW);
  unsigned long duration = pulseIn(ECHO_PIN, HIGH, 30000UL);
  if (!duration) {
    Serial.println("HC-SR04: timeout ECHO");
    return NAN;
  }
  float distance = duration * 0.0343f / 2.0f;
  if (distance < 2.0f || distance > REFERENCE_HEIGHT_CM) {
    Serial.printf("HC-SR04: jarak %.1f cm di luar rentang\n", distance);
    return NAN;
  }
  float level = REFERENCE_HEIGHT_CM - distance;
  Serial.printf("HC-SR04: jarak %.1f cm, tinggi air %.1f cm\n", distance, level);
  return level;
}

float readTemperature() {
  ds18b20.requestTemperatures();
  float t = ds18b20.getTempCByIndex(0);
  if (t == DEVICE_DISCONNECTED_C || t < -55.0f || t > 125.0f) return NAN;
  return t;
}

float voltageToPH(float voltage) { return PH_SLOPE * voltage + PH_OFFSET; }

// Kalibrasi menggunakan tegangan A1 langsung, sesudah pembagi tegangan.
struct TurbidityPoint { float ntu; float a1; };
TurbidityPoint points[12];
size_t pointCount = 0;
Preferences calibration;
bool storageReady = false;

float voltageToNTU(float a1) {
  if (!isfinite(a1)) return NAN;
  if (pointCount < 2) {
    // Model HULU sebelum tabel kalibrasi slider tersedia.
    const float v = 2.0f * a1;
    if (v > 5.0f) return NAN;
    if (v < 2.5f) return 3000.0f;
    return fmaxf(0.0f, -1120.4f*v*v + 5742.3f*v - 4352.9f);
  }
  // Toleransi ujung satu hitungan ADC pada gain +/-4.096 V.
  if (fabsf(a1 - points[0].a1) <= 0.000125f) return points[0].ntu;
  for (size_t i = 1; i < pointCount; ++i) {
    const TurbidityPoint &left = points[i-1], &right = points[i];
    if (fabsf(a1 - right.a1) <= 0.000125f) return right.ntu;
    if (left.a1 >= a1 && a1 >= right.a1)
      return left.ntu + (right.ntu-left.ntu)*(left.a1-a1)/(left.a1-right.a1);
  }
  return NAN;
}

void handleCalibration() {
  if (!Serial.available()) return;
  String command = Serial.readStringUntil('\n');
  command.trim();
  if (command == "CAL RESET") {
    pointCount = 0;
    if (storageReady) calibration.remove("points");
    Serial.println("Kalibrasi dihapus.");
    return;
  }
  char *end;
  const char *start = command.c_str();
  if (!command.startsWith("CAL ")) { Serial.println("Gunakan CAL <angka NTU slider>."); return; }
  float ntu = strtof(start + 4, &end);
  if (end == start + 4 || *end || !isfinite(ntu) || ntu < 0) {
    Serial.println("Angka NTU tidak valid."); return;
  }
  float a1 = adsReady ? readVoltage(CH_TURBIDITY) : NAN;
  if (!isfinite(a1) || a1 <= 0 || a1 > 2.5f) {
    Serial.println("A1 tidak valid. Periksa OUT analog dan pembagi 10k/10k."); return;
  }
  size_t i = 0;
  while (i < pointCount && points[i].ntu < ntu) ++i;
  bool replace = i < pointCount && points[i].ntu == ntu;
  size_t next = i + (replace ? 1 : 0);
  if ((i && points[i-1].a1-a1 <= 0.00025f) ||
      (next < pointCount && a1-points[next].a1 <= 0.00025f)) {
    Serial.println("A1 harus turun saat NTU naik. Cek slider dan jalur AO ke A1."); return;
  }
  if (!replace) {
    if (pointCount == 12) { Serial.println("Tabel penuh (12 titik)."); return; }
    for (size_t j = pointCount; j > i; --j) points[j] = points[j-1];
    ++pointCount;
  }
  points[i] = {ntu, a1};
  Serial.printf("CAL OK: %.1f NTU, A1 %.5f V (%u titik)\n", ntu, a1, (unsigned)pointCount);
  if (!storageReady || calibration.putBytes("points", points, pointCount*sizeof(points[0])) != pointCount*sizeof(points[0]))
    Serial.println("Kalibrasi aktif untuk sesi ini saja.");
}

// Linear trimmer scale, independent of temperature; 0 V is valid 0 ppm.
float voltageToTDS(float voltage) {
  return (voltage / 3.3f) * 1000.0f;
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
  json = "{\"node_id\":\"" NODE_ID "\",\"timestamp\":";
  json += stamp.length() ? String("\"") + stamp + "\"" : "null";
  json += ",\"ph\":" + jsonNumber(latestPH, 2);
  json += ",\"temperature_c\":" + jsonNumber(latestTemperature, 2);
  json += ",\"turbidity_ntu\":" + jsonNumber(latestTurbidity, 1);
  json += ",\"tds_ppm_est\":" + jsonNumber(latestTdsPpm, 0);
  json += ",\"water_level_cm\":" + jsonNumber(latestWaterLevel, 1) + "}";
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
    bool connected = mqtt.connect("jagakali-hilir-sim", MQTT_USERNAME, MQTT_PASSWORD);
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
  latestWaterLevel = readWaterLevel();
  latestPH = NAN;
  latestTurbidity = NAN;
  latestTurbidityA1 = NAN;
  latestTurbidityFailure = adsReady ? "kalibrasi belum cukup" : "I2C gagal: ADS1115 tidak siap";
  latestTdsPpm = NAN;

  Serial.println("----------------------------------------");
  if (!isnan(latestTemperature)) {
    Serial.printf("Suhu      : %.2f C\n", latestTemperature);
  } else {
    Serial.printf("Suhu      : tidak terbaca (pakai %.1f C)\n", DEFAULT_TEMPERATURE);
  }

  if (!adsReady) {
    latestTurbidityFailure = "I2C gagal: ADS1115 tidak siap";
    Serial.println("ADS1115 tidak siap. TDS, pH, dan turbidity dilewati.");
    return;
  }

  float vTDS = readVoltage(CH_TDS);
  if (isnan(vTDS) || vTDS < 0.0f || vTDS > 3.3f) {
    latestTdsPpm = NAN;
    Serial.printf("A2       : gagal/di luar 0-3.3 V (%.3f V); tds_ppm_est=null\n", vTDS);
  } else {
    latestTdsPpm = voltageToTDS(vTDS);
    Serial.printf("A2       : %.3f V; TDS: %.0f ppm -> %s\n",
                  vTDS, latestTdsPpm, tdsStatus(latestTdsPpm).c_str());
  }

  float vPH = readVoltage(CH_PH);
  if (isnan(vPH)) {
    Serial.println("pH        : tegangan A0 di luar rentang");
  } else {
    latestPH = voltageToPH(vPH);
    Serial.printf("pH        : %.2f (%.3f V, A0) -> %s\n",
                  latestPH, vPH, phStatus(latestPH).c_str());
  }

  latestTurbidityA1 = readVoltage(CH_TURBIDITY);
  if (lastVoltageReadError == VOLTAGE_READ_I2C_ERROR) {
    latestTurbidity = NAN;
    latestTurbidityFailure = "I2C gagal membaca ADS1115";
  } else if (lastVoltageReadError == VOLTAGE_READ_RANGE_ERROR || !isfinite(latestTurbidityA1) || latestTurbidityA1 < 0.0f || latestTurbidityA1 > 2.5f) {
    latestTurbidity = NAN;
    latestTurbidityFailure = "tegangan A1 di luar rentang";
  } else {
    latestTurbidity = voltageToNTU(latestTurbidityA1); // calibration uses A1 volts; no extra x2
    if (isfinite(latestTurbidity)) latestTurbidityFailure = "";
    else if (pointCount < 2) latestTurbidityFailure = "kalibrasi belum cukup";
    else latestTurbidityFailure = "tegangan A1 di luar rentang kalibrasi";
  }
}

void publishLatest() {
  if (!mqtt.connected()) {
    Serial.println("MQTT publish: dilewati (broker belum terhubung); pembacaan sensor tetap berjalan.");
    return;
  }
  String payload = createPayload();
  String turbidityJson = jsonNumber(latestTurbidity, 1);
  if (isfinite(latestTurbidity)) {
    Serial.printf("TURB_DIAG A1=%.5f V NTU=%.1f JSON turbidity_ntu=%s mode=%s\n",
                  latestTurbidityA1, latestTurbidity, turbidityJson.c_str(), pointCount < 2 ? "estimasi HULU" : "kalibrasi slider");
  } else {
    Serial.printf("TURB_DIAG A1=%.5f V NTU=null JSON turbidity_ntu=null penyebab=%s\n",
                  latestTurbidityA1, latestTurbidityFailure);
  }
  bool ok = mqtt.publish(MQTT_TOPIC, payload.c_str());
  if (ok) {
    Serial.printf("MQTT publish OK: %s, water_level_cm=%s\n", MQTT_TOPIC, jsonNumber(latestWaterLevel, 1).c_str());
  } else {
    Serial.printf("MQTT publish gagal: %s\n", MQTT_TOPIC);
  }
}

void setup() {
  Serial.begin(115200);
  pinMode(TRIG_PIN, OUTPUT);
  digitalWrite(TRIG_PIN, LOW);
  pinMode(ECHO_PIN, INPUT);
  delay(500);
  Serial.println("\n=== Monitoring Kualitas Air ===");
  Serial.println("Node: " NODE_ID);
  Serial.println("Topik MQTT: " MQTT_TOPIC);
  Serial.setTimeout(100);
  storageReady = calibration.begin("hilir-turb", false);
  if (storageReady && calibration.isKey("points")) {
    size_t bytes = calibration.getBytesLength("points");
    if (bytes && bytes <= sizeof(points) && bytes % sizeof(points[0]) == 0 &&
        calibration.getBytes("points", points, bytes) == bytes) pointCount = bytes / sizeof(points[0]);
  }
  Serial.printf("Kalibrasi A1: %u titik. Atur slider lalu kirim CAL <NTU>.\n", (unsigned)pointCount);

  Wire.begin(I2C_SDA, I2C_SCL);
  Wire.beginTransmission(ADS_ADDRESS);
  adsReady = Wire.endTransmission() == 0;
  if (!adsReady) {
    Serial.println("ERROR: ADS1115 tidak terdeteksi! Cek wiring SDA/SCL/ADDR.");
  } else {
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
  handleCalibration();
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
