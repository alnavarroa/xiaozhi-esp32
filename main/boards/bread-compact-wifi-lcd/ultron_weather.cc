#include "ultron_weather.h"

#include "board.h"

#include <cJSON.h>
#include <esp_log.h>

#include <cctype>
#include <cmath>
#include <cstdio>
#include <memory>

#define TAG "UltronWeather"

namespace ultron {

namespace {

constexpr size_t kMaxResponseBytes = 8 * 1024;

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

std::expected<std::string, std::string> HttpGet(const std::string& url) {
    auto network = Board::GetInstance().GetNetwork();
    auto http = network ? network->CreateHttp(3) : nullptr;
    if (!http) {
        return std::unexpected("Network unavailable");
    }
    http->SetTimeout(8000);
    if (auto opened = http->Open("GET", url); !opened) {
        return std::unexpected("Could not connect: " + opened.error().ToString());
    }
    auto status = http->GetStatusCode();
    if (!status) {
        http->Close();
        return std::unexpected("Could not read HTTP status");
    }
    if (*status != 200) {
        http->Close();
        return std::unexpected("Weather service returned HTTP " + std::to_string(*status));
    }
    std::string body = http->ReadAll();
    http->Close();
    if (body.size() > kMaxResponseBytes) {
        return std::unexpected("Weather response too large");
    }
    return body;
}

struct Place {
    std::string name;
    double lat = 0;
    double lon = 0;
};

// Small cache so repeated questions about the same city skip geocoding.
Place g_last_place;

std::expected<Place, std::string> Geocode(const std::string& city) {
    if (!g_last_place.name.empty() && city == g_last_place.name) {
        return g_last_place;
    }
    auto body = HttpGet("https://geocoding-api.open-meteo.com/v1/search?count=5&language=es&format=json&name=" +
                        UrlEncode(city));
    if (!body) {
        return std::unexpected(body.error());
    }
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_Parse(body->c_str()), cJSON_Delete);
    cJSON* results = root ? cJSON_GetObjectItem(root.get(), "results") : nullptr;
    if (!cJSON_IsArray(results) || cJSON_GetArraySize(results) == 0) {
        return std::unexpected("City not found: " + city);
    }
    // Prefer a Chilean match (the user lives in Chile), otherwise the first result.
    cJSON* best = cJSON_GetArrayItem(results, 0);
    cJSON* item = nullptr;
    cJSON_ArrayForEach(item, results) {
        cJSON* cc = cJSON_GetObjectItem(item, "country_code");
        if (cJSON_IsString(cc) && std::string(cc->valuestring) == "CL") {
            best = item;
            break;
        }
    }
    cJSON* name = cJSON_GetObjectItem(best, "name");
    cJSON* lat = cJSON_GetObjectItem(best, "latitude");
    cJSON* lon = cJSON_GetObjectItem(best, "longitude");
    if (!cJSON_IsNumber(lat) || !cJSON_IsNumber(lon)) {
        return std::unexpected("Invalid geocoding response");
    }
    Place place;
    place.name = cJSON_IsString(name) ? name->valuestring : city;
    place.lat = lat->valuedouble;
    place.lon = lon->valuedouble;
    g_last_place = place;
    g_last_place.name = city;  // cache key is what the user asked for
    return place;
}

double NumberAt(cJSON* obj, const char* key, double fallback = 0, int index = 0) {
    cJSON* item = obj ? cJSON_GetObjectItem(obj, key) : nullptr;
    if (cJSON_IsArray(item)) {
        item = cJSON_GetArrayItem(item, index);
    }
    return cJSON_IsNumber(item) ? item->valuedouble : fallback;
}

// "YYYY-MM-DD" -> "Sábado 5"
std::string DayLabel(const char* date) {
    static const char* kNames[] = {"Domingo", "Lunes", "Martes", "Mi\xC3\xA9rcoles", "Jueves", "Viernes",
                                   "S\xC3\xA1" "bado"};
    int y = 0, m = 0, d = 0;
    if (date == nullptr || sscanf(date, "%d-%d-%d", &y, &m, &d) != 3 || m < 1 || m > 12) {
        return "";
    }
    static const int t[] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
    int yy = m < 3 ? y - 1 : y;
    int dow = (yy + yy / 4 - yy / 100 + yy / 400 + t[m - 1] + d) % 7;
    return std::string(kNames[dow]) + " " + std::to_string(d);
}

}  // namespace

const char* DescribeWeatherCode(int code) {
    switch (code) {
        case 0: return "Despejado";
        case 1: return "Mayormente despejado";
        case 2: return "Parcialmente nublado";
        case 3: return "Nublado";
        case 45:
        case 48: return "Niebla";
        case 51:
        case 53:
        case 55:
        case 56:
        case 57: return "Llovizna";
        case 61:
        case 63:
        case 65:
        case 66:
        case 67: return "Lluvia";
        case 71:
        case 73:
        case 75:
        case 77: return "Nieve";
        case 80:
        case 81:
        case 82: return "Chubascos";
        case 85:
        case 86: return "Chubascos de nieve";
        case 95:
        case 96:
        case 99: return "Tormenta";
        default: return "Clima variable";
    }
}

std::expected<WeatherInfo, std::string> FetchWeather(const std::string& city, int days_ahead) {
    if (days_ahead < 0 || days_ahead > 6) {
        return std::unexpected("days_ahead must be between 0 and 6");
    }
    auto place = Geocode(city);
    if (!place) {
        return std::unexpected(place.error());
    }
    char url[384];
    snprintf(url, sizeof(url),
             "https://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f"
             "&current=temperature_2m,relative_humidity_2m,weather_code,wind_speed_10m,is_day"
             "&daily=weather_code,temperature_2m_max,temperature_2m_min,precipitation_probability_max"
             "&timezone=auto&forecast_days=7",
             place->lat, place->lon);
    auto body = HttpGet(url);
    if (!body) {
        return std::unexpected(body.error());
    }
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_Parse(body->c_str()), cJSON_Delete);
    cJSON* current = root ? cJSON_GetObjectItem(root.get(), "current") : nullptr;
    cJSON* daily = root ? cJSON_GetObjectItem(root.get(), "daily") : nullptr;
    if (!cJSON_IsObject(current)) {
        return std::unexpected("Invalid weather response");
    }
    WeatherInfo info;
    info.city = place->name;
    info.temperature = NumberAt(current, "temperature_2m");
    info.humidity = static_cast<int>(NumberAt(current, "relative_humidity_2m"));
    info.wind_kmh = NumberAt(current, "wind_speed_10m");
    info.code = static_cast<int>(NumberAt(current, "weather_code"));
    info.is_day = NumberAt(current, "is_day", 1) != 0;
    info.temp_max = NumberAt(daily, "temperature_2m_max", info.temperature);
    info.temp_min = NumberAt(daily, "temperature_2m_min", info.temperature);
    info.days_ahead = days_ahead;
    if (days_ahead > 0) {
        if (!cJSON_IsObject(daily)) {
            return std::unexpected("Invalid forecast response");
        }
        info.code = static_cast<int>(NumberAt(daily, "weather_code", info.code, days_ahead));
        info.temp_max = NumberAt(daily, "temperature_2m_max", info.temp_max, days_ahead);
        info.temp_min = NumberAt(daily, "temperature_2m_min", info.temp_min, days_ahead);
        info.rain_probability = static_cast<int>(NumberAt(daily, "precipitation_probability_max", -1, days_ahead));
        info.is_day = true;
        if (days_ahead == 1) {
            info.day_label = "Ma\xC3\xB1" "ana";
        } else {
            cJSON* times = cJSON_GetObjectItem(daily, "time");
            cJSON* date = cJSON_IsArray(times) ? cJSON_GetArrayItem(times, days_ahead) : nullptr;
            info.day_label = DayLabel(cJSON_IsString(date) ? date->valuestring : nullptr);
        }
    }
    ESP_LOGI(TAG, "%s: %.1fC code=%d", info.city.c_str(), info.temperature, info.code);
    return info;
}

std::string WeatherSummary(const WeatherInfo& info) {
    char buf[256];
    if (info.days_ahead > 0) {
        snprintf(buf, sizeof(buf),
                 "Pronostico para %s en %s: %s, maxima %.0f, minima %.0f, probabilidad de lluvia %d%%. "
                 "El pronostico ya se muestra en la pantalla.",
                 info.day_label.c_str(), info.city.c_str(), DescribeWeatherCode(info.code), info.temp_max,
                 info.temp_min, info.rain_probability < 0 ? 0 : info.rain_probability);
        return buf;
    }
    snprintf(buf, sizeof(buf),
             "%s: %.0f grados, %s. Maxima %.0f, minima %.0f. Humedad %d%%, viento %.0f km/h. "
             "El clima ya se muestra en la pantalla.",
             info.city.c_str(), info.temperature, DescribeWeatherCode(info.code), info.temp_max,
             info.temp_min, info.humidity, info.wind_kmh);
    return buf;
}

// ---------------------------------------------------------------- panel

namespace {

lv_obj_t* Blob(lv_obj_t* parent, int x, int y, int w, int h, lv_color_t color, int radius = LV_RADIUS_CIRCLE) {
    lv_obj_t* obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_set_pos(obj, x, y);
    lv_obj_set_size(obj, w, h);
    lv_obj_set_style_radius(obj, radius, 0);
    lv_obj_set_style_bg_color(obj, color, 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_CLICKABLE);
    return obj;
}

void Sun(lv_obj_t* parent, int cx, int cy, int d) {
    const lv_color_t yellow = lv_color_hex(0xFFC21A);
    const int ray = d / 5;
    const float r = d * 0.78f;
    for (int i = 0; i < 8; i++) {
        float a = i * 3.14159265f / 4;
        int x = cx + static_cast<int>(r * cosf(a)) - ray / 2;
        int y = cy + static_cast<int>(r * sinf(a)) - ray / 2;
        Blob(parent, x, y, ray, ray, yellow);
    }
    Blob(parent, cx - d / 2, cy - d / 2, d, d, yellow);
}

void Moon(lv_obj_t* parent, int cx, int cy, int d) {
    Blob(parent, cx - d / 2, cy - d / 2, d, d, lv_color_hex(0xF2E6A0));
    Blob(parent, cx - d / 2 + d / 3, cy - d / 2 - d / 8, d, d, lv_color_black());
}

void Cloud(lv_obj_t* parent, int x, int y, int w, lv_color_t color) {
    // A cloud of width w, anchored at its top-left (x, y); height ~ 0.6 * w.
    int h = w * 3 / 10;
    Blob(parent, x, y + w * 3 / 10, w, h, color, h / 2);
    Blob(parent, x + w / 8, y + w * 3 / 20, w * 2 / 5, w * 2 / 5, color);
    Blob(parent, x + w * 2 / 5, y, w * 1 / 2, w * 1 / 2, color);
}

}  // namespace

void WeatherPanel::DrawIcon(lv_obj_t* box, int code, bool is_day) {
    const lv_color_t cloud = lv_color_hex(0xD8D8D8);
    const lv_color_t dark_cloud = lv_color_hex(0x8A8A8A);
    const lv_color_t blue = lv_color_hex(0x3FA9FF);

    if (code == 0 || code == 1) {
        if (is_day) {
            Sun(box, 50, 50, 44);
        } else {
            Moon(box, 50, 50, 50);
        }
        return;
    }
    if (code == 2) {
        if (is_day) {
            Sun(box, 34, 34, 32);
        } else {
            Moon(box, 34, 32, 36);
        }
        Cloud(box, 22, 40, 72, cloud);
        return;
    }
    if (code == 45 || code == 48) {
        for (int i = 0; i < 4; i++) {
            Blob(box, 12 + (i % 2) * 8, 28 + i * 14, 72, 7, cloud, 3);
        }
        return;
    }

    const bool storm = code >= 95;
    const bool snow = (code >= 71 && code <= 77) || code == 85 || code == 86;
    const bool rain = !storm && !snow && code >= 51;
    Cloud(box, 8, 14, 84, (rain || storm || snow) ? dark_cloud : cloud);

    if (rain) {
        for (int i = 0; i < 4; i++) {
            lv_obj_t* drop = Blob(box, 22 + i * 16, 72 + (i % 2) * 8, 5, 14, blue, 3);
            lv_obj_set_style_transform_rotation(drop, 200, 0);
        }
    } else if (snow) {
        for (int i = 0; i < 5; i++) {
            Blob(box, 18 + i * 14, 72 + (i % 2) * 10, 8, 8, lv_color_white());
        }
    } else if (storm) {
        const lv_color_t yellow = lv_color_hex(0xFFC21A);
        lv_obj_t* a = Blob(box, 50, 62, 7, 20, yellow, 2);
        lv_obj_set_style_transform_rotation(a, 250, 0);
        lv_obj_t* b = Blob(box, 42, 78, 7, 20, yellow, 2);
        lv_obj_set_style_transform_rotation(b, 250, 0);
        Blob(box, 41, 76, 16, 6, yellow, 2);
    }
}

void WeatherPanel::Show(const WeatherInfo& info, const lv_font_t* text_font, lv_color_t accent, int seconds) {
    Hide();

    lv_obj_t* layer = lv_layer_top();
    panel_ = lv_obj_create(layer);
    lv_obj_remove_style_all(panel_);
    lv_obj_set_size(panel_, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(panel_, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(panel_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(panel_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(panel_, LV_OBJ_FLAG_CLICKABLE);

    const int width = lv_obj_get_width(lv_screen_active());

#if CONFIG_LV_FONT_MONTSERRAT_48
    const lv_font_t* big_font = &lv_font_montserrat_48;
#else
    const lv_font_t* big_font = text_font;
#endif
#if CONFIG_LV_FONT_MONTSERRAT_20
    const lv_font_t* mid_font = &lv_font_montserrat_20;
#else
    const lv_font_t* mid_font = text_font;
#endif

    // City name
    lv_obj_t* city = lv_label_create(panel_);
    lv_label_set_long_mode(city, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_width(city, width - 20);
    lv_obj_set_style_text_align(city, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(city, text_font, 0);
    lv_obj_set_style_text_color(city, accent, 0);
    lv_label_set_text(city, info.city.c_str());
    lv_obj_align(city, LV_ALIGN_TOP_MID, 0, 14);

    if (info.days_ahead > 0) {
        // Forecast: which day it is, under the city
        lv_obj_t* day = lv_label_create(panel_);
        lv_obj_set_style_text_font(day, text_font, 0);
        lv_obj_set_style_text_color(day, lv_color_white(), 0);
        lv_label_set_text(day, info.day_label.c_str());
        lv_obj_align(day, LV_ALIGN_TOP_MID, 0, 40);
    } else {
        // Thin accent line under the city
        lv_obj_t* line = Blob(panel_, 0, 0, width - 80, 2, accent, 1);
        lv_obj_align(line, LV_ALIGN_TOP_MID, 0, 42);
    }

    // Icon (100x100 box) on the left
    lv_obj_t* box = lv_obj_create(panel_);
    lv_obj_remove_style_all(box);
    lv_obj_set_size(box, 100, 100);
    lv_obj_set_pos(box, 10, info.days_ahead > 0 ? 60 : 52);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    DrawIcon(box, info.code, info.is_day);

    // Big temperature on the right
    char buf[48];
    snprintf(buf, sizeof(buf), "%.0f\xC2\xB0", info.days_ahead > 0 ? info.temp_max : info.temperature);
    lv_obj_t* temp = lv_label_create(panel_);
    lv_obj_set_style_text_font(temp, big_font, 0);
    lv_obj_set_style_text_color(temp, lv_color_white(), 0);
    lv_label_set_text(temp, buf);
    lv_obj_align(temp, LV_ALIGN_TOP_RIGHT, -16, info.days_ahead > 0 ? 82 : 76);

    // Condition
    lv_obj_t* cond = lv_label_create(panel_);
    lv_label_set_long_mode(cond, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_width(cond, width - 20);
    lv_obj_set_style_text_align(cond, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(cond, text_font, 0);
    lv_obj_set_style_text_color(cond, accent, 0);
    lv_label_set_text(cond, DescribeWeatherCode(info.code));
    lv_obj_align(cond, LV_ALIGN_TOP_MID, 0, 158);

    // Max / min
#if CONFIG_LV_FONT_MONTSERRAT_20
    snprintf(buf, sizeof(buf), LV_SYMBOL_UP " %.0f\xC2\xB0    " LV_SYMBOL_DOWN " %.0f\xC2\xB0", info.temp_max,
             info.temp_min);
#else
    snprintf(buf, sizeof(buf), "Max %.0f  Min %.0f", info.temp_max, info.temp_min);
#endif
    lv_obj_t* range = lv_label_create(panel_);
    lv_obj_set_style_text_font(range, mid_font, 0);
    lv_obj_set_style_text_color(range, lv_color_white(), 0);
    lv_label_set_text(range, buf);
    lv_obj_align(range, LV_ALIGN_TOP_MID, 0, 186);

    // Humidity / wind
    if (info.days_ahead > 0) {
        snprintf(buf, sizeof(buf), "Lluvia %d%%", info.rain_probability < 0 ? 0 : info.rain_probability);
    } else {
        snprintf(buf, sizeof(buf), "%d%%  |  %.0f km/h", info.humidity, info.wind_kmh);
    }
    lv_obj_t* extra = lv_label_create(panel_);
    lv_obj_set_style_text_font(extra, mid_font, 0);
    lv_obj_set_style_text_color(extra, lv_color_hex(0x9A9A9A), 0);
    lv_label_set_text(extra, buf);
    lv_obj_align(extra, LV_ALIGN_TOP_MID, 0, 212);

    timer_ = lv_timer_create(OnTimer, seconds * 1000, this);
    lv_timer_set_repeat_count(timer_, 1);
}

void WeatherPanel::OnTimer(lv_timer_t* timer) {
    auto* self = static_cast<WeatherPanel*>(lv_timer_get_user_data(timer));
    self->timer_ = nullptr;  // repeat_count=1: LVGL deletes the timer itself
    if (self->panel_ != nullptr) {
        lv_obj_delete(self->panel_);
        self->panel_ = nullptr;
    }
}

void WeatherPanel::Hide() {
    if (timer_ != nullptr) {
        lv_timer_delete(timer_);
        timer_ = nullptr;
    }
    if (panel_ != nullptr) {
        lv_obj_delete(panel_);
        panel_ = nullptr;
    }
}

}  // namespace ultron
