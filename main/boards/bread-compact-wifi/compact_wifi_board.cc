#include "wifi_board.h"
#include "codecs/no_audio_codec.h"
#include "display/oled_display.h"
#include "system_reset.h"
#include "application.h"
#include "button.h"
#include "config.h"
#include "mcp_server.h"
#include "radio_player.h"
#include "lamp_controller.h"
#include "led/single_led.h"
#include "assets/lang_config.h"

#include <esp_log.h>
#include <driver/i2c_master.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_panel_vendor.h>
#include <esp_http_client.h>
#include <esp_crt_bundle.h>
#include <esp_timer.h>
#include <cJSON.h>
#include <lvgl.h>
#include <time.h>
#include <sys/time.h>

#ifdef SH1106
#include <esp_lcd_panel_sh1106.h>
#endif

#define TAG "CompactWifiBoard"

class CompactWifiBoard : public WifiBoard {
private:
    i2c_master_bus_handle_t display_i2c_bus_;
    esp_lcd_panel_io_handle_t panel_io_ = nullptr;
    esp_lcd_panel_handle_t panel_ = nullptr;
    Display* display_ = nullptr;
    Button boot_button_;
    Button touch_button_;
    Button volume_up_button_;
    Button volume_down_button_;

    int custom_screen_ = 0; // 0 = Глазки, 1 = Часы и дата, 2 = Погода в Таганроге
    lv_obj_t* overlay_scr_ = nullptr;
    lv_obj_t* title_label_ = nullptr;
    lv_obj_t* main_label_ = nullptr;
    lv_obj_t* sub_label_ = nullptr;
    esp_timer_handle_t ui_timer_ = nullptr;

    std::string weather_temp_ = "--°C";
    std::string weather_desc_ = "Обновление...";
    int64_t last_weather_us_ = 0;

    void InitCustomOverlay() {
        DisplayLockGuard lock(display_);
        overlay_scr_ = lv_obj_create(lv_screen_active());
        lv_obj_set_size(overlay_scr_, DISPLAY_WIDTH, DISPLAY_HEIGHT);
        lv_obj_set_style_bg_color(overlay_scr_, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(overlay_scr_, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(overlay_scr_, 0, 0);
        lv_obj_set_style_pad_all(overlay_scr_, 2, 0);

        title_label_ = lv_label_create(overlay_scr_);
        lv_obj_align(title_label_, LV_ALIGN_TOP_MID, 0, 2);
        lv_label_set_text(title_label_, "");

        main_label_ = lv_label_create(overlay_scr_);
        lv_obj_align(main_label_, LV_ALIGN_CENTER, 0, 0);
        lv_label_set_text(main_label_, "");

        sub_label_ = lv_label_create(overlay_scr_);
        lv_obj_align(sub_label_, LV_ALIGN_BOTTOM_MID, 0, -2);
        lv_label_set_text(sub_label_, "");

        lv_obj_add_flag(overlay_scr_, LV_OBJ_FLAG_HIDDEN);
    }

    void FetchWeatherTaganrog() {
        esp_http_client_config_t config = {};
        config.url = "https://open-meteo.com";
        config.crt_bundle_attach = esp_crt_bundle_attach;
        config.timeout_ms = 6000;

        esp_http_client_handle_t client = esp_http_client_init(&config);
        if (!client) return;

        if (esp_http_client_perform(client) == ESP_OK && esp_http_client_get_status_code(client) == 200) {
            char buf[512] = {0};
            int len = esp_http_client_read_response(client, buf, sizeof(buf) - 1);
            if (len > 0) {
                cJSON* root = cJSON_Parse(buf);
                if (root) {
                    cJSON* cur = cJSON_GetObjectItem(root, "current");
                    if (cur) {
                        cJSON* t = cJSON_GetObjectItem(cur, "temperature_2m");
                        cJSON* h = cJSON_GetObjectItem(cur, "relative_humidity_2m");
                        cJSON* c = cJSON_GetObjectItem(cur, "weather_code");
                        if (t && cJSON_IsNumber(t)) {
                            char t_str[24];
                            snprintf(t_str, sizeof(t_str), "%.1f°C", t->valuedouble);
                            weather_temp_ = t_str;
                        }
                        int code = (c && cJSON_IsNumber(c)) ? c->valueint : 0;
                        int hum = (h && cJSON_IsNumber(h)) ? h->valueint : 0;
                        const char* desc = "Ясно";
                        if (code >= 1 && code <= 3) desc = "Облачно";
                        else if (code >= 45 && code <= 48) desc = "Туман";
                        else if (code >= 51 && code <= 67) desc = "Дождь";
                        else if (code >= 71 && code <= 77) desc = "Снег";
                        else if (code >= 80) desc = "Ливень";
                        char s_str[48];
                        snprintf(s_str, sizeof(s_str), "%s | Вл:%d%%", desc, hum);
                        weather_desc_ = s_str;
                    }
                    cJSON_Delete(root);
                }
            }
        }
        esp_http_client_cleanup(client);
    }
    void UpdateCustomScreenUI() {
        auto& app = Application::GetInstance();
        if (app.GetDeviceState() != kDeviceStateIdle && custom_screen_ != 0) {
            custom_screen_ = 0;
        }

        DisplayLockGuard lock(display_);
        if (!overlay_scr_) return;

        if (custom_screen_ == 0) {
            lv_obj_add_flag(overlay_scr_, LV_OBJ_FLAG_HIDDEN);
            return;
        }

        lv_obj_clear_flag(overlay_scr_, LV_OBJ_FLAG_HIDDEN);

        if (custom_screen_ == 1) {
            setenv("TZ", "MSK-3", 1);
            tzset();
            time_t now;
            struct tm timeinfo;
            time(&now);
            localtime_r(&now, &timeinfo);

            lv_label_set_text(title_label_, "Таганрог");
            if (timeinfo.tm_year > (2020 - 1900)) {
                char t_buf[16], d_buf[24];
                strftime(t_buf, sizeof(t_buf), "%H:%M:%S", &timeinfo);
                strftime(d_buf, sizeof(d_buf), "%d.%m.%Y", &timeinfo);
                lv_label_set_text(main_label_, t_buf);
                lv_label_set_text(sub_label_, d_buf);
            } else {
                lv_label_set_text(main_label_, "--:--");
                lv_label_set_text(sub_label_, "Синхронизация...");
            }
        } else if (custom_screen_ == 2) {
            lv_label_set_text(title_label_, "Погода: Таганрог");
            lv_label_set_text(main_label_, weather_temp_.c_str());
            lv_label_set_text(sub_label_, weather_desc_.c_str());
        }
    }

    void SwitchScreen(int target = -1) {
        if (target >= 0 && target <= 2) {
            custom_screen_ = target;
        } else {
            custom_screen_ = (custom_screen_ + 1) % 3;
        }
        if (custom_screen_ == 2 && (esp_timer_get_time() - last_weather_us_ > 600000000LL || last_weather_us_ == 0)) {
            last_weather_us_ = esp_timer_get_time();
            FetchWeatherTaganrog();
        }
        UpdateCustomScreenUI();
    }

    void InitializeDisplayI2c() {
        i2c_master_bus_config_t bus_config = {
            .i2c_port = (i2c_port_t)0,
            .sda_io_num = DISPLAY_SDA_PIN,
            .scl_io_num = DISPLAY_SCL_PIN,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .intr_priority = 0,
            .trans_queue_depth = 0,
            .flags = {
                .enable_internal_pullup = 1,
            },
        };
        ESP_ERROR_CHECK(i2c_new_master_bus(&bus_config, &display_i2c_bus_));
    }

    void InitializeSsd1306Display() {
        esp_lcd_panel_io_i2c_config_t io_config = {
            .dev_addr = 0x3C,
            .scl_speed_hz = 400 * 1000,
            .control_phase_bytes = 1,
            .dc_bit_offset = 6,
            .lcd_cmd_bits = 8,
            .lcd_param_bits = 8,
            .on_color_trans_done = nullptr,
            .user_ctx = nullptr,
            .flags = {
                .dc_low_on_data = 0,
                .disable_control_phase = 0,
            },
        };
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_i2c(display_i2c_bus_, &io_config, &panel_io_));

        ESP_LOGI(TAG, "Install SSD1306 driver");
        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = GPIO_NUM_NC;
        panel_config.bits_per_pixel = 1;

        esp_lcd_panel_ssd1306_config_t ssd1306_config = {
            .height = static_cast<uint8_t>(DISPLAY_HEIGHT),
        };
        panel_config.vendor_config = &ssd1306_config;

#ifdef SH1106
        ESP_ERROR_CHECK(esp_lcd_new_panel_sh1106(panel_io_, &panel_config, &panel_));
#else
        ESP_ERROR_CHECK(esp_lcd_new_panel_ssd1306(panel_io_, &panel_config, &panel_));
#endif
        ESP_LOGI(TAG, "SSD1306 driver installed");

        ESP_ERROR_CHECK(esp_lcd_panel_reset(panel_));
        if (esp_lcd_panel_init(panel_) != ESP_OK) {
            ESP_LOGE(TAG, "Failed to initialize display");
            display_ = new NoDisplay();
            return;
        }
        ESP_ERROR_CHECK(esp_lcd_panel_invert_color(panel_, false));

        ESP_LOGI(TAG, "Turning display on");
        ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel_, true));

        display_ = new OledDisplay(panel_io_, panel_, DISPLAY_WIDTH, DISPLAY_HEIGHT, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y);
    }

    void InitializeButtons() {
        // Короткое нажатие (GPIO 14) переключает 3 экрана: Глазки -> Часы -> Погода
        boot_button_.OnClick([this]() {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            if (app.GetDeviceState() != kDeviceStateIdle) {
                SwitchScreen(0);
                app.ToggleChatState();
                return;
            }
            SwitchScreen();
        });

        // Удержание (GPIO 14) возвращает на глазки и запускает голосовой диалог
        boot_button_.OnLongPress([this]() {
            auto& app = Application::GetInstance();
            SwitchScreen(0);
            app.ToggleChatState();
        });

        touch_button_.OnPressDown([this]() {
            SwitchScreen(0);
            Application::GetInstance().StartListening();
        });
        touch_button_.OnPressUp([this]() {
            Application::GetInstance().StopListening();
        });

        volume_up_button_.OnClick([this]() {
            auto codec = GetAudioCodec();
            auto volume = codec->output_volume() + 10;
            if (volume > 100) volume = 100;
            codec->SetOutputVolume(volume);
            GetDisplay()->ShowNotification(Lang::Strings::VOLUME + std::to_string(volume));
        });

        volume_up_button_.OnLongPress([this]() {
            GetAudioCodec()->SetOutputVolume(100);
            GetDisplay()->ShowNotification(Lang::Strings::MAX_VOLUME);
        });

        volume_down_button_.OnClick([this]() {
            auto codec = GetAudioCodec();
            auto volume = codec->output_volume() - 10;
            if (volume < 0) volume = 0;
            codec->SetOutputVolume(volume);
            GetDisplay()->ShowNotification(Lang::Strings::VOLUME + std::to_string(volume));
        });

        volume_down_button_.OnLongPress([this]() {
            GetAudioCodec()->SetOutputVolume(0);
            GetDisplay()->ShowNotification(Lang::Strings::MUTED);
        });
    }
    void InitializeTools() {
        static LampController lamp(LAMP_GPIO);
        auto& mcp_server = McpServer::GetInstance();

        mcp_server.AddTool("self.screen.switch",
            "Switch display screen: 0 = eyes, 1 = clock and date, 2 = weather in Taganrog.",
            PropertyList({
                Property("screen", kPropertyTypeInteger)
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                int scr = properties["screen"].value<int>();
                SwitchScreen(scr);
                return true;
            });

        mcp_server.AddTool("self.radio.play",
            "Play online internet radio stream by direct HTTP MP3 URL.",
            PropertyList({
                Property("url", kPropertyTypeString)
            }),
            [](const PropertyList& properties) -> ReturnValue {
                std::string url = properties["url"].value<std::string>();
                RadioPlayer::GetInstance().Play(url);
                return true;
            });

        mcp_server.AddTool("self.radio.stop",
            "Stop playing online internet radio stream.",
            PropertyList(),
            [](const PropertyList& properties) -> ReturnValue {
                RadioPlayer::GetInstance().Stop();
                return true;
            });
    }

public:
    CompactWifiBoard() :
        boot_button_(BOOT_BUTTON_GPIO, true),
        touch_button_(TOUCH_BUTTON_GPIO, true),
        volume_up_button_(VOLUME_UP_BUTTON_GPIO),
        volume_down_button_(VOLUME_DOWN_BUTTON_GPIO) {
        InitializeDisplayI2c();
        InitializeSsd1306Display();
        InitializeButtons();
        InitializeTools();

        // Устанавливаем безопасную громкость 35%, чтобы голос не прерывался
        GetAudioCodec()->SetOutputVolume(35);

        InitCustomOverlay();
        esp_timer_create_args_t timer_args = {
            .callback = [](void* arg) {
                static_cast<CompactWifiBoard*>(arg)->UpdateCustomScreenUI();
            },
            .arg = this,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "ui_screen_timer"
        };
        if (esp_timer_create(&timer_args, &ui_timer_) == ESP_OK) {
            esp_timer_start_periodic(ui_timer_, 1000000);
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
};

DECLARE_BOARD(CompactWifiBoard);
