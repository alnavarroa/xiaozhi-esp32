// Ultron internet radio: finds a station on radio-browser.info and streams it
// (MP3 / AAC) through the normal audio playback queue while the device is idle.
// Talking to Ultron pauses the radio; it resumes when the conversation ends.
#pragma once

#include <atomic>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

namespace ultron {

class RadioPlayer {
public:
    static RadioPlayer& GetInstance() {
        static RadioPlayer instance;
        return instance;
    }

    // Look up a station by name and start it. Returns the station's name.
    // Blocking network call: run it from the MCP tool callback, not from audio tasks.
    std::expected<std::string, std::string> Play(const std::string& query);
    void Stop();
    bool IsOn() const { return want_play_.load(); }
    std::string CurrentStation();

    // True while music is actually coming out of the speaker.
    bool IsPlaying() const { return playing_.load(); }
    // Called (from the decoder task) when playback starts or stops.
    void SetPlayingCallback(std::function<void(bool)> callback) { playing_callback_ = std::move(callback); }
    // Block until the stream is closed (it stops by itself when the device leaves idle).
    // Frees the network/TLS memory before the conversation channel opens.
    void WaitStopped(int timeout_ms);

    struct Session;

private:
    RadioPlayer() = default;

    struct Station {
        std::string name;
        std::string url;
        bool aac = false;
        int bitrate_kbps = 0;  // 0 = unknown
    };

    std::mutex mutex_;
    Station station_;                 // currently selected candidate
    std::vector<Station> candidates_; // search results, tried in order if one fails
    size_t candidate_index_ = 0;
    std::shared_ptr<Session> session_;
    std::atomic<bool> want_play_{false};
    std::atomic<uint32_t> station_generation_{0};
    std::atomic<bool> close_chat_pending_{false};
    std::atomic<bool> streaming_{false};
    std::atomic<bool> playing_{false};
    std::function<void(bool)> playing_callback_;
    bool tasks_started_ = false;

    void StartTasks();
    void ReaderTask();
    void DecoderTask();
    bool StreamOnce(const Station& station, uint32_t generation, int variant);
    bool ShouldKeepStreaming(uint32_t generation);
    std::shared_ptr<Session> CurrentSession();
    void SetPlaying(bool playing);

    static std::expected<std::vector<Station>, std::string> Search(const std::string& query);
    bool NextCandidate();
};

}  // namespace ultron
