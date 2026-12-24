// Pin map for the Waveshare ESP32-S3-Touch-AMOLED-1.43(-B).
// Source: Waveshare's demo code (waveshareteam/ESP32-S3-Touch-AMOLED-1.43, examples/factory and
// examples/arduino), not a retailer pinout.
#pragma once

// AMOLED, QSPI on SPI2
#define PIN_LCD_CS 9
#define PIN_LCD_SCLK 10
#define PIN_LCD_D0 11
#define PIN_LCD_D1 12
#define PIN_LCD_D2 13
#define PIN_LCD_D3 14
#define PIN_LCD_RST 21
#define PIN_LCD_EN 42 // panel power enable, active high

#define LCD_WIDTH 466
#define LCD_HEIGHT 466

// I2C bus shared by touch (0x38), IMU, and RTC
#define PIN_I2C_SDA 47
#define PIN_I2C_SCL 48
#define I2C_ADDR_TOUCH 0x38

// microSD. Only CLK/CMD/D0 are wired, so SDMMC runs in 1-bit mode. GPIO38 is the card's
// DAT3/CS line; it must idle high in SDMMC mode.
#define PIN_SD_CLK 41
#define PIN_SD_CMD 39
#define PIN_SD_D0 40
#define PIN_SD_D3 38
