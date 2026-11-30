// Ultron weather: fetch current weather from Open-Meteo (no API key) and
// show it as a full-screen panel on top of the eyes.
#pragma once

#include <expected>
#include <string>

#include <lvgl.h>

namespace ultron {

struct WeatherInfo {
    std::string city;
    float temperature = 0;
    float temp_max = 0;
    float temp_min = 0;
    int humidity = 0;
    float wind_kmh = 0;
    int code = 0;
    bool is_day = true;
};

// Blocking network call (geocoding + forecast). Do not call with the display locked.
std::expected<WeatherInfo, std::string> FetchWeather(const std::string& city);

// Spanish description of a WMO weather code.
const char* DescribeWeatherCode(int code);

// One-line summary for the language model to read aloud.
std::string WeatherSummary(const WeatherInfo& info);

// Full-screen weather panel on lv_layer_top(). Caller must hold the display lock.
class WeatherPanel {
public:
    void Show(const WeatherInfo& info, const lv_font_t* text_font, lv_color_t accent, int seconds);
    void Hide();

private:
    lv_obj_t* panel_ = nullptr;
    lv_timer_t* timer_ = nullptr;

    static void OnTimer(lv_timer_t* timer);
    void DrawIcon(lv_obj_t* parent, int code, bool is_day);
};

}  // namespace ultron
