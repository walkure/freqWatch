// original: http://www.inoshita.jp/freo/view/396
// ESP-IDFのI2Cマスタードライバ(driver/i2c_master.h)で動くように書き換えたもの

#include "AQM1602LCD.h"

#include <string.h>

#include "driver/i2c_master.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

namespace {
constexpr uint8_t AQMI2CLCD_ADDR = 0x3E;
constexpr uint32_t I2C_SPEED_HZ = 100000;
constexpr int I2C_TIMEOUT_MS = 50;

i2c_master_bus_handle_t bus = nullptr;
i2c_master_dev_handle_t dev = nullptr;

void delayMs(uint32_t ms) {
    vTaskDelay(pdMS_TO_TICKS(ms));
}
}

void AQMI2CLCDClass::_writeCommand(uint8_t command) {
    if (!dev) return;
    const uint8_t buf[2] = {0x00, command}; // control byte(コマンドを指定)、command byte
    i2c_master_transmit(dev, buf, sizeof(buf), I2C_TIMEOUT_MS);
    delayMs(20);
}

esp_err_t AQMI2CLCDClass::setup(int volt, gpio_num_t sda, gpio_num_t scl) {
    i2c_master_bus_config_t busConfig = {};
    busConfig.i2c_port = I2C_NUM_0;
    busConfig.sda_io_num = sda;
    busConfig.scl_io_num = scl;
    busConfig.clk_source = I2C_CLK_SRC_DEFAULT;
    busConfig.glitch_ignore_cnt = 7;
    busConfig.flags.enable_internal_pullup = true; // ArduinoのWireと同じく内蔵プルアップを使う
    esp_err_t err = i2c_new_master_bus(&busConfig, &bus);
    if (err != ESP_OK) return err;

    i2c_device_config_t devConfig = {};
    devConfig.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    devConfig.device_address = AQMI2CLCD_ADDR;
    devConfig.scl_speed_hz = I2C_SPEED_HZ;
    err = i2c_master_bus_add_device(bus, &devConfig, &dev);
    if (err != ESP_OK) return err;

    delayMs(100);
    _writeCommand(0x38); // Function set
    _writeCommand(0x39); // IS=1
    _writeCommand(0x14); // Internal OSC frequency

    if (volt == 3) {
        // 3.3V
        _writeCommand(0x73); // Contrast set
        _writeCommand(0x56); // POWER/ICON/Contrast control
    } else /* if(volt == 5) */ {
        // 5V
        _writeCommand(0x7A); // Contrast set
        _writeCommand(0x52); // POWER/ICON/Contrast control
    }
    _writeCommand(0x6C); // Follower control
    _writeCommand(0x38); // Function set
    _writeCommand(0x01); // Clear Display
    _writeCommand(0x0C); // Display ON
    _writeCommand(0x06); // Entry Mode
    return ESP_OK;
}

// LCDモジュールの画面をクリア
void AQMI2CLCDClass::clearScreen(void) {
    _writeCommand(0x01); // Clear Display
}

// LCDモジュール画面内のカーソル位置を移動
//    col : 横(列)方向のカーソル位置(0-15)
//    row : 縦(行)方向のカーソル位置(0-1)
void AQMI2CLCDClass::setLocate(int col, int row) {
    static const int row_offsets[] = {0x00, 0x40};
    // Set DDRAM Adddress : 00H-0FH,40H-4FH
    _writeCommand(0x80 | (col + row_offsets[row]));
}

void AQMI2CLCDClass::print(const char *str) {
    write(reinterpret_cast<const uint8_t *>(str), strlen(str));
}

// 1回の転送で続けて書く。最後の1文字以外はCo=1(後ろにまだcontrol byteが続く)
void AQMI2CLCDClass::write(const uint8_t *buffer, size_t size) {
    if (!dev || size == 0) return;
    uint8_t buf[2 * 40]; // 1行は最大40文字(DDRAM)
    if (size > sizeof(buf) / 2) size = sizeof(buf) / 2;
    for (size_t i = 0; i < size; i++) {
        buf[i * 2] = (i < size - 1) ? 0xC0 : 0x40; // Co = 1 RS = 1 / Co = 0 RS = 1
        buf[i * 2 + 1] = buffer[i];
    }
    i2c_master_transmit(dev, buf, size * 2, I2C_TIMEOUT_MS);
    delayMs(20);
}

void AQMI2CLCDClass::scroll() {
    _writeCommand(0x1B);
}

void AQMI2CLCDClass::returnHome() {
    _writeCommand(0x02);
}

void AQMI2CLCDClass::createChar(uint8_t location, const uint8_t *data) {
    // address maybe 00 -> 07
    _writeCommand(0x40 | (location << 3));

    // write 8bytes
    if (!dev) return;
    uint8_t buf[9];
    buf[0] = 0x40; // control byte(データを指定)
    memcpy(&buf[1], data, 8);
    i2c_master_transmit(dev, buf, sizeof(buf), I2C_TIMEOUT_MS);
    delayMs(1);
}

AQMI2CLCDClass AQMI2CLCD;
