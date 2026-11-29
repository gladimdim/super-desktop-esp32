// Spotpear ESP32-S3-LCD-1.54 (sp-esp32-s3-1.54-muma). The stock firmware
// identifies itself as "Spotpear_esp32_s3_lcd_1_54_A".
// Pin map taken from upstream xiaozhi main/boards/spotpear/sp-esp32-s3-1.54-muma.
#pragma once

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/spi_master.h"

#define BOARD_LCD_H_RES 240
#define BOARD_LCD_V_RES 240

#define BOARD_LCD_SPI_HOST SPI3_HOST
#define BOARD_LCD_SPI_MODE 0
#define BOARD_LCD_PIN_SCLK GPIO_NUM_4
#define BOARD_LCD_PIN_MOSI GPIO_NUM_2
#define BOARD_LCD_PIN_CS   GPIO_NUM_5
#define BOARD_LCD_PIN_DC   GPIO_NUM_47
#define BOARD_LCD_PIN_RST  GPIO_NUM_38
#define BOARD_LCD_PIN_BL   GPIO_NUM_42
#define BOARD_LCD_BL_ON_LEVEL 0
#define BOARD_LCD_INVERT_COLOR true
#define BOARD_LCD_RGB_ORDER LCD_RGB_ELEMENT_ORDER_RGB

// CST816D on its own bus; chip ID at 0xA3, touch data from 0x02.
#define BOARD_TOUCH_I2C_PORT I2C_NUM_1
#define BOARD_TOUCH_PIN_SDA GPIO_NUM_11
#define BOARD_TOUCH_PIN_SCL GPIO_NUM_7
#define BOARD_TOUCH_PIN_RST GPIO_NUM_6
#define BOARD_TOUCH_PIN_INT GPIO_NUM_12
#define BOARD_TOUCH_ADDR    0x15

// ES8311 codec: control on I2C0, audio on I2S0, NS4150 amplifier enable.
#define BOARD_CODEC_I2C_PORT I2C_NUM_0
#define BOARD_CODEC_PIN_SDA  GPIO_NUM_15
#define BOARD_CODEC_PIN_SCL  GPIO_NUM_14
#define BOARD_AUDIO_PIN_MCLK GPIO_NUM_16
#define BOARD_AUDIO_PIN_WS   GPIO_NUM_45
#define BOARD_AUDIO_PIN_BCLK GPIO_NUM_9
#define BOARD_AUDIO_PIN_DIN  GPIO_NUM_10
#define BOARD_AUDIO_PIN_DOUT GPIO_NUM_8
#define BOARD_AUDIO_PIN_PA   GPIO_NUM_46

// Active low, with an external pull-up.
#define BOARD_PIN_BOOT_BUTTON GPIO_NUM_0

// Held high to keep the board powered from the battery; low + deep sleep
// shuts it down.
#define BOARD_PIN_POWER_HOLD GPIO_NUM_3
