// Nexus: the board connects when it is woken, so every second spent here is a second of silence.
// The linker sends all the TLS connections through this file (--wrap in CMakeLists.txt).

#include <mutex>
#include <string>
#include <utility>

#include <esp_log.h>
#include <esp_netif.h>
#include <esp_timer.h>
#include <esp_tls.h>
#include <netdb.h>

#define TAG "FastConnect"

static std::mutex mutex_;
static std::string last_host_;
static esp_tls_client_session_t* last_session_ = nullptr;

// lwIP asks the second DNS server only after the first has been silent for seconds, every time an
// address expires (5 minutes): a silent one goes last
static bool ResolveWithoutSilentDns(const std::string& host) {
    int64_t start = esp_timer_get_time();
    addrinfo* found = nullptr;
    int error = getaddrinfo(host.c_str(), nullptr, nullptr, &found);
    if (error == 0) {
        freeaddrinfo(found);  // lwIP keeps the address: the connection will not ask again
    }
    auto netif = esp_netif_get_default_netif();
    esp_netif_dns_info_t first = {}, second = {};
    if (esp_timer_get_time() - start < 1500 * 1000 ||
        esp_netif_get_dns_info(netif, ESP_NETIF_DNS_MAIN, &first) != ESP_OK ||
        esp_netif_get_dns_info(netif, ESP_NETIF_DNS_BACKUP, &second) != ESP_OK ||
        second.ip.u_addr.ip4.addr == 0) {
        return error == 0;
    }
    ESP_LOGW(TAG, "DNS " IPSTR " is silent, using " IPSTR " first", IP2STR(&first.ip.u_addr.ip4),
             IP2STR(&second.ip.u_addr.ip4));
    esp_netif_set_dns_info(netif, ESP_NETIF_DNS_MAIN, &second);
    esp_netif_set_dns_info(netif, ESP_NETIF_DNS_BACKUP, &first);
    return error == 0;
}

extern "C" int __real_esp_tls_conn_new_sync(const char* hostname, int hostlen, int port,
                                            const esp_tls_cfg_t* cfg, esp_tls_t* tls);

// Resuming the last session with a server skips the check of its certificates, over a second of
// calculations on this chip
extern "C" int __wrap_esp_tls_conn_new_sync(const char* hostname, int hostlen, int port,
                                            const esp_tls_cfg_t* cfg, esp_tls_t* tls) {
    std::string host(hostname, hostlen);
    if (!ResolveWithoutSilentDns(host)) {
        ESP_LOGW(TAG, "No address for %s", host.c_str());
        return -1;  // the connection would ask again and wait as long
    }

    esp_tls_client_session_t* session = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (last_host_ == host) {
            std::swap(session, last_session_);  // taken away: if it does not work, the next one is new
        }
    }
    esp_tls_cfg_t with_session = *cfg;
    with_session.client_session = session;
    if (with_session.timeout_ms == 0) {
        with_session.timeout_ms = 6000;  // or it waits for ever when the server goes silent halfway
    }
    int64_t start = esp_timer_get_time();
    int result = __real_esp_tls_conn_new_sync(hostname, hostlen, port, &with_session, tls);
    ESP_LOGI(TAG, "%s session: %d ms", session != nullptr ? "Resumed" : "New",
             (int)((esp_timer_get_time() - start) / 1000));
    if (session != nullptr) {
        esp_tls_free_client_session(session);
        session = nullptr;
    }
    if (result == 1 && (session = esp_tls_get_client_session(tls)) != nullptr) {
        std::lock_guard<std::mutex> lock(mutex_);
        last_host_ = host;
        std::swap(session, last_session_);
    }
    if (session != nullptr) {
        esp_tls_free_client_session(session);
    }
    return result;
}
