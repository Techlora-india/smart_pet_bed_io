#include <Arduino.h>
#include <Wire.h>
#include "HX711.h"
#include <Adafruit_TMP117.h>
#include <Adafruit_MLX90614.h>
#include "MAX30105.h"
#include "OtaService.h"
#include <ArduinoJson.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <BLE2902.h>
#include <BLESecurity.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/portmacro.h>
#include <esp_mac.h>
#include <time.h>
#include "cloudbase_root_ca.h"
#if __has_include("secrets.h")
#include "secrets.h"
#endif

// ===================== OTA CONFIGURATION =====================
const int   CURRENT_VERSION = 3;
const char* VERSION_URL  =
    "https://raw.githubusercontent.com/Techlora-india/smart_pet_bed_io/main/var.txt";
const char* FIRMWARE_URL =
    "https://raw.githubusercontent.com/Techlora-india/smart_pet_bed_io/main/.pio/build/esp32dev/firmware.bin";

// Set these through PlatformIO build_flags or a private include/secrets.h.
#ifndef CLOUDBASE_SYNC_URL
#define CLOUDBASE_SYNC_URL ""
#endif
#ifndef DEVICE_SYNC_API_KEY
#define DEVICE_SYNC_API_KEY ""
#endif
#ifndef CLOUDBASE_CA_CERT
#define CLOUDBASE_CA_CERT ""
#endif
#ifndef ENABLE_LEGACY_OTA
#define ENABLE_LEGACY_OTA 0
#endif

// Populated at runtime in setup()
OtaConfig otaConfig;

// ===================== PIN DEFINITIONS =====================
#define I2C_SDA_DEFAULT  21
#define I2C_SCL_DEFAULT  22
#define I2C_SDA_TEMP     25
#define I2C_SCL_TEMP     32

#define MUX_RST_PIN      26
#define HEATER_PIN       19
#define HX711_SCK        16
#define HX711_DAT        4
#define LED_PIN          17
#define BOOT_BTN_PIN     0

#define TCAADDR          0x70

// ===================== BUTTON / AP CONFIG =====================
#define LONG_PRESS_MS    10000
#define DEBOUNCE_MS      50
#define OTA_CHECK_MS     60000    // re-check OTA every 60 s
#define SYNC_INTERVAL_MS 2000
#define COMMAND_TIMEOUT_MS 15000
#define WIFI_RETRY_INTERVAL_MS 15000
#define BLE_WIFI_STATUS_GRACE_MS 5000
#define TMP117_RETRY_INTERVAL_MS 10000
#define SENSOR_RETRY_INTERVAL_MS 10000
#define MAX_SAFE_TEMP_C 55.0f
#define TEMP_HYSTERESIS_C 0.3f
#define BLE_PROTOCOL_VERSION 1
#define BLE_WIFI_SCAN_MAX_NETWORKS 50

// Version 1 of the provisioning/read-only diagnostics GATT service.
static const char* BLE_SERVICE_UUID = "4fafc201-1fb5-459e-8fcc-c5c9c331914b";
static const char* BLE_DEVICE_ID_UUID = "beb5483e-36e1-4688-b7f5-ea07361b26d1";
static const char* BLE_PROTOCOL_UUID = "beb5483e-36e1-4688-b7f5-ea07361b26d2";
static const char* BLE_STATUS_UUID = "beb5483e-36e1-4688-b7f5-ea07361b26d3";
static const char* BLE_COMMAND_UUID = "beb5483e-36e1-4688-b7f5-ea07361b26d4";
static const char* BLE_SSID_UUID = "beb5483e-36e1-4688-b7f5-ea07361b26d5";
static const char* BLE_PASSWORD_UUID = "beb5483e-36e1-4688-b7f5-ea07361b26d6";
static const char* BLE_USER_ID_UUID = "beb5483e-36e1-4688-b7f5-ea07361b26d7";
static const char* BLE_NETWORKS_UUID = "beb5483e-36e1-4688-b7f5-ea07361b26d8";
static const char* BLE_TELEMETRY_UUID = "beb5483e-36e1-4688-b7f5-ea07361b26d9";

// ===================== GLOBAL OBJECTS =====================
constexpr uint8_t MUX_SENSOR_FIRST_CHANNEL = 1;
constexpr uint8_t MUX_SENSOR_CHANNEL_COUNT = 4;

TwoWire I2C_SEC(1);
HX711 scale;
Adafruit_TMP117 tmp117;
Adafruit_MLX90614 mlxSensors[MUX_SENSOR_CHANNEL_COUNT];
MAX30105 particleSensor;

struct Mlx90614Reading {
    bool ready = false;
    float objectTempC = NAN;
    float ambientTempC = NAN;
};

struct Max30102Reading {
    bool ready = false;
    uint32_t ir = 0;
    uint32_t red = 0;
};

Mlx90614Reading mlxReadings[MUX_SENSOR_CHANNEL_COUNT];
Max30102Reading maxReadings[MUX_SENSOR_CHANNEL_COUNT];
bool mlxInitialized[MUX_SENSOR_CHANNEL_COUNT] = {};
uint32_t mlxRetryAt[MUX_SENSOR_CHANNEL_COUNT] = {};
bool maxInitialized[MUX_SENSOR_CHANNEL_COUNT] = {};
uint32_t maxRetryAt[MUX_SENSOR_CHANNEL_COUNT] = {};
bool defaultI2cReady = false;
bool secondaryI2cReady = false;
bool muxReady = false;
uint32_t muxRetryAt = 0;
bool loadCellReady = false;
long loadCellRaw = 0;

Preferences prefs;

bool   tmp117_found = false;
String wifiSsid;
String wifiPass;
String wifiUserId;
String deviceId;
bool powerState = false;
float targetTemp = 28.0f;
String mode = "auto";
float currentTemp = NAN;
bool petPresent = false;
uint32_t lastSync = 0;
uint32_t lastSensorRead = 0;
uint32_t lastSensorLog = 0;
uint32_t lastCloudSuccess = 0;
uint32_t lastValidSensorRead = 0;
uint32_t lastWifiRetry = 0;
uint32_t lastTmp117Retry = 0;
uint32_t cloudSyncIntervalMs = SYNC_INTERVAL_MS;
uint8_t cloudSyncFailures = 0;
bool systemTimeSyncStarted = false;
uint32_t lastTimeSyncLog = 0;
bool commissioningMode = false;
uint32_t wifiConnectStartedAt = 0;
uint8_t lastBleStatus[5] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
uint8_t bleWifiScanState = 0;
uint8_t bleProvisionResult = 0;
bool bleWifiScanStarted = false;
QueueHandle_t bleCommandQueue = nullptr;
portMUX_TYPE bleCredentialsMux = portMUX_INITIALIZER_UNLOCKED;
char blePendingSsid[33] = {};
char blePendingPassword[64] = {};
char blePendingUserId[129] = {};
BLEServer* bleServer = nullptr;
bool bleStackInitialized = false;
BLECharacteristic* bleStatusCharacteristic = nullptr;
BLECharacteristic* bleNetworksCharacteristic = nullptr;
BLECharacteristic* bleTelemetryCharacteristic = nullptr;

enum BleCommand : uint8_t {
    BLE_COMMAND_SCAN_WIFI = 1,
    BLE_COMMAND_SAVE_WIFI = 2,
    BLE_COMMAND_RETRY_WIFI = 3,
};

class FixedCapacityStream final : public Stream {
public:
    FixedCapacityStream(char* buffer, size_t capacity)
        : buffer_(buffer), capacity_(capacity) {}

    size_t write(uint8_t value) override {
        return write(&value, 1);
    }

    size_t write(const uint8_t* data, size_t length) override {
        if (length > capacity_ - length_) {
            overflowed_ = true;
            return 0;
        }
        memcpy(buffer_ + length_, data, length);
        length_ += length;
        return length;
    }

    int available() override { return 0; }
    int read() override { return -1; }
    int peek() override { return -1; }
    void flush() override {}

    size_t length() const { return length_; }
    bool overflowed() const { return overflowed_; }

private:
    char* buffer_;
    size_t capacity_;
    size_t length_ = 0;
    bool overflowed_ = false;
};

// Button state machine
uint32_t btnPressStart    = 0;
bool     btnWasPressed    = false;
bool     longPressHandled = false;

// OTA bookkeeping
uint32_t lastOtaCheck = 0;

// ===================== FORWARD DECLS =====================
void handleBootButton();
void startBleProvisioning();
void stopBleProvisioning();
void processBleCommands();
void processBleWifiScan();
void publishBleStatus(bool force = false);
void publishBleTelemetry();
void connectWiFi();
void sendBootAck();
void syncCloud();
bool ensureSystemTime();
void readTelemetry();
void applyDesiredState(JsonObject desired);
void updateHeaterOutput();
String getDeviceId();
void waitWithButton(uint32_t ms);
bool devicePresent(TwoWire &bus, uint8_t address);
bool initializeTmp117();
bool restartDefaultI2c();
bool restartSecondaryI2c();
bool retryDue(uint32_t retryAt);
void deferMuxRetry();
void logI2cDevices(TwoWire &bus, const char* busName);

void publishBleStatus(bool force) {
    if (bleStatusCharacteristic == nullptr) return;

    uint8_t wifiState = 0;
    if (!wifiSsid.isEmpty() && !wifiUserId.isEmpty()) {
        if (WiFi.status() == WL_CONNECTED) {
            wifiState = 2;
        } else if (WiFi.status() == WL_CONNECT_FAILED ||
                   WiFi.status() == WL_NO_SSID_AVAIL ||
                   (wifiConnectStartedAt != 0 &&
                    millis() - wifiConnectStartedAt > WIFI_RETRY_INTERVAL_MS)) {
            wifiState = 3;
        } else {
            wifiState = 1;
        }
    }
    const uint8_t status[5] = {
        wifiState,
        static_cast<uint8_t>(
            lastCloudSuccess != 0 &&
            millis() - lastCloudSuccess <= COMMAND_TIMEOUT_MS),
        static_cast<uint8_t>(commissioningMode),
        bleWifiScanState,
        bleProvisionResult,
    };
    const bool changed = memcmp(status, lastBleStatus, sizeof(status)) != 0;
    if (!force && !changed) return;

    bleStatusCharacteristic->setValue(status, sizeof(status));
    bleStatusCharacteristic->notify();
    memcpy(lastBleStatus, status, sizeof(status));
}

void sendBleNetworkFrame(uint8_t index, uint8_t count, int8_t rssi,
                         uint8_t secure, const String& ssid) {
    if (bleNetworksCharacteristic == nullptr) return;
    constexpr size_t CHUNK_BYTES = 14;
    if (count == 0) {
        const uint8_t emptyFrame[6] = {};
        bleNetworksCharacteristic->setValue(emptyFrame, sizeof(emptyFrame));
        bleNetworksCharacteristic->notify();
        return;
    }
    const uint8_t ssidLength = static_cast<uint8_t>(
        min(static_cast<size_t>(ssid.length()), static_cast<size_t>(32)));
    uint8_t frame[6 + CHUNK_BYTES] = {};
    for (uint8_t offset = 0; offset < ssidLength; offset += CHUNK_BYTES) {
        const uint8_t chunkSize = static_cast<uint8_t>(
            min(static_cast<size_t>(ssidLength - offset), CHUNK_BYTES));
        frame[0] = index;
        frame[1] = count;
        frame[2] = static_cast<uint8_t>(rssi);
        frame[3] = secure;
        frame[4] = ssidLength;
        frame[5] = offset;
        memcpy(frame + 6, ssid.c_str() + offset, chunkSize);
        bleNetworksCharacteristic->setValue(frame, 6 + chunkSize);
        bleNetworksCharacteristic->notify();
        delay(15);
    }
}

void processBleWifiScan() {
    if (!bleWifiScanStarted) return;
    const int result = WiFi.scanComplete();
    if (result == WIFI_SCAN_RUNNING) return;

    if (result < 0) {
        Serial.printf("[BLE] Wi-Fi scan failed (code=%d).\n", result);
        sendBleNetworkFrame(0, 0, 0, 0, "");
        bleWifiScanState = 3;
        bleWifiScanStarted = false;
        WiFi.scanDelete();
        publishBleStatus(true);
        return;
    }

    uint8_t count = 0;
    for (int index = 0; index < result && count < BLE_WIFI_SCAN_MAX_NETWORKS;
         ++index) {
        if (!WiFi.SSID(index).isEmpty()) ++count;
    }
    uint8_t frameIndex = 0;
    for (int index = 0; index < result && frameIndex < count; ++index) {
        const String ssid = WiFi.SSID(index);
        if (ssid.isEmpty()) continue;
        sendBleNetworkFrame(
            frameIndex++, count,
            static_cast<int8_t>(constrain(WiFi.RSSI(index), -127, 0)),
            static_cast<uint8_t>(WiFi.encryptionType(index) != WIFI_AUTH_OPEN),
            ssid);
        delay(15);
    }
    if (count == 0) sendBleNetworkFrame(0, 0, 0, 0, "");
    WiFi.scanDelete();
    bleWifiScanState = 2;
    bleWifiScanStarted = false;
    Serial.printf("[BLE] Wi-Fi scan complete; %u network(s) reported.\n", count);
    publishBleStatus(true);
}

void processBleCommands() {
    if (bleCommandQueue == nullptr) return;
    uint8_t command = 0;
    if (xQueueReceive(bleCommandQueue, &command, 0) != pdTRUE) return;

    if (command == BLE_COMMAND_SCAN_WIFI) {
        if (bleWifiScanStarted) return;
        bleWifiScanState = 1;
        bleWifiScanStarted = true;
        WiFi.scanDelete();
        const int scanResult = WiFi.scanNetworks(true, true);
        if (scanResult != WIFI_SCAN_RUNNING && scanResult < 0) {
            bleWifiScanStarted = false;
            bleWifiScanState = 3;
            Serial.printf("[BLE] Unable to start Wi-Fi scan (code=%d).\n",
                          scanResult);
        } else {
            Serial.println("[BLE] Wi-Fi scan started.");
        }
        publishBleStatus(true);
        return;
    }

    if (command == BLE_COMMAND_RETRY_WIFI) {
        if (!wifiSsid.isEmpty() && !wifiUserId.isEmpty()) {
            WiFi.reconnect();
            wifiConnectStartedAt = millis();
            lastWifiRetry = millis();
            Serial.println("[BLE] Requested a Wi-Fi reconnect.");
        }
        publishBleStatus(true);
        return;
    }

    if (command != BLE_COMMAND_SAVE_WIFI) return;
    bleProvisionResult = 0;
    if (!commissioningMode) {
        bleProvisionResult = 4;
        Serial.println("[BLE] Provisioning is not enabled; credentials were ignored.");
        publishBleStatus(true);
        return;
    }

    char ssidBuffer[sizeof(blePendingSsid)];
    char passwordBuffer[sizeof(blePendingPassword)];
    char userIdBuffer[sizeof(blePendingUserId)];
    portENTER_CRITICAL(&bleCredentialsMux);
    memcpy(ssidBuffer, blePendingSsid, sizeof(ssidBuffer));
    memcpy(passwordBuffer, blePendingPassword, sizeof(passwordBuffer));
    memcpy(userIdBuffer, blePendingUserId, sizeof(userIdBuffer));
    portEXIT_CRITICAL(&bleCredentialsMux);
    ssidBuffer[sizeof(ssidBuffer) - 1] = '\0';
    passwordBuffer[sizeof(passwordBuffer) - 1] = '\0';
    userIdBuffer[sizeof(userIdBuffer) - 1] = '\0';

    const String newSsid(ssidBuffer);
    const String newPassword(passwordBuffer);
    const String newUserId(userIdBuffer);
    if (newSsid.isEmpty() || newSsid.length() > 32 ||
        newPassword.length() > 63 || newUserId.isEmpty() ||
        newUserId.length() > 128 || deviceId.length() != 12) {
        bleProvisionResult = 2;
        Serial.println("[BLE] Rejected incomplete or invalid Wi-Fi credentials.");
        publishBleStatus(true);
        return;
    }

    JsonDocument config;
    config["ssid"] = newSsid;
    config["password"] = newPassword;
    config["userId"] = newUserId;
    String serializedConfig;
    serializeJson(config, serializedConfig);
    if (prefs.putString("network", serializedConfig) == 0) {
        bleProvisionResult = 3;
        Serial.println("[BLE] Failed to save provisioning data in NVS.");
        publishBleStatus(true);
        return;
    }

    wifiSsid = newSsid;
    wifiPass = newPassword;
    wifiUserId = newUserId;
    powerState = false;
    digitalWrite(HEATER_PIN, LOW);
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);
    WiFi.disconnect(false, false);
    WiFi.begin(wifiSsid.c_str(), wifiPass.c_str());
    wifiConnectStartedAt = millis();
    lastWifiRetry = millis();
    lastCloudSuccess = 0;
    bleProvisionResult = 1;
    Serial.printf("[BLE] Saved Wi-Fi settings for SSID length=%u; connecting in background.\n",
                  static_cast<unsigned>(wifiSsid.length()));
    publishBleStatus(true);
}

void publishBleTelemetry() {
    if (bleTelemetryCharacteristic == nullptr) return;
    uint8_t frame[11] = {};

    frame[0] = 1;
    frame[1] = isfinite(currentTemp) ? 1 : 0;
    const int16_t tmp117Centi = frame[1]
        ? static_cast<int16_t>(constrain(lroundf(currentTemp * 100.0f),
                                         -5000L, 9999L))
        : -1;
    memcpy(frame + 2, &tmp117Centi, sizeof(tmp117Centi));
    bleTelemetryCharacteristic->setValue(frame, 4);
    bleTelemetryCharacteristic->notify();

    frame[0] = 2;
    frame[1] = loadCellReady ? 1 : 0;
    const int32_t raw = loadCellReady ? static_cast<int32_t>(loadCellRaw) : -1;
    memcpy(frame + 2, &raw, sizeof(raw));
    bleTelemetryCharacteristic->setValue(frame, 6);
    bleTelemetryCharacteristic->notify();

    for (uint8_t index = 0; index < MUX_SENSOR_CHANNEL_COUNT; ++index) {
        frame[0] = 3;
        frame[1] = MUX_SENSOR_FIRST_CHANNEL + index;
        frame[2] = mlxReadings[index].ready ? 1 : 0;
        const int16_t objectCenti = frame[2]
            ? static_cast<int16_t>(constrain(
                  lroundf(mlxReadings[index].objectTempC * 100.0f),
                  -10000L, 20000L))
            : -1;
        const int16_t ambientCenti = frame[2]
            ? static_cast<int16_t>(constrain(
                  lroundf(mlxReadings[index].ambientTempC * 100.0f),
                  -10000L, 20000L))
            : -1;
        memcpy(frame + 3, &objectCenti, sizeof(objectCenti));
        memcpy(frame + 5, &ambientCenti, sizeof(ambientCenti));
        bleTelemetryCharacteristic->setValue(frame, 7);
        bleTelemetryCharacteristic->notify();

        frame[0] = 4;
        frame[1] = MUX_SENSOR_FIRST_CHANNEL + index;
        frame[2] = maxReadings[index].ready ? 1 : 0;
        const uint32_t ir = maxReadings[index].ready ? maxReadings[index].ir : 0;
        const uint32_t red = maxReadings[index].ready ? maxReadings[index].red : 0;
        memcpy(frame + 3, &ir, sizeof(ir));
        memcpy(frame + 7, &red, sizeof(red));
        bleTelemetryCharacteristic->setValue(frame, 11);
        bleTelemetryCharacteristic->notify();
    }
}

class BleProvisioningServerCallbacks : public BLEServerCallbacks {
    void onConnect(BLEServer*) override {
        Serial.println("[BLE] Client connected.");
    }

    void onDisconnect(BLEServer*) override {
        Serial.println("[BLE] Client disconnected; restarting advertising.");
        BLEDevice::startAdvertising();
    }
};

class BleCredentialCallbacks : public BLECharacteristicCallbacks {
public:
    explicit BleCredentialCallbacks(uint8_t field) : field_(field) {}

    void onWrite(BLECharacteristic* characteristic) override {
        const String value = characteristic->getValue();
        const size_t maxLength = field_ == 0 ? 32 : field_ == 1 ? 63 : 128;
        if (value.length() > maxLength) {
            Serial.println("[BLE] Rejected an oversized provisioning field.");
            return;
        }

        portENTER_CRITICAL(&bleCredentialsMux);
        char* destination = field_ == 0
            ? blePendingSsid
            : field_ == 1 ? blePendingPassword : blePendingUserId;
        const size_t capacity = field_ == 0 ? sizeof(blePendingSsid)
            : field_ == 1 ? sizeof(blePendingPassword)
                          : sizeof(blePendingUserId);
        memcpy(destination, value.c_str(), value.length());
        destination[value.length() < capacity ? value.length() : capacity - 1] = '\0';
        portEXIT_CRITICAL(&bleCredentialsMux);
    }

private:
    uint8_t field_;
};

class BleCommandCallbacks : public BLECharacteristicCallbacks {
    void onWrite(BLECharacteristic* characteristic) override {
        const String value = characteristic->getValue();
        if (value.length() != 1 || bleCommandQueue == nullptr) {
            Serial.println("[BLE] Rejected an invalid command.");
            return;
        }
        const uint8_t command = static_cast<uint8_t>(value[0]);
        if (command < BLE_COMMAND_SCAN_WIFI || command > BLE_COMMAND_RETRY_WIFI ||
            xQueueSend(bleCommandQueue, &command, 0) != pdTRUE) {
            Serial.println("[BLE] Command queue is full or command is unknown.");
        }
    }
};

BleProvisioningServerCallbacks bleServerCallbacks;
BleCredentialCallbacks bleSsidCallbacks(0);
BleCredentialCallbacks blePasswordCallbacks(1);
BleCredentialCallbacks bleUserIdCallbacks(2);
BleCommandCallbacks bleCommandCallbacks;

void logTelemetrySummary() {
    Serial.printf("[SENS] TMP=");
    if (isfinite(currentTemp)) Serial.printf("%.1fC", currentTemp);
    else Serial.printf("--");
    Serial.printf(" HX=");
    if (loadCellReady) Serial.printf("%ld", loadCellRaw);
    else Serial.printf("--");
    Serial.printf(" MLX=");
    for (uint8_t index = 0; index < MUX_SENSOR_CHANNEL_COUNT; ++index) {
        if (index > 0) Serial.write(',');
        if (mlxReadings[index].ready) {
            Serial.printf("%.1f", mlxReadings[index].objectTempC);
        } else {
            Serial.write('-');
        }
    }
    Serial.printf(" MAX=");
    for (uint8_t index = 0; index < MUX_SENSOR_CHANNEL_COUNT; ++index) {
        if (index > 0) Serial.write(',');
        if (maxReadings[index].ready) {
            Serial.printf("%lu/%lu",
                          static_cast<unsigned long>(maxReadings[index].ir),
                          static_cast<unsigned long>(maxReadings[index].red));
        } else {
            Serial.write('-');
        }
    }
    Serial.println();
}

void startBleProvisioning() {
    if (bleServer != nullptr) return;

    const String localName = deviceId.isEmpty()
        ? "KarunaBed"
        : "KarunaBed-" + deviceId.substring(6);
    if (!BLEDevice::init(localName)) {
        Serial.println("[BLE] Bluetooth stack initialization failed.");
        return;
    }
    bleStackInitialized = true;
    BLEDevice::setMTU(256);
    static BLESecurity security;
    security.setAuthenticationMode(true, false, true);
    security.setCapability(ESP_IO_CAP_NONE);
    security.setKeySize(16);
    security.setEncryptionLevel(ESP_BLE_SEC_ENCRYPT);

    bleServer = BLEDevice::createServer();
    if (bleServer == nullptr) {
        Serial.println("[BLE] Could not create the GATT server.");
        return;
    }
    bleServer->setCallbacks(&bleServerCallbacks);
    // The full characteristic and descriptor table exceeds the default 15 handles.
    BLEService* service =
        bleServer->createService(BLEUUID(BLE_SERVICE_UUID), 32);
    if (service == nullptr) {
        Serial.println("[BLE] Could not create the commissioning service.");
        bleServer = nullptr;
        return;
    }

    BLECharacteristic* identity = service->createCharacteristic(
        BLE_DEVICE_ID_UUID, BLECharacteristic::PROPERTY_READ);
    identity->setAccessPermissions(ESP_GATT_PERM_READ_ENCRYPTED);
    identity->setValue(deviceId);
    BLECharacteristic* protocol = service->createCharacteristic(
        BLE_PROTOCOL_UUID, BLECharacteristic::PROPERTY_READ);
    protocol->setAccessPermissions(ESP_GATT_PERM_READ_ENCRYPTED);
    const uint8_t version = BLE_PROTOCOL_VERSION;
    protocol->setValue(&version, sizeof(version));

    bleStatusCharacteristic = service->createCharacteristic(
        BLE_STATUS_UUID,
        BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_NOTIFY);
    bleStatusCharacteristic->setAccessPermissions(
        ESP_GATT_PERM_READ_ENCRYPTED);
    BLE2902* statusSubscription = new BLE2902();
    statusSubscription->setAccessPermissions(
        ESP_GATT_PERM_READ_ENCRYPTED | ESP_GATT_PERM_WRITE_ENCRYPTED);
    bleStatusCharacteristic->addDescriptor(statusSubscription);
    bleNetworksCharacteristic = service->createCharacteristic(
        BLE_NETWORKS_UUID, BLECharacteristic::PROPERTY_NOTIFY);
    BLE2902* networksSubscription = new BLE2902();
    networksSubscription->setAccessPermissions(
        ESP_GATT_PERM_READ_ENCRYPTED | ESP_GATT_PERM_WRITE_ENCRYPTED);
    bleNetworksCharacteristic->addDescriptor(networksSubscription);
    bleTelemetryCharacteristic = service->createCharacteristic(
        BLE_TELEMETRY_UUID, BLECharacteristic::PROPERTY_NOTIFY);
    BLE2902* telemetrySubscription = new BLE2902();
    telemetrySubscription->setAccessPermissions(
        ESP_GATT_PERM_READ_ENCRYPTED | ESP_GATT_PERM_WRITE_ENCRYPTED);
    bleTelemetryCharacteristic->addDescriptor(telemetrySubscription);

    BLECharacteristic* command = service->createCharacteristic(
        BLE_COMMAND_UUID, BLECharacteristic::PROPERTY_WRITE);
    command->setAccessPermissions(ESP_GATT_PERM_WRITE_ENCRYPTED);
    command->setCallbacks(&bleCommandCallbacks);
    BLECharacteristic* ssid = service->createCharacteristic(
        BLE_SSID_UUID, BLECharacteristic::PROPERTY_WRITE);
    ssid->setAccessPermissions(ESP_GATT_PERM_WRITE_ENCRYPTED);
    ssid->setCallbacks(&bleSsidCallbacks);
    BLECharacteristic* password = service->createCharacteristic(
        BLE_PASSWORD_UUID, BLECharacteristic::PROPERTY_WRITE);
    password->setAccessPermissions(ESP_GATT_PERM_WRITE_ENCRYPTED);
    password->setCallbacks(&blePasswordCallbacks);
    BLECharacteristic* userId = service->createCharacteristic(
        BLE_USER_ID_UUID, BLECharacteristic::PROPERTY_WRITE);
    userId->setAccessPermissions(ESP_GATT_PERM_WRITE_ENCRYPTED);
    userId->setCallbacks(&bleUserIdCallbacks);

    service->start();
    BLEAdvertising* advertising = BLEDevice::getAdvertising();
    if (advertising == nullptr) {
        Serial.println("[BLE] Could not create the advertising instance.");
        return;
    }
    advertising->addServiceUUID(BLE_SERVICE_UUID);
    advertising->setScanResponse(true);
    advertising->setMinPreferred(0x06);
    bleCommandQueue = xQueueCreate(4, sizeof(uint8_t));
    if (bleCommandQueue == nullptr) {
        Serial.println("[BLE] Failed to create the command queue.");
        return;
    }
    BLEDevice::startAdvertising();

    Serial.printf("[BLE] Advertising commissioning service; device ID=%s protocol=%u.\n",
                  deviceId.isEmpty() ? "unavailable" : deviceId.c_str(),
                  BLE_PROTOCOL_VERSION);
    publishBleStatus(true);
}

void stopBleProvisioning() {
    if (!bleStackInitialized) return;

    if (bleCommandQueue != nullptr) {
        vQueueDelete(bleCommandQueue);
        bleCommandQueue = nullptr;
    }
    BLEDevice::deinit(false);
    bleStackInitialized = false;
    bleServer = nullptr;
    bleStatusCharacteristic = nullptr;
    bleNetworksCharacteristic = nullptr;
    bleTelemetryCharacteristic = nullptr;
    bleWifiScanStarted = false;
    memset(lastBleStatus, 0xFF, sizeof(lastBleStatus));
    Serial.printf("[BLE] Paused for cloud sync; heap=%uK max=%uK.\n",
                  static_cast<unsigned>(ESP.getFreeHeap() / 1024),
                  static_cast<unsigned>(ESP.getMaxAllocHeap() / 1024));
}

// ===================== I2C PRESENCE =====================
bool devicePresent(TwoWire &bus, uint8_t address) {
    bus.beginTransmission(address);
    return (bus.endTransmission() == 0);
}

// ===================== TCA9548A =====================
bool tca_select(uint8_t channel) {
    if (channel > 7) return false;
    Wire.beginTransmission(TCAADDR);
    Wire.write(1 << channel);
    const uint8_t result = Wire.endTransmission();
    if (result != 0) {
        Serial.printf("[MUX] Channel %u select FAILED\n", channel);
        return false;
    }
    delay(5);
    return true;
}

void reset_mux() {
    Serial.println("[SYSTEM] Resetting TCA9548A Multiplexer...");
    digitalWrite(MUX_RST_PIN, LOW);
    delay(10);
    digitalWrite(MUX_RST_PIN, HIGH);
    delay(50);
}

// ===================== TEST FUNCTIONS =====================
void test_led() {
    Serial.println("[TEST] Toggling Indicator LED...");
    digitalWrite(LED_PIN, HIGH);
    delay(200);
    digitalWrite(LED_PIN, LOW);
}

void test_heater() {
    Serial.println("[TEST] Energizing Heater for 500ms...");
    digitalWrite(HEATER_PIN, HIGH);
    waitWithButton(500);   // allow boot button polling during the pulse
    digitalWrite(HEATER_PIN, LOW);
    Serial.println("       Heater OFF.");
}

void test_hx711() {
    Serial.print("[TEST] HX711 Load Cell: ");
    if (scale.is_ready()) {
        long reading = scale.read();
        Serial.printf("Ready. Raw Value = %ld\n", reading);
    } else {
        Serial.println("NOT FOUND or NOT READY.");
    }
}

void test_tmp117() {
    Serial.print("[TEST] Secondary I2C (TMP117 Bed Temp): ");
    if (!tmp117_found) {
        Serial.println("NOT INITIALIZED");
        return;
    }
    sensors_event_t temp;
    if (tmp117.getEvent(&temp)) {
        if (isnan(temp.temperature) || temp.temperature < -100.0f) {
            Serial.println("READ ERROR");
        } else {
            Serial.printf("%.2f °C\n", temp.temperature);
        }
    } else {
        Serial.println("READ FAILED");
    }
}

void test_mux_sensors() {
    Serial.println("[TEST] Scanning MUX Channels 1 to 4 (MLX90614 & MAX30102):");

    for (uint8_t ch = 1; ch <= 4; ch++) {
        tca_select(ch);
        Serial.printf("  --- Channel %d ---\n", ch);

        // ---- MLX90614 ----
        if (devicePresent(Wire, 0x5A) || devicePresent(Wire, 0x5B)) {
            const uint8_t address = devicePresent(Wire, 0x5A) ? 0x5A : 0x5B;
            Adafruit_MLX90614& channelMlx = mlxSensors[ch - 1];
            if (channelMlx.begin(address, &Wire)) {
                float objTemp = channelMlx.readObjectTempC();
                float ambTemp = channelMlx.readAmbientTempC();

                // Reject the fake 328.23 °C returned when comm fails
                if (objTemp > 200.0f || objTemp < -100.0f) {
                    Serial.println("      MLX90614 -> COMM ERROR (bogus reading)");
                } else {
                    Serial.printf("      MLX90614 -> Object: %.2f °C | Ambient: %.2f °C\n",
                                  objTemp, ambTemp);
                }
            } else {
                Serial.println("      MLX90614 -> INIT FAIL");
            }
        } else {
            Serial.println("      MLX90614 -> NOT PRESENT on I2C");
        }

        // ---- MAX30102 ----
        if (particleSensor.begin(Wire, I2C_SPEED_STANDARD)) {
            particleSensor.setup();
            long irValue  = particleSensor.getIR();
            long redValue = particleSensor.getRed();
            Serial.printf("      MAX30102 -> IR: %ld | RED: %ld\n", irValue, redValue);
        } else {
            Serial.println("      MAX30102 -> FAIL / NOT DETECTED");
        }
    }
}

// ===================== WIFI =====================
void connectWiFi() {
    if (wifiSsid.isEmpty() || wifiUserId.isEmpty()) {
        commissioningMode = true;
        WiFi.mode(WIFI_STA);
        WiFi.setAutoReconnect(false);
        WiFi.disconnect(false, true);
        Serial.println("[WIFI] Credentials unavailable; waiting for BLE commissioning.");
        return;
    }

    Serial.println("[WIFI] Connecting to configured network...");
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);
    WiFi.begin(wifiSsid.c_str(), wifiPass.c_str());
    wifiConnectStartedAt = millis();
    lastWifiRetry = millis();
    Serial.println("[WIFI] Connection started in background.");
}

String getDeviceId() {
    uint8_t mac[6] = {};
    const esp_err_t result = esp_read_mac(mac, ESP_MAC_WIFI_STA);
    bool allZero = true;
    bool allOnes = true;
    for (uint8_t i = 0; i < sizeof(mac); ++i) {
        allZero = allZero && mac[i] == 0;
        allOnes = allOnes && mac[i] == 0xFF;
    }

    if (result != ESP_OK || allZero || allOnes) {
        Serial.printf("[DEVICE] Station MAC read failed (error %d); using eFuse fallback.\n",
                      static_cast<int>(result));
        const uint64_t efuseMac = ESP.getEfuseMac();
        for (uint8_t i = 0; i < sizeof(mac); ++i) {
            mac[sizeof(mac) - 1 - i] =
                static_cast<uint8_t>(efuseMac >> (i * 8));
        }
    }

    allZero = true;
    allOnes = true;
    for (uint8_t i = 0; i < sizeof(mac); ++i) {
        allZero = allZero && mac[i] == 0;
        allOnes = allOnes && mac[i] == 0xFF;
    }
    if (allZero || allOnes) {
        Serial.println("[DEVICE] No usable hardware MAC; device identity unavailable.");
        return "";
    }

    char formatted[13];
    snprintf(formatted, sizeof(formatted), "%02X%02X%02X%02X%02X%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return String(formatted);
}

void logI2cDevices(TwoWire &bus, const char* busName) {
    Serial.printf("[I2C] %s devices:", busName);
    bool found = false;
    for (uint8_t address = 0x08; address <= 0x77; ++address) {
        if (devicePresent(bus, address)) {
            Serial.printf(" 0x%02X", address);
            found = true;
        }
    }
    if (!found) Serial.print(" none");
    Serial.println();
}

bool initializeTmp117() {
    if (!secondaryI2cReady) return false;

    const uint8_t addresses[] = {0x48, 0x49, 0x4A, 0x4B};
    for (uint8_t address : addresses) {
        if (!devicePresent(I2C_SEC, address)) continue;
        Serial.printf("[INIT] TMP117 responded at 0x%02X on secondary I2C.\n",
                      address);
        if (!tmp117.begin(address, &I2C_SEC)) {
            Serial.printf("[WARN] TMP117 initialization failed at 0x%02X.\n",
                          address);
            continue;
        }

        sensors_event_t event;
        if (!tmp117.getEvent(&event) || !isfinite(event.temperature) ||
            event.temperature < -50.0f || event.temperature > 100.0f) {
            Serial.printf("[WARN] TMP117 at 0x%02X did not return a valid reading.\n",
                          address);
            continue;
        }

        Serial.printf("[INIT] TMP117 ready at 0x%02X (%.2f C).\n",
                      address, event.temperature);
        return true;
    }

    Serial.println("[ERROR] TMP117 not ready on secondary I2C (SDA 25, SCL 32). Heater remains fail-safe off.");
    return false;
}

bool retryDue(uint32_t retryAt) {
    return retryAt == 0 || static_cast<int32_t>(millis() - retryAt) >= 0;
}

bool restartDefaultI2c() {
    Wire.end();
    delay(2);
    defaultI2cReady = Wire.begin(I2C_SDA_DEFAULT, I2C_SCL_DEFAULT);
    if (defaultI2cReady) {
        Wire.setClock(100000);
        Serial.println("[I2C] Default bus recovered.");
    } else {
        Serial.println("[I2C] Default bus restart failed; retrying later.");
    }
    return defaultI2cReady;
}

bool restartSecondaryI2c() {
    I2C_SEC.end();
    delay(2);
    secondaryI2cReady =
        I2C_SEC.begin(I2C_SDA_TEMP, I2C_SCL_TEMP, 100000);
    if (!secondaryI2cReady) {
        Serial.println("[I2C] Secondary bus restart failed; retrying later.");
    } else {
        Serial.println("[I2C] Secondary bus recovered.");
    }
    return secondaryI2cReady;
}

void deferMuxRetry() {
    defaultI2cReady = false;
    muxReady = false;
    muxRetryAt = millis() + SENSOR_RETRY_INTERVAL_MS;
}

void readTelemetry() {
    currentTemp = NAN;
    loadCellReady = false;
    if (tmp117_found) {
        sensors_event_t tempEvent;
        if (tmp117.getEvent(&tempEvent) &&
            !isnan(tempEvent.temperature) &&
            isfinite(tempEvent.temperature) &&
            tempEvent.temperature >= -50.0f &&
            tempEvent.temperature < 100.0f) {
            currentTemp = tempEvent.temperature;
            lastValidSensorRead = millis();
        } else {
            tmp117_found = false;
            lastValidSensorRead = 0;
            Serial.println("[WARN] TMP117 read failed; heater disabled and sensor discovery will retry.");
        }
    }

    if (scale.is_ready()) {
        loadCellRaw = scale.read();
        loadCellReady = true;
    }

    for (uint8_t index = 0; index < MUX_SENSOR_CHANNEL_COUNT; ++index) {
        mlxReadings[index] = Mlx90614Reading{};
        maxReadings[index] = Max30102Reading{};
    }

    if (!defaultI2cReady) {
        if (!retryDue(muxRetryAt)) return;
        if (!restartDefaultI2c()) {
            deferMuxRetry();
            return;
        }
    }

    if (!muxReady) {
        if (!retryDue(muxRetryAt)) return;
        if (!tca_select(MUX_SENSOR_FIRST_CHANNEL)) {
            deferMuxRetry();
            return;
        }
        muxReady = true;
        muxRetryAt = 0;
    }

    for (uint8_t index = 0; index < MUX_SENSOR_CHANNEL_COUNT; ++index) {
        const uint8_t channel = MUX_SENSOR_FIRST_CHANNEL + index;
        if (!tca_select(channel)) {
            deferMuxRetry();
            break;
        }

        if (!mlxInitialized[index] && retryDue(mlxRetryAt[index])) {
            const uint8_t mlxAddress = devicePresent(Wire, 0x5A)
                ? 0x5A
                : devicePresent(Wire, 0x5B) ? 0x5B : 0;
            if (mlxAddress == 0) {
                mlxRetryAt[index] = millis() + SENSOR_RETRY_INTERVAL_MS;
            } else {
                mlxInitialized[index] =
                    mlxSensors[index].begin(mlxAddress, &Wire);
                if (mlxInitialized[index]) {
                    mlxRetryAt[index] = 0;
                    Serial.printf("[SENSOR] MLX90614 initialized on MUX channel %u.\n",
                                  channel);
                } else {
                    mlxRetryAt[index] = millis() + SENSOR_RETRY_INTERVAL_MS;
                }
            }
        }
        if (mlxInitialized[index]) {
            const float objectTemp = mlxSensors[index].readObjectTempC();
            const float ambientTemp = mlxSensors[index].readAmbientTempC();
            if (isfinite(objectTemp) && objectTemp >= -100.0f &&
                objectTemp <= 200.0f && isfinite(ambientTemp) &&
                ambientTemp >= -100.0f && ambientTemp <= 200.0f) {
                mlxReadings[index].ready = true;
                mlxReadings[index].objectTempC = objectTemp;
                mlxReadings[index].ambientTempC = ambientTemp;
            } else {
                mlxInitialized[index] = false;
                mlxRetryAt[index] = millis() + SENSOR_RETRY_INTERVAL_MS;
            }
        }

        if (!maxInitialized[index] && retryDue(maxRetryAt[index])) {
            if (devicePresent(Wire, 0x57)) {
                maxInitialized[index] =
                    particleSensor.begin(Wire, I2C_SPEED_STANDARD);
                if (maxInitialized[index]) {
                    particleSensor.setup();
                    maxRetryAt[index] = 0;
                    Serial.printf("[SENSOR] MAX30102 initialized on MUX channel %u.\n",
                                  channel);
                } else {
                    maxRetryAt[index] = millis() + SENSOR_RETRY_INTERVAL_MS;
                }
            } else {
                maxRetryAt[index] = millis() + SENSOR_RETRY_INTERVAL_MS;
            }
        }
        if (maxInitialized[index]) {
            const uint32_t ir = particleSensor.getIR();
            const uint32_t red = particleSensor.getRed();
            if (ir <= 0x3FFFF && red <= 0x3FFFF) {
                maxReadings[index].ready = true;
                maxReadings[index].ir = ir;
                maxReadings[index].red = red;
            } else {
                maxInitialized[index] = false;
                maxRetryAt[index] = millis() + SENSOR_RETRY_INTERVAL_MS;
            }
        }
    }
    if (muxReady && !tca_select(0)) deferMuxRetry();
    petPresent = false;
}

void applyDesiredState(JsonObject desired) {
    if (desired["powerState"].is<bool>()) {
        powerState = desired["powerState"].as<bool>();
    }
    if (desired["targetTemp"].is<float>() || desired["targetTemp"].is<int>()) {
        const float requestedTemp = constrain(
            desired["targetTemp"].as<float>(), 20.0f, 42.0f);
        if (fabsf(requestedTemp - targetTemp) >= 0.01f) {
            targetTemp = requestedTemp;
            if (prefs.putFloat("targetTemp", targetTemp) == 0) {
                Serial.println("[NVS] Failed to save target temperature.");
            }
        }
    }
    const String requestedMode = desired["mode"] | mode;
    if (requestedMode == "auto" || requestedMode == "heat" ||
        requestedMode == "cool") {
        if (requestedMode != mode) {
            mode = requestedMode;
            if (prefs.putString("mode", mode) == 0) {
                Serial.println("[NVS] Failed to save control mode.");
            }
        }
    }
    updateHeaterOutput();
}

void updateHeaterOutput() {
    bool safeToHeat = !isnan(currentTemp) &&
        lastValidSensorRead != 0 &&
        millis() - lastValidSensorRead <= 3000 &&
        currentTemp < MAX_SAFE_TEMP_C &&
        lastCloudSuccess != 0 &&
        millis() - lastCloudSuccess <= COMMAND_TIMEOUT_MS;
    bool shouldHeat = powerState && safeToHeat &&
        (mode == "heat" || mode == "auto") &&
        currentTemp < targetTemp - TEMP_HYSTERESIS_C;
    digitalWrite(HEATER_PIN, shouldHeat ? HIGH : LOW);
}

bool ensureSystemTime() {
    constexpr time_t MIN_VALID_TIME = 1700000000;
    if (time(nullptr) >= MIN_VALID_TIME) return true;

    if (!systemTimeSyncStarted) {
        configTime(0, 0, "pool.ntp.org", "time.google.com",
                   "time.cloudflare.com");
        systemTimeSyncStarted = true;
        Serial.println("[TIME] Waiting for NTP time before validating TLS.");
    }

    if (millis() - lastTimeSyncLog >= 15000) {
        Serial.println("[TIME] Clock is not synchronized; cloud sync is paused.");
        lastTimeSyncLog = millis();
    }
    return false;
}

void recordCloudSyncFailure() {
    if (cloudSyncFailures < 4) ++cloudSyncFailures;
    const uint32_t retryDelay =
        SYNC_INTERVAL_MS * (1UL << cloudSyncFailures);
    cloudSyncIntervalMs = retryDelay < 15000 ? retryDelay : 15000;
}

bool buildTelemetryPayload(char* payload, size_t capacity, size_t& length) {
    JsonDocument request;
    request["deviceId"] = deviceId;
    request["userId"] = wifiUserId;
    if (isfinite(currentTemp)) {
        request["currentTemp"] = currentTemp;
    } else {
        request["currentTemp"] = nullptr;
    }
    request["targetTemp"] = targetTemp;
    request["powerState"] = powerState;
    request["heaterOn"] = digitalRead(HEATER_PIN) == HIGH;
    request["mode"] = mode;
    request["petPresent"] = petPresent;
    request["firmwareVersion"] = CURRENT_VERSION;
    JsonObject sensors = request["sensors"].to<JsonObject>();
    sensors["tmp117Ready"] = isfinite(currentTemp);
    sensors["loadCellReady"] = loadCellReady;
    if (loadCellReady) {
        sensors["loadCellRaw"] = loadCellRaw;
    } else {
        sensors["loadCellRaw"] = nullptr;
    }

    JsonArray mlxArray = sensors["mlx90614"].to<JsonArray>();
    JsonArray maxArray = sensors["max30102"].to<JsonArray>();
    for (uint8_t index = 0; index < MUX_SENSOR_CHANNEL_COUNT; ++index) {
        const uint8_t channel = MUX_SENSOR_FIRST_CHANNEL + index;
        JsonObject mlx = mlxArray.add<JsonObject>();
        mlx["channel"] = channel;
        mlx["ready"] = mlxReadings[index].ready;
        if (mlxReadings[index].ready) {
            mlx["objectTempC"] = mlxReadings[index].objectTempC;
            mlx["ambientTempC"] = mlxReadings[index].ambientTempC;
        } else {
            mlx["objectTempC"] = nullptr;
            mlx["ambientTempC"] = nullptr;
        }

        JsonObject max = maxArray.add<JsonObject>();
        max["channel"] = channel;
        max["ready"] = maxReadings[index].ready;
        if (maxReadings[index].ready) {
            max["ir"] = maxReadings[index].ir;
            max["red"] = maxReadings[index].red;
        } else {
            max["ir"] = nullptr;
            max["red"] = nullptr;
        }
    }

    const size_t requiredLength = measureJson(request);
    if (requiredLength >= capacity) {
        Serial.printf("[SYNC] Telemetry payload too large (%u bytes).\n",
                      static_cast<unsigned>(requiredLength));
        return false;
    }
    length = serializeJson(request, payload, capacity);
    if (length == 0) {
        Serial.println("[SYNC] Could not serialize telemetry payload.");
        return false;
    }
    return true;
}

void syncCloud() {
    static uint32_t lastUnavailableLog = 0;
    const bool missingEndpoint = strlen(CLOUDBASE_SYNC_URL) == 0;
    const bool missingApiKey = strlen(DEVICE_SYNC_API_KEY) == 0;
    const bool disconnected = WiFi.status() != WL_CONNECTED;
    const bool missingAccount = wifiUserId.isEmpty();
    if (missingEndpoint || missingApiKey || disconnected || missingAccount) {
        if (millis() - lastUnavailableLog >= 15000) {
            Serial.printf("[SYNC] Not ready: endpoint=%s apiKey=%s wifi=%d account=%s.\n",
                          missingEndpoint ? "missing" : "set",
                          missingApiKey ? "missing" : "set",
                          static_cast<int>(WiFi.status()),
                          missingAccount ? "missing" : "set");
            lastUnavailableLog = millis();
        }
        return;
    }

    if (!ensureSystemTime()) return;

    static char payload[1536];
    size_t payloadLength = 0;
    if (!buildTelemetryPayload(payload, sizeof(payload), payloadLength)) {
        recordCloudSyncFailure();
        return;
    }

    WiFiClientSecure client;
    const char* caCertificate = strlen(CLOUDBASE_CA_CERT) > 0
        ? CLOUDBASE_CA_CERT
        : CLOUDBASE_DEFAULT_ROOT_CA;
    client.setCACert(caCertificate);
    const uint32_t freeHeapBeforeRequest = ESP.getFreeHeap();
    const uint32_t largestBlockBeforeRequest = ESP.getMaxAllocHeap();

    HTTPClient http;
    http.setTimeout(8000);
    http.setReuse(false);
    if (!http.begin(client, CLOUDBASE_SYNC_URL)) {
        Serial.println("[SYNC] Unable to open CloudBase endpoint.");
        recordCloudSyncFailure();
        return;
    }
    http.addHeader("Content-Type", "application/json");
    http.addHeader("x-api-key", DEVICE_SYNC_API_KEY);

    const int status = http.POST(
        reinterpret_cast<uint8_t*>(payload), payloadLength);
    if (status >= 200 && status < 300) {
        char responseBody[513] = {};
        FixedCapacityStream responseStream(responseBody, sizeof(responseBody) - 1);
        const int responseRead = http.writeToStream(&responseStream);
        if (responseRead < 0 || responseStream.overflowed()) {
            if (responseStream.overflowed()) {
                Serial.printf("[SYNC] Response exceeds %u-byte limit.\n",
                              static_cast<unsigned>(sizeof(responseBody) - 1));
            } else {
                Serial.printf("[SYNC] Could not read response body (HTTP %d, code=%d).\n",
                              status, responseRead);
            }
            recordCloudSyncFailure();
        } else {
            responseBody[responseStream.length()] = '\0';
            JsonDocument response;
            const DeserializationError parseError =
                deserializeJson(response, responseBody, responseStream.length());
            if (!parseError) {
                const char* responseDeviceId = response["deviceId"] | "";
                JsonObject desired = response["desired"];
                const bool validDesired =
                    desired["powerState"].is<bool>() &&
                    (desired["targetTemp"].is<float>() ||
                     desired["targetTemp"].is<int>()) &&
                    (desired["mode"] == "auto" || desired["mode"] == "heat" ||
                     desired["mode"] == "cool");
                if (strcmp(responseDeviceId, deviceId.c_str()) == 0 &&
                    validDesired) {
                    applyDesiredState(desired);
                    lastCloudSuccess = millis();
                    cloudSyncFailures = 0;
                    cloudSyncIntervalMs = SYNC_INTERVAL_MS;
                    Serial.printf("[SYNC] OK (HTTP %d); heater=%s target=%.1fC mode=%s.\n",
                                  status,
                                  powerState ? "on" : "off",
                                  targetTemp,
                                  mode.c_str());
                } else {
                    Serial.printf("[SYNC] Ignored invalid command (HTTP %d).\n",
                                  status);
                    recordCloudSyncFailure();
                }
            } else {
                Serial.printf("[SYNC] Invalid JSON (HTTP %d, %u bytes: %s).\n",
                              status,
                              static_cast<unsigned>(responseStream.length()),
                              parseError.c_str());
                recordCloudSyncFailure();
            }
        }
    } else {
        char tlsError[128] = {};
        const int tlsErrorCode = client.lastError(tlsError, sizeof(tlsError));
        http.end();
        client.stop();
        if (tlsErrorCode == -32512) {
            Serial.printf("[SYNC] TLS memory failure; before free/max=%u/%uK, after=%u/%uK.\n",
                          static_cast<unsigned>(freeHeapBeforeRequest / 1024),
                          static_cast<unsigned>(largestBlockBeforeRequest / 1024),
                          static_cast<unsigned>(ESP.getFreeHeap() / 1024),
                          static_cast<unsigned>(ESP.getMaxAllocHeap() / 1024));
        } else if (tlsErrorCode != 0) {
            Serial.printf("[SYNC] HTTP %d; TLS %d: %s.\n",
                          status, tlsErrorCode, tlsError);
        } else {
            Serial.printf("[SYNC] HTTP request failed (status=%d).\n", status);
        }
        recordCloudSyncFailure();
        return;
    }
    http.end();
    client.stop();
}

// ===================== BOOT BUTTON =====================
void sendBootAck() {
    Serial.println("[BOOT] Short press — sending boot ACK");

    JsonDocument doc;
    doc["device_id"] = deviceId;
    doc["event"]     = "boot";
    doc["version"]   = CURRENT_VERSION;
    doc["uptime_ms"] = millis();

    send_ota_ack(otaConfig, doc);
}

void handleBootButton() {
    bool pressed = (digitalRead(BOOT_BTN_PIN) == LOW);

    if (pressed && !btnWasPressed) {
        delay(DEBOUNCE_MS);
        if (digitalRead(BOOT_BTN_PIN) == LOW) {
            btnPressStart    = millis();
            btnWasPressed    = true;
            longPressHandled = false;
        }
    }

    if (pressed && btnWasPressed && !longPressHandled) {
        if (millis() - btnPressStart >= LONG_PRESS_MS) {
            longPressHandled = true;
            Serial.println("[BOOT] Long press detected — clearing Wi-Fi credentials and enabling BLE commissioning");
            prefs.remove("network");
            prefs.remove("ssid");
            prefs.remove("pass");
            prefs.remove("userId");
            WiFi.setAutoReconnect(false);
            WiFi.disconnect(false, true);
            wifiSsid = "";
            wifiPass = "";
            wifiUserId = "";
            wifiConnectStartedAt = 0;
            lastCloudSuccess = 0;
            powerState = false;
            digitalWrite(HEATER_PIN, LOW);
            commissioningMode = true;
            startBleProvisioning();
            Serial.println("[BLE] Commissioning enabled; waiting for the app.");
        }
    }

    if (!pressed && btnWasPressed) {
        uint32_t held = millis() - btnPressStart;
        btnWasPressed = false;

        if (!longPressHandled && held >= DEBOUNCE_MS && held < LONG_PRESS_MS) {
#if ENABLE_LEGACY_OTA
            sendBootAck();
            check_ota(otaConfig);
#endif
        }
    }
}

// ===================== NON-BLOCKING WAIT =====================
// Polls the boot button during any delay.
void waitWithButton(uint32_t ms) {
    uint32_t start = millis();
    while (millis() - start < ms) {
        handleBootButton();
        delay(20);
    }
}

// ===================== SETUP =====================
void setup() {
    Serial.begin(115200);
    delay(2000);
    Serial.println("\n\n=== Smart Pet Bed Controller ===");

    // ---- NVM ----
    prefs.begin("wifi", false);
    const String savedNetwork = prefs.getString("network", "");
    if (!savedNetwork.isEmpty()) {
        JsonDocument config;
        if (deserializeJson(config, savedNetwork) ||
            !(config["ssid"].is<const char*>() &&
              config["password"].is<const char*>() &&
              config["userId"].is<const char*>())) {
            Serial.println("[NVS] Saved Wi-Fi configuration is invalid.");
            prefs.remove("network");
        } else {
            wifiSsid = config["ssid"].as<String>();
            wifiPass = config["password"].as<String>();
            wifiUserId = config["userId"].as<String>();
        }
    } else {
        wifiSsid = prefs.getString("ssid", "");
        wifiPass = prefs.getString("pass", "");
        wifiUserId = prefs.getString("userId", "");
        if (!wifiSsid.isEmpty() && !wifiUserId.isEmpty()) {
            JsonDocument config;
            config["ssid"] = wifiSsid;
            config["password"] = wifiPass;
            config["userId"] = wifiUserId;
            String serializedConfig;
            serializeJson(config, serializedConfig);
            if (prefs.putString("network", serializedConfig) == 0) {
                Serial.println("[NVS] Failed to migrate Wi-Fi configuration.");
            }
        }
    }
    targetTemp = prefs.getFloat("targetTemp", 28.0f);
    mode = prefs.getString("mode", "auto");
    if (!isfinite(targetTemp) || targetTemp < 20.0f || targetTemp > 42.0f) {
        targetTemp = 28.0f;
        prefs.putFloat("targetTemp", targetTemp);
    }
    if (mode != "auto" && mode != "heat" && mode != "cool") {
        mode = "auto";
        prefs.putString("mode", mode);
    }
    WiFi.mode(WIFI_STA);
    deviceId = getDeviceId();
    commissioningMode = wifiSsid.isEmpty() || wifiUserId.isEmpty();
    if (!deviceId.isEmpty()) {
        Serial.printf("[DEVICE] Station MAC / device ID: %s\n", deviceId.c_str());
    }

    // ---- GPIO ----
    pinMode(LED_PIN,      OUTPUT);
    pinMode(HEATER_PIN,   OUTPUT);
    pinMode(MUX_RST_PIN,  OUTPUT);
    pinMode(BOOT_BTN_PIN, INPUT_PULLUP);

    digitalWrite(LED_PIN,     LOW);
    digitalWrite(HEATER_PIN,  LOW);
    digitalWrite(MUX_RST_PIN, HIGH);

    if (commissioningMode) startBleProvisioning();

    reset_mux();

    // ---- I2C buses ----
    defaultI2cReady = Wire.begin(I2C_SDA_DEFAULT, I2C_SCL_DEFAULT);
    if (defaultI2cReady) Wire.setClock(100000);
    Serial.printf("[INIT] Default I2C   SDA:%d SCL:%d\n",
                  I2C_SDA_DEFAULT, I2C_SCL_DEFAULT);

    secondaryI2cReady =
        I2C_SEC.begin(I2C_SDA_TEMP, I2C_SCL_TEMP, 100000);
    Serial.printf("[INIT] Secondary I2C SDA:%d SCL:%d\n",
                  I2C_SDA_TEMP, I2C_SCL_TEMP);
    if (defaultI2cReady) {
        logI2cDevices(Wire, "Default bus");
    } else {
        Serial.println("[I2C] Default bus unavailable; sensor scan deferred.");
        muxRetryAt = millis() + SENSOR_RETRY_INTERVAL_MS;
    }
    if (secondaryI2cReady) {
        logI2cDevices(I2C_SEC, "Secondary bus");
    } else {
        Serial.println("[I2C] Secondary bus unavailable; TMP117 scan deferred.");
    }

    // ---- HX711 ----
    scale.begin(HX711_DAT, HX711_SCK);
    Serial.println("[INIT] HX711 Initialized");

    // ---- TMP117 ----
    tmp117_found = initializeTmp117();
    lastTmp117Retry = millis();

    // ---- Populate OtaConfig ----
    // Firebase URL intentionally set to nullptr — the library uses its
    // own default (kDefaultBootAckBaseUrl) in that case.
    otaConfig.currentVersion            = CURRENT_VERSION;
    otaConfig.versionUrl                = VERSION_URL;
    otaConfig.firmwareUrl               = FIRMWARE_URL;
    otaConfig.deviceId                  = deviceId.c_str();
    otaConfig.firebaseBootAckBaseUrl    = nullptr;
    otaConfig.firebaseAuthToken         = "";

    // ---- WiFi ----
    connectWiFi();

    // ---- OTA check on boot ----
    if (WiFi.status() == WL_CONNECTED) {
#if ENABLE_LEGACY_OTA
        Serial.println("[OTA] Boot check...");
        check_ota(otaConfig);
#endif
    } else {
        Serial.println("[OTA] Boot check skipped; Wi-Fi is not connected.");
    }
    lastOtaCheck = millis();

    Serial.println("=========================================\n");
}

// ===================== LOOP =====================
void loop() {
    static bool wasWifiConnected = false;
    static uint32_t wifiConnectedAt = 0;

    // 1. Boot button handling (highest priority)
    handleBootButton();
    processBleCommands();
    processBleWifiScan();

    // Sample sensors while commissioning is active so BLE diagnostics stay useful offline.
    if (millis() - lastSensorRead >= 1000) {
        readTelemetry();
        lastSensorRead = millis();
        publishBleTelemetry();
    }
    if (millis() - lastSensorLog >= 15000) {
        logTelemetrySummary();
        lastSensorLog = millis();
    }
    if (!tmp117_found &&
        millis() - lastTmp117Retry >= TMP117_RETRY_INTERVAL_MS) {
        lastTmp117Retry = millis();
        if (!secondaryI2cReady) restartSecondaryI2c();
        tmp117_found = initializeTmp117();
    }
    publishBleStatus();
    const bool wifiConnected = WiFi.status() == WL_CONNECTED;
    if (wifiConnected && !wasWifiConnected) {
        wifiConnectedAt = millis();
    } else if (!wifiConnected) {
        wifiConnectedAt = 0;
    }
    wasWifiConnected = wifiConnected;

    // 3. Periodic OTA check (non-blocking interval)
#if ENABLE_LEGACY_OTA
    if (WiFi.status() == WL_CONNECTED &&
        millis() - lastOtaCheck >= OTA_CHECK_MS) {
        check_ota(otaConfig);
        lastOtaCheck = millis();
    }
#endif

    // 4. Keep reconnects independent of BLE and sensor reads.
    if (wifiConnected && commissioningMode &&
        !wifiSsid.isEmpty() && !wifiUserId.isEmpty()) {
        commissioningMode = false;
        Serial.println("[WIFI] Connected; BLE status remains available briefly.");
    }
    if (!wifiConnected ||
        (lastCloudSuccess != 0 &&
         millis() - lastCloudSuccess > COMMAND_TIMEOUT_MS)) {
        powerState = false;
    }
    if (!wifiConnected) {
        if (commissioningMode ||
            wifiConnectStartedAt == 0 ||
            millis() - wifiConnectStartedAt >= WIFI_RETRY_INTERVAL_MS) {
            startBleProvisioning();
        }
        if (!wifiSsid.isEmpty() && !wifiUserId.isEmpty() &&
            millis() - lastWifiRetry >= WIFI_RETRY_INTERVAL_MS) {
            WiFi.reconnect();
            lastWifiRetry = millis();
            wifiConnectStartedAt = millis();
        }
    } else {
        lastWifiRetry = 0;
        if (bleServer != nullptr && !commissioningMode &&
            wifiConnectedAt != 0 &&
            millis() - wifiConnectedAt >= BLE_WIFI_STATUS_GRACE_MS) {
            stopBleProvisioning();
        }
    }
    updateHeaterOutput();
    const bool bleStatusGraceActive =
        wifiConnected && bleServer != nullptr && !commissioningMode &&
        wifiConnectedAt != 0 &&
        millis() - wifiConnectedAt < BLE_WIFI_STATUS_GRACE_MS;
    if (!bleStatusGraceActive &&
        millis() - lastSync >= cloudSyncIntervalMs) {
        syncCloud();
        lastSync = millis();
    }
    waitWithButton(50);
}