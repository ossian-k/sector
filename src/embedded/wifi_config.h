#pragma once

#include <Arduino.h>
#include <Preferences.h>

#include "sync.h"

void loadWiFiNetworks(Preferences &preferences, WiFiCredential *networks, size_t maxNetworks,
                      size_t &networkCount);
void saveWiFiNetworks(Preferences &preferences, const WiFiCredential *networks, size_t networkCount,
                      size_t maxNetworks);
void runWiFiProvisioning(Preferences &preferences, String &deviceId, String &deviceIdAlt,
                         String &syncBaseUrl,
                         WiFiCredential *networks, size_t maxNetworks, size_t &networkCount);
void runAltIdProvisioning(Preferences &preferences, String &deviceIdAlt);
// Prompt (with a bounded wait) for just the sync base URL when an otherwise
// provisioned device is missing it. Continues without input if no console is
// attached, leaving syncBaseUrl empty so the boot proceeds with sync disabled.
void runSyncUrlProvisioning(Preferences &preferences, String &syncBaseUrl);
