#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

#include "board.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/rtc_io.h"
#include "driver/spi_master.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "audio.h"
#include "nvs_flash.h"
#include "sd_store.h"
#include "sdkconfig.h"
#include "ui.h"

static const char *TAG = "sd_board";

static esp_lcd_panel_handle_t s_panel;
static i2c_master_dev_handle_t s_touch;
static lv_display_t *s_display;

static bool on_color_trans_done(esp_lcd_panel_io_handle_t io,
                                esp_lcd_panel_io_event_data_t *event_data,
                                void *user_ctx)
{
    (void)io;
    (void)event_data;
    lv_display_flush_ready((lv_display_t *)user_ctx);
    return false;
}

static void flush_cb(lv_display_t *display, const lv_area_t *area, uint8_t *pixels)
{
    (void)display;
    // ST7789 wants RGB565 high byte first; LVGL stores it native little-endian.
    size_t pixels_count = (size_t)(area->x2 - area->x1 + 1) * (area->y2 - area->y1 + 1);
    lv_draw_sw_rgb565_swap(pixels, pixels_count);
    esp_lcd_panel_draw_bitmap(s_panel, area->x1, area->y1, area->x2 + 1, area->y2 + 1, pixels);
}

static uint32_t tick_get_cb(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static void touch_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    // 0x02: point count, then XH, XL, YH, YL.
    uint8_t reg = 0x02;
    uint8_t buf[5] = {0};
    if (i2c_master_transmit_receive(s_touch, &reg, 1, buf, sizeof(buf), 20) == ESP_OK &&
        (buf[0] & 0x0F) > 0) {
        int x = ((buf[1] & 0x0F) << 8) | buf[2];
        int y = ((buf[3] & 0x0F) << 8) | buf[4];
        if (x >= BOARD_LCD_H_RES) {
            x = BOARD_LCD_H_RES - 1;
        }
        if (y >= BOARD_LCD_V_RES) {
            y = BOARD_LCD_V_RES - 1;
        }
        data->point.x = x;
        data->point.y = y;
        data->state = LV_INDEV_STATE_PRESSED;
    } else {
        data->state = LV_INDEV_STATE_RELEASED;
    }
}

static void power_hold(void)
{
    // Drive the latch from the RTC domain like the stock firmware, and hold
    // it there: a reset (for example a brownout while the speaker plays) then
    // keeps the board on instead of releasing the latch and powering off.
    rtc_gpio_init(BOARD_PIN_POWER_HOLD);
    rtc_gpio_set_direction(BOARD_PIN_POWER_HOLD, RTC_GPIO_MODE_OUTPUT_ONLY);
    rtc_gpio_set_level(BOARD_PIN_POWER_HOLD, 1);
    rtc_gpio_hold_dis(BOARD_PIN_POWER_HOLD);
    rtc_gpio_hold_en(BOARD_PIN_POWER_HOLD);
}

static void display_init(void)
{
    gpio_config_t backlight = {
        .pin_bit_mask = 1ULL << BOARD_LCD_PIN_BL,
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&backlight);
    gpio_set_level(BOARD_LCD_PIN_BL, !BOARD_LCD_BL_ON_LEVEL);

    spi_bus_config_t bus = {
        .mosi_io_num = BOARD_LCD_PIN_MOSI,
        .miso_io_num = -1,
        .sclk_io_num = BOARD_LCD_PIN_SCLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = BOARD_LCD_H_RES * BOARD_LCD_V_RES * 2,
    };
    ESP_ERROR_CHECK(spi_bus_initialize(BOARD_LCD_SPI_HOST, &bus, SPI_DMA_CH_AUTO));

    esp_lcd_panel_io_handle_t io_handle = NULL;
    esp_lcd_panel_io_spi_config_t io_config = {
        .cs_gpio_num = BOARD_LCD_PIN_CS,
        .dc_gpio_num = BOARD_LCD_PIN_DC,
        .spi_mode = BOARD_LCD_SPI_MODE,
        .pclk_hz = 40 * 1000 * 1000,
        .trans_queue_depth = 10,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)BOARD_LCD_SPI_HOST,
                                             &io_config, &io_handle));

    esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = BOARD_LCD_PIN_RST,
        .rgb_ele_order = BOARD_LCD_RGB_ORDER,
        .bits_per_pixel = 16,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(io_handle, &panel_config, &s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_reset(s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_init(s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_swap_xy(s_panel, false));
    ESP_ERROR_CHECK(esp_lcd_panel_mirror(s_panel, false, false));
    ESP_ERROR_CHECK(esp_lcd_panel_invert_color(s_panel, BOARD_LCD_INVERT_COLOR));
    // VCOM setting used by the vendor firmware for this panel.
    uint8_t vcom = 0x38;
    esp_lcd_panel_io_tx_param(io_handle, 0xBB, &vcom, 1);
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(s_panel, true));

    s_display = lv_display_create(BOARD_LCD_H_RES, BOARD_LCD_V_RES);
    lv_display_set_color_format(s_display, LV_COLOR_FORMAT_RGB565);

    size_t buffer_pixels = BOARD_LCD_H_RES * 40;
    void *buffer1 = heap_caps_malloc(buffer_pixels * 2, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    void *buffer2 = heap_caps_malloc(buffer_pixels * 2, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (buffer1 == NULL || buffer2 == NULL) {
        ESP_LOGE(TAG, "no DMA memory for LVGL buffers");
        abort();
    }
    lv_display_set_buffers(s_display, buffer1, buffer2, buffer_pixels * 2,
                           LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(s_display, flush_cb);

    esp_lcd_panel_io_callbacks_t callbacks = {
        .on_color_trans_done = on_color_trans_done,
    };
    ESP_ERROR_CHECK(esp_lcd_panel_io_register_event_callbacks(io_handle, &callbacks, s_display));
}

static void backlight_on(void)
{
    gpio_set_level(BOARD_LCD_PIN_BL, BOARD_LCD_BL_ON_LEVEL);
}

static bool touch_init(void)
{
    gpio_config_t rst_config = {
        .pin_bit_mask = 1ULL << BOARD_TOUCH_PIN_RST,
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&rst_config);
    gpio_set_level(BOARD_TOUCH_PIN_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(BOARD_TOUCH_PIN_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(200));

    i2c_master_bus_config_t bus_config = {
        .i2c_port = BOARD_TOUCH_I2C_PORT,
        .sda_io_num = BOARD_TOUCH_PIN_SDA,
        .scl_io_num = BOARD_TOUCH_PIN_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags = {
            .enable_internal_pullup = true,
        },
    };
    i2c_master_bus_handle_t bus = NULL;
    ESP_ERROR_CHECK(i2c_new_master_bus(&bus_config, &bus));

    i2c_device_config_t dev_config = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = BOARD_TOUCH_ADDR,
        .scl_speed_hz = 400 * 1000,
    };
    ESP_ERROR_CHECK(i2c_master_bus_add_device(bus, &dev_config, &s_touch));

    uint8_t reg = 0xA3;
    uint8_t chip_id = 0;
    esp_err_t err = i2c_master_transmit_receive(s_touch, &reg, 1, &chip_id, 1, 100);
    if (err != ESP_OK) {
        // Boards without the touch layer: the BOOT button drives the UI instead.
        ESP_LOGW(TAG, "no touch controller (%s); using the BOOT button", esp_err_to_name(err));
        return false;
    }
    ESP_LOGI(TAG, "touch CST816D chip id 0x%02x", chip_id);

    lv_indev_t *indev = lv_indev_create();
    lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(indev, touch_read_cb);
    return true;
}

#ifdef CONFIG_SD_GPIO_PROBE
typedef struct {
    bool has_touch;
} gpio_probe_cfg_t;

static void gpio_probe_task(void *arg)
{
    bool has_touch = ((gpio_probe_cfg_t *)arg)->has_touch;
    free(arg);

    // Safe candidate pins only; excludes flash/PSRAM (26-37), USB (19-20),
    // UART0 (43-44), power latch (3), battery ADC (1), LCD, audio, and LED.
    static const int base_pins[] = {0, 13, 17, 18, 21, 39, 40, 41};
    int pins[9];
    int count = 0;
    for (size_t i = 0; i < sizeof(base_pins) / sizeof(base_pins[0]); i++) {
        pins[count++] = base_pins[i];
    }
    if (!has_touch) {
        pins[count++] = 12;
    }

    uint64_t mask = 0;
    for (int i = 0; i < count; i++) {
        if (pins[i] != 0) {
            mask |= 1ULL << pins[i];
        }
    }
    if (mask != 0) {
        gpio_config_t cfg = {
            .pin_bit_mask = mask,
            .mode = GPIO_MODE_INPUT,
            .pull_up_en = GPIO_PULLUP_ENABLE,
        };
        gpio_config(&cfg);
    }

    int last[9];
    for (int i = 0; i < count; i++) {
        last[i] = gpio_get_level((gpio_num_t)pins[i]);
        ESP_LOGI(TAG, "gpio_probe initial: GPIO %d = %d", pins[i], last[i]);
    }
    ESP_LOGI(TAG, "gpio_probe active on %d pins", count);

    while (true) {
        for (int i = 0; i < count; i++) {
            int level = gpio_get_level((gpio_num_t)pins[i]);
            if (level != last[i]) {
                last[i] = level;
                ESP_LOGI(TAG, "gpio_probe: GPIO %d -> %d", pins[i], level);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

static void gpio_probe_start(bool has_touch)
{
    gpio_probe_cfg_t *cfg = malloc(sizeof(*cfg));
    if (cfg != NULL) {
        cfg->has_touch = has_touch;
        xTaskCreate(gpio_probe_task, "gpio_probe", 3072, cfg, 2, NULL);
    }
}
#endif

void app_main(void)
{
    power_hold();
    ESP_LOGI(TAG, "reset reason %d", (int)esp_reset_reason());

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
    sd_store_init();

    lv_init();
    lv_tick_set_cb(tick_get_cb);
    display_init();
    bool has_touch = touch_init();
    audio_init();
    ui_start(has_touch);
#ifdef CONFIG_SD_GPIO_PROBE
    gpio_probe_start(has_touch);
#endif
    backlight_on();

    ESP_LOGI(TAG, "SUPER DESKTOP client started");
}
