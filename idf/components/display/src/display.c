/**
 * @file display.c
 * @brief SSD1306 128x64 状态屏：轻量驱动 + 5x7 ASCII 字库 + 状态轮询任务。
 *
 * 设计取舍（C3 内存红线，见 docs/architecture.md 第 5 节）：
 *  - 帧缓冲 1 KB 静态分配，任务栈 3 KB，不上 LVGL；
 *  - 只在显示内容变化时刷屏，I2C 传输量与功耗都压到最低；
 *  - 状态全部来自现有接口：modem_net_info() / wifi_*() /
 *    forwarder_last_sms_info()，不新增 AT 查询、不产生流量；
 *  - 屏幕不存在或 I2C 出错只记日志，主流程完全不受影响。
 *
 * 亮屏行为（默认熄灭，防烧屏）：
 *  - 开机亮 30 秒（确认设备活着、看 IP 与注册状态），之后自动熄灭；
 *  - 短按按钮（GPIO10 接 GND，内部上拉）亮 30 秒，亮屏时再短按立即熄灭；
 *  - 新短信到达：熄屏时自动亮 10 秒提示；亮屏时反白闪一下并重置 30 秒计时。
 */
#include "display/display.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "core/board.h"
#include "core/log.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_timer.h"
#include "forwarder/forwarder.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "modem/modem.h"
#include "net/time_sync.h"
#include "net/wifi.h"
#include "net/wifi_portal.h"
#include "sdkconfig.h"

#include "font5x7.h"

#if CONFIG_DISPLAY_SSD1306_ENABLE

#define OLED_W 128
#define OLED_H 64
#define OLED_PAGES (OLED_H / 8)
#define TEXT_COLS 21 /* 128 / 6px，5px 字宽 + 1px 间距 */
#define TEXT_ROWS 8
#define I2C_FREQ_HZ 400000
#define TICK_MS 20           /* 任务节拍：按钮采样与消抖 */
#define COMPOSE_EVERY_TICKS 25 /* 20ms x 25 = 500ms 拼一次状态 */
#define DEBOUNCE_MS 30
#define ON_BOOT_MS 30000     /* 开机亮屏时长 */
#define ON_BUTTON_MS 30000   /* 按钮亮屏时长 */
#define ON_SMS_MS 10000      /* 熄屏时新短信自动亮屏时长 */
#define CONTRAST 0xCF

static i2c_master_dev_handle_t s_dev;
static uint8_t s_fb[OLED_W * OLED_PAGES];
static char s_prev_lines[TEXT_ROWS][TEXT_COLS + 1];
static bool s_have_prev;

/* ---- SSD1306 底层 ---- */

static esp_err_t oled_cmds(const uint8_t *cmds, size_t len)
{
    /* 控制字节 0x00 + 命令串；命令都很短，栈上拼即可 */
    uint8_t buf[40];
    if (len + 1 > sizeof(buf)) {
        return ESP_ERR_INVALID_SIZE;
    }
    buf[0] = 0x00;
    memcpy(buf + 1, cmds, len);
    return i2c_master_transmit(s_dev, buf, len + 1, 100);
}

static esp_err_t oled_cmd1(uint8_t cmd)
{
    return oled_cmds(&cmd, 1);
}

static esp_err_t oled_flush(void)
{
    static const uint8_t window[] = {0x21, 0, OLED_W - 1, 0x22, 0, OLED_PAGES - 1};
    esp_err_t err = oled_cmds(window, sizeof(window));
    if (err != ESP_OK) {
        return err;
    }
    /* 分块发送：控制字节 0x40 + 128 字节数据，避免再占 1 KB 缓冲 */
    static uint8_t tx[1 + 128];
    tx[0] = 0x40;
    for (size_t off = 0; off < sizeof(s_fb); off += 128) {
        memcpy(tx + 1, s_fb + off, 128);
        err = i2c_master_transmit(s_dev, tx, sizeof(tx), 200);
        if (err != ESP_OK) {
            return err;
        }
    }
    return ESP_OK;
}

static esp_err_t oled_probe_and_init(void)
{
    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = BOARD_OLED_SDA_GPIO,
        .scl_io_num = BOARD_OLED_SCL_GPIO,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    i2c_master_bus_handle_t bus = NULL;
    esp_err_t err = i2c_new_master_bus(&bus_cfg, &bus);
    if (err != ESP_OK) {
        return err;
    }

    uint8_t addr = 0;
    const uint8_t candidates[] = {0x3C, 0x3D};
    for (size_t i = 0; i < sizeof(candidates); i++) {
        if (i2c_master_probe(bus, candidates[i], 50) == ESP_OK) {
            addr = candidates[i];
            break;
        }
    }
    if (!addr) {
        i2c_del_master_bus(bus);
        return ESP_ERR_NOT_FOUND;
    }

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = addr,
        .scl_speed_hz = I2C_FREQ_HZ,
    };
    err = i2c_master_bus_add_device(bus, &dev_cfg, &s_dev);
    if (err != ESP_OK) {
        i2c_del_master_bus(bus);
        return err;
    }

    /* SSD1306 128x64 标准初始化（内部电荷泵）；结尾保持熄灭，
     * 由状态机决定何时发 0xAF 亮屏（开机亮 30 秒）。 */
    static const uint8_t init_seq[] = {
        0xAE,       /* 显示关 */
        0xD5, 0x80, /* 时钟分频 */
        0xA8, 0x3F, /* 复用比 64 */
        0xD3, 0x00, /* 显示偏移 0 */
        0x40,       /* 起始行 0 */
        0x8D, 0x14, /* 电荷泵开 */
        0x20, 0x00, /* 水平寻址 */
        0xA1,       /* 段重映射（左右镜像修正） */
        0xC8,       /* COM 扫描方向（上下镜像修正） */
        0xDA, 0x12, /* COM 引脚配置 */
        0x81, CONTRAST,
        0xD9, 0xF1, /* 预充电周期 */
        0xDB, 0x40, /* VCOMH 电平 */
        0xA4,       /* 显示 RAM 内容 */
        0xA6,       /* 正常显示（非反白） */
        0xAE,       /* 保持熄灭，等状态机亮屏 */
    };
    err = oled_cmds(init_seq, sizeof(init_seq));
    if (err != ESP_OK) {
        return err;
    }
    log_line("OLED 状态屏已就绪（SSD1306 128x64，I2C 地址 0x%02X，SDA=GPIO%d SCL=GPIO%d，"
             "按钮=GPIO%d）",
             addr, BOARD_OLED_SDA_GPIO, BOARD_OLED_SCL_GPIO, BOARD_OLED_BUTTON_GPIO);
    return ESP_OK;
}

static void button_init(void)
{
    gpio_config_t cfg = {
        .pin_bit_mask = 1ULL << BOARD_OLED_BUTTON_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&cfg);
}

/* ---- 文本渲染 ---- */

static void render_lines(char lines[TEXT_ROWS][TEXT_COLS + 1])
{
    memset(s_fb, 0, sizeof(s_fb));
    for (int row = 0; row < TEXT_ROWS; row++) {
        for (int col = 0; col < TEXT_COLS; col++) {
            unsigned char c = (unsigned char)lines[row][col];
            if (c == '\0') {
                break;
            }
            if (c < 0x20 || c > 0x7E) {
                c = '?';
            }
            const uint8_t *glyph = FONT5X7[c - 0x20];
            uint8_t *dst = &s_fb[row * OLED_W + col * 6];
            memcpy(dst, glyph, 5);
        }
    }
}

/* 把 src 拷进一行，非 ASCII 字符替换为 '?'（SSID 可能含中文） */
static void line_set(char *dst, const char *src)
{
    size_t i = 0;
    for (; src[i] && i < TEXT_COLS; i++) {
        unsigned char c = (unsigned char)src[i];
        dst[i] = (c >= 0x20 && c <= 0x7E) ? (char)c : '?';
    }
    dst[i] = '\0';
}

static const char *reg_status_text(const modem_reg_t *reg)
{
    if (!reg->at_ok) {
        return modem_init_done() ? "4G: No response" : "4G: Starting...";
    }
    if (!reg->sim_ready) {
        return "4G: No SIM";
    }
    if (reg->flight) {
        return "4G: Flight mode";
    }
    switch (reg->stat) {
    case 1:
        return "4G: Registered";
    case 5:
        return "4G: Roaming";
    case 2:
        return "4G: Searching...";
    case 3:
        return "4G: Reg denied";
    case 0:
        return "4G: Not registered";
    default:
        return "4G: Unknown";
    }
}

static void compose_uptime(char *dst)
{
    char tmp[48];
    int64_t up_s = esp_timer_get_time() / 1000000;
    snprintf(tmp, sizeof(tmp), "Up: %lldd %02lld:%02lld", (long long)(up_s / 86400),
             (long long)((up_s % 86400) / 3600), (long long)((up_s % 3600) / 60));
    line_set(dst, tmp);
}

static void compose_lines(char lines[TEXT_ROWS][TEXT_COLS + 1])
{
    char tmp[48];
    for (int i = 0; i < TEXT_ROWS; i++) {
        lines[i][0] = '\0';
    }

    /* 第 1 行：标题 + 时钟（NTP 未同步显示 --:--） */
    char clock_str[6] = "--:--";
    if (time_sync_ready()) {
        time_t now = time(NULL);
        struct tm tmv;
        localtime_r(&now, &tmv);
        snprintf(clock_str, sizeof(clock_str), "%02d:%02d", tmv.tm_hour, tmv.tm_min);
    }
    snprintf(tmp, sizeof(tmp), "SMS FWD%14s", clock_str);
    line_set(lines[0], tmp);

    /* 配网模式：整屏换成配网指引（此时模组还没启动，4G 状态无意义） */
    const char *portal = wifi_portal_ssid();
    if (portal && portal[0]) {
        line_set(lines[1], "WiFi Setup");
        line_set(lines[2], "Connect AP:");
        line_set(lines[3], portal);
        line_set(lines[4], "Open browser:");
        line_set(lines[5], "192.168.4.1");
        compose_uptime(lines[7]);
        return;
    }

    /* 第 2 行：4G 注册状态 */
    modem_reg_t reg;
    modem_net_info(&reg);
    line_set(lines[1], reg_status_text(&reg));

    /* 第 3 行：信号（CSQ 0..31 换算 dBm；99 无信号；-1 未知） */
    if (reg.csq >= 0 && reg.csq <= 31) {
        int dbm = -113 + 2 * reg.csq;
        const char *bars = reg.csq >= 20   ? "####"
                           : reg.csq >= 15 ? "###-"
                           : reg.csq >= 10 ? "##--"
                           : reg.csq >= 5  ? "#---"
                                           : "----";
        snprintf(tmp, sizeof(tmp), "Signal: %ddBm [%s]", dbm, bars);
    } else if (reg.csq == 99) {
        snprintf(tmp, sizeof(tmp), "Signal: none");
    } else {
        snprintf(tmp, sizeof(tmp), "Signal: --");
    }
    line_set(lines[2], tmp);

    /* 第 4/5 行：WiFi 与 IP */
    if (wifi_connected()) {
        wifi_info_t wi;
        wifi_get_info(&wi);
        bool ssid_ascii = wi.ssid[0] != '\0';
        for (const unsigned char *p = (const unsigned char *)wi.ssid; *p; p++) {
            if (*p < 0x20 || *p > 0x7E) {
                ssid_ascii = false;
                break;
            }
        }
        if (ssid_ascii) {
            snprintf(tmp, sizeof(tmp), "WiFi: %.15s", wi.ssid);
        } else {
            snprintf(tmp, sizeof(tmp), "WiFi: Connected");
        }
        line_set(lines[3], tmp);
        snprintf(tmp, sizeof(tmp), "IP: %s", wi.ip[0] ? wi.ip : wifi_ip());
        line_set(lines[4], tmp);
    } else {
        line_set(lines[3], wifi_configured() ? "WiFi: Offline" : "WiFi: Not set");
        line_set(lines[4], "IP: --");
    }

    /* 第 6/7 行：最后一条短信（发件人 + 时间 + 今日计数，不显示内容） */
    forwarder_last_sms_t last;
    forwarder_last_sms_info(&last);
    if (last.valid) {
        snprintf(tmp, sizeof(tmp), "Last: %.15s", last.sender);
        line_set(lines[5], tmp);
        /* timestamp 形如 "26/12/17 09:41:00"，取 MM-DD HH:MM */
        if (strlen(last.timestamp) >= 14) {
            snprintf(tmp, sizeof(tmp), "  %.2s-%.2s %.5s (x%u)", last.timestamp + 3,
                     last.timestamp + 6, last.timestamp + 9, (unsigned)last.today);
        } else {
            snprintf(tmp, sizeof(tmp), "  (x%u)", (unsigned)last.today);
        }
        line_set(lines[6], tmp);
    } else {
        line_set(lines[5], "Last SMS: none");
    }

    /* 第 8 行：运行时长 */
    compose_uptime(lines[7]);
}

/* ---- 状态任务 ---- */

static void display_task(void *arg)
{
    (void)arg;
    if (oled_probe_and_init() != ESP_OK) {
        log_line("未探测到 OLED 状态屏（0x3C/0x3D 均无应答），跳过显示功能");
        vTaskDelete(NULL);
        return;
    }
    button_init();
    oled_cmd1(0xAF); /* 开机亮屏 30 秒，之后由状态机熄灭 */

    /* 开机亮 30 秒，之后熄灭待命 */
    bool screen_on = true;
    int64_t on_until_ms = esp_timer_get_time() / 1000 + ON_BOOT_MS;
    bool inverted = false;
    int64_t invert_until_ms = 0;
    uint32_t seen_sms_total = 0;
    bool first = true;

    /* 按钮消抖：电平稳定 DEBOUNCE_MS 后才认边沿，按下（低电平）触发一次 */
    int btn_stable = 1;
    int btn_raw_prev = 1;
    int64_t btn_raw_since_ms = 0;

    int tick = 0;
    while (1) {
        int64_t now_ms = esp_timer_get_time() / 1000;

        /* --- 按钮采样与消抖 --- */
        int raw = gpio_get_level(BOARD_OLED_BUTTON_GPIO);
        if (raw != btn_raw_prev) {
            btn_raw_prev = raw;
            btn_raw_since_ms = now_ms;
        }
        bool pressed = false;
        if (raw != btn_stable && now_ms - btn_raw_since_ms >= DEBOUNCE_MS) {
            btn_stable = raw;
            pressed = (raw == 0);
        }
        if (pressed) {
            if (screen_on) {
                screen_on = false;
                inverted = false;
                oled_cmd1(0xAE); /* 立即熄灭 */
            } else {
                screen_on = true;
                on_until_ms = now_ms + ON_BUTTON_MS;
                s_have_prev = false; /* 强制重绘最新状态 */
                oled_cmd1(0xAF);
            }
        }

        /* --- 新短信检测（每个节拍查计数，亮屏提示不迟到） --- */
        forwarder_last_sms_t last;
        forwarder_last_sms_info(&last);
        if (!first && last.total != seen_sms_total) {
            if (screen_on) {
                /* 亮屏中：反白闪一下 + 重置 30 秒计时 */
                oled_cmd1(0xA7);
                inverted = true;
                invert_until_ms = now_ms + 600;
                on_until_ms = now_ms + ON_BUTTON_MS;
            } else {
                /* 熄屏中：自动亮 10 秒提示 */
                screen_on = true;
                on_until_ms = now_ms + ON_SMS_MS;
                s_have_prev = false;
                oled_cmd1(0xAF);
            }
        }
        seen_sms_total = last.total;
        first = false;

        if (inverted && now_ms >= invert_until_ms) {
            oled_cmd1(0xA6);
            inverted = false;
        }
        if (screen_on && now_ms >= on_until_ms) {
            screen_on = false;
            inverted = false;
            oled_cmd1(0xAE);
        }

        /* --- 亮屏时每 500ms 拼状态，内容变化才刷屏 --- */
        if (screen_on && (tick % COMPOSE_EVERY_TICKS == 0 || !s_have_prev)) {
            char lines[TEXT_ROWS][TEXT_COLS + 1];
            compose_lines(lines);
            if (!s_have_prev || memcmp(lines, s_prev_lines, sizeof(lines)) != 0) {
                render_lines(lines);
                if (oled_flush() == ESP_OK) {
                    memcpy(s_prev_lines, lines, sizeof(lines));
                    s_have_prev = true;
                }
            }
        }
        tick++;
        vTaskDelay(pdMS_TO_TICKS(TICK_MS));
    }
}

void display_init(void)
{
    /* 栈 3 KB、优先级 2（与 heartbeat 同级）：只做状态拼装与 I2C 刷屏 */
    if (xTaskCreate(display_task, "display", 3072, NULL, 2, NULL) != pdPASS) {
        log_line("OLED 状态屏任务创建失败，跳过显示功能");
    }
}

#else /* !CONFIG_DISPLAY_SSD1306_ENABLE */

void display_init(void)
{
}

#endif
