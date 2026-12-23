#ifndef TWO_COPIES_H
#define TWO_COPIES_H

#include <cstdint>
#include <cstring>
#include <string>

// A text kept in two places of the flash, written in turn: if the power goes during a write, the
// other place still holds the text of before. No ESP-IDF in here: tests/ runs it on a computer.
//
// Flash gives: bool Read(size_t offset, void* data, size_t size), bool Erase(size_t offset, size_t
// size), bool Write(size_t offset, const void* data, size_t size), uint32_t Crc(uint32_t crc,
// const void* data, size_t size).
template <typename Flash>
class TwoCopies {
public:
    TwoCopies(Flash flash, size_t copy_size) : flash_(flash), copy_size_(copy_size) {}

    // Grows by one at every write; 0 = nothing was ever written
    uint32_t sequence() const { return sequence_; }

    bool Load(std::string& text) {
        sequence_ = 0;
        for (int copy : {0, 1}) {
            uint32_t sequence;
            std::string found;
            if (Read(copy, sequence, found) && sequence > sequence_) {
                sequence_ = sequence;
                newest_ = copy;
                text = std::move(found);
            }
        }
        return sequence_ != 0;
    }

    // False = nothing changed, the text of before is still the good one
    bool Save(const std::string& text) {
        if (text.size() > copy_size_ - sizeof(Header)) {
            return false;
        }
        int copy = 1 - newest_;
        Header header = {kMagic, sequence_ + 1, (uint32_t)text.size(), 0};
        header.crc = Crc(header, text);
        std::string image(reinterpret_cast<const char*>(&header), sizeof(header));
        image += text;
        uint32_t sequence;
        std::string written;
        if (!flash_.Erase(copy * copy_size_, copy_size_) ||
            !flash_.Write(copy * copy_size_, image.data(), image.size()) ||
            !Read(copy, sequence, written) || written != text) {
            return false;
        }
        newest_ = copy;
        sequence_ = sequence;
        return true;
    }

private:
    static constexpr uint32_t kMagic = 0x3153584e;  // "NXS1"
    struct Header {
        uint32_t magic, sequence, length, crc;
    };

    Flash flash_;
    size_t copy_size_;
    uint32_t sequence_ = 0;
    int newest_ = 1;  // the first write goes to copy 0

    uint32_t Crc(const Header& header, const std::string& text) {
        uint32_t crc = flash_.Crc(0, &header.sequence, sizeof(header.sequence) + sizeof(header.length));
        return flash_.Crc(crc, text.data(), text.size());
    }

    bool Read(int copy, uint32_t& sequence, std::string& text) {
        Header header;
        if (!flash_.Read(copy * copy_size_, &header, sizeof(header)) || header.magic != kMagic ||
            header.length > copy_size_ - sizeof(header)) {
            return false;
        }
        text.resize(header.length);
        if (!flash_.Read(copy * copy_size_ + sizeof(header), text.data(), text.size()) ||
            Crc(header, text) != header.crc) {
            return false;
        }
        sequence = header.sequence;
        return true;
    }
};

#endif  // TWO_COPIES_H
