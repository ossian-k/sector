"""
PlatformIO extra_script — flash NVS partition after firmware upload.

Flashes provisioning/nvs_<env>.bin to address 0x9000 using esptool.
Add to platformio.ini per-car environments:
    extra_scripts = flash_nvs.py
"""

Import("env")  # noqa: F821 — PlatformIO injects this
import os
import subprocess


def flash_nvs(source, target, env):
    pio_env = env["PIOENV"]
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
