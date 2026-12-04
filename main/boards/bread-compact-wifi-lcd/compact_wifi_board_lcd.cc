#include "wifi_board.h"
#include "codecs/no_audio_codec.h"
#include "display/lcd_display.h"
#include "system_reset.h"
#include "application.h"
#include "button.h"
#include "config.h"
#include "mcp_server.h"
#include "lamp_controller.h"
#include "led/single_led.h"
#include "settings.h"
#include "assets/lang_config.h"
#include "display/lvgl_display/lvgl_theme.h"
#include "ultron_weather.h"
#include "ultron_radio.h"
#include "ultron_news.h"
#include "ultron_wiki.h"
#include "ultron_telegram.h"

#include <atomic>
#include <cstring>

#include <esp_log.h>
#include <driver/i2c_master.h>
#include <esp_lcd_panel_vendor.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#include <driver/spi_common.h>

#if defined(LCD_TYPE_ILI9341_SERIAL)
#include "esp_lcd_ili9341.h"
#endif

#if defined(LCD_TYPE_GC9A01_SERIAL)
#include "esp_lcd_gc9a01.h"
static const gc9a01_lcd_init_cmd_t gc9107_lcd_init_cmds[] = {
    //  {cmd, { data }, data_size, delay_ms}
    {0xfe, (uint8_t[]){0x00}, 0, 0},
    {0xef, (uint8_t[]){0x00}, 0, 0},
    {0xb0, (uint8_t[]){0xc0}, 1, 0},
    {0xb1, (uint8_t[]){0x80}, 1, 0},
    {0xb2, (uint8_t[]){0x27}, 1, 0},
    {0xb3, (uint8_t[]){0x13}, 1, 0},
    {0xb6, (uint8_t[]){0x19}, 1, 0},
    {0xb7, (uint8_t[]){0x05}, 1, 0},
    {0xac, (uint8_t[]){0xc8}, 1, 0},
    {0xab, (uint8_t[]){0x0f}, 1, 0},
    {0x3a, (uint8_t[]){0x05}, 1, 0},
    {0xb4, (uint8_t[]){0x04}, 1, 0},
    {0xa8, (uint8_t[]){0x08}, 1, 0},
    {0xb8, (uint8_t[]){0x08}, 1, 0},
    {0xea, (uint8_t[]){0x02}, 1, 0},
    {0xe8, (uint8_t[]){0x2A}, 1, 0},
    {0xe9, (uint8_t[]){0x47}, 1, 0},
    {0xe7, (uint8_t[]){0x5f}, 1, 0},
    {0xc6, (uint8_t[]){0x21}, 1, 0},
    {0xc7, (uint8_t[]){0x15}, 1, 0},
    {0xf0,
    (uint8_t[]){0x1D, 0x38, 0x09, 0x4D, 0x92, 0x2F, 0x35, 0x52, 0x1E, 0x0C,
                0x04, 0x12, 0x14, 0x1f},
    14, 0},
    {0xf1,
    (uint8_t[]){0x16, 0x40, 0x1C, 0x54, 0xA9, 0x2D, 0x2E, 0x56, 0x10, 0x0D,
                0x0C, 0x1A, 0x14, 0x1E},
    14, 0},
    {0xf4, (uint8_t[]){0x00, 0x00, 0xFF}, 3, 0},
    {0xba, (uint8_t[]){0xFF, 0xFF}, 2, 0},
};
#endif
 
#define TAG "CompactWifiBoardLCD"

// ===== Ultron: display that freezes the eye animation while speaking =====
// Decoding GIF frames while audio is playing starves the audio task and the
// voice gets cut ("water drop" glitches). Pause the GIF during speech.
class UltronDisplay : public SpiLcdDisplay {
public:
    using SpiLcdDisplay::SpiLcdDisplay;

    void SetStatus(const char* status) override {
        // The radio stops by itself when the device leaves idle; never block here (this runs
        // on the main event loop).
        SpiLcdDisplay::SetStatus(status);
        speaking_ = status != nullptr && std::strcmp(status, Lang::Strings::SPEAKING) == 0;
        ApplyAnimationState();
    }

    // Freeze the eyes while music plays too: GIF decoding starves the audio.
    void SetRadioPlaying(bool playing) {
        radio_playing_ = playing;
        ApplyAnimationState();
    }

    bool SetEmotion(const char* emotion) override {
        bool ok = SpiLcdDisplay::SetEmotion(emotion);
        ApplyAnimationState();
        return ok;
    }

    // Full-screen weather panel over the eyes; disappears after `seconds`.
    void ShowWeather(const ultron::WeatherInfo& info, int seconds) {
        DisplayLockGuard lock(this);
        auto theme = static_cast<LvglTheme*>(current_theme_);
        weather_panel_.Show(info, theme->text_font()->font(), theme->text_color(), seconds);
    }

private:
    bool speaking_ = false;
    std::atomic<bool> radio_playing_{false};
    ultron::WeatherPanel weather_panel_;

    void ApplyAnimationState() {
        DisplayLockGuard lock(this);
        if (!gif_controller_) {
            return;
        }
        if (speaking_ || radio_playing_) {
            gif_controller_->Pause();
        } else if (!gif_controller_->IsPlaying()) {
            gif_controller_->Resume();
        }
    }
};

class CompactWifiBoardLCD : public WifiBoard {
private:
 
    Button boot_button_;
    UltronDisplay* display_;

    void InitializeSpi() {
        spi_bus_config_t buscfg = {};
        buscfg.mosi_io_num = DISPLAY_MOSI_PIN;
        buscfg.miso_io_num = GPIO_NUM_NC;
        buscfg.sclk_io_num = DISPLAY_CLK_PIN;
        buscfg.quadwp_io_num = GPIO_NUM_NC;
        buscfg.quadhd_io_num = GPIO_NUM_NC;
        buscfg.max_transfer_sz = DISPLAY_WIDTH * DISPLAY_HEIGHT * sizeof(uint16_t);
        ESP_ERROR_CHECK(spi_bus_initialize(SPI3_HOST, &buscfg, SPI_DMA_CH_AUTO));
    }

    void InitializeLcdDisplay() {
        esp_lcd_panel_io_handle_t panel_io = nullptr;
        esp_lcd_panel_handle_t panel = nullptr;
        // 液晶屏控制IO初始化
        ESP_LOGD(TAG, "Install panel IO");
        esp_lcd_panel_io_spi_config_t io_config = {};
        io_config.cs_gpio_num = DISPLAY_CS_PIN;
        io_config.dc_gpio_num = DISPLAY_DC_PIN;
        io_config.spi_mode = DISPLAY_SPI_MODE;
        io_config.pclk_hz = 40 * 1000 * 1000;
        io_config.trans_queue_depth = 10;
        io_config.lcd_cmd_bits = 8;
        io_config.lcd_param_bits = 8;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(SPI3_HOST, &io_config, &panel_io));

        // 初始化液晶屏驱动芯片
        ESP_LOGD(TAG, "Install LCD driver");
        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = DISPLAY_RST_PIN;
        panel_config.rgb_ele_order = DISPLAY_RGB_ORDER;
        panel_config.bits_per_pixel = 16;
#if defined(LCD_TYPE_ILI9341_SERIAL)
        ESP_ERROR_CHECK(esp_lcd_new_panel_ili9341(panel_io, &panel_config, &panel));
#elif defined(LCD_TYPE_GC9A01_SERIAL)
        ESP_ERROR_CHECK(esp_lcd_new_panel_gc9a01(panel_io, &panel_config, &panel));
        gc9a01_vendor_config_t gc9107_vendor_config = {
            .init_cmds = gc9107_lcd_init_cmds,
            .init_cmds_size = sizeof(gc9107_lcd_init_cmds) / sizeof(gc9a01_lcd_init_cmd_t),
        };        
#else
        ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(panel_io, &panel_config, &panel));
#endif
        
        esp_lcd_panel_reset(panel);

        esp_lcd_panel_init(panel);
        esp_lcd_panel_invert_color(panel, DISPLAY_INVERT_COLOR);
        esp_lcd_panel_swap_xy(panel, DISPLAY_SWAP_XY);
        esp_lcd_panel_mirror(panel, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y);
#ifdef  LCD_TYPE_GC9A01_SERIAL
        panel_config.vendor_config = &gc9107_vendor_config;
#endif
        display_ = new UltronDisplay(panel_io, panel,
                                    DISPLAY_WIDTH, DISPLAY_HEIGHT, DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY);
    }

    void InitializeButtons() {
        boot_button_.OnClick([this]() {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            app.ToggleChatState();
        });
        // Ultron: hold BOOT (~2 s) at any time to open the WiFi/settings portal
        // (WiFi network, Tavily key...). Easier than catching the short startup window.
        boot_button_.OnLongPress([this]() {
            EnterWifiConfigMode();
        });
    }

    // 物联网初始化，添加对 AI 可见设备
    void InitializeTools() {
        static LampController lamp(LAMP_GPIO);

        // Ultron: robot voice (persisted) and on-demand expressions
        Settings settings("ultron");
        AudioCodec::SetRobotVoice(settings.GetBool("robot_voice", false));

        auto& mcp = McpServer::GetInstance();
        mcp.AddTool("self.voice.set_robot",
            "Turn Ultron's robotic voice effect on or off (persists across reboots).",
            PropertyList({Property("enabled", kPropertyTypeBoolean)}),
            [](const PropertyList& properties) -> ToolResult {
                bool enabled = properties["enabled"].value<bool>();
                AudioCodec::SetRobotVoice(enabled);
                Settings settings("ultron", true);
                settings.SetBool("robot_voice", enabled);
                return true;
            });

        mcp.AddTool("self.screen.set_expression",
            "Show a facial expression on Ultron's screen. Call it several times in one answer "
            "to show different expressions (e.g. when asked to show all expressions). "
            "Valid values: neutral, happy, laughing, funny, sad, angry, crying, loving, embarrassed, "
            "surprised, shocked, thinking, winking, cool, relaxed, delicious, kissy, confident, "
            "sleepy, silly, confused.",
            PropertyList({Property("expression", kPropertyTypeString)}),
            [this](const PropertyList& properties) -> ToolResult {
                auto expression = properties["expression"].value<std::string>();
                if (display_ == nullptr || !display_->SetEmotion(expression.c_str())) {
                    return std::unexpected("unknown expression: " + expression);
                }
                return true;
            });

        mcp.AddTool("self.weather.show",
            "Get the weather for ONE day and show it on Ultron's screen. Use it whenever the user asks "
            "about the weather, temperature or rain, for now or for a future day. days_ahead: 0 = now/today, "
            "1 = tomorrow, 2 = day after tomorrow, ... up to 6 (compute it from today's date for weekday names). "
            "Show only the day the user asked about; if they ask about several days, call it once per day. "
            "If no city is mentioned, use Melipilla. Read the returned summary aloud, briefly, in Spanish.",
            PropertyList({Property("city", kPropertyTypeString, std::string("Melipilla")),
                          Property("days_ahead", kPropertyTypeInteger, 0, 0, 6),
                          Property("seconds", kPropertyTypeInteger, 20, 5, 120)}),
            [this](const PropertyList& properties) -> ToolResult {
                auto city = properties["city"].value<std::string>();
                int seconds = properties["seconds"].value<int>();
                int days_ahead = properties["days_ahead"].value<int>();
                auto info = ultron::FetchWeather(city, days_ahead);
                if (!info) {
                    return std::unexpected(info.error());
                }
                if (display_ != nullptr) {
                    display_->ShowWeather(*info, seconds);
                }
                return ultron::WeatherSummary(*info);
            });

        ultron::RadioPlayer::GetInstance().SetPlayingCallback([this](bool playing) {
            if (display_ != nullptr) {
                display_->SetRadioPlaying(playing);
            }
        });

        mcp.AddTool("self.news.get",
            "Get today's news headlines (Chile, Spanish). Use it whenever the user asks for news, "
            "headlines or what is happening today. topic: leave empty for the main headlines, or a "
            "subject/place such as 'deportes', 'Melipilla', 'tecnologia', 'economia', 'Colo-Colo'. "
            "Summarize the headlines briefly in your own words and personality; do not read sources "
            "unless asked. If the user wants more detail about one story, search it with "
            "self.tavily.web_search (if available) using the headline as the query, then explain it.",
            PropertyList({Property("topic", kPropertyTypeString, std::string("")),
                          Property("count", kPropertyTypeInteger, 5, 1, 10)}),
            [](const PropertyList& properties) -> ToolResult {
                auto news = ultron::FetchNews(properties["topic"].value<std::string>(),
                                              properties["count"].value<int>());
                if (!news) {
                    return std::unexpected(news.error());
                }
                return *news;
            });

        mcp.AddTool("self.wikipedia.search",
            "Look up facts on Spanish Wikipedia: people, places, history, science, definitions, "
            "how things work. Use it whenever the user asks a factual question you are not sure "
            "about. Pass a short search query (key words, not a whole sentence). For current events, "
            "prices, schedules or results use self.tavily.web_search if available, or self.news.get. "
            "Answer briefly in your own words.",
            PropertyList({Property("query", kPropertyTypeString)}),
            [](const PropertyList& properties) -> ToolResult {
                auto result = ultron::SearchWikipedia(properties["query"].value<std::string>());
                if (!result) {
                    return std::unexpected(result.error());
                }
                return *result;
            });

        // Telegram messages (token entered in the WiFi settings portal)
        ultron::TelegramBot::GetInstance().Start();

        mcp.AddTool("self.telegram.send_message",
            "Send a Telegram message to one of the user's contacts (family). Use it when the user asks "
            "to send, tell or write something to someone. `to` is the contact's first name, or 'todos' "
            "for everyone. Write the text as the user wants it delivered (you may fix spelling). "
            "If the contact is unknown, call self.telegram.list_contacts and ask the user.",
            PropertyList({Property("to", kPropertyTypeString), Property("text", kPropertyTypeString)}),
            [](const PropertyList& properties) -> ToolResult {
                auto result = ultron::TelegramBot::GetInstance().Send(properties["to"].value<std::string>(),
                                                                       properties["text"].value<std::string>());
                if (!result) {
                    return std::unexpected(result.error());
                }
                return *result;
            });

        mcp.AddTool("self.telegram.list_contacts",
            "List the Telegram contacts Ultron can send messages to.",
            PropertyList(),
            [](const PropertyList& properties) -> ToolResult {
                return ultron::TelegramBot::GetInstance().ListContacts();
            });

        mcp.AddTool("self.telegram.read_messages",
            "Read the latest Telegram messages received from the user's contacts.",
            PropertyList(),
            [](const PropertyList& properties) -> ToolResult {
                return ultron::TelegramBot::GetInstance().ReadMessages();
            });

        mcp.AddTool("self.radio.play",
            "Play an internet radio station on Ultron's speaker. Use it when the user asks for the radio "
            "or a specific station (e.g. Cooperativa, Bio Bio, ADN, Futuro, Rock & Pop, Pudahuel, "
            "Concierto, Oasis, Infinita). Pass just the station name, without words like 'radio'. "
            "After calling it, confirm in a few words; the conversation will close and the music "
            "starts. Saying the wake word pauses the radio; it resumes when the conversation ends.",
            PropertyList({Property("station", kPropertyTypeString)}),
            [](const PropertyList& properties) -> ToolResult {
                auto station = properties["station"].value<std::string>();
                auto result = ultron::RadioPlayer::GetInstance().Play(station);
                if (!result) {
                    return std::unexpected(result.error());
                }
                return "Sintonizando " + *result;
            });

        mcp.AddTool("self.radio.stop",
            "Turn the radio off for good (it will not resume after the conversation).",
            PropertyList(),
            [](const PropertyList& properties) -> ToolResult {
                ultron::RadioPlayer::GetInstance().Stop();
                return true;
            });

        mcp.AddTool("self.radio.status",
            "Tell which radio station is on, if any.",
            PropertyList(),
            [](const PropertyList& properties) -> ToolResult {
                auto name = ultron::RadioPlayer::GetInstance().CurrentStation();
                return name.empty() ? std::string("La radio esta apagada") : "Sonando: " + name;
            });
    }

protected:
    void AddPortalSettings(std::vector<wifi_config::Group>& groups) override {
        static constexpr wifi_config::Translation kTelegramTranslations[] = {
            {"es-ES", "title", "Telegram"},
            {"es-ES", "token.label", "Token del bot de Telegram"},
            {"es-ES", "token.help", "Pega el token que te dio @BotFather. Borra el campo para desactivar."},
            {"es-ES", "token.invalid", "El token no es valido. Debe verse como 123456789:ABC..."},
        };
        static constexpr char kPlaceholder[] = "\xE2\x80\xA2\xE2\x80\xA2\xE2\x80\xA2\xE2\x80\xA2";
        groups.push_back({
            .id = "telegram",
            .title = "Telegram",
            .help = "Ultron sends and reads Telegram messages through your bot.",
            .fields = {{.id = "token",
                        .label = "Telegram bot token",
                        .help = "Paste the token from @BotFather. Clear the field to disable.",
                        .max_length = ultron::TelegramBot::kTokenMaxLength,
                        .clearable = true}},
            .translations = kTelegramTranslations,
            .load = [] {
                return wifi_config::Values{
                    {"token", std::string(ultron::TelegramBot::HasToken() ? kPlaceholder : "")}};
            },
            .save = [](const wifi_config::Values& values) -> wifi_config::SaveResult {
                auto it = values.find("token");
                if (it == values.end()) {
                    return {};
                }
                const auto& token = std::get<std::string>(it->second);
                if (token == kPlaceholder) {
                    return {};
                }
                if (!ultron::TelegramBot::GetInstance().SaveToken(token)) {
                    return {"token", "Invalid token. It looks like 123456789:ABC...", "token.invalid"};
                }
                return {};
            },
        });
    }

public:
    CompactWifiBoardLCD() :
        boot_button_(BOOT_BUTTON_GPIO) {
        InitializeSpi();
        InitializeLcdDisplay();
        InitializeButtons();
        InitializeTools();
        if (DISPLAY_BACKLIGHT_PIN != GPIO_NUM_NC) {
            GetBacklight()->RestoreBrightness();
        }
        
    }

    virtual Led* GetLed() override {
        static SingleLed led(BUILTIN_LED_GPIO);
        return &led;
    }

    virtual AudioCodec* GetAudioCodec() override {
#ifdef AUDIO_I2S_METHOD_SIMPLEX
        static NoAudioCodecSimplex audio_codec(AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_SPK_GPIO_BCLK, AUDIO_I2S_SPK_GPIO_LRCK, AUDIO_I2S_SPK_GPIO_DOUT, AUDIO_I2S_MIC_GPIO_SCK, AUDIO_I2S_MIC_GPIO_WS, AUDIO_I2S_MIC_GPIO_DIN);
#else
        static NoAudioCodecDuplex audio_codec(AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_GPIO_BCLK, AUDIO_I2S_GPIO_WS, AUDIO_I2S_GPIO_DOUT, AUDIO_I2S_GPIO_DIN);
#endif
        return &audio_codec;
    }

    virtual Display* GetDisplay() override {
        return display_;
    }

    virtual Backlight* GetBacklight() override {
        if (DISPLAY_BACKLIGHT_PIN != GPIO_NUM_NC) {
            static PwmBacklight backlight(DISPLAY_BACKLIGHT_PIN, DISPLAY_BACKLIGHT_OUTPUT_INVERT);
            return &backlight;
        }
        return nullptr;
    }
};

DECLARE_BOARD(CompactWifiBoardLCD);
