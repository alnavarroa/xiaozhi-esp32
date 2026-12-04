#include "ultron_radio.h"

#include "application.h"
#include "audio_codec.h"
#include "board.h"

#include <http.h>

#include <cJSON.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <freertos/stream_buffer.h>

#include <cctype>
#include <cstring>
#include <vector>

#include "esp_aac_dec.h"
#include "esp_ae_rate_cvt.h"
#include "esp_audio_dec_default.h"
#include "esp_audio_simple_dec.h"
#include "esp_audio_simple_dec_default.h"

#define TAG "UltronRadio"

namespace ultron {

namespace {

constexpr size_t kStreamBufferSize = 128 * 1024;   // compressed audio buffer (PSRAM)
constexpr int kPrebufferSeconds = 3;               // audio buffered before starting
constexpr size_t kMinPrebuffer = 8 * 1024;
constexpr size_t kMaxPrebuffer = 64 * 1024;
constexpr size_t kMaxCandidates = 5;
constexpr int kMaxRedirects = 4;
// Some SHOUTcast servers answer "ICY 200 OK" to non-browser clients, which the HTTP
// client rejects; a browser-like agent gets a normal "HTTP/1.x 200" response.
constexpr char kBrowserUserAgent[] = "Mozilla/5.0 (Linux; Android 13) AppleWebKit/537.36 Chrome/120 Safari/537.36";
// Media-player agent: what most Icecast/SHOUTcast/Triton servers expect from a radio.
constexpr char kPlayerUserAgent[] = "VLC/3.0.20 LibVLC/3.0.20";
constexpr int kVariantsPerStream = 3;

// Triton (streamtheworld) node URLs rotate and drop unknown clients; their official
// redirect service hands out a fresh node for the same mount.
std::string TritonRedirect(const std::string& url) {
    if (url.find("streamtheworld.com") == std::string::npos ||
        url.find("playerservices.streamtheworld.com") != std::string::npos) {
        return "";
    }
    auto scheme_end = url.find("://");
    auto path_start = scheme_end == std::string::npos ? std::string::npos : url.find('/', scheme_end + 3);
    if (path_start == std::string::npos) {
        return "";
    }
    std::string mount = url.substr(path_start + 1);
    auto query = mount.find('?');
    if (query != std::string::npos) {
        mount.resize(query);
    }
    if (mount.empty() || mount.find('/') != std::string::npos) {
        return "";
    }
    return "https://playerservices.streamtheworld.com/api/livestream-redirect/" + mount;
}

size_t PrebufferBytes(int bitrate_kbps) {
    int kbps = bitrate_kbps > 0 ? bitrate_kbps : 128;
    size_t bytes = static_cast<size_t>(kbps) * 1000 / 8 * kPrebufferSeconds;
    return bytes < kMinPrebuffer ? kMinPrebuffer : (bytes > kMaxPrebuffer ? kMaxPrebuffer : bytes);
}
constexpr size_t kReadChunk = 4096;
constexpr size_t kMaxSearchResponse = 64 * 1024;
constexpr int kReaderStackSize = 16 * 1024;  // HTTPS/TLS handshakes need a deep stack
constexpr int kDecoderStackSize = 24 * 1024;  // AAC decoder uses a lot of stack

const char* kSearchHosts[] = {"de1.api.radio-browser.info", "fi1.api.radio-browser.info"};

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

std::string ToUpper(std::string s) {
    for (auto& c : s) {
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    return s;
}

bool IsIdle() {
    return Application::GetInstance().GetDeviceState() == kDeviceStateIdle;
}

// Radio tasks run on PSRAM stacks, so they must never touch flash (NVS, partitions):
// the cache is disabled during flash access and a PSRAM stack would crash the chip.
// Power-save changes are therefore scheduled on the main task.
void SetWifiPerformance(bool performance) {
    Application::GetInstance().Schedule([performance]() {
        if (!performance && Application::GetInstance().GetDeviceState() != kDeviceStateIdle) {
            return;  // a conversation already manages power save
        }
        Board::GetInstance().SetPowerSaveLevel(performance ? PowerSaveLevel::PERFORMANCE
                                                           : PowerSaveLevel::LOW_POWER);
    });
}

TaskHandle_t StartPsramTask(TaskFunction_t fn, const char* name, void* arg, UBaseType_t priority,
                           int stack_size, BaseType_t core) {
    auto* stack = static_cast<StackType_t*>(heap_caps_malloc(stack_size, MALLOC_CAP_SPIRAM));
    auto* tcb = static_cast<StaticTask_t*>(heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL));
    if (stack == nullptr || tcb == nullptr) {
        heap_caps_free(stack);
        heap_caps_free(tcb);
        return nullptr;
    }
    return xTaskCreateStaticPinnedToCore(fn, name, stack_size, arg, priority, stack, tcb, core);
}

}  // namespace

// Compressed audio handed from the reader (network) to the decoder.
struct RadioPlayer::Session {
    StreamBufferHandle_t buffer = nullptr;
    StaticStreamBuffer_t buffer_struct;
    uint8_t* storage = nullptr;
    bool aac = false;
    size_t prebuffer = 48 * 1024;
    std::atomic<bool> stop{false};  // discard everything now (user talking / station change)
    std::atomic<bool> eof{false};   // no more data will arrive; play what is buffered

    bool Init() {
        storage = static_cast<uint8_t*>(heap_caps_malloc(kStreamBufferSize + 1, MALLOC_CAP_SPIRAM));
        if (storage == nullptr) {
            return false;
        }
        buffer = xStreamBufferCreateStatic(kStreamBufferSize, 1, storage, &buffer_struct);
        return buffer != nullptr;
    }

    ~Session() {
        if (buffer != nullptr) {
            vStreamBufferDelete(buffer);
        }
        heap_caps_free(storage);
    }
};

// ---------------------------------------------------------------- search

std::expected<std::vector<RadioPlayer::Station>, std::string> RadioPlayer::Search(const std::string& query) {
    std::vector<Station> found;
    auto network = Board::GetInstance().GetNetwork();
    if (network == nullptr) {
        return std::unexpected("Network unavailable");
    }

    // First try Chilean stations, then worldwide.
    for (const char* country : {"&countrycode=CL", ""}) {
        for (const char* host : kSearchHosts) {
            std::string url = std::string("https://") + host +
                              "/json/stations/search?limit=10&hidebroken=true&order=clickcount&reverse=true"
                              "&name=" +
                              UrlEncode(query) + country;
            auto http = network->CreateHttp(5);
            if (!http) {
                return std::unexpected("Network unavailable");
            }
            http->SetTimeout(8000);
            http->SetHeader("User-Agent", "Ultron/1.0 (xiaozhi-esp32)");
            if (auto opened = http->Open("GET", url); !opened) {
                ESP_LOGW(TAG, "Search on %s failed: %s", host, opened.error().ToString().c_str());
                continue;
            }
            auto status = http->GetStatusCode();
            if (!status || *status != 200) {
                http->Close();
                continue;
            }
            std::string body = http->ReadAll();
            http->Close();
            if (body.size() > kMaxSearchResponse) {
                return std::unexpected("Station list too large");
            }

            std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_Parse(body.c_str()), cJSON_Delete);
            if (!cJSON_IsArray(root.get())) {
                continue;
            }
            // Prefer MP3 (cheapest to decode), then AAC. Skip HLS playlists.
            for (int pass = 0; pass < 2 && found.size() < kMaxCandidates; pass++) {
                cJSON* item = nullptr;
                cJSON_ArrayForEach(item, root.get()) {
                    cJSON* name = cJSON_GetObjectItem(item, "name");
                    cJSON* stream = cJSON_GetObjectItem(item, "url_resolved");
                    cJSON* codec = cJSON_GetObjectItem(item, "codec");
                    cJSON* hls = cJSON_GetObjectItem(item, "hls");
                    if (!cJSON_IsString(stream) || !cJSON_IsString(codec) || stream->valuestring[0] == '\0') {
                        continue;
                    }
                    if (cJSON_IsNumber(hls) && hls->valueint != 0) {
                        continue;
                    }
                    std::string url_str = stream->valuestring;
                    if (url_str.find(".m3u8") != std::string::npos || url_str.find(".pls") != std::string::npos ||
                        url_str.find(".m3u") != std::string::npos) {
                        continue;
                    }
                    std::string codec_str = ToUpper(codec->valuestring);
                    bool is_mp3 = codec_str == "MP3";
                    bool is_aac = codec_str.rfind("AAC", 0) == 0;
                    if ((pass == 0 && !is_mp3) || (pass == 1 && !is_aac)) {
                        continue;
                    }
                    bool duplicate = false;
                    for (auto& f : found) {
                        duplicate = duplicate || f.url == url_str;
                    }
                    if (duplicate) {
                        continue;
                    }
                    cJSON* bitrate = cJSON_GetObjectItem(item, "bitrate");
                    Station station;
                    station.name = cJSON_IsString(name) ? name->valuestring : query;
                    station.url = url_str;
                    station.aac = is_aac;
                    station.bitrate_kbps = cJSON_IsNumber(bitrate) ? bitrate->valueint : 0;
                    ESP_LOGI(TAG, "Candidate %s (%s %d kbps): %s", station.name.c_str(), codec_str.c_str(),
                             station.bitrate_kbps, station.url.c_str());
                    found.push_back(std::move(station));
                    if (found.size() >= kMaxCandidates) {
                        break;
                    }
                }
            }
            break;  // host answered; go to the next country filter only if nothing was found
        }
        if (!found.empty()) {
            return found;
        }
    }
    return std::unexpected("No playable (MP3/AAC, non-HLS) station found for: " + query);
}

// ---------------------------------------------------------------- control

std::expected<std::string, std::string> RadioPlayer::Play(const std::string& query) {
    auto stations = Search(query);
    if (!stations) {
        return std::unexpected(stations.error());
    }
    std::string name;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        candidates_ = std::move(*stations);
        candidate_index_ = 0;
        station_ = candidates_.front();
        name = station_.name;
        if (!tasks_started_) {
            StartTasks();
        }
    }
    station_generation_++;
    close_chat_pending_ = true;
    want_play_ = true;
    return name;
}

bool RadioPlayer::NextCandidate() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (candidate_index_ + 1 >= candidates_.size()) {
        return false;
    }
    candidate_index_++;
    station_ = candidates_[candidate_index_];
    ESP_LOGW(TAG, "Trying next stream for this station: %s", station_.url.c_str());
    return true;
}

void RadioPlayer::Stop() {
    want_play_ = false;
    close_chat_pending_ = false;
    station_generation_++;
}

std::string RadioPlayer::CurrentStation() {
    std::lock_guard<std::mutex> lock(mutex_);
    return want_play_ ? station_.name : "";
}

std::shared_ptr<RadioPlayer::Session> RadioPlayer::CurrentSession() {
    std::lock_guard<std::mutex> lock(mutex_);
    return session_;
}

void RadioPlayer::StartTasks() {
    esp_audio_dec_register_default();
    esp_audio_simple_dec_register_default();
    // Core 0 runs the wake word / AFE; keep the music on core 1.
    auto reader = StartPsramTask([](void* arg) { static_cast<RadioPlayer*>(arg)->ReaderTask(); }, "radio_net",
                                 this, 4, kReaderStackSize, 1);
    auto decoder = StartPsramTask([](void* arg) { static_cast<RadioPlayer*>(arg)->DecoderTask(); },
                                  "radio_dec", this, 5, kDecoderStackSize, 1);
    tasks_started_ = reader != nullptr && decoder != nullptr;
    if (!tasks_started_) {
        ESP_LOGE(TAG, "Failed to start radio tasks");
    }
}

void RadioPlayer::WaitStopped(int timeout_ms) {
    TickType_t start = xTaskGetTickCount();
    while ((streaming_ || playing_) && xTaskGetTickCount() - start < pdMS_TO_TICKS(timeout_ms)) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

void RadioPlayer::SetPlaying(bool playing) {
    if (playing_.exchange(playing) != playing && playing_callback_) {
        playing_callback_(playing);
    }
}

bool RadioPlayer::ShouldKeepStreaming(uint32_t generation) {
    return want_play_ && station_generation_ == generation && IsIdle();
}

// ---------------------------------------------------------------- network reader

void RadioPlayer::ReaderTask() {
    uint32_t last_generation = 0;
    bool saw_speaking = false;
    TickType_t requested_at = 0;
    int failures = 0;
    int variant = 0;

    while (true) {
        if (!want_play_) {
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
        uint32_t generation = station_generation_;
        if (generation != last_generation) {
            last_generation = generation;
            saw_speaking = false;
            requested_at = xTaskGetTickCount();
            failures = 0;
            variant = 0;
        }

        auto& app = Application::GetInstance();
        auto state = app.GetDeviceState();
        if (state != kDeviceStateIdle) {
            // Right after "pon la radio": let Ultron answer, then end the conversation so the
            // music can start (otherwise it keeps listening and would hear the radio).
            if (close_chat_pending_) {
                if (state == kDeviceStateSpeaking) {
                    saw_speaking = true;
                }
                bool waited = xTaskGetTickCount() - requested_at > pdMS_TO_TICKS(10000);
                if (state == kDeviceStateListening && (saw_speaking || waited)) {
                    close_chat_pending_ = false;
                    app.ToggleChatState();
                }
            }
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
        close_chat_pending_ = false;

        Station station;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            station = station_;
        }
        TickType_t started = xTaskGetTickCount();
        streaming_ = true;
        bool ok = StreamOnce(station, generation, variant);
        streaming_ = false;
        if (!ok) {
            bool played_a_while = xTaskGetTickCount() - started > pdMS_TO_TICKS(30000);
            if (!played_a_while) {
                // Never really worked: try another way to open this stream, then the next
                // search result.
                if (++variant < kVariantsPerStream) {
                    continue;
                }
                variant = 0;
                if (NextCandidate()) {
                    continue;
                }
            }
            // A stream that played for a while and dropped is not a hard failure.
            failures = played_a_while ? 1 : failures + 1;
            if (failures >= 3) {
                ESP_LOGE(TAG, "Giving up on %s", station.name.c_str());
                Stop();
                continue;
            }
            vTaskDelay(pdMS_TO_TICKS(2000));
        }
    }
}

bool RadioPlayer::StreamOnce(const Station& station, uint32_t generation, int variant) {
    auto session = std::make_shared<Session>();
    if (!session->Init()) {
        ESP_LOGE(TAG, "Not enough PSRAM for the stream buffer");
        return false;
    }
    session->aac = station.aac;

    auto network = Board::GetInstance().GetNetwork();
    if (network == nullptr) {
        return false;
    }
    std::unique_ptr<Http> http;
    std::string url = station.url;
    // variant 0: media-player agent (via Triton's redirect service when applicable)
    // variant 1: browser agent, variant 2: media-player agent on the original URL
    const char* user_agent = variant == 1 ? kBrowserUserAgent : kPlayerUserAgent;
    if (variant == 0) {
        std::string triton = TritonRedirect(url);
        if (!triton.empty()) {
            url = triton;
        }
    }
    ESP_LOGI(TAG, "Opening %s (attempt %d)", url.c_str(), variant + 1);
    for (int hop = 0;; hop++) {
        http = network->CreateHttp(5);
        if (!http) {
            return false;
        }
        http->SetTimeout(10000);
        http->SetHeader("User-Agent", user_agent);
        http->SetHeader("Accept", "*/*");
        if (auto opened = http->Open("GET", url); !opened) {
            ESP_LOGE(TAG, "Could not open %s: %s", url.c_str(), opened.error().ToString().c_str());
            return false;
        }
        auto status = http->GetStatusCode();
        int code = status ? *status : -1;
        if ((code == 301 || code == 302 || code == 303 || code == 307 || code == 308) && hop < kMaxRedirects) {
            std::string location = http->GetResponseHeader("Location");
            http->Close();
            if (location.empty()) {
                ESP_LOGE(TAG, "Redirect without Location");
                return false;
            }
            if (location.rfind("http", 0) != 0) {
                // Relative redirect: keep scheme and host of the current URL.
                auto host_end = url.find('/', url.find("://") + 3);
                location = url.substr(0, host_end) + (location[0] == '/' ? "" : "/") + location;
            }
            ESP_LOGI(TAG, "Redirect %d -> %s", code, location.c_str());
            url = location;
            continue;
        }
        if (code != 200) {
            ESP_LOGE(TAG, "Stream %s returned HTTP %d", url.c_str(), code);
            http->Close();
            return false;
        }
        std::string type = http->GetResponseHeader("Content-Type");
        if (type.find("mpegurl") != std::string::npos || type.find("scpls") != std::string::npos ||
            type.find("text/html") != std::string::npos) {
            ESP_LOGE(TAG, "Unsupported stream type: %s", type.c_str());
            http->Close();
            return false;
        }
        if (type.find("aac") != std::string::npos || type.find("mp4") != std::string::npos) {
            session->aac = true;
        } else if (type.find("mpeg") != std::string::npos || type.find("mp3") != std::string::npos) {
            session->aac = false;
        }
        ESP_LOGI(TAG, "Streaming %s (%s, %s) internal free=%u", station.name.c_str(), type.c_str(), url.c_str(),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        break;
    }
    session->prebuffer = PrebufferBytes(station.bitrate_kbps);
    // Idle mode puts WiFi in deep power save, which cuts throughput below the stream's
    // bitrate (constant underruns). Keep the radio awake while streaming.
    SetWifiPerformance(true);

    {
        std::lock_guard<std::mutex> lock(mutex_);
        session_ = session;
    }

    std::vector<char> chunk(kReadChunk);
    bool stream_ok = true;
    while (ShouldKeepStreaming(generation)) {
        auto n = http->Read(chunk.data(), chunk.size());
        if (!n || *n <= 0) {
            ESP_LOGW(TAG, "Stream ended");
            stream_ok = false;
            break;
        }
        size_t sent = 0;
        while (sent < static_cast<size_t>(*n) && ShouldKeepStreaming(generation)) {
            sent += xStreamBufferSend(session->buffer, chunk.data() + sent, *n - sent, pdMS_TO_TICKS(200));
        }
    }
    if (ShouldKeepStreaming(generation)) {
        session->eof = true;  // network problem: play what is left, then reconnect
    } else {
        session->stop = true;  // user is talking, radio stopped or station changed
    }
    http->Close();
    SetWifiPerformance(false);
    ESP_LOGI(TAG, "Stream closed (%s) internal free=%u", session->stop ? "stopped" : "ended",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (session_ == session) {
            session_.reset();
        }
    }
    // The decoder holds a reference while it uses the buffer.
    while (session.use_count() > 1) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    return stream_ok;
}

// ---------------------------------------------------------------- decoder

void RadioPlayer::DecoderTask() {
    auto& audio_service = Application::GetInstance().GetAudioService();
    const int out_rate = Board::GetInstance().GetAudioCodec()->output_sample_rate();
    const size_t push_samples = out_rate * 2 / 5;  // 400 ms per playback task (queue holds 2)

    std::vector<uint8_t> in(kReadChunk);
    uint32_t out_capacity = 16 * 1024;
    auto* out_buf = static_cast<uint8_t*>(heap_caps_malloc(out_capacity, MALLOC_CAP_SPIRAM));

    while (true) {
        auto session = CurrentSession();
        if (!session || session->stop) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        auto buffered = [&]() { return xStreamBufferBytesAvailable(session->buffer); };
        if (session->eof && buffered() == 0) {
            session.reset();  // finished; the reader will drop it and reconnect
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        auto wait_for = [&](size_t bytes) {
            while (buffered() < bytes && !session->stop && !session->eof) {
                vTaskDelay(pdMS_TO_TICKS(50));
            }
        };
        wait_for(session->prebuffer);
        if (session->stop) {
            session.reset();
            continue;
        }

        esp_audio_simple_dec_cfg_t cfg = {};
        esp_aac_dec_cfg_t aac_cfg = {};
        cfg.dec_type = session->aac ? ESP_AUDIO_SIMPLE_DEC_TYPE_AAC : ESP_AUDIO_SIMPLE_DEC_TYPE_MP3;
        if (session->aac) {
            // HE-AAC (SBR) doubles the decode cost; plain AAC-LC output is plenty for this
            // speaker and keeps the decoder ahead of real time.
            aac_cfg.aac_plus_enable = false;
            cfg.dec_cfg = &aac_cfg;
            cfg.cfg_size = sizeof(aac_cfg);
        }
        esp_audio_simple_dec_handle_t decoder = nullptr;
        if (esp_audio_simple_dec_open(&cfg, &decoder) != ESP_AUDIO_ERR_OK || decoder == nullptr ||
            out_buf == nullptr) {
            ESP_LOGE(TAG, "Could not open decoder");
            Stop();
            session.reset();
            continue;
        }

        const bool robot_voice = AudioCodec::IsRobotVoiceEnabled();
        AudioCodec::SetRobotVoice(false);  // keep the music clean
        SetPlaying(true);
        esp_ae_rate_cvt_handle_t resampler = nullptr;
        uint32_t src_rate = 0;
        std::vector<int16_t> mono;
        std::vector<int16_t> pending;
        pending.reserve(push_samples * 2);
        int errors = 0;
        size_t leftover = 0;
        int underruns = 0;
        uint64_t decoded_frames = 0;
        TickType_t stats_at = xTaskGetTickCount();
        TickType_t started_at = stats_at;

        while (!session->stop) {
            size_t n = xStreamBufferReceive(session->buffer, in.data() + leftover, in.size() - leftover,
                                            pdMS_TO_TICKS(100));
            if (n == 0 && leftover == 0) {
                if (session->eof && buffered() == 0) {
                    break;
                }
                underruns++;
                ESP_LOGW(TAG, "Underrun #%d (network too slow), rebuffering", underruns);
                wait_for(session->prebuffer / 2);  // underrun: let the buffer refill
                continue;
            }
            esp_audio_simple_dec_raw_t raw = {};
            raw.buffer = in.data();
            raw.len = leftover + n;
            while (raw.len > 0 && !session->stop) {
                esp_audio_simple_dec_out_t frame = {};
                frame.buffer = out_buf;
                frame.len = out_capacity;
                auto ret = esp_audio_simple_dec_process(decoder, &raw, &frame);
                if (ret == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
                    auto* bigger = static_cast<uint8_t*>(heap_caps_realloc(out_buf, frame.needed_size, MALLOC_CAP_SPIRAM));
                    if (bigger == nullptr) {
                        session->stop = true;
                        break;
                    }
                    out_buf = bigger;
                    out_capacity = frame.needed_size;
                    continue;
                }
                if (ret != ESP_AUDIO_ERR_OK) {
                    if (++errors > 200) {
                        ESP_LOGE(TAG, "Too many decode errors (%d)", ret);
                        session->stop = true;
                    }
                    if (raw.consumed == 0) {
                        break;
                    }
                }
                raw.buffer += raw.consumed;
                raw.len -= raw.consumed;
                if (frame.decoded_size > 0) {
                    esp_audio_simple_dec_info_t info = {};
                    esp_audio_simple_dec_get_info(decoder, &info);
                    int channels = info.channel > 0 ? info.channel : 1;
                    size_t frames = frame.decoded_size / sizeof(int16_t) / channels;
                    decoded_frames += frames;
                    if (xTaskGetTickCount() - stats_at > pdMS_TO_TICKS(10000) && info.sample_rate > 0) {
                        stats_at = xTaskGetTickCount();
                        float wall = (stats_at - started_at) * portTICK_PERIOD_MS / 1000.0f;
                        float audio = static_cast<float>(decoded_frames) / info.sample_rate;
                        ESP_LOGI(TAG, "Stats: buffer=%u KB, audio %.1fs / wall %.1fs, underruns=%d",
                                 (unsigned)(buffered() / 1024), audio, wall, underruns);
                    }
                    const int16_t* pcm = reinterpret_cast<const int16_t*>(out_buf);
                    mono.resize(frames);
                    for (size_t i = 0; i < frames; i++) {
                        int32_t sum = 0;
                        for (int c = 0; c < channels; c++) {
                            sum += pcm[i * channels + c];
                        }
                        mono[i] = static_cast<int16_t>(sum / channels);
                    }
                    if (info.sample_rate != src_rate) {
                        if (resampler != nullptr) {
                            esp_ae_rate_cvt_close(resampler);
                            resampler = nullptr;
                        }
                        src_rate = info.sample_rate;
                        if (src_rate != static_cast<uint32_t>(out_rate)) {
                            esp_ae_rate_cvt_cfg_t rc = {};
                            rc.src_rate = src_rate;
                            rc.dest_rate = out_rate;
                            rc.channel = 1;
                            rc.bits_per_sample = ESP_AUDIO_BIT16;
                            rc.complexity = 1;
                            rc.perf_type = ESP_AE_RATE_CVT_PERF_TYPE_SPEED;
                            esp_ae_rate_cvt_open(&rc, &resampler);
                        }
                        ESP_LOGI(TAG, "Decoding %u Hz, %d ch", (unsigned)src_rate, channels);
                    }
                    if (resampler != nullptr) {
                        uint32_t max_out = 0;
                        esp_ae_rate_cvt_get_max_out_sample_num(resampler, mono.size(), &max_out);
                        size_t base = pending.size();
                        pending.resize(base + max_out);
                        uint32_t produced = max_out;
                        esp_ae_rate_cvt_process(resampler, (esp_ae_sample_t)mono.data(), mono.size(),
                                                (esp_ae_sample_t)(pending.data() + base), &produced);
                        pending.resize(base + produced);
                    } else {
                        pending.insert(pending.end(), mono.begin(), mono.end());
                    }
                    while (pending.size() >= push_samples && !session->stop) {
                        std::vector<int16_t> out(pending.begin(), pending.begin() + push_samples);
                        while (!session->stop && !audio_service.PushPcmToPlaybackQueue(std::move(out), 200)) {
                        }
                        pending.erase(pending.begin(), pending.begin() + push_samples);
                    }
                }
                if (raw.consumed == 0 && frame.decoded_size == 0) {
                    break;  // decoder needs more input
                }
            }
            leftover = session->stop ? 0 : raw.len;
            if (leftover > 0 && raw.buffer != in.data()) {
                memmove(in.data(), raw.buffer, leftover);
            }
            if (leftover >= in.size()) {
                leftover = 0;  // should not happen; avoid getting stuck
            }
        }

        esp_audio_simple_dec_close(decoder);
        if (resampler != nullptr) {
            esp_ae_rate_cvt_close(resampler);
        }
        SetPlaying(false);
        AudioCodec::SetRobotVoice(robot_voice);
        session.reset();
    }
}

}  // namespace ultron
