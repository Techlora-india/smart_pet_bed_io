Import("env")

import subprocess
import sys
from pathlib import Path

project_dir = Path(env["PROJECT_DIR"])
sys.path.insert(0, str(project_dir / "tools"))

from partition_layout import validate_repository_layouts


if env["PIOENV"] in {"esp32dev_bridge", "esp32dev_migration"}:
    build_dir = Path(env.subst("$BUILD_DIR"))
    framework_dir = env.PioPlatform().get_package_dir(
        "framework-arduinoespressif32"
    )
    generator = Path(framework_dir) / "tools" / "gen_esp32part.py"
    if not generator.is_file():
        raise RuntimeError(f"Espressif partition generator not found: {generator}")

    validate_repository_layouts(project_dir)
    tables = (
        ("partitions_legacy_4mb.csv", "kLegacyPartitionTable"),
        ("partitions_ble_ota.csv", "kTargetPartitionTable"),
    )
    generated_arrays = []

    for csv_name, array_name in tables:
        csv_path = project_dir / csv_name
        binary_path = build_dir / (csv_path.stem + ".bin")
        subprocess.run(
            [
                sys.executable,
                str(generator),
                "--flash-size",
                "4MB",
                str(csv_path),
                str(binary_path),
            ],
            check=True,
        )
        table = binary_path.read_bytes()
        if not table or len(table) > 0x1000:
            raise RuntimeError(
                f"{csv_name} generated {len(table)} bytes; expected <= 4096"
            )
        table = table.ljust(0x1000, b"\xFF")
        values = ", ".join(f"0x{byte:02X}" for byte in table)
        generated_arrays.append(
            f"alignas(4) static const uint8_t {array_name}[0x1000] = {{\n"
            f"  {values}\n"
            "};\n"
        )

    header = (
        "#pragma once\n"
        "#include <stdint.h>\n\n"
        + "\n".join(generated_arrays)
    )
    build_dir.mkdir(parents=True, exist_ok=True)
    (build_dir / "migration_partition_tables.h").write_text(
        header,
        encoding="ascii",
    )
    env.Append(CPPPATH=[str(build_dir)])
