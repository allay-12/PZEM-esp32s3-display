#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "driver/uart.h"
#include "driver/gpio.h"
#include "driver/i2c.h"
#include "esp_log.h"
#include "esp_err.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "lwip/err.h"
#include "lwip/sockets.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

static const char *TAG = "pzem_tcp";

// ===================== WiFi 配置 =====================
#define WIFI_MAX_RETRY  5

// ===================== Java 服务器配置 =====================
#define JAVA_SERVER_PORT 8080

// ===================== UART (PZEM) config =====================
#define PZEM_UART_NUM           UART_NUM_2
#define PZEM_UART_TX_GPIO       16
#define PZEM_UART_RX_GPIO       15
#define PZEM_UART_BAUD          9600

// ===================== I2C (OLED) config =====================
#define I2C_MASTER_NUM          I2C_NUM_0
#define I2C_MASTER_SDA_IO       5
#define I2C_MASTER_SCL_IO       4
#define I2C_MASTER_FREQ_HZ      400000
#define SSD1306_ADDR            0x3C

#define SSD1306_WIDTH           128
#define SSD1306_HEIGHT          64
#define SSD1306_BUF_SIZE        (SSD1306_WIDTH * SSD1306_HEIGHT / 8)

// ===================== 全局变量 =====================
static SemaphoreHandle_t data_mutex;
static float g_voltage = 0.0f;
static float g_current = 0.0f;
static float g_power  = 0.0f;
static EventGroupHandle_t wifi_event_group;
#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT      BIT1

static uint8_t ssd1306_buffer[SSD1306_BUF_SIZE];

// ===================== 6x8 字符表 =====================
static const uint8_t glyph_6x8[][6] = {
    {0x00,0x00,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x7E,0x00,0x00,0x00},
    {0x00,0x60,0x60,0x00,0x00,0x00},
    {0x00,0x6C,0x6C,0x00,0x00,0x00},
    {0x3E,0x51,0x49,0x45,0x3E,0x00},
    {0x00,0x42,0x7F,0x40,0x00,0x00},
    {0x62,0x51,0x49,0x49,0x46,0x00},
    {0x22,0x41,0x49,0x49,0x36,0x00},
    {0x18,0x14,0x12,0x7F,0x10,0x00},
    {0x2F,0x49,0x49,0x49,0x31,0x00},
    {0x3E,0x49,0x49,0x49,0x32,0x00},
    {0x03,0x01,0x71,0x0D,0x03,0x00},
    {0x36,0x49,0x49,0x49,0x36,0x00},
    {0x26,0x49,0x49,0x49,0x3E,0x00},
    {0x7E,0x11,0x11,0x11,0x7E,0x00},
    {0x1F,0x20,0x40,0x20,0x1F,0x00},
    {0x7F,0x20,0x18,0x20,0x7F,0x00},
    {0x3F,0x40,0x40,0x40,0x3F,0x00},
    {0x00,0x41,0x7F,0x41,0x00,0x00},
    {0x7F,0x09,0x09,0x09,0x06,0x00}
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
    if (c == 'U') return glyph_6x8[17];
    if (c == 'I') return glyph_6x8[18];
    if (c == 'P') return glyph_6x8[19];
    return empty;
}

// ===================== CRC16 / Modbus =====================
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

static esp_err_t pzem_read_regs(uint8_t slave, uint16_t start_addr, uint16_t qty,
                                uint16_t *out_regs, int max_regs, int *out_count)
{
    if (qty > 125) return ESP_ERR_INVALID_ARG;
    uint8_t req[8];
    req[0] = slave;
    req[1] = 0x04;
    req[2] = (start_addr >> 8) & 0xFF;
    req[3] = start_addr & 0xFF;
    req[4] = (qty >> 8) & 0xFF;
    req[5] = qty & 0xFF;
    uint16_t crc = modbus_crc16(req, 6);
    req[6] = crc & 0xFF;
    req[7] = (crc >> 8) & 0xFF;

    ESP_LOGI(TAG, "Sending: %02X %02X %02X %02X %02X %02X %02X %02X",
             req[0], req[1], req[2], req[3], req[4], req[5], req[6], req[7]);
    uart_flush(PZEM_UART_NUM);
    uart_write_bytes(PZEM_UART_NUM, (const char *)req, sizeof(req));

    int expected = 5 + 2 * qty;
    uint8_t *rbuf = malloc(expected + 4);
    if (!rbuf) return ESP_ERR_NO_MEM;
    int len = uart_read_bytes(PZEM_UART_NUM, rbuf, expected, pdMS_TO_TICKS(2000));
    if (len < 5) { free(rbuf); return ESP_ERR_TIMEOUT; }
    if (rbuf[0] != slave || rbuf[1] != 0x04) { free(rbuf); return ESP_ERR_INVALID_RESPONSE; }
    int bytecount = rbuf[2];
    uint16_t resp_crc = (uint16_t)rbuf[len-2] | ((uint16_t)rbuf[len-1] << 8);
    if (resp_crc != modbus_crc16(rbuf, len-2)) { free(rbuf); return ESP_ERR_INVALID_CRC; }
    int regs = bytecount / 2;
    if (regs > max_regs) regs = max_regs;
    for (int i = 0; i < regs; i++) {
        out_regs[i] = ((uint16_t)rbuf[3 + i*2] << 8) | rbuf[3 + i*2 + 1];
    }
    *out_count = regs;
    free(rbuf);
    return ESP_OK;
}

// ===================== SSD1306 I2C 驱动 =====================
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
    for (size_t off = 0; off < len; off += 16) {
        size_t chunk = (len - off) > 16 ? 16 : (len - off);
        i2c_cmd_handle_t h = i2c_cmd_link_create();
        i2c_master_start(h);
        i2c_master_write_byte(h, (SSD1306_ADDR << 1) | I2C_MASTER_WRITE, true);
        i2c_master_write_byte(h, 0x40, true);
        i2c_master_write(h, data + off, chunk, true);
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

static void ssd1306_clear_buffer(void) { memset(ssd1306_buffer, 0x00, SSD1306_BUF_SIZE); }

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
    while (*s) { ssd1306_draw_char(x, y, *s); x += 6; s++; }
}

// ===================== WiFi 事件回调 =====================
static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *ev = (wifi_event_sta_disconnected_t *)event_data;
        if (ev->reason < WIFI_MAX_RETRY) {
            ESP_LOGW(TAG, "WiFi 断开，重连中...");
            esp_wifi_connect();
        } else {
            ESP_LOGE(TAG, "WiFi 重连失败");
            xEventGroupSetBits(wifi_event_group, WIFI_FAIL_BIT);
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG, "WiFi 已连接! IP: " IPSTR, IP2STR(&event->ip_info.ip));
        xEventGroupSetBits(wifi_event_group, WIFI_CONNECTED_BIT);
    }
}

static void wifi_init_sta(void)
{
    wifi_event_group = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    esp_event_handler_instance_t instance_any_id;
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                        &wifi_event_handler, NULL, &instance_any_id));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                        &wifi_event_handler, NULL, &instance_any_id));
    wifi_config_t wifi_config = {
        .sta = {
            .ssid = CONFIG_PZEM_WIFI_SSID,
            .password = CONFIG_PZEM_WIFI_PASSWORD,
            .threshold.authmode = WIFI_AUTH_WPA2_PSK,
        },
    };
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_LOGI(TAG, "WiFi 初始化完成，正在连接 %s...", CONFIG_PZEM_WIFI_SSID);
}

// ===================== TCP 客户端任务 =====================
static void tcp_client_task(void *pvParameters)
{
    char host_ip[] = CONFIG_PZEM_JAVA_SERVER_IP;
    int port = JAVA_SERVER_PORT;

    while (1) {
        EventBits_t bits = xEventGroupWaitBits(wifi_event_group,
                                               WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
                                               pdFALSE, pdFALSE, portMAX_DELAY);
        if (bits & WIFI_FAIL_BIT) {
            ESP_LOGE(TAG, "WiFi 失败，TCP 任务退出");
            vTaskDelete(NULL);
            return;
        }
        if (!(bits & WIFI_CONNECTED_BIT)) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }

        int sock = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
        if (sock < 0) {
            ESP_LOGE(TAG, "创建 socket 失败: errno %d", errno);
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }
        ESP_LOGI(TAG, "Socket 创建成功，连接 %s:%d...", host_ip, port);

        struct sockaddr_in dest_addr;
        dest_addr.sin_addr.s_addr = inet_addr(host_ip);
        dest_addr.sin_family = AF_INET;
        dest_addr.sin_port = htons(port);

        int err = connect(sock, (struct sockaddr *)&dest_addr, sizeof(dest_addr));
        if (err != 0) {
            ESP_LOGE(TAG, "TCP 连接失败: errno %d", errno);
            close(sock);
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }
        ESP_LOGI(TAG, "已连接到 Java 服务器!");

        while (1) {
            float v = 0, c = 0, p = 0;
            if (xSemaphoreTake(data_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
                v = g_voltage;
                c = g_current;
                p = g_power;
                xSemaphoreGive(data_mutex);
            }

            char payload[128];
            // 注意这里的引号：保留内部双引号的转义，使其生成正确的 JSON 字符串格式
            int len = snprintf(payload, sizeof(payload),
                               "{\"voltage\":%.2f,\"current\":%.3f,\"power\":%.1f}\n",
                               v, c, p);

            int send_err = send(sock, payload, len, 0);
            if (send_err < 0) {
                ESP_LOGE(TAG, "发送失败: errno %d", errno);
                break;
            }
            ESP_LOGI(TAG, "已发送: %s", payload);
            vTaskDelay(pdMS_TO_TICKS(200));
        }

        if (sock != -1) { shutdown(sock, 0); close(sock); }
    }
}

// ===================== 主入口 =====================
void app_main(void)
{
    ESP_LOGI(TAG, "=== PZEM + OLED + TCP 启动 ===");

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    data_mutex = xSemaphoreCreateMutex();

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
    uart_set_pin(PZEM_UART_NUM, PZEM_UART_TX_GPIO, PZEM_UART_RX_GPIO,
                 UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    uart_driver_install(PZEM_UART_NUM, 1024, 0, 0, NULL, 0);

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
        ESP_LOGW(TAG, "SSD1306 初始化失败");
    }
    ssd1306_clear_buffer();
    ssd1306_update();

    if (CONFIG_PZEM_WIFI_SSID[0] != '\0' && CONFIG_PZEM_JAVA_SERVER_IP[0] != '\0') {
        wifi_init_sta();
        xTaskCreate(tcp_client_task, "tcp_client", 4096, NULL, 5, NULL);
    } else {
        ESP_LOGI(TAG, "未配置 Wi-Fi 或 Java 服务器地址，仅本地显示");
    }

    uint16_t regs[20];
    int regcount = 0;

    while (1) {
        esp_err_t r = pzem_read_regs(0xF8, 0x0000, 10, regs, 20, &regcount);
        float voltage = 0.0f;
        float current = 0.0f;
        float power  = 0.0f;

        if (r == ESP_OK && regcount >= 5) {
            voltage = regs[0] / 10.0f;
            uint32_t current_raw = ((uint32_t)regs[2] << 16) | regs[1];
            current = current_raw / 1000.0f;
            uint32_t power_raw = ((uint32_t)regs[4] << 16) | regs[3];
            power = power_raw / 10.0f;

            ESP_LOGI(TAG, "Read OK: V=%.2fV I=%.3fA P=%.1fW", voltage, current, power);

            if (xSemaphoreTake(data_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
                g_voltage = voltage;
                g_current = current;
                g_power  = power;
                xSemaphoreGive(data_mutex);
            }
        } else {
            const char *err_str = "UNKNOWN";
            switch (r) {
                case ESP_ERR_TIMEOUT:           err_str = "TIMEOUT"; break;
                case ESP_ERR_INVALID_RESPONSE:  err_str = "INVALID_RESP"; break;
                case ESP_ERR_INVALID_CRC:       err_str = "CRC_ERR"; break;
                case ESP_ERR_NO_MEM:            err_str = "NO_MEM"; break;
                default: break;
            }
            ESP_LOGW(TAG, "PZEM 读取失败: %s (code=%d)", err_str, r);
        }

        char line[32];
        ssd1306_clear_buffer();
        snprintf(line, sizeof(line), "U: %.2f V", voltage);
        ssd1306_draw_text(0, 0, line);
        snprintf(line, sizeof(line), "I: %.3f A", current);
        ssd1306_draw_text(0, 8, line);
        snprintf(line, sizeof(line), "W: %.1f W", power);
        ssd1306_draw_text(0, 16, line);
        ssd1306_update();

        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}