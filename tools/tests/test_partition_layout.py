import configparser
import sys
import tempfile
import unittest
from pathlib import Path

TOOLS = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(TOOLS))

from partition_layout import (  # noqa: E402
    EXPECTED_LAYOUTS,
    FLASH_4MB,
    FLASH_8MB,
    parse_partition_csv,
    validate_partition_csv,
    validate_repository_layouts,
)
from check_ota_release import (  # noqa: E402
    LEGACY_OTA_SLOT_BYTES,
    MIN_BRIDGE_RESERVE_BYTES,
    MIN_TARGET_RESERVE_BYTES,
    TARGET_4MB_OTA_SLOT_BYTES,
    validate_image_budgets,
)

ROOT = TOOLS.parent


class PartitionLayoutTests(unittest.TestCase):
    def test_platformio_profiles_match_flash_sizes_and_partition_slots(self):
        config = configparser.ConfigParser()
        config.read(ROOT / "platformio.ini")
        self.assertIn("env:esp32dev", config)

        self.assertEqual(config["env:esp32dev"]["board_upload.flash_size"], "4MB")
        self.assertEqual(
            config["env:esp32dev"]["board_build.partitions"],
            "partitions_ble_ota.csv",
        )
        self.assertEqual(
            int(config["env:esp32dev"]["board_upload.maximum_size"]),
            EXPECTED_LAYOUTS["partitions_ble_ota.csv"]["app0"][3],
        )

        self.assertEqual(
            config["env:esp32dev_bridge"]["extends"],
            "env:esp32dev",
        )
        self.assertEqual(
            config["env:esp32dev_bridge"]["board_build.partitions"],
            "partitions_legacy_4mb.csv",
        )
        self.assertEqual(
            int(config["env:esp32dev_bridge"]["board_upload.maximum_size"]),
            LEGACY_OTA_SLOT_BYTES,
        )

        self.assertEqual(
            config["env:esp32dev_migration"]["board_build.partitions"],
            "partitions_ble_ota.csv",
        )
        self.assertEqual(
            config["env:esp32dev_migration"]["build_src_filter"],
            "-<*> +<partition_migration_bridge.cpp>",
        )
        self.assertEqual(
            int(config["env:esp32dev_migration"]["board_upload.maximum_size"]),
            EXPECTED_LAYOUTS["partitions_ble_ota.csv"]["app0"][3],
        )

        self.assertEqual(config["env:esp32dev_8mb"]["board_upload.flash_size"], "8MB")
        self.assertEqual(
            config["env:esp32dev_8mb"]["board_build.partitions"],
            "partitions_ble_ota_8mb.csv",
        )
        self.assertEqual(
            int(config["env:esp32dev_8mb"]["board_upload.maximum_size"]),
            EXPECTED_LAYOUTS["partitions_ble_ota_8mb.csv"]["app0"][3],
        )

    def test_all_repository_layouts_are_valid(self):
        validate_repository_layouts(ROOT)

    def test_existing_4mb_partition_has_maximum_equal_slots(self):
        partitions = parse_partition_csv(ROOT / "partitions_ble_ota.csv")
        self.assertEqual(partitions["app0"][3], 0x1F0000)
        self.assertEqual(partitions["app1"][3], 0x1F0000)
        self.assertEqual(partitions["coredump"][3], 0x10000)
        self.assertEqual(
            partitions["app1"][2] + partitions["app1"][3],
            partitions["coredump"][2],
        )

    def test_future_layout_is_strictly_separate_8mb_profile(self):
        partitions = validate_partition_csv(
            ROOT / "partitions_ble_ota_8mb.csv",
            FLASH_8MB,
            EXPECTED_LAYOUTS["partitions_ble_ota_8mb.csv"],
        )
        self.assertEqual(partitions["app0"][3], 0x3F0000)
        self.assertEqual(partitions["app1"][3], 0x3F0000)
        with self.assertRaisesRegex(ValueError, "beyond flash size"):
            validate_partition_csv(
                ROOT / "partitions_ble_ota_8mb.csv",
                FLASH_4MB,
            )

    def test_legacy_profile_preserves_deployed_offsets(self):
        partitions = validate_partition_csv(
            ROOT / "partitions_legacy_4mb.csv",
            FLASH_4MB,
            EXPECTED_LAYOUTS["partitions_legacy_4mb.csv"],
        )
        self.assertEqual(partitions["app0"][2], 0x10000)
        self.assertEqual(partitions["app1"][2], 0x150000)

    def test_rejects_overlapping_partitions(self):
        invalid_csv = """\
# Name, Type, SubType, Offset, Size, Flags
nvs, data, nvs, 0x9000, 0x5000,
otadata, data, ota, 0xe000, 0x2000,
app0, app, ota_0, 0x10000, 0x140000,
app1, app, ota_1, 0x120000, 0x140000,
"""
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "overlap.csv"
            path.write_text(invalid_csv, encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "overlaps"):
                validate_partition_csv(path, FLASH_4MB)

    def test_rejects_8mb_profile_under_4mb_limit(self):
        with self.assertRaisesRegex(ValueError, "beyond flash size"):
            validate_partition_csv(
                ROOT / "partitions_ble_ota_8mb.csv",
                FLASH_4MB,
                EXPECTED_LAYOUTS["partitions_ble_ota_8mb.csv"],
            )

    def test_release_images_keep_required_ota_headroom(self):
        bridge_limit = LEGACY_OTA_SLOT_BYTES - MIN_BRIDGE_RESERVE_BYTES
        target_limit = TARGET_4MB_OTA_SLOT_BYTES - MIN_TARGET_RESERVE_BYTES
        self.assertEqual(
            validate_image_budgets(
                bridge_limit,
                target_limit,
                TARGET_4MB_OTA_SLOT_BYTES,
            ),
            [],
        )
        self.assertTrue(
            validate_image_budgets(
                bridge_limit + 1,
                target_limit,
                TARGET_4MB_OTA_SLOT_BYTES,
            )
        )
        self.assertTrue(
            validate_image_budgets(
                bridge_limit,
                target_limit + 1,
                TARGET_4MB_OTA_SLOT_BYTES,
            )
        )


if __name__ == "__main__":
    unittest.main()
