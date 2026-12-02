// SPDX-License-Identifier: MIT
// Test Jig Firmware: DUT control (EN/IO0) + 8-channel voltage acquisition

#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "driver/usb_serial_jtag.h"
#include "voltage_adc.h"  // K10-3U8 voltage module
#include "rs485_tx.h"
#include "can_tx.h"

static const char *TAG = "JIG";

// Firmware version
#define FIRMWARE_VERSION "V20261202-plusV2"

// plusV2 DUT: RS485 在 DUT 的 MCU 侧已断开，治具不再发送 RS485 测试帧
#ifndef JIG_ENABLE_RS485
#define JIG_ENABLE_RS485 0
#endif

// DUT control pins (driven by S3)
// plusV2: DUT 的 IO0 同时是 IM_OUT_3V3（DUT 启动后会每 100ms 翻转），
// 所以 EN/IO0 改为开漏输出：写 0 = 拉低，写 1 = 释放（高阻，由 DUT 侧上拉）。
// 这样 RUN 之后治具不会和 DUT 的 IO0 输出对冲。
#ifndef DUT_EN_PIN
#define DUT_EN_PIN          4
#endif
#ifndef DUT_IO0_PIN
#define DUT_IO0_PIN         5
#endif

// IGN test output pin - 100ms toggle for optocoupler test
#ifndef IGN_TEST_PIN
#define IGN_TEST_PIN        13  // S3的GPIO13用于IGN光耦测试输出
#endif

// Immobilizer test input pin - detect DUT's IM_OUT
#ifndef IM_IN_PIN
#define IM_IN_PIN           12  // S3的GPIO12用于检测DUT的IM_OUT光耦输出
#endif

// plusV2 jig extension: TAMPER driver (IO7 -> R70 -> 2N7002 Q1 -> CN1-9 / J8.9)
// 每100ms 与 IGN 一起翻转：高 = Q1 导通 = J8.9 接地；DUT 在 IO8 检测翻转
#ifndef TAMPER_DRV_PIN
#define TAMPER_DRV_PIN      7
#endif

// plusV2 jig extension: T6 检测输入 (CN1-5 T6_OUT -> 33k/10k 分压 + 100nF + 3V3 稳压管 -> IO6)
// DUT 自测固件每100ms 翻转 T6，治具计数翻转（同 IM 测试）
#ifndef T6_DET_PIN
#define T6_DET_PIN          6
#endif

// Global variables for IM test results (used by voltage_adc.c)
bool im_test_result = false;
bool im_test_done = false;
// Global variables for T6 test results (used by voltage_adc.c)
bool t6_test_result = false;
bool t6_test_done = false;

// Helper: write to USB-Serial-JTAG console
static void usj_write(const char *s)
{
    if (!s) return;
    size_t n = strlen(s);
    if (n) usb_serial_jtag_write_bytes((const uint8_t*)s, n, 0);
}

// IM test function - execute once when requested
static bool run_im_test(void)
{
    ESP_LOGI(TAG, ">>> Starting IM test (on-demand) <<<");
    usj_write("\r\n[IM TEST] Starting...\r\n");
    
    // Reset test state
    im_test_done = false;
    im_test_result = false;
    
    int initial_level = gpio_get_level(IM_IN_PIN);
    ESP_LOGI(TAG, "IM test: initial level=%d", initial_level);
    
    int last_level = initial_level;
    int toggle_count = 0;
    
    TickType_t start = xTaskGetTickCount();
    TickType_t timeout = pdMS_TO_TICKS(5000);  // 5秒超时
    
    while ((xTaskGetTickCount() - start) < timeout) {
        int level = gpio_get_level(IM_IN_PIN);
        
        if (level != last_level) {
            toggle_count++;
            ESP_LOGI(TAG, "IM test: toggle #%d, level %d->%d", toggle_count, last_level, level);
            last_level = level;
            
            // 检测到至少2次翻转(一个完整周期)就算通过
            if (toggle_count >= 2) {
                ESP_LOGI(TAG, "IM test: detected %d toggles, PASS!", toggle_count);
                usj_write("[IM TEST] PASS (detected toggles)\r\n");
                im_test_result = true;
                im_test_done = true;
                return true;
            }
        }
        
        vTaskDelay(pdMS_TO_TICKS(10));  // 10ms轮询间隔
    }
    
    // 超时则失败
    ESP_LOGW(TAG, "IM test: timeout, only detected %d toggles, FAIL", toggle_count);
    usj_write("[IM TEST] FAIL (timeout, no toggles detected)\r\n");
    im_test_result = false;
    im_test_done = true;
    return false;
}

// T6 test function - count toggles of DUT T6_OUT on IO6 (same method as IM test)
static bool run_t6_test(void)
{
    ESP_LOGI(TAG, ">>> Starting T6 test (on-demand) <<<");
    usj_write("\r\n[T6 TEST] Starting...\r\n");
    t6_test_done = false;
    t6_test_result = false;

    int last_level = gpio_get_level(T6_DET_PIN);
    int toggle_count = 0;
    TickType_t start = xTaskGetTickCount();
    TickType_t timeout = pdMS_TO_TICKS(3000);  // 3秒超时

    while ((xTaskGetTickCount() - start) < timeout) {
        int level = gpio_get_level(T6_DET_PIN);
        if (level != last_level) {
            toggle_count++;
            last_level = level;
            if (toggle_count >= 2) {
                ESP_LOGI(TAG, "T6 test: detected %d toggles, PASS!", toggle_count);
                usj_write("[T6 TEST] PASS (detected toggles)\r\n");
                t6_test_result = true;
                t6_test_done = true;
                return true;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    ESP_LOGW(TAG, "T6 test: timeout, only detected %d toggles, FAIL", toggle_count);
    usj_write("[T6 TEST] FAIL (timeout, no toggles detected)\r\n");
    t6_test_result = false;
    t6_test_done = true;
    return false;
}

// Simple command parser on USB-Serial-JTAG (!BOOT/!RUN/!RST/!VOLTAGE)
static void console_task(void *arg)
{
    uint8_t b;
    char cmd[32]; int len = 0; int in_cmd = 0;
    usj_write("JIG: READY (Control EN/IO0 + Voltage ADC)\r\n");
    usj_write("JIG: Waiting for !GUI_REQUEST_DATA...\r\n");
    while (1) {
        int r = usb_serial_jtag_read_bytes(&b, 1, 10);
        if (r > 0) {
            if (!in_cmd) {
                if (b == '!') { in_cmd = 1; len = 0; }
            } else {
                if (b == '\r' || b == '\n') {
                    cmd[len] = 0;
                    if (!strcmp(cmd, "BOOT")) {
                        usj_write("JIG: BOOT start\r\n");
                        // Robust BOOT sequence for download mode:
                        // 1. Pull IO0 low immediately and hold 200ms
                        gpio_set_level(DUT_IO0_PIN, 0);
                        vTaskDelay(pdMS_TO_TICKS(200));  // IO0 stays low for 200ms
                        // 2. Pull EN low for 300ms (reset pulse)
                        gpio_set_level(DUT_EN_PIN, 0);
                        vTaskDelay(pdMS_TO_TICKS(300));  // EN low for 300ms
                        gpio_set_level(DUT_EN_PIN, 1);   // Release EN (goes high)
                        // 3. Wait another 300ms, then pull IO0 high
                        vTaskDelay(pdMS_TO_TICKS(300));  // Keep IO0 low for 300ms after EN high
                        gpio_set_level(DUT_IO0_PIN, 1);  // Finally release IO0
                        usj_write("JIG: BOOT OK (DUT in bootloader mode)\r\n");
                    } else if (!strcmp(cmd, "RUN")) {
                        usj_write("JIG: RUN start\r\n");
                        // Robust RUN sequence: IO0 high first, wait 300ms, then EN pulse
                        gpio_set_level(DUT_IO0_PIN, 1);
                        vTaskDelay(pdMS_TO_TICKS(300));  // Wait 300ms with IO0 high
                        gpio_set_level(DUT_EN_PIN, 0);
                        vTaskDelay(pdMS_TO_TICKS(300));  // Hold EN low for 300ms
                        gpio_set_level(DUT_EN_PIN, 1);   // Release EN, keep it high
                        usj_write("JIG: RUN OK (DUT running)\r\n");
                    } else if (!strcmp(cmd, "RELEASE")) {
                        // 释放 EN/IO0（开漏写1 = 高阻）
                        gpio_set_level(DUT_IO0_PIN, 1);
                        gpio_set_level(DUT_EN_PIN, 1);
                        usj_write("JIG: EN/IO0 released\r\n");
                    } else if (!strcmp(cmd, "RST")) {
                        usj_write("JIG: RST\r\n");
                        gpio_set_level(DUT_EN_PIN, 0);
                        vTaskDelay(pdMS_TO_TICKS(5));
                        gpio_set_level(DUT_EN_PIN, 1);
                    } else if (!strcmp(cmd, "VOLTAGE")) {
                        usj_write("JIG: Reading 8-channel voltage...\r\n");
                        uint16_t voltages[8] = {0};
                        bool ok = voltage_adc_read_all(voltages);
                        if (ok) {
                            voltage_adc_send_payload(voltages, false);
                            usj_write("JIG: Voltage read OK\r\n");
                        } else {
                            usj_write("JIG: Voltage read FAILED\r\n");
                        }
                    } else if (!strcmp(cmd, "GUI_REQUEST_DATA")) {
                        usj_write("\r\n========================================\r\n");
                        usj_write("JIG: Received !GUI_REQUEST_DATA\r\n");
                        usj_write("JIG: Starting test sequence...\r\n");
                        usj_write("========================================\r\n");
                        
                        // Step 0: Check and reset CAN status before sending (prevent Bus-Off persistence)
                        usj_write("[CAN] Pre-test status check...\r\n");
                        can_tx_check_status();
                        
                        // Step 1: Trigger CAN burst transmission (RS485 disabled for plusV2)
                        // 确保 IO0 已释放，否则 DUT 的 IM 输出(IO0)无法翻转
                        gpio_set_level(DUT_IO0_PIN, 1);
#if JIG_ENABLE_RS485
                        rs485_tx_trigger();
#endif
                        can_tx_trigger();
                        usj_write("[CAN] Triggered 100 message burst\r\n");
                        
                        // Step 2: Run IM test
                        bool im_ok = run_im_test();

                        // Step 2b: Run T6 test (DUT toggles T6_OUT, jig IO6 counts)
                        bool t6_ok = run_t6_test();
                        
                        // Step 3: Read voltage
                        usj_write("\r\n[VOLTAGE ADC] Starting...\r\n");
                        uint16_t voltages[8] = {0};
                        bool voltage_ok = voltage_adc_read_all(voltages);
                        
                        if (voltage_ok) {
                            voltage_adc_send_payload(voltages, true);
                            usj_write("[VOLTAGE ADC] Payload sent to GUI\r\n");
                        } else {
                            usj_write("[VOLTAGE ADC] Read FAILED\r\n");
                        }
                        
                        // Summary
                        usj_write("\r\n========================================\r\n");
                        char summary[128];
                        snprintf(summary, sizeof(summary), 
                                "JIG: Test complete - IM:%s, T6:%s, Voltage:%s\r\n",
                                im_ok ? "PASS" : "FAIL",
                                t6_ok ? "PASS" : "FAIL",
                                voltage_ok ? "OK" : "FAIL");
                        usj_write(summary);
                        usj_write("JIG: Waiting for next !GUI_REQUEST_DATA...\r\n");
                        usj_write("========================================\r\n\r\n");

                        // 丢弃测试期间堆积的请求（旧版 GUI 每 500 ms 发一次），避免测完后又连跑多轮
                        {
                            uint8_t junk[64];
                            int n, dropped = 0;
                            while ((n = usb_serial_jtag_read_bytes(junk, sizeof(junk), 0)) > 0) {
                                dropped += n;
                            }
                            if (dropped > 0) {
                                char m[64];
                                snprintf(m, sizeof(m), "JIG: dropped %d bytes received while busy\r\n", dropped);
                                usj_write(m);
                            }
                        }
                    } else if (!strcmp(cmd, "VERSION")) {
                        usj_write("JIG: Firmware Version ");
                        usj_write(FIRMWARE_VERSION);
                        usj_write("\r\n");
                    } else {
                        usj_write("JIG: UNKNOWN CMD\r\n");
                    }
                    in_cmd = 0; len = 0;
                } else if (len < (int)sizeof(cmd) - 1) {
                    if (b >= 'a' && b <= 'z') b = (uint8_t)(b - 'a' + 'A');
                    cmd[len++] = (char)b;
                }
            }
        } else {
            vTaskDelay(pdMS_TO_TICKS(1));
        }
    }
}

// IGN test task - toggle IGN_TEST_PIN every 100ms for optocoupler test
static void ign_test_task(void *arg)
{
    ESP_LOGI(TAG, ">>> IGN test task STARTING (GPIO%d) <<<", IGN_TEST_PIN);
    usj_write("\r\n>>> IGN test task started, toggling every 100ms... <<<\r\n\r\n");
    
    int level = 0;
    while (1) {
        gpio_set_level(IGN_TEST_PIN, level);
        gpio_set_level(TAMPER_DRV_PIN, level);  // plusV2: TAMPER 环路同步翻转
        level = !level;
        vTaskDelay(pdMS_TO_TICKS(100));  // Toggle every 100ms
    }
}

void app_main(void)
{
    ESP_LOGI(TAG, "========================================");
    ESP_LOGI(TAG, "Test Jig Firmware - DUT Control + Voltage ADC");
    ESP_LOGI(TAG, "DUT Ctrl : EN=%d IO0=%d", DUT_EN_PIN, DUT_IO0_PIN);
    ESP_LOGI(TAG, "Voltage  : UART1 TX=%d RX=%d", VOLTAGE_UART_TX, VOLTAGE_UART_RX);
    ESP_LOGI(TAG, "========================================");

    // EN / IO0: open-drain (plusV2, avoid contention with DUT IM output on IO0)
    gpio_config_t od_conf = {
        .pin_bit_mask = (1ULL << DUT_EN_PIN) | (1ULL << DUT_IO0_PIN),
        .mode = GPIO_MODE_OUTPUT_OD,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&od_conf));

    // IGN test output + TAMPER driver: push-pull
    gpio_config_t out_conf = {
        .pin_bit_mask = (1ULL << IGN_TEST_PIN) | (1ULL << TAMPER_DRV_PIN),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    // Set drive strength to maximum for push-pull output
    ESP_ERROR_CHECK(gpio_config(&out_conf));
    ESP_ERROR_CHECK(gpio_set_drive_capability(DUT_EN_PIN, GPIO_DRIVE_CAP_3));
    ESP_ERROR_CHECK(gpio_set_drive_capability(DUT_IO0_PIN, GPIO_DRIVE_CAP_3));
    ESP_ERROR_CHECK(gpio_set_drive_capability(IGN_TEST_PIN, GPIO_DRIVE_CAP_3));
    gpio_set_level(DUT_EN_PIN, 1);
    gpio_set_level(DUT_IO0_PIN, 1);
    gpio_set_level(IGN_TEST_PIN, 0);  // IGN test pin starts LOW
    gpio_set_level(TAMPER_DRV_PIN, 0);  // Q1 off (J8.9 released)

    // Configure IM_IN as input with pull-up
    gpio_config_t in_conf = {
        .pin_bit_mask = (1ULL << IM_IN_PIN),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&in_conf));

    // T6_DET input: no internal pull (board has 33k/10k divider to GND)
    gpio_config_t t6_conf = {
        .pin_bit_mask = (1ULL << T6_DET_PIN),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&t6_conf));

    // USB-Serial-JTAG console
    usb_serial_jtag_driver_config_t usj_cfg = {
        .tx_buffer_size = 1024,
        .rx_buffer_size = 1024,
    };
    ESP_ERROR_CHECK(usb_serial_jtag_driver_install(&usj_cfg));

    // Initialize voltage ADC module
    ESP_LOGI(TAG, "Initializing voltage ADC...");
    voltage_adc_init();
    
    // Load default calibration parameters
    // 根据测试：AI1 读取 4801 mV (实际 4620 mV)，需要 -181 mV 校正
    ESP_LOGI(TAG, "Loading calibration parameters...");
    voltage_adc_load_default_calibration();
    
    ESP_LOGI(TAG, "Voltage ADC initialized with calibration");

#if JIG_ENABLE_RS485
    // Initialize and start RS485 TX task (won't affect other functionality)
    ESP_LOGI(TAG, "Initializing RS485 TX module...");
    if (rs485_tx_init()) {
        rs485_tx_start();
        ESP_LOGI(TAG, "RS485 TX started");
    } else {
        ESP_LOGW(TAG, "RS485 TX init failed (RS485 disabled)");
    }
#else
    ESP_LOGI(TAG, "RS485 TX disabled (plusV2 DUT has no MCU-side RS485)");
#endif

    // Initialize and start CAN TX task (sends 01..08 periodically)
    ESP_LOGI(TAG, "Initializing CAN TX module...");
    if (can_tx_init()) {
        can_tx_start();
        ESP_LOGI(TAG, "CAN TX started");
    } else {
        ESP_LOGW(TAG, "CAN TX init failed (CAN disabled)");
    }

    // Start console task
    ESP_LOGI(TAG, "Creating console task...");
    xTaskCreate(console_task, "console", 4096, NULL, 5, NULL);
    
    // 不再自动周期读取电压和IM测试，仅响应 !GUI_REQUEST_DATA

    // Start IGN test task (continuously toggle IGN_TEST_PIN every 100ms)
    ESP_LOGI(TAG, "Creating IGN test task...");
    BaseType_t ret = xTaskCreate(ign_test_task, "ign_test", 2048, NULL, 3, NULL);
    if (ret == pdPASS) {
        ESP_LOGI(TAG, "IGN test task created successfully");
    } else {
        ESP_LOGE(TAG, "FAILED to create IGN test task!");
    }

    ESP_LOGI(TAG, "Control running. Commands: !BOOT !RUN !RELEASE !RST !VOLTAGE !GUI_REQUEST_DATA !VERSION");
    ESP_LOGI(TAG, "Handshake mode: send !GUI_REQUEST_DATA to trigger IM test + voltage reading");
    ESP_LOGI(TAG, "IGN test auto-toggling enabled (every 100ms on GPIO%d)", IGN_TEST_PIN);
    ESP_LOGI(TAG, "IM test will run on-demand when !GUI_REQUEST_DATA received");
    ESP_LOGI(TAG, "TAMPER driver toggling with IGN on GPIO%d; T6 test on GPIO%d (on-demand)", TAMPER_DRV_PIN, T6_DET_PIN);
    ESP_LOGI(TAG, "Firmware Version: %s", FIRMWARE_VERSION);
    ESP_LOGI(TAG, "========================================");
}
