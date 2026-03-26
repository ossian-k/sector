#!/usr/bin/env python3
"""
decrypt_log.py — Decrypt an encrypted Sector GPS Logger .log file on a PC.

On-disk record format (matches firmware):
  [2 bytes: total_ct_len LE][12 bytes: nonce][total_ct_len bytes: ciphertext][16 bytes: tag]

The ciphertext decrypts to: [2 bytes: uint16_le CSV_length][CSV bytes]

Usage:
    python tools/decrypt_log.py \
        --key 3a7f2c9e1b4d6f8a0e2c4b6d8f1a3c5e \
        --input 2026-03-18.log \
        --output 2026-03-18_decrypted.csv

Dependencies:
    pip install cryptography
"""

import argparse
import struct
import sys

CSV_HEADER = (
    "seq,timestamp,latitude,longitude,altitude_m,speed_mph,heading_deg,"
    "satellites,hdop,max_g,max_lateral_g,rms_vibration,avg_g,gps_valid,"
    "avg_x,avg_y,avg_z"
)

NONCE_LEN  = 12
TAG_LEN    = 16


def decrypt_log(key_hex: str, input_path: str, output_path: str) -> None:
    try:
        from cryptography.hazmat.primitives.ciphers.aead import AESGCM
    except ImportError:
        sys.exit("ERROR: 'cryptography' package not installed. Run: pip install cryptography")

    if len(key_hex) != 32:
        sys.exit(f"ERROR: key must be 32 hex characters (16 bytes), got {len(key_hex)}")

    try:
        key_bytes = bytes.fromhex(key_hex)
    except ValueError:
        sys.exit("ERROR: key contains invalid hex characters")

    aesgcm = AESGCM(key_bytes)

    total   = 0
    skipped = 0

    with open(input_path, "rb") as infile, open(output_path, "w") as outfile:
        outfile.write(CSV_HEADER + "\n")

        while True:
            # Read 2-byte ciphertext length
            ct_len_buf = infile.read(2)
            if len(ct_len_buf) == 0:
                break  # Clean EOF
            if len(ct_len_buf) < 2:
                print(f"WARNING: truncated ct_len field at end of file — stopping")
                break

            ct_len = struct.unpack_from("<H", ct_len_buf)[0]

            # Read nonce
            nonce = infile.read(NONCE_LEN)
            if len(nonce) < NONCE_LEN:
                print("WARNING: truncated nonce — stopping")
                break

            # Read ciphertext
            ciphertext = infile.read(ct_len)
            if len(ciphertext) < ct_len:
                print(f"WARNING: truncated ciphertext (expected {ct_len}, got {len(ciphertext)}) — stopping")
                break

            # Read tag
            tag = infile.read(TAG_LEN)
            if len(tag) < TAG_LEN:
                print("WARNING: truncated tag — stopping")
                break

            # Decrypt: AESGCM.decrypt(nonce, ciphertext + tag, aad)
            try:
                plaintext = aesgcm.decrypt(nonce, ciphertext + tag, None)
            except Exception:
                print(f"WARNING: GCM auth failed on record {total + skipped + 1} — skipping")
                skipped += 1
                continue

            # First 2 bytes are uint16_le CSV length
            if len(plaintext) < 2:
                print(f"WARNING: decrypted block too short — skipping")
                skipped += 1
                continue

            csv_len = struct.unpack_from("<H", plaintext)[0]
            if csv_len + 2 > len(plaintext):
                print(f"WARNING: CSV length field ({csv_len}) exceeds decrypted block — skipping")
                skipped += 1
                continue

            csv_line = plaintext[2:2 + csv_len].decode("utf-8", errors="replace")
            outfile.write(csv_line + "\n")
            total += 1

    print(f"Decrypted {total} record(s) to {output_path}")
    if skipped:
        print(f"Skipped {skipped} record(s) due to auth failure")


def main() -> None:
    parser = argparse.ArgumentParser(
        description="Decrypt an encrypted Sector GPS Logger .log file."
    )
    parser.add_argument("--key",    required=True, metavar="HEX",
                        help="32-character hex AES-128 key")
    parser.add_argument("--input",  required=True, metavar="FILE",
                        help="Encrypted .log file from SD card")
    parser.add_argument("--output", required=True, metavar="FILE",
                        help="Output CSV file path")
    args = parser.parse_args()

    decrypt_log(args.key, args.input, args.output)


if __name__ == "__main__":
    main()
