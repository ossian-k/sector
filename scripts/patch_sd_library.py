"""
Pre-build script: fixes a use-after-free bug in the Arduino ESP32 SD library's
sdcard_uninit() function.

Bug: sdcard_uninit() calls free(card) while an AcquireSPI RAII guard is still
in scope. The guard's destructor then reads card->spi from freed heap memory,
which the tlsf allocator has already overwritten with free-list metadata
(at offset 4 of the freed block, where card->spi lives). This corrupted pointer
is passed to spiEndTransaction(), which calls xSemaphoreGive() on it and crashes
with a Load access fault (MCAUSE=0x5, MTVAL=heap_free_list_ptr).

This crash triggers whenever sdcard_mount() fails (e.g. SD card busy after a
soft reset with supercap power), because SDFS::begin() always calls sdcard_uninit()
on mount failure.

Fix: wrap AcquireSPI in its own inner scope so its destructor runs before free().
"""

Import("env")
import os
import re

SD_DISKIO = os.path.join(
    env.subst("$PROJECT_PACKAGES_DIR"),
    "framework-arduinoespressif32",
    "libraries",
    "SD",
    "src",
    "sd_diskio.cpp",
)

BUGGY = (
    "    AcquireSPI lock(card);\n"
    "    sdTransaction(pdrv, GO_IDLE_STATE, 0, NULL);\n"
    "    ff_diskio_register(pdrv, NULL);\n"
    "    s_cards[pdrv] = NULL;\n"
    "    esp_err_t err = ESP_OK;\n"
    "    if (card->base_path) {\n"
    "        err = esp_vfs_fat_unregister_path(card->base_path);\n"
    "        free(card->base_path);\n"
    "    }\n"
    "    free(card);"
)

FIXED = (
    "    {\n"
    "        AcquireSPI lock(card);\n"
    "        sdTransaction(pdrv, GO_IDLE_STATE, 0, NULL);\n"
    "    }\n"
    "    ff_diskio_register(pdrv, NULL);\n"
    "    s_cards[pdrv] = NULL;\n"
    "    esp_err_t err = ESP_OK;\n"
    "    if (card->base_path) {\n"
    "        err = esp_vfs_fat_unregister_path(card->base_path);\n"
    "        free(card->base_path);\n"
    "    }\n"
    "    free(card);"
)

if not os.path.exists(SD_DISKIO):
    print(f"patch_sd_library: WARNING — could not find {SD_DISKIO}")
else:
    with open(SD_DISKIO, "r") as f:
        content = f.read()

    if FIXED in content:
        print("patch_sd_library: already applied, skipping")
    elif BUGGY in content:
        patched = content.replace(BUGGY, FIXED, 1)
        with open(SD_DISKIO, "w") as f:
            f.write(patched)
        print("patch_sd_library: applied use-after-free fix to sdcard_uninit()")
    else:
        print("patch_sd_library: WARNING — expected pattern not found; library may have changed")
