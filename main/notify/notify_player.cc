#include "notify_player.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>

#include <esp_log.h>
#include <esp_random.h>

#include <esp_ae_rate_cvt.h>
#include <esp_audio_simple_dec.h>
#include <esp_mp3_dec.h>

#include "airplay/airplay.h"
#include "board.h"
#include "http.h"
#include "ogg_demuxer.h"
#include "sleep_sound.h"

namespace {
constexpr int kHttpTimeoutMs = 5000;
constexpr size_t kHttpReadBufferSize = 1024;
constexpr uint32_t kNotifyTaskStackSize = 8192;
constexpr UBaseType_t kNotifyTaskPriority = 2;
const char* TAG = "NotifyPlayer";

bool IsSupportedUrl(const std::string& url) {
    return url[0] == '/' || url.compare(0, 7, "http://") == 0 || url.compare(0, 8, "https://") == 0;
}
}  // namespace

NotifyPlayer::NotifyPlayer(AudioService& audio_service) : audio_service_(audio_service) {}

NotifyPlayer::~NotifyPlayer() { Stop(); }

bool NotifyPlayer::Start(std::string audio_url, std::vector<NotifySubtitle> subtitles,
                         uint32_t playback_id, SubtitleCallback subtitle_callback,
                         FinishedCallback finished_callback, size_t song_start) {
    if (playback_id == 0 || !IsSupportedUrl(audio_url)) {
        return false;
    }

    std::stable_sort(subtitles.begin(), subtitles.end(),
                     [](const NotifySubtitle& left, const NotifySubtitle& right) {
                         return left.start_ms < right.start_ms;
                     });

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (active_ || worker_running_) {
            return false;
        }
        audio_url_ = std::move(audio_url);
        subtitles_ = std::move(subtitles);
        displayed_text_.clear();
        subtitle_callback_ = std::move(subtitle_callback);
        finished_callback_ = std::move(finished_callback);
        playback_id_ = playback_id;
        song_position_ = song_start;
        last_playback_position_ms_ = 0;
        underrun_count_ = 0;
        next_subtitle_index_ = 0;
        active_ = true;
        worker_running_ = true;
        cancelled_ = false;
        http_finished_ = false;
        stream_started_ = false;
        playback_drained_ = false;
        completion_reported_ = false;
    }

    BaseType_t created = xTaskCreate(WorkerEntry, "notify_http", kNotifyTaskStackSize, this,
                                     kNotifyTaskPriority, &task_handle_);
    if (created != pdPASS) {
        ESP_LOGE(TAG, "Failed to create notification HTTP task");
        std::lock_guard<std::mutex> lock(mutex_);
        active_ = false;
        worker_running_ = false;
        cancelled_ = true;
        task_handle_ = nullptr;
        return false;
    }
    return true;
}

void NotifyPlayer::Stop() {
    std::lock_guard<std::mutex> lock(mutex_);
    cancelled_ = true;
    active_ = false;
    subtitles_.clear();
    subtitle_callback_ = nullptr;
    finished_callback_ = nullptr;
}

bool NotifyPlayer::IsActive(uint32_t playback_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return active_ && (playback_id == 0 || playback_id == playback_id_);
}

bool NotifyPlayer::IsBusy() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return active_ || worker_running_;
}

bool NotifyPlayer::IsCancelled(uint32_t playback_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return cancelled_ || !active_ || playback_id != playback_id_;
}

void NotifyPlayer::OnPlaybackProgress(uint32_t playback_id, uint32_t media_position_ms) {
    SubtitleCallback callback;
    std::string text;
    bool subtitle_changed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!active_ || playback_id != playback_id_) {
            return;
        }
        last_playback_position_ms_ = media_position_ms;
        while (next_subtitle_index_ < subtitles_.size() &&
               subtitles_[next_subtitle_index_].start_ms <= media_position_ms) {
            text = subtitles_[next_subtitle_index_].text;
            ++next_subtitle_index_;
            subtitle_changed = true;
        }
        if (!subtitle_changed || text == displayed_text_) {
            return;
        }
        displayed_text_ = text;
        callback = subtitle_callback_;
    }
    if (callback) {
        callback(playback_id, text);
    }
}

NotifyPlayer::FinishedCallback NotifyPlayer::CompleteLocked(uint32_t& playback_id) {
    if (completion_reported_ || !active_) {
        return nullptr;
    }
    completion_reported_ = true;
    active_ = false;
    playback_id = playback_id_;
    return finished_callback_;
}

void NotifyPlayer::OnPlaybackDrained() {
    FinishedCallback callback;
    uint32_t playback_id = 0;
    uint32_t underrun_count = 0;
    uint32_t media_position_ms = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!active_) {
            return;
        }
        playback_drained_ = true;
        if (http_finished_) {
            callback = CompleteLocked(playback_id);
        } else if (stream_started_) {
            underrun_count = ++underrun_count_;
            media_position_ms = last_playback_position_ms_;
        }
    }
    if (underrun_count != 0) {
        ESP_LOGW(TAG, "Notification playback underrun #%lu at %lu ms",
                 static_cast<unsigned long>(underrun_count),
                 static_cast<unsigned long>(media_position_ms));
    }
    if (callback) {
        callback(playback_id, true);
    }
}

void NotifyPlayer::WorkerEntry(void* arg) {
    auto* player = static_cast<NotifyPlayer*>(arg);
    player->WorkerTask();
    vTaskDelete(nullptr);
}

bool NotifyPlayer::PushPcm(std::vector<int16_t>&& pcm, uint32_t playback_id) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        playback_drained_ = false;
        stream_started_ = true;
    }
    return audio_service_.PushPcmToPlaybackQueue(std::move(pcm), playback_id);
}

bool NotifyPlayer::PlaySleepSound(const std::string& path, uint32_t playback_id) {
    SleepSound::Kind kind;
    int minutes;
    if (!SleepSound::Parse(path.c_str(), kind, minutes)) {
        return false;
    }
    ESP_LOGI(TAG, "Playing %s from %u s", path.c_str(), (unsigned)song_position_);
    SleepSound sound(kind, minutes, song_position_, esp_random() | 1);
    bool playing = true, heard = false;
    while (playing && !IsCancelled(playback_id)) {
        std::vector<int16_t> pcm(SleepSound::kRate / 10);  // 100 ms at a time
        if (!sound.Read(pcm.data(), pcm.size())) {
            break;
        }
        playing = PushPcm(std::move(pcm), playback_id);
        song_position_ = sound.seconds();
        heard = true;
    }
    return heard;
}

bool NotifyPlayer::PlayAirPlay(uint32_t playback_id) {
    AirPlayStream stream(Board::GetInstance().GetAudioCodec()->output_sample_rate());
    std::vector<int16_t> pcm;
    bool heard = false;
    while (stream.Read(pcm)) {
        const bool sound = !pcm.empty();
        if (IsCancelled(playback_id) || (sound && !PushPcm(std::move(pcm), playback_id))) {
            AirPlay::Send("pause");  // "Nexus", a key or an alarm has stopped it here: the phone stops too
            break;
        }
        heard = heard || sound;
        pcm = {};
    }
    return heard;
}

bool NotifyPlayer::PlayMp3(const std::string& path, uint32_t playback_id) {
    FILE* file = fopen(path.c_str(), "rb");
    if (file == nullptr) {
        ESP_LOGE(TAG, "Cannot open %s", path.c_str());
        return false;
    }
    ESP_LOGI(TAG, "Playing %s", path.c_str());
    // Jump over the tag at the start: with the album cover it can take some MB
    uint8_t tag[10];
    if (fread(tag, 1, sizeof(tag), file) == sizeof(tag) && memcmp(tag, "ID3", 3) == 0) {
        fseek(file, sizeof(tag) + (tag[6] << 21 | tag[7] << 14 | tag[8] << 7 | tag[9]), SEEK_SET);
    } else {
        rewind(file);
    }
    if (song_position_ > ftell(file)) {
        fseek(file, song_position_, SEEK_SET);  // the decoder finds the next frame by itself
    }

    static const bool registered = esp_mp3_dec_register() == ESP_AUDIO_ERR_OK;
    esp_audio_simple_dec_cfg_t decoder_cfg = {};
    decoder_cfg.dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_MP3;
    esp_audio_simple_dec_handle_t decoder = nullptr;
    esp_ae_rate_cvt_handle_t resampler = nullptr;
    uint32_t resampler_rate = 0;
    const uint32_t output_rate = Board::GetInstance().GetAudioCodec()->output_sample_rate();
    std::vector<uint8_t> input(4096), decoded(8192);
    std::vector<int16_t> pcm;  // mono, at the codec's rate
    bool playing = registered && esp_audio_simple_dec_open(&decoder_cfg, &decoder) == ESP_AUDIO_ERR_OK;
    bool heard = false;

    auto push = [&]() {
        playing = PushPcm(std::move(pcm), playback_id);
        pcm = {};
        heard = true;
    };
    while (playing && !IsCancelled(playback_id)) {
        song_position_ = ftell(file);
        size_t size = fread(input.data(), 1, input.size(), file);
        if (size == 0) {
            break;
        }
        esp_audio_simple_dec_raw_t raw = {};
        raw.buffer = input.data();
        raw.len = size;
        while (playing && raw.len > 0) {
            esp_audio_simple_dec_out_t out = {};
            out.buffer = decoded.data();
            out.len = decoded.size();
            auto ret = esp_audio_simple_dec_process(decoder, &raw, &out);
            if (ret == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
                decoded.resize(out.needed_size);
                continue;
            }
            if (ret != ESP_AUDIO_ERR_OK) {
                break;  // damaged piece: go on with the next one
            }
            raw.buffer += raw.consumed;
            raw.len -= raw.consumed;
            esp_audio_simple_dec_info_t info = {};
            if (out.decoded_size == 0 ||
                esp_audio_simple_dec_get_info(decoder, &info) != ESP_AUDIO_ERR_OK) {
                continue;
            }

            auto* samples = reinterpret_cast<int16_t*>(decoded.data());
            uint32_t count = out.decoded_size / sizeof(int16_t);
            if (info.channel == 2) {
                count /= 2;
                for (uint32_t i = 0; i < count; i++) {
                    samples[i] = (samples[2 * i] + samples[2 * i + 1]) / 2;
                }
            }
            if (info.sample_rate == output_rate) {
                pcm.insert(pcm.end(), samples, samples + count);
            } else {
                // One rate for the whole song, but the first frame after a jump may be misread
                if (resampler != nullptr && info.sample_rate != resampler_rate) {
                    esp_ae_rate_cvt_close(resampler);
                    resampler = nullptr;
                }
                if (resampler == nullptr) {
                    resampler_rate = info.sample_rate;
                    esp_ae_rate_cvt_cfg_t cfg = {};
                    cfg.src_rate = info.sample_rate;
                    cfg.dest_rate = output_rate;
                    cfg.channel = 1;
                    cfg.bits_per_sample = 16;
                    cfg.complexity = 2;
                    cfg.perf_type = ESP_AE_RATE_CVT_PERF_TYPE_SPEED;
                    esp_ae_rate_cvt_open(&cfg, &resampler);
                    if (resampler == nullptr) {
                        ESP_LOGE(TAG, "Cannot convert from %lu Hz", (unsigned long)info.sample_rate);
                        playing = false;
                        break;
                    }
                }
                uint32_t converted = 0;
                esp_ae_rate_cvt_get_max_out_sample_num(resampler, count, &converted);
                const size_t old_size = pcm.size();
                pcm.resize(old_size + converted);
                esp_ae_rate_cvt_process(resampler, (esp_ae_sample_t)samples, count,
                                        (esp_ae_sample_t)(pcm.data() + old_size), &converted);
                pcm.resize(old_size + converted);
            }
            if (pcm.size() >= output_rate / 10) {  // 100 ms at a time
                push();
            }
        }
    }
    if (playing && !pcm.empty()) {
        push();
    }
    if (resampler != nullptr) {
        esp_ae_rate_cvt_close(resampler);
    }
    if (decoder != nullptr) {
        esp_audio_simple_dec_close(decoder);
    }
    fclose(file);
    return heard;
}

void NotifyPlayer::WorkerTask() {
    std::string audio_url;
    uint32_t playback_id = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        audio_url = audio_url_;
        playback_id = playback_id_;
    }

    const bool is_file = audio_url[0] == '/';  // a song on the memory card or of a phone, or a sleep sound
    bool success = is_file && (audio_url.starts_with(kSleepSoundPath) ? PlaySleepSound(audio_url, playback_id)
                               : audio_url == kAirPlayPath            ? PlayAirPlay(playback_id)
                                                                      : PlayMp3(audio_url, playback_id));
    auto http = is_file ? nullptr : Board::GetInstance().GetNetwork()->CreateHttp(0);
    if (http) {
        http->SetTimeout(kHttpTimeoutMs);
        http->SetHeader("Accept", "audio/ogg, application/ogg");
        http->SetHeader("Accept-Encoding", "identity");
        auto opened = http->Open("GET", audio_url);
        if (opened) {
            auto status = http->GetStatusCode();
            if (status && *status >= 200 && *status < 300 && !IsCancelled(playback_id)) {
                auto demuxer = std::make_unique<OggDemuxer>();
                uint32_t media_position_ms = 0;
                bool packet_error = false;
                demuxer->OnPacket(
                    [this, playback_id, &media_position_ms, &packet_error](
                        const uint8_t* data, int sample_rate, int frame_duration_ms, size_t size) {
                        if (packet_error || IsCancelled(playback_id)) {
                            packet_error = true;
                            return;
                        }

                        auto packet = std::make_unique<AudioStreamPacket>();
                        packet->sample_rate = sample_rate;
                        packet->frame_duration = frame_duration_ms;
                        packet->playback_id = playback_id;
                        packet->media_position_ms = media_position_ms;
                        packet->payload.assign(data, data + size);

                        {
                            std::lock_guard<std::mutex> lock(mutex_);
                            if (cancelled_ || !active_ || playback_id != playback_id_) {
                                packet_error = true;
                                return;
                            }
                            playback_drained_ = false;
                        }

                        if (!audio_service_.PushPacketToDecodeQueue(std::move(packet), true)) {
                            packet_error = true;
                            return;
                        }
                        {
                            std::lock_guard<std::mutex> lock(mutex_);
                            stream_started_ = true;
                        }
                        media_position_ms += frame_duration_ms;
                    });

                std::array<char, kHttpReadBufferSize> buffer;
                while (!packet_error && !IsCancelled(playback_id)) {
                    auto size = http->Read(buffer.data(), buffer.size());
                    if (!size) {
                        ESP_LOGE(TAG, "Notification HTTP read failed: %s",
                                 size.error().ToString().c_str());
                        break;
                    }
                    if (*size == 0) {
                        success = demuxer->Finish();
                        if (!success) {
                            ESP_LOGE(
                                TAG,
                                "Notification Ogg stream ended before a complete audio stream");
                        }
                        break;
                    }
                    demuxer->Process(reinterpret_cast<const uint8_t*>(buffer.data()), *size);
                    if (demuxer->HasError()) {
                        packet_error = true;
                    }
                }
            } else if (!status) {
                ESP_LOGE(TAG, "Notification HTTP status failed: %s",
                         status.error().ToString().c_str());
            } else {
                ESP_LOGE(TAG, "Notification HTTP request returned status %d", *status);
            }
        } else {
            ESP_LOGE(TAG, "Failed to open notification HTTP request: %s",
                     opened.error().ToString().c_str());
        }
        http->Close();
        http.reset();
    }

    FinishedCallback callback;
    uint32_t completed_playback_id = 0;
    bool report_success = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        worker_running_ = false;
        task_handle_ = nullptr;
        if (!cancelled_ && active_ && playback_id == playback_id_) {
            if (!success) {
                callback = CompleteLocked(completed_playback_id);
            } else {
                http_finished_ = true;
                if (playback_drained_) {
                    callback = CompleteLocked(completed_playback_id);
                    report_success = true;
                }
            }
        }
    }
    if (callback) {
        callback(completed_playback_id, report_success);
    }
}
