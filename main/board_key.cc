#include "board_key.h"

#include "settings.h"

#include <esp_random.h>
#include <lwip/inet.h>
#include <lwip/ip4_addr.h>

static std::string LoadOrCreateKey() {
    Settings settings("nexus", true);
    std::string key = settings.GetString("key");
    if (key.size() != 64) {
        // Really random only while the Wi-Fi is on: the version check, once connected, is the first
        // to ask for it
        uint8_t random[32];
        esp_fill_random(random, sizeof(random));
        key.clear();
        for (uint8_t byte : random) {
            key += "0123456789abcdef"[byte >> 4];
            key += "0123456789abcdef"[byte & 15];
        }
        settings.SetString("key", key);
    }
    return key;
}

static bool IsPrivateAddress(const std::string& url) {
    size_t start = url.find("://");
    if (start == std::string::npos) {
        return false;
    }
    start += 3;
    std::string host = url.substr(start, url.find_first_of(":/", start) - start);
    ip4_addr_t address;
    if (!ip4addr_aton(host.c_str(), &address)) {
        return false;
    }
    uint32_t ip = lwip_ntohl(address.addr);
    return ip >> 24 == 10 || ip >> 24 == 127 || ip >> 20 == 0xAC1 || ip >> 16 == 0xC0A8;
}

std::string BoardKeyFor(const std::string& url) {
    if (!url.starts_with("https://") && !url.starts_with("wss://") && !IsPrivateAddress(url)) {
        return "";
    }
    static const std::string key = LoadOrCreateKey();
    return key;
}
