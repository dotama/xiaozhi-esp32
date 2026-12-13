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

// v2.6 移植：电量显示——借板上已常驻供电的 ML307 4G 模块，通过 AT+CBC 读电池电压/充电状态
#include <at_modem.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <mutex>
#include <string>
#include <vector>
#include <cstdio>
#include <cstdlib>

#ifdef SH1106
#include <esp_lcd_panel_sh1106.h>
#endif

#define TAG "CompactWifiBoard"

// 电量轮询总开关：默认 0（关闭）。实测把 4G 模块拉起做 AT 轮询会与 WiFi 音频/供电冲突
// （唤醒卡顿、掉电重启、音乐缓冲不出声）。确认根因后再评估低功耗方案（CFUN=0 只留 ADC/单次读取）。
#ifndef ENABLE_ML307_BATTERY
#define ENABLE_ML307_BATTERY 0
#endif

// ML307 模块在本面包板 PCB 上的串口（与 bread-compact-ml307 版一致：ESP TX=GPIO12, ESP RX=GPIO11）
#ifndef ML307_TX_PIN
#define ML307_TX_PIN GPIO_NUM_12
#endif
#ifndef ML307_RX_PIN
#define ML307_RX_PIN GPIO_NUM_11
#endif

// —— 电量校准：ML307 AT+MADC=1 原始读数（实测约为电池经分压后的 mV）线性映射到 0~100% ——
// 两点校准锚点，实机标定后改这两个常量即可：
//   kBattFullRaw  = 充满、数值不再上涨的平稳值（实测 ~1197）
//   kBattEmptyRaw = 低电量/静置后的低点（先用 810 占位，标到真实空电值后更新）
static constexpr int kBattFullRaw  = 1197;
static constexpr int kBattEmptyRaw = 810;

static int madc_raw_to_percent(int raw) {
    if (kBattFullRaw <= kBattEmptyRaw) return 0;
    long pct = (long)(raw - kBattEmptyRaw) * 100 / (kBattFullRaw - kBattEmptyRaw);
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    return (int)pct;
}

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

    // 电量（经由 ML307 模块 AT+CBC）
    std::unique_ptr<AtModem> ml307_modem_;
    std::mutex battery_mutex_;
    bool battery_valid_ = false;
    int battery_level_ = 0;
    bool battery_charging_ = false;
    bool battery_discharging_ = false;
    TaskHandle_t battery_task_handle_ = nullptr;
    int madc_last_ = -1;   // 最近一次 AT+MADC=1 原始读数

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
        // SSD1306 config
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

        // Reset the display
        ESP_ERROR_CHECK(esp_lcd_panel_reset(panel_));
        if (esp_lcd_panel_init(panel_) != ESP_OK) {
            ESP_LOGE(TAG, "Failed to initialize display");
            display_ = new NoDisplay();
            return;
        }
        ESP_ERROR_CHECK(esp_lcd_panel_invert_color(panel_, false));

        // Set the display to on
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
            if (volume > 100) {
                volume = 100;
            }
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
            if (volume < 0) {
                volume = 0;
            }
            codec->SetOutputVolume(volume);
            GetDisplay()->ShowNotification(Lang::Strings::VOLUME + std::to_string(volume));
        });

        volume_down_button_.OnLongPress([this]() {
            GetAudioCodec()->SetOutputVolume(0);
            GetDisplay()->ShowNotification(Lang::Strings::MUTED);
        });
    }

    // 物联网初始化，逐步迁移到 MCP 协议
    void InitializeTools() {
        static LampController lamp(LAMP_GPIO);
    }

public:
    CompactWifiBoard() :
        boot_button_(BOOT_BUTTON_GPIO),
        touch_button_(TOUCH_BUTTON_GPIO),
        volume_up_button_(VOLUME_UP_BUTTON_GPIO),
        volume_down_button_(VOLUME_DOWN_BUTTON_GPIO) {
        InitializeDisplayI2c();
        InitializeSsd1306Display();
        InitializeButtons();
        InitializeTools();
        // 启动电量轮询任务（借 ML307 模块）
        // 开关：实测常电轮询 4G 模块会与 WiFi 音频/供电冲突（掉电重启、唤醒卡顿），
        //       暂置 0 关闭；确认稳定后再评估低功耗方案（CFUN=0 只留 ADC / 单次读取）
#if ENABLE_ML307_BATTERY
        xTaskCreate(BatteryTaskEntry, "ml307_batt", 6144, this, 3, &battery_task_handle_);
#endif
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

    virtual bool GetBatteryLevel(int& level, bool& charging, bool& discharging) override {
        std::lock_guard<std::mutex> lk(battery_mutex_);
        if (!battery_valid_) {
            return false;
        }
        level = battery_level_;
        charging = battery_charging_;
        discharging = battery_discharging_;
        return true;
    }

    static void BatteryTaskEntry(void* arg) {
        static_cast<CompactWifiBoard*>(arg)->PollBatteryLoop();
        vTaskDelete(nullptr);
    }

    void PollBatteryLoop() {
        // 等 4G 模块上电/AT 就绪
        vTaskDelay(pdMS_TO_TICKS(5000));
        int tries = 0;
        while (tries < 20 && !ml307_modem_) {
            auto detected = AtModem::Detect(ML307_TX_PIN, ML307_RX_PIN, GPIO_NUM_NC, 921600);
            if (detected) {
                ml307_modem_ = std::move(*detected);
                ESP_LOGI(TAG, "Battery: ML307 modem ready for AT+CBC polling");
                break;
            }
            tries++;
            vTaskDelay(pdMS_TO_TICKS(2000));
        }
        if (!ml307_modem_) {
            ESP_LOGW(TAG, "Battery: no ML307 module detected, battery display disabled");
            return;
        }

        auto uart = ml307_modem_->GetAtUart();
        if (!uart) {
            ESP_LOGW(TAG, "Battery: modem has no uart, disabled");
            return;
        }
        // 只解析 +MADC（我们只发 AT+MADC=1，故每条 +MADC 都是电池通道）
        uart->RegisterUrcCallback([this](const std::string& command, const std::vector<AtArgumentValue>& args) {
            if (command != "MADC" || args.empty()) return;
            const AtArgumentValue& a = args[0];
            int v = -1;
            if (a.type == AtArgumentValue::Type::Int) v = a.int_value;
            else if (a.type == AtArgumentValue::Type::Double) v = (int)a.double_value;
            else { char* end = nullptr; v = (int)strtol(a.string_value.c_str(), &end, 10); }
            if (v >= 0) { std::lock_guard<std::mutex> lk(battery_mutex_); madc_last_ = v; }
        });
        ESP_LOGI(TAG, "Battery: module revision = [%s]", ml307_modem_->GetModuleRevision().c_str());

        while (true) {
            { std::lock_guard<std::mutex> lk(battery_mutex_); madc_last_ = -1; }
            // SendCommand 期间不持锁，让 URC 回调线程能写入 madc_last_
            auto r = uart->SendCommand("AT+MADC=1", 2000);
            vTaskDelay(pdMS_TO_TICKS(200));
            std::lock_guard<std::mutex> lk(battery_mutex_);
            if (madc_last_ < 0) {
                ESP_LOGW(TAG, "Battery: MADC=1 read failed (ok=%d)", (int)(bool)r);
            } else {
                int raw = madc_last_;
                int level = madc_raw_to_percent(raw);
                battery_level_ = level;
                battery_valid_ = true;
                // 插着充电时读数会停在高位，用接近满值当“充电中”指示
                battery_charging_ = (raw >= kBattFullRaw - 15);
                battery_discharging_ = !battery_charging_;
                ESP_LOGI(TAG, "Battery raw MADC=1 %d -> %d%% (charging=%d)", raw, level, (int)battery_charging_);
            }
            vTaskDelay(pdMS_TO_TICKS(8000));   // 8 秒轮询一次，省资源
        }
    }
};

DECLARE_BOARD(CompactWifiBoard);
