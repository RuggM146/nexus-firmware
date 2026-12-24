#include "application.h"
#include "assets.h"
#include "assets/lang_config.h"
#include "audio_codec.h"
#include "board.h"
#include "cjson_utils.h"
#include "display.h"
#include "mcp_server.h"
#include "mqtt_protocol.h"
#include "airplay/airplay.h"
#include "notify/sleep_sound.h"
#include "settings.h"
#include "system_info.h"
#include "text_glyph_payload.h"
#include "websocket_protocol.h"

#include <driver/gpio.h>
#include <esp_log.h>
#include <arpa/inet.h>
#include <cJSON.h>
#include <algorithm>
#include <cstring>
#include <future>
#include <limits>

#define TAG "Application"

Application::Application() : notify_player_(audio_service_) {
    event_group_ = xEventGroupCreate();

#if CONFIG_USE_DEVICE_AEC && CONFIG_USE_SERVER_AEC
#error "CONFIG_USE_DEVICE_AEC and CONFIG_USE_SERVER_AEC cannot be enabled at the same time"
#elif CONFIG_USE_DEVICE_AEC
    aec_mode_ = kAecOnDeviceSide;
#elif CONFIG_USE_SERVER_AEC
    aec_mode_ = kAecOnServerSide;
#else
    aec_mode_ = kAecOff;
#endif

    esp_timer_create_args_t clock_timer_args = {.callback =
                                                    [](void* arg) {
                                                        Application* app = (Application*)arg;
                                                        xEventGroupSetBits(app->event_group_,
                                                                           MAIN_EVENT_CLOCK_TICK);
                                                    },
                                                .arg = this,
                                                .dispatch_method = ESP_TIMER_TASK,
                                                .name = "clock_timer",
                                                .skip_unhandled_events = true};
    esp_timer_create(&clock_timer_args, &clock_timer_handle_);

    esp_timer_create_args_t follow_up_timer_args = {
        .callback =
            [](void* arg) {
                Application* app = (Application*)arg;
                app->Schedule([app]() {
                    // Any state change stops the timer, so we are still in the follow-up window
                    if (app->GetDeviceState() == kDeviceStateListening && !app->thinking_) {
                        bool voice = app->audio_service_.IsVoiceDetected();
                        ESP_LOGI(TAG, "%s: back to idle", voice ? "Time is up" : "Nobody spoke");
                        if (voice && app->protocol_) {
                            app->protocol_->SendStopListening();  // answer what was heard so far
                        }
                        app->SetDeviceState(kDeviceStateIdle);
                    }
                });
            },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "follow_up",
        .skip_unhandled_events = true};
    esp_timer_create(&follow_up_timer_args, &follow_up_timer_);
}

Application::~Application() {
    notify_player_.Stop();
    if (clock_timer_handle_ != nullptr) {
        esp_timer_stop(clock_timer_handle_);
        esp_timer_delete(clock_timer_handle_);
    }
    if (startup_wake_word_hint_timer_ != nullptr) {
        esp_timer_stop(startup_wake_word_hint_timer_);
        esp_timer_delete(startup_wake_word_hint_timer_);
    }
    if (follow_up_timer_ != nullptr) {
        esp_timer_stop(follow_up_timer_);
        esp_timer_delete(follow_up_timer_);
    }
    vEventGroupDelete(event_group_);
}

bool Application::SetDeviceState(DeviceState state) {
    if (state != kDeviceStateSpeaking) {
        thinking_ = false;  // however the wait ended, the ring stops turning
    }
    return state_machine_.TransitionTo(state);
}

void Application::SetThinking(bool thinking) {
    if (thinking_.exchange(thinking) != thinking) {
        Schedule([]() { Board::GetInstance().GetLed()->OnStateChanged(); });
    }
}

void Application::SetCharacterColors(const cJSON* json) {
    auto read = [json](const char* name) {
        auto list = cJSON_GetObjectItem(json, name);
        int rgb = 0;
        for (int i = 0; i < 3; i++) {
            auto part = cJSON_GetArrayItem(list, i);
            if (!cJSON_IsNumber(part) || part->valueint < 0 || part->valueint > 255) {
                return 0;
            }
            rgb = rgb << 8 | part->valueint;
        }
        return rgb;
    };
    int color = read("color"), speak_color = read("speak_color");
    if (color != 0 && speak_color != 0) {
        Schedule([color, speak_color]() {
            Board::GetInstance().GetLed()->SetColors(color, speak_color);
        });
    }
}

void Application::Initialize() {
    Ota::JudgeLastUpdate();
    auto& board = Board::GetInstance();
    SetDeviceState(kDeviceStateStarting);

    // Setup the display
    auto display = board.GetDisplay();
    display->SetupUI();
    // Print board name/version info
    display->SetChatMessage("system", SystemInfo::GetUserAgent().c_str());

    // Setup the audio service
    auto codec = board.GetAudioCodec();
    audio_service_.Initialize(codec);
    audio_service_.SetMicrophoneOff(Settings("audio", false).GetInt("mic_off", 0) != 0);
    audio_service_.Start();
    ESP_LOGI(TAG, "After board/audio init");
    SystemInfo::PrintHeapStats();

    AudioServiceCallbacks callbacks;
    callbacks.on_send_queue_available = [this]() {
        xEventGroupSetBits(event_group_, MAIN_EVENT_SEND_AUDIO);
    };
    callbacks.on_wake_word_detected = [this](const std::string& wake_word) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_WAKE_WORD_DETECTED);
    };
    callbacks.on_vad_change = [this](bool speaking) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_VAD_CHANGE);
    };
    callbacks.on_playback_drained = [this]() {
        xEventGroupSetBits(event_group_, MAIN_EVENT_PLAYBACK_DRAINED);
    };
    callbacks.on_playback_progress = [this](uint32_t playback_id, uint32_t media_position_ms) {
        notify_player_.OnPlaybackProgress(playback_id, media_position_ms);
    };
    audio_service_.SetCallbacks(callbacks);

    // Load local fonts, images and speech models before starting the network. A pending
    // update must finish first: these resources can reference the partition being rewritten.
    {
        Settings settings("assets", false);
        if (settings.GetString("download_url").empty()) {
            CheckAssetsVersion();
        }
    }

    // Add state change listeners
    state_machine_.AddStateChangeListener([this](DeviceState old_state, DeviceState new_state) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_STATE_CHANGED);
    });

    // Start the clock timer to update the status bar
    esp_timer_start_periodic(clock_timer_handle_, 1000000);

    // Add MCP common tools (only once during initialization)
    auto& mcp_server = McpServer::GetInstance();
    mcp_server.AddCommonTools();
    mcp_server.AddUserOnlyTools();
    // Registration is complete here, so this is the only place the whole inventory exists.
    // It is logged because a server that accepts a bounded number of tools drops the rest
    // quietly: the only sign on this device was an alert at boot and a sad face, which is
    // easy to see and hard to connect to a tool list.
    mcp_server.LogToolInventory();

    // Set network event callback for UI updates and network state handling
    board.SetNetworkEventCallback([this](NetworkEvent event, const std::string& data) {
        auto display = Board::GetInstance().GetDisplay();

        switch (event) {
            case NetworkEvent::Scanning:
                display->ShowNotification(Lang::Strings::SCANNING_WIFI, 30000);
                xEventGroupSetBits(event_group_, MAIN_EVENT_NETWORK_DISCONNECTED);
                break;
            case NetworkEvent::Connecting: {
                if (data.empty()) {
                    // Cellular network - registering without carrier info yet
                    display->SetStatus(Lang::Strings::REGISTERING_NETWORK);
                } else {
                    // WiFi or cellular with carrier info
                    std::string msg = Lang::Strings::CONNECT_TO;
                    msg += data;
                    msg += "...";
                    display->ShowNotification(msg.c_str(), 30000);
                }
                break;
            }
            case NetworkEvent::Connected: {
                std::string msg = Lang::Strings::CONNECTED_TO;
                msg += data;
                display->ShowNotification(msg.c_str(), 30000);
                xEventGroupSetBits(event_group_, MAIN_EVENT_NETWORK_CONNECTED);
                break;
            }
            case NetworkEvent::Disconnected:
                xEventGroupSetBits(event_group_, MAIN_EVENT_NETWORK_DISCONNECTED);
                break;
            case NetworkEvent::WifiConfigModeEnter:
                // WiFi config mode enter is handled by WifiBoard internally
                break;
            case NetworkEvent::WifiConfigModeExit:
                // WiFi config mode exit is handled by WifiBoard internally
                break;
            // Cellular modem specific events
            case NetworkEvent::ModemDetecting:
                display->SetStatus(Lang::Strings::DETECTING_MODULE);
                break;
            case NetworkEvent::ModemErrorNoSim:
                Alert(Lang::Strings::ERROR, Lang::Strings::PIN_ERROR, "warning",
                      Lang::Sounds::OGG_ERR_PIN);
                break;
            case NetworkEvent::ModemErrorRegDenied:
                Alert(Lang::Strings::ERROR, Lang::Strings::REG_ERROR, "warning",
                      Lang::Sounds::OGG_ERR_REG);
                break;
            case NetworkEvent::ModemErrorInitFailed:
                Alert(Lang::Strings::ERROR, Lang::Strings::MODEM_INIT_ERROR, "warning",
                      Lang::Sounds::OGG_EXCLAMATION);
                break;
            case NetworkEvent::ModemErrorTimeout:
                display->SetStatus(Lang::Strings::REGISTERING_NETWORK);
                break;
        }
    });

    // Start network asynchronously
    board.StartNetwork();

    // Update the status bar immediately to show the network state
    display->UpdateStatusBar(true);
}

void Application::Run() {
    // Set the priority of the main task to 10
    vTaskPrioritySet(nullptr, 10);

    const EventBits_t ALL_EVENTS =
        MAIN_EVENT_SCHEDULE | MAIN_EVENT_SEND_AUDIO | MAIN_EVENT_WAKE_WORD_DETECTED |
        MAIN_EVENT_VAD_CHANGE | MAIN_EVENT_CLOCK_TICK | MAIN_EVENT_ERROR |
        MAIN_EVENT_NETWORK_CONNECTED | MAIN_EVENT_NETWORK_DISCONNECTED | MAIN_EVENT_TOGGLE_CHAT |
        MAIN_EVENT_START_LISTENING | MAIN_EVENT_STOP_LISTENING | MAIN_EVENT_ACTIVATION_DONE |
        MAIN_EVENT_STATE_CHANGED | MAIN_EVENT_PLAYBACK_DRAINED | MAIN_EVENT_STARTUP_HINT_TIMEOUT |
        MAIN_EVENT_PROTOCOL_PENDING;

    while (true) {
        auto bits = xEventGroupWaitBits(event_group_, ALL_EVENTS, pdTRUE, pdFALSE, portMAX_DELAY);

        if (bits & MAIN_EVENT_ERROR) {
            auto state = GetDeviceState();
            if (state == kDeviceStateNotifying) {
                StopNotification();
            } else if (state != kDeviceStateIdle) {
                server_failed_ = true;
            }
            SetDeviceState(kDeviceStateIdle);
            Alert(Lang::Strings::ERROR, last_error_message_.c_str(), "cancel");
        }

        if (bits & MAIN_EVENT_NETWORK_CONNECTED) {
            HandleNetworkConnectedEvent();
        }

        if (bits & MAIN_EVENT_NETWORK_DISCONNECTED) {
            HandleNetworkDisconnectedEvent();
        }

        if (bits & MAIN_EVENT_ACTIVATION_DONE) {
            HandleActivationDoneEvent();
        }

        if (bits & MAIN_EVENT_STATE_CHANGED) {
            HandleStateChangedEvent();
        }

        if (bits & MAIN_EVENT_PLAYBACK_DRAINED) {
            if (audio_service_.IsPlaybackIdle()) {
                notify_player_.OnPlaybackDrained();
            }
            PlaySong();
            // Deferred listening start (auto mode): the playback queue has
            // drained, so it is now safe to enable voice processing.
            if (pending_listening_start_ && GetDeviceState() == kDeviceStateListening &&
                audio_service_.IsPlaybackIdle()) {
                pending_listening_start_ = false;
                StartListeningAudio();
            }
        }

        if (bits & MAIN_EVENT_TOGGLE_CHAT) {
            HandleToggleChatEvent();
        }

        if (bits & MAIN_EVENT_START_LISTENING) {
            HandleStartListeningEvent();
        }

        if (bits & MAIN_EVENT_STOP_LISTENING) {
            HandleStopListeningEvent();
        }

        if ((bits & MAIN_EVENT_PROTOCOL_PENDING) && protocol_) {
            protocol_->ProcessPending();
        }

        // While connecting the words wait in the queue: the server must first hear "listen"
        if ((bits & MAIN_EVENT_SEND_AUDIO) && GetDeviceState() != kDeviceStateConnecting) {
            while (auto packet = audio_service_.PopPacketFromSendQueue()) {
                if (protocol_ && !protocol_->SendAudio(std::move(packet))) {
                    // Drop the remaining packets. Leaving them in the queue would
                    // stall the Opus codec task (it waits for queue space), which in
                    // turn deadlocks the whole audio input pipeline, as no new
                    // MAIN_EVENT_SEND_AUDIO event would ever be triggered again.
                    while (audio_service_.PopPacketFromSendQueue())
                        ;
                    break;
                }
            }
        }

        if (bits & MAIN_EVENT_WAKE_WORD_DETECTED) {
            HandleWakeWordDetectedEvent();
        }

        if (bits & MAIN_EVENT_VAD_CHANGE) {
            if (GetDeviceState() == kDeviceStateListening && follow_up_ms_ > 0) {
                // While someone talks, up to 15 s; after, 5 s for the server to answer. Without
                // echo cancelling a steady noise reads as voice: the cap still closes the window.
                bool voice = audio_service_.IsVoiceDetected();
                ESP_LOGI(TAG, "Voice %s", voice ? "on" : "off");
                esp_timer_stop(follow_up_timer_);  // returns an error when not running: harmless
                // Where people talk or a TV is on, voice comes and goes for ever: 30 s in all
                int64_t left_us = listening_since_us_ + 30000000 - esp_timer_get_time();
                esp_timer_start_once(follow_up_timer_, std::clamp<int64_t>(left_us, 1000, voice ? 15000000 : 5000000));
            }
            if (GetDeviceState() == kDeviceStateListening) {
                auto led = Board::GetInstance().GetLed();
                led->OnStateChanged();
            }
        }

        if (bits & MAIN_EVENT_SCHEDULE) {
            std::unique_lock<std::mutex> lock(mutex_);
            auto tasks = std::move(main_tasks_);
            lock.unlock();
            for (auto& task : tasks) {
                task();
            }
        }

        if (bits & MAIN_EVENT_CLOCK_TICK) {
            clock_ticks_++;
            Ota::MarkValidAfterAWhile();
            CheckServerIsAlive();
            if (stop_audio_at_ != 0 && esp_timer_get_time() >= stop_audio_at_) {
                ESP_LOGI(TAG, "The time set for the music is over");
                StopMusic();
            }
            PlaySong();  // if something was in the way before
            auto display = Board::GetInstance().GetDisplay();
            display->UpdateStatusBar();

            // Print debug info every 10 seconds
            if (clock_ticks_ % 10 == 0) {
                SystemInfo::PrintHeapStats();
                // SystemInfo::PrintTaskList();
                // SystemInfo::PrintTaskCpuUsage(pdMS_TO_TICKS(1000));
            }
        }
        if (bits & MAIN_EVENT_STARTUP_HINT_TIMEOUT) {
            HideStartupWakeWordHint();
        }
        ShowStartupWakeWordHint();
    }
}

void Application::HandleNetworkConnectedEvent() {
    ESP_LOGI(TAG, "Network connected");
    AirPlay::Start();
    auto state = GetDeviceState();

    if (state == kDeviceStateStarting || state == kDeviceStateWifiConfiguring) {
        // Network is ready, start activation
        SetDeviceState(kDeviceStateActivating);
        if (activation_task_handle_ != nullptr) {
            ESP_LOGW(TAG, "Activation task already running");
            return;
        }

        xTaskCreate(
            [](void* arg) {
                Application* app = static_cast<Application*>(arg);
                app->ActivationTask();
                app->activation_task_handle_ = nullptr;
                vTaskDelete(NULL);
            },
            "activation", 4096 * 2, this, 2, &activation_task_handle_);
    }

    // Update the status bar immediately to show the network state
    auto display = Board::GetInstance().GetDisplay();
    display->UpdateStatusBar(true);
}

void Application::HandleNetworkDisconnectedEvent() {
    // Close current conversation when network disconnected
    auto state = GetDeviceState();
    if (state == kDeviceStateConnecting || state == kDeviceStateListening ||
        state == kDeviceStateSpeaking) {
        ESP_LOGI(TAG, "Closing audio channel due to network disconnection");
        protocol_->CloseAudioChannel();
        server_failed_ = true;
        SetDeviceState(kDeviceStateIdle);
    }

    // Update the status bar immediately to show the network state
    auto display = Board::GetInstance().GetDisplay();
    display->UpdateStatusBar(true);
}

void Application::HandleActivationDoneEvent() {
    ESP_LOGI(TAG, "Activation done");

    SystemInfo::PrintHeapStats();
    // The server has answered late, and a phone is already playing: its music goes on
    const bool music_on = GetDeviceState() == kDeviceStateNotifying;
    if (!music_on) {
        SetDeviceState(kDeviceStateIdle);
    }

    has_server_time_ = ota_->HasServerTime();

    // Protocol start may have already raised MAIN_EVENT_ERROR. Do not replace
    // that alert with the "ready" UI/sound — the main loop can process both
    // events back-to-back because the activation task is lower priority.
    const bool has_error = !last_error_message_.empty();
    if (!startup_completed_) {
        startup_completed_ = true;
        pending_startup_wake_word_hint_ = !has_error;
    }
    if (!has_error) {
        auto display = Board::GetInstance().GetDisplay();
        std::string message = std::string(Lang::Strings::VERSION) + ota_->GetCurrentVersion();
        display->ShowNotification(message.c_str());
        display->SetChatMessage("system", "");
    }

    // Release OTA object after activation is complete
    ota_.reset();
    if (!music_on) {
        Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
    }

    if (!has_error && !music_on) {
        Schedule([this]() {
            // Play the success sound to indicate the device is ready
            audio_service_.PlaySound(Lang::Sounds::OGG_SUCCESS);
        });
    }
}

void Application::ActivationTask() {
    // Create OTA object for activation process
    ota_ = std::make_unique<Ota>();

    // Check for new assets version
    CheckAssetsVersion();

    // Check for new firmware version
    CheckNewVersion();

    // Initialize the protocol
    InitializeProtocol();

    // Signal completion to main loop
    xEventGroupSetBits(event_group_, MAIN_EVENT_ACTIVATION_DONE);
}

void Application::CheckAssetsVersion() {
    // Only allow CheckAssetsVersion to be called once
    if (assets_version_checked_) {
        return;
    }
    assets_version_checked_ = true;

    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto& assets = Assets::GetInstance();

    if (!assets.partition_valid()) {
        ESP_LOGW(TAG, "Assets partition is disabled for board %s", BOARD_NAME);
        return;
    }

    Settings settings("assets", true);
    // Check if there is a new assets need to be downloaded
    std::string download_url = settings.GetString("download_url");

    if (!download_url.empty()) {
        settings.EraseKey("download_url");

        char message[256];
        snprintf(message, sizeof(message), Lang::Strings::FOUND_NEW_ASSETS, download_url.c_str());
        Alert(Lang::Strings::LOADING_ASSETS, message, "cloud_download", Lang::Sounds::OGG_UPGRADE);

        // Wait for the audio service to be idle for 3 seconds
        vTaskDelay(pdMS_TO_TICKS(3000));
        SetDeviceState(kDeviceStateUpgrading);
        board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
        display->SetChatMessage("system", Lang::Strings::PLEASE_WAIT);

        bool success =
            assets.Download(download_url, [this, display](int progress, size_t speed) -> void {
                char buffer[32];
                snprintf(buffer, sizeof(buffer), "%d%% %uKB/s", progress, speed / 1024);
                Schedule([display, message = std::string(buffer)]() {
                    display->SetChatMessage("system", message.c_str());
                });
            });

        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        vTaskDelay(pdMS_TO_TICKS(1000));

        if (!success) {
            Alert(Lang::Strings::ERROR, Lang::Strings::DOWNLOAD_ASSETS_FAILED, "cancel",
                  Lang::Sounds::OGG_EXCLAMATION);
            vTaskDelay(pdMS_TO_TICKS(2000));
            SetDeviceState(kDeviceStateActivating);
            return;
        }
    }

    // Apply assets
    assets.Apply();
    display->SetChatMessage("system", "");
    // "robot_2" is declared only by a board shipping its own pack: esp-vocat maps it to
    // neutral.eaf, and the rgb-matrix display special-cases the string. None of the shared
    // esp_emote_assets packs (320_240, 360_360, 1024_600) declares it, so on every board that
    // uses one this call fails, logs two errors and leaves whatever face was already up.
    // Fall back to an emotion all three packs do declare.
    if (!display->SetEmotion("robot_2")) {
        display->SetEmotion("neutral");
    }
}

void Application::CheckNewVersion() {
    bool first_failure = true;
    int retry_delay = 10;  // Initial retry delay in seconds

    auto& board = Board::GetInstance();
    while (true) {
        auto display = board.GetDisplay();
        display->SetStatus(Lang::Strings::CHECKING_NEW_VERSION);

        auto check = ota_->CheckVersion();
        const bool moved = !check && ota_->NewServerAnswers();
        if (moved) {
            ota_->MoveToNewServer();
        }
        if (!check && !moved) {
            const auto& err = check.error();
            char error_message[160];
            int error_message_length =
                snprintf(error_message, sizeof(error_message), "%s", err.ToString().c_str());
            if (error_message_length < 0 ||
                error_message_length >= static_cast<int>(sizeof(error_message))) {
                snprintf(error_message, sizeof(error_message), "%s", err.Message());
            }

            char buffer[320];
            int alert_message_length =
                snprintf(buffer, sizeof(buffer), Lang::Strings::CHECK_NEW_VERSION_FAILED,
                         retry_delay, error_message);
            if (alert_message_length < 0 ||
                alert_message_length >= static_cast<int>(sizeof(buffer))) {
                snprintf(buffer, sizeof(buffer), "%s", err.Message());
            }
            Alert(Lang::Strings::ERROR, buffer, "cloud_off",
                  first_failure ? Lang::Sounds::OGG_EXCLAMATION : std::string_view());
            first_failure = false;
            // Not stuck here: the alarms ring, and who calls Nexus is told that there is no server
            if (GetDeviceState() == kDeviceStateActivating) {
                SetDeviceState(kDeviceStateIdle);
            }

            // For ever: without this check the board cannot talk to its server
            ESP_LOGW(TAG, "Check new version failed, retry in %d seconds", retry_delay);
            retry_version_check_ = false;
            for (int i = 0; i < retry_delay && !retry_version_check_; i++) {
                vTaskDelay(pdMS_TO_TICKS(1000));
            }
            retry_delay = std::min(retry_delay * 2, 60);
            continue;
        }
        retry_delay = 10;  // Reset retry delay
        while (alarm_ringing) {  // an update or a restart would cut it
            vTaskDelay(pdMS_TO_TICKS(500));
        }

        // The server has answered: this version works, also if a newer one is waiting
        Ota::MarkCurrentVersionValid();
        if (ota_->HasNewVersion()) {
            if (UpgradeFirmware(ota_->GetFirmwareUrl(), ota_->GetFirmwareVersion())) {
                return;  // This line will never be reached after reboot
            }
            // If upgrade failed, continue to normal operation
        }

        if (ota_->NeedsRestart()) {
            Reboot();  // a console setting changed while the device was off
        }
        if (!ota_->HasActivationCode() && !ota_->HasActivationChallenge()) {
            // Exit the loop if done checking new version
            break;
        }

        display->SetStatus(Lang::Strings::ACTIVATION);
        // Activation code is shown to the user and waiting for the user to input
        if (ota_->HasActivationCode()) {
            ShowActivationCode(ota_->GetActivationCode(), ota_->GetActivationMessage());
        }

        // This will block the loop until the activation is done or timeout
        for (int i = 0; i < 10; ++i) {
            ESP_LOGI(TAG, "Activating... %d/%d", i + 1, 10);
            esp_err_t err = ota_->Activate();
            if (err == ESP_OK) {
                break;
            } else if (err == ESP_ERR_TIMEOUT) {
                vTaskDelay(pdMS_TO_TICKS(3000));
            } else {
                vTaskDelay(pdMS_TO_TICKS(10000));
            }
            if (GetDeviceState() == kDeviceStateIdle) {
                break;
            }
        }
    }
}

void Application::InitializeProtocol() {
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto codec = board.GetAudioCodec();

    display->SetStatus(Lang::Strings::LOADING_PROTOCOL);

    if (ota_->HasMqttConfig()) {
        protocol_ = std::make_unique<MqttProtocol>();
    } else if (ota_->HasWebsocketConfig()) {
        protocol_ = std::make_unique<WebsocketProtocol>();
    } else {
        ESP_LOGW(TAG, "No protocol specified in the OTA config, using MQTT");
        protocol_ = std::make_unique<MqttProtocol>();
    }

    protocol_->OnConnected([this]() { DismissAlert(); });

    protocol_->OnNetworkError([this](const std::string& message) {
        last_error_message_ = message;
        xEventGroupSetBits(event_group_, MAIN_EVENT_ERROR);
    });

    protocol_->OnIncomingAudio([this](std::unique_ptr<AudioStreamPacket> packet) {
        if (GetDeviceState() == kDeviceStateSpeaking && !aborted_) {
            silent_seconds_ = 0;
            voice_began_ = true;
            SetThinking(false);
            if (!audio_service_.PushPacketToDecodeQueue(std::move(packet)) && !voice_dropped_.exchange(true)) {
                ESP_LOGW(TAG, "Too much voice at once: words are lost");
            }
        }
    });

    protocol_->OnAudioChannelOpened([this, codec, &board]() {
        board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
        if (protocol_->server_sample_rate() != codec->output_sample_rate()) {
            ESP_LOGW(TAG,
                     "Server sample rate %d does not match device output sample rate %d, "
                     "resampling may cause distortion",
                     protocol_->server_sample_rate(), codec->output_sample_rate());
        }
    });

    protocol_->OnAudioChannelClosed([this]() {
        Schedule([this]() {
            // An old channel, silent for 2 minutes, was replaced by a new one: the conversation goes on.
            // With the Wi-Fi already asleep the new one took 2 s to open.
            if (protocol_ && protocol_->IsAudioChannelOpened()) {
                return;
            }
            if (GetDeviceState() != kDeviceStateNotifying) {  // the music needs the Wi-Fi awake, and lowers it at its end
                Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
            }
            auto display = Board::GetInstance().GetDisplay();
            display->SetChatMessage("system", "");
            // When the board itself hangs up it is idle by now. In the follow-up window the server
            // may, and before it nobody waits for an answer.
            auto state = GetDeviceState();
            if ((state == kDeviceStateSpeaking && !aborted_) ||
                (state == kDeviceStateListening && follow_up_ms_ == 0 && !pending_listening_start_)) {
                server_failed_ = true;
            }
            if (state != kDeviceStateNotifying) {  // the music goes on without the server
                SetDeviceState(kDeviceStateIdle);
            }
        });
    });

    protocol_->OnIncomingJson([this, display](const cJSON* root) {
        // Parse JSON data
        auto type = cJSON_GetObjectItem(root, "type");
        if (!cJSON_IsString(type)) {
            ESP_LOGW(TAG, "Incoming JSON message has no type");
            return;
        }
        if (!aborted_) {
            silent_seconds_ = 0;
        }
        if (strcmp(type->valuestring, "notify") == 0) {
            auto audio_url = cJSON_GetObjectItem(root, "audio_url");
            if (!cJSON_IsString(audio_url) || audio_url->valuestring[0] == '\0') {
                ESP_LOGW(TAG, "Notify message requires audio_url");
                return;
            }

            std::vector<NotifySubtitle> subtitles;
            auto subtitles_json = cJSON_GetObjectItem(root, "subtitles");
            if (subtitles_json != nullptr && !cJSON_IsArray(subtitles_json)) {
                ESP_LOGW(TAG, "Notify subtitles must be an array");
                return;
            }
            if (cJSON_IsArray(subtitles_json)) {
                cJSON* item = nullptr;
                cJSON_ArrayForEach (item, subtitles_json) {
                    auto start_ms = cJSON_GetObjectItem(item, "start_ms");
                    auto text = cJSON_GetObjectItem(item, "text");
                    if (!cJSON_IsNumber(start_ms) || start_ms->valuedouble < 0 ||
                        start_ms->valuedouble > std::numeric_limits<uint32_t>::max() ||
                        !cJSON_IsString(text)) {
                        ESP_LOGW(TAG, "Ignoring invalid notify subtitle");
                        continue;
                    }
                    subtitles.push_back({.start_ms = static_cast<uint32_t>(start_ms->valuedouble),
                                         .text = text->valuestring});
                }
            }

            Schedule([this, url = std::string(audio_url->valuestring),
                      subtitles = std::move(subtitles)]() mutable {
                StartNotification(std::move(url), std::move(subtitles));
            });
        } else if (strcmp(type->valuestring, "tts") == 0) {
            auto state = cJSON_GetObjectItem(root, "state");
            if (!cJSON_IsString(state)) {
                return;
            }
            if (strcmp(state->valuestring, "start") == 0) {
                Schedule([this]() {
                    aborted_ = false;
                    voice_dropped_ = false;
                    last_reply_is_question_ = false;
                    if (SetDeviceState(kDeviceStateSpeaking)) {
                        SetThinking(true);  // until the first sound
                    }
                });
            } else if (strcmp(state->valuestring, "stop") == 0) {
                Schedule([this]() {
                    if (GetDeviceState() == kDeviceStateSpeaking) {
                        if (listening_mode_ == kListeningModeManualStop || MusicIsWaiting() ||
                            audio_service_.IsMicrophoneOff()) {
                            SetDeviceState(kDeviceStateIdle);
                        } else {
#ifdef CONFIG_IDLE_AFTER_SPEAKING
                            // Listen briefly for an answer, longer when the reply asked something
                            follow_up_ms_ = last_reply_is_question_ || long_follow_up_ ? 5000 : 2000;
#endif
                            SetDeviceState(kDeviceStateListening);
                        }
                    } else {
                        NoReplyIsComing();  // "basta": the server says so, then it hangs up
                    }
                });
            } else if (strcmp(state->valuestring, "sentence_start") == 0) {
                auto text = cJSON_GetObjectItem(root, "text");
                if (cJSON_IsString(text)) {
                    std::vector<TextGlyph> glyphs;
                    uint8_t bpp = 0;
                    if (!TextGlyphPayload::Parse(root, glyphs, bpp)) {
                        glyphs.clear();
                    }
                    // Never the words: they may be a reminder or something remembered
                    ESP_LOGI(TAG, "<< %u bytes", (unsigned)strlen(text->valuestring));
                    Schedule([this, display, message = std::string(text->valuestring),
                              glyphs = std::move(glyphs), bpp]() {
                        auto end = message.find_last_not_of(" \t\r\n\"'\u00bb)");
                        last_reply_is_question_ = end != std::string::npos && message[end] == '?';
                        SaysItsName(strcasestr(message.c_str(), "exus") != nullptr);
                        display->AddTextGlyphs(glyphs, bpp);
                        display->SetChatMessage("assistant", message.c_str());
                    });
                }
            }
        } else if (strcmp(type->valuestring, "stt") == 0) {
            auto text = cJSON_GetObjectItem(root, "text");
            if (cJSON_IsString(text)) {
                std::vector<TextGlyph> glyphs;
                uint8_t bpp = 0;
                if (!TextGlyphPayload::Parse(root, glyphs, bpp)) {
                    glyphs.clear();
                }
                ESP_LOGI(TAG, ">> %u bytes", (unsigned)strlen(text->valuestring));
                Schedule([this, display, message = std::string(text->valuestring),
                          glyphs = std::move(glyphs), bpp]() {
                    ReplyIsComing();
                    display->AddTextGlyphs(glyphs, bpp);
                    display->SetChatMessage("user", message.c_str());
                });
            }
        } else if (strcmp(type->valuestring, "llm") == 0) {
            auto emotion = cJSON_GetObjectItem(root, "emotion");
            if (cJSON_IsString(emotion)) {
                Schedule([display, emotion_str = std::string(emotion->valuestring)]() {
                    display->SetEmotion(emotion_str.c_str());
                });
            }
        } else if (strcmp(type->valuestring, "mcp") == 0) {
            auto payload = cJSON_GetObjectItem(root, "payload");
            if (cJSON_IsObject(payload)) {
                McpServer::GetInstance().ParseMessage(payload);
            }
        } else if (strcmp(type->valuestring, "nexus") == 0) {
            auto event = cJSON_GetObjectItem(root, "event");
            if (!cJSON_IsString(event)) {
                return;
            }
            if (strcmp(event->valuestring, "music") == 0) {
                radio_on_ = cJSON_IsTrue(cJSON_GetObjectItem(root, "on"));
            } else if (strcmp(event->valuestring, "color") == 0) {
                SetCharacterColors(root);
            } else if (strcmp(event->valuestring, "thinking") == 0) {
                Schedule([this]() { ReplyIsComing(); });
            } else if (strcmp(event->valuestring, "nothing") == 0) {
                Schedule([this]() { NoReplyIsComing(); });
            }
        } else if (strcmp(type->valuestring, "system") == 0) {
            auto command = cJSON_GetObjectItem(root, "command");
            if (cJSON_IsString(command)) {
                ESP_LOGI(TAG, "System command: %s", command->valuestring);
                if (strcmp(command->valuestring, "reboot") == 0) {
                    // Do a reboot if user requests a OTA update
                    Schedule([this]() { Reboot(); });
                } else {
                    ESP_LOGW(TAG, "Unknown system command: %s", command->valuestring);
                }
            }
        } else if (strcmp(type->valuestring, "alert") == 0) {
            auto status = cJSON_GetObjectItem(root, "status");
            auto message = cJSON_GetObjectItem(root, "message");
            auto emotion = cJSON_GetObjectItem(root, "emotion");
            if (cJSON_IsString(status) && cJSON_IsString(message) && cJSON_IsString(emotion)) {
                Alert(status->valuestring, message->valuestring, emotion->valuestring,
                      Lang::Sounds::OGG_VIBRATION);
            } else {
                ESP_LOGW(TAG, "Alert command requires status, message and emotion");
            }
#if CONFIG_RECEIVE_CUSTOM_MESSAGE
        } else if (strcmp(type->valuestring, "custom") == 0) {
            auto payload = cJSON_GetObjectItem(root, "payload");
            CJsonStringUniquePtr root_json(cJSON_PrintUnformatted(root));
            ESP_LOGI(TAG, "Received custom message: %s", root_json ? root_json.get() : "");
            if (cJSON_IsObject(payload)) {
                CJsonStringUniquePtr payload_json(cJSON_PrintUnformatted(payload));
                if (payload_json) {
                    Schedule([this, display, payload_str = std::string(payload_json.get())]() {
                        display->SetChatMessage("system", payload_str.c_str());
                    });
                }
            } else {
                ESP_LOGW(TAG, "Invalid custom message format: missing payload");
            }
#endif
        } else {
            ESP_LOGW(TAG, "Unknown message type: %s", type->valuestring);
        }
    });

    protocol_->Start();
}

void Application::ShowActivationCode(const std::string& code, const std::string& message) {
    struct digit_sound {
        char digit;
        const std::string_view& sound;
    };
    static const std::array<digit_sound, 10> digit_sounds{
        {digit_sound{'0', Lang::Sounds::OGG_0}, digit_sound{'1', Lang::Sounds::OGG_1},
         digit_sound{'2', Lang::Sounds::OGG_2}, digit_sound{'3', Lang::Sounds::OGG_3},
         digit_sound{'4', Lang::Sounds::OGG_4}, digit_sound{'5', Lang::Sounds::OGG_5},
         digit_sound{'6', Lang::Sounds::OGG_6}, digit_sound{'7', Lang::Sounds::OGG_7},
         digit_sound{'8', Lang::Sounds::OGG_8}, digit_sound{'9', Lang::Sounds::OGG_9}}};

    // This sentence uses 9KB of SRAM, so we need to wait for it to finish
    Alert(Lang::Strings::ACTIVATION, message.c_str(), "link", Lang::Sounds::OGG_ACTIVATION);

    for (const auto& digit : code) {
        auto it = std::find_if(digit_sounds.begin(), digit_sounds.end(),
                               [digit](const digit_sound& ds) { return ds.digit == digit; });
        if (it != digit_sounds.end()) {
            audio_service_.PlaySound(it->sound);
        }
    }
}

void Application::Alert(const char* status, const char* message, const char* emotion,
                        const std::string_view& sound) {
    ESP_LOGW(TAG, "Alert [%s] %s: %s", emotion, status, message);
    auto display = Board::GetInstance().GetDisplay();
    display->SetStatus(status);
    display->SetEmotion(emotion);
    display->SetChatMessage("system", message);
    if (!sound.empty()) {
        audio_service_.PlaySound(sound);
    }
}

void Application::DismissAlert() {
    last_error_message_.clear();
    if (GetDeviceState() == kDeviceStateIdle) {
        auto display = Board::GetInstance().GetDisplay();
        display->SetStatus(Lang::Strings::STANDBY);
        display->SetEmotion("neutral");
        display->SetChatMessage("system", "");
    }
}

void Application::ToggleChatState() { xEventGroupSetBits(event_group_, MAIN_EVENT_TOGGLE_CHAT); }

void Application::ToggleMicrophone() {
    // At once: the main loop can be busy connecting for seconds
    audio_service_.SetMicrophoneOff(!audio_service_.IsMicrophoneOff());
    Schedule([this]() {
        bool off = audio_service_.IsMicrophoneOff();
        ESP_LOGI(TAG, "Microphone %s", off ? "off" : "on");
        Settings("audio", true).SetInt("mic_off", off);
        auto state = GetDeviceState();
        if (off && (state == kDeviceStateConnecting || state == kDeviceStateListening)) {
            if (protocol_) {
                protocol_->CloseAudioChannel();
            }
            SetDeviceState(kDeviceStateIdle);
        }
        Board::GetInstance().GetLed()->OnStateChanged();
        if (GetDeviceState() == kDeviceStateIdle) {  // not over an answer or the radio
            audio_service_.PlaySound(off ? Lang::Sounds::OGG_MIC_OFF : Lang::Sounds::OGG_MIC_ON);
        }
    });
}

void Application::StartListening() { xEventGroupSetBits(event_group_, MAIN_EVENT_START_LISTENING); }

void Application::StopListening() { xEventGroupSetBits(event_group_, MAIN_EVENT_STOP_LISTENING); }

void Application::HandleToggleChatEvent() {
    auto state = GetDeviceState();

    if (state == kDeviceStateNotifying) {
        HoldMusic();
        stop_audio_at_ = 0;
        StopNotification();
        return;
    }

    if (state == kDeviceStateActivating) {
        SetDeviceState(kDeviceStateIdle);
        return;
    } else if (state == kDeviceStateAudioTesting) {
        audio_service_.EnableAudioTesting(false);
        SetDeviceState(kDeviceStateWifiConfiguring);
        return;
    }

    if (!protocol_) {
        ESP_LOGE(TAG, "Protocol not initialized");
        ReportServerFailure();
        retry_version_check_ = true;
        return;
    }

    if (state == kDeviceStateIdle) {
        if (audio_service_.IsMicrophoneOff()) {
            audio_service_.PlaySound(Lang::Sounds::OGG_MIC_OFF);
            return;
        }
        ListeningMode mode = GetDefaultListeningMode();
        if (!protocol_->IsAudioChannelOpened()) {
            SetDeviceState(kDeviceStateConnecting);
            // Schedule to let the state change be processed first (UI update)
            Schedule([this, mode]() { ContinueOpenAudioChannel(mode); });
            return;
        }
        SetListeningMode(mode);
    } else if (state == kDeviceStateSpeaking && !aborted_) {
        if (radio_on_) {
            stop_audio_at_ = 0;
        }
        AbortSpeaking(kAbortReasonNone);
        audio_service_.ResetDecoder();
        silent_seconds_ = 0;  // the server has 3 s to say that it stopped, see CheckServerIsAlive
    } else if (state == kDeviceStateSpeaking || state == kDeviceStateListening ||
               (state == kDeviceStateConnecting && asking_)) {
        asking_ = false;
        protocol_->CloseAudioChannel();
        audio_service_.ResetDecoder();
        SetDeviceState(kDeviceStateIdle);  // a dead channel does not tell that it closed
    }
}

void Application::ContinueOpenAudioChannel(ListeningMode mode) {
    // Check state again in case it was changed during scheduling
    if (GetDeviceState() != kDeviceStateConnecting) {
        return;
    }

    // Switch to performance mode before connecting to reduce latency
    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);

    if (!protocol_->IsAudioChannelOpened()) {
        if (!protocol_->OpenAudioChannel()) {
            ChannelNotOpened();
            return;
        }
        // Pressed again while waiting: it meant "are you there?", not "stop"
        xEventGroupClearBits(event_group_, MAIN_EVENT_TOGGLE_CHAT);
    }

    SetListeningMode(mode);
}

void Application::HandleStartListeningEvent() {
    auto state = GetDeviceState();

    if (state == kDeviceStateNotifying) {
        StopNotification();
        state = kDeviceStateIdle;
    }

    if (state == kDeviceStateActivating) {
        SetDeviceState(kDeviceStateIdle);
        return;
    } else if (state == kDeviceStateWifiConfiguring) {
        audio_service_.EnableAudioTesting(true);
        SetDeviceState(kDeviceStateAudioTesting);
        return;
    }

    if (!protocol_) {
        ESP_LOGE(TAG, "Protocol not initialized");
        return;
    }

    if (state == kDeviceStateIdle) {
        if (!protocol_->IsAudioChannelOpened()) {
            SetDeviceState(kDeviceStateConnecting);
            // Schedule to let the state change be processed first (UI update)
            Schedule([this]() { ContinueOpenAudioChannel(kListeningModeManualStop); });
            return;
        }
        SetListeningMode(kListeningModeManualStop);
    } else if (state == kDeviceStateSpeaking) {
        AbortSpeaking(kAbortReasonNone);
        SetListeningMode(kListeningModeManualStop);
    }
}

void Application::HandleStopListeningEvent() {
    auto state = GetDeviceState();

    if (state == kDeviceStateNotifying) {
        StopNotification();
    } else if (state == kDeviceStateAudioTesting) {
        audio_service_.EnableAudioTesting(false);
        SetDeviceState(kDeviceStateWifiConfiguring);
        return;
    } else if (state == kDeviceStateListening) {
        if (protocol_) {
            protocol_->SendStopListening();
        }
        SetDeviceState(kDeviceStateIdle);
    }
}

// The model hears the word in Nexus' own voice too, and in "Lexus" and "plexus". The text comes about
// half a second before the sound, or more when the network has stopped and the voice is queuing.
void Application::SaysItsName(bool says) {
    if (says) {
        name_until_ = INT64_MAX;
    } else if (name_until_ == INT64_MAX) {
        name_until_ = esp_timer_get_time() + (1500 + audio_service_.QueuedVoiceMs()) * 1000;
    }
}

void Application::HandleWakeWordDetectedEvent() {
    if (alarm_ringing) {
        bool question_next = alarm_asks;
        StopAlarm();  // even if the connection then fails at once
        if (question_next) {
            audio_service_.EnableWakeWordDetection(true);  // it stopped itself
            return;
        }
    }
    if (esp_timer_get_time() >= name_until_) {
        called = true;
    }
    if (!protocol_) {
        if (GetDeviceState() == kDeviceStateNotifying) {  // or the message would be mixed with the music of the phone
            HoldMusic();
            StopNotification();
        }
        ReportServerFailure();
        retry_version_check_ = true;
        // The detection stopped itself
        audio_service_.EnableWakeWordDetection(true);
        return;
    }

    auto state = GetDeviceState();
    if (esp_timer_get_time() < name_until_) {
        ESP_LOGI(TAG, "It was Nexus itself");
        if (state == kDeviceStateSpeaking || state == kDeviceStateNotifying) {
            EnableWakeWordOverItself();
        } else if (state == kDeviceStateIdle) {
            audio_service_.EnableWakeWordDetection(true);
        }
        return;
    }

    auto wake_word = audio_service_.GetLastWakeWord();
    ESP_LOGI(TAG, "Wake word detected: %s (state: %d)", wake_word.c_str(), (int)state);

    if (state == kDeviceStateIdle) {
        BeginWakeWordInvoke(wake_word);
    } else if (state == kDeviceStateNotifying) {
        HoldMusic();
        StopNotification();
        BeginWakeWordInvoke(wake_word);
    } else if (state == kDeviceStateSpeaking || state == kDeviceStateListening) {
        AbortSpeaking(kAbortReasonWakeWordDetected);
        audio_service_.ResetDecoder();  // the rest of the answer
        // Clear send queue to avoid sending residues to server
        while (audio_service_.PopPacketFromSendQueue())
            ;

        if (state == kDeviceStateListening && !pending_listening_start_) {  // just after the answer
            protocol_->SendStartListening(GetDefaultListeningMode());
            follow_up_ms_ = 0;
            listening_since_us_ = esp_timer_get_time();
            StartFollowUpWindow();
            Board::GetInstance().GetLed()->OnActivated();
            audio_service_.PlaySound(Lang::Sounds::OGG_POPUP);
            ConfigureWakeWordForListening();
        } else {
            // Play popup sound and start listening again
            follow_up_ms_ = 0;  // or the 2 s of the answer that is ending would stay, instead of 5
            play_popup_on_listening_ = true;
            SetListeningMode(GetDefaultListeningMode());
        }
    } else if (state == kDeviceStateActivating) {
        // Restart the activation check if the wake word is detected during activation
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::BeginWakeWordInvoke(const std::string& wake_word) {
    // Must run in the main task with the device in idle state
    audio_service_.EncodeWakeWord();

    // Always pass through the connecting state, even if the audio channel is
    // already opened. ContinueWakeWordInvoke() rejects any other state, so
    // skipping this transition would silently drop the wake word invocation.
    if (!SetDeviceState(kDeviceStateConnecting)) {
        // Wake word detection was stopped by the detection itself; restore it
        // so the device does not become unresponsive to wake words.
        audio_service_.EnableWakeWordDetection(true);
        return;
    }

    if (!protocol_->IsAudioChannelOpened()) {
        // Schedule to let the state change be processed first (UI update),
        // then continue with OpenAudioChannel which may block for ~1 second
        Schedule([this, wake_word]() { ContinueWakeWordInvoke(wake_word); });
        return;
    }
    // Channel already opened, continue directly
    ContinueWakeWordInvoke(wake_word);
}

void Application::ContinueWakeWordInvoke(const std::string& wake_word) {
    // Check state again in case it was changed during scheduling
    if (GetDeviceState() != kDeviceStateConnecting) {
        return;
    }

    // Switch to performance mode before connecting to reduce latency
    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);

    if (!protocol_->IsAudioChannelOpened()) {
        if (!protocol_->OpenAudioChannel()) {
            ChannelNotOpened();
            return;
        }
        // K2 pressed while waiting: it meant "are you there?", not "stop"
        xEventGroupClearBits(event_group_, MAIN_EVENT_TOGGLE_CHAT);
    }

    ESP_LOGI(TAG, "Wake word detected: %s", wake_word.c_str());
#if CONFIG_SEND_WAKE_WORD_DATA
    // Encode and send the wake word data to the server
    while (auto packet = audio_service_.PopWakeWordPacket()) {
        protocol_->SendAudio(std::move(packet));
    }
    // Set the chat state to wake word detected
    protocol_->SendWakeWordDetected(wake_word);
    SetListeningMode(GetDefaultListeningMode());
#else
    // Set flag to play popup sound after state changes to listening
    // (PlaySound here would be cleared by ResetDecoder in EnableVoiceProcessing),
    // unless it was played when the connection started
    play_popup_on_listening_ = !audio_service_.IsAudioProcessorRunning();
    SetListeningMode(GetDefaultListeningMode());
#endif
}

void Application::HandleStateChangedEvent() {
    DeviceState new_state = state_machine_.GetState();
    listening_since_us_ = esp_timer_get_time();
    clock_ticks_ = 0;
    silent_seconds_ = 0;
    // Any state change invalidates a pending deferred listening start;
    // the Listening case below re-arms it when needed.
    pending_listening_start_ = false;
    esp_timer_stop(follow_up_timer_);  // returns an error when not running: harmless
    if (new_state != kDeviceStateListening) {
        follow_up_ms_ = 0;
    }
    if (new_state != kDeviceStateSpeaking && new_state != kDeviceStateConnecting) {
        long_follow_up_ = false;
    }
    if (new_state != kDeviceStateSpeaking) {
        radio_on_ = false;
        SaysItsName(false);
    }

    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto led = board.GetLed();
    led->OnStateChanged();

    switch (new_state) {
        case kDeviceStateUnknown:
        case kDeviceStateIdle:
            // Keep a just-raised network error visible. SetDeviceState(idle)
            // queues STATE_CHANGED after Alert(), and the idle handler would
            // otherwise wipe the status, emotion, and chat message.
            if (last_error_message_.empty()) {
                display->SetStatus(Lang::Strings::STANDBY);
                display->ClearChatMessages();  // Clear messages first
                display->SetEmotion(
                    "neutral");  // Then set emotion (wechat mode checks child count)
            }
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(true);
            if (server_failed_.exchange(false) && !asking_) {
                ReportServerFailure();
            }
            PlaySong();
            break;
        case kDeviceStateConnecting:
            display->SetStatus(Lang::Strings::CONNECTING);
            display->SetEmotion("neutral");
            display->SetChatMessage("system", "");
            if (asking_) {
                audio_service_.EnableWakeWordDetection(false);
                break;
            }
            // Connecting takes 2 s or more: beep and listen from now, the words wait in the queue
            while (audio_service_.PopPacketFromSendQueue())
                ;
            audio_service_.EnableWakeWordDetection(false);  // after K2 it is still on
            audio_service_.EnableVoiceProcessing(true);
            audio_service_.PlaySound(Lang::Sounds::OGG_POPUP);
            break;
        case kDeviceStateListening:
            display->SetStatus(Lang::Strings::LISTENING);
            display->SetEmotion("neutral");
            // Make sure the audio processor is running
            if (play_popup_on_listening_ || !audio_service_.IsAudioProcessorRunning()) {
                // For auto mode, wait for the playback queue to drain before enabling
                // voice processing. This prevents audio truncation when STOP arrives
                // late due to network jitter. Instead of blocking the main loop here,
                // defer the start until MAIN_EVENT_PLAYBACK_DRAINED arrives.
                if (listening_mode_ == kListeningModeAutoStop && !audio_service_.IsPlaybackIdle()) {
                    pending_listening_start_ = true;
                } else {
                    StartListeningAudio();
                }
            } else {
                // The microphone has been on since the connection started
                protocol_->SendStartListening(listening_mode_);
                xEventGroupSetBits(event_group_, MAIN_EVENT_SEND_AUDIO);
                ConfigureWakeWordForListening();
                StartFollowUpWindow();
            }
            break;
        case kDeviceStateSpeaking:
            display->SetStatus(Lang::Strings::SPEAKING);

            if (listening_mode_ != kListeningModeRealtime) {
                audio_service_.EnableVoiceProcessing(false);
                EnableWakeWordOverItself();
            }
            audio_service_.ResetDecoder();
            break;
        case kDeviceStateNotifying:
            display->SetStatus(Lang::Strings::SPEAKING);
            audio_service_.EnableVoiceProcessing(false);
            EnableWakeWordOverItself();
            break;
        case kDeviceStateWifiConfiguring:
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(false);
            break;
        default:
            // Do nothing
            break;
    }
}

void Application::ShowStartupWakeWordHint() {
    // A coalesced activation/state event can queue another idle UI cleanup.
    // Wait for it before adding the hint, or ClearChatMessages() would erase it.
    if (!pending_startup_wake_word_hint_ ||
        (xEventGroupGetBits(event_group_) & MAIN_EVENT_STATE_CHANGED)) {
        return;
    }
    pending_startup_wake_word_hint_ = false;
    const auto state = GetDeviceState();
    const bool wake_word_running = audio_service_.IsWakeWordRunning();
    if (state != kDeviceStateIdle || !last_error_message_.empty() || !wake_word_running) {
        ESP_LOGI(TAG, "Startup wake word hint skipped (state=%d, wake word running=%d, error=%d)",
                 static_cast<int>(state), wake_word_running, !last_error_message_.empty());
        return;
    }

    std::string words;
    // The configured phrase belongs to a specific model. A replacement assets
    // package can load a different one, and the hint must not advertise a
    // phrase the device no longer answers to.
    const bool display_name_matches_model =
        CONFIG_WAKE_WORD_MODEL_ID[0] == '\0' ||
        audio_service_.GetWakeWordModelName() == CONFIG_WAKE_WORD_MODEL_ID;
    if (CONFIG_WAKE_WORD_DISPLAY_NAME[0] != '\0' && display_name_matches_model) {
        // A human-readable phrase configured at build time. The words parsed
        // from the model metadata are internal identifiers for recent models.
        words = CONFIG_WAKE_WORD_DISPLAY_NAME;
    } else {
        const auto wake_words = audio_service_.GetWakeWords();
        for (auto it = wake_words.begin(); it != wake_words.end(); ++it) {
            if (it->empty() || std::find(wake_words.begin(), it, *it) != it) {
                continue;
            }
            if (!words.empty()) {
                words += " / ";
            }
            words += *it;
        }
    }
    if (words.empty()) {
        ESP_LOGW(TAG, "Startup wake word hint skipped: no available wake words");
        return;
    }
    std::string message = Lang::Strings::WAKE_WORD_HINT;
    const auto placeholder = message.find("%s");
    if (placeholder == std::string::npos) {
        ESP_LOGE(TAG, "Startup wake word hint skipped: invalid message template");
        return;
    }
    message.replace(placeholder, 2, words);
    if (startup_wake_word_hint_timer_ == nullptr) {
        esp_timer_create_args_t timer_args = {
            .callback =
                [](void* arg) {
                    auto app = static_cast<Application*>(arg);
                    xEventGroupSetBits(app->event_group_, MAIN_EVENT_STARTUP_HINT_TIMEOUT);
                },
            .arg = this,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "startup_hint",
            .skip_unhandled_events = false,
        };
        ESP_ERROR_CHECK(esp_timer_create(&timer_args, &startup_wake_word_hint_timer_));
    }
    ESP_LOGI(TAG, "Startup wake word hint: %s", message.c_str());
    Board::GetInstance().GetDisplay()->SetChatMessage("assistant", message.c_str());
    startup_wake_word_hint_message_ = std::move(message);
    ESP_ERROR_CHECK(esp_timer_start_once(startup_wake_word_hint_timer_, 5000 * 1000));
}

void Application::HideStartupWakeWordHint() {
    if (startup_wake_word_hint_message_.empty()) {
        return;
    }
    // A conversation or alert may have replaced the hint while its timer was running.
    Board::GetInstance().GetDisplay()->RemoveChatMessage("assistant",
                                                         startup_wake_word_hint_message_.c_str());
    startup_wake_word_hint_message_.clear();
}

void Application::StartListeningAudio() {
    // Runs in the main loop, either directly from HandleStateChangedEvent or
    // deferred via MAIN_EVENT_PLAYBACK_DRAINED once the playback queue drains.
    if (GetDeviceState() != kDeviceStateListening) {
        return;
    }

    // Send the start listening command
    protocol_->SendStartListening(listening_mode_);
    audio_service_.EnableVoiceProcessing(true);
    StartFollowUpWindow();

    ConfigureWakeWordForListening();

    // Play popup sound after ResetDecoder (in EnableVoiceProcessing) has been called
    if (play_popup_on_listening_) {
        play_popup_on_listening_ = false;
        Board::GetInstance().GetLed()->OnActivated();
        audio_service_.PlaySound(Lang::Sounds::OGG_POPUP);
    }
}

void Application::StartFollowUpWindow() {
    // Counted from when the board really listens, after its own voice has finished playing.
    // After the wake word or K2 too: 5 s to start talking, or the board waited for ever.
    if (follow_up_ms_ == 0 && listening_mode_ != kListeningModeManualStop) {
        follow_up_ms_ = 5000;
    }
    if (follow_up_ms_ > 0) {
        esp_timer_stop(follow_up_timer_);
        // Someone may be talking already: the microphone is on while the board connects
        int wait_ms = audio_service_.IsVoiceDetected() ? 15000 : follow_up_ms_;
        esp_timer_start_once(follow_up_timer_, wait_ms * 1000);
    }
}

// Only with the trained model: the general one heard "Nexus" in the board's own voice all the time
void Application::EnableWakeWordOverItself() {
    audio_service_.EnableWakeWordDetection(interrupt && audio_service_.HasTrainedWakeWord());
}

// The server has heard the user: the window to talk is over, CheckServerIsAlive watches from here
void Application::ReplyIsComing() {
    if (GetDeviceState() != kDeviceStateListening || pending_listening_start_) {
        return;  // it is about a question that K2 or the wake word has cancelled
    }
    follow_up_ms_ = 0;
    esp_timer_stop(follow_up_timer_);
    SetThinking(true);
}

void Application::NoReplyIsComing() {
    if (GetDeviceState() == kDeviceStateListening && thinking_) {
        SetThinking(false);
        StartFollowUpWindow();  // it is still listening
    }
}

void Application::ConfigureWakeWordForListening() {
#ifdef CONFIG_WAKE_WORD_DETECTION_IN_LISTENING
    // Enable wake word detection in listening mode (configured via Kconfig)
    audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
#else
    // Disable wake word detection in listening mode
    audio_service_.EnableWakeWordDetection(false);
#endif
}

void Application::StartNotification(std::string audio_url, std::vector<NotifySubtitle> subtitles,
                                    size_t song_start) {
    if (GetDeviceState() != kDeviceStateIdle || notify_player_.IsBusy()) {
        ESP_LOGW(TAG, "Ignoring notify message while device is busy");
        return;
    }

    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    audio_service_.EnableVoiceProcessing(false);
    audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
    audio_service_.ReleaseWakeWordResources();
    while (audio_service_.PopPacketFromSendQueue()) {
        // Discard microphone audio left over from a previous conversation.
    }

    if (!SetDeviceState(kDeviceStateNotifying)) {
        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        return;
    }
    song_playing_ = audio_url[0] == '/';
    sleep_sound_ = audio_url.starts_with(kSleepSoundPath);

    audio_service_.ResetDecoder();
    uint32_t playback_id = ++notification_playback_id_;
    if (playback_id == 0) {
        playback_id = ++notification_playback_id_;
    }
    if (!song_playing_) {  // no beep before each song
        audio_service_.PlaySound(Lang::Sounds::OGG_POPUP);
    }

    bool started = notify_player_.Start(
        std::move(audio_url), std::move(subtitles), playback_id,
        [this](uint32_t id, const std::string& text) {
            Schedule([this, id, text]() {
                if (GetDeviceState() == kDeviceStateNotifying && notification_playback_id_ == id) {
                    Board::GetInstance().GetDisplay()->SetChatMessage("assistant", text.c_str());
                }
            });
        },
        [this](uint32_t id, bool success) {
            Schedule([this, id, success]() { HandleNotificationFinished(id, success); });
        },
        song_start);

    if (!started) {
        ESP_LOGE(TAG, "Failed to start notification playback");
        HandleNotificationFinished(playback_id, false);
    }
}

void Application::PlayMusic(std::string songs, const Playlist::Mode& mode) {
    if (!songs.starts_with(kAirPlayPath)) {
        AirPlay::Stop();
    }
    {
        std::lock_guard<std::mutex> lock(music_mutex_);
        music_.Set(std::move(songs), mode);
        new_song_ = true;
        music_paused_ = false;
    }
    Schedule([this]() {
        EndSongOrRadio();
        PlaySong();
    });
}

void Application::SetMusicMode(const Playlist::Mode& mode) {
    std::lock_guard<std::mutex> lock(music_mutex_);
    music_.SetMode(mode);
}

bool Application::StepMusic(MusicStep step) {
    if (step == MusicStep::kPause) {
        AirPlay::Stop();
    }
    {
        std::unique_lock<std::mutex> lock(music_mutex_);
        // The phone has the songs; the list is empty if they were stopped there, or for good here
        if (step != MusicStep::kPause && (music_.empty() || music_.Current() == kAirPlayPath)) {
            lock.unlock();  // it may take 2 s
            const bool sent = AirPlay::Send(step == MusicStep::kNext       ? "nextitem"
                                            : step == MusicStep::kPrevious ? "previtem"
                                                                           : "play");
            lock.lock();
            // To resume, the board has to listen again too. Not to a phone that still has to come back
            if (!sent || step != MusicStep::kResume || music_.empty() || !AirPlay::Connected()) {
                return sent;
            }
        }
        if (music_.empty() || (step == MusicStep::kNext && !music_.Next())) {
            return false;
        }
        if (step == MusicStep::kPrevious) {
            music_.Previous();
        }
        if (step == MusicStep::kResume && !music_paused_) {
            return true;
        }
        new_song_ = new_song_ || step == MusicStep::kNext || step == MusicStep::kPrevious;
        music_paused_ = step == MusicStep::kPause;
    }
    Schedule([this]() {
        EndSongOrRadio();
        PlaySong();
    });
    return true;
}

void Application::StopMusic() {
    stop_audio_at_ = 0;
    AirPlay::Stop();  // also when its music has not started here yet
    {
        std::lock_guard<std::mutex> lock(music_mutex_);
        music_.Clear();
    }
    Schedule([this]() { EndSongOrRadio(); });
}

void Application::StopAudioIn(int minutes) {
    stop_audio_at_ = minutes == 0 ? 0 : esp_timer_get_time() + minutes * 60 * 1000000LL;
}

Application::MusicState Application::GetMusicState() {
    int64_t left = stop_audio_at_ == 0 ? 0 : std::max<int64_t>(stop_audio_at_ - esp_timer_get_time(), 1);
    std::lock_guard<std::mutex> lock(music_mutex_);
    bool any = !music_.empty();
    return {.playing = any && !music_paused_,
            .paused = any && music_paused_,
            .shuffle = music_.shuffle(),
            .repeat = music_.repeat(),
            .song = music_.Current(),
            .index = any ? (int)music_.position() + 1 : 0,
            .count = (int)music_.size(),
            .stop_in_min = (int)((left + 59999999) / 60000000)};
}

bool Application::MusicIsWaiting() {
    std::lock_guard<std::mutex> lock(music_mutex_);
    return !music_.empty() && !music_paused_;
}

// Something else needs the speaker: the song keeps its place in the list, until the user resumes it
void Application::HoldMusic() {
    AirPlay::Stop();
    std::lock_guard<std::mutex> lock(music_mutex_);
    music_paused_ = true;
}

// Not an answer: that one is spoken to the end
void Application::EndSongOrRadio() {
    if (song_playing_) {
        StopNotification();
    } else if (radio_on_ && GetDeviceState() == kDeviceStateSpeaking) {
        EndAnswer();
    }
}

void Application::EndAnswer() {
    AbortSpeaking(kAbortReasonNone);
    audio_service_.ResetDecoder();
    SetDeviceState(kDeviceStateIdle);
}

void Application::MakeRoomForAlarm() {
    Schedule([this]() {
        HoldMusic();
        auto state = GetDeviceState();
        if (state == kDeviceStateNotifying) {
            StopNotification();
        } else if (state == kDeviceStateSpeaking) {
            EndAnswer();
        } else if (state == kDeviceStateConnecting || state == kDeviceStateListening) {
            // It would listen to the alarm, and an answer on its way would end the ring
            if (protocol_) {
                protocol_->CloseAudioChannel();
            }
            SetDeviceState(kDeviceStateIdle);
        }
    });
}

void Application::PlaySong() {
    // Not before the last words of the answer have been heard
    if (!MusicIsWaiting() || GetDeviceState() != kDeviceStateIdle || alarm_ringing ||
        !audio_service_.IsPlaybackIdle()) {
        return;
    }
    // The song before this one, stopped a moment ago, may still be closing its file
    for (int i = 0; i < 20 && notify_player_.IsBusy(); i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (notify_player_.IsBusy()) {
        return;  // it is tried again every second
    }
    std::string song;
    size_t start;
    {
        std::lock_guard<std::mutex> lock(music_mutex_);
        song = music_.Current();
        start = new_song_ ? 0 : song_start_;
        new_song_ = false;
    }
    if (!song.empty()) {
        StartNotification(std::move(song), {}, start);
    }
}

void Application::StopNotification() {
    if (song_playing_) {
        song_start_ = notify_player_.song_position();  // an alarm may play another one meanwhile
    }
    song_playing_ = false;
    sleep_sound_ = false;
    notify_player_.Stop();
    audio_service_.ResetDecoder();
    auto& board = Board::GetInstance();
    board.GetDisplay()->SetChatMessage("assistant", "");
    // Or the next answer, on the channel that is still open, would arrive up to 1 s late
    if (!protocol_ || !protocol_->IsAudioChannelOpened()) {
        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
    }
    if (GetDeviceState() == kDeviceStateNotifying) {
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::HandleNotificationFinished(uint32_t playback_id, bool success) {
    if (GetDeviceState() != kDeviceStateNotifying || notification_playback_id_ != playback_id) {
        return;
    }
    ESP_LOGI(TAG, "Notification playback %lu %s", static_cast<unsigned long>(playback_id),
             success ? "completed" : "failed");
    const bool song = song_playing_, sleep_sound = sleep_sound_;
    StopNotification();
    std::lock_guard<std::mutex> lock(music_mutex_);
    if (song && !new_song_) {  // or the user has just chosen another one
        if (sleep_sound || !music_.SongEnded(success)) {  // who sleeps wants no other after it
            music_.Clear();
        }
        new_song_ = true;
    }
}

void Application::Schedule(std::function<void()>&& callback) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        main_tasks_.push_back(std::move(callback));
    }
    xEventGroupSetBits(event_group_, MAIN_EVENT_SCHEDULE);
}

void Application::AbortSpeaking(AbortReason reason) {
    ESP_LOGI(TAG, "Abort speaking");
    aborted_ = true;
    SetThinking(false);
    if (protocol_) {
        protocol_->SendAbortSpeaking(reason);
    }
}

void Application::SetListeningMode(ListeningMode mode) {
    listening_mode_ = mode;
    SetDeviceState(kDeviceStateListening);
}

ListeningMode Application::GetDefaultListeningMode() const {
    return aec_mode_ == kAecOff ? kListeningModeAutoStop : kListeningModeRealtime;
}

void Application::Reboot() {
    ESP_LOGI(TAG, "Rebooting...");
    Ota::MarkCurrentVersionValid();  // who asks for it can use this version: no way back
    if (GetDeviceState() == kDeviceStateNotifying) {
        StopNotification();
    }
    // Disconnect the audio channel
    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        protocol_->CloseAudioChannel();
    }
    protocol_.reset();
    audio_service_.Stop();

    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
}

bool Application::UpgradeFirmware(const std::string& url, const std::string& version) {
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();

    std::string upgrade_url = url;
    std::string version_info = version.empty() ? "(Manual upgrade)" : version;

    if (GetDeviceState() == kDeviceStateNotifying) {
        StopNotification();
    }

    // Close audio channel if it's open
    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        ESP_LOGI(TAG, "Closing audio channel before firmware upgrade");
        protocol_->CloseAudioChannel();
    }
    ESP_LOGI(TAG, "Starting firmware upgrade from URL: %s", upgrade_url.c_str());

    // Nexus updates itself unasked, maybe next to someone: announce it at half volume
    auto codec = board.GetAudioCodec();
    int volume = codec->output_volume();
    codec->SaveOutputVolume(false);
    codec->SetOutputVolume(volume / 2);
    Alert(Lang::Strings::OTA_UPGRADE, Lang::Strings::UPGRADING, "download",
          Lang::Sounds::OGG_UPGRADE);
    SetDeviceState(kDeviceStateUpgrading);  // from here no alarm starts
    vTaskDelay(pdMS_TO_TICKS(3000));
    codec->SaveOutputVolume(true);
    codec->SetOutputVolume(volume);

    std::string message = std::string(Lang::Strings::NEW_VERSION) + version_info;
    display->SetChatMessage("system", message.c_str());

    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    audio_service_.Stop();
    vTaskDelay(pdMS_TO_TICKS(1000));

    bool upgrade_success = Ota::Upgrade(upgrade_url, [this, display](int progress, size_t speed) {
        char buffer[32];
        snprintf(buffer, sizeof(buffer), "%d%% %uKB/s", progress, speed / 1024);
        Schedule([display, message = std::string(buffer)]() {
            display->SetChatMessage("system", message.c_str());
        });
    });

    if (!upgrade_success) {
        // Upgrade failed, restart audio service and continue running
        ESP_LOGE(TAG,
                 "Firmware upgrade failed, restarting audio service and continuing operation...");
        audio_service_.Start();                              // Restart audio service
        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);  // Restore power save level
        Alert(Lang::Strings::ERROR, Lang::Strings::UPGRADE_FAILED, "cancel",
              Lang::Sounds::OGG_EXCLAMATION);
        vTaskDelay(pdMS_TO_TICKS(3000));
        return false;
    } else {
        // Upgrade success, reboot immediately
        ESP_LOGI(TAG, "Firmware upgrade successful, rebooting...");
        display->SetChatMessage("system", "Upgrade successful, rebooting...");
        vTaskDelay(pdMS_TO_TICKS(1000));  // Brief pause to show message
        Reboot();
        return true;
    }
}

void Application::WakeWordInvoke(const std::string& wake_word) {
    if (!protocol_) {
        return;
    }

    auto state = GetDeviceState();

    if (state == kDeviceStateIdle) {
        // May be called from outside the main task (e.g. board button
        // callbacks), so schedule the invocation instead of running it here
        Schedule([this, wake_word]() {
            if (GetDeviceState() == kDeviceStateIdle) {
                BeginWakeWordInvoke(wake_word);
            }
        });
    } else if (state == kDeviceStateNotifying) {
        Schedule([this, wake_word]() {
            if (GetDeviceState() == kDeviceStateNotifying) {
                StopNotification();
                BeginWakeWordInvoke(wake_word);
            }
        });
    } else if (state == kDeviceStateSpeaking) {
        Schedule([this]() { AbortSpeaking(kAbortReasonNone); });
    } else if (state == kDeviceStateListening) {
        Schedule([this]() {
            if (protocol_) {
                protocol_->CloseAudioChannel();
            }
        });
    }
}

bool Application::CanEnterSleepMode() {
    if (GetDeviceState() != kDeviceStateIdle) {
        return false;
    }

    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        return false;
    }

    if (!audio_service_.IsIdle()) {
        return false;
    }

    // Now it is safe to enter sleep mode
    return true;
}

void Application::RegisterMcpBroadcastCallback(std::function<void(const std::string&)> callback) {
    mcp_broadcast_callback_ = std::move(callback);
}

void Application::SendMcpMessage(const std::string& payload) {
    // Always schedule to run in main task for thread safety
    Schedule([this, payload]() {
        if (protocol_) {
            protocol_->SendMcpMessage(payload);
        }
        if (mcp_broadcast_callback_) {
            mcp_broadcast_callback_(payload);
        }
    });
}

void Application::SetAecMode(AecMode mode) {
    aec_mode_ = mode;
    Schedule([this]() {
        auto& board = Board::GetInstance();
        auto display = board.GetDisplay();
        switch (aec_mode_) {
            case kAecOff:
                audio_service_.EnableDeviceAec(false);
                display->ShowNotification(Lang::Strings::RTC_MODE_OFF);
                break;
            case kAecOnServerSide:
                audio_service_.EnableDeviceAec(false);
                display->ShowNotification(Lang::Strings::RTC_MODE_ON);
                break;
            case kAecOnDeviceSide:
                audio_service_.EnableDeviceAec(true);
                display->ShowNotification(Lang::Strings::RTC_MODE_ON);
                break;
        }

        // If the AEC mode is changed, close the audio channel
        if (protocol_ && protocol_->IsAudioChannelOpened()) {
            protocol_->CloseAudioChannel();
        }
    });
}

void Application::PlaySound(const std::string_view& sound) { audio_service_.PlaySound(sound); }

void Application::PlaySoundAside(const std::string_view& sound) {
    xTaskCreate(
        [](void* arg) {
            auto sound = static_cast<const std::string_view*>(arg);
            GetInstance().PlaySound(*sound);
            vTaskDelete(nullptr);
        },
        "sound", 4096, const_cast<std::string_view*>(&sound), 3, nullptr);
}

void Application::StopAlarm() {
    alarm_ringing = false;
    if (alarm_song_.exchange(false)) {
        notify_player_.Stop();
    }
    audio_service_.ResetDecoder();
}

bool Application::PlayAlarmSong(const std::string& path) {
    for (int i = 0; i < 50 && notify_player_.IsBusy(); i++) {
        vTaskDelay(pdMS_TO_TICKS(20));  // the song before this one may still be closing its file
    }
    return InMainTask([this, path]() {
        const auto state = GetDeviceState();  // without a router it does not become idle for days
        alarm_song_ = alarm_ringing && (state == kDeviceStateIdle || state == kDeviceStateStarting ||
                                        state == kDeviceStateWifiConfiguring) &&
                      notify_player_.Start(path, {}, ++notification_playback_id_, nullptr, nullptr);
        return alarm_song_ ? AskResult::kAsked : AskResult::kBusy;
    }) == AskResult::kAsked;
}

// Three red flashes and a voice: without them a lost call looks like a board that did not hear
void Application::ReportServerFailure() {
    ESP_LOGW(TAG, "No server: telling the user");
    Board::GetInstance().GetLed()->BlinkError();
    PlaySoundAside(Lang::Sounds::OGG_OFFLINE);
}

Application::AskResult Application::InMainTask(std::function<AskResult()> step) {
    auto result = std::make_shared<std::promise<AskResult>>();
    Schedule([step = std::move(step), result]() { result->set_value(step()); });
    return result->get_future().get();
}

bool Application::InConversation() const {
    auto state = GetDeviceState();
    return state == kDeviceStateConnecting || state == kDeviceStateListening ||
           (state == kDeviceStateSpeaking && !radio_on_);
}

Application::AskResult Application::OpenChannelToAsk(const cJSON* event) {
    return InMainTask([this, event]() {
        if (GetDeviceState() != kDeviceStateConnecting) {  // K2, or the network has gone
            return asking_.exchange(false) ? AskResult::kNoServer : AskResult::kBusy;
        }
        Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
        if (!protocol_->IsAudioChannelOpened() && !protocol_->OpenAudioChannel()) {
            asking_ = false;
            ChannelNotOpened();
            server_failed_ = false;  // the caller has something better to say
            return AskResult::kNoServer;
        }
        protocol_->SendNexusEvent(event);
        return AskResult::kAsked;
    });
}

Application::AskResult Application::Ask(const std::string_view& question, const cJSON* event) {
    auto result = InMainTask([this]() {
        if (InConversation() || GetDeviceState() == kDeviceStateSpeaking ||
            GetDeviceState() == kDeviceStateNotifying) {
            return AskResult::kBusy;  // the user is already doing something else
        }
        if (GetDeviceState() != kDeviceStateIdle || !protocol_) {
            return AskResult::kNoServer;
        }
        asking_ = true;
        SetDeviceState(kDeviceStateConnecting);
        return AskResult::kAsked;
    });
    if (result != AskResult::kAsked) {
        return result;
    }
    result = OpenChannelToAsk(event);
    if (result == AskResult::kAsked) {
        PlaySound(question);
        InMainTask([this]() {
            asking_ = false;
            if (GetDeviceState() == kDeviceStateConnecting) {  // or K2 has ended it
                play_popup_on_listening_ = false;
                follow_up_ms_ = 8000;  // more than usual, for who has just woken up
                SetListeningMode(GetDefaultListeningMode());  // it waits for the end of the question
            }
            return AskResult::kAsked;
        });
    }
    return result;
}

Application::AskResult Application::LetServerSpeak(const std::string_view& chime, const cJSON* event) {
    auto result = InMainTask([this]() {
        if (InConversation() || alarm_ringing) {
            return AskResult::kBusy;
        }
        HoldMusic();  // also a song that is about to start
        if (GetDeviceState() == kDeviceStateNotifying) {
            StopNotification();
        } else if (GetDeviceState() == kDeviceStateSpeaking) {
            EndAnswer();  // the radio
        }
        if (GetDeviceState() != kDeviceStateIdle || !protocol_) {
            return AskResult::kNoServer;
        }
        voice_began_ = false;
        aborted_ = false;
        asking_ = true;
        SetDeviceState(kDeviceStateConnecting);
        return AskResult::kAsked;
    });
    if (result != AskResult::kAsked) {
        return result;
    }
    if (!chime.empty()) {
        PlaySound(chime);
        for (int i = 0; i < 30 && !audio_service_.IsPlaybackIdle(); i++) {
            vTaskDelay(pdMS_TO_TICKS(100));  // the server's "start" would cut it
        }
    }
    result = OpenChannelToAsk(event);
    if (result != AskResult::kAsked) {
        return result;
    }
    InMainTask([this]() {
        listening_mode_ = GetDefaultListeningMode();
        play_popup_on_listening_ = false;
        long_follow_up_ = true;
        return AskResult::kAsked;
    });
    // An old server does not know the event. A new one says "start" at once and takes up to 15 s to make the
    // voice: only the sound counts, because without it the user has been told nothing
    for (int i = 0; i < 350 && !voice_began_ && !aborted_; i++) {
        const auto state = GetDeviceState();
        if (state != kDeviceStateSpeaking && (state != kDeviceStateConnecting || i >= 150)) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    return InMainTask([this]() {
        const bool put_off = !asking_.exchange(false) || aborted_;  // K2, or "Nexus": now it listens to the user
        server_failed_ = false;  // the caller has something better to say
        if (voice_began_) {
            return AskResult::kAsked;
        }
        if (put_off) {
            return AskResult::kBusy;
        }
        if (GetDeviceState() != kDeviceStateIdle) {
            ESP_LOGW(TAG, "The server did not speak");
            protocol_->CloseAudioChannel();
            SetDeviceState(kDeviceStateIdle);
        }
        return AskResult::kNoServer;
    });
}

void Application::ChannelNotOpened() {
    // K2 pressed while waiting would start the whole wait again
    xEventGroupClearBits(event_group_, MAIN_EVENT_TOGGLE_CHAT);
    protocol_->CloseAudioChannel();
    Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
    server_failed_ = true;
    SetDeviceState(kDeviceStateIdle);  // not every failure path reports a network error
}

// Every second: a server that died without closing the channel left the board waiting for ever
void Application::CheckServerIsAlive() {
    auto state = GetDeviceState();
    bool answer_due = state == kDeviceStateSpeaking ||
                      (state == kDeviceStateListening && follow_up_ms_ == 0 &&
                       listening_mode_ != kListeningModeManualStop && !pending_listening_start_);
    if (!answer_due || !audio_service_.IsPlaybackIdle()) {
        silent_seconds_ = 0;
        return;
    }
    bool stopped = state == kDeviceStateSpeaking && aborted_;
    if (++silent_seconds_ < (stopped ? 3 : 30)) {
        return;
    }
    ESP_LOGW(TAG, "The server went silent: back to idle");
    server_failed_ = !stopped;
    protocol_->CloseAudioChannel();
    SetDeviceState(kDeviceStateIdle);
}

void Application::ResetProtocol() {
    Schedule([this]() {
        if (GetDeviceState() == kDeviceStateNotifying) {
            StopNotification();
        }
        // Close audio channel if opened
        if (protocol_ && protocol_->IsAudioChannelOpened()) {
            protocol_->CloseAudioChannel();
        }
        // Reset protocol
        protocol_.reset();
    });
}

void Application::CheckServerWhileIdle() {
    if (GetDeviceState() != kDeviceStateIdle && GetDeviceState() != kDeviceStateNotifying) {
        return;  // a conversation already sends traffic; before activation there is no network
    }
    if (!protocol_) {
        return;  // the first check is still trying by itself
    }
    Ota ota;  // ota_ only lives during activation
    auto check = ota.CheckVersion();
    if (!check) {
        ESP_LOGW(TAG, "Server check failed: %s", check.error().ToString().c_str());
    } else {
        ESP_LOGI(TAG, "Server check OK");
    }
    bool moved = false;
    // Before an update, which could fail here for ever. Not with a channel open: a conversation has one server
    if (CanEnterSleepMode() && ota.NewServerAnswers()) {
        moved = InMainTask([this, &ota]() {
            if (!CanEnterSleepMode()) {
                return AskResult::kBusy;  // again at the next check
            }
            ota.MoveToNewServer();
            return AskResult::kAsked;
        }) == AskResult::kAsked;
    }
    if (!check && !moved) {
        return;
    }
    if (GetDeviceState() != kDeviceStateIdle || alarm_ringing) {
        return;  // someone started talking or an alarm is ringing: try again next time
    }
    if (ota.HasNewVersion()) {
        if (!UpgradeFirmware(ota.GetFirmwareUrl(), ota.GetFirmwareVersion())) {
            SetDeviceState(kDeviceStateIdle);  // or the board stays deaf until it is unplugged
        }
    } else if (ota.NeedsRestart()) {
        Reboot();
    }
}
