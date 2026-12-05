import csv
from pathlib import Path


FLASH_4MB = 0x400000
FLASH_8MB = 0x800000

EXPECTED_LAYOUTS = {
    "partitions_legacy_4mb.csv": {
        "nvs": ("data", "nvs", 0x9000, 0x5000),
        "otadata": ("data", "ota", 0xE000, 0x2000),
        "app0": ("app", "ota_0", 0x10000, 0x140000),
        "app1": ("app", "ota_1", 0x150000, 0x140000),
        "spiffs": ("data", "spiffs", 0x290000, 0x160000),
        "coredump": ("data", "coredump", 0x3F0000, 0x10000),
    },
    "partitions_ble_ota.csv": {
        "nvs": ("data", "nvs", 0x9000, 0x5000),
        "otadata": ("data", "ota", 0xE000, 0x2000),
        "app0": ("app", "ota_0", 0x10000, 0x1F0000),
        "app1": ("app", "ota_1", 0x200000, 0x1F0000),
        "coredump": ("data", "coredump", 0x3F0000, 0x10000),
    },
    "partitions_ble_ota_8mb.csv": {
        "nvs": ("data", "nvs", 0x9000, 0x5000),
        "otadata": ("data", "ota", 0xE000, 0x2000),
        "app0": ("app", "ota_0", 0x10000, 0x3F0000),
        "app1": ("app", "ota_1", 0x400000, 0x3F0000),
        "coredump": ("data", "coredump", 0x7F0000, 0x10000),
    },
}


def parse_partition_csv(path):
    partitions = {}
    with Path(path).open(encoding="utf-8", newline="") as stream:
        for line_number, row in enumerate(csv.reader(stream), 1):
            if not row or not row[0].strip() or row[0].lstrip().startswith("#"):
                continue
            row = [field.strip() for field in row]
            if len(row) < 5:
                raise ValueError(f"{path}:{line_number}: expected at least 5 fields")
            name, partition_type, subtype, offset, size = row[:5]
            if name in partitions:
                raise ValueError(f"{path}:{line_number}: duplicate partition {name}")
            try:
                partitions[name] = (
                    partition_type,
                    subtype,
                    int(offset, 0),
                    int(size, 0),
                )
            except ValueError as error:
                raise ValueError(
                    f"{path}:{line_number}: offset and size must be numeric"
                ) from error
    return partitions


def validate_partition_csv(path, flash_size, expected=None):
    partitions = parse_partition_csv(path)
    if not partitions:
        raise ValueError(f"{path}: no partitions found")

    spans = []
    for name, (partition_type, _subtype, offset, size) in partitions.items():
        alignment = 0x10000 if partition_type == "app" else 0x1000
        if offset < 0 or size <= 0 or offset % alignment or size % alignment:
            raise ValueError(f"{path}: {name} has invalid size or alignment")
        end = offset + size
        if end > flash_size:
            raise ValueError(
                f"{path}: {name} ends at 0x{end:X}, beyond flash size 0x{flash_size:X}"
            )
        spans.append((offset, end, name))

    spans.sort()
    for previous, current in zip(spans, spans[1:]):
        if previous[1] > current[0]:
            raise ValueError(f"{path}: {previous[2]} overlaps {current[2]}")

    if expected is not None:
        for name, expected_entry in expected.items():
            if partitions.get(name) != expected_entry:
                raise ValueError(
                    f"{path}: {name} expected {expected_entry}, "
                    f"got {partitions.get(name)}"
                )

    app_slots = [
        partition
        for partition in partitions.values()
        if partition[0] == "app" and partition[1] in {"ota_0", "ota_1"}
    ]
    if len(app_slots) != 2 or app_slots[0][3] != app_slots[1][3]:
        raise ValueError(f"{path}: expected two equally sized OTA slots")
    if partitions.get("otadata", (None, None))[1] != "ota":
        raise ValueError(f"{path}: missing OTA data partition")
    return partitions


def validate_repository_layouts(root):
    root = Path(root)
    layouts = [
        ("partitions_legacy_4mb.csv", FLASH_4MB),
        ("partitions_ble_ota.csv", FLASH_4MB),
        ("partitions_ble_ota_8mb.csv", FLASH_8MB),
    ]
    for filename, flash_size in layouts:
        validate_partition_csv(
            root / filename,
            flash_size,
            EXPECTED_LAYOUTS[filename],
        )
