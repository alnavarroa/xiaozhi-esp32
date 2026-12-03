#include "ultron_wiki.h"

#include "board.h"

#include <cJSON.h>
#include <esp_log.h>

#include <cctype>
#include <cstdio>
#include <memory>

#define TAG "UltronWiki"

namespace ultron {

namespace {

constexpr size_t kMaxResponseBytes = 32 * 1024;

std::string UrlEncode(const std::string& text) {
    std::string out;
    char buf[4];
    for (unsigned char c : text) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            snprintf(buf, sizeof(buf), "%%%02X", c);
            out += buf;
        }
    }
    return out;
}

}  // namespace

std::expected<std::string, std::string> SearchWikipedia(const std::string& query) {
    if (query.empty()) {
        return std::unexpected("Empty query");
    }
    // One request: search, take the best match and return its plain-text intro.
    std::string url =
        "https://es.wikipedia.org/w/api.php?action=query&format=json&formatversion=2&redirects=1"
        "&generator=search&gsrlimit=1&prop=extracts&exintro=1&explaintext=1&exchars=1500&gsrsearch=" +
        UrlEncode(query);

    auto network = Board::GetInstance().GetNetwork();
    auto http = network ? network->CreateHttp(3) : nullptr;
    if (!http) {
        return std::unexpected("Network unavailable");
    }
    http->SetTimeout(10000);
    // Wikimedia asks API clients to identify themselves.
    http->SetHeader("User-Agent", "UltronDeskBot/1.0 (https://github.com/alnavarroa/xiaozhi-esp32)");
    if (auto opened = http->Open("GET", url); !opened) {
        return std::unexpected("Could not connect: " + opened.error().ToString());
    }
    auto status = http->GetStatusCode();
    if (!status || *status != 200) {
        http->Close();
        return std::unexpected("Wikipedia returned HTTP " + std::to_string(status ? *status : -1));
    }
    std::string body = http->ReadAll();
    http->Close();
    if (body.size() > kMaxResponseBytes) {
        return std::unexpected("Response too large");
    }

    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_Parse(body.c_str()), cJSON_Delete);
    cJSON* query_obj = root ? cJSON_GetObjectItem(root.get(), "query") : nullptr;
    cJSON* pages = query_obj ? cJSON_GetObjectItem(query_obj, "pages") : nullptr;
    cJSON* page = cJSON_IsArray(pages) ? cJSON_GetArrayItem(pages, 0) : nullptr;
    cJSON* title = page ? cJSON_GetObjectItem(page, "title") : nullptr;
    cJSON* extract = page ? cJSON_GetObjectItem(page, "extract") : nullptr;
    if (!cJSON_IsString(title) || !cJSON_IsString(extract) || extract->valuestring[0] == '\0') {
        return std::unexpected("Nothing found on Wikipedia for: " + query);
    }
    ESP_LOGI(TAG, "Found: %s", title->valuestring);
    return std::string(title->valuestring) + " (Wikipedia): " + extract->valuestring;
}

}  // namespace ultron
