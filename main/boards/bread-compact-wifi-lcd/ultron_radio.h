// Ultron internet radio: finds a station on radio-browser.info and streams it
// (MP3 / AAC) through the normal audio playback queue while the device is idle.
// Talking to Ultron pauses the radio; it resumes when the conversation ends.
#pragma once

#include <atomic>
#include <expected>
#include <memory>
#include <mutex>
#include <string>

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

    struct Session;

private:
    RadioPlayer() = default;

    struct Station {
        std::string name;
        std::string url;
        bool aac = false;
    };

    std::mutex mutex_;
    Station station_;
    std::shared_ptr<Session> session_;
    std::atomic<bool> want_play_{false};
    std::atomic<uint32_t> station_generation_{0};
    std::atomic<bool> close_chat_pending_{false};
    bool tasks_started_ = false;

    void StartTasks();
    void ReaderTask();
    void DecoderTask();
    bool StreamOnce(const Station& station, uint32_t generation);
    bool ShouldKeepStreaming(uint32_t generation);
    std::shared_ptr<Session> CurrentSession();

    static std::expected<Station, std::string> Search(const std::string& query);
};

}  // namespace ultron
