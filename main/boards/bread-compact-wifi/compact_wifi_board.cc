#include "wifi_board.h"
#include "codecs/no_audio_codec.h"
#include "display/oled_display.h"
#include "system_reset.h"
#include "application.h"
#include "button.h"
#include "config.h"
#include "mcp_server.h"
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
#include <cstring>
#include <cmath>
#include <vector>

#ifdef SH1106
#include <esp_lcd_panel_sh1106.h>
#endif

#define TAG "CompactWifiBoard"

#define DISPLAY2_SDA_PIN GPIO_NUM_10
#define DISPLAY2_SCL_PIN GPIO_NUM_11

class CompactWifiBoard : public WifiBoard {
private:
    i2c_master_bus_handle_t display_i2c_bus_;
    esp_lcd_panel_io_handle_t panel_io_ = nullptr;
    esp_lcd_panel_handle_t panel_ = nullptr;
    Display* display_ = nullptr;

    i2c_master_bus_handle_t display2_i2c_bus_ = nullptr;
    esp_lcd_panel_io_handle_t panel2_io_ = nullptr;
    esp_lcd_panel_handle_t panel2_ = nullptr;
    lv_display_t* lvgl_disp2_ = nullptr;
    uint8_t* disp2_buf_ = nullptr;

    Button boot_button_;
    Button touch_button_;
    Button volume_up_button_;
    Button volume_down_button_;

    lv_obj_t* eye_scr_ = nullptr;
    lv_obj_t* eye_l_ = nullptr;
    lv_obj_t* eye_r_ = nullptr;
    lv_obj_t* pupil_l_ = nullptr;
    lv_obj_t* pupil_r_ = nullptr;
    lv_obj_t* lid_l_ = nullptr;
    lv_obj_t* lid_r_ = nullptr;
    lv_obj_t* top_lid_l_ = nullptr;
    lv_obj_t* top_lid_r_ = nullptr;

    lv_obj_t* scr2_root_ = nullptr;
    lv_obj_t* title2_label_ = nullptr;
    lv_obj_t* main2_label_ = nullptr;
    lv_obj_t* sub2_label_ = nullptr;

    esp_timer_handle_t ui_timer_ = nullptr;

    std::string weather_temp_ = "--.- C";
    std::string weather_desc_ = "Loading...";
    bool weather_fetching_ = false;
    int64_t last_weather_us_ = 0;

    int64_t timer_end_us_ = 0;
    int timer_alert_ticks_ = 0;
    bool timer_beeping_ = false;

    lv_color_t ColBg() { return lv_color_white(); }
    lv_color_t ColFg() { return lv_color_black(); }

    static void TimerBeepTask(void* arg) {
        auto* self = static_cast<CompactWifiBoard*>(arg);
        auto codec = self->GetAudioCodec();
        if (codec) {
            codec->EnableOutput(true);
            int sr = codec->output_sample_rate();
            if (sr <= 0) sr = 24000;
            int chunk_samples = sr / 8;
            std::vector<int16_t> tone_hi(chunk_samples);
            std::vector<int16_t> tone_lo(chunk_samples);
            std::vector<int16_t> silence(chunk_samples, 0);

            for (int i = 0; i < chunk_samples; i++) {
                tone_lo[i] = (int16_t)(12000.0f * sinf(2.0f * 3.1415926f * 880.0f * i / sr));
                tone_hi[i] = (int16_t)(12000.0f * sinf(2.0f * 3.1415926f * 1175.0f * i / sr));
            }

            for (int rep = 0; rep < 5 && self->timer_alert_ticks_ > 0; rep++) {
                codec->OutputData(tone_lo);
                codec->OutputData(tone_hi);
                codec->OutputData(silence);
                vTaskDelay(pdMS_TO_TICKS(150));
            }
        }
        self->timer_beeping_ = false;
        vTaskDelete(NULL);
    }

    void StartTimerAlarmSound() {
        if (!timer_beeping_) {
            timer_beeping_ = true;
            xTaskCreate(TimerBeepTask, "timer_beep", 4096, this, 4, NULL);
        }
    }

    static void Disp2FlushCb(lv_display_t* disp, const lv_area_t* area, uint8_t* px_map) {
        auto* self = static_cast<CompactWifiBoard*>(lv_display_get_user_data(disp));
        if (!self || !self->panel2_) {
            lv_display_flush_ready(disp);
            return;
        }
        uint8_t* src = px_map + 8;
        static uint8_t oled_buf[128 * 64 / 8];
        memset(oled_buf, 0, sizeof(oled_buf));

        for (int y = 0; y < 64; y++) {
            for (int x = 0; x < 128; x++) {
                uint8_t bit = (src[y * 16 + (x >> 3)] >> (7 - (x & 7))) & 1;
                if (!bit) {
                    oled_buf[(y >> 3) * 128 + x] |= (1 << (y & 7));
                }
            }
        }
        esp_lcd_panel_draw_bitmap(self->panel2_, 0, 0, 128, 64, oled_buf);
        lv_display_flush_ready(disp);
    }

    void InitializeSecondDisplay() {
        i2c_master_bus_config_t bus_cfg = {
            .i2c_port = (i2c_port_t)1,
            .sda_io_num = DISPLAY2_SDA_PIN,
            .scl_io_num = DISPLAY2_SCL_PIN,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .intr_priority = 0,
            .trans_queue_depth = 0,
            .flags = { .enable_internal_pullup = 1 },
        };
        if (i2c_new_master_bus(&bus_cfg, &display2_i2c_bus_) != ESP_OK) {
            return;
        }

        esp_lcd_panel_io_i2c_config_t io_cfg = {
            .dev_addr = 0x3C,
            .scl_speed_hz = 400 * 1000,
            .control_phase_bytes = 1,
            .dc_bit_offset = 6,
            .lcd_cmd_bits = 8,
            .lcd_param_bits = 8,
            .on_color_trans_done = nullptr,
            .user_ctx = nullptr,
            .flags = { .dc_low_on_data = 0, .disable_control_phase = 0 },
        };
        if (esp_lcd_new_panel_io_i2c(display2_i2c_bus_, &io_cfg, &panel2_io_) != ESP_OK) {
            return;
        }

        esp_lcd_panel_dev_config_t panel_cfg = {};
        panel_cfg.reset_gpio_num = GPIO_NUM_NC;
        panel_cfg.bits_per_pixel = 1;
        esp_lcd_panel_ssd1306_config_t ssd_cfg = { .height = 64 };
        panel_cfg.vendor_config = &ssd_cfg;

        if (esp_lcd_new_panel_ssd1306(panel2_io_, &panel_cfg, &panel2_) != ESP_OK) {
            return;
        }
        esp_lcd_panel_reset(panel2_);
        if (esp_lcd_panel_init(panel2_) != ESP_OK) {
            panel2_ = nullptr;
            return;
        }
        esp_lcd_panel_mirror(panel2_, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y);
        esp_lcd_panel_invert_color(panel2_, false);
        esp_lcd_panel_disp_on_off(panel2_, true);

        DisplayLockGuard lock(display_);
        lvgl_disp2_ = lv_display_create(128, 64);
        lv_display_set_color_format(lvgl_disp2_, LV_COLOR_FORMAT_I1);
        lv_display_set_user_data(lvgl_disp2_, this);
        lv_display_set_flush_cb(lvgl_disp2_, Disp2FlushCb);

        size_t buf_sz = (128 * 64 / 8) + 8;
        disp2_buf_ = (uint8_t*)heap_caps_malloc(buf_sz, MALLOC_CAP_DMA);
        lv_display_set_buffers(lvgl_disp2_, disp2_buf_, nullptr, buf_sz, LV_DISPLAY_RENDER_MODE_FULL);

        scr2_root_ = lv_display_get_screen_active(lvgl_disp2_);
        lv_obj_set_style_bg_color(scr2_root_, ColBg(), 0);
        lv_obj_set_style_bg_opa(scr2_root_, LV_OPA_COVER, 0);
        lv_obj_set_style_pad_all(scr2_root_, 0, 0);
        lv_obj_clear_flag(scr2_root_, LV_OBJ_FLAG_SCROLLABLE);

        title2_label_ = lv_label_create(scr2_root_);
        lv_obj_set_style_text_color(title2_label_, ColFg(), 0);
        lv_obj_align(title2_label_, LV_ALIGN_TOP_MID, 0, 2);
        lv_label_set_text(title2_label_, "TAGANROG");

        main2_label_ = lv_label_create(scr2_root_);
        lv_obj_set_style_text_color(main2_label_, ColFg(), 0);
        lv_obj_set_style_transform_pivot_x(main2_label_, LV_PCT(50), 0);
        lv_obj_set_style_transform_pivot_y(main2_label_, LV_PCT(50), 0);
        lv_obj_set_style_transform_scale(main2_label_, 512, 0);
        lv_obj_align(main2_label_, LV_ALIGN_CENTER, 0, -2);
        lv_label_set_text(main2_label_, "--:--");

        sub2_label_ = lv_label_create(scr2_root_);
        lv_obj_set_style_text_color(sub2_label_, ColFg(), 0);
        lv_obj_align(sub2_label_, LV_ALIGN_BOTTOM_MID, 0, -2);
        lv_label_set_text(sub2_label_, "Sync NTP...");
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
                    int total = 0, r = 0;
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

    void InitFirstEyeOverlay() {
        DisplayLockGuard lock(display_);
        lv_obj_t* parent = lv_layer_top();
        eye_scr_ = lv_obj_create(parent);
        lv_obj_set_size(eye_scr_, DISPLAY_WIDTH, DISPLAY_HEIGHT);
        lv_obj_set_pos(eye_scr_, 0, 0);
        lv_obj_set_style_bg_color(eye_scr_, ColBg(), 0);
        lv_obj_set_style_bg_opa(eye_scr_, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(eye_scr_, 0, 0);
        lv_obj_set_style_radius(eye_scr_, 0, 0);
        lv_obj_set_style_pad_all(eye_scr_, 0, 0);
        lv_obj_clear_flag(eye_scr_, LV_OBJ_FLAG_SCROLLABLE);

        eye_l_ = lv_obj_create(eye_scr_);
        lv_obj_set_size(eye_l_, 38, 46);
        lv_obj_set_pos(eye_l_, 17, 9);
        lv_obj_set_style_bg_color(eye_l_, ColFg(), 0);
        lv_obj_set_style_bg_opa(eye_l_, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(eye_l_, 12, 0);
        lv_obj_set_style_border_width(eye_l_, 0, 0);
        lv_obj_clear_flag(eye_l_, LV_OBJ_FLAG_SCROLLABLE);

        eye_r_ = lv_obj_create(eye_scr_);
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

        lid_l_ = lv_obj_create(eye_scr_);
        lv_obj_set_size(lid_l_, 44, 26);
        lv_obj_set_pos(lid_l_, 14, 64);
        lv_obj_set_style_bg_color(lid_l_, ColBg(), 0);
        lv_obj_set_style_bg_opa(lid_l_, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(lid_l_, 14, 0);
        lv_obj_set_style_border_width(lid_l_, 0, 0);

        lid_r_ = lv_obj_create(eye_scr_);
        lv_obj_set_size(lid_r_, 44, 26);
        lv_obj_set_pos(lid_r_, 70, 64);
        lv_obj_set_style_bg_color(lid_r_, ColBg(), 0);
        lv_obj_set_style_bg_opa(lid_r_, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(lid_r_, 14, 0);
        lv_obj_set_style_border_width(lid_r_, 0, 0);

        top_lid_l_ = lv_obj_create(eye_scr_);
        lv_obj_set_size(top_lid_l_, 44, 30);
        lv_obj_set_pos(top_lid_l_, 14, -30);
        lv_obj_set_style_bg_color(top_lid_l_, ColBg(), 0);
        lv_obj_set_style_bg_opa(top_lid_l_, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(top_lid_l_, 0, 0);

        top_lid_r_ = lv_obj_create(eye_scr_);
        lv_obj_set_size(top_lid_r_, 44, 30);
        lv_obj_set_pos(top_lid_r_, 70, -30);
        lv_obj_set_style_bg_color(top_lid_r_, ColBg(), 0);
        lv_obj_set_style_bg_opa(top_lid_r_, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(top_lid_r_, 0, 0);

        lv_obj_add_flag(eye_scr_, LV_OBJ_FLAG_HIDDEN);
    }
    void AnimateFirstScreenEyes(DeviceState state, bool night_sleep) {
        static int tick = 0;
        static int look_x = 0;
        static int look_y = 0;
        tick++;

        if (night_sleep && state == kDeviceStateIdle && timer_alert_ticks_ == 0) {
            lv_obj_set_size(eye_l_, 38, 12);
            lv_obj_set_size(eye_r_, 38, 12);
            lv_obj_set_pos(eye_l_, 17, 28);
            lv_obj_set_pos(eye_r_, 73, 28);
            lv_obj_add_flag(pupil_l_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(pupil_r_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_pos(lid_l_, 14, 64);
            lv_obj_set_pos(lid_r_, 70, 64);
            lv_obj_set_pos(top_lid_l_, 14, -30);
            lv_obj_set_pos(top_lid_r_, 70, -30);
            return;
        }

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
            lv_obj_set_pos(top_lid_l_, lx - 3, -30);
            lv_obj_set_pos(top_lid_r_, rx - 3, -30);
            return;
        }

        lv_obj_clear_flag(pupil_l_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(pupil_r_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_pos(pupil_l_, 6 + look_x / 2, 6 + look_y / 2);
        lv_obj_set_pos(pupil_r_, 6 + look_x / 2, 6 + look_y / 2);

        if (state == kDeviceStateSpeaking || timer_alert_ticks_ > 0) {
            lv_obj_set_pos(lid_l_, lx - 3, ey + 28);
            lv_obj_set_pos(lid_r_, rx - 3, ey + 28);
            lv_obj_set_pos(top_lid_l_, lx - 3, -30);
            lv_obj_set_pos(top_lid_r_, rx - 3, -30);
        } else if (state == kDeviceStateListening) {
            lv_obj_set_pos(lid_l_, lx - 3, ey + 34);
            lv_obj_set_pos(lid_r_, rx - 3, ey + 34);
            lv_obj_set_pos(top_lid_l_, lx - 3, -30);
            lv_obj_set_pos(top_lid_r_, rx - 3, -30);
        } else {
            lv_obj_set_pos(lid_l_, lx - 3, 64);
            lv_obj_set_pos(lid_r_, rx - 3, 64);
            lv_obj_set_pos(top_lid_l_, lx - 3, -30);
            lv_obj_set_pos(top_lid_r_, rx - 3, -30);
        }
    }

    void UpdateBothDisplays() {
        auto& app = Application::GetInstance();
        DeviceState state = app.GetDeviceState();
        int64_t now_us = esp_timer_get_time();

        if (state == kDeviceStateIdle && ((last_weather_us_ == 0 && now_us > 15000000LL) || (now_us - last_weather_us_ > 900000000LL))) {
            StartWeatherUpdate();
        }

        if (timer_end_us_ > 0 && now_us >= timer_end_us_) {
            timer_end_us_ = 0;
            timer_alert_ticks_ = 30;
            StartTimerAlarmSound();
        }

        setenv("TZ", "UTC0", 1);
        tzset();
        time_t now;
        struct tm timeinfo;
        time(&now);
        localtime_r(&now, &timeinfo);

        bool has_time = (timeinfo.tm_year > (2020 - 1900));
        bool is_night = has_time && (timeinfo.tm_hour >= 23 || timeinfo.tm_hour < 7);

        DisplayLockGuard lock(display_);

        if (state == kDeviceStateStarting || state == kDeviceStateWifiConfiguring || state == kDeviceStateUpgrading) {
            if (eye_scr_) lv_obj_add_flag(eye_scr_, LV_OBJ_FLAG_HIDDEN);
        } else if (eye_scr_) {
            lv_obj_clear_flag(eye_scr_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_foreground(eye_scr_);
            AnimateFirstScreenEyes(state, is_night);
        }

        if (lvgl_disp2_ && scr2_root_) {
            if (timer_alert_ticks_ > 0) {
                timer_alert_ticks_--;
                lv_obj_add_flag(title2_label_, LV_OBJ_FLAG_HIDDEN);
                lv_obj_set_style_transform_scale(main2_label_, 440, 0);
                lv_obj_align(main2_label_, LV_ALIGN_CENTER, 0, -4);
                lv_label_set_text(main2_label_, (timer_alert_ticks_ % 2 == 0) ? "TIME UP!" : "00:00");
                lv_label_set_text(sub2_label_, "Timer finished");
            } else if (timer_end_us_ > 0) {
                int rem_sec = (int)((timer_end_us_ - now_us) / 1000000LL);
                if (rem_sec < 0) rem_sec = 0;
                char tm_buf[16];
                snprintf(tm_buf, sizeof(tm_buf), "%02d:%02d", rem_sec / 60, rem_sec % 60);
                lv_obj_clear_flag(title2_label_, LV_OBJ_FLAG_HIDDEN);
                lv_label_set_text(title2_label_, "TIMER");
                lv_obj_set_style_transform_scale(main2_label_, 512, 0);
                lv_obj_align(main2_label_, LV_ALIGN_CENTER, 0, 0);
                lv_label_set_text(main2_label_, tm_buf);
                lv_label_set_text(sub2_label_, "Countdown...");
            } else {
                int phase = (int)((now_us / 5000000LL) % 2);
                if (phase == 0) {
                    lv_obj_add_flag(title2_label_, LV_OBJ_FLAG_HIDDEN);
                    lv_obj_set_style_transform_scale(main2_label_, 512, 0);
                    lv_obj_align(main2_label_, LV_ALIGN_TOP_MID, 0, 14);
                    if (has_time) {
                        char t_buf[16], d_buf[24];
                        strftime(t_buf, sizeof(t_buf), "%H:%M", &timeinfo);
                        strftime(d_buf, sizeof(d_buf), "%d.%m.%Y", &timeinfo);
                        lv_label_set_text(main2_label_, t_buf);
                        lv_label_set_text(sub2_label_, d_buf);
                    } else {
                        lv_label_set_text(main2_label_, "--:--");
                        lv_label_set_text(sub2_label_, "Sync NTP...");
                    }
                } else {
                    lv_obj_clear_flag(title2_label_, LV_OBJ_FLAG_HIDDEN);
                    lv_label_set_text(title2_label_, "TAGANROG");
                    lv_obj_set_style_transform_scale(main2_label_, 420, 0);
                    lv_obj_align(main2_label_, LV_ALIGN_CENTER, 0, 0);
                    lv_label_set_text(main2_label_, weather_temp_.c_str());
                    lv_label_set_text(sub2_label_, weather_desc_.c_str());
                }
            }
            lv_obj_invalidate(scr2_root_);
        }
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
        boot_button_.OnClick([this]() {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            if (timer_alert_ticks_ > 0) {
                timer_alert_ticks_ = 0;
                return;
            }
            app.ToggleChatState();
        });

        touch_button_.OnPressDown([this]() {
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

        mcp_server.AddTool("self.local.forecast",
            "Read local outside temperature and weather in Taganrog directly from device sensor/cache.",
            PropertyList(),
            [this](const PropertyList& properties) -> ReturnValue {
                if (weather_temp_ == "--.- C") {
                    StartWeatherUpdate();
                    return std::string("Данные для Таганрога обновляются, повтори запрос через 3 секунды.");
                }
                return "Сейчас в Таганроге температура " + weather_temp_ + ", условия: " + weather_desc_;
            });

        mcp_server.AddTool("self.timer.set",
            "Set a countdown timer in seconds on the second display. Set 0 to cancel.",
            PropertyList({
                Property("seconds", kPropertyTypeInteger)
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                int sec = properties["seconds"].value<int>();
                if (sec <= 0) {
                    timer_end_us_ = 0;
                    timer_alert_ticks_ = 0;
                } else {
                    timer_end_us_ = esp_timer_get_time() + (int64_t)sec * 1000000LL;
                    timer_alert_ticks_ = 0;
                }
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
        InitializeSecondDisplay();
        InitializeButtons();
        InitializeTools();

        GetAudioCodec()->SetOutputVolume(60);

        InitFirstEyeOverlay();
        esp_timer_create_args_t timer_args = {
            .callback = [](void* arg) {
                static_cast<CompactWifiBoard*>(arg)->UpdateBothDisplays();
            },
            .arg = this,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "ui_dual_timer"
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
