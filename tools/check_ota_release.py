import argparse
from pathlib import Path


LEGACY_OTA_SLOT_BYTES = 0x140000
TARGET_4MB_OTA_SLOT_BYTES = 0x1F0000
MIN_BRIDGE_RESERVE_BYTES = 0x20000
MIN_TARGET_RESERVE_BYTES = 0x10000


def validate_image_budgets(bridge_size, firmware_size, target_slot_size):
    bridge_limit = LEGACY_OTA_SLOT_BYTES - MIN_BRIDGE_RESERVE_BYTES
    target_limit = target_slot_size - MIN_TARGET_RESERVE_BYTES
    errors = []
    if bridge_size <= 0 or bridge_size > bridge_limit:
        errors.append(
            f"bridge image must be 1..{bridge_limit} bytes to fit the legacy slot "
            f"with {MIN_BRIDGE_RESERVE_BYTES}-byte reserve"
        )
    if firmware_size <= 0 or firmware_size > target_limit:
        errors.append(
            f"target image must be 1..{target_limit} bytes to preserve a "
            f"{MIN_TARGET_RESERVE_BYTES}-byte OTA reserve"
        )
    return errors


def main():
    parser = argparse.ArgumentParser(
        description="Check bridge and application images before OTA release."
    )
    parser.add_argument("--bridge", required=True, type=Path)
    parser.add_argument("--firmware", required=True, type=Path)
    parser.add_argument(
        "--target-slot-bytes",
        type=lambda value: int(value, 0),
        default=TARGET_4MB_OTA_SLOT_BYTES,
    )
    args = parser.parse_args()

    bridge_size = args.bridge.stat().st_size
    firmware_size = args.firmware.stat().st_size
    errors = validate_image_budgets(
        bridge_size,
        firmware_size,
        args.target_slot_bytes,
    )
    if errors:
        for error in errors:
            print(f"ERROR: {error}")
        return 1

    print(
        f"Bridge: {bridge_size:,} bytes "
        f"({LEGACY_OTA_SLOT_BYTES - bridge_size:,} bytes legacy-slot headroom)"
    )
    print(
        f"Firmware: {firmware_size:,} bytes "
        f"({args.target_slot_bytes - firmware_size:,} bytes target-slot headroom)"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
