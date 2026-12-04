# Remote ESP32 Partition Table Migration via GitHub OTA (PlatformIO + Arduino)

## Context & Goal
I have remote ESP32 devices already deployed in the field running an **older default partition table** (where `app0` / `app1` OTA slots are too small for my new `firmware.bin`) and **GitHub-based OTA updates**. Because physical USB/serial access is unavailable, I cannot simply flash a new partition table over wire, and pushing the large `firmware.bin` directly fails with a size/partition limit error.

Help me implement a **two-step GitHub OTA bridge workflow** in **PlatformIO using the Arduino framework** (and optionally check size-reduction flags first) so remote devices can safely update their partition table at `0x8000` and then download the larger `firmware.bin`.

---

## Key Constraints & Architecture Rules
1. **Framework & Tooling:** PlatformIO (`espressif32`) with the **Arduino framework** (`framework = arduino`). Avoid forcing a full switch to ESP-IDF unless strictly necessary.
2. **Why Standard OTA Fails:** OTA updates only write `firmware.bin` into the inactive app slot (`app0` or `app1`); they do not overwrite the partition table at flash address `0x8000`.
3. **Two-Step Bridge Flow:**
   - **Step 1 — Bridge Firmware (fits in OLD partition size):** Built with the **old** partition CSV so it fits inside the client's existing OTA slot and can be pushed via my current GitHub OTA flow.
   - **Step 2 — Ensure Running from `app0` (`0x10000`):** Check `esp_ota_get_running_partition()`. If running on `app1`, trigger an OTA/copy so it runs from `app0` before expanding `app0` and shifting `app1`.
   - **Step 3 — Rewrite Partition Table at `0x8000` (4 KB / Sector 8):** Embed the compiled `partitions.bin` (from the new target partition CSV) as a C byte array (`const uint8_t new_partition_table[]`), erase sector `8` (`0x8000`), and write the 4 KB padded sector using low-level ROM SPI flash calls (`esp_rom_spiflash_erase_sector` / `esp_rom_spiflash_write`, or `spi_flash_erase_sector` / `spi_flash_write` depending on core/chip).
   - **Step 4 — Reboot & Pull Full `firmware.bin`:** Restart the ESP32 so the bootloader loads the new partition table from `0x8000`, then let the bridge firmware download the full-sized `firmware.bin` from GitHub into the enlarged OTA slot.
4. **Safety & Offset Preservation:**
   - Keep `nvs`, `otadata`, and `phy_init` at their existing offsets so Wi-Fi credentials, stored configs, and OTA slot selection aren't broken.
   - Warn clearly about power-loss risk during the ~100ms erase/write of sector `0x8000` and advise testing on a local board flashed with the old partition table first.

---

## What I Need You (Copilot) to Provide
1. **Alternative Check — Binary Size Reduction in `platformio.ini`:** Show `build_unflags` and `build_flags` (e.g., `-Os`, `-DCORE_DEBUG_LEVEL=0`, disabling unused features) to check if the new `firmware.bin` can fit without touching partitions.
2. **Custom Partition CSV & `platformio.ini` Setup:** Show how to configure `board_build.partitions` for the target firmware and generate `partitions.bin`.
3. **Helper Script / Instructions for `partitions.bin` -> C Array:** Show how to convert `.pio/build/<env>/partitions.bin` into a `const uint8_t` array safely.
4. **Bridge Firmware Code (Arduino + PlatformIO):** Provide clean, well-commented C++ code showing:
   - Checking the active running partition (`app0` vs `app1`)
   - Checking whether `0x8000` already matches the target partition table (idempotency so it doesn't rewrite on every boot)
   - Safely erasing/writing sector `8` (`0x8000`) and rebooting
   - Hooking into my GitHub OTA flow to fetch the full `firmware.bin` after reboot

---

## My Project Details (Fill Before Running Prompt)
- **ESP32 Chip / Board:** `<!-- e.g., esp32dev, esp32-s3-devkitc-1, esp32-c3-devkitm-1 -->`
- **Flash Size:** `<!-- e.g., 4MB, 8MB, 16MB -->`
- **PlatformIO `platform` / Arduino Core Version:** `<!-- e.g., espressif32 @ 6.x.x -->`
- **Old Partition Scheme / CSV:** `<!-- e.g., default.csv (1.25MB app) or custom CSV -->`
- **New Partition CSV:** `<!-- Paste your new partitions.csv contents here -->`
- **New `firmware.bin` Size vs. Current OTA Partition Size:** `<!-- e.g., 1.65 MB vs 1.25 MB -->`
- **Current GitHub OTA Logic:** `<!-- Paste your existing OTA function/snippet here -->`
