#ifndef PLAYLIST_H_
#define PLAYLIST_H_

#include <algorithm>
#include <cstdint>
#include <optional>
#include <random>
#include <string>
#include <utility>
#include <vector>

// The songs being played, in which order, and which one comes after. No ESP-IDF in here: the tests
// of the board run it on a computer.
class Playlist {
public:
    enum class Repeat { kOff, kOne, kAll };
    struct Mode {  // what is not given stays as it is
        std::optional<bool> shuffle;
        std::optional<Repeat> repeat;
    };

    explicit Playlist(uint32_t (*random)()) : random_(random) {}

    // The path of every song, each with a '\n' after it: a single block, kept in PSRAM
    void Set(std::string songs, const Mode& mode) {
        Clear();
        if (repeat_ == Repeat::kOne) {
            repeat_ = Repeat::kOff;  // it was about another song
        }
        SetMode(mode);
        songs_ = std::move(songs);
        for (size_t start = 0, end; (end = songs_.find('\n', start)) != std::string::npos; start = end + 1) {
            order_.push_back(start);
        }
        if (shuffle_) {
            Shuffle(0);
        }
    }
    void Clear() {
        songs_.clear();
        songs_.shrink_to_fit();
        order_.clear();
        position_ = 0;
        failures_ = 0;
    }

    // The user asks for the next one. false = this is the last
    bool Next() {
        if (position_ + 1 < order_.size()) {
            position_++;
            return true;
        }
        if (order_.empty() || repeat_ != Repeat::kAll) {
            return false;
        }
        position_ = 0;
        if (shuffle_ && order_.size() > 1) {
            uint32_t last = order_.back();
            Shuffle(0);
            if (order_[0] == last) {
                std::swap(order_[0], order_.back());
            }
        }
        return true;
    }
    void Previous() {
        position_ = position_ > 0 ? position_ - 1
                    : repeat_ == Repeat::kAll && !order_.empty() ? order_.size() - 1 : 0;
    }
    // A song has ended, or could not be played. false = the music is over
    bool SongEnded(bool played) {
        failures_ = played ? 0 : failures_ + 1;
        // The card is gone or damaged: repeating, it would try for ever
        if (failures_ >= std::min<size_t>(order_.size(), 5)) {
            return false;
        }
        return (played && repeat_ == Repeat::kOne) || Next();
    }

    // The present song goes on: the others are put around it
    void SetMode(const Mode& mode) {
        repeat_ = mode.repeat.value_or(repeat_);
        const bool on = mode.shuffle.value_or(shuffle_);
        if (on == shuffle_) {
            return;
        }
        shuffle_ = on;
        if (order_.empty()) {
            return;
        }
        uint32_t current = order_[position_];
        std::sort(order_.begin(), order_.end());
        position_ = std::find(order_.begin(), order_.end(), current) - order_.begin();
        if (on) {
            std::swap(order_[0], order_[position_]);
            position_ = 0;
            Shuffle(1);
        }
    }

    std::string Current() const {
        if (order_.empty()) {
            return "";
        }
        size_t start = order_[position_];
        return songs_.substr(start, songs_.find('\n', start) - start);
    }
    bool empty() const { return order_.empty(); }
    size_t size() const { return order_.size(); }
    size_t position() const { return position_; }
    bool shuffle() const { return shuffle_; }
    Repeat repeat() const { return repeat_; }

private:
    void Shuffle(size_t from) { std::shuffle(order_.begin() + from, order_.end(), std::minstd_rand(random_())); }

    uint32_t (*random_)();
    std::string songs_;
    std::vector<uint32_t> order_;  // where each path starts in songs_
    size_t position_ = 0;
    size_t failures_ = 0;  // in a row
    bool shuffle_ = true;
    Repeat repeat_ = Repeat::kOff;
};

#endif  // PLAYLIST_H_
