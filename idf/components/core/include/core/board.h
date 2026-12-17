/**
 * @file board.h
 * @brief ESP32-C3 SuperMini + ML307R 4G 模组的板级引脚定义。
 *
 * 所有与硬件相关的引脚编号集中在此，修改硬件只需改这里。
 */
#pragma once

/* ---- 4G 模组串口 ---- */
#define BOARD_MODEM_UART_NUM 1   /* 使用 UART1，UART0 保留给日志 */
#define BOARD_MODEM_TX_GPIO 3    /* ESP32 TX -> 模组 RX */
#define BOARD_MODEM_RX_GPIO 4    /* ESP32 RX <- 模组 TX */
#define BOARD_MODEM_BAUD 115200

/* ---- 模组电源控制（EN 引脚，低电平断电）---- */
#define BOARD_MODEM_EN_GPIO 5
#define BOARD_MODEM_EN_ON 1
#define BOARD_MODEM_EN_OFF 0

/* ---- 板载 LED（低电平点亮）---- */
#define BOARD_LED_GPIO 8
#define BOARD_LED_ON 0
#define BOARD_LED_OFF 1

/* ---- SSD1306 OLED 状态屏（I2C 128x64，地址自动探测 0x3C/0x3D）----
 * 不要改到 GPIO8/9：那是启动配置脚（LED/BOOT），OLED 模块的上拉
 * 可能影响开机与下载模式。GPIO6/7 无启动功能，可安全使用。 */
#define BOARD_OLED_SDA_GPIO 6
#define BOARD_OLED_SCL_GPIO 7

/* ---- OLED 亮屏按钮：常开轻触开关接 GPIO10 与 GND 之间 ----
 * 内部上拉、低电平有效。GPIO10 无启动功能；模组占 3/4/5、OLED 占 6/7、
 * 启动脚 2/8/9 不要用。 */
#define BOARD_OLED_BUTTON_GPIO 10
