#ifndef AIRPLAY_RULES_H_
#define AIRPLAY_RULES_H_

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>

// The part of classic AirPlay that needs no board: its tests run on a computer. Everything it reads
// comes from the network, and any device on the Wi-Fi can send it.
namespace airplay {

constexpr int kRate = 44100;
constexpr int kFrames = 352;  // stereo samples in a packet: 8 ms
// The only sound an iPhone sends, and the only one accepted: Apple Lossless, 352 samples, 16 bit, stereo
constexpr std::string_view kFormat = "96 352 0 16 40 10 14 2 255 0 0 44100";

// The rest of the line that starts with `name`: a header ("CSeq:") or a line of the SDP ("a=fmtp:")
inline std::string_view Line(std::string_view text, std::string_view name) {
    while (!text.empty()) {
        auto line = text.substr(0, text.find('\n'));
        text.remove_prefix(std::min(text.size(), line.size() + 1));
        if (line.size() >= name.size() &&
            std::equal(name.begin(), name.end(), line.begin(),
                       [](unsigned char a, unsigned char b) { return tolower(a) == tolower(b); })) {
            line.remove_prefix(name.size());
            while (!line.empty() && isspace((unsigned char)line.front())) line.remove_prefix(1);
            while (!line.empty() && isspace((unsigned char)line.back())) line.remove_suffix(1);
            return line;
        }
    }
    return {};
}

// The number after `name`, as in "control_port=6001;". -1 = there is none, or it is not from 0 to `max`
inline int Number(std::string_view text, std::string_view name, int max) {
    size_t at = text.find(name);
    if (at == std::string_view::npos) {
        return -1;
    }
    at += name.size();
    int value = -1;
    for (; at < text.size() && isdigit((unsigned char)text[at]); at++) {
        value = std::max(value, 0) * 10 + (text[at] - '0');
        if (value > max) {
            return -1;
        }
    }
    return value;
}

// The slider of the phone, from -30 to 0 dB, is the volume of the board, from 0 to 100. -1 = silence, -144 dB
inline int Volume(std::string_view db_text) {
    const float db = strtof(std::string(db_text).c_str(), nullptr);
    if (db <= -100) {
        return -1;
    }
    return db > 0 ? 100 : db > -30 ? (int)(100.5f + db / 0.3f) : 0;  // also what is not a number is 0
}

// Where a volume goes when the slider of the phone, which is elsewhere, moves `from` - `to`: the same way,
// and to the ends together with it
inline int Follow(int volume, int from, int to) {
    return to > from ? 100 - ((100 - volume) * (100 - to) + (100 - from) / 2) / (100 - from)
           : to < from ? (volume * to + from / 2) / from : volume;
}

inline std::string Decibels(int volume) {
    if (volume <= 0) {
        return "-144.0";
    }
    const int tenths = 3 * (100 - std::min(volume, 100));
    return "-" + std::to_string(tenths / 10) + "." + std::to_string(tenths % 10);
}

// The decoder is given only a stereo block of 16 bits that is no longer than what fits in its output
inline bool ValidBlock(const uint8_t* data, size_t size) {
    if (size < 8 || data[0] >> 5 != 1 || (data[2] >> 2 & 3) != 0) {
        return false;
    }
    if (data[2] >> 4 & 1) {  // it says how many samples it has
        uint32_t samples = (uint32_t)(data[2] & 1) << 31 | data[3] << 23 | data[4] << 15 | data[5] << 7 | data[6] >> 1;
        return samples > 0 && samples <= kFrames;
    }
    return true;
}

// The packets of the last seconds, in order. The phone sends them about a second before they are to be
// heard: enough to ask again for those that got lost
class Buffer {
public:
    static constexpr int kSlots = 512;  // 4 s. A power of 2, or the numbers would not wrap
    static constexpr size_t kBytes = 1460;
    struct Slot {
        uint32_t asked_ms;
        uint16_t size;  // 0 = it has not come
        uint8_t data[kBytes];
    };

    void Use(Slot* slots) { slots_ = slots; }
    // Nothing of what came before is played. `first`: the first packet to be played, -1 = whichever comes
    void Flush(int first) {
        empty_ = true;
        first_ = first;
    }

    // false = too late, or already here
    bool Put(uint16_t number, const uint8_t* data, size_t size) {
        if (slots_ == nullptr || size == 0 || size > kBytes) {
            return false;
        }
        if (empty_) {
            const int before = first_ < 0 ? 0 : (int16_t)((uint16_t)first_ - number);
            if (before > 0 && before < kSlots) {
                return false;  // the end of what was thrown away
            }
            read_ = next_ = number;
            empty_ = false;
        }
        const int ahead = (int16_t)(number - next_);
        if (ahead >= kSlots || ahead < -kSlots) {
            read_ = next_ = number;  // the phone has started again from somewhere else
        }
        if ((int16_t)(number - next_) >= 0) {
            while (next_ != (uint16_t)(number + 1)) {
                auto& slot = slots_[next_++ % kSlots];
                slot.size = 0;
                slot.asked_ms = 0;
            }
            if (level() > kSlots) {
                read_ = next_ - kSlots;
            }
        } else if ((int16_t)(number - read_) < 0 || slots_[number % kSlots].size != 0) {
            return false;
        }
        auto& slot = slots_[number % kSlots];
        memcpy(slot.data, data, size);
        slot.size = size;
        return true;
    }

    // How many packets there are to play, with the lost ones among them
    int level() const { return empty_ ? 0 : (uint16_t)(next_ - read_); }

    // The next packet, in `data` (kBytes long). 0 = it is lost
    size_t Take(uint8_t* data) {
        const auto& slot = slots_[read_++ % kSlots];
        memcpy(data, slot.data, slot.size);
        return slot.size;
    }
    void SkipTo(int level_wanted) { read_ += std::max(level() - level_wanted, 0); }

    // Are the next `wanted` packets all here?
    bool Whole(int wanted) const {
        for (int i = 0; i < wanted; i++) {
            if (i >= level() || slots_[(uint16_t)(read_ + i) % kSlots].size == 0) {
                return false;
            }
        }
        return true;
    }

    // Lost packets to ask for, `count` from `first` on: each again only after a while, and few at a time,
    // or they would get lost again
    bool Lost(uint32_t now_ms, uint16_t& first, uint16_t& count) {
        count = 0;
        for (int i = 0, end = level(); i < end; i++) {
            const uint16_t number = read_ + i;
            auto& slot = slots_[number % kSlots];
            if (slot.size == 0 && (slot.asked_ms == 0 || now_ms - slot.asked_ms > kAskAgainMs)) {
                if (count++ == 0) {
                    first = number;
                }
                slot.asked_ms = std::max<uint32_t>(now_ms, 1);
                if (count == kAskAtOnce) {
                    break;
                }
            } else if (count > 0) {
                break;
            }
        }
        return count > 0;
    }

private:
    static constexpr uint32_t kAskAgainMs = 200;
    static constexpr int kAskAtOnce = 10;

    Slot* slots_ = nullptr;
    uint16_t read_ = 0, next_ = 0;  // the next to be played, and the one after the newest
    int first_ = -1;
    bool empty_ = true;
};

// ---- mDNS: how the phone finds the speaker, and the speaker the remote control of the phone ----
// The one of lwIP let anybody on the network write over its memory, and wants an IPv6 address

constexpr char kService[] = "_raop._tcp.local.", kRemoteService[] = "_dacp._tcp.local.";
constexpr uint16_t kTypeA = 1, kTypePtr = 12, kTypeTxt = 16, kTypeSrv = 33, kTypeNsec = 47, kTypeAny = 255;

inline std::string Lower(std::string_view text) {
    std::string lower(text);
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return tolower(c); });
    return lower;
}

inline int Number16(std::string_view packet, size_t at) { return (uint8_t)packet[at] << 8 | (uint8_t)packet[at + 1]; }

// The name at `at`, as "nexus-a1b2c3.local." in small letters, and `at` just after it
inline bool ReadName(std::string_view packet, size_t& at, std::string& name) {
    name.clear();
    size_t from = at, start = at;
    bool jumped = false;
    while (from < packet.size()) {
        const uint8_t length = packet[from++];
        if (length >= 0xC0) {  // the rest is written elsewhere: only before here, or it might never end
            if (from == packet.size()) {
                return false;
            }
            const size_t target = (length & 0x3F) << 8 | (uint8_t)packet[from++];
            at = jumped ? at : from;
            jumped = true;
            if (target >= start) {
                return false;
            }
            from = start = target;
        } else if (length == 0) {
            at = jumped ? at : from;
            return true;
        } else {
            if (length > 63 || length > packet.size() - from || name.size() + length > 255) {
                return false;
            }
            name += Lower(packet.substr(from, length)) + '.';
            from += length;
        }
    }
    return false;
}

// on_record(is_question, name, type, class, where its data starts, how long it is), as long as the packet makes sense
template <typename OnRecord>
void ReadRecords(std::string_view packet, OnRecord on_record) {
    if (packet.size() < 12) {
        return;
    }
    const int questions = Number16(packet, 4);
    const int all = questions + Number16(packet, 6) + Number16(packet, 8) + Number16(packet, 10);
    size_t at = 12;
    std::string name;
    for (int i = 0; i < all && ReadName(packet, at, name) && packet.size() - at >= 4; i++) {
        const int type = Number16(packet, at), kind = Number16(packet, at + 2);
        at += 4;
        size_t size = 0;
        if (i >= questions) {
            if (packet.size() - at < 6 || (size = Number16(packet, at + 4)) > packet.size() - at - 6) {
                return;
            }
            at += 6;
        }
        on_record(i < questions, name, type, kind, at, size);
        at += size;
    }
}

// The names of this speaker, with a dot at the end
struct Speaker {
    std::string instance, host;
    uint16_t port;
};

// Is somebody looking for this speaker? `directly`: the answer goes to them, not to everybody
inline bool AsksFor(const Speaker& speaker, std::string_view packet, bool& directly) {
    directly = false;
    if (packet.size() < 12 || packet[2] & 0x80) {  // an answer
        return false;
    }
    const std::string instance = Lower(speaker.instance), host = Lower(speaker.host);
    bool asks = false, asks_list = false, knows = false;
    ReadRecords(packet, [&](bool question, const std::string& name, int type, int kind, size_t at, size_t) {
        std::string known;
        if (!question) {
            knows = knows || (type == kTypePtr && name == kService && ReadName(packet, at, known) && known == instance);
        } else if (name == instance || name == host || name == kService) {
            (name == kService ? asks_list : asks) = true;
            directly = directly || kind & 0x8000;
        }
    });
    return asks || (asks_list && !knows);
}

inline void AddName(std::string& packet, std::string_view name) {
    while (!name.empty()) {
        const auto label = name.substr(0, name.find('.'));
        packet += (char)label.size();
        packet += label;
        name.remove_prefix(label.size() + 1);
    }
    packet += '\0';
}

inline void Add16(std::string& packet, int number) {
    packet += (char)(number >> 8);
    packet += (char)number;
}

// All there is to know about the speaker: the same for who asks and as an announcement. `address` as in the network
inline std::string Announcement(const Speaker& speaker, uint32_t address) {
    std::string packet("\0\0\x84\0\0\0\0\5\0\0\0\0", 12);
    auto add = [&](std::string_view name, int type, int seconds, std::string_view data) {
        AddName(packet, name);
        Add16(packet, type);
        Add16(packet, type == kTypePtr ? 1 : 0x8001);  // only the list of the speakers is shared with others
        Add16(packet, 0);
        Add16(packet, seconds);
        Add16(packet, data.size());
        packet += data;
    };
    std::string instance, place, text, only_v4;
    AddName(instance, speaker.instance);
    place.assign(4, '\0');
    Add16(place, speaker.port);
    AddName(place, speaker.host);
    for (std::string_view item : {"txtvers=1", "ch=2", "cn=0,1", "ek=1", "et=0,1", "sv=false", "da=true", "sr=44100",
                                  "ss=16", "pw=false", "vn=65537", "tp=UDP", "vs=105.1", "am=Nexus", "sf=0x4"}) {
        text += (char)item.size();
        text += item;
    }
    AddName(only_v4, speaker.host);
    only_v4 += std::string("\0\1\x40", 3);  // or the phone would wait for an IPv6 address
    add(kService, kTypePtr, 4500, instance);
    add(speaker.instance, kTypeSrv, 120, place);
    add(speaker.instance, kTypeTxt, 4500, text);
    add(speaker.host, kTypeA, 120, {(const char*)&address, 4});
    add(speaker.host, kTypeNsec, 120, only_v4);
    return packet;
}

// iPhones leave out the zeros at the start of the DACP-ID in one of the two places
inline std::string RemoteId(std::string_view id) {
    id.remove_prefix(std::min(id.size(), id.find_first_not_of('0')));
    return Lower(id);
}

// "Where does the remote control of this phone answer?" "" = the phone has no good DACP-ID
inline std::string RemoteQuestion(std::string_view id) {
    if (id.empty() || id.size() > 32 ||
        !std::all_of(id.begin(), id.end(), [](unsigned char c) { return isxdigit(c); })) {
        return {};
    }
    std::string packet("\0\0\0\0\0\2\0\0\0\0\0\0", 12);
    AddName(packet, kRemoteService);
    Add16(packet, kTypePtr);
    Add16(packet, 0x8001);
    AddName(packet, "iTunes_Ctrl_" + std::string(id) + "." + kRemoteService);
    Add16(packet, kTypeSrv);
    Add16(packet, 0x8001);
    return packet;
}

// The port in the answer. 0 = it is not there
inline uint16_t RemotePort(std::string_view packet, std::string_view id) {
    static constexpr std::string_view kStart = "itunes_ctrl_";
    uint16_t port = 0;
    ReadRecords(packet, [&](bool question, std::string_view name, int type, int, size_t at, size_t size) {
        if (!question && type == kTypeSrv && size > 6 && name.starts_with(kStart)) {
            name.remove_prefix(kStart.size());
            const size_t end = name.find('.');
            if (name.substr(end + 1) == kRemoteService && RemoteId(name.substr(0, end)) == RemoteId(id)) {
                port = Number16(packet, at + 4);
            }
        }
    });
    return port;
}

}  // namespace airplay

#endif  // AIRPLAY_RULES_H_
