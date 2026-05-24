#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/uart.h"
#include "driver/gpio.h"
#include "driver/i2c.h"
#include "esp_log.h"
#include "esp_err.h"

static const char *TAG = "pzem_oled";

// UART (PZEM) config
#define PZEM_UART_NUM           UART_NUM_2
#define PZEM_UART_TX_GPIO       16
#define PZEM_UART_RX_GPIO       15
#define PZEM_UART_BAUD          9600

// I2C (OLED) config
#define I2C_MASTER_NUM          I2C_NUM_0
#define I2C_MASTER_SDA_IO       5
#define I2C_MASTER_SCL_IO       4
#define I2C_MASTER_FREQ_HZ      400000
#define SSD1306_ADDR            0x3C

#define SSD1306_WIDTH           128
#define SSD1306_HEIGHT          64
#define SSD1306_BUF_SIZE        (SSD1306_WIDTH * SSD1306_HEIGHT / 8)

static uint8_t ssd1306_buffer[SSD1306_BUF_SIZE];

// Minimal 6x8 patterns for characters used
static const uint8_t glyph_6x8[][6] = {
    {0x00,0x00,0x00,0x00,0x00,0x00}, // ' ' (space) (0)
    {0x00,0x00,0x7E,0x00,0x00,0x00}, // '-' (45) (1)
    {0x00,0x60,0x60,0x00,0x00,0x00}, // '.' (46) (2)
    {0x00,0x6C,0x6C,0x00,0x00,0x00}, // ':' (58) (3)
    {0x3E,0x51,0x49,0x45,0x3E,0x00}, // '0' (4)
    {0x00,0x42,0x7F,0x40,0x00,0x00}, // '1' (5)
    {0x62,0x51,0x49,0x49,0x46,0x00}, // '2' (6)
    {0x22,0x41,0x49,0x49,0x36,0x00}, // '3' (7)
    {0x18,0x14,0x12,0x7F,0x10,0x00}, // '4' (8)
    {0x2F,0x49,0x49,0x49,0x31,0x00}, // '5' (9)
    {0x3E,0x49,0x49,0x49,0x32,0x00}, // '6' (10)
    {0x03,0x01,0x71,0x0D,0x03,0x00}, // '7' (11)
    {0x36,0x49,0x49,0x49,0x36,0x00}, // '8' (12)
    {0x26,0x49,0x49,0x49,0x3E,0x00}, // '9' (13)
    {0x7E,0x11,0x11,0x11,0x7E,0x00}, // 'A' (14)
    {0x1F,0x20,0x40,0x20,0x1F,0x00}, // 'V' (15)
    {0x7F,0x20,0x18,0x20,0x7F,0x00}, // 'W' (16)
    {0x3F,0x40,0x40,0x40,0x3F,0x00}, // 'U' (17) 新增！
    {0x00,0x41,0x7F,0x41,0x00,0x00}, // 'I' (18) 新增！
    {0x7F,0x09,0x09,0x09,0x06,0x00}, // 'P' (19) 新增！
};

static const uint8_t *get_glyph(char c)
{
    static const uint8_t empty[6] = {0,0,0,0,0,0};
    if (c == ' ') return glyph_6x8[0];
    if (c == '-') return glyph_6x8[1];
    if (c == '.') return glyph_6x8[2];
    if (c == ':') return glyph_6x8[3];
    if (c >= '0' && c <= '9') return glyph_6x8[4 + (c - '0')];
    if (c == 'A') return glyph_6x8[14];
    if (c == 'V') return glyph_6x8[15];
    if (c == 'W') return glyph_6x8[16];
    if (c == 'U') return glyph_6x8[17]; // 告诉单片机去哪里找 U
    if (c == 'I') return glyph_6x8[18]; // 告诉单片机去哪里找 I
    if (c == 'P') return glyph_6x8[19]; // 告诉单片机去哪里找 P
    return empty;
}

// CRC16 for Modbus
static uint16_t modbus_crc16(const uint8_t *buf, int len)
{
    uint16_t crc = 0xFFFF;
    for (int pos = 0; pos < len; pos++) {
        crc ^= (uint16_t)buf[pos];
        for (int i = 8; i != 0; i--) {
            if (crc & 0x0001) {
                crc >>= 1;
                crc ^= 0xA001;
            } else {
                crc >>= 1;
            }
        }
    }
    return crc;
}

// Send Modbus read request
static esp_err_t pzem_read_regs(uint8_t slave, uint16_t start_addr, uint16_t qty, uint16_t *out_regs, int max_regs, int *out_count)
{
    if (qty > 125) return ESP_ERR_INVALID_ARG;
    
    uint8_t req[8];
    req[0] = slave;
    req[1] = 0x04; // Read input registers
    req[2] = (start_addr >> 8) & 0xFF;
    req[3] = start_addr & 0xFF;
    req[4] = (qty >> 8) & 0xFF;
    req[5] = qty & 0xFF;
    
    uint16_t crc = modbus_crc16(req, 6);
    req[6] = crc & 0xFF;
    req[7] = (crc >> 8) & 0xFF;

    ESP_LOGI(TAG, "Sending request: %02X %02X %02X %02X %02X %02X %02X %02X",
             req[0], req[1], req[2], req[3], req[4], req[5], req[6], req[7]);

    uart_flush(PZEM_UART_NUM);
    int w = uart_write_bytes(PZEM_UART_NUM, (const char *)req, sizeof(req));
    if (w != sizeof(req)) {
        ESP_LOGW(TAG, "uart write mismatch %d", w);
    }

    int expected = 5 + 2 * qty;
    uint8_t *rbuf = malloc(expected + 4);
    if (!rbuf) return ESP_ERR_NO_MEM;
    
    int len = uart_read_bytes(PZEM_UART_NUM, rbuf, expected, pdMS_TO_TICKS(2000));
    ESP_LOGI(TAG, "Received %d bytes, expected %d", len, expected);

    if (len > 0) {
        char hexbuf[128] = {0};
        int pos = 0;
        for (int i = 0; i < len; i++) {
            pos += snprintf(hexbuf + pos, sizeof(hexbuf) - pos, "%02X ", rbuf[i]);
        }
        ESP_LOGI(TAG, "Response hex: %s", hexbuf);
    }

    if (len < 5) {
        free(rbuf);
        return ESP_ERR_TIMEOUT;
    }

    if (rbuf[0] != slave || rbuf[1] != 0x04) {
        ESP_LOGW(TAG, "Invalid response header: slave=%02X func=%02X (expected %02X %02X)",
                 rbuf[0], rbuf[1], slave, 0x04);
        free(rbuf);
        return ESP_ERR_INVALID_RESPONSE;
    }

    int bytecount = rbuf[2];
    ESP_LOGI(TAG, "bytecount=%d, expected_bytecount=%d", bytecount, 2 * qty);
    
    if (bytecount != 2 * qty) {
        bytecount = rbuf[2];
    }

    uint16_t resp_crc = (uint16_t)rbuf[len-2] | ((uint16_t)rbuf[len-1] << 8);
    uint16_t calc = modbus_crc16(rbuf, len-2);
    if (resp_crc != calc) {
        ESP_LOGW(TAG, "CRC mismatch: got 0x%04X, calc 0x%04X", resp_crc, calc);
        free(rbuf);
        return ESP_ERR_INVALID_CRC;
    }

    int regs = bytecount / 2;
    if (regs > max_regs) regs = max_regs;
    
    for (int i = 0; i < regs; i++) {
        out_regs[i] = ((uint16_t)rbuf[3 + i*2] << 8) | rbuf[3 + i*2 + 1];
    }
    
    *out_count = regs;
    free(rbuf);
    return ESP_OK;
}

// I2C helpers for SSD1306
static esp_err_t ssd1306_i2c_write_cmd(const uint8_t *cmd, size_t cmd_len)
{
    i2c_cmd_handle_t h = i2c_cmd_link_create();
    i2c_master_start(h);
    i2c_master_write_byte(h, (SSD1306_ADDR << 1) | I2C_MASTER_WRITE, true);
    i2c_master_write_byte(h, 0x00, true);
    i2c_master_write(h, cmd, cmd_len, true);
    i2c_master_stop(h);
    esp_err_t ret = i2c_master_cmd_begin(I2C_MASTER_NUM, h, pdMS_TO_TICKS(1000));
    i2c_cmd_link_delete(h);
    return ret;
}

static esp_err_t ssd1306_i2c_write_data(const uint8_t *data, size_t len)
{
    esp_err_t ret;
    const size_t chunk = 16;
    for (size_t off = 0; off < len; off += chunk) {
        size_t to = (len - off) > chunk ? chunk : (len - off);
        i2c_cmd_handle_t h = i2c_cmd_link_create();
        i2c_master_start(h);
        i2c_master_write_byte(h, (SSD1306_ADDR << 1) | I2C_MASTER_WRITE, true);
        i2c_master_write_byte(h, 0x40, true);
        i2c_master_write(h, data + off, to, true);
        i2c_master_stop(h);
        ret = i2c_master_cmd_begin(I2C_MASTER_NUM, h, pdMS_TO_TICKS(1000));
        i2c_cmd_link_delete(h);
        if (ret != ESP_OK) return ret;
    }
    return ESP_OK;
}

static esp_err_t ssd1306_init(void)
{
    const uint8_t init_seq[] = {
        0xAE, 0x20, 0x00, 0xB0, 0xC8, 0x00, 0x10, 0x40,
        0x81, 0x7F, 0xA1, 0xA6, 0xA8, 0x3F, 0xA4, 0xD3,
        0x00, 0xD5, 0x80, 0xD9, 0xF1, 0xDA, 0x12, 0xDB,
        0x40, 0x8D, 0x14, 0xAF
    };
    return ssd1306_i2c_write_cmd(init_seq, sizeof(init_seq));
}

static void ssd1306_clear_buffer(void)
{
    memset(ssd1306_buffer, 0x00, SSD1306_BUF_SIZE);
}

static void ssd1306_update(void)
{
    for (uint8_t page = 0; page < 8; page++) {
        uint8_t cmds[] = { (uint8_t)(0xB0 | page), 0x00, 0x10 };
        ssd1306_i2c_write_cmd(cmds, sizeof(cmds));
        ssd1306_i2c_write_data(&ssd1306_buffer[SSD1306_WIDTH * page], SSD1306_WIDTH);
    }
}

static void ssd1306_draw_char(int x, int y, char c)
{
    const uint8_t *ch = get_glyph(c);
    if (x < 0 || x + 6 > SSD1306_WIDTH) return;
    int page = y / 8;
    if (page < 0 || page >= 8) return;
    
    uint8_t *ptr = &ssd1306_buffer[page * SSD1306_WIDTH + x];
    for (int i = 0; i < 6; i++) ptr[i] = ch[i];
}

static void ssd1306_draw_text(int x, int y, const char *s)
{
    while (*s) {
        ssd1306_draw_char(x, y, *s);
        x += 6;
        s++;
    }
}

void app_main(void)
{
    ESP_LOGI(TAG, "Start PZEM->OLED demo");

    // UART init
    const uart_config_t uart_config = {
        .baud_rate = PZEM_UART_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE
    };
    
    gpio_pulldown_dis(PZEM_UART_RX_GPIO);
    gpio_pullup_en(PZEM_UART_RX_GPIO);
    uart_param_config(PZEM_UART_NUM, &uart_config);
    uart_set_pin(PZEM_UART_NUM, PZEM_UART_TX_GPIO, PZEM_UART_RX_GPIO, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    uart_driver_install(PZEM_UART_NUM, 1024, 0, 0, NULL, 0);

    // I2C init
    i2c_config_t conf = {
        .mode = I2C_MODE_MASTER,
        .sda_io_num = I2C_MASTER_SDA_IO,
        .scl_io_num = I2C_MASTER_SCL_IO,
        .sda_pullup_en = GPIO_PULLUP_ENABLE,
        .scl_pullup_en = GPIO_PULLUP_ENABLE,
        .master.clk_speed = I2C_MASTER_FREQ_HZ,
    };
    i2c_param_config(I2C_MASTER_NUM, &conf);
    i2c_driver_install(I2C_MASTER_NUM, conf.mode, 0, 0, 0);

    if (ssd1306_init() != ESP_OK) {
        ESP_LOGW(TAG, "SSD1306 init failed");
    }
    
    ssd1306_clear_buffer();
    ssd1306_update();

    uint16_t regs[20];
    int regcount = 0;

    while (1) {
        esp_err_t r = pzem_read_regs(0xF8, 0x0000, 10, regs, 20, &regcount);
        float voltage = 0.0f;
        float current = 0.0f;
        float power = 0.0f; // 修复点1：将真实的功率变量提升到外部

        if (r == ESP_OK && regcount >= 5) { 
            voltage = regs[0] / 10.0f;
            
            uint32_t current_raw = ((uint32_t)regs[2] << 16) | regs[1];
            current = current_raw / 1000.0f;  
            
            uint32_t power_raw = ((uint32_t)regs[4] << 16) | regs[3];
            power = power_raw / 10.0f; // 修复点2：直接赋值给外面的变量
            
            ESP_LOGI(TAG, "Read OK: V=%.2fV I=%.3fA P=%.1fW", voltage, current, power);
        } else {
            const char *err_str;
            switch (r) {
                case ESP_ERR_TIMEOUT:           err_str = "TIMEOUT (no response from PZEM)"; break;
                case ESP_ERR_INVALID_RESPONSE:  err_str = "INVALID_RESPONSE (slave addr or func wrong)"; break;
                case ESP_ERR_INVALID_CRC:       err_str = "CRC_ERROR (data corrupted)"; break;
                case ESP_ERR_NO_MEM:            err_str = "NO_MEMORY"; break;
                default:                        err_str = "UNKNOWN"; break;
            }
            ESP_LOGW(TAG, "pzem read failed: %s (code=%d)", err_str, r);
        }

        // 修复点3：删除了那句覆盖真实数据的 power = voltage * current;

        char line[32];
        ssd1306_clear_buffer();
        
        // 第一行显示 U
        snprintf(line, sizeof(line), "U: %.2f V", voltage);
        ssd1306_draw_text(0, 0, line);
        
        // 第二行显示 I (新增标签)
        snprintf(line, sizeof(line), "I: %.3f A", current);
        ssd1306_draw_text(0, 8, line);
        
        // 第三行显示 W (新增标签)
        snprintf(line, sizeof(line), "W: %.2f W", power);
        ssd1306_draw_text(0, 16, line);
        
        ssd1306_update();
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}