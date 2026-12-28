#include "airplay.h"

#include <esp_ae_rate_cvt.h>
#include <esp_alac_dec.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_mac.h>
#include <esp_netif.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/idf_additions.h>
#include <freertos/task.h>
#include <lwip/sockets.h>
#include <mbedtls/base64.h>
#include <psa/crypto.h>

#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>

#include "airplay_key.h"
#include "airplay_rules.h"
#include "application.h"
#include "audio_codec.h"
#include "board.h"

// How an iPhone talks to a classic AirPlay speaker (RAOP) was learnt from the receiver of philippe44
// (MIT licence, https://github.com/philippe44/squeezelite-esp32)

namespace {

using airplay::Buffer;
using airplay::Line;
using airplay::Number;

const char* TAG = "AirPlay";
constexpr uint16_t kPort = 5000, kControlPort = 6001, kTimingPort = 6002, kAudioPort = 6003, kNamesPort = 5353;
constexpr size_t kMaxHead = 4096, kMaxBody = 4096;
constexpr int kStartLevel = 100;   // packets to have before the sound starts: 0.8 s
constexpr int kMaxLevel = 400;     // more than these are old: the board was busy with something else
constexpr int kMinVolume = 10;     // the phone goes no lower: the voice of Nexus would be gone too
constexpr uint32_t kGoneMs = 2000;  // without packets: the phone is in pause
constexpr uint32_t kEchoMs = 500;   // a phone that was asked to move its slider says where it is within this time
constexpr uint32_t kComesBackMs = 8000;  // a phone that had left, after "play"
constexpr uint32_t kForgetMs = 30 * 60 * 1000;  // by then who has left may be playing for someone else
constexpr int kStep = 8;            // at most, of its slider: 100 / kPhoneSteps, and the rounding
constexpr int kPhoneSteps = 16;     // from one end of its slider to the other
constexpr size_t kSilence = 80;     // bytes: a block of real silence is shorter, any sound is longer
constexpr int kSteps = 2, kPlays = 3, kPauses = 5;  // tries, for a command that may get lost

// Shared by the task that receives and the one that plays
std::mutex buffer_mutex;
Buffer buffer;
std::atomic<bool> silent = false;         // the slider of the phone is all the way down
std::atomic<int> volume_to_set = -1;      // on its way to the codec
std::atomic<uint32_t> last_packet_ms = 0;
std::atomic<bool> connected = false, stream_open = false, starts_again = false;
std::atomic<int> pauses_left = -1;        // >= 0: the music was stopped here, and these tries are left to stop the phone too
constexpr char kNoCommand[] = "";
std::atomic<const char*> command_to_send = kNoCommand;
std::atomic<bool> answered = false;       // ... and heard by the phone
std::atomic<bool> reached = false;        // it has heard "next" while it was away: "play" follows
std::atomic<bool> raised = false;         // the volume, by hand or by voice: a phone at zero comes back with sound
std::atomic<uint16_t> remote_port = 0;    // where the phone takes commands, 0 = not known
std::atomic<int> announcements = 0;       // still to be made, one a second

uint32_t NowMs() { return esp_timer_get_time() / 1000; }


// ---- The keys: who wants to be an AirPlay speaker answers with the one of the AirPort Express ----

std::string Base64Decode(std::string_view text) {
    std::string padded(text);
    padded.append((4 - padded.size() % 4) % 4, '=');  // iPhones leave it out
    std::string out(padded.size(), '\0');
    size_t size = 0;
    if (mbedtls_base64_decode((uint8_t*)out.data(), out.size(), &size, (const uint8_t*)padded.data(),
                              padded.size()) != 0) {
        size = 0;
    }
    out.resize(size);
    return out;
}

std::string Base64Encode(std::string_view data) {
    std::string out(data.size() * 4 / 3 + 5, '\0');
    size_t size = 0;
    mbedtls_base64_encode((uint8_t*)out.data(), out.size(), &size, (const uint8_t*)data.data(), data.size());
    out.resize(size);
    return out;
}

// Signs `input`, or opens it if it was closed for this key. "" = it did not work
std::string UseAirPortKey(std::string_view input, bool sign) {
    const std::string key = Base64Decode(kAirPortKey);
    const psa_algorithm_t algorithm = sign ? PSA_ALG_RSA_PKCS1V15_SIGN_RAW : PSA_ALG_RSA_OAEP(PSA_ALG_SHA_1);
    psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attributes, PSA_KEY_TYPE_RSA_KEY_PAIR);
    psa_set_key_usage_flags(&attributes, sign ? PSA_KEY_USAGE_SIGN_HASH : PSA_KEY_USAGE_DECRYPT);
    psa_set_key_algorithm(&attributes, algorithm);
    psa_key_id_t id = 0;
    std::string out(256, '\0');
    size_t size = 0;
    psa_status_t status = psa_import_key(&attributes, (const uint8_t*)key.data(), key.size(), &id);
    if (status == PSA_SUCCESS) {
        auto data = (const uint8_t*)input.data();
        status = sign ? psa_sign_hash(id, algorithm, data, input.size(), (uint8_t*)out.data(), out.size(), &size)
                      : psa_asymmetric_decrypt(id, algorithm, data, input.size(), nullptr, 0, (uint8_t*)out.data(),
                                               out.size(), &size);
        psa_destroy_key(id);
    }
    if (status != PSA_SUCCESS) {
        ESP_LOGE(TAG, "The key did not work: %d", (int)status);
        size = 0;
    }
    out.resize(size);
    return out;
}

// ---- The conversation with the phone, in a task of its own ----

class Receiver {
public:
    void Run() {
        psa_crypto_init();
        listener_ = Open(SOCK_STREAM, kPort);
        if (listener_ < 0 || listen(listener_, 2) != 0) {
            ESP_LOGE(TAG, "Cannot listen: errno %d", errno);
            return;
        }
        OpenNames();
        while (true) {
            fd_set sockets;
            FD_ZERO(&sockets);
            int last = -1;
            for (int s : {listener_, names_, phone_, audio_, control_, timing_}) {
                if (s >= 0) {
                    FD_SET(s, &sockets);
                    last = std::max(last, s);
                }
            }
            const bool in_use = phone_ >= 0 || remote_port != 0;  // or a command would wait
            timeval wait = {in_use ? 0 : 1, in_use ? 50 * 1000 : 0};
            const int ready = select(last + 1, &sockets, nullptr, nullptr, &wait);
            if (ready < 0) {
                ESP_LOGW(TAG, "select: errno %d", errno);
                Close();
                vTaskDelay(pdMS_TO_TICKS(1000));
                continue;
            }
            auto has_data = [&](int s) { return ready > 0 && s >= 0 && FD_ISSET(s, &sockets); };
            // The music before the phone's requests: one of them may close these sockets
            for (int s : {audio_, control_, timing_}) {
                if (has_data(s)) {
                    ReadPackets(s);
                }
            }
            if (has_data(phone_)) {
                ReadRequests();
            }
            if (has_data(listener_)) {
                Accept();
            }
            if (has_data(names_)) {
                ReadNames();
            }
            if (announcements > 0 && NowMs() - last_announcement_ms_ >= 1000) {
                announcements--;
                Announce({.sin_addr = {inet_addr(kEverybody)}});
            }
            Tick();
        }
    }

private:
    static constexpr char kEverybody[] = "224.0.0.251";

    int listener_ = -1, names_ = -1, phone_ = -1, audio_ = -1, control_ = -1, timing_ = -1;
    sockaddr_in phone_address_ = {};
    uint16_t phone_control_port_ = 0, phone_timing_port_ = 0;
    std::string input_;
    size_t to_skip_ = 0;  // the rest of a body that is not needed
    // The phone and the board have one volume, which at the start is the one of the board. The slider of the
    // phone may be elsewhere: how much it moves counts, not where it is, so that nothing ever jumps
    static constexpr int kNothing = -2;
    int volume_ = -1;              // the last one of the board, -1 = none yet
    int phone_volume_ = kNothing;  // what the phone has just said, -1 = silence
    int phone_at_ = -1;            // where its slider was before, -1 = not known
    bool to_tell_ = false;         // the board has moved: the slider of the phone should follow
    int steps_unheard_ = 0;        // asked for, and it has not moved
    int direction_ = 1;            // of the last one. What goes elsewhere, or farther, is a finger
    bool pause_answered_ = false;  // by the phone, the last time
    uint32_t called_back_ms_ = 0;  // a phone that had left, 0 = no
    uint32_t setup_ms_ = 0, last_set_ms_ = 0, last_told_ms_ = 0, last_pause_ms_ = 0;
    std::string active_remote_, remote_id_;
    psa_key_id_t key_ = 0;  // 0 = the phone sends the music in clear
    std::string iv_;
    bool format_ok_ = false;
    bool skipping_ = false;   // the phone sends silence, and it is not listened to
    uint16_t skipped_ = 0;    // the number of the last packet of it
    uint32_t last_sound_ms_ = 0;
    int last_size_ = 0;       // of a packet
    bool new_music_ = false;  // the next packet is the start of something, not the middle of what was stopped here
    uint32_t last_lost_ms_ = 0, last_time_request_ms_ = 0, last_search_ms_ = 0, last_announcement_ms_ = 0;
    airplay::Speaker speaker_;
    std::vector<uint8_t> packet_ = std::vector<uint8_t>(1600), clear_ = std::vector<uint8_t>(1600);

    static int Open(int type, uint16_t port) {
        int s = socket(AF_INET, type, 0);
        if (s < 0) {
            return -1;
        }
        int on = 1;
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
        sockaddr_in address = {};
        address.sin_family = AF_INET;
        address.sin_port = htons(port);
        if (bind(s, (sockaddr*)&address, sizeof(address)) != 0) {
            close(s);
            return -1;
        }
        return s;
    }

    void OpenNames() {
        uint8_t mac[6];
        esp_read_mac(mac, ESP_MAC_WIFI_STA);
        char id[13];
        snprintf(id, sizeof(id), "%02X%02X%02X%02X%02X%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        speaker_ = {std::string(id) + "@Nexus." + airplay::kService, "nexus-" + std::string(id + 6) + ".local.", kPort};
        names_ = Open(SOCK_DGRAM, kNamesPort);
        const uint8_t hops = 255;
        ip_mreq group = {};
        group.imr_multiaddr.s_addr = inet_addr(kEverybody);
        setsockopt(names_, IPPROTO_IP, IP_MULTICAST_TTL, &hops, sizeof(hops));
        if (setsockopt(names_, IPPROTO_IP, IP_ADD_MEMBERSHIP, &group, sizeof(group)) != 0) {
            ESP_LOGE(TAG, "No phone will find the speaker: errno %d", errno);
        }
    }

    // Nobody else has the MAC of this board in its name: no need to ask first whether the names are free
    void Announce(sockaddr_in to) {
        esp_netif_ip_info_t own = {};
        esp_netif_get_ip_info(esp_netif_get_default_netif(), &own);
        if (own.ip.addr != 0) {
            const std::string packet = airplay::Announcement(speaker_, own.ip.addr);
            to.sin_family = AF_INET;
            to.sin_port = to.sin_port == 0 ? htons(kNamesPort) : to.sin_port;
            sendto(names_, packet.data(), packet.size(), MSG_DONTWAIT, (sockaddr*)&to, sizeof(to));
        }
        last_announcement_ms_ = NowMs();
    }

    void ReadNames() {
        sockaddr_in from;
        socklen_t from_size = sizeof(from);
        int size = recvfrom(names_, packet_.data(), packet_.size(), MSG_DONTWAIT, (sockaddr*)&from, &from_size);
        if (size <= 0) {
            return;
        }
        const std::string_view packet((const char*)packet_.data(), size);
        bool directly;
        if (airplay::AsksFor(speaker_, packet, directly)) {
            if (directly || from.sin_port != htons(kNamesPort)) {
                Announce(from);
            } else if (NowMs() - last_announcement_ms_ >= 1000) {  // who asks now has heard the one before
                Announce({.sin_addr = {inet_addr(kEverybody)}});
            }
        } else if (phone_ >= 0 && remote_port == 0 && from.sin_addr.s_addr == phone_address_.sin_addr.s_addr) {
            remote_port = airplay::RemotePort(packet, remote_id_);
            if (remote_port != 0) {
                ESP_LOGI(TAG, "The phone takes commands");
            }
        }
    }

    void Accept() {
        sockaddr_in address = {};
        socklen_t size = sizeof(address);
        int s = accept(listener_, (sockaddr*)&address, &size);
        if (s < 0) {
            return;
        }
        if (phone_ >= 0 && NowMs() - last_packet_ms < 3000 && audio_ >= 0) {
            ESP_LOGI(TAG, "Another phone, while this one plays: refused");
            close(s);
            return;
        }
        Close();
        phone_ = s;
        if (address.sin_addr.s_addr != phone_address_.sin_addr.s_addr) {
            remote_port = 0;
            remote_id_.clear();
            active_remote_.clear();
        }
        phone_address_ = address;
        timeval timeout = {1, 0};
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
        // A phone that left without a word must not stay connected for ever
        int on = 1, idle = 30, interval = 5, count = 3;
        setsockopt(s, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on));
        setsockopt(s, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
        setsockopt(s, IPPROTO_TCP, TCP_KEEPINTVL, &interval, sizeof(interval));
        setsockopt(s, IPPROTO_TCP, TCP_KEEPCNT, &count, sizeof(count));
        ESP_LOGI(TAG, "A phone has connected");
    }

    void Close() {
        EndStream();
        if (phone_ >= 0) {
            close(phone_);
            phone_ = -1;
            ESP_LOGI(TAG, "The phone has gone");
        }
        input_.clear();
        to_skip_ = 0;  // but it still takes commands: an iPhone in pause leaves after 2 s
    }

    void EndStream() {
        connected = false;
        for (int* s : {&audio_, &control_, &timing_}) {
            if (*s >= 0) {
                close(*s);
                *s = -1;
            }
        }
        if (key_ != 0) {
            psa_destroy_key(key_);
            key_ = 0;
        }
        format_ok_ = false;
        std::lock_guard<std::mutex> lock(buffer_mutex);
        buffer.Flush(-1);
    }

    void ReadRequests() {
        char part[1024];
        int size = recv(phone_, part, sizeof(part), MSG_DONTWAIT);
        if (size <= 0) {
            if (size == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
                Close();
            }
            return;
        }
        input_.append(part, size);
        while (phone_ >= 0) {
            const size_t skipped = std::min(to_skip_, input_.size());
            input_.erase(0, skipped);
            to_skip_ -= skipped;
            const size_t end = input_.find("\r\n\r\n");
            if (to_skip_ > 0 || (end == std::string::npos && input_.size() <= kMaxHead)) {
                return;
            }
            if (end == std::string::npos || end > kMaxHead) {
                ESP_LOGW(TAG, "This is not a phone");
                Close();
                return;
            }
            const std::string head = input_.substr(0, end + 2);
            auto length_text = Line(head, "Content-Length:");
            const int length = length_text.empty() ? 0 : Number(length_text, "", 16 * 1024 * 1024);
            if (length < 0) {
                Close();
                return;
            }
            std::string body;
            if ((size_t)length > kMaxBody) {  // a cover: there is no screen for it
                input_.erase(0, end + 4);
                to_skip_ = length;
            } else if (input_.size() < end + 4 + length) {
                return;
            } else {
                body = input_.substr(end + 4, length);
                input_.erase(0, end + 4 + length);
            }
            Answer(head, body);
        }
    }

    void Answer(std::string_view head, std::string_view body) {
        const auto method = head.substr(0, head.find(' '));
        std::string status = "200 OK", headers, answer_body;
        bool close_after = false;
        if (auto challenge = Line(head, "Apple-Challenge:"); !challenge.empty()) {
            headers += "Apple-Response: " + AnswerChallenge(challenge) + "\r\n";
        }
        if (method == "OPTIONS") {
            headers += "Public: ANNOUNCE, SETUP, RECORD, PAUSE, FLUSH, TEARDOWN, OPTIONS, GET_PARAMETER, SET_PARAMETER\r\n";
        } else if (method == "ANNOUNCE") {
            if (!Announced(head, body)) {
                status = "415 Unsupported Media Type";
            }
        } else if (method == "SETUP") {
            if (SetUp(Line(head, "Transport:"))) {
                headers += "Transport: RTP/AVP/UDP;unicast;interleaved=0-1;mode=record;control_port=" +
                           std::to_string(kControlPort) + ";timing_port=" + std::to_string(kTimingPort) +
                           ";server_port=" + std::to_string(kAudioPort) + "\r\nSession: 1\r\n";
            } else {
                status = "453 Not Enough Bandwidth";
            }
        } else if (method == "RECORD") {
            StartAt(-1);
            headers += "Audio-Latency: 11025\r\n";
        } else if (method == "FLUSH") {
            StartAt(Number(Line(head, "RTP-Info:"), "seq=", 65535));
        } else if (method == "PAUSE") {
            StartAt(-1);
        } else if (method == "TEARDOWN") {
            close_after = true;
        } else if (method == "SET_PARAMETER") {
            if (auto volume = Line(body, "volume:"); !volume.empty()) {
                const int now_at = airplay::Volume(volume.substr(0, 16));
                const int step = (std::max(now_at, 0) - phone_at_) * direction_;
                if (steps_unheard_ > 0 && NowMs() - last_told_ms_ < kEchoMs && step >= 0 && step <= kStep) {
                    phone_at_ = std::max(now_at, 0);
                    steps_unheard_ = 0;
                } else {
                    phone_volume_ = now_at;
                }
                ESP_LOGI(TAG, "Volume of the phone: %d", now_at);
            }
        } else if (method == "GET_PARAMETER") {
            if (body.starts_with("volume")) {
                auto codec = Board::GetInstance().GetAudioCodec();
                const bool own = codec->saves_output_volume() || volume_ < 0;  // not the one of an alarm
                answer_body = "volume: " + airplay::Decibels(own ? codec->output_volume() : volume_) + "\r\n";
                headers += "Content-Type: text/parameters\r\nContent-Length: " + std::to_string(answer_body.size()) +
                           "\r\n";
            }
        } else {
            status = "501 Not Implemented";
        }
        const std::string answer = "RTSP/1.0 " + status + "\r\nCSeq: " + std::string(Line(head, "CSeq:").substr(0, 10)) +
                                   "\r\nServer: AirTunes/105.1\r\nAudio-Jack-Status: connected; type=analog\r\n" +
                                   headers + "\r\n" + answer_body;
        if (method != "OPTIONS" && method != "SET_PARAMETER") {  // those come every few seconds
            ESP_LOGI(TAG, "%.*s: %s, stack %u", (int)std::min<size_t>(method.size(), 16), method.data(), status.c_str(),
                     (unsigned)uxTaskGetStackHighWaterMark(nullptr));
        }
        if (send(phone_, answer.data(), answer.size(), 0) != (int)answer.size() || close_after) {
            Close();
        }
    }

    // What proves to the phone that this is a speaker: the challenge, the address and the MAC, signed
    std::string AnswerChallenge(std::string_view challenge) {
        std::string data = Base64Decode(challenge).substr(0, 16);
        sockaddr_in own = {};
        socklen_t size = sizeof(own);
        getsockname(phone_, (sockaddr*)&own, &size);
        data.append((const char*)&own.sin_addr.s_addr, 4);
        uint8_t mac[6];
        esp_read_mac(mac, ESP_MAC_WIFI_STA);
        data.append((const char*)mac, 6);
        data.resize(32, '\0');
        std::string answer = Base64Encode(UseAirPortKey(data, true));
        answer.erase(answer.find_last_not_of('=') + 1);
        return answer;
    }

    bool Announced(std::string_view head, std::string_view body) {
        EndStream();
        const auto format = Line(body, "a=fmtp:");
        if (format != airplay::kFormat) {
            ESP_LOGW(TAG, "Unknown sound: %.*s", (int)std::min<size_t>(format.size(), 64), format.data());
            return false;
        }
        if (auto closed_key = Line(body, "a=rsaaeskey:"); !closed_key.empty()) {
            const std::string key = UseAirPortKey(Base64Decode(closed_key), false);
            iv_ = Base64Decode(Line(body, "a=aesiv:"));
            if (key.size() != 16 || iv_.size() != 16) {
                ESP_LOGW(TAG, "The key of the music is not good");
                return false;
            }
            psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
            psa_set_key_type(&attributes, PSA_KEY_TYPE_AES);
            psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_DECRYPT);
            psa_set_key_algorithm(&attributes, PSA_ALG_CBC_NO_PADDING);
            if (psa_import_key(&attributes, (const uint8_t*)key.data(), key.size(), &key_) != PSA_SUCCESS) {
                key_ = 0;
                return false;
            }
        }
        format_ok_ = true;
        active_remote_ = Line(head, "Active-Remote:").substr(0, 32);
        remote_id_ = Line(head, "DACP-ID:");
        remote_port = 0;
        last_search_ms_ = NowMs() - 3000;
        ESP_LOGI(TAG, "Music on its way, %s", key_ != 0 ? "encrypted" : "in clear");
        return true;
    }

    bool SetUp(std::string_view transport) {
        const int control = Number(transport, "control_port=", 65535), timing = Number(transport, "timing_port=", 65535);
        if (!format_ok_ || control <= 0 || timing <= 0) {
            return false;
        }
        static Buffer::Slot* slots = nullptr;  // kept from the first phone on
        if (slots == nullptr) {
            // The decoder may read a little after the end of a damaged packet
            slots = (Buffer::Slot*)heap_caps_calloc(Buffer::kSlots + 1, sizeof(Buffer::Slot), MALLOC_CAP_SPIRAM);
            std::lock_guard<std::mutex> lock(buffer_mutex);
            buffer.Use(slots);
        }
        phone_control_port_ = control;
        phone_timing_port_ = timing;
        if (audio_ < 0) {
            audio_ = Open(SOCK_DGRAM, kAudioPort);
            control_ = Open(SOCK_DGRAM, kControlPort);
            timing_ = Open(SOCK_DGRAM, kTimingPort);
        }
        if (slots == nullptr || audio_ < 0 || control_ < 0 || timing_ < 0) {
            ESP_LOGE(TAG, "No memory or no sockets");
            EndStream();
            return false;
        }
        volume_ = phone_at_ = -1;
        phone_volume_ = kNothing;
        to_tell_ = silent = false;
        steps_unheard_ = 0;
        skipping_ = false;
        last_packet_ms = setup_ms_ = NowMs();
        connected = true;
        MusicStarts();
        pause_answered_ = false;
        return true;
    }

    void MusicStarts() {
        new_music_ = true;
        if (called_back_ms_ == 0) {  // or what was stopped while the phone came back would play
            pauses_left = -1;
        }
    }

    void StartAt(int first_packet) {
        std::lock_guard<std::mutex> lock(buffer_mutex);
        buffer.Flush(first_packet);
        starts_again = true;
        last_packet_ms = NowMs();
        MusicStarts();
    }

    void ReadPackets(int s) {
        sockaddr_in from;
        socklen_t from_size = sizeof(from);
        int size;
        while ((size = recvfrom(s, packet_.data(), packet_.size(), MSG_DONTWAIT, (sockaddr*)&from, &from_size)) > 0) {
            if (from.sin_addr.s_addr != phone_address_.sin_addr.s_addr) {
                continue;
            }
            const uint8_t* data = packet_.data();
            if (size > 4 && (data[1] & 0x7F) == 0x56) {  // sent again: the packet comes after these
                data += 4;
                size -= 4;
            }
            if (size > 12 && (data[1] & 0x7F) == 0x60) {
                AddPacket(data[2] << 8 | data[3], data + 12, size - 12);
            }
        }
    }

    void AddPacket(uint16_t number, const uint8_t* data, size_t size) {
        if (key_ != 0) {
            data = Decrypt(data, size);
        }
        if (data == nullptr || !airplay::ValidBlock(data, size)) {
            return;
        }
        const uint32_t now = NowMs();
        last_size_ = size;
        if (skipping_ && (int16_t)(number - skipped_) < 0) {
            return;  // sent again, from before the pause
        }
        // A phone in pause may go on sending silence: 2 s of it, or any after a stop, count as nothing at all.
        // Or the board would think that it plays, and not notice when it really does
        if (size >= kSilence) {
            last_sound_ms_ = now;
        } else if (new_music_ || pauses_left >= 0 || now - last_sound_ms_ > kGoneMs) {
            skipped_ = number;
            if (!std::exchange(skipping_, true)) {
                ESP_LOGI(TAG, "Only silence, %d bytes", last_size_);
            }
            return;
        }
        bool heard;
        {
            std::lock_guard<std::mutex> lock(buffer_mutex);
            if (std::exchange(skipping_, false)) {
                buffer.Flush(number);
                starts_again = true;
            }
            if (!buffer.Put(number, data, size)) {
                return;
            }
            // After a stop that the phone has not heard, a short hole is only the Wi-Fi
            if (now - last_packet_ms > (pauses_left < 0 || pause_answered_ ? 1000 : 5000)) {
                MusicStarts();
            }
            last_packet_ms = now;
            heard = stream_open;
        }
        if (new_music_) {
            new_music_ = false;
            called_back_ms_ = 0;
            if (pauses_left < 0) {  // or it was stopped while the next song was on its way
                pause_answered_ = false;
                if (!heard) {
                    Application::GetInstance().PlayMusic(std::string(kAirPlayPath) + "\n", {});
                }
            }
        }
    }

    // Every packet starts afresh, and the last bytes, less than a block of 16, are in clear
    const uint8_t* Decrypt(const uint8_t* data, size_t size) {
        const size_t blocks = size & ~15;
        psa_cipher_operation_t operation = PSA_CIPHER_OPERATION_INIT;
        size_t done = 0, rest = 0;
        if (size > clear_.size() || psa_cipher_decrypt_setup(&operation, key_, PSA_ALG_CBC_NO_PADDING) != PSA_SUCCESS ||
            psa_cipher_set_iv(&operation, (const uint8_t*)iv_.data(), iv_.size()) != PSA_SUCCESS ||
            psa_cipher_update(&operation, data, blocks, clear_.data(), clear_.size(), &done) != PSA_SUCCESS ||
            psa_cipher_finish(&operation, clear_.data() + done, clear_.size() - done, &rest) != PSA_SUCCESS) {
            psa_cipher_abort(&operation);
            return nullptr;
        }
        memcpy(clear_.data() + blocks, data + blocks, size - blocks);
        return clear_.data();
    }

    void Tick() {
        const uint32_t now = NowMs();
        if (audio_ >= 0 && now - last_lost_ms_ >= 40) {
            last_lost_ms_ = now;
            uint16_t first, count;
            bool lost;
            {
                std::lock_guard<std::mutex> lock(buffer_mutex);
                lost = buffer.Lost(now, first, count);
            }
            if (lost) {
                const uint8_t ask[] = {0x80, 0xD5, 0, 1, (uint8_t)(first >> 8), (uint8_t)first,
                                       (uint8_t)(count >> 8), (uint8_t)count};
                SendTo(control_, phone_control_port_, ask, sizeof(ask));
            }
            if (now - last_time_request_ms_ > 3000) {  // the phone expects a speaker to ask the time
                last_time_request_ms_ = now;
                uint8_t ask[32] = {0x80, 0xD2, 0, 7};
                const uint32_t seconds = htonl(now / 1000), part = htonl((now % 1000) * 4294967);
                memcpy(ask + 24, &seconds, 4);
                memcpy(ask + 28, &part, 4);
                SendTo(timing_, phone_timing_port_, ask, sizeof(ask));
            }
        }
        if (phone_ >= 0 && remote_port == 0 && !remote_id_.empty() && now - last_search_ms_ >= 3000) {
            last_search_ms_ = now;
            const std::string question = airplay::RemoteQuestion(remote_id_);
            sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons(kNamesPort), .sin_addr = {inet_addr(kEverybody)}};
            sendto(names_, question.data(), question.size(), MSG_DONTWAIT, (sockaddr*)&to, sizeof(to));
        }
        if (int left = pauses_left; left > 0 && remote_port != 0 && NowMs() - last_packet_ms < 1000 &&
                                    (left == kPauses || now - last_pause_ms_ >= 2500)) {
            last_pause_ms_ = now;
            pauses_left.compare_exchange_strong(left, left - 1);
            ESP_LOGI(TAG, "The phone still sends packets, of %d bytes", last_size_);
            pause_answered_ = SendCommand("pause");
        }
        if (audio_ >= 0) {
            ShareVolume(now);
        }
        if (const std::string_view command = command_to_send.exchange(kNoCommand); !command.empty()) {
            const bool heard = command == "play" || SendCommand(command.data());
            reached = heard && command != "play";
            // Also after another song: whoever asked for it by voice had stopped the music with "Nexus"
            for (int i = 0; i < (audio_ >= 0 ? kPlays : heard ? 1 : 0) && pauses_left < 0 && !answered; i++) {
                answered = SendCommand("play");
            }
            called_back_ms_ = answered && audio_ < 0 ? NowMs() : 0;
        }
        if (phone_ < 0 && remote_port != 0 && now - last_packet_ms > kForgetMs) {
            remote_port = 0;
        }
        if (called_back_ms_ != 0 && NowMs() - called_back_ms_ > kComesBackMs) {
            called_back_ms_ = 0;
            if (audio_ < 0) {  // the music is playing somewhere else, where nobody has asked for it
                ESP_LOGI(TAG, "The phone has not come back");
                SendCommand("pause");
            }
        }
    }

    void ShareVolume(uint32_t now) {
        auto codec = Board::GetInstance().GetAudioCodec();
        if (volume_to_set >= 0 || !codec->saves_output_volume()) {
            return;
        }
        const int volume = codec->output_volume();
        if (volume_ < 0 && now - setup_ms_ < 500) {
            return;  // the phone is still saying the one it remembers from the last time
        }
        if (volume != volume_) {  // the board has moved last
            if (volume_ < 0 && !raised.exchange(false) && phone_volume_ == -1) {
                silent = true;  // it was at zero, and has only come back
            }
            steps_unheard_ = std::min(steps_unheard_, 1);  // the answer to one may still be on its way
            if (phone_volume_ != kNothing) {
                phone_at_ = std::max(phone_volume_, 0);
                phone_volume_ = kNothing;
            }
            volume_ = volume;
            to_tell_ = true;
        }
        if (phone_volume_ != kNothing && now - last_set_ms_ >= 100) {  // a finger on the slider sends dozens of them
            const int from = phone_at_, to = phone_volume_;
            phone_volume_ = kNothing;
            phone_at_ = std::max(to, 0);
            to_tell_ = to < 0 || from < 0 || (to_tell_ && to == from);  // at zero: when the music comes back
            if (to < 0) {
                raised = false;
                silent = true;
                return;
            }
            volume_ = std::max(silent ? to : from < 0 ? volume : airplay::Follow(volume, from, to),
                               std::min(volume, kMinVolume));  // never louder because of it
            silent = false;
            if (volume_ != volume) {
                last_set_ms_ = now;
                volume_to_set = volume_;
                // It writes to the flash memory: this task cannot, its stack is in PSRAM
                Application::GetInstance().Schedule([codec, volume]() {
                    // Not over a key pressed while the main task was busy, nor over an alarm
                    if (codec->saves_output_volume() && codec->output_volume() == volume) {
                        codec->SetOutputVolume(volume_to_set);
                    }
                    volume_to_set = -1;
                });
            }
            return;
        }
        // An iPhone says OK to "device-volume" and does nothing: its slider can only be asked to make a step. The
        // next one after it has said where it is
        if (to_tell_ && !silent && remote_port != 0 && (steps_unheard_ == 0 || now - last_told_ms_ >= kEchoMs)) {
            const int steps = std::lround((volume_ - phone_at_) * kPhoneSteps / 100.0f);
            to_tell_ = phone_at_ >= 0 && steps != 0 && steps_unheard_ < kSteps;
            if (to_tell_) {
                steps_unheard_++;
                direction_ = steps > 0 ? 1 : -1;
                SendCommand(steps > 0 ? "volumeup" : "volumedown");
                last_told_ms_ = NowMs();
            }
        }
    }

    void SendTo(int s, uint16_t port, const void* data, size_t size) {
        sockaddr_in to = phone_address_;
        to.sin_port = htons(port);
        sendto(s, data, size, MSG_DONTWAIT, (sockaddr*)&to, sizeof(to));
    }

    // The phone's remote control (DACP). Waits 2 s at most, and the music goes on arriving. false = no answer
    bool SendCommand(const char* command) {
        const uint16_t port = remote_port;
        int s = -1;
        bool open = false;
        for (int i = 0; i < 3 && port != 0 && !open; i++) {  // a phone that sleeps may miss the first call
            if (s >= 0) {
                close(s);
            }
            s = socket(AF_INET, SOCK_STREAM, 0);
            if (s < 0) {
                break;
            }
            fcntl(s, F_SETFL, O_NONBLOCK);
            sockaddr_in to = phone_address_;
            to.sin_port = htons(port);
            connect(s, (sockaddr*)&to, sizeof(to));
            open = Wait(s, false);
        }
        if (s < 0) {
            ESP_LOGW(TAG, "%s: the phone takes no commands", command);
            return false;
        }
        const std::string request = std::string("GET /ctrl-int/1/") + command + " HTTP/1.1\r\nHost: iPhone\r\nActive-Remote: " +
                                    active_remote_ + "\r\nConnection: close\r\n\r\n";
        char answer[16] = "";
        if (open && send(s, request.data(), request.size(), 0) == (int)request.size() && Wait(s, true)) {
            recv(s, answer, sizeof(answer) - 1, 0);
        }
        ESP_LOGI(TAG, "%s: %s", command, answer[0] != '\0' ? answer : "no answer");
        close(s);
        return strstr(answer, " 20") != nullptr;
    }

    bool Wait(int s, bool to_read) {
        for (uint32_t start = NowMs(); NowMs() - start < 500;) {
            fd_set reading, writing;
            FD_ZERO(&reading);
            FD_ZERO(&writing);
            FD_SET(s, to_read ? &reading : &writing);
            for (int music : {audio_, control_}) {
                if (music >= 0) {
                    FD_SET(music, &reading);
                }
            }
            timeval wait = {0, 100 * 1000};
            if (select(std::max({s, audio_, control_}) + 1, &reading, &writing, nullptr, &wait) > 0) {
                for (int music : {audio_, control_}) {
                    if (music >= 0 && FD_ISSET(music, &reading)) {
                        ReadPackets(music);
                    }
                }
                if (FD_ISSET(s, to_read ? &reading : &writing)) {
                    return true;
                }
            }
        }
        return false;
    }
};

}  // namespace

void AirPlay::Start() {
    announcements = 3;
    static bool started = false;
    if (started) {
        return;
    }
    started = true;
    // Its stack is in PSRAM: this task never touches the flash memory
    xTaskCreateWithCaps(
        [](void*) {
            Receiver().Run();
            vTaskDeleteWithCaps(nullptr);
        },
        "airplay", 8192, nullptr, 5, nullptr, MALLOC_CAP_SPIRAM);
}

bool AirPlay::Send(const char* command) {
    if (remote_port == 0) {
        return false;
    }
    pauses_left = -1;
    answered = reached = false;
    command_to_send = command;
    for (int i = 0; i < 120 && !connected && !answered && !reached; i++) {  // who has left may be too far by now
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (connected || answered || reached) {
        return true;
    }
    command_to_send = kNoCommand;  // or it would wait for the next time
    return false;
}

bool AirPlay::Connected() { return connected; }

void AirPlay::Stop() { pauses_left = kPauses; }

void AirPlay::Unmute() {
    raised = true;
    silent = false;
}

AirPlayStream::AirPlayStream(int rate) : rate_(rate), packet_(2 * Buffer::kBytes), samples_(2 * airplay::kFrames) {
    stream_open = true;
    // What the phone would tell to a decoder; all of it is in kFormat
    uint8_t cookie[24] = {0, 0, airplay::kFrames >> 8, airplay::kFrames & 0xFF, 0, 16, 40, 10, 14, 2, 0, 255,
                          0, 0, 0, 0, 0, 0, 0, 0, 0, 0, airplay::kRate >> 8, airplay::kRate & 0xFF};
    esp_alac_dec_cfg_t decoder = {.codec_spec_info = cookie, .spec_info_len = sizeof(cookie)};
    if (esp_alac_dec_open(&decoder, sizeof(decoder), &decoder_) != ESP_AUDIO_ERR_OK) {
        decoder_ = nullptr;
    }
    esp_ae_rate_cvt_cfg_t converter = {};
    converter.src_rate = airplay::kRate;
    converter.dest_rate = rate;
    converter.channel = 1;
    converter.bits_per_sample = 16;
    converter.complexity = 2;
    converter.perf_type = ESP_AE_RATE_CVT_PERF_TYPE_SPEED;
    esp_ae_rate_cvt_open(&converter, &resampler_);
    if (decoder_ == nullptr || resampler_ == nullptr) {
        ESP_LOGE(TAG, "No memory for the decoder");
    }
}

AirPlayStream::~AirPlayStream() {
    if (decoder_ != nullptr) {
        esp_alac_dec_close(decoder_);
    }
    if (resampler_ != nullptr) {
        esp_ae_rate_cvt_close(resampler_);
    }
    stream_open = false;
    ESP_LOGI(TAG, "The music is over, %d packets lost", lost_);
}

bool AirPlayStream::Read(std::vector<int16_t>& pcm) {
    pcm.clear();
    if (!connected || decoder_ == nullptr || resampler_ == nullptr) {
        return false;
    }
    int level;
    bool whole;
    {
        std::lock_guard<std::mutex> lock(buffer_mutex);
        waiting_ = starts_again.exchange(false) || waiting_;
        if (buffer.level() > kMaxLevel) {
            buffer.SkipTo(kStartLevel);
        }
        level = buffer.level();
        whole = !waiting_ || buffer.Whole(kStartLevel);
    }
    if (waiting_) {
        // The phone sends the start all together, and some gets lost: a second at most to have it again
        if (level < kStartLevel || (!whole && waits_++ < 50)) {
            vTaskDelay(pdMS_TO_TICKS(20));
            // Together: a packet that comes just now either finds the stream open or starts a new one
            std::lock_guard<std::mutex> lock(buffer_mutex);
            stream_open = NowMs() - last_packet_ms < kGoneMs;
            return stream_open;
        }
        waiting_ = false;
        waits_ = 0;
    }
    // The clock of the phone and the one of the board are never the same: one sample in 4400 more or
    // less, which nobody hears, keeps the buffer where it is
    const int correction = level > kStartLevel + 30 ? 1 : level < kStartLevel - 30 ? -1 : 0;
    for (int packets = 0; pcm.size() < (size_t)rate_ / 10; packets++) {
        size_t size;
        {
            std::lock_guard<std::mutex> lock(buffer_mutex);
            if (buffer.level() == 0) {
                waiting_ = true;
                break;
            }
            size = buffer.Take(packet_.data());
        }
        std::fill(samples_.begin(), samples_.end(), 0);
        if (size > 0) {
            esp_audio_dec_in_raw_t raw = {};
            raw.buffer = packet_.data();
            raw.len = size;
            esp_audio_dec_out_frame_t out = {};
            out.buffer = (uint8_t*)samples_.data();
            out.len = samples_.size() * sizeof(int16_t);
            esp_audio_dec_info_t info = {};
            if (esp_alac_dec_decode(decoder_, &raw, &out, &info) != ESP_AUDIO_ERR_OK) {
                std::fill(samples_.begin(), samples_.end(), 0);
                size = 0;
            }
        }
        lost_ += size == 0;
        const int volume = silent ? 0 : 1;
        for (int i = 0; i < airplay::kFrames; i++) {
            samples_[i] = (samples_[2 * i] + samples_[2 * i + 1]) * volume / 2;  // the two channels in one
        }
        uint32_t count = airplay::kFrames;
        if (packets == 0) {
            samples_[count] = samples_[count - 1];
            count -= correction;
        }
        uint32_t converted = 0;
        esp_ae_rate_cvt_get_max_out_sample_num(resampler_, count, &converted);
        const size_t old_size = pcm.size();
        pcm.resize(old_size + converted);
        esp_ae_rate_cvt_process(resampler_, (esp_ae_sample_t)samples_.data(), count,
                                (esp_ae_sample_t)(pcm.data() + old_size), &converted);
        pcm.resize(old_size + converted);
    }
    return true;
}
