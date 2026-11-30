#include "ultron_news.h"

#include "board.h"

#include <esp_log.h>

#include <cctype>
#include <cstdio>
#include <vector>

#define TAG "UltronNews"

namespace ultron {

namespace {

constexpr size_t kReadChunk = 2048;
constexpr size_t kMaxBytes = 512 * 1024;  // never read more than this from the feed
constexpr size_t kMaxTitle = 200;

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

void ReplaceAll(std::string& s, const std::string& from, const std::string& to) {
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
}

std::string CleanTitle(std::string t) {
    if (t.rfind("<![CDATA[", 0) == 0) {
        t = t.substr(9);
        auto end = t.rfind("]]>");
        if (end != std::string::npos) {
            t.resize(end);
        }
    }
    ReplaceAll(t, "&quot;", "\"");
    ReplaceAll(t, "&#39;", "'");
    ReplaceAll(t, "&apos;", "'");
    ReplaceAll(t, "&lt;", "<");
    ReplaceAll(t, "&gt;", ">");
    ReplaceAll(t, "&amp;", "&");
    // Google News titles end in " - Source": turn that into " (Source)".
    auto dash = t.rfind(" - ");
    if (dash != std::string::npos && dash > 0) {
        t = t.substr(0, dash) + " (" + t.substr(dash + 3) + ")";
    }
    if (t.size() > kMaxTitle) {
        t.resize(kMaxTitle);
        t += "...";
    }
    return t;
}

}  // namespace

std::expected<std::string, std::string> FetchNews(const std::string& topic, int count) {
    if (count < 1) {
        count = 1;
    }
    if (count > 10) {
        count = 10;
    }
    std::string url;
    if (topic.empty()) {
        url = "https://news.google.com/rss?hl=es-419&gl=CL&ceid=CL:es-419";
    } else {
        url = "https://news.google.com/rss/search?q=" + UrlEncode(topic + " when:1d") +
              "&hl=es-419&gl=CL&ceid=CL:es-419";
    }

    auto network = Board::GetInstance().GetNetwork();
    auto http = network ? network->CreateHttp(3) : nullptr;
    if (!http) {
        return std::unexpected("Network unavailable");
    }
    http->SetTimeout(10000);
    http->SetHeader("User-Agent", "Mozilla/5.0 (Ultron xiaozhi-esp32)");
    if (auto opened = http->Open("GET", url); !opened) {
        return std::unexpected("Could not connect: " + opened.error().ToString());
    }
    auto status = http->GetStatusCode();
    if (!status || *status != 200) {
        http->Close();
        return std::unexpected("News service returned HTTP " + std::to_string(status ? *status : -1));
    }

    // Stream-parse the RSS: only the <title> of each <item> is kept.
    std::vector<std::string> titles;
    std::string buf;
    std::vector<char> chunk(kReadChunk);
    size_t total = 0;
    while (static_cast<int>(titles.size()) < count && total < kMaxBytes) {
        auto n = http->Read(chunk.data(), chunk.size());
        if (!n || *n <= 0) {
            break;
        }
        total += *n;
        buf.append(chunk.data(), *n);
        while (static_cast<int>(titles.size()) < count) {
            auto item = buf.find("<item>");
            if (item == std::string::npos) {
                // keep a small tail in case "<item>" is split between chunks
                if (buf.size() > 16) {
                    buf.erase(0, buf.size() - 16);
                }
                break;
            }
            auto start = buf.find("<title>", item);
            auto end = start == std::string::npos ? std::string::npos : buf.find("</title>", start);
            if (end == std::string::npos) {
                buf.erase(0, item);  // wait for the rest of this item
                if (buf.size() > 8 * 1024) {
                    buf.clear();  // malformed; skip
                }
                break;
            }
            titles.push_back(CleanTitle(buf.substr(start + 7, end - start - 7)));
            buf.erase(0, end + 8);
        }
    }
    http->Close();

    if (titles.empty()) {
        return std::unexpected("No news found" + (topic.empty() ? std::string() : " about " + topic));
    }
    std::string result = topic.empty() ? "Titulares de hoy en Chile:\n" : "Noticias de hoy sobre " + topic + ":\n";
    for (size_t i = 0; i < titles.size(); i++) {
        result += std::to_string(i + 1) + ". " + titles[i] + "\n";
    }
    ESP_LOGI(TAG, "%u headlines", (unsigned)titles.size());
    return result;
}

}  // namespace ultron
