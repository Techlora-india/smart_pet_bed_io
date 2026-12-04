# Smart Pet Bed ESP32 firmware

## Build configuration

Copy `include/secrets.example.h` to `include/secrets.h` and set:

- `CLOUDBASE_SYNC_URL`: exact HTTPS HTTP-trigger URL shown after deploying
  `deviceSync` in the CloudBase console.
- `DEVICE_SYNC_API_KEY`: device-only key accepted by `deviceSync`.
- `CLOUDBASE_CA_CERT`: optional PEM trust-anchor override. The checked-in
  DigiCert Global Root G2 certificate is used when this is empty.

`include/secrets.h` is ignored by Git. Do not use the Flutter publishable key
or a PostgreSQL password in the firmware.

The firmware uses `partitions_ble_ota.csv`, a dual-slot layout for 4 MB ESP32
boards. Each OTA slot is 2,031,616 bytes. The current firmware image uses
1,909,040 bytes, leaving about 120 KiB per slot; verify the PlatformIO size
report after adding firmware features. The final 64 KiB data partition stores
ESP-IDF flash core dumps; SPIFFS is not used by this firmware. Because this
partition table enlarges the app slots, flash the new partition table and
firmware over USB once when upgrading from the default layout; its 1,310,720
byte OTA slots cannot install this image. Use `pio run -e esp32dev -t upload`
for that initial flash.

## Provisioning protocol

1. The bed advertises the version 1 BLE service below when Wi-Fi credentials
   are missing, after a prolonged Wi-Fi outage, or after holding GPIO0/BOOT for
   ten seconds. Provisioning writes are enabled only while commissioning. The
   station MAC is read from ESP-IDF hardware MAC data with an eFuse fallback,
   formatted as 12 uppercase hex characters, and printed at boot.
2. The app reads the device ID and protocol version, scans nearby Wi-Fi networks
   through the bed, and writes the SSID, password, and account ID. The bed saves
   the complete configuration to NVS and starts Wi-Fi in the background. BLE
   reports Wi-Fi status for five seconds after connection, then shuts down to
   return its heap to TLS. Wi-Fi retries continue every 15 seconds; BLE starts
   again if Wi-Fi is lost. The app separately reports BLE, Wi-Fi, and CloudBase
   status and never treats "continue anyway" as online. Heater commands remain
   CloudBase-authoritative.
3. There is no AP or HTTP setup fallback. If BLE setup is unavailable, enable
   Bluetooth and app permissions, move the phone near the bed, and hold
   GPIO0/BOOT for ten seconds to reopen BLE commissioning. Hidden SSIDs and
   open networks are supported. The ESP32 only supports 2.4 GHz Wi-Fi.

### BLE GATT contract (protocol version 1)

Service UUID: `4fafc201-1fb5-459e-8fcc-c5c9c331914b`.
The service reserves 32 attribute handles so all provisioning characteristics
and notification descriptors are discoverable.

| Characteristic UUID suffix | Access | Payload |
| --- | --- | --- |
| `d1` | Encrypted read | 12-character uppercase station MAC / device ID |
| `d2` | Encrypted read | One-byte protocol version (`1`) |
| `d3` | Encrypted read, notify | `[wifi, cloud, commissioning, scan, provisionResult]` |
| `d4` | Encrypted write | One-byte command: scan `1`, save Wi-Fi `2`, retry `3` |
| `d5` | Encrypted write | SSID UTF-8 bytes (1–32 bytes) |
| `d6` | Encrypted write | Password UTF-8 bytes (0–63 bytes) |
| `d7` | Encrypted write | Signed-in account ID UTF-8 bytes (1–128 bytes) |
| `d8` | Encrypted notify | Wi-Fi scan result frames, chunked to fit the default BLE MTU |
| `d9` | Encrypted notify | Read-only sensor frames; values are raw/diagnostic only |

Wi-Fi status values are `0=not configured`, `1=connecting`, `2=connected`,
`3=failed`. The cloud byte is `0=not confirmed`, `1=recent successful sync`;
commissioning is `0/1`; scan is `0=idle`, `1=scanning`, `2=complete`,
`3=failed`; provisioning result is `0=pending/idle`, `1=saved`, `2=invalid
credentials`, `3=NVS save failure`, `4=commissioning locked`.

GATT reads/writes and notifications require an encrypted BLE link with LE
Secure Connections and Just Works pairing (bonding enabled, no MITM
authentication). This protects the radio link against passive eavesdropping
but does not authenticate the phone against an active man-in-the-middle. Use a
unique per-device passkey or QR-bound secret before commercial deployment.

The firmware uses Wi-Fi station mode only. BLE is intentionally deinitialized
while Wi-Fi is online to reserve internal RAM for certificate-validated TLS.
If Wi-Fi is lost after configuration, the bed retries in the background and
restarts BLE for status and retry commands. Holding BOOT for ten seconds clears
the saved network and returns the bed to BLE commissioning. Online sensor
telemetry is available through CloudBase; BLE sensor diagnostics are available
while the BLE service is active.

At startup the firmware scans both I2C buses and logs the responding
addresses. It probes TMP117 addresses `0x48`–`0x4B` on SDA 25/SCL 32 and retries
every ten seconds if no valid sensor is available. Heating remains disabled
while the TMP117 is missing or returning invalid readings.

The sensor pinout is unchanged: default I2C SDA 21/SCL 22 behind the
TCA9548A, secondary TMP117 I2C SDA 25/SCL 32, HX711 data GPIO 4/clock GPIO 16,
heater GPIO 19. The firmware reads MLX90614 object/ambient temperatures and
MAX30102 raw IR/red values on multiplexer channels 1–4, plus the HX711 raw
signed count. Missing or invalid sensors are posted with explicit readiness
flags and null readings. A failed default-I2C or mux access is retried after ten
seconds; the bus is restarted before probing again. Missing per-channel sensors
are also probed every ten seconds, while cloud telemetry continues with null
values.

After connecting to home Wi-Fi, the bed posts telemetry every three seconds
and receives the latest desired command from `deviceSync`. Failed sync requests
back off to a maximum 15-second retry interval; a successful sync restores the
three-second interval. The load-cell output is an uncalibrated raw count, not
weight. The MAX30102 values are raw optical counts, not heart rate or SpO2; pet
presence is not inferred. The firmware synchronizes its clock with NTP before
making HTTPS requests so certificate validity checks use the correct time.
HTTP response bodies are transfer-decoded into a bounded 512-byte buffer
before JSON parsing.

## Provisioning and sync diagnostics

Open the PlatformIO serial monitor at 115200 baud:

```powershell
pio device monitor -b 115200
```

Serial logs report BLE commands, credential validation and NVS save outcomes,
home Wi-Fi retries, and time/TLS/CloudBase sync readiness and results. Sensor
values are summarized every 15 seconds. TLS allocation failures report
available/largest heap before the request and after the TLS client is released.
A successful cloud check-in logs one concise `[SYNC] OK` line. Passwords,
account IDs, API keys, and credential payloads are never printed.

The heater is forced off on boot, invalid/stale sensor readings,
over-temperature, Wi-Fi loss, stale cloud responses, and cool mode. Legacy OTA
is disabled by default until its transport is migrated to validated TLS.

The device API key is embedded in firmware, and BLE Just Works does not
authenticate against an active man-in-the-middle. These are prototype
limitations, not a commercial anti-tamper design. A production rollout should
add a unique per-device API key or request signature and a per-device
provisioning credential, plus ESP32 flash/NVS encryption and a hardware thermal
cutoff independent of firmware.
