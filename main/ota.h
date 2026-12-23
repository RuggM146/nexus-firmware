#ifndef _OTA_H
#define _OTA_H

#include <cstddef>
#include <expected>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include <esp_err.h>
#include "board.h"
#include "cjson_utils.h"
#include "network_error.h"

class Ota {
public:
    // The maximum URL length in bytes, shared with the config portal.
    static constexpr std::size_t kMaxUrlLength = 255;

    // Accept an absolute HTTP(S) URL, or an empty value to use the default.
    // URLs must be ASCII; non-ASCII characters must be percent-encoded.
    static bool IsValidUrl(std::string_view url);

    Ota();
    ~Ota();

    NetworkResult<> CheckVersion();
    // Nexus: the server has moved, and the new one answers and knows this board. Asking changes nothing
    bool NewServerAnswers();
    // From now on that is the server: its answer counts like the one of any other check
    void MoveToNewServer();
    esp_err_t Activate();
    bool HasActivationChallenge() { return has_activation_challenge_; }
    bool HasNewVersion() { return has_new_version_; }
    bool HasMqttConfig() { return has_mqtt_config_; }
    bool HasWebsocketConfig() { return has_websocket_config_; }
    bool HasActivationCode() { return has_activation_code_; }
    bool HasServerTime() { return has_server_time_; }
    bool StartUpgrade(std::function<void(int progress, size_t speed)> callback);
    static bool Upgrade(const std::string& firmware_url, std::function<void(int progress, size_t speed)> callback);
    // At boot, before anything can fail: was the last update given up? The server is told
    static void JudgeLastUpdate();
    // It has started, and the server has answered or it has been running for a while: until then a
    // restart goes back to the version of before. Also for a restart that somebody wants.
    static void MarkCurrentVersionValid();
    // Every second: the same without a server
    static void MarkValidAfterAWhile();

    const std::string& GetFirmwareVersion() const { return firmware_version_; }
    const std::string& GetCurrentVersion() const { return current_version_; }
    const std::string& GetFirmwareUrl() const { return firmware_url_; }
    const std::string& GetActivationMessage() const { return activation_message_; }
    const std::string& GetActivationCode() const { return activation_code_; }
    std::string GetCheckVersionUrl();
    // Nexus: a console setting changed that only takes effect after a reboot
    bool NeedsRestart() const { return needs_restart_; }

private:
    NetworkResult<CJsonUniquePtr> Ask(const std::string& url);
    void Apply(cJSON* root);
    void ApplyNexusSettings(cJSON* nexus);
    std::string new_server_;  // "" = it has not moved
    CJsonUniquePtr new_server_answer_;
    std::string activation_message_;
    std::string activation_code_;
    bool has_new_version_ = false;
    static inline bool needs_restart_ = false;  // kept until the restart: every check has its own Ota
    bool has_mqtt_config_ = false;
    bool has_websocket_config_ = false;
    bool has_server_time_ = false;
    bool has_activation_code_ = false;
    bool has_serial_number_ = false;
    bool has_activation_challenge_ = false;
    std::string current_version_;
    std::string firmware_version_;
    std::string firmware_url_;
    std::string activation_challenge_;
    std::string serial_number_;
    int activation_timeout_ms_ = 30000;

    std::function<void(int progress, size_t speed)> upgrade_callback_;
    std::expected<std::vector<int>, std::string> ParseVersion(const std::string& version);
    bool IsNewVersionAvailable(const std::string& currentVersion, const std::string& newVersion);
    static inline std::string failed_version_;  // of the last update, "" = none
    std::string GetActivationPayload();
    std::unique_ptr<Http> SetupHttp(const std::string& url);
};

#endif // _OTA_H
