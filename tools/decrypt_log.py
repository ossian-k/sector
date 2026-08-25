#!/usr/bin/env python3
"""
decrypt_log.py — Decrypt an encrypted Sector GPS Logger .logenc file on a PC.

Handles all three record versions. Before record v3 this script hardcoded a
66-byte record and so was already wrong for v2 files; it now selects the layout
from the decrypted version byte rather than from payload divisibility, which is
required because different versions can produce identical file lengths
(lcm(68,56) = 952, so a 952-byte payload is both 14 v2 records and 17 v3
records).

On-disk file format (AES-CTR + HMAC-SHA256):
  [16 bytes: AES-CTR IV]
  [N × record_bytes: AES-CTR ciphertext]
  [optional 32 bytes: HMAC-SHA256(key, IV || all_ciphertext)]

The trailing HMAC is optional so that power-loss-truncated files can still be
salvaged.

Record versions:
  v1  66 bytes  original layout
  v2  68 bytes  adds the peak_jerk scalar at offset 66
  v3  56 bytes  drops all on-device orientation state (the corrected G triple,
                yaw_rate_dps, the three mount angles, mount_status_bits,
                max_lateral_g, avg_g_force) and adds a three-axis peak-jerk
                vector plus accel_path. See IMU_ORIENTATION_CORRECTION_PLAN.md.

The CSV output is per-version: a v3 file has no corrected-G columns, because
firmware no longer computes them — the server derives them from many
independent stops and turns. Columns are NOT padded with zeros to a common
shape; a zero there would be indistinguishable from a real reading.

Usage:
    python tools/decrypt_log.py \
        --key 3a7f2c9e1b4d6f8a0e2c4b6d8f1a3c5e \
        --input 2026-03-18-14-b00000001.logenc \
        --output 2026-03-18_decrypted.csv

Dependencies:
    pip install cryptography
"""

import argparse
import struct
import sys
from datetime import datetime, timezone

IV_LEN   = 16
HMAC_LEN = 32

# Loose structural bounds, used to reject a mis-framed container.
MIN_EPOCH_MS = int(datetime(2020, 1, 1, tzinfo=timezone.utc).timestamp() * 1000)
MAX_EPOCH_MS = int(datetime(2100, 1, 1, tzinfo=timezone.utc).timestamp() * 1000)

# ── Per-version layouts ─────────────────────────────────────────────────────
#
# v1/v2 share a prefix; v2 appends peak_jerk. v3 diverges from offset 33.

# B=version I=seq q=ts_ms ii=lat/lon h=alt HH=speed/hdg B=sats h=hdop B=valid
# hh=max_g/max_lat_g H=rms_vib h=avg_g hhh=avg_xyz hhh=gyro_xyz
# hhh=long/lat/vert h=yaw h=mount_yaw hh=mount_roll/pitch B=status
V1_FMT = "<BIqiihHHBhBhhHhhhhhhhhhhhhhhB"
V2_FMT = V1_FMT + "h"          # + peak_jerk
# v3: ... h=max_g H=rms_vib hhh=avg_xyz hhh=gyro_xyz hhh=peak_jerk_xyz
#     H=accel_path B=reserved
V3_FMT = "<BIqiihHHBhBhHhhhhhhhhhHB"

RECORD_BYTES_BY_VERSION = {1: 66, 2: 68, 3: 56}
FMT_BY_VERSION = {1: V1_FMT, 2: V2_FMT, 3: V3_FMT}

for _v, _fmt in FMT_BY_VERSION.items():
    assert struct.calcsize(_fmt) == RECORD_BYTES_BY_VERSION[_v], (
        f"v{_v} format size mismatch: "
        f"{struct.calcsize(_fmt)} != {RECORD_BYTES_BY_VERSION[_v]}"
    )

_COMMON_HEADER = (
    "seq,timestamp,latitude,longitude,altitude_m,speed_mph,heading_deg,"
    "satellites,hdop,max_g"
)

CSV_HEADER_BY_VERSION = {
    1: _COMMON_HEADER + ",max_lateral_g,rms_vibration,avg_g,gps_valid,"
       "avg_x,avg_y,avg_z,gyro_x,gyro_y,gyro_z,longitudinal_g,lateral_g,"
       "vertical_g,yaw_rate_dps,mount_yaw_offset_deg,mount_roll_offset_deg,"
       "mount_pitch_offset_deg,mount_status_bits",
    2: _COMMON_HEADER + ",max_lateral_g,rms_vibration,avg_g,gps_valid,"
       "avg_x,avg_y,avg_z,gyro_x,gyro_y,gyro_z,longitudinal_g,lateral_g,"
       "vertical_g,yaw_rate_dps,mount_yaw_offset_deg,mount_roll_offset_deg,"
       "mount_pitch_offset_deg,mount_status_bits,peak_jerk",
    3: _COMMON_HEADER + ",rms_vibration,gps_valid,avg_x,avg_y,avg_z,"
       "gyro_x,gyro_y,gyro_z,peak_jerk_x,peak_jerk_y,peak_jerk_z,accel_path",
}


def _iso(ts_ms: int) -> str:
    return (datetime.fromtimestamp(ts_ms / 1000.0, tz=timezone.utc)
            .strftime('%Y-%m-%dT%H:%M:%S.%f')[:-3] + 'Z')


def decode_record(data: bytes, version: int) -> str:
    f = struct.unpack_from(FMT_BY_VERSION[version], data)

    if version == 3:
        (_ver, seq, ts_ms, lat7, lon7, alt, spd10, hdg10, sats, hdop10, valid,
         max_g, rms_vib, ax, ay, az, gx, gy, gz,
         pjx, pjy, pjz, accel_path, _reserved) = f
        return (
            f"{seq},{_iso(ts_ms)},{lat7 / 1e7:.7f},{lon7 / 1e7:.7f},"
            f"{alt:.1f},{spd10 / 10:.1f},{hdg10 / 10:.1f},"
            f"{sats},{hdop10 / 10:.1f},{max_g / 1000:.3f},"
            f"{rms_vib / 10000:.4f},{valid},"
            f"{ax / 1000:.4f},{ay / 1000:.4f},{az / 1000:.4f},"
            f"{gx / 10:.4f},{gy / 10:.4f},{gz / 10:.4f},"
            f"{pjx / 10:.4f},{pjy / 10:.4f},{pjz / 10:.4f},"
            f"{accel_path / 1000:.4f}"
        )

    (_ver, seq, ts_ms, lat7, lon7, alt, spd10, hdg10, sats, hdop10, valid,
     max_g, max_lat_g, rms_vib, avg_g, ax, ay, az,
     gx, gy, gz, long_g, lat_g, vert_g, yaw,
     mount_yaw, mount_roll, mount_pitch, mount_bits, *rest) = f

    line = (
        f"{seq},{_iso(ts_ms)},{lat7 / 1e7:.7f},{lon7 / 1e7:.7f},"
        f"{alt:.1f},{spd10 / 10:.1f},{hdg10 / 10:.1f},"
        f"{sats},{hdop10 / 10:.1f},{max_g / 1000:.3f},"
        f"{max_lat_g / 1000:.3f},{rms_vib / 10000:.4f},{avg_g / 1000:.3f},{valid},"
        f"{ax / 1000:.4f},{ay / 1000:.4f},{az / 1000:.4f},"
        f"{gx / 10:.4f},{gy / 10:.4f},{gz / 10:.4f},"
        f"{long_g / 1000:.4f},{lat_g / 1000:.4f},{vert_g / 1000:.4f},"
        f"{yaw / 10:.4f},{mount_yaw / 10:.4f},"
        f"{mount_roll / 100:.4f},{mount_pitch / 100:.4f},{mount_bits}"
    )
    if version == 2:
        line += f",{rest[0] / 10:.4f}"
    return line


def validate_stream(plaintext: bytes):
    """Pick the record size from the version byte, then prove the framing.

    Returns (version, record_bytes, n_records) or raises ValueError.
    """
    version = plaintext[0]
    record_bytes = RECORD_BYTES_BY_VERSION.get(version)
    if record_bytes is None:
        raise ValueError(f"unsupported record version {version}")
    if len(plaintext) % record_bytes:
        raise ValueError(
            f"payload {len(plaintext)} B is not a multiple of the "
            f"v{version} record size {record_bytes}"
        )
    n_records = len(plaintext) // record_bytes
    if n_records == 0:
        raise ValueError("payload contains no records")

    for i in range(n_records):
        base = i * record_bytes
        if plaintext[base] != version:
            raise ValueError(
                f"record {i} carries version {plaintext[base]}, "
                f"expected {version} — misframed container"
            )
        ts_ms = struct.unpack_from("<q", plaintext, base + 5)[0]
        if not (MIN_EPOCH_MS <= ts_ms <= MAX_EPOCH_MS):
            raise ValueError(f"record {i} timestamp {ts_ms} outside plausible range")
        lat = struct.unpack_from("<i", plaintext, base + 13)[0] / 1e7
        lon = struct.unpack_from("<i", plaintext, base + 17)[0] / 1e7
        if not (-90 <= lat <= 90 and -180 <= lon <= 180):
            raise ValueError(f"record {i} coordinates ({lat}, {lon}) out of range")

    return version, record_bytes, n_records


def decrypt_log(key_hex: str, input_path: str, output_path: str) -> None:
    try:
        from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
        from cryptography.hazmat.primitives import hmac as crypto_hmac, hashes
    except ImportError:
        sys.exit("ERROR: 'cryptography' package not installed. Run: pip install cryptography")

    if len(key_hex) != 32:
        sys.exit(f"ERROR: key must be 32 hex characters (16 bytes), got {len(key_hex)}")

    try:
        key_bytes = bytes.fromhex(key_hex)
    except ValueError:
        sys.exit("ERROR: key contains invalid hex characters")

    with open(input_path, "rb") as f:
        raw = f.read()

    if len(raw) < IV_LEN:
        sys.exit("ERROR: file too short to contain IV")

    iv = raw[:IV_LEN]
    remainder = len(raw) - IV_LEN

    # Enumerate container framings, verify/decrypt each, and require exactly
    # one to validate. A verified HMAC is decisive; without one we fall back to
    # structural validation of the decrypted stream.
    candidates = []
    if remainder > HMAC_LEN:
        candidates.append((remainder - HMAC_LEN, True))
    if remainder > 0:
        candidates.append((remainder, False))

    accepted = []
    rejections = []

    for payload_len, has_hmac in candidates:
        label = "with HMAC tag" if has_hmac else "without HMAC tag"
        ciphertext_end = IV_LEN + payload_len
        ciphertext = raw[IV_LEN:ciphertext_end]

        if has_hmac:
            h = crypto_hmac.HMAC(key_bytes, hashes.SHA256())
            h.update(iv + ciphertext)
            try:
                h.verify(raw[ciphertext_end:ciphertext_end + HMAC_LEN])
            except Exception:
                rejections.append(f"{label}: HMAC verification failed")
                continue

        decryptor = Cipher(algorithms.AES(key_bytes), modes.CTR(iv)).decryptor()
        plaintext = decryptor.update(ciphertext) + decryptor.finalize()

        try:
            version, record_bytes, n_records = validate_stream(plaintext)
        except ValueError as err:
            rejections.append(f"{label}: {err}")
            continue

        accepted.append((plaintext, version, record_bytes, n_records, has_hmac, label))

    if not accepted:
        sys.exit(
            f"ERROR: no valid container interpretation for a {len(raw)}-byte file.\n"
            "  Tried: " + "\n         ".join(rejections)
        )
    if len(accepted) > 1:
        detail = ", ".join(f"{a[5]} as v{a[1]} x {a[3]}" for a in accepted)
        sys.exit(f"ERROR: ambiguous container: {len(accepted)} interpretations validated ({detail})")

    plaintext, version, record_bytes, n_records, has_hmac, _label = accepted[0]

    with open(output_path, "w") as outfile:
        outfile.write(CSV_HEADER_BY_VERSION[version] + "\n")
        for i in range(n_records):
            chunk = plaintext[i * record_bytes:(i + 1) * record_bytes]
            outfile.write(decode_record(chunk, version) + "\n")

    status = "with HMAC verified" if has_hmac else "without HMAC (power cut?)"
    print(f"Decrypted {n_records} v{version} record(s) to {output_path} ({status})")


def main() -> None:
    parser = argparse.ArgumentParser(
        description="Decrypt an encrypted Sector GPS Logger .logenc file (record v1/v2/v3)."
    )
    parser.add_argument("--key",    required=True, metavar="HEX",
                        help="32-character hex AES-128 key")
    parser.add_argument("--input",  required=True, metavar="FILE",
                        help="Encrypted .logenc file from SD card")
    parser.add_argument("--output", required=True, metavar="FILE",
                        help="Output CSV file path")
    args = parser.parse_args()

    decrypt_log(args.key, args.input, args.output)


if __name__ == "__main__":
    main()
