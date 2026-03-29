#!/usr/bin/env python3
"""
Generate NVS partition binaries from CSV files for each car environment.

Usage (must use PlatformIO's bundled Python, not system Python):
    ~\.platformio\penv\Scripts\python provisioning/generate_nvs.py

Outputs one .bin file per car into provisioning/.
Car names are discovered automatically from nvs_*.csv files in the same directory.

Fill in wifi_ssid_<n> and wifi_pass_<n> in the CSV files before running.

Requires esp-idf-nvs-partition-gen installed into PlatformIO's Python environment:
    ~\.platformio\penv\Scripts\pip install esp-idf-nvs-partition-gen
"""

import argparse
import os
import sys
from pathlib import Path

try:
    from esp_idf_nvs_partition_gen import nvs_partition_gen
except ImportError:
    print("ERROR: esp-idf-nvs-partition-gen is not installed.")
    print()
    print("Install it into PlatformIO's Python environment with:")
    print(r"  ~\.platformio\penv\Scripts\pip install esp-idf-nvs-partition-gen")
    print()
    print("Then re-run this script using PlatformIO's Python:")
    print(r"  ~\.platformio\penv\Scripts\python provisioning/generate_nvs.py")
    sys.exit(1)

NVS_SIZE = "0x6000"
SCRIPT_DIR = Path(__file__).parent


def main():
    csv_files = sorted(SCRIPT_DIR.glob("nvs_*.csv"))
    cars = [f.stem[len("nvs_"):] for f in csv_files]

    if not cars:
        print("ERROR: No CSV files found in provisioning/.")
        print("CSV files should be named nvs_<car>.csv (e.g. nvs_car1.csv).")
        sys.exit(1)

    print(f"Found {len(cars)} car(s): {', '.join(cars)}")
    print()

    errors = []
    for car in cars:
        csv_path = SCRIPT_DIR / f"nvs_{car}.csv"
        bin_path = SCRIPT_DIR / f"nvs_{car}.bin"

        # Warn if credentials are still placeholder
        csv_text = csv_path.read_text()
        if "CHANGE_ME" in csv_text:
            print(f"WARNING: {csv_path.name} still contains CHANGE_ME — fill in credentials before flashing.")

        try:
            args = argparse.Namespace(
                input=[str(csv_path)],
                output=bin_path.name,
                outdir=str(SCRIPT_DIR),
                size=NVS_SIZE,
                version=2,
            )
            nvs_partition_gen.generate(args)
            print(f"  OK  nvs_{car}.bin ({os.path.getsize(bin_path)} bytes)")
        except Exception as e:
            print(f"  FAIL  nvs_{car}.bin")
            print(str(e))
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
