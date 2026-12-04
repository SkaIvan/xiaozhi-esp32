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
#include <esp_timer.h>
#include <esp_random.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <cJSON.h>
#include <lvgl.h>
#include <time.h>
#include <sys/time.h>
#include <algorithm>
#include <cctype>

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

    lv_obj_t* eye_l_ = nullptr;
    lv_obj_t* eye_r_ = nullptr;
    lv_obj_t* pupil_l_ = nullptr;
    lv_obj_t* pupil_r_ = nullptr;
    lv_obj_t* lid_l_ = nullptr;
    lv_obj_t* lid_r_ = nullptr;

    lv_obj_t* title_label_ = nullptr;
    lv_obj_t* main_label_ = nullptr;
    lv_obj_t* sub_label_ = nullptr;
    esp_timer_handle_t ui_timer_ = nullptr;

    std::string weather_temp_ = "--.- C";
    std::string weather_desc_ = "Loading...";
    bool weather_fetching_ = false;
    int64_t last_weather_us_ = 0;

    bool radio_active_ = false;
    bool radio_pending_ = false;
    int current_station_ = 0; // 0 = Монте-Карло, 1 = Ретро FM, 2 = Радио Рекорд

    lv_color_t ColBg() { return lv_color_white(); }
    lv_color_t ColFg() { return lv_color_black(); }

    void InitCustomOverlay() {
        DisplayLockGuard lock(display_);
        lv_obj_t* parent = lv_layer_top();
        overlay_scr_ = lv_obj_create(parent);
        lv_obj_set_size(overlay_scr_, DISPLAY_WIDTH, DISPLAY_HEIGHT);
        lv_obj_set_pos(overlay_scr_, 0, 0);
        lv_obj_set_style_bg_color(overlay_scr_, ColBg(), 0);
        lv_obj_set_style_bg_opa(overlay_scr_, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(overlay_scr_, 0, 0);
        lv_obj_set_style_radius(overlay_scr_, 0, 0);
        lv_obj_set_style_pad_all(overlay_scr_, 0, 0);
        lv_obj_clear_flag(overlay_scr_, LV_OBJ_FLAG_SCROLLABLE);

        eye_l_ = lv_obj_create(overlay_scr_);
        lv_obj_set_size(eye_l_, 38, 46);
        lv_obj_set_pos(eye_l_, 17, 9);
        lv_obj_set_style_bg_color(eye_l_, ColFg(), 0);
        lv_obj_set_style_bg_opa(eye_l_, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(eye_l_, 12, 0);
        lv_obj_set_style_border_width(eye_l_, 0, 0);
        lv_obj_clear_flag(eye_l_, LV_OBJ_FLAG_SCROLLABLE);

        eye_r_ = lv_obj_create(overlay_scr_);
        lv_obj_set_size(eye_r_, 38, 46);
        lv_obj_set_pos(eye_r_, 73, 9);
        lv_obj_set_style_bg_color(eye_r_, ColFg(), 0);
        lv_obj_set_style_bg_opa(eye_r_, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(eye_r_, 12, 0);
        lv_obj_set_style_border_width(eye_r_, 0, 0);
        lv_obj_clear_flag(eye_r_, LV_OBJ_FLAG_SCROLLABLE);

        pupil_l_ = lv_obj_create(eye_l_);
        lv_obj_set_size(pupil_l_, 10, 10);
        lv_obj_set_pos(pupil_l_, 6, 6);
        lv_obj_set_style_bg_color(pupil_l_, ColBg(), 0);
        lv_obj_set_style_bg_opa(pupil_l_, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(pupil_l_, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_border_width(pupil_l_, 0, 0);

        pupil_r_ = lv_obj_create(eye_r_);
        lv_obj_set_size(pupil_r_, 10, 10);
        lv_obj_set_pos(pupil_r_, 6, 6);
        lv_obj_set_style_bg_color(pupil_r_, ColBg(), 0);
        lv_obj_set_style_bg_opa(pupil_r_, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(pupil_r_, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_border_width(pupil_r_, 0, 0);

        lid_l_ = lv_obj_create(overlay_scr_);
        lv_obj_set_size(lid_l_, 44, 26);
        lv_obj_set_pos(lid_l_, 14, 64);
        lv_obj_set_style_bg_color(lid_l_, ColBg(), 0);
        lv_obj_set_style_bg_opa(lid_l_, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(lid_l_, 14, 0);
        lv_obj_set_style_border_width(lid_l_, 0, 0);

        lid_r_ = lv_obj_create(overlay_scr_);
        lv_obj_set_size(lid_r_, 44, 26);
        lv_obj_set_pos(lid_r_, 70, 64);
        lv_obj_set_style_bg_color(lid_r_, ColBg(), 0);
        lv_obj_set_style_bg_opa(lid_r_, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(lid_r_, 14, 0);
        lv_obj_set_style_border_width(lid_r_, 0, 0);

        title_label_ = lv_label_create(overlay_scr_);
        lv_obj_set_style_text_color(title_label_, ColFg(), 0);
        lv_obj_align(title_label_, LV_ALIGN_TOP_MID, 0, 3);
        lv_label_set_text(title_label_, "");

        main_label_ = lv_label_create(overlay_scr_);
        lv_obj_set_style_text_color(main_label_, ColFg(), 0);
        lv_obj_align(main_label_, LV_ALIGN_CENTER, 0, 0);
        lv_label_set_text(main_label_, "");

        sub_label_ = lv_label_create(overlay_scr_);
        lv_obj_set_style_text_color(sub_label_, ColFg(), 0);
        lv_obj_align(sub_label_, LV_ALIGN_BOTTOM_MID, 0, -3);
        lv_label_set_text(sub_label_, "");

        lv_obj_add_flag(overlay_scr_, LV_OBJ_FLAG_HIDDEN);
    }

    static void WeatherTask(void* arg) {
        auto* self = static_cast<CompactWifiBoard*>(arg);
        std::string host = "api.";
        host += "open-meteo.com";
        std::string url = "http://" + host + "/v1/forecast?latitude=47.23&longitude=38.90";
        url += "&current=temperature_2m,relative_humidity_2m,weather_code";

        esp_http_client_config_t config = {};
        config.url = url.c_str();
        config.timeout_ms = 6000;

        esp_http_client_handle_t client = esp_http_client_init(&config);
        if (client) {
            if (esp_http_client_open(client, 0) == ESP_OK) {
                esp_http_client_fetch_headers(client);
                int status = esp_http_client_get_status_code(client);
                if (status == 200) {
                    char buf[768] = {0};
                    int total = 0;
                    int r = 0;
                    while (total < (int)sizeof(buf) - 1 && (r = esp_http_client_read(client, buf + total, sizeof(buf) - 1 - total)) > 0) {
                        total += r;
                    }
                    if (total > 0) {
                        cJSON* root = cJSON_Parse(buf);
                        if (root) {
                            cJSON* cur = cJSON_GetObjectItem(root, "current");
                            if (cur) {
                                cJSON* t = cJSON_GetObjectItem(cur, "temperature_2m");
                                cJSON* h = cJSON_GetObjectItem(cur, "relative_humidity_2m");
                                cJSON* c = cJSON_GetObjectItem(cur, "weather_code");
                                if (t && cJSON_IsNumber(t)) {
                                    char t_str[24];
                                    snprintf(t_str, sizeof(t_str), "%.1f C", t->valuedouble);
                                    self->weather_temp_ = t_str;
                                }
                                int code = (c && cJSON_IsNumber(c)) ? c->valueint : 0;
                                int hum = (h && cJSON_IsNumber(h)) ? h->valueint : 0;
                                const char* desc = "Clear";
                                if (code >= 1 && code <= 3) desc = "Cloudy";
                                else if (code >= 45 && code <= 48) desc = "Fog";
                                else if (code >= 51 && code <= 67) desc = "Rain";
                                else if (code >= 71 && code <= 77) desc = "Snow";
                                else if (code >= 80) desc = "Storm";
                                char s_str[48];
                                snprintf(s_str, sizeof(s_str), "%s  H:%d%%", desc, hum);
                                self->weather_desc_ = s_str;
                            }
                            cJSON_Delete(root);
                        }
                    }
                } else {
                    char err_str[32];
                    snprintf(err_str, sizeof(err_str), "HTTP %d", status);
                    self->weather_desc_ = err_str;
                }
                esp_http_client_close(client);
            }
            esp_http_client_cleanup(client);
        }
        self->weather_fetching_ = false;
        vTaskDelete(NULL);
    }

    void StartWeatherUpdate() {
        if (!weather_fetching_) {
            weather_fetching_ = true;
            last_weather_us_ = esp_timer_get_time();
            xTaskCreate(WeatherTask, "weather_task", 8192, this, 2, NULL);
        }
    }
    void SetEyesVisible(bool vis) {
        if (vis) {
            lv_obj_clear_flag(eye_l_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(eye_r_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(lid_l_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(lid_r_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(title_label_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(main_label_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(sub_label_, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(eye_l_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(eye_r_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(lid_l_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(lid_r_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(title_label_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(main_label_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(sub_label_, LV_OBJ_FLAG_HIDDEN);
        }
    }

    void AnimateEyes(DeviceState state) {
        static int tick = 0;
        static int look_x = 0;
        static int look_y = 0;
        tick++;

        if (tick % 16 == 0) {
            look_x = (int)(esp_random() % 13) - 6;
            look_y = (int)(esp_random() % 7) - 3;
        }

        bool blink = (tick % 25 == 0);
        int eh = blink ? 4 : 46;
        int ey = (blink ? 30 : 9) + look_y;
        int lx = 17 + look_x;
        int rx = 73 + look_x;

        lv_obj_set_size(eye_l_, 38, eh);
        lv_obj_set_size(eye_r_, 38, eh);
        lv_obj_set_pos(eye_l_, lx, ey);
        lv_obj_set_pos(eye_r_, rx, ey);

        if (blink) {
            lv_obj_add_flag(pupil_l_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(pupil_r_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_pos(lid_l_, lx - 3, 64);
            lv_obj_set_pos(lid_r_, rx - 3, 64);
            return;
        }

        lv_obj_clear_flag(pupil_l_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(pupil_r_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_pos(pupil_l_, 6 + look_x / 2, 6 + look_y / 2);
        lv_obj_set_pos(pupil_r_, 6 + look_x / 2, 6 + look_y / 2);

        if (state == kDeviceStateSpeaking || radio_active_) {
            lv_obj_set_pos(lid_l_, lx - 3, ey + 28);
            lv_obj_set_pos(lid_r_, rx - 3, ey + 28);
        } else if (state == kDeviceStateListening) {
            lv_obj_set_pos(lid_l_, lx - 3, ey + 34);
            lv_obj_set_pos(lid_r_, rx - 3, ey + 34);
        } else {
            lv_obj_set_pos(lid_l_, lx - 3, 64);
            lv_obj_set_pos(lid_r_, rx - 3, 64);
        }
    }

    void StartRadioNow(int idx) {
        if (idx < 0 || idx > 2) idx = 0;
        current_station_ = idx;
        radio_pending_ = false;
        radio_active_ = true;

        auto codec = GetAudioCodec();
        codec->EnableInput(false);
        codec->EnableOutput(true);

        std::string url = "";
        if (current_station_ == 0) {
            url = "http://montecarlo.";
            url += "hostingradio.ru:8000/montecarlo128.mp3";
        } else if (current_station_ == 1) {
            url = "http://retroserver.";
            url += "streamr.ru:8043/retro256.mp3";
        } else {
            url = "http://radiorecord.";
            url += "hostingradio.ru/rr_main128.mp3";
        }
        RadioPlayer::GetInstance().Play(url);
    }

    void StopRadio() {
        radio_pending_ = false;
        radio_active_ = false;
        RadioPlayer::GetInstance().Stop();
        GetAudioCodec()->EnableInput(true);
    }

    void UpdateCustomScreenUI() {
        auto& app = Application::GetInstance();
        DeviceState state = app.GetDeviceState();

        // Ждём, пока вы сами завершите сессию разговора (state станет Idle), и сразу запускаем заказанное радио!
        if (radio_pending_ && state == kDeviceStateIdle) {
            StartRadioNow(current_station_);
        }

        // Пока играет радио — удерживаем микрофон выключенным и динамик включённым
        if (radio_active_) {
            auto codec = GetAudioCodec();
            if (codec->input_enabled()) {
                codec->EnableInput(false);
            }
            if (!codec->output_enabled()) {
                codec->EnableOutput(true);
            }
        }

        if (state == kDeviceStateStarting || state == kDeviceStateWifiConfiguring || state == kDeviceStateUpgrading) {
            DisplayLockGuard lock(display_);
            if (overlay_scr_) lv_obj_add_flag(overlay_scr_, LV_OBJ_FLAG_HIDDEN);
            return;
        }

        if (last_weather_us_ == 0 && state == kDeviceStateIdle && esp_timer_get_time() > 20000000LL) {
            StartWeatherUpdate();
        }

        if (state != kDeviceStateIdle && custom_screen_ != 0) {
            custom_screen_ = 0;
        }

        DisplayLockGuard lock(display_);
        if (!overlay_scr_) return;

        lv_obj_clear_flag(overlay_scr_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(overlay_scr_);

        if (custom_screen_ == 0) {
            SetEyesVisible(true);
            AnimateEyes(state);
        } else if (custom_screen_ == 1) {
            SetEyesVisible(false);
            setenv("TZ", "UTC0", 1);
            tzset();
            time_t now;
            struct tm timeinfo;
            time(&now);
            localtime_r(&now, &timeinfo);

            lv_label_set_text(title_label_, "TAGANROG");
            if (timeinfo.tm_year > (2020 - 1900)) {
                char t_buf[16], d_buf[24];
                strftime(t_buf, sizeof(t_buf), "%H:%M:%S", &timeinfo);
                strftime(d_buf, sizeof(d_buf), "%d.%m.%Y", &timeinfo);
                lv_label_set_text(main_label_, t_buf);
                lv_label_set_text(sub_label_, d_buf);
            } else {
                lv_label_set_text(main_label_, "--:--:--");
                lv_label_set_text(sub_label_, "Sync NTP...");
            }
        } else if (custom_screen_ == 2) {
            SetEyesVisible(false);
            lv_label_set_text(title_label_, "WEATHER");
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
        if (custom_screen_ == 2 && (esp_timer_get_time() - last_weather_us_ > 600000000LL || weather_temp_ == "--.- C")) {
            StartWeatherUpdate();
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
        // 1 короткий тап: если радио играет — выключает его; иначе запускает/завершает чат-сессию
        boot_button_.OnClick([this]() {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            if (radio_active_) {
                StopRadio();
                SwitchScreen(0);
                return;
            }
            GetAudioCodec()->EnableInput(true);
            SwitchScreen(0);
            app.ToggleChatState();
        });

        // Двойной тап: переключение экранов (Глазки -> Часы -> Погода)
        boot_button_.OnDoubleClick([this]() {
            SwitchScreen();
        });

        // Удержание кнопки: включить/выключить радио напрямую (и отключить микрофон)
        boot_button_.OnLongPress([this]() {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() != kDeviceStateIdle) {
                return;
            }
            if (radio_active_) {
                StopRadio();
            } else {
                StartRadioNow(current_station_);
            }
        });

        touch_button_.OnPressDown([this]() {
            if (radio_active_) StopRadio();
            GetAudioCodec()->EnableInput(true);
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

        mcp_server.AddTool("self.radio.station",
            "Select and queue Russian radio station after chat ends: 0 = Monte Carlo, 1 = Retro FM, 2 = Radio Record.",
            PropertyList({
                Property("index", kPropertyTypeInteger)
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                int idx = properties["index"].value<int>();
                if (idx < 0 || idx > 2) idx = 0;
                current_station_ = idx;
                radio_pending_ = true;
                return true;
            });

        mcp_server.AddTool("self.radio.play",
            "Play online internet radio stream after chat ends (Monte Carlo, Retro FM, Radio Record).",
            PropertyList({
                Property("url", kPropertyTypeString)
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                std::string url = properties["url"].value<std::string>();
                std::string low = url;
                std::transform(low.begin(), low.end(), low.begin(), ::tolower);

                if (low.find("retro") != std::string::npos || low.find("ретро") != std::string::npos) {
                    current_station_ = 1;
                } else if (low.find("record") != std::string::npos || low.find("рекорд") != std::string::npos) {
                    current_station_ = 2;
                } else if (low.find("monte") != std::string::npos || low.find("монте") != std::string::npos) {
                    current_station_ = 0;
                }
                radio_pending_ = true;
                return true;
            });

        mcp_server.AddTool("self.radio.stop",
            "Stop playing online internet radio stream.",
            PropertyList(),
            [this](const PropertyList& properties) -> ReturnValue {
                StopRadio();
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
            esp_timer_start_periodic(ui_timer_, 150000);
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


