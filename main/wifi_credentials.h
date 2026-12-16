#ifndef BRIDGE_WIFI_CREDENTIALS_H
#define BRIDGE_WIFI_CREDENTIALS_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#if __has_include("wifi_credentials.local.h")
#include "wifi_credentials.local.h"
#endif

#if defined(BRIDGE_WIFI_SSID) != defined(BRIDGE_WIFI_PASSPHRASE)
#error "Supply both BRIDGE_WIFI_SSID and BRIDGE_WIFI_PASSPHRASE in the private header"
#endif

static inline bool bridge_wifi_credentials(uint8_t ssid[32], uint8_t passphrase[64])
{
#ifdef BRIDGE_WIFI_SSID
    const char network[] = BRIDGE_WIFI_SSID;
    const char key[] = BRIDGE_WIFI_PASSPHRASE;
    _Static_assert(sizeof network <= 33, "Wi-Fi SSID must be at most 32 bytes");
    _Static_assert(sizeof key <= 65, "Wi-Fi password must be at most 64 bytes");
    if (sizeof network < 2 || sizeof key < 9 ||
        strlen(network) != sizeof network - 1 || strlen(key) != sizeof key - 1) return false;
    if (sizeof key == 65) {
        for (unsigned i = 0; i < 64; ++i) {
            char c = key[i];
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')))
                return false;
        }
    }
    memcpy(ssid, network, sizeof network - 1);
    memcpy(passphrase, key, sizeof key - 1);
    return true;
#else
    (void)ssid;
    (void)passphrase;
    return false;
#endif
}
#endif
