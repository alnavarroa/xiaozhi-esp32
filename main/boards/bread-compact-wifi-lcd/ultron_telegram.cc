#include "ultron_telegram.h"

#include "application.h"
#include "assets/lang_config.h"
#include "board.h"
#include "settings.h"

#include <cJSON.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <cctype>
#include <cinttypes>
#include <cstdio>
#include <memory>

#define TAG "UltronTelegram"

namespace ultron {

namespace {

constexpr char kNvsNamespace[] = "ultron_tg";
constexpr size_t kMaxContacts = 10;
constexpr size_t kMaxInbox = 10;
constexpr size_t kMaxTextLength = 400;
constexpr size_t kMaxResponseBytes = 32 * 1024;
constexpr int kLongPollSeconds = 20;
constexpr int kTaskStackSize = 12 * 1024;

using JsonPtr = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>;

// Lowercase and drop Spanish accents so "José" matches "jose".
std::string Normalize(const std::string& in) {
    static const struct {
        const char* from;
        char to;
    } kAccents[] = {{"\xC3\xA1", 'a'}, {"\xC3\xA9", 'e'}, {"\xC3\xAD", 'i'}, {"\xC3\xB3", 'o'},
                    {"\xC3\xBA", 'u'}, {"\xC3\xB1", 'n'}, {"\xC3\x81", 'a'}, {"\xC3\x89", 'e'},
                    {"\xC3\x8D", 'i'}, {"\xC3\x93", 'o'}, {"\xC3\x9A", 'u'}, {"\xC3\x91", 'n'},
                    {"\xC3\xBC", 'u'}};
    std::string out;
    for (size_t i = 0; i < in.size();) {
        bool replaced = false;
        for (auto& a : kAccents) {
            if (in.compare(i, 2, a.from) == 0) {
                out.push_back(a.to);
                i += 2;
                replaced = true;
                break;
            }
        }
        if (!replaced) {
            out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(in[i]))));
            i++;
        }
    }
    return out;
}

std::string Trim(std::string s, size_t max) {
    if (s.size() > max) {
        s.resize(max);
        s += "...";
    }
    return s;
}

}  // namespace

// ---------------------------------------------------------------- setup

bool TelegramBot::IsValidToken(const std::string& token) {
    auto colon = token.find(':');
    if (colon == std::string::npos || colon == 0 || token.size() < 30 || token.size() > kTokenMaxLength) {
        return false;
    }
    for (size_t i = 0; i < colon; i++) {
        if (!std::isdigit(static_cast<unsigned char>(token[i]))) {
            return false;
        }
    }
    for (size_t i = colon + 1; i < token.size(); i++) {
        char c = token[i];
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '-') {
            return false;
        }
    }
    return true;
}

bool TelegramBot::HasToken() {
    Settings settings(kNvsNamespace, false);
    return !settings.GetString("token").empty();
}

bool TelegramBot::SaveToken(const std::string& token) {
    if (!token.empty() && !IsValidToken(token)) {
        return false;
    }
    {
        Settings settings(kNvsNamespace, true);
        settings.SetString("token", token);
    }
    std::lock_guard<std::mutex> lock(mutex_);
    token_ = token;
    offset_ = 0;
    if (!token_.empty()) {
        StartTaskLocked();
    }
    return true;
}

void TelegramBot::Start() {
    std::lock_guard<std::mutex> lock(mutex_);
    Settings settings(kNvsNamespace, false);
    token_ = settings.GetString("token");
    std::string stored = settings.GetString("contacts");
    JsonPtr root(cJSON_Parse(stored.c_str()), cJSON_Delete);
    if (cJSON_IsArray(root.get())) {
        cJSON* item = nullptr;
        cJSON_ArrayForEach(item, root.get()) {
            cJSON* name = cJSON_GetObjectItem(item, "n");
            cJSON* id = cJSON_GetObjectItem(item, "i");
            if (cJSON_IsString(name) && cJSON_IsNumber(id)) {
                contacts_.push_back({name->valuestring, static_cast<int64_t>(id->valuedouble)});
            }
        }
    }
    ESP_LOGI(TAG, "Configured: %s, %u contacts", token_.empty() ? "no" : "yes", (unsigned)contacts_.size());
    if (!token_.empty()) {
        StartTaskLocked();
    }
}

bool TelegramBot::IsConfigured() {
    std::lock_guard<std::mutex> lock(mutex_);
    return !token_.empty();
}

void TelegramBot::StartTaskLocked() {
    if (task_started_) {
        return;
    }
    // PSRAM stack: this task must never touch NVS/flash itself (see PersistContactsLocked).
    auto* stack = static_cast<StackType_t*>(heap_caps_malloc(kTaskStackSize, MALLOC_CAP_SPIRAM));
    auto* tcb = static_cast<StaticTask_t*>(heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL));
    if (stack == nullptr || tcb == nullptr) {
        heap_caps_free(stack);
        heap_caps_free(tcb);
        ESP_LOGE(TAG, "Could not start polling task");
        return;
    }
    xTaskCreateStaticPinnedToCore([](void* arg) { static_cast<TelegramBot*>(arg)->PollTask(); }, "telegram",
                                  kTaskStackSize, this, 2, stack, tcb, 1);
    task_started_ = true;
}

void TelegramBot::PersistContactsLocked() {
    JsonPtr root(cJSON_CreateArray(), cJSON_Delete);
    for (auto& c : contacts_) {
        cJSON* item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "n", c.name.c_str());
        cJSON_AddNumberToObject(item, "i", static_cast<double>(c.chat_id));
        cJSON_AddItemToArray(root.get(), item);
    }
    char* text = cJSON_PrintUnformatted(root.get());
    std::string json = text ? text : "[]";
    cJSON_free(text);
    // NVS writes must happen on the main task (internal-RAM stack).
    Application::GetInstance().Schedule([json]() {
        Settings settings(kNvsNamespace, true);
        settings.SetString("contacts", json);
    });
}

// ---------------------------------------------------------------- HTTP

std::expected<std::string, std::string> TelegramBot::Api(const std::string& method, const std::string& json_body,
                                                         int timeout_ms) {
    std::string token;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        token = token_;
    }
    if (token.empty()) {
        return std::unexpected("Telegram is not configured (no bot token)");
    }
    auto network = Board::GetInstance().GetNetwork();
    auto http = network ? network->CreateHttp(6) : nullptr;
    if (!http) {
        return std::unexpected("Network unavailable");
    }
    http->SetTimeout(timeout_ms);
    http->SetHeader("Content-Type", "application/json");
    http->SetContent(std::string(json_body));
    if (auto opened = http->Open("POST", "https://api.telegram.org/bot" + token + "/" + method); !opened) {
        return std::unexpected("Could not connect to Telegram: " + opened.error().ToString());
    }
    auto status = http->GetStatusCode();
    std::string body = http->ReadAll();
    http->Close();
    if (!status) {
        return std::unexpected("No response from Telegram");
    }
    if (*status == 401 || *status == 404) {
        return std::unexpected("Telegram rejected the bot token");
    }
    if (*status != 200) {
        return std::unexpected("Telegram returned HTTP " + std::to_string(*status));
    }
    if (body.size() > kMaxResponseBytes) {
        return std::unexpected("Telegram response too large");
    }
    return body;
}

// ---------------------------------------------------------------- sending

std::expected<std::string, std::string> TelegramBot::Send(const std::string& to, const std::string& text) {
    if (text.empty()) {
        return std::unexpected("Empty message");
    }
    std::vector<Contact> targets;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (contacts_.empty()) {
            return std::unexpected(
                "No contacts yet: each person must open the bot in Telegram and send /start");
        }
        std::string wanted = Normalize(to);
        bool everyone = wanted.empty() || wanted == "todos" || wanted == "todos los contactos" || wanted == "all";
        for (auto& c : contacts_) {
            std::string name = Normalize(c.name);
            if (everyone || name == wanted || name.find(wanted) != std::string::npos ||
                wanted.find(name) != std::string::npos) {
                targets.push_back(c);
            }
        }
        if (targets.empty()) {
            std::string names;
            for (auto& c : contacts_) {
                names += (names.empty() ? "" : ", ") + c.name;
            }
            return std::unexpected("Unknown contact '" + to + "'. Known contacts: " + names);
        }
    }

    std::string sent_to;
    for (auto& t : targets) {
        JsonPtr body(cJSON_CreateObject(), cJSON_Delete);
        cJSON_AddNumberToObject(body.get(), "chat_id", static_cast<double>(t.chat_id));
        std::string full = "\xF0\x9F\xA4\x96 Ultron: " + Trim(text, 3000);  // robot emoji
        cJSON_AddStringToObject(body.get(), "text", full.c_str());
        char* json = cJSON_PrintUnformatted(body.get());
        std::string payload = json ? json : "{}";
        cJSON_free(json);
        auto result = Api("sendMessage", payload, 10000);
        if (!result) {
            return std::unexpected(result.error());
        }
        sent_to += (sent_to.empty() ? "" : ", ") + t.name;
    }
    ESP_LOGI(TAG, "Sent to %s", sent_to.c_str());
    return "Mensaje enviado a " + sent_to;
}

std::string TelegramBot::ListContacts() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (token_.empty()) {
        return "Telegram no esta configurado todavia.";
    }
    if (contacts_.empty()) {
        return "No hay contactos. Cada persona debe abrir el bot en Telegram y enviarle /start.";
    }
    std::string out = "Contactos de Telegram: ";
    for (size_t i = 0; i < contacts_.size(); i++) {
        out += (i ? ", " : "") + contacts_[i].name;
    }
    return out;
}

std::string TelegramBot::ReadMessages() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (inbox_.empty()) {
        return "No hay mensajes nuevos de Telegram.";
    }
    std::string out = "Ultimos mensajes de Telegram:\n";
    for (auto& m : inbox_) {
        out += "- " + m.from + ": " + m.text + "\n";
        m.announced = true;
    }
    inbox_.clear();
    return out;
}

// ---------------------------------------------------------------- receiving

void TelegramBot::HandleMessage(int64_t chat_id, const std::string& name, const std::string& text) {
    bool is_start = text.rfind("/start", 0) == 0;
    bool new_contact = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        bool known = false;
        for (auto& c : contacts_) {
            if (c.chat_id == chat_id) {
                known = true;
                if (c.name != name && !name.empty()) {
                    c.name = name;
                    PersistContactsLocked();
                }
            }
        }
        if (!known && contacts_.size() < kMaxContacts) {
            contacts_.push_back({name.empty() ? "Contacto" : name, chat_id});
            PersistContactsLocked();
            new_contact = true;
        }
        if (!is_start && (known || new_contact)) {
            if (inbox_.size() >= kMaxInbox) {
                inbox_.pop_front();
            }
            inbox_.push_back({name, chat_id, Trim(text, kMaxTextLength), false});
        }
    }
    if (is_start || new_contact) {
        JsonPtr body(cJSON_CreateObject(), cJSON_Delete);
        cJSON_AddNumberToObject(body.get(), "chat_id", static_cast<double>(chat_id));
        std::string greeting = "\xF0\x9F\xA4\x96 Hola " + name +
                               ", ya estas conectado con Ultron. Te puedo mandar mensajes y leer los tuyos en voz alta.";
        cJSON_AddStringToObject(body.get(), "text", greeting.c_str());
        char* json = cJSON_PrintUnformatted(body.get());
        std::string payload = json ? json : "{}";
        cJSON_free(json);
        Api("sendMessage", payload, 10000);
        ESP_LOGI(TAG, "Contact registered: %s", name.c_str());
    }
}

bool TelegramBot::PollOnce() {
    int64_t offset;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        offset = offset_;
    }
    char body[160];
    snprintf(body, sizeof(body),
             "{\"offset\":%" PRId64 ",\"timeout\":%d,\"limit\":5,\"allowed_updates\":[\"message\"]}", offset,
             kLongPollSeconds);
    auto response = Api("getUpdates", body, (kLongPollSeconds + 15) * 1000);
    if (!response) {
        ESP_LOGW(TAG, "Poll failed: %s", response.error().c_str());
        return false;
    }
    JsonPtr root(cJSON_Parse(response->c_str()), cJSON_Delete);
    cJSON* result = root ? cJSON_GetObjectItem(root.get(), "result") : nullptr;
    if (!cJSON_IsArray(result)) {
        return false;
    }
    cJSON* update = nullptr;
    cJSON_ArrayForEach(update, result) {
        cJSON* update_id = cJSON_GetObjectItem(update, "update_id");
        if (cJSON_IsNumber(update_id)) {
            std::lock_guard<std::mutex> lock(mutex_);
            offset_ = static_cast<int64_t>(update_id->valuedouble) + 1;
        }
        cJSON* message = cJSON_GetObjectItem(update, "message");
        cJSON* chat = message ? cJSON_GetObjectItem(message, "chat") : nullptr;
        cJSON* chat_id = chat ? cJSON_GetObjectItem(chat, "id") : nullptr;
        cJSON* type = chat ? cJSON_GetObjectItem(chat, "type") : nullptr;
        if (!cJSON_IsNumber(chat_id) || !cJSON_IsString(type) || std::string(type->valuestring) != "private") {
            continue;  // only one-to-one chats
        }
        cJSON* from = cJSON_GetObjectItem(message, "from");
        cJSON* first = from ? cJSON_GetObjectItem(from, "first_name") : nullptr;
        std::string name = cJSON_IsString(first) ? first->valuestring : "";
        cJSON* text = cJSON_GetObjectItem(message, "text");
        std::string content;
        if (cJSON_IsString(text)) {
            content = text->valuestring;
        } else if (cJSON_GetObjectItem(message, "voice")) {
            content = "(envio un mensaje de voz, que todavia no puedo reproducir)";
        } else if (cJSON_GetObjectItem(message, "photo")) {
            content = "(envio una foto)";
        } else {
            content = "(envio algo que no es texto)";
        }
        HandleMessage(static_cast<int64_t>(chat_id->valuedouble), name, content);
    }
    return true;
}

void TelegramBot::AnnounceIfIdle() {
    auto& app = Application::GetInstance();
    if (app.GetDeviceState() != kDeviceStateIdle) {
        return;  // announce when the current conversation ends
    }
    std::string prompt;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& m : inbox_) {
            if (!m.announced) {
                prompt += (prompt.empty() ? "" : " Y tambien de ") + m.from + ": \"" + m.text + "\".";
                m.announced = true;
            }
        }
    }
    if (prompt.empty()) {
        return;
    }
    ESP_LOGI(TAG, "Announcing new message");
    app.PlaySound(Lang::Sounds::OGG_POPUP);
    // Start a conversation as if the user had asked Ultron to read the message.
    app.WakeWordInvoke("Llego un mensaje de Telegram de " + prompt +
                       " Leemelo en voz alta y preguntame si quiero responder.");
}

void TelegramBot::PollTask() {
    int backoff_s = 5;
    while (true) {
        if (!IsConfigured() || Application::GetInstance().GetDeviceState() != kDeviceStateIdle) {
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }
        if (PollOnce()) {
            backoff_s = 5;
            AnnounceIfIdle();
            vTaskDelay(pdMS_TO_TICKS(500));
        } else {
            vTaskDelay(pdMS_TO_TICKS(backoff_s * 1000));
            backoff_s = backoff_s < 60 ? backoff_s * 2 : 60;
        }
    }
}

}  // namespace ultron
