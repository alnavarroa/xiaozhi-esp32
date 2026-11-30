#include "ultron_radio.h"

#include "application.h"
#include "audio_codec.h"
#include "board.h"
#include "settings.h"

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
constexpr size_t kPrebufferBytes = 48 * 1024;      // ~3 s at 128 kbps before starting
constexpr size_t kRebufferBytes = 16 * 1024;       // after an underrun
constexpr size_t kReadChunk = 4096;
constexpr size_t kMaxSearchResponse = 64 * 1024;
constexpr int kReaderStackSize = 16 * 1024;  // HTTPS/TLS handshakes need a deep stack
constexpr int kDecoderStackSize = 12 * 1024;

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

void RestoreRobotVoice() {
    Settings settings("ultron");
    AudioCodec::SetRobotVoice(settings.GetBool("robot_voice", false));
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

std::expected<RadioPlayer::Station, std::string> RadioPlayer::Search(const std::string& query) {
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
            for (int pass = 0; pass < 2; pass++) {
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
                    Station station;
                    station.name = cJSON_IsString(name) ? name->valuestring : query;
                    station.url = url_str;
                    station.aac = is_aac;
                    ESP_LOGI(TAG, "Found %s (%s): %s", station.name.c_str(), codec_str.c_str(),
                             station.url.c_str());
                    return station;
                }
            }
            break;  // host answered; nothing usable for this country filter
        }
    }
    return std::unexpected("No playable station found for: " + query);
}

// ---------------------------------------------------------------- control

std::expected<std::string, std::string> RadioPlayer::Play(const std::string& query) {
    auto station = Search(query);
    if (!station) {
        return std::unexpected(station.error());
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        station_ = *station;
        if (!tasks_started_) {
            StartTasks();
        }
    }
    station_generation_++;
    close_chat_pending_ = true;
    want_play_ = true;
    return station->name;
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
                                  "radio_dec", this, 4, kDecoderStackSize, 1);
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
        bool ok = StreamOnce(station, generation);
        streaming_ = false;
        if (!ok) {
            // A stream that played for a while and dropped is not a hard failure.
            failures = (xTaskGetTickCount() - started > pdMS_TO_TICKS(30000)) ? 1 : failures + 1;
            if (failures >= 3) {
                ESP_LOGE(TAG, "Giving up on %s", station.name.c_str());
                Stop();
                continue;
            }
            vTaskDelay(pdMS_TO_TICKS(2000));
        }
    }
}

bool RadioPlayer::StreamOnce(const Station& station, uint32_t generation) {
    auto session = std::make_shared<Session>();
    if (!session->Init()) {
        ESP_LOGE(TAG, "Not enough PSRAM for the stream buffer");
        return false;
    }
    session->aac = station.aac;

    auto network = Board::GetInstance().GetNetwork();
    auto http = network ? network->CreateHttp(5) : nullptr;
    if (!http) {
        return false;
    }
    http->SetTimeout(10000);
    http->SetHeader("User-Agent", "Ultron/1.0 (xiaozhi-esp32)");
    http->SetHeader("Icy-MetaData", "0");
    if (auto opened = http->Open("GET", station.url); !opened) {
        ESP_LOGE(TAG, "Could not open %s: %s", station.url.c_str(), opened.error().ToString().c_str());
        return false;
    }
    auto status = http->GetStatusCode();
    if (!status || *status != 200) {
        ESP_LOGE(TAG, "Stream returned HTTP %d", status ? *status : -1);
        http->Close();
        return false;
    }
    ESP_LOGI(TAG, "Streaming %s", station.name.c_str());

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
    const size_t push_samples = out_rate / 5;  // 200 ms per playback task (queue holds 2)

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
        wait_for(kPrebufferBytes);
        if (session->stop) {
            session.reset();
            continue;
        }

        esp_audio_simple_dec_cfg_t cfg = {};
        esp_aac_dec_cfg_t aac_cfg = {};
        cfg.dec_type = session->aac ? ESP_AUDIO_SIMPLE_DEC_TYPE_AAC : ESP_AUDIO_SIMPLE_DEC_TYPE_MP3;
        if (session->aac) {
            aac_cfg.aac_plus_enable = true;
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

        AudioCodec::SetRobotVoice(false);  // keep the music clean
        SetPlaying(true);
        esp_ae_rate_cvt_handle_t resampler = nullptr;
        uint32_t src_rate = 0;
        std::vector<int16_t> mono;
        std::vector<int16_t> pending;
        pending.reserve(push_samples * 2);
        int errors = 0;
        size_t leftover = 0;

        while (!session->stop) {
            size_t n = xStreamBufferReceive(session->buffer, in.data() + leftover, in.size() - leftover,
                                            pdMS_TO_TICKS(100));
            if (n == 0 && leftover == 0) {
                if (session->eof && buffered() == 0) {
                    break;
                }
                wait_for(kRebufferBytes);  // underrun: let the buffer refill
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
                            rc.complexity = 2;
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
        RestoreRobotVoice();
        session.reset();
    }
}

}  // namespace ultron
