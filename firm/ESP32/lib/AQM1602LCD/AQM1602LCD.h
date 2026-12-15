// original: http://www.inoshita.jp/freo/view/396
// ESP-IDFのI2Cマスタードライバ(driver/i2c_master.h)で動くように書き換えたもの

#pragma once

#include <stddef.h>
#include <stdint.h>

#include "driver/gpio.h"
#include "esp_err.h"

class AQMI2CLCDClass {
  public:
    // volt: 電源電圧(3なら3.3V、それ以外は5V用の設定)。I2Cの線はArduinoのWireの既定と同じSDA=21・SCL=22
    esp_err_t setup(int volt = 3, gpio_num_t sda = GPIO_NUM_21, gpio_num_t scl = GPIO_NUM_22);
    void clearScreen(void);
    void setLocate(int col, int row);
    // 文字列を現在のカーソル位置から書く
    void print(const char *str);
    void write(const uint8_t *buffer, size_t size);
    void scroll();
    void returnHome();
    void createChar(uint8_t location, const uint8_t *data);
  private:
    void _writeCommand(uint8_t command);
};

extern AQMI2CLCDClass AQMI2CLCD;
