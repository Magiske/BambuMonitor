#pragma once
#include <Arduino.h>

// Guition JC8048W550C pin map
#define LCD_W 800
#define LCD_H 480
#define PIN_BL 2
#define PIN_TP_SDA 19
#define PIN_TP_SCL 20
#define PIN_TP_RST 38
#define PIN_SD_CS 10
#define PIN_SD_MOSI 11
#define PIN_SD_SCK 12
#define PIN_SD_MISO 13

void board_init();                 // display, touch, backlight, LVGL
void board_set_brightness(uint8_t pct);
void lvgl_lock();
void lvgl_unlock();
// Frame buffer currently on screen (RGB565, LCD_W x LCD_H). Stable while the LVGL lock is held.
const uint16_t *board_front_buffer();
