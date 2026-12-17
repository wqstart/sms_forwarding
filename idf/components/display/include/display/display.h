/**
 * @file display.h
 * @brief SSD1306 OLED 状态屏（128x64，I2C，只显示英文状态，不显示短信内容）。
 *
 * 接线：SDA -> BOARD_OLED_SDA_GPIO，SCL -> BOARD_OLED_SCL_GPIO，
 * VCC -> 3V3，GND -> GND。I2C 地址自动探测 0x3C / 0x3D。
 * 按钮：常开轻触开关接 BOARD_OLED_BUTTON_GPIO 与 GND 之间（内部上拉）。
 *
 * 亮屏行为：开机亮 30 秒后自动熄灭；短按按钮亮 30 秒，亮屏时再短按
 * 立即熄灭；新短信到达时若熄屏则自动亮 10 秒，若亮屏则反白闪一下
 * 并重置 30 秒计时。其余时间保持熄灭（display-off），防烧屏也省电。
 *
 * 探测不到屏幕时只记一行日志并静默退出，绝不影响短信主流程。
 * 依赖方向：display 只读 modem / net / forwarder 的状态接口，单向向下。
 */
#pragma once

/**
 * 启动状态屏任务（探测屏幕 + 按钮 + 周期刷新）。
 * 应在 wifi_start() 之前调用，这样配网模式也能在屏幕上看到热点名。
 * CONFIG_DISPLAY_SSD1306_ENABLE 关闭时为空操作。
 */
void display_init(void);
