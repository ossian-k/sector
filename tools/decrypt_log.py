#!/usr/bin/env python3
"""
decrypt_log.py — Decrypt an encrypted Sector GPS Logger .logenc file on a PC.

On-disk file format (AES-CTR + HMAC-SHA256):
  [16 bytes: AES-CTR IV]
  [N × 66 bytes: AES-CTR ciphertext]
  [optional 32 bytes: HMAC-SHA256(key, IV || all_ciphertext)]

HMAC presence detection:
  (file_size - 16) % 66 == 0  → no HMAC (power cut during write)
  (file_size - 16) % 66 == 32 → HMAC present, N = (file_size - 48) / 66

Binary record layout (66 bytes, all little-endian):
  0   uint8   version          (0x01)
  1   uint32  seq
  5   int64   timestamp_ms     (epoch ms)
  13  int32   latitude         (× 1e7)
  17  int32   longitude        (× 1e7)
  21  int16   altitude_m
  23  uint16  speed_mph        (× 10)
  25  uint16  heading_deg      (× 10)
  27  uint8   satellites
  28  int16   hdop             (× 10, -10 means unavailable / -1.0)
  30  uint8   gps_valid        (0/1)
  31  int16   max_g_force      (× 1000)
  33  int16   max_lateral_g    (× 1000)
  35  uint16  rms_vibration    (× 10000)
  37  int16   avg_g_force      (× 1000)
  39  int16   avg_x            (× 1000)
  41  int16   avg_y            (× 1000)
  43  int16   avg_z            (× 1000)
  45  int16   gyro_x           (× 10)
  47  int16   gyro_y           (× 10)
  49  int16   gyro_z           (× 10)
  51  int16   longitudinal_g   (× 1000)
  53  int16   lateral_g        (× 1000)
  55  int16   vertical_g       (× 1000)
  57  int16   yaw_rate_dps     (× 10)
  59  int16   mount_yaw_offset_deg   (× 10)
  61  int16   mount_roll_offset_deg  (× 100)
  63  int16   mount_pitch_offset_deg (× 100)
  65  uint8   mount_status_bits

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

CSV_HEADER = (
    "seq,timestamp,latitude,longitude,altitude_m,speed_mph,heading_deg,"
    "satellites,hdop,max_g,max_lateral_g,rms_vibration,avg_g,gps_valid,"
    "avg_x,avg_y,avg_z,gyro_x,gyro_y,gyro_z,longitudinal_g,lateral_g,"
    "vertical_g,yaw_rate_dps,mount_yaw_offset_deg,mount_roll_offset_deg,"
    "mount_pitch_offset_deg,mount_status_bits"
)

IV_LEN      = 16
HMAC_LEN    = 32
RECORD_BYTES = 66

# struct format: B=version I=seq q=ts_ms ii=lat/lon hHH=alt/speed/hdg BhB=sats/hdop/valid
#                hhH=max_g/max_lat_g/rms_vib h=avg_g hhhh=x/y/z hhh=gyro
#                hhhhhhhhhhhhh=long/lat/vert/yaw + mount yaw/roll/pitch B=status
RECORD_FMT = "<BIqiihHHBhBhhHhhhhhhhhhhhhhhB"
assert struct.calcsize(RECORD_FMT) == RECORD_BYTES, \
    f"RECORD_FMT size mismatch: {struct.calcsize(RECORD_FMT)} != {RECORD_BYTES}"


def decode_record(data: bytes) -> str:
    f = struct.unpack_from(RECORD_FMT, data)
    (version, seq, ts_ms, lat7, lon7, alt, spd10, hdg10, sats, hdop10, valid,
     max_g, max_lat_g, rms_vib, avg_g, ax, ay, az,
     gx, gy, gz, long_g, lat_g, vert_g, yaw, mount_yaw, mount_roll, mount_pitch, mount_bits) = f
    if version != 0x01:
        raise ValueError(f"Unsupported record version: {version}")

    ts = (datetime.fromtimestamp(ts_ms / 1000.0, tz=timezone.utc)
          .strftime('%Y-%m-%dT%H:%M:%S.%f')[:-3] + 'Z')

    return (
        f"{seq},{ts},{lat7 / 1e7:.7f},{lon7 / 1e7:.7f},"
        f"{alt:.1f},{spd10 / 10:.1f},{hdg10 / 10:.1f},"
        f"{sats},{hdop10 / 10:.1f},"
        f"{max_g / 1000:.3f},{max_lat_g / 1000:.3f},"
        f"{rms_vib / 10000:.4f},{avg_g / 1000:.3f},{valid},"
        f"{ax / 1000:.4f},{ay / 1000:.4f},{az / 1000:.4f},"
        f"{gx / 10:.4f},{gy / 10:.4f},{gz / 10:.4f},"
        f"{long_g / 1000:.4f},{lat_g / 1000:.4f},{vert_g / 1000:.4f},"
        f"{yaw / 10:.4f},{mount_yaw / 10:.4f},"
        f"{mount_roll / 100:.4f},{mount_pitch / 100:.4f},{mount_bits}"
    )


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

    file_size = len(raw)
    if file_size < IV_LEN:
        sys.exit("ERROR: file too short to contain IV")

    iv = raw[:IV_LEN]
    remainder = file_size - IV_LEN

    if remainder % RECORD_BYTES == HMAC_LEN:
        n_records = (remainder - HMAC_LEN) // RECORD_BYTES
        has_hmac = True
    elif remainder % RECORD_BYTES == 0:
        n_records = remainder // RECORD_BYTES
        has_hmac = False
    else:
        sys.exit(
            f"ERROR: unexpected file size {file_size}. "
            f"(size - {IV_LEN}) % {RECORD_BYTES} = {remainder % RECORD_BYTES}, "
            f"expected 0 or {HMAC_LEN}"
        )

    ciphertext_end = IV_LEN + n_records * RECORD_BYTES
    ciphertext = raw[IV_LEN:ciphertext_end]

    if has_hmac:
        hmac_tag = raw[ciphertext_end:ciphertext_end + HMAC_LEN]
        h = crypto_hmac.HMAC(key_bytes, hashes.SHA256())
        h.update(iv + ciphertext)
        try:
            h.verify(hmac_tag)
        except Exception:
            sys.exit("ERROR: HMAC verification failed — file may be corrupt or key wrong")

    # AES-CTR decrypt (same operation as encrypt)
    decryptor = Cipher(algorithms.AES(key_bytes), modes.CTR(iv)).decryptor()
    plaintext = decryptor.update(ciphertext) + decryptor.finalize()

    with open(output_path, "w") as outfile:
        outfile.write(CSV_HEADER + "\n")
        for i in range(n_records):
            chunk = plaintext[i * RECORD_BYTES:(i + 1) * RECORD_BYTES]
            outfile.write(decode_record(chunk) + "\n")

    status = "with HMAC verified" if has_hmac else "without HMAC (power cut?)"
    print(f"Decrypted {n_records} record(s) to {output_path} ({status})")


def main() -> None:
    parser = argparse.ArgumentParser(
        description="Decrypt an encrypted Sector GPS Logger .logenc file."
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
