#include "wifi_config.h"

#include "config.h"

namespace {

String wifiSSIDKey(size_t index) {
    return String(NVS_KEY_WIFI_SSID) + "_" + String((unsigned long)index);
}

String wifiPassKey(size_t index) {
    return String(NVS_KEY_WIFI_PASS) + "_" + String((unsigned long)index);
}

String getOptionalString(Preferences &preferences, const char *key) {
    if (!preferences.isKey(key)) return "";
    return preferences.getString(key, "");
}

void clearWiFiNetworks(WiFiCredential *networks, size_t maxNetworks, size_t &networkCount) {
    networkCount = 0;
    for (size_t i = 0; i < maxNetworks; i++) {
        networks[i].ssid = "";
        networks[i].password = "";
    }
}

void addWiFiNetwork(WiFiCredential *networks, size_t maxNetworks, size_t &networkCount,
                    const String &ssid, const String &password) {
    if (networkCount >= maxNetworks) return;

    String trimmedSSID = ssid;
    String trimmedPassword = password;
    trimmedSSID.trim();
    trimmedPassword.trim();
    if (trimmedSSID.length() == 0) return;

    networks[networkCount].ssid = trimmedSSID;
    networks[networkCount].password = trimmedPassword;
    networkCount++;
}

}

void loadWiFiNetworks(Preferences &preferences, WiFiCredential *networks, size_t maxNetworks,
                      size_t &networkCount) {
    clearWiFiNetworks(networks, maxNetworks, networkCount);

    for (size_t i = 0; i < maxNetworks; i++) {
        addWiFiNetwork(networks, maxNetworks, networkCount,
                       getOptionalString(preferences, wifiSSIDKey(i).c_str()),
                       getOptionalString(preferences, wifiPassKey(i).c_str()));
    }

    if (networkCount > 0) return;

    addWiFiNetwork(networks, maxNetworks, networkCount,
                   getOptionalString(preferences, NVS_KEY_WIFI_SSID),
                   getOptionalString(preferences, NVS_KEY_WIFI_PASS));
}

void saveWiFiNetworks(Preferences &preferences, const WiFiCredential *networks, size_t networkCount,
                      size_t maxNetworks) {
    for (size_t i = 0; i < maxNetworks; i++) {
        String ssidKey = wifiSSIDKey(i);
        String passKey = wifiPassKey(i);
        if (i < networkCount) {
            preferences.putString(ssidKey.c_str(), networks[i].ssid);
            preferences.putString(passKey.c_str(), networks[i].password);
        } else {
            preferences.remove(ssidKey.c_str());
            preferences.remove(passKey.c_str());
        }
    }

    if (networkCount > 0) {
        preferences.putString(NVS_KEY_WIFI_SSID, networks[0].ssid);
        preferences.putString(NVS_KEY_WIFI_PASS, networks[0].password);
    } else {
        preferences.remove(NVS_KEY_WIFI_SSID);
        preferences.remove(NVS_KEY_WIFI_PASS);
    }
}

void runWiFiProvisioning(Preferences &preferences, String &deviceId, String &deviceIdAlt,
                         String &syncBaseUrl,
                         WiFiCredential *networks, size_t maxNetworks, size_t &networkCount) {
    Serial.println("\n=== GPS Logger Device Provisioning ===");
    Serial.println("No device configuration found. Please enter the following:\n");

    Serial.print("Device ID (e.g. gt86-track-car): ");
    while (!Serial.available()) { delay(10); }
    deviceId = Serial.readStringUntil('\n');
    deviceId.trim();
    Serial.println(deviceId);

    do {
        Serial.print("Sync server base URL (e.g. https://sector.<your-subdomain>.workers.dev): ");
        while (!Serial.available()) { delay(10); }
        syncBaseUrl = Serial.readStringUntil('\n');
        syncBaseUrl.trim();
        Serial.println(syncBaseUrl);
    } while (syncBaseUrl.length() == 0);

    Serial.print("Alt Device ID for driver 2 (press Enter to skip): ");
    while (!Serial.available()) { delay(10); }
    deviceIdAlt = Serial.readStringUntil('\n');
    deviceIdAlt.trim();
    Serial.println(deviceIdAlt.isEmpty() ? "(skipped)" : deviceIdAlt);

    clearWiFiNetworks(networks, maxNetworks, networkCount);
    Serial.printf("Number of WiFi networks to store (1-%d): ", (int)maxNetworks);
    while (!Serial.available()) { delay(10); }
    int requestedNetworks = Serial.readStringUntil('\n').toInt();
    if (requestedNetworks < 1) requestedNetworks = 1;
    if (requestedNetworks > (int)maxNetworks) requestedNetworks = (int)maxNetworks;

    for (int i = 0; i < requestedNetworks; i++) {
        String ssid;
        String password;

        Serial.printf("WiFi SSID %d (phone hotspot name): ", i + 1);
        while (!Serial.available()) { delay(10); }
        ssid = Serial.readStringUntil('\n');
        ssid.trim();
        Serial.println(ssid);

        Serial.printf("WiFi Password %d: ", i + 1);
        while (!Serial.available()) { delay(10); }
        password = Serial.readStringUntil('\n');
        password.trim();
        Serial.println("********");

        addWiFiNetwork(networks, maxNetworks, networkCount, ssid, password);
    }

    preferences.begin(NVS_NAMESPACE, false);
    preferences.putString(NVS_KEY_DEVICE_ID, deviceId);
    if (deviceIdAlt.length() > 0) {
        preferences.putString(NVS_KEY_DEVICE_ID_ALT, deviceIdAlt);
    }
    preferences.putString(NVS_KEY_SYNC_BASE_URL, syncBaseUrl);
    saveWiFiNetworks(preferences, networks, networkCount, maxNetworks);
    preferences.end();

    Serial.println("\nConfiguration saved to NVS. Continuing boot...\n");
}

void runSyncUrlProvisioning(Preferences &preferences, String &syncBaseUrl) {
    Serial.println("\n=== Sync URL Setup ===");
    Serial.printf("Sync server base URL (e.g. https://sector.<your-subdomain>.workers.dev)\n"
                  "  Waiting up to %lus for serial input; skipping sync this boot if none: ",
                  SYNC_URL_PROMPT_TIMEOUT_MS / 1000UL);
    unsigned long deadline = millis() + SYNC_URL_PROMPT_TIMEOUT_MS;
    while (!Serial.available()) {
        if ((long)(millis() - deadline) >= 0) {
            Serial.println("\nNo input received; continuing without sync.");
            return;
        }
        delay(10);
    }
    syncBaseUrl = Serial.readStringUntil('\n');
    syncBaseUrl.trim();
    Serial.println(syncBaseUrl);
    if (syncBaseUrl.length() > 0) {
        preferences.begin(NVS_NAMESPACE, false);
        preferences.putString(NVS_KEY_SYNC_BASE_URL, syncBaseUrl);
        preferences.end();
        Serial.println("Sync URL saved.");
    }
}

void runAltIdProvisioning(Preferences &preferences, String &deviceIdAlt) {
    Serial.println("\n=== Driver 2 Setup ===");
    Serial.print("Alt Device ID for driver 2 (press Enter to skip): ");
    while (!Serial.available()) { delay(10); }
    deviceIdAlt = Serial.readStringUntil('\n');
    deviceIdAlt.trim();
    Serial.println(deviceIdAlt.isEmpty() ? "(skipped)" : deviceIdAlt);
    if (deviceIdAlt.length() > 0) {
        preferences.begin(NVS_NAMESPACE, false);
        preferences.putString(NVS_KEY_DEVICE_ID_ALT, deviceIdAlt);
        preferences.end();
        Serial.println("Alt device ID saved.");
    }
}
