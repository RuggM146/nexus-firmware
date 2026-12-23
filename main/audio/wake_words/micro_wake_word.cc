#include "micro_wake_word.h"
#include "application.h"

#include <algorithm>
#include <numeric>

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <frontend_util.h>
#include <tensorflow/lite/micro/micro_allocator.h>
#include <tensorflow/lite/micro/micro_resource_variable.h>
#include <tensorflow/lite/micro/schema/schema_generated.h>

#define TAG "MicroWakeWord"

static constexpr size_t kArenaSize = 64 * 1024;
static constexpr size_t kVariablesArenaSize = 1024;
static constexpr uint8_t kCutoffOverItself = 230;  // 90%

bool MicroWakeWord::Initialize(const uint8_t* model_data, size_t window) {
    // The settings every microWakeWord model is trained with
    FrontendConfig config = {};
    config.window.size_ms = 30;
    config.window.step_size_ms = 10;
    config.filterbank.num_channels = kFeatures;
    config.filterbank.lower_band_limit = 125.0;
    config.filterbank.upper_band_limit = 7500.0;
    config.noise_reduction.smoothing_bits = 10;
    config.noise_reduction.even_smoothing = 0.025;
    config.noise_reduction.odd_smoothing = 0.06;
    config.noise_reduction.min_signal_remaining = 0.05;
    config.pcan_gain_control.enable_pcan = 1;
    config.pcan_gain_control.strength = 0.95;
    config.pcan_gain_control.offset = 80.0;
    config.pcan_gain_control.gain_bits = 21;
    config.log_scale.enable_log = 1;
    config.log_scale.scale_shift = 6;
    if (!FrontendPopulateState(&config, &frontend_, 16000)) {
        ESP_LOGE(TAG, "No memory for the audio features");
        return false;
    }

    const tflite::Model* model = tflite::GetModel(model_data);
    if (model->version() != TFLITE_SCHEMA_VERSION) {
        ESP_LOGE(TAG, "Unknown model version: %d", (int)model->version());
        return false;
    }
    ops_.AddCallOnce();
    ops_.AddVarHandle();
    ops_.AddReshape();
    ops_.AddReadVariable();
    ops_.AddStridedSlice();
    ops_.AddConcatenation();
    ops_.AddAssignVariable();
    ops_.AddConv2D();
    ops_.AddMul();
    ops_.AddAdd();
    ops_.AddMean();
    ops_.AddFullyConnected();
    ops_.AddLogistic();
    ops_.AddQuantize();
    ops_.AddDepthwiseConv2D();
    ops_.AddAveragePool2D();
    ops_.AddMaxPool2D();
    ops_.AddPad();
    ops_.AddPack();
    ops_.AddSplitV();

    // Never freed: the detector lives as long as the device is on
    auto arena = static_cast<uint8_t*>(heap_caps_aligned_alloc(16, kArenaSize, MALLOC_CAP_SPIRAM));
    auto variables_arena =
        static_cast<uint8_t*>(heap_caps_aligned_alloc(16, kVariablesArenaSize, MALLOC_CAP_INTERNAL));
    if (arena == nullptr || variables_arena == nullptr) {
        ESP_LOGE(TAG, "No memory for the model");
        return false;
    }
    auto allocator = tflite::MicroAllocator::Create(variables_arena, kVariablesArenaSize);
    auto variables = tflite::MicroResourceVariables::Create(allocator, 20);
    interpreter_ =
        std::make_unique<tflite::MicroInterpreter>(model, ops_, arena, kArenaSize, variables);
    if (interpreter_->AllocateTensors() != kTfLiteOk) {
        ESP_LOGE(TAG, "The model does not fit in memory");
        interpreter_.reset();
        return false;
    }
    const TfLiteTensor* input = interpreter_->input(0);
    const TfLiteTensor* output = interpreter_->output(0);
    if (input->type != kTfLiteInt8 || input->dims->size != 3 || input->dims->data[2] != kFeatures ||
        output->type != kTfLiteUInt8) {
        ESP_LOGE(TAG, "Not a microWakeWord model");
        interpreter_.reset();
        return false;
    }
    stride_ = input->dims->data[1];
    recent_.assign(window, 0);
    ESP_LOGI(TAG, "Model ready: %u bytes of memory, one answer every %d ms",
             (unsigned)interpreter_->arena_used_bytes(), stride_ * 10);
    return true;
}

void MicroWakeWord::Reset() {
    std::fill(recent_.begin(), recent_.end(), 0);
    settling_ = kSettleFrames;
}

bool MicroWakeWord::Feed(const int16_t* data, size_t samples) {
    bool said = false;
    while (interpreter_ != nullptr && samples > 0) {
        size_t read = 0;
        FrontendOutput features = FrontendProcessSamples(&frontend_, data, samples, &read);
        data += read;
        samples -= read;
        if (features.size == 0) {
            continue;
        }

        // From the 0-670 of the features to the int8 the model was quantized for
        int8_t* input = interpreter_->input(0)->data.int8 + frames_ * kFeatures;
        for (size_t i = 0; i < features.size; ++i) {
            input[i] = std::clamp((features.values[i] * 256 + 333) / 666 - 128, -128, 127);
        }
        if (settling_ > 0) {
            --settling_;
        }
        if (++frames_ < stride_) {
            continue;
        }
        frames_ = 0;
        if (interpreter_->Invoke() != kTfLiteOk) {
            ESP_LOGE(TAG, "The model failed");
            return false;
        }
        recent_[next_] = interpreter_->output(0)->data.uint8[0];
        next_ = (next_ + 1) % recent_.size();
        probability_ = std::accumulate(recent_.begin(), recent_.end(), 0) / recent_.size();
        peak_ = std::max(peak_, probability_);
        // Over an alarm the word is harder to hear, and a mistake only stops the alarm. Over the
        // board's own voice or music a mistake cuts them off.
        const auto state = Application::GetInstance().GetDeviceState();
        const bool over_itself = state == kDeviceStateSpeaking || state == kDeviceStateNotifying;
        const uint8_t cutoff = Application::alarm_ringing ? 128
                               : over_itself ? std::max(cutoff_, kCutoffOverItself) : cutoff_;
        if (settling_ == 0 && probability_ >= cutoff) {
            said = true;
            ESP_LOGI(TAG, "Heard%s at %d%%, from %d%%", over_itself ? " over its own sound" : "",
                     probability_ * 100 / 255, cutoff * 100 / 255);
            Reset();
        }
        if (probability_ < 13 && peak_ > 0) {  // the sound is over: note what came near the word
            if (peak_ >= 77) {
                ESP_LOGI(TAG, "%s: %d%%", said || peak_ >= cutoff_ ? "Heard" : "Not enough", peak_ * 100 / 255);
            }
            peak_ = 0;
        }
    }
    return said;
}
