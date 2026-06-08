#pragma once

#include <Arduino.h>
#include <Preferences.h>

#include "sync.h"

void loadWiFiNetworks(Preferences &preferences, WiFiCredential *networks, size_t maxNetworks,
                      size_t &networkCount);
void saveWiFiNetworks(Preferences &preferences, const WiFiCredential *networks, size_t networkCount,
                      size_t maxNetworks);
void runWiFiProvisioning(Preferences &preferences, String &deviceId, String &deviceIdAlt,
                         WiFiCredential *networks, size_t maxNetworks, size_t &networkCount);
void runAltIdProvisioning(Preferences &preferences, String &deviceIdAlt);
