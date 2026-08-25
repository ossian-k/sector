#!/usr/bin/env python3
"""
Generate matched ESP-NOW key material for the fleet (wiki/ESP_NOW_Sync_Plan.md
§4, §8 Phase E) and merge it into the existing per-car NVS CSVs plus a new
gateway NVS CSV, so a car and the gateway can never end up with mismatched
PMK/LMK pairs.

This only edits NVS *CSV* sources — run provisioning/generate_nvs.py
afterwards (as usual) to turn them into flashable .bin partitions.

Requires each device's real ESP-NOW MAC (STA MAC, printed at boot as
"Device: <id> (MAC: <mac>)" / "Gateway: <id> (MAC: <mac>)" on serial, or
readable with `esptool.py --port <port> read_mac`) — there's no way to know
these ahead of flashing the base firmware once per board.

Usage:
    ~\\.platformio\\penv\\Scripts\\python provisioning/gen_espnow_keys.py \\
        --gateway-mac AA:BB:CC:DD:EE:FF \\
        --car-mac car1=11:22:33:44:55:66 \\
        --car-mac car2=22:33:44:55:66:77 \\
        --car-mac car3=33:44:55:66:77:88 \\
        --car-mac car4=44:55:66:77:88:99 \\
        --car-mac car5=55:66:77:88:99:aa

Re-running is safe: existing espnow_* rows are left alone (fleet PMK and each
car's LMK are reused, not regenerated) unless --force is passed, so adding a
new car later doesn't re-key everyone else.
"""

import argparse
import csv
import re
import secrets
import sys
from pathlib import Path

SCRIPT_DIR = Path(__file__).parent
MAC_RE = re.compile(r"^([0-9A-Fa-f]{2}:){5}[0-9A-Fa-f]{2}$")
KEY_LEN_BYTES = 16  # ESPNOW_KEY_LEN (config.h) — AES-128 CCMP PMK/LMK


def read_csv_rows(path):
    with path.open(newline="") as f:
        return list(csv.reader(f))


def write_csv_rows(path, rows):
    with path.open("w", newline="") as f:
        csv.writer(f).writerows(rows)


def find_row(rows, key):
    for row in rows:
        if row and row[0] == key:
            return row
    return None


def upsert_row(rows, key, type_, encoding, value):
    row = find_row(rows, key)
    if row is not None:
        row[1:] = [type_, encoding, value]
        return
    rows.append([key, type_, encoding, value])


def gen_hex_key():
    return secrets.token_hex(KEY_LEN_BYTES)


def normalize_mac(raw, label):
    mac = raw.strip().upper()
    if not MAC_RE.match(mac):
        print(f"ERROR: {label} is not a MAC address (AA:BB:CC:DD:EE:FF): {raw!r}")
        sys.exit(1)
    return mac


def parse_car_mac_args(pairs):
    macs = {}
    for pair in pairs:
        if "=" not in pair:
            print(f"ERROR: --car-mac must be car=MAC, got: {pair!r}")
            sys.exit(1)
        car, mac = pair.split("=", 1)
        macs[car.strip()] = normalize_mac(mac, f"--car-mac {car}")
    return macs


def find_existing_pmk(car_csvs):
    """Reuse a PMK already present in any car's CSV so re-running this script
    to add a car doesn't re-key the rest of the fleet."""
    for path in car_csvs:
        row = find_row(read_csv_rows(path), "espnow_pmk")
        if row and len(row) > 3 and row[3]:
            return row[3]
    return None


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--gateway-mac", required=True, help="Gateway's ESP-NOW (STA) MAC, AA:BB:CC:DD:EE:FF")
    parser.add_argument("--gateway-device-id", default="gateway",
                        help="Gateway device_id / CSV stem (default: gateway -> nvs_gateway.csv)")
    parser.add_argument("--car-mac", action="append", default=[], metavar="car=MAC",
                        help="A car's ESP-NOW MAC, matched by nvs_<car>.csv stem. Repeatable.")
    parser.add_argument("--channel", type=int, default=6,
                        help="Fleet ESP-NOW channel, picked once for the whole fleet (default: 6)")
    parser.add_argument("--force", action="store_true",
                        help="Regenerate PMK/LMKs even if espnow_* keys are already present")
    args = parser.parse_args()

    if not (1 <= args.channel <= 13):
        print(f"ERROR: --channel {args.channel} is out of the 2.4GHz range (1-13).")
        sys.exit(1)
    if args.channel not in (1, 6, 11):
        print(f"NOTE: channel {args.channel} overlaps adjacent WiFi channels; "
              f"1/6/11 are the non-overlapping picks called out in the provisioning checklist.")

    gateway_mac = normalize_mac(args.gateway_mac, "--gateway-mac")
    gateway_csv = SCRIPT_DIR / f"nvs_{args.gateway_device_id}.csv"

    car_csvs = sorted(
        p for p in SCRIPT_DIR.glob("nvs_*.csv")
        if p.stem[len("nvs_"):] != args.gateway_device_id
    )
    if not car_csvs:
        print("ERROR: No car CSVs found (provisioning/nvs_*.csv). Run generate_nvs.py's"
              " companion setup first, or create per-car CSVs from nvs_example.csv.")
        sys.exit(1)

    cars = [p.stem[len("nvs_"):] for p in car_csvs]
    car_macs = parse_car_mac_args(args.car_mac)
    missing = [c for c in cars if c not in car_macs]
    if missing:
        print(f"ERROR: --car-mac missing for: {', '.join(missing)}")
        print("Every discovered car CSV needs its real ESP-NOW MAC passed with --car-mac <car>=<MAC>.")
        sys.exit(1)

    pmk_hex = None if args.force else find_existing_pmk(car_csvs)
    if pmk_hex is None:
        pmk_hex = gen_hex_key()
        print(f"Generated fresh fleet PMK ({'--force' if args.force else 'none found'}).")
    else:
        print("Reusing existing fleet PMK found in a car CSV.")

    gateway_peer_rows = []  # (index, mac, device_id, lmk_hex)
    for index, car in enumerate(cars, start=1):
        csv_path = SCRIPT_DIR / f"nvs_{car}.csv"
        rows = read_csv_rows(csv_path)

        existing_lmk_row = find_row(rows, "espnow_lmk")
        if existing_lmk_row and len(existing_lmk_row) > 3 and existing_lmk_row[3] and not args.force:
            lmk_hex = existing_lmk_row[3]
            print(f"  {car}: keeping existing espnow_lmk")
        else:
            lmk_hex = gen_hex_key()
            print(f"  {car}: generated new espnow_lmk")

        upsert_row(rows, "espnow_channel", "data", "u32", str(args.channel))
        upsert_row(rows, "espnow_pmk", "data", "string", pmk_hex)
        upsert_row(rows, "espnow_gw_mac", "data", "string", gateway_mac)
        upsert_row(rows, "espnow_lmk", "data", "string", lmk_hex)
        write_csv_rows(csv_path, rows)

        gateway_peer_rows.append((index, car_macs[car], car, lmk_hex))

    if gateway_csv.exists():
        gw_rows = read_csv_rows(gateway_csv)
    else:
        gw_rows = [
            ["key", "type", "encoding", "value"],
            ["sector", "namespace", "", ""],
            ["device_id", "data", "string", args.gateway_device_id],
            ["sync_base_url", "data", "string", "https://sector.example.workers.dev"],
            ["wifi_ssid_0", "data", "string", "CHANGE_ME_HOME_SSID"],
            ["wifi_pass_0", "data", "string", "CHANGE_ME_HOME_PASSWORD"],
            ["wifi_ssid_1", "data", "string", "CHANGE_ME_HOTSPOT_SSID"],
            ["wifi_pass_1", "data", "string", "CHANGE_ME_HOTSPOT_PASSWORD"],
            ["aes_key", "data", "string", "CHANGE_ME_32_HEX_CHARS_GATEWAYS_OWN_KEY"],
        ]
        print(f"Creating new {gateway_csv.name} — fill in CHANGE_ME placeholders"
              f" (WiFi/hotspot creds, and the gateway's own AES key registered"
              f" server-side with role='gateway') before flashing.")

    upsert_row(gw_rows, "espnow_channel", "data", "u32", str(args.channel))
    upsert_row(gw_rows, "espnow_pmk", "data", "string", pmk_hex)
    for index, mac, car, lmk_hex in gateway_peer_rows:
        upsert_row(gw_rows, f"espnow_peer_{index}", "data", "string", f"{mac}={car}")
        upsert_row(gw_rows, f"espnow_lmk_{index}", "data", "string", lmk_hex)
    write_csv_rows(gateway_csv, gw_rows)

    print()
    print(f"Updated {len(cars)} car CSV(s) and {gateway_csv.name}.")
    print("Next: python provisioning/generate_nvs.py, then flash each env "
          "(pio run -e <car>|gateway --target upload).")


if __name__ == "__main__":
    main()
