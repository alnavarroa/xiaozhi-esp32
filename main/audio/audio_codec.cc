#include "audio_codec.h"
#include <cmath>
#include "board.h"
#include "settings.h"

#include <esp_log.h>
#include <cstring>
#include <driver/i2s_common.h>

#define TAG "AudioCodec"

AudioCodec::AudioCodec() {
}

AudioCodec::~AudioCodec() {
}

// Ultron robot voice: ring modulator applied right before the samples reach I2S.
static volatile bool s_robot_voice = false;
static volatile float s_robot_freq = 45.0f;
static volatile float s_robot_mix = 0.8f;

void AudioCodec::SetRobotVoice(bool enabled, float frequency_hz, float mix) {
    s_robot_freq = frequency_hz;
    s_robot_mix = mix;
    s_robot_voice = enabled;
}

bool AudioCodec::IsRobotVoiceEnabled() {
    return s_robot_voice;
}

void AudioCodec::OutputData(std::vector<int16_t>& data) {
    if (s_robot_voice && output_sample_rate_ > 0) {
        static float phase = 0.0f;
        const float mix = s_robot_mix;
        const float step = 2.0f * 3.14159265f * s_robot_freq / output_sample_rate_;
        for (auto& sample : data) {
            float carrier = sinf(phase);
            sample = (int16_t)(sample * ((1.0f - mix) + mix * carrier));
            phase += step;
            if (phase > 6.2831853f) {
                phase -= 6.2831853f;
            }
        }
    }
    Write(data.data(), data.size());
}

bool AudioCodec::InputData(std::vector<int16_t>& data) {
    int samples = Read(data.data(), data.size());
    if (samples > 0) {
        return true;
    }
    return false;
}

void AudioCodec::Start() {
    Settings settings("audio", false);
    output_volume_ = settings.GetInt("output_volume", output_volume_);
    if (output_volume_ <= 0) {
        ESP_LOGW(TAG, "Output volume value (%d) is too small, setting to default (10)", output_volume_);
        output_volume_ = 10;
    }

    ESP_LOGI(TAG, "Audio codec started");
}

void AudioCodec::SetOutputVolume(int volume) {
    output_volume_ = volume;
    ESP_LOGI(TAG, "Set output volume to %d", output_volume_);
    
    Settings settings("audio", true);
    settings.SetInt("output_volume", output_volume_);
}

void AudioCodec::SetInputGain(float gain) {
    input_gain_ = gain;
    ESP_LOGI(TAG, "Set input gain to %.1f", input_gain_);
}

void AudioCodec::EnableInput(bool enable) {
    if (enable == input_enabled_) {
        return;
    }
    input_enabled_ = enable;
    ESP_LOGI(TAG, "Set input enable to %s", enable ? "true" : "false");
}

void AudioCodec::EnableOutput(bool enable) {
    if (enable == output_enabled_) {
        return;
    }
    output_enabled_ = enable;
    ESP_LOGI(TAG, "Set output enable to %s", enable ? "true" : "false");
}
