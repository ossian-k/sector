#pragma once

#include <stddef.h>
#include <stdint.h>

#include "config.h"

// Derives the v3 128-bit opaque identity from the canonical relative path.
// `key` is the existing device content key, never a fleet/radio key.
bool deriveClosedFileId(const uint8_t *key, size_t keyLen, const char *canonicalRelativePath,
                        uint8_t out[CLOSED_FILE_ID_BYTES]);
