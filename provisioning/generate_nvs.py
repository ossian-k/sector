#!/usr/bin/env python3
"""
Generate NVS partition binaries from CSV files for each car environment.

Usage:
    python provisioning/generate_nvs.py

Outputs one .bin file per car into provisioning/:
    nvs_o.bin, nvs_an.bin, nvs_m.bin, nvs_r.bin, nvs_am.bin

Fill in wifi_ssid and wifi_pass in the CSV files before running.
"""

import os
import subprocess
import sys
from pathlib import Path

CARS = ["o", "an", "m", "r", "am"]
NVS_SIZE = "0x6000"
SCRIPT_DIR = Path(__file__).parent

# Common locations for nvs_partition_gen.py within PlatformIO packages
CANDIDATE_PATHS = [
    Path.home() / ".platformio" / "packages" / "framework-arduinoespressif32" / "tools" / "partitions" / "nvs_partition_gen.py",
    Path.home() / ".platformio" / "packages" / "framework-arduinoespressif32" / "tools" / "nvs_partition_gen.py",
    Path.home() / ".platformio" / "packages" / "tool-esptoolpy" / "nvs_partition_gen.py",
    # Windows alternate drive layouts
    Path("C:/Users") / os.environ.get("USERNAME", "") / ".platformio" / "packages" / "framework-arduinoespressif32" / "tools" / "partitions" / "nvs_partition_gen.py",
]


def find_nvs_partition_gen():
    for candidate in CANDIDATE_PATHS:
        if candidate.exists():
            return candidate
    return None


def main():
    tool = find_nvs_partition_gen()
    if tool is None:
        print("ERROR: nvs_partition_gen.py not found.")
        print()
        print("Make sure PlatformIO and the ESP32 Arduino framework are installed:")
        print("  pio platform install espressif32")
        print()
        print("Then search manually with:")
        if sys.platform == "win32":
            print("  dir /s /b %USERPROFILE%\\.platformio\\nvs_partition_gen.py")
        else:
            print("  find ~/.platformio -name nvs_partition_gen.py")
        sys.exit(1)

    print(f"Using: {tool}")
    print()

    errors = []
    for car in CARS:
        csv_path = SCRIPT_DIR / f"nvs_{car}.csv"
        bin_path = SCRIPT_DIR / f"nvs_{car}.bin"

        # Warn if credentials are still placeholder
        csv_text = csv_path.read_text()
        if "CHANGE_ME" in csv_text:
            print(f"WARNING: {csv_path.name} still contains CHANGE_ME — fill in credentials before flashing.")

        cmd = [sys.executable, str(tool), "generate", str(csv_path), str(bin_path), NVS_SIZE]
        result = subprocess.run(cmd, capture_output=True, text=True)

        if result.returncode == 0:
            print(f"  OK  nvs_{car}.bin ({os.path.getsize(bin_path)} bytes)")
        else:
            print(f"  FAIL  nvs_{car}.bin")
            print(result.stderr.strip())
            errors.append(car)

    print()
    if errors:
        print(f"Failed to generate binaries for: {', '.join(errors)}")
        sys.exit(1)
    else:
        print("All NVS binaries generated successfully.")
        print("Flash a specific car with:")
        print("  pio run -e <car> --target upload")


if __name__ == "__main__":
    main()
