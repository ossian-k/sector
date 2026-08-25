"""
PlatformIO extra_script — flash NVS partition after firmware upload.

Flashes provisioning/nvs_<env>.bin to address 0x9000 using esptool.
Add to platformio.ini per-car environments:
    extra_scripts = flash_nvs.py

NVS is NOT reflashed by default. Rewriting it wipes the runtime boot-session
counter (NVS_KEY_BOOT_COUNT), resetting it to 1 on the next boot — and that
counter is the only thing making a car's boot_id unique. Once it repeats, the
gateway cannot tell one "boot 3" run from the next: relay filenames collide and
a restored relay session keeps a stale pendingSeq, so the new session's records
read as retransmit overlap and are discarded. Traced 2026-08-11, where the
gateway still held car1/...-b00000887 relay files while car1 was booting as
boot 2. It is an NVS reflash that does this, not a counter-persistence bug:
reserveBootSessionId (provisioning.cpp) reads, increments and writes the counter
correctly every boot.

Reflash NVS only when provisioning data actually changed:
    FLASH_NVS=1 pio run -e car1 -t upload

The gateway also detects the collision if it happens anyway — see
gateway_store.cpp's bootIdCollisionResyncs — but detection is a fallback, not a
substitute for leaving the counter alone.

SKIP_NVS_FLASH=1 is still honored (it was the previous opt-out) and is now
redundant with the default.
"""

Import("env")  # noqa: F821 — PlatformIO injects this
import os
import subprocess


def flash_nvs(source, target, env):
    pio_env = env["PIOENV"]

    def truthy(name):
        return os.environ.get(name, "").strip() not in ("", "0", "false", "False")

    # Opt-in, not opt-out: the boot counter this wipes is the only thing making
    # a car's boot_id unique, and an accidental reset is silent on the car and
    # expensive on the gateway (see the module docstring).
    if truthy("SKIP_NVS_FLASH") or not truthy("FLASH_NVS"):
        print(f"\n[flash_nvs] Leaving NVS (and the boot counter) untouched for env "
              f"'{pio_env}'. Set FLASH_NVS=1 to reflash provisioning data.\n")
        return

    project_dir = env.subst("$PROJECT_DIR")
    nvs_bin = os.path.join(project_dir, "provisioning", f"nvs_{pio_env}.bin")

    if not os.path.exists(nvs_bin):
        print(f"\n[flash_nvs] NVS binary not found: {nvs_bin}")
        print(f"[flash_nvs] Run:  python provisioning/generate_nvs.py")
        print(f"[flash_nvs] Skipping NVS flash.\n")
        return

    upload_port = env.get("UPLOAD_PORT") or env.GetProjectOption("upload_port", None)
    if not upload_port:
        # Try to find it from the upload flags used by the main flash step
        upload_port = env.subst("$UPLOAD_PORT")

    if not upload_port:
        print("\n[flash_nvs] Could not determine upload port — skipping NVS flash.")
        print("[flash_nvs] Set upload_port in platformio.ini or pass --upload-port.\n")
        return

    esptool = env.subst("$UPLOADER")
    python = env.subst("$PYTHONEXE")

    cmd = [
        python, esptool,
        "--chip", "esp32c3",
        "--port", upload_port,
        "--baud", "921600",
        "write_flash",
        "0x9000",
        nvs_bin,
    ]

    print(f"\n[flash_nvs] Flashing NVS partition for env '{pio_env}'")
    print(f"[flash_nvs] {' '.join(cmd)}\n")

    result = subprocess.run(cmd)
    if result.returncode != 0:
        print(f"\n[flash_nvs] WARNING: NVS flash failed (exit code {result.returncode}).")
        print("[flash_nvs] The firmware was uploaded successfully; retry NVS flash manually.\n")


env.AddPostAction("upload", flash_nvs)
