#include <Arduino.h>
#include <ArduinoJson.h>
#include <algorithm>
#include <HTTPClient.h>
#include <Preferences.h>
#include <Update.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <esp_flash.h>
#include <esp_mac.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <mbedtls/sha256.h>
#include <time.h>

#include "github_root_ca.h"
#include "migration_partition_tables.h"

namespace {

constexpr uint32_t kFlash4MbBytes = 0x400000;
constexpr uint32_t kPartitionTableOffset = 0x8000;
constexpr uint32_t kPartitionTableBytes = 0x1000;
constexpr uint32_t kOta0Offset = 0x10000;
constexpr uint32_t kLegacyOtaSlotBytes = 0x140000;
constexpr uint32_t kWifiStableMs = 30000;
constexpr uint32_t kRetryDelayMs = 60000;
constexpr time_t kMinimumValidTime = 1700000000;
constexpr uint8_t kMigrationTableWriteStarted = 1;
constexpr uint8_t kMigrationTargetTableReady = 2;

constexpr char kBridgeFirmwareUrl[] =
    "https://raw.githubusercontent.com/Techlora-india/smart_pet_bed_io/main/releases/bridge_firmware.bin";
constexpr char kTargetFirmwareUrl[] =
    "https://raw.githubusercontent.com/Techlora-india/smart_pet_bed_io/main/releases/prod_firmware_v5.bin";
constexpr char kTargetChecksumUrl[] =
    "https://raw.githubusercontent.com/Techlora-india/smart_pet_bed_io/main/releases/firmware.bin.sha256";

alignas(4) uint8_t gCurrentPartitionTable[kPartitionTableBytes];
alignas(4) uint8_t gPreviousPartitionTable[kPartitionTableBytes];
alignas(4) uint8_t gPartitionTableWriteBuffer[kPartitionTableBytes];
Preferences gWifiPreferences;
Preferences gMigrationPreferences;
String gWifiSsid;
String gWifiPassword;
uint32_t gWifiConnectedAt = 0;
uint32_t gNextAttemptAt = 0;
uint32_t gLastWifiRetryAt = 0;
bool gWifiConnectStarted = false;

bool readPartitionTable(uint8_t* output) {
  return esp_flash_read(nullptr, output, kPartitionTableOffset,
                        kPartitionTableBytes) == ESP_OK;
}

bool writePartitionTableImage(const uint8_t* image) {
  memcpy(gPartitionTableWriteBuffer, image, kPartitionTableBytes);
  if (esp_flash_default_chip == nullptr ||
      esp_flash_default_chip->os_func == nullptr) {
    Serial.println("[MIG] Flash driver is unavailable; table unchanged.");
    return false;
  }

  esp_flash_t tableChip = *esp_flash_default_chip;
  esp_flash_os_functions_t tableOs = *tableChip.os_func;
  // Bypass only the generic protected-region check for this fixed, validated table sector.
  tableOs.region_protected = nullptr;
  tableChip.os_func = &tableOs;

  Serial.println("[MIG] Erasing partition-table sector 8.");
  Serial.flush();
  const esp_err_t eraseResult = esp_flash_erase_region(
      &tableChip, kPartitionTableOffset, kPartitionTableBytes);
  if (eraseResult != ESP_OK) {
    Serial.printf("[MIG] Partition-table erase failed (error=0x%x).\n",
                  static_cast<unsigned int>(eraseResult));
    return false;
  }

  Serial.println("[MIG] Writing partition-table image.");
  const esp_err_t writeResult = esp_flash_write(
      &tableChip, gPartitionTableWriteBuffer, kPartitionTableOffset,
      kPartitionTableBytes);
  if (writeResult != ESP_OK) {
    Serial.printf("[MIG] Partition-table write failed (error=0x%x).\n",
                  static_cast<unsigned int>(writeResult));
    return false;
  }

  Serial.println("[MIG] Verifying partition-table read-back.");
  if (!readPartitionTable(gCurrentPartitionTable) ||
      memcmp(gCurrentPartitionTable, gPartitionTableWriteBuffer,
             kPartitionTableBytes) != 0) {
    Serial.println("[MIG] Partition-table read-back verification failed.");
    return false;
  }
  return true;
}

bool isCurrentProfileRunningFromOta0() {
  const esp_partition_t* running = esp_ota_get_running_partition();
  return running != nullptr && running->address == kOta0Offset;
}

bool waitForSystemTime() {
  configTime(0, 0, "pool.ntp.org", "time.google.com",
             "time.cloudflare.com");
  const uint32_t startedAt = millis();
  while (time(nullptr) < kMinimumValidTime &&
         millis() - startedAt < 60000) {
    delay(250);
  }
  if (time(nullptr) < kMinimumValidTime) {
    Serial.println("[MIG] TLS time check unavailable; retrying later.");
    return false;
  }
  return true;
}

int nibble(char value) {
  if (value >= '0' && value <= '9') return value - '0';
  if (value >= 'a' && value <= 'f') return value - 'a' + 10;
  if (value >= 'A' && value <= 'F') return value - 'A' + 10;
  return -1;
}

void logHttpsFailure(const char* operation, int status,
                     WiFiClientSecure& client, uint32_t freeHeapBefore,
                     uint32_t largestBlockBefore) {
  char tlsError[128] = {};
  const int tlsErrorCode = client.lastError(tlsError, sizeof(tlsError));
  if (tlsErrorCode == -32512) {
    Serial.printf(
        "[MIG] %s TLS memory failure (HTTP %d); heap free/largest=%u/%u KB.\n",
        operation, status,
        static_cast<unsigned>(freeHeapBefore / 1024),
        static_cast<unsigned>(largestBlockBefore / 1024));
  } else if (tlsErrorCode != 0) {
    Serial.printf("[MIG] %s transport/TLS failed (HTTP %d, error %d: %s).\n",
                  operation, status, tlsErrorCode, tlsError);
  } else {
    Serial.printf("[MIG] %s request failed (HTTP %d).\n", operation, status);
  }
}

bool startWifi() {
  if (!gWifiPreferences.begin("wifi", true)) {
    Serial.println("[MIG] Wi-Fi settings unavailable.");
    return false;
  }

  const String savedNetwork = gWifiPreferences.getString("network", "");
  if (!savedNetwork.isEmpty()) {
    JsonDocument configuration;
    if (deserializeJson(configuration, savedNetwork) == DeserializationError::Ok) {
      gWifiSsid = configuration["ssid"] | "";
      gWifiPassword = configuration["password"] | "";
    }
  }
  if (gWifiSsid.isEmpty()) {
    gWifiSsid = gWifiPreferences.getString("ssid", "");
    gWifiPassword = gWifiPreferences.getString("pass", "");
  }
  gWifiPreferences.end();

  if (gWifiSsid.isEmpty()) {
    Serial.println("[MIG] No saved Wi-Fi; bridge is waiting.");
    return false;
  }

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(gWifiSsid.c_str(), gWifiPassword.c_str());
  gWifiConnectStarted = true;
  Serial.println("[MIG] Connecting to saved Wi-Fi.");
  return true;
}

bool wifiReady() {
  if (WiFi.status() != WL_CONNECTED) {
    gWifiConnectedAt = 0;
    if (gWifiConnectStarted && millis() - gLastWifiRetryAt >= 15000) {
      gLastWifiRetryAt = millis();
      WiFi.begin(gWifiSsid.c_str(), gWifiPassword.c_str());
    }
    return false;
  }
  if (gWifiConnectedAt == 0) {
    gWifiConnectedAt = millis();
    Serial.println("[MIG] Wi-Fi connected; waiting for a stable link.");
  }
  return millis() - gWifiConnectedAt >= kWifiStableMs;
}

bool getSha256Manifest(uint8_t expected[32]) {
  IPAddress githubAddress;
  if (WiFi.hostByName("raw.githubusercontent.com", githubAddress) != 1) {
    Serial.println("[MIG] Checksum DNS lookup failed.");
    return false;
  }

  const uint32_t freeHeapBefore = ESP.getFreeHeap();
  const uint32_t largestBlockBefore = ESP.getMaxAllocHeap();
  Serial.printf("[MIG] Checksum host resolved to %s; time=%lu; heap=%u/%u KB.\n",
                githubAddress.toString().c_str(),
                static_cast<unsigned long>(time(nullptr)),
                static_cast<unsigned>(freeHeapBefore / 1024),
                static_cast<unsigned>(largestBlockBefore / 1024));

  WiFiClientSecure client;
  client.setCACert(GITHUB_ROOT_CA);
  HTTPClient http;
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.setTimeout(20000);
  if (!http.begin(client, kTargetChecksumUrl)) {
    Serial.println("[MIG] Checksum URL could not be opened.");
    return false;
  }

  const int status = http.GET();
  if (status != HTTP_CODE_OK) {
    logHttpsFailure("Checksum download", status, client, freeHeapBefore,
                    largestBlockBefore);
    http.end();
    return false;
  }

  String manifest = http.getString();
  http.end();
  manifest.trim();
  if (manifest.length() < 64) {
    Serial.println("[MIG] Checksum manifest is invalid.");
    return false;
  }

  for (size_t i = 0; i < 32; ++i) {
    const int high = nibble(manifest[i * 2]);
    const int low = nibble(manifest[i * 2 + 1]);
    if (high < 0 || low < 0) {
      Serial.println("[MIG] Checksum manifest is not hexadecimal.");
      return false;
    }
    expected[i] = static_cast<uint8_t>((high << 4) | low);
  }
  return true;
}

bool installImage(const char* url, const uint8_t* expectedSha256) {
  const uint32_t freeHeapBefore = ESP.getFreeHeap();
  const uint32_t largestBlockBefore = ESP.getMaxAllocHeap();
  WiFiClientSecure client;
  client.setCACert(GITHUB_ROOT_CA);
  HTTPClient http;
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.setTimeout(20000);
  if (!http.begin(client, url)) {
    Serial.println("[MIG] Firmware URL could not be opened.");
    return false;
  }

  const int status = http.GET();
  if (status != HTTP_CODE_OK) {
    logHttpsFailure("Firmware download", status, client, freeHeapBefore,
                    largestBlockBefore);
    http.end();
    return false;
  }

  const int contentLength = http.getSize();
  if (contentLength <= 0 ||
      (expectedSha256 != nullptr &&
       static_cast<uint32_t>(contentLength) > 0x1F0000)) {
    Serial.println("[MIG] Firmware size is invalid for this OTA slot.");
    http.end();
    return false;
  }

  WiFiClient* stream = http.getStreamPtr();
  if (stream == nullptr || !Update.begin(static_cast<size_t>(contentLength))) {
    Serial.printf("[MIG] OTA slot rejected firmware (%d bytes).\n",
                  contentLength);
    http.end();
    return false;
  }

  mbedtls_sha256_context sha;
  mbedtls_sha256_init(&sha);
  const bool hashStarted = expectedSha256 == nullptr ||
      mbedtls_sha256_starts(&sha, 0) == 0;
  if (!hashStarted) {
    Update.abort();
    mbedtls_sha256_free(&sha);
    http.end();
    return false;
  }

  uint8_t buffer[2048];
  uint32_t totalWritten = 0;
  uint32_t lastProgressAt = millis();
  bool writeOk = true;
  while (totalWritten < static_cast<uint32_t>(contentLength)) {
    const int available = stream->available();
    if (available <= 0) {
      if (!http.connected() ||
          millis() - lastProgressAt > 20000) {
        writeOk = false;
        break;
      }
      delay(2);
      continue;
    }

    const size_t remaining =
        static_cast<size_t>(contentLength) -
        static_cast<size_t>(totalWritten);
    const size_t requested = std::min<size_t>(
        sizeof(buffer),
        std::min<size_t>(static_cast<size_t>(available), remaining));
    const size_t received = stream->readBytes(
        reinterpret_cast<char*>(buffer), requested);
    if (received == 0 ||
        Update.write(buffer, received) != received) {
      writeOk = false;
      break;
    }
    if (expectedSha256 != nullptr &&
        mbedtls_sha256_update(&sha, buffer, received) != 0) {
      writeOk = false;
      break;
    }
    totalWritten += static_cast<uint32_t>(received);
    lastProgressAt = millis();
  }

  uint8_t actualSha256[32] = {};
  bool checksumOk = expectedSha256 == nullptr;
  if (expectedSha256 != nullptr && writeOk &&
      totalWritten == static_cast<uint32_t>(contentLength)) {
    checksumOk =
        mbedtls_sha256_finish(&sha, actualSha256) == 0 &&
        memcmp(actualSha256, expectedSha256, sizeof(actualSha256)) == 0;
  }
  mbedtls_sha256_free(&sha);

  const bool success =
      writeOk && checksumOk &&
      totalWritten == static_cast<uint32_t>(contentLength) &&
      Update.end() && Update.isFinished();
  if (!success) {
    Update.abort();
    Serial.println(checksumOk
        ? "[MIG] Firmware write failed; bridge will retry."
        : "[MIG] Firmware checksum mismatch; bridge will retry.");
  }

  http.end();
  return success;
}

bool restorePartitionTable() {
  if (!writePartitionTableImage(gPreviousPartitionTable)) {
    Serial.println("[MIG] CRITICAL: could not restore the previous table.");
    return false;
  }
  Serial.println("[MIG] Previous table restored after write verification failed.");
  return true;
}

bool writeTargetPartitionTable() {
  if (!readPartitionTable(gPreviousPartitionTable) ||
      memcmp(gPreviousPartitionTable, kLegacyPartitionTable,
             kPartitionTableBytes) != 0) {
    Serial.println("[MIG] Refusing to rewrite an unknown partition table.");
    return false;
  }

  if (!gMigrationPreferences.begin("pt_mig", false) ||
      gMigrationPreferences.putUChar("phase", kMigrationTableWriteStarted) == 0) {
    Serial.println("[MIG] Could not persist migration state; table unchanged.");
    return false;
  }
  gMigrationPreferences.end();

  Serial.println("[MIG] Writing validated 4 MB partition table at 0x8000.");
  if (!writePartitionTableImage(kTargetPartitionTable)) {
    restorePartitionTable();
    return false;
  }

  Serial.println("[MIG] Target table verified; rebooting.");
  delay(1000);
  ESP.restart();
  return true;
}

void runMigrationStep() {
  if (millis() < gNextAttemptAt) return;
  gNextAttemptAt = millis() + kRetryDelayMs;

  if (ESP.getFlashChipSize() != kFlash4MbBytes) {
    Serial.printf("[MIG] Refusing unsupported flash size (%u bytes).\n",
                  ESP.getFlashChipSize());
    return;
  }
  if (!wifiReady()) return;
  if (time(nullptr) < kMinimumValidTime && !waitForSystemTime()) return;

  if (!readPartitionTable(gCurrentPartitionTable)) {
    Serial.println("[MIG] Could not read the partition table.");
    return;
  }

  const bool targetTable =
      memcmp(gCurrentPartitionTable, kTargetPartitionTable,
             kPartitionTableBytes) == 0;
  const bool legacyTable =
      memcmp(gCurrentPartitionTable, kLegacyPartitionTable,
             kPartitionTableBytes) == 0;
  if (!targetTable && !legacyTable) {
    Serial.println("[MIG] Unknown table; refusing all flash writes.");
    return;
  }

  if (!isCurrentProfileRunningFromOta0()) {
    Serial.println("[MIG] Moving bridge to ota_0 before migration.");
    if (installImage(kBridgeFirmwareUrl, nullptr)) {
      delay(1000);
      ESP.restart();
    }
    return;
  }

  if (legacyTable) {
    writeTargetPartitionTable();
    return;
  }

  if (!gMigrationPreferences.begin("pt_mig", false)) {
    Serial.println("[MIG] Could not open migration state.");
    return;
  }
  gMigrationPreferences.putUChar("phase", kMigrationTargetTableReady);
  gMigrationPreferences.end();

  uint8_t expectedSha256[32];
  if (!getSha256Manifest(expectedSha256)) return;

  Serial.println("[MIG] Installing full firmware into the new inactive slot.");
  if (installImage(kTargetFirmwareUrl, expectedSha256)) {
    Serial.println("[MIG] Firmware verified; rebooting into the new image.");
    delay(1000);
    ESP.restart();
  }
}

}  // namespace

void setup() {
  pinMode(19, OUTPUT);
  digitalWrite(19, LOW);
  Serial.begin(115200);
  delay(1000);
  Serial.println("\n[OTA-MIG] 4 MB partition bridge starting.");

  if (ESP.getFlashChipSize() != kFlash4MbBytes) {
    Serial.printf("[MIG] Unsupported flash size: %u bytes; no writes enabled.\n",
                  ESP.getFlashChipSize());
    return;
  }

  const esp_partition_t* running = esp_ota_get_running_partition();
  if (running == nullptr) {
    Serial.println("[MIG] Running partition unavailable; no writes enabled.");
    return;
  }
  Serial.printf("[MIG] Running app at 0x%08X.\n", running->address);
  startWifi();
}

void loop() {
  runMigrationStep();
  delay(100);
}
