#ifndef MICRO_WAKE_WORD_H
#define MICRO_WAKE_WORD_H

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include <frontend.h>
#include <tensorflow/lite/micro/micro_interpreter.h>
#include <tensorflow/lite/micro/micro_mutable_op_resolver.h>

// Runs a model trained with microWakeWord (github.com/kahrendt/microWakeWord): every 10 ms of
// 16 kHz mono audio become 40 features, and the model turns them into the probability that the
// word has just been said.
class MicroWakeWord {
public:
    // window: how many consecutive probabilities are averaged
    bool Initialize(const uint8_t* model, size_t window);
    // The average (0-255) from which the word counts as said
    void SetCutoff(uint8_t cutoff) { cutoff_ = cutoff; }
    // True when the word has just been said
    bool Feed(const int16_t* data, size_t samples);
    // Forgets the audio heard so far: to be called when listening starts again
    void Reset();

private:
    static constexpr int kFeatures = 40;
    static constexpr int kSettleFrames = 100;  // 1 s: the features adapt to the noise of the room

    FrontendState frontend_ = {};
    tflite::MicroMutableOpResolver<20> ops_;
    std::unique_ptr<tflite::MicroInterpreter> interpreter_;
    std::vector<uint8_t> recent_;
    size_t next_ = 0;
    int stride_ = 1;
    int frames_ = 0;  // features written in the model's input so far
    int settling_ = kSettleFrames;
    uint8_t cutoff_ = 255;
    uint8_t probability_ = 0;
    uint8_t peak_ = 0;  // of the sound being heard, for the log
};

#endif
