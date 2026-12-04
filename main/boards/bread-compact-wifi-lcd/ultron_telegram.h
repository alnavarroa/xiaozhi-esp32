// Ultron Telegram bot: send messages to family contacts by voice and announce incoming ones.
// Contacts are learned automatically when someone writes /start to the bot.
// The bot token is entered in the WiFi settings portal (never stored in the source code).
#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <expected>
#include <mutex>
#include <string>
#include <vector>

namespace ultron {

class TelegramBot {
public:
    static TelegramBot& GetInstance() {
        static TelegramBot instance;
        return instance;
    }

    static constexpr size_t kTokenMaxLength = 64;

    // Reads the token and contacts from NVS and starts polling. Call once from the main task.
    void Start();
    bool IsConfigured();

    // Token management for the settings portal (runs in the portal's task).
    static bool HasToken();
    static bool IsValidToken(const std::string& token);
    // Empty token disables the bot.
    bool SaveToken(const std::string& token);

    // Blocking network call (MCP tool callback). `to` = contact name or "todos".
    std::expected<std::string, std::string> Send(const std::string& to, const std::string& text);
    std::string ListContacts();
    // Returns the last received messages (and marks them read).
    std::string ReadMessages();

private:
    struct Contact {
        std::string name;
        int64_t chat_id = 0;
    };
    struct Message {
        std::string from;
        int64_t chat_id = 0;
        std::string text;
        bool announced = false;
    };

    TelegramBot() = default;

    std::mutex mutex_;
    std::string token_;
    std::vector<Contact> contacts_;
    std::deque<Message> inbox_;
    int64_t offset_ = 0;
    bool task_started_ = false;

    void StartTaskLocked();
    void PollTask();
    bool PollOnce();
    void HandleMessage(int64_t chat_id, const std::string& name, const std::string& text);
    void AnnounceIfIdle();
    void PersistContactsLocked();
    std::expected<std::string, std::string> Api(const std::string& method, const std::string& json_body,
                                                int timeout_ms);
};

}  // namespace ultron
