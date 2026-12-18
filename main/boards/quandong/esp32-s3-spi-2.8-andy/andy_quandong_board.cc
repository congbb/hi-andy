#include "wifi_board.h"
#include "codecs/es8311_audio_codec.h"
#include "display/lcd_display.h"
#include "esp_lcd_ili9341.h"
#include "application.h"
#include "button.h"
#include "config.h"
#include "ble_scanner.h"
#include "ble_audio_bridge.h"
#include "bt_speaker.h"
#include "bt_speaker_view.h"
#include "improv_serial.h"
#include "mcp_server.h"
#include "home_info.h"
#include "idle_screen.h"
#include "media_player.h"
#include "bontivi.h"
#include "help_view.h"
#include "planner.h"
#include "printer_link.h"
#include "printer_view.h"
#include "face_view.h"
#include "power_save_timer.h"
#include "lvgl_theme.h"
#include <atomic>
#include <ctime>

#include <cstdio>
#include <esp_log.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_touch_ft5x06.h>
#include <esp_lvgl_port.h>
#include "settings.h"
#include <esp_lcd_panel_vendor.h>
#include <driver/i2c_master.h>
#include <driver/spi_common.h>
#include <wifi_station.h>
#include <cJSON.h>

#define TAG "AndyQuandongBoard"

// ILI9341 厂家自定义初始化序列
static const ili9341_lcd_init_cmd_t vendor_specific_init[] = {
    {0xCF, (uint8_t []){0x00, 0xC1, 0x30}, 3, 0},
    {0xED, (uint8_t []){0x64, 0x03, 0x12, 0x81}, 4, 0},
    {0xE8, (uint8_t []){0x85, 0x00, 0x78}, 3, 0},
    {0xCB, (uint8_t []){0x39, 0x2C, 0x00, 0x34, 0x02}, 5, 0},
    {0xF7, (uint8_t []){0x20}, 1, 0},
    {0xEA, (uint8_t []){0x00, 0x00}, 2, 0},
    {0xC0, (uint8_t []){0x13}, 1, 0},
    {0xC1, (uint8_t []){0x13}, 1, 0},
    {0xC5, (uint8_t []){0x22, 0x35}, 2, 0},
    {0xC7, (uint8_t []){0xBD}, 1, 0},
    {0, (uint8_t []){0}, 0x11, 0},
    {0x36, (uint8_t []){0x08}, 1, 0},
    {0xB6, (uint8_t []){0x0A, 0xA2}, 2, 0},
    {0x3A, (uint8_t []){0x55}, 1, 0},
    {0xF6, (uint8_t []){0x01, 0x30}, 2, 0},
    {0xB1, (uint8_t []){0x00, 0x1B}, 2, 0},
    {0xF2, (uint8_t []){0x00}, 1, 0},
    {0x26, (uint8_t []){0x01}, 1, 0},
    {0xE0, (uint8_t []){0x0F, 0x35, 0x31, 0x0B, 0x0E, 0x06, 0x49, 0xA7, 0x33, 0x07, 0x0F, 0x03, 0x0C, 0x0A, 0x00}, 15, 0},
    {0xE1, (uint8_t []){0x00, 0x0A, 0x0F, 0x04, 0x11, 0x08, 0x36, 0x58, 0x4D, 0x07, 0x10, 0x0C, 0x32, 0x34, 0x0F}, 15, 0},
    {0, (uint8_t []){0}, 0x11, 0},
    {0, (uint8_t []){0}, 0x29, 0},
};

// Same screen as the stock one, but short notifications are also drawn on the home screen, which
// otherwise covers them.
class AndyDisplay : public SpiLcdDisplay {
public:
    using SpiLcdDisplay::SpiLcdDisplay;
    void ShowNotification(const char* notification, int duration_ms = 3000) override {
        SpiLcdDisplay::ShowNotification(notification, duration_ms);
        if (notification) IdleScreen::Toast(notification, duration_ms);
    }
    void ShowNotification(const std::string& notification, int duration_ms = 3000) override {
        SpiLcdDisplay::ShowNotification(notification, duration_ms);
        IdleScreen::Toast(notification, duration_ms);
    }

    // Animated robot face (face_view.cc) in place of the stock emoji. Its background follows the
    // light / dark theme.
    //
    // Theme mode (settings "display" / "theme_mode"): "auto" (default) switches by the clock like the
    // idle screen, light from 6:00 to 18:00 and dark at night; a theme the user picks by voice
    // (self.screen.set_theme) is kept ("manual") until self.screen.auto_theme turns auto back on.
    void SetupUI() override {
        SpiLcdDisplay::SetupUI();
        {
            Settings settings("display", false);
            auto_theme_ = settings.GetString("theme_mode", "auto") != "manual";
        }
        DisplayLockGuard lock(this);
        FaceView::Create(lv_screen_active());
        FaceView::SetDark(current_theme_ != nullptr && current_theme_->name() == "dark");
        FaceView::SetEmotion("neutral");
        if (emoji_box_) lv_obj_add_flag(emoji_box_, LV_OBJ_FLAG_HIDDEN);
        ApplyAutoTheme();
        lv_timer_create([](lv_timer_t* t) { static_cast<AndyDisplay*>(lv_timer_get_user_data(t))->ApplyAutoTheme(); },
                        30000, this);
    }
    void SetTheme(Theme* theme) override {
        SpiLcdDisplay::SetTheme(theme);
        {
            DisplayLockGuard lock(this);
            FaceView::SetDark(theme != nullptr && theme->name() == "dark");
        }
        if (!applying_auto_ && auto_theme_) {   // the user chose a theme: stop switching by the clock
            auto_theme_ = false;
            Settings settings("display", true);
            settings.SetString("theme_mode", "manual");
        }
    }
    void SetAutoTheme() {
        auto_theme_ = true;
        {
            Settings settings("display", true);
            settings.SetString("theme_mode", "auto");
        }
        DisplayLockGuard lock(this);
        ApplyAutoTheme();
    }
    bool AutoTheme() const { return auto_theme_; }

private:
    bool auto_theme_ = true;
    bool applying_auto_ = false;

    void ApplyAutoTheme() {
        if (!auto_theme_) return;
        time_t now = time(nullptr);
        struct tm t;
        localtime_r(&now, &t);
        if (t.tm_year < 124) return;   // clock not set yet
        const char* want = (t.tm_hour >= 18 || t.tm_hour < 6) ? "dark" : "light";
        if (current_theme_ != nullptr && current_theme_->name() == want) return;
        auto theme = LvglThemeManager::GetInstance().GetTheme(want);
        if (theme == nullptr) return;
        applying_auto_ = true;
        SetTheme(theme);
        applying_auto_ = false;
    }

public:
    bool SetEmotion(const char* emotion) override {
        if (emotion != nullptr && FaceView::Knows(emotion)) {
            DisplayLockGuard lock(this);
            FaceView::SetEmotion(emotion);
            FaceView::SetVisible(true);
            if (emoji_box_) lv_obj_add_flag(emoji_box_, LV_OBJ_FLAG_HIDDEN);
            return true;
        }
        // Not a face (status icons such as errors or downloads): show the stock icon instead.
        {
            DisplayLockGuard lock(this);
            FaceView::SetVisible(false);
            if (emoji_box_) lv_obj_remove_flag(emoji_box_, LV_OBJ_FLAG_HIDDEN);
        }
        if (SpiLcdDisplay::SetEmotion(emotion)) return true;
        DisplayLockGuard lock(this);
        FaceView::SetEmotion("neutral");
        FaceView::SetVisible(true);
        if (emoji_box_) lv_obj_add_flag(emoji_box_, LV_OBJ_FLAG_HIDDEN);
        return false;
    }
};

class AndyQuandongBoard : public WifiBoard {
private:
    i2c_master_bus_handle_t codec_i2c_bus_;
    Button boot_button_;
    // Who takes the sound instead of the board's speaker: a phone over BLE, or a Bluetooth speaker bridge.
    std::atomic<bool> phone_audio_{false};
    std::atomic<bool> bt_speaker_audio_{false};
    LcdDisplay* display_ = nullptr;
    esp_lcd_touch_handle_t touch_ = nullptr;
    PowerSaveTimer* power_save_timer_ = nullptr;

    // Sleep mode from the web config (advanced options): wifi/sleep_mode, sleep_dim_min, sleep_off_min.
    // Blank fields keep the board default, which is "never" here, so nothing changes until the owner sets
    // a time. cpu_max_freq -1: no light sleep and the wake word keeps listening while the screen is dark.
    // Any activity (wake word, conversation, BOOT, touch, alarm) brings the screen back.
    void InitializePowerSaveTimer() {
        power_save_timer_ = new PowerSaveTimer(-1, -1, -1);
        power_save_timer_->OnEnterSleepMode([]() { IdleScreen::SetPowerSave(1); });
        power_save_timer_->OnExitSleepMode([]() { IdleScreen::SetPowerSave(0); });
        power_save_timer_->OnShutdownRequest([]() { IdleScreen::SetPowerSave(2); });
        IdleScreen::SetWakeHandler([this]() { WakeScreen(); });
        power_save_timer_->SetEnabled(true);
    }

    // Returns true when the screen was dark (dimmed or off), so the caller can swallow that input.
    bool WakeScreen() {
        const bool dark = IdleScreen::PowerSave() != 0;
        if (power_save_timer_) power_save_timer_->WakeUp();
        IdleScreen::SetPowerSave(0);
        return dark;
    }

    static void OnTouchPressed(lv_event_t* e) {
        auto* self = static_cast<AndyQuandongBoard*>(lv_event_get_user_data(e));
        if (self->WakeScreen()) {
            // The first touch on a dark screen only wakes it: do not press whatever is under the finger.
            lv_indev_t* indev = static_cast<lv_indev_t*>(lv_event_get_target(e));   // indev events: target = the indev
            lv_indev_reset(indev, nullptr);
            lv_indev_wait_release(indev);
        }
    }

    void InitializeI2c() {
        i2c_master_bus_config_t i2c_bus_cfg = {
            .i2c_port = I2C_NUM_0,
            .sda_io_num = AUDIO_CODEC_I2C_SDA_PIN,
            .scl_io_num = AUDIO_CODEC_I2C_SCL_PIN,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .intr_priority = 0,
            .trans_queue_depth = 0,
            .flags = {
                .enable_internal_pullup = 1,
            },
        };
        ESP_ERROR_CHECK(i2c_new_master_bus(&i2c_bus_cfg, &codec_i2c_bus_));
    }

    void InitializeSpi() {
        spi_bus_config_t buscfg = {};
        buscfg.mosi_io_num = DISPLAY_SPI_MOSI_PIN;
        buscfg.miso_io_num = GPIO_NUM_NC;
        buscfg.sclk_io_num = DISPLAY_SPI_SCK_PIN;
        buscfg.quadwp_io_num = GPIO_NUM_NC;
        buscfg.quadhd_io_num = GPIO_NUM_NC;
        buscfg.max_transfer_sz = DISPLAY_WIDTH * DISPLAY_HEIGHT * sizeof(uint16_t);
        ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &buscfg, SPI_DMA_CH_AUTO));
    }

    // 板上音频功放使能引脚，需置为低电平
    void InitializeAudioPaEnable() {
        gpio_config_t io_conf = {};
        io_conf.pin_bit_mask = (1ULL << AUDIO_PA_ENABLE_PIN);
        io_conf.mode = GPIO_MODE_OUTPUT;
        io_conf.pull_up_en = GPIO_PULLUP_DISABLE;
        io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
        io_conf.intr_type = GPIO_INTR_DISABLE;
        gpio_config(&io_conf);
        gpio_set_level(AUDIO_PA_ENABLE_PIN, 0);
    }

    // Touch directions: the controller reports the panel in portrait (240 x 320). We always swap x and y
    // for the landscape screen; the two mirror bits are the 4 modes (bit0 = flip up/down, bit1 = flip
    // left/right on screen). The right mode depends on how the touch layer is glued on, so it can be
    // changed on the board: open the server page (press and hold the home screen), put a finger down
    // and press BOOT until the red dot sits under the finger. The choice is saved.
    void ApplyTouchMode(int mode) {
        if (!touch_) return;
        esp_lcd_touch_set_mirror_x(touch_, (mode & 1) != 0);
        esp_lcd_touch_set_mirror_y(touch_, (mode & 2) != 0);
    }

    void InitializeTouch() {
        esp_lcd_touch_config_t tp_cfg = {};
        tp_cfg.x_max = 240;   // raw (portrait) ranges; the library mirrors before it swaps
        tp_cfg.y_max = 320;
        tp_cfg.rst_gpio_num = TOUCH_RST_PIN;
        tp_cfg.int_gpio_num = TOUCH_INT_PIN;
        tp_cfg.levels.reset = 0;
        tp_cfg.levels.interrupt = 0;
        tp_cfg.flags.swap_xy = 1;
        tp_cfg.flags.mirror_x = 0;
        tp_cfg.flags.mirror_y = 0;
        // ES3N28P has no touch panel. Pulse the touch reset, then look for the FT6336G (address 0x38);
        // if nobody answers this is the no-touch board: skip touch and let BOOT drive the server page.
        {
            gpio_config_t rst = {};
            rst.pin_bit_mask = 1ULL << TOUCH_RST_PIN;
            rst.mode = GPIO_MODE_OUTPUT;
            gpio_config(&rst);
            gpio_set_level(TOUCH_RST_PIN, 0);
            vTaskDelay(pdMS_TO_TICKS(20));
            gpio_set_level(TOUCH_RST_PIN, 1);
            vTaskDelay(pdMS_TO_TICKS(150));
            bool found = false;
            for (int i = 0; i < 3 && !found; i++) {
                found = i2c_master_probe(codec_i2c_bus_, 0x38, pdMS_TO_TICKS(100)) == ESP_OK;
                if (!found) vTaskDelay(pdMS_TO_TICKS(50));
            }
            if (!found) {
                ESP_LOGW(TAG, "No touch controller on the I2C bus: this is the no-touch board");
                IdleScreen::SetHasTouch(false);
                return;
            }
        }
        esp_lcd_panel_io_handle_t tp_io = nullptr;
        esp_lcd_panel_io_i2c_config_t tp_io_cfg = ESP_LCD_TOUCH_IO_I2C_FT5x06_CONFIG();
        tp_io_cfg.scl_speed_hz = 400 * 1000;
        // A touch problem must never stop the board from booting: log it and carry on without touch.
        if (esp_lcd_new_panel_io_i2c(codec_i2c_bus_, &tp_io_cfg, &tp_io) != ESP_OK ||
            esp_lcd_touch_new_i2c_ft5x06(tp_io, &tp_cfg, &touch_) != ESP_OK) {
            ESP_LOGE(TAG, "Touch controller not available, continuing without touch");
            touch_ = nullptr;
            IdleScreen::SetHasTouch(false);
            return;
        }
        const lvgl_port_touch_cfg_t touch_cfg = {
            .disp = lv_display_get_default(),
            .handle = touch_,
        };
        lv_indev_t* indev = lvgl_port_add_touch(&touch_cfg);
        if (indev) {
            lv_indev_set_long_press_time(indev, 1200);   // press and hold 1.2 s opens the server page
            lv_indev_add_event_cb(indev, OnTouchPressed, LV_EVENT_PRESSED, this);
        }
        Settings settings("andy", false);
        int mode = settings.GetInt("touch_mode", 0) & 3;
        ApplyTouchMode(mode);
        IdleScreen::SetTouchModeHandler([this](int m) { ApplyTouchMode(m); }, mode);
        ESP_LOGI(TAG, "Touch ready, direction mode %d", mode);
    }

    void InitializeButtons() {
        // Hold BOOT for 2 s on the home screen: opens the server page (needed on the no-touch board).
        boot_button_.OnPressDown([]() { PrinterView::HandlePress(true, IdleScreen::PowerSave() == 0); });
        boot_button_.OnPressUp([]() { PrinterView::HandlePress(false, true); });
        boot_button_.OnLongPress([this]() {
            const bool woke = WakeScreen();
            if (PrinterView::HandleEmergency()) return;   // also when the screen was dark
            if (woke) return;
            if (PrinterView::HandleBootLong()) return;
            IdleScreen::HandleBootLong();
        });
        // 与 bread-compact-wifi 一致：启动期间按下 BOOT 进入配网，否则切换对话状态
        boot_button_.OnClick([this]() {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            // A dark screen (sleep mode): the first click only wakes it.
            if (WakeScreen()) return;
            // The server page uses BOOT to change the touch direction while it is open.
            if (IdleScreen::HandleBoot()) return;
            if (HelpView::HandleBoot()) return;
            if (BtSpeakerView::HandleBoot()) return;
            if (PrinterView::HandleBoot()) return;
            if (BonTivi::HandleBoot()) return;
            // An alarm or timer that is ringing, or music that is playing, is stopped first.
            if (Planner::GetInstance().Ringing()) {
                Planner::GetInstance().StopRinging();
                return;
            }
            if (MediaPlayer::GetInstance().IsActive()) {
                MediaPlayer::GetInstance().Stop();
                return;
            }
            app.ToggleChatState();
        });
    }

    void InitializeIli9341Display() {
        esp_lcd_panel_io_handle_t panel_io = nullptr;
        esp_lcd_panel_handle_t panel = nullptr;

        ESP_LOGD(TAG, "Install panel IO");
        esp_lcd_panel_io_spi_config_t io_config = {};
        io_config.cs_gpio_num = DISPLAY_SPI_CS_PIN;
        io_config.dc_gpio_num = DISPLAY_DC_PIN;
        io_config.spi_mode = 0;
        io_config.pclk_hz = 40 * 1000 * 1000;
        io_config.trans_queue_depth = 10;
        io_config.lcd_cmd_bits = 8;
        io_config.lcd_param_bits = 8;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(SPI2_HOST, &io_config, &panel_io));

        ESP_LOGD(TAG, "Install LCD driver");
        const ili9341_vendor_config_t vendor_config = {
            .init_cmds = &vendor_specific_init[0],
            .init_cmds_size = sizeof(vendor_specific_init) / sizeof(ili9341_lcd_init_cmd_t),
        };

        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = GPIO_NUM_NC;
        panel_config.flags.reset_active_high = 1;
        panel_config.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
        panel_config.bits_per_pixel = 16;
        panel_config.vendor_config = (void *)&vendor_config;
        ESP_ERROR_CHECK(esp_lcd_new_panel_ili9341(panel_io, &panel_config, &panel));

        esp_lcd_panel_reset(panel);
        esp_lcd_panel_init(panel);
        esp_lcd_panel_invert_color(panel, true);
        esp_lcd_panel_swap_xy(panel, DISPLAY_SWAP_XY);
        esp_lcd_panel_mirror(panel, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y);
        esp_lcd_panel_disp_on_off(panel, true);

        display_ = new AndyDisplay(panel_io, panel,
            DISPLAY_WIDTH, DISPLAY_HEIGHT, DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y,
            DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY);
    }


    // MCP tools so the cloud LLM (and the user, by voice) can scan for BLE devices.
    void InitializeBluetoothTools() {
        auto& mcp = McpServer::GetInstance();
        mcp.AddTool(
            "self.bluetooth.scan",
            "Scan for nearby Bluetooth Low Energy (BLE) devices and return them as JSON, "
            "strongest signal first. Use when the user asks to search/detect Bluetooth devices. "
            "Note: this hardware is BLE-only and cannot see or pair with classic Bluetooth speakers; "
            "for speakers use the self.bt_speaker tools when they exist.",
            PropertyList({Property("duration_seconds", kPropertyTypeInteger, 5, 1, 30)}),
            [this](const PropertyList& properties) -> ToolResult {
                int seconds = properties["duration_seconds"].value<int>();
                auto* display = GetDisplay();
                if (display) display->ShowNotification("Dang quet Bluetooth...", seconds * 1000);

                std::string error;
                auto devices = BleScanner::GetInstance().Scan(seconds * 1000, &error);
                if (!error.empty()) {
                    return std::unexpected(error);
                }

                cJSON* array = cJSON_CreateArray();
                std::string summary;
                int shown = 0;
                for (const auto& d : devices) {
                    cJSON* item = cJSON_CreateObject();
                    cJSON_AddStringToObject(item, "name", d.name.c_str());
                    cJSON_AddStringToObject(item, "address", d.address.c_str());
                    cJSON_AddNumberToObject(item, "rssi", d.rssi);
                    cJSON_AddBoolToObject(item, "connectable", d.connectable);
                    cJSON_AddItemToArray(array, item);
                    if (shown < 3) {
                        summary += (shown ? "\n" : "") + BleScanner::Describe(d);
                        shown++;
                    }
                }
                if (display) {
                    display->ShowNotification(
                        devices.empty() ? std::string("Khong thay thiet bi BLE")
                                        : "Tim thay " + std::to_string(devices.size()) + " thiet bi\n" + summary,
                        6000);
                }
                cJSON* root = cJSON_CreateObject();
                cJSON_AddNumberToObject(root, "count", (double)devices.size());
                cJSON_AddItemToObject(root, "devices", array);
                char* text = cJSON_PrintUnformatted(root);
                std::string json = text ? text : "{}";
                cJSON_free(text);
                cJSON_Delete(root);
                return json;
            });
    }

    // Where the weather comes from. By default the relay works out the city from this board's IP address.
    void InitializeHomeTools() {
        auto& mcp = McpServer::GetInstance();
        mcp.AddTool(
            "self.screen.auto_theme",
            "Make the screen switch light / dark by itself again: light by day (6:00-18:00), dark at "
            "night. Use when the user asks for automatic theme, 'tu doi sang toi theo ngay dem'. "
            "(self.screen.set_theme picks one fixed theme and turns this off.)",
            PropertyList(),
            [this](const PropertyList&) -> ToolResult {
                static_cast<AndyDisplay*>(display_)->SetAutoTheme();
                return std::string("Screen theme now follows day and night");
            });
        mcp.AddTool(
            "self.weather.set_city",
            "Choose the city used for the weather, air quality and rain on the home screen, e.g. "
            "'doi thoi tiet sang Da Nang'. Pass an empty city to go back to automatic detection by location. "
            "Give the city name without extra words.",
            PropertyList({Property("city", kPropertyTypeString, std::string(""))}),
            [](const PropertyList& properties) -> ToolResult {
                auto city = properties["city"].value<std::string>();
                HomeInfo::SetCity(city);
                return city.empty() ? std::string("Weather location is automatic again")
                                    : std::string("Weather city set to ") + city;
            });
        mcp.AddTool(
            "self.weather.get",
            "Get the current weather, rain chance, air quality, lunar date and next holiday for the place where "
            "this device is (JSON). Use when the user asks about the weather, rain, air quality, the lunar date "
            "or how many days until Tet.",
            PropertyList(),
            [](const PropertyList&) -> ToolResult {
                HomeData d = HomeInfo::GetInstance().Get();
                if (!d.valid) return std::unexpected(std::string("Weather is not loaded yet, try again in a minute"));
                cJSON* root = cJSON_CreateObject();
                cJSON_AddStringToObject(root, "city", d.city.c_str());
                if (d.has_wx) {
                    cJSON_AddNumberToObject(root, "temperature_c", d.temp);
                    cJSON_AddNumberToObject(root, "feels_like_c", d.feels);
                    cJSON_AddNumberToObject(root, "humidity_percent", d.hum);
                    cJSON_AddStringToObject(root, "sky", d.desc.c_str());
                    cJSON_AddNumberToObject(root, "rain_chance_next_3h_percent", d.pop3);
                    cJSON_AddNumberToObject(root, "hours_until_rain", d.rain_in);
                    cJSON_AddNumberToObject(root, "uv_index_today", d.uv);
                    cJSON_AddNumberToObject(root, "high_today_c", d.tmax);
                    cJSON_AddNumberToObject(root, "low_today_c", d.tmin);
                    if (d.aqi >= 0) cJSON_AddNumberToObject(root, "air_quality_us_aqi", d.aqi);
                }
                char lunar[48];
                snprintf(lunar, sizeof(lunar), "%d/%d am lich nam %s", d.lunar_d, d.lunar_m, d.can_chi.c_str());
                cJSON_AddStringToObject(root, "lunar_date", lunar);
                cJSON_AddStringToObject(root, "next_holiday", d.holiday.c_str());
                cJSON_AddNumberToObject(root, "days_to_next_holiday", d.holiday_days);
                char* text = cJSON_PrintUnformatted(root);
                std::string json = text ? text : "{}";
                cJSON_free(text);
                cJSON_Delete(root);
                return json;
            });
    }

    // Mirror assistant speech to a phone over BLE; the phone plays it on its own Bluetooth speaker.
    void InitializeBlePhoneAudio() {
        auto& bridge = BleAudioBridge::GetInstance();
        Application::GetInstance().GetAudioService().SetTtsTap(
            [](const AudioStreamPacket& p) { BleAudioBridge::GetInstance().Push(p); },
            []() { BleAudioBridge::GetInstance().Clear(); });
        bridge.OnConnectionChanged([this](bool connected) {
            // Silence the on-board speaker while the phone is playing (volume setting is untouched).
            phone_audio_ = connected;
            UpdateLocalMute();
            if (display_) {
                display_->ShowNotification(connected ? "Da noi dien thoai" : "Mat ket noi dien thoai", 3000);
            }
        });
        // Start the BLE host now so the phone can find "ES3C28P" right after boot.
        BleScanner::GetInstance().Initialize();
    }

    void UpdateLocalMute() {
        Application::GetInstance().GetAudioService().SetLocalOutputMuted(phone_audio_ || bt_speaker_audio_);
    }

    // Bluetooth speaker through the bridge board on the UART header (see bt-bridge/). The PCM itself is handed
    // over in IdleScreen's PCM tap.
    void InitializeBtSpeaker() {
        BtSpeaker::Start([this](bool on) {
            bt_speaker_audio_ = on;
            UpdateLocalMute();
            if (display_) display_->ShowNotification(on ? "Da noi loa Bluetooth" : "Phat ra loa cua may", 3000);
        });
    }

public:
    // Configuration hotspot "BonBox-XXXX" and the name the router shows.
    std::string GetWifiSsidPrefix() const override { return "BonBox"; }

    AndyQuandongBoard() : boot_button_(BOOT_BUTTON_GPIO) {
        InitializeI2c();
        InitializeSpi();
        InitializeAudioPaEnable();
        InitializeIli9341Display();
        InitializeTouch();
        InitializeButtons();
        InitializeBluetoothTools();
        InitializeBlePhoneAudio();
        InitializeHomeTools();
        MediaPlayer::RegisterMcpTools();
        BonTivi::RegisterMcpTools();
        HelpView::RegisterMcpTools();
        InitializeBtSpeaker();
        Planner::RegisterMcpTools();
        Planner::GetInstance().Start();
        HomeInfo::GetInstance().Start();
        PrinterLink::GetInstance().Start();
        IdleScreen::Init(display_);
        {
            DisplayLockGuard lock(display_);
            BonTivi::Init(touch_ != nullptr, [this]() { WakeScreen(); });
            HelpView::Init(touch_ != nullptr, [this]() { WakeScreen(); });
            BtSpeakerView::Init(touch_ != nullptr, [this]() { WakeScreen(); });
        }
        ImprovSerial::Start();
        GetBacklight()->SetBrightness(100);
        InitializePowerSaveTimer();
    }

    // The app raises the level for the wake word, a conversation, OTA...: that counts as activity.
    virtual void SetPowerSaveLevel(PowerSaveLevel level) override {
        if (level != PowerSaveLevel::LOW_POWER) WakeScreen();
        WifiBoard::SetPowerSaveLevel(level);
    }

    virtual AudioCodec* GetAudioCodec() override {
        static Es8311AudioCodec audio_codec(
            codec_i2c_bus_,
            I2C_NUM_0,
            AUDIO_INPUT_SAMPLE_RATE,
            AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_GPIO_MCLK,
            AUDIO_I2S_GPIO_BCLK,
            AUDIO_I2S_GPIO_WS,
            AUDIO_I2S_GPIO_DOUT,
            AUDIO_I2S_GPIO_DIN,
            AUDIO_CODEC_PA_PIN,
            AUDIO_CODEC_ES8311_ADDR,
            true,
            true);
        return &audio_codec;
    }

    virtual Display* GetDisplay() override {
        return display_;
    }

    virtual Backlight* GetBacklight() override {
        static PwmBacklight backlight(DISPLAY_BACKLIGHT_PIN, DISPLAY_BACKLIGHT_OUTPUT_INVERT);
        return &backlight;
    }
};

DECLARE_BOARD(AndyQuandongBoard);
