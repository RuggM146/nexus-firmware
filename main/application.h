#ifndef _APPLICATION_H_
#define _APPLICATION_H_

#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/task.h>
#include <esp_timer.h>

#include <string>
#include <mutex>
#include <deque>
#include <memory>
#include <functional>
#include <cstdint>
#include <vector>

#include "protocol.h"
#include "ota.h"
#include "audio_service.h"
#include "device_state.h"
#include "device_state_machine.h"
#include "notify/notify_player.h"
#include "notify/playlist.h"

// Main event bits
#define MAIN_EVENT_SCHEDULE             (1 << 0)
#define MAIN_EVENT_SEND_AUDIO           (1 << 1)
#define MAIN_EVENT_WAKE_WORD_DETECTED   (1 << 2)
#define MAIN_EVENT_VAD_CHANGE           (1 << 3)
#define MAIN_EVENT_ERROR                (1 << 4)
#define MAIN_EVENT_ACTIVATION_DONE      (1 << 5)
#define MAIN_EVENT_CLOCK_TICK           (1 << 6)
#define MAIN_EVENT_NETWORK_CONNECTED    (1 << 7)
#define MAIN_EVENT_NETWORK_DISCONNECTED (1 << 8)
#define MAIN_EVENT_TOGGLE_CHAT          (1 << 9)
#define MAIN_EVENT_START_LISTENING      (1 << 10)
#define MAIN_EVENT_STOP_LISTENING       (1 << 11)
#define MAIN_EVENT_STATE_CHANGED        (1 << 12)
#define MAIN_EVENT_PLAYBACK_DRAINED     (1 << 13)
#define MAIN_EVENT_STARTUP_HINT_TIMEOUT (1 << 14)
#define MAIN_EVENT_PROTOCOL_PENDING (1 << 15)

enum AecMode {
    kAecOff,
    kAecOnDeviceSide,
    kAecOnServerSide,
};

class Application {
public:
    static Application& GetInstance() {
        static Application instance;
        return instance;
    }
    // Delete copy constructor and assignment operator
    Application(const Application&) = delete;
    Application& operator=(const Application&) = delete;

    /**
     * Initialize the application
     * This sets up display, audio, network callbacks, etc.
     * Network connection starts asynchronously.
     */
    void Initialize();

    /**
     * Run the main event loop
     * This function runs in the main task and never returns.
     * It handles all events including network, state changes, and user interactions.
     */
    void Run();

    DeviceState GetDeviceState() const { return state_machine_.GetState(); }
    bool IsVoiceDetected() const { return audio_service_.IsVoiceDetected(); }
    // The user has finished talking and the answer has not begun
    bool IsThinking() const { return thinking_; }
    // The two colours of the character, {"color":[r,g,b],"speak_color":[r,g,b]}; anything else is ignored
    void SetCharacterColors(const cJSON* json);
    
    /**
     * Request state transition
     * Returns true if transition was successful
     */
    bool SetDeviceState(DeviceState state);

    /**
     * Schedule a callback to be executed in the main task
     */
    void Schedule(std::function<void()>&& callback);
    void NotifyProtocolPending() { xEventGroupSetBits(event_group_, MAIN_EVENT_PROTOCOL_PENDING); }

    /**
     * Alert with status, message, emotion and optional sound
     */
    void Alert(const char* status, const char* message, const char* emotion = "", const std::string_view& sound = "");
    void DismissAlert();

    void AbortSpeaking(AbortReason reason);

    /**
     * Toggle chat state (event-based, thread-safe)
     * Sends MAIN_EVENT_TOGGLE_CHAT to be handled in Run()
     */
    void ToggleChatState();

    // The microphone key: off, Nexus hears nothing until it is pressed again, even after a restart
    void ToggleMicrophone();

    /**
     * Start listening (event-based, thread-safe)
     * Sends MAIN_EVENT_START_LISTENING to be handled in Run()
     */
    void StartListening();

    /**
     * Stop listening (event-based, thread-safe)
     * Sends MAIN_EVENT_STOP_LISTENING to be handled in Run()
     */
    void StopListening();

    void Reboot();
    void WakeWordInvoke(const std::string& wake_word);
    bool UpgradeFirmware(const std::string& url, const std::string& version = "");
    // Nexus: periodic version check while idle (keeps Render awake, brings updates and settings)
    void CheckServerWhileIdle();
    bool CanEnterSleepMode();
    void SendMcpMessage(const std::string& payload);
    void RegisterMcpBroadcastCallback(std::function<void(const std::string&)> callback);
    void SetAecMode(AecMode mode);
    AecMode GetAecMode() const { return aec_mode_; }
    void PlaySound(const std::string_view& sound);
    // The same without waiting: PlaySound blocks its caller until the last second of the sound.
    // Only for Lang::Sounds: the view must outlive the call.
    void PlaySoundAside(const std::string_view& sound);

    // ---- The songs of the memory card, from any task. They start as soon as the board is idle: an
    // answer is spoken to the end first.
    // `songs`: their paths, each with a '\n' after it
    void PlayMusic(std::string songs, const Playlist::Mode& mode);
    void SetMusicMode(const Playlist::Mode& mode);
    enum class MusicStep { kNext, kPrevious, kPause, kResume };
    // false = no music, or no song after this one
    bool StepMusic(MusicStep step);
    // The radio too. The user's wish: it also cancels StopAudioIn
    void StopMusic();
    // Switches off the songs and the radio after these minutes, 0 = never
    void StopAudioIn(int minutes);
    struct MusicState {
        bool playing, paused, shuffle;
        Playlist::Repeat repeat;
        std::string song;  // its path
        int index, count;  // from 1
        int stop_in_min;
    };
    MusicState GetMusicState();

    // Ends the music, the answer or the conversation: sounds are not mixed
    void MakeRoomForAlarm();
    // A song of the memory card as the sound of the alarm that is ringing, also without the network.
    // Never from the main task.
    bool PlayAlarmSong(const std::string& path);
    bool AlarmSongPlays() const { return alarm_song_ && notify_player_.IsActive(); }
    // K2, the wake word or the panel: silence at once
    void StopAlarm();
    // While it rings: no update or restart, and a lower bar for the wake word. Cleared to silence it.
    static inline std::atomic<bool> alarm_ringing = false;
    // After this alarm comes the question below, also when the wake word stopped it
    static inline std::atomic<bool> alarm_asks = false;
    // "Nexus" has been said, with or without a server: it puts out the light before an alarm
    static inline std::atomic<bool> called = false;
    // The user's choice: "Nexus" is also listened for while it speaks or plays music
    static inline std::atomic<bool> interrupt = true;
    // The user's choice: the ring follows a song or the radio
    static inline std::atomic<bool> led_music = true;
    // The colour it follows it with: 0xRRGGBB, or one of these two
    static constexpr int kCharacterColor = -1, kRainbow = -2;
    static inline std::atomic<int> music_color = kCharacterColor;
    bool RingFollowsMusic() const { return led_music && (song_playing_ || radio_on_); }
    bool SleepSoundPlays() const { return sleep_sound_; }
    enum class AskResult { kAsked, kNoServer, kBusy };
    // Calls the server and tells it `event`, a "nexus" message, asks `question` (a sound) and listens
    // to the answer. It waits: never from the main task.
    AskResult Ask(const std::string_view& question, const cJSON* event);
    // The other way round: the server answers the event by speaking, then the board listens. kAsked as
    // soon as it speaks, kBusy if K2 was pressed before.
    // Only a conversation or an alarm is in its way: the music and the radio end.
    AskResult LetServerSpeak(const std::string_view& chime, const cJSON* event);
    bool InConversation() const;
    AudioService& GetAudioService() { return audio_service_; }
    
    /**
     * Reset protocol resources (thread-safe)
     * Can be called from any task to release resources allocated after network connected
     * This includes closing audio channel, resetting protocol and ota objects
     */
    void ResetProtocol();

private:
    Application();
    ~Application();

    std::mutex mutex_;
    std::deque<std::function<void()>> main_tasks_;
    std::unique_ptr<Protocol> protocol_;
    EventGroupHandle_t event_group_ = nullptr;
    esp_timer_handle_t clock_timer_handle_ = nullptr;
    esp_timer_handle_t startup_wake_word_hint_timer_ = nullptr;
    // Nexus follow-up: after a reply, listen this long for an answer, then go idle
    esp_timer_handle_t follow_up_timer_ = nullptr;
    int64_t listening_since_us_ = 0;
    int follow_up_ms_ = 0;  // after a reply: listening window for an answer, 0 = none
    void StartFollowUpWindow();
    void ReplyIsComing();
    void NoReplyIsComing();
    std::mutex music_mutex_;  // for the three below
    Playlist music_{esp_random};
    bool music_paused_ = false;  // by the user, or by what interrupted it: until kResume, kNext or kPrevious
    bool new_song_ = false;      // the one in the list has not started yet, or it goes on from where it was
    std::atomic<bool> song_playing_ = false;  // written only in the main task, like the functions below
    std::atomic<bool> sleep_sound_ = false;   // the song is one of the sounds made for sleeping
    std::atomic<bool> alarm_song_ = false;
    size_t song_start_ = 0;  // where the song goes on from
    std::atomic<bool> radio_on_ = false;  // the answer being spoken is a radio or a podcast
    std::atomic<int64_t> stop_audio_at_ = 0;
    bool MusicIsWaiting();
    void HoldMusic();
    void PlaySong();
    void EndSongOrRadio();
    void EndAnswer();
    bool last_reply_is_question_ = false;
    DeviceStateMachine state_machine_;
    ListeningMode listening_mode_ = kListeningModeAutoStop;
    AecMode aec_mode_ = kAecOff;
    std::string last_error_message_;
    std::string startup_wake_word_hint_message_;
    AudioService audio_service_;
    NotifyPlayer notify_player_;
    uint32_t notification_playback_id_ = 0;
    std::unique_ptr<Ota> ota_;

    std::function<void(const std::string&)> mcp_broadcast_callback_;

    bool has_server_time_ = false;
    bool startup_completed_ = false;
    bool pending_startup_wake_word_hint_ = false;
    std::atomic<bool> aborted_ = false;
    int64_t name_until_ = 0;  // until then the "Nexus" that is heard is its own, INT64_MAX = no end yet
    void SaysItsName(bool says);
    std::atomic<bool> thinking_ = false;  // only while listening or speaking
    void SetThinking(bool thinking);
    std::atomic<bool> server_failed_ = false;  // told to the user as soon as the board is idle
    std::atomic<bool> retry_version_check_ = false;
    std::atomic<bool> asking_ = false;  // connecting for Ask or LetServerSpeak: the microphone waits
    bool long_follow_up_ = false;  // what is being said answers LetServerSpeak
    std::atomic<bool> voice_began_ = false;  // sound has arrived since LetServerSpeak
    std::atomic<bool> voice_dropped_ = false;  // in this answer: the log says it once
    AskResult InMainTask(std::function<AskResult()> step);
    AskResult OpenChannelToAsk(const cJSON* event);
    std::atomic<int> silent_seconds_ = 0;  // since the server last sent something
    void ReportServerFailure();
    void ChannelNotOpened();
    void CheckServerIsAlive();
    bool assets_version_checked_ = false;
    bool play_popup_on_listening_ = false;  // Flag to play popup sound after state changes to listening
    bool pending_listening_start_ = false;  // Waiting for playback to drain before starting listening (auto mode)
    int clock_ticks_ = 0;
    TaskHandle_t activation_task_handle_ = nullptr;


    // Event handlers
    void HandleStateChangedEvent();
    void HandleToggleChatEvent();
    void HandleStartListeningEvent();
    void HandleStopListeningEvent();
    void HandleNetworkConnectedEvent();
    void HandleNetworkDisconnectedEvent();
    void HandleActivationDoneEvent();
    void HandleWakeWordDetectedEvent();
    void ContinueOpenAudioChannel(ListeningMode mode);
    void BeginWakeWordInvoke(const std::string& wake_word);
    void ContinueWakeWordInvoke(const std::string& wake_word);
    void StartListeningAudio();
    void ConfigureWakeWordForListening();
    void EnableWakeWordOverItself();
    void ShowStartupWakeWordHint();
    void HideStartupWakeWordHint();
    void StartNotification(std::string audio_url, std::vector<NotifySubtitle> subtitles, size_t song_start = 0);
    void StopNotification();
    void HandleNotificationFinished(uint32_t playback_id, bool success);

    // Activation task (runs in background)
    void ActivationTask();

    // Helper methods
    void CheckAssetsVersion();
    void CheckNewVersion();
    void InitializeProtocol();
    void ShowActivationCode(const std::string& code, const std::string& message);
    void SetListeningMode(ListeningMode mode);
    ListeningMode GetDefaultListeningMode() const;
    
    // State change handler called by state machine
    void OnStateChanged(DeviceState old_state, DeviceState new_state);
};


class TaskPriorityReset {
public:
    TaskPriorityReset(BaseType_t priority) {
        original_priority_ = uxTaskPriorityGet(NULL);
        vTaskPrioritySet(NULL, priority);
    }
    ~TaskPriorityReset() {
        vTaskPrioritySet(NULL, original_priority_);
    }

private:
    BaseType_t original_priority_;
};

#endif // _APPLICATION_H_
