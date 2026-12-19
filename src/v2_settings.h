#pragma once
#include <Arduino.h>

struct SettingsV2 {
    bool dark_mode = false;          // 功能3: 深色模式（黑底白字）
    int  full_refresh_every = 8;     // 功能4: 全刷间隔 (5 / 8 / 12 / 20)，防止多页残影叠加
    bool left_hand_mode = false;     // 功能5: 左手翻页模式（false=右手, true=左手）
    int  auto_turn_sec = 0;          // 功能6: 自动翻页间隔秒数 (0=关 / 6 / 10 / 15)
    bool auto_rotate_180 = true;     // 功能7: 180° 倒握自动旋转
    bool custom_lock_img = false;    // 功能8: 锁屏画面 (false=书封面, true=SD /pic/ 自选图)
    bool ble_pager_enabled = false;  // 功能9: 蓝牙翻页器开关
    int  margin_mode = 1;            // v2.3: 左右边距 (0=极窄12px, 1=窄20px, 2=中30px, 3=宽42px)
    bool show_underline = true;      // v2.2: 每行文字下方浅色虚线（书格辅助线）
    int  font_size_px = 34;          // v2.7: 统一正文字号 (26 / 30 / 34 / 38 / 44)，与字体解耦
    int  refresh_mode = 1;           // v2.14: 刷新质量 (0=无闪epd_fastest, 1=快刷epd_fast+1bit默认不叠残影, 2=清晰epd_text, 3=印刷epd_quality)
    int  poweroff_img_idx = 0;       // v2.9: 关机轮播壁纸索引（持久化到 SD，每次关机自动切下一张）
};

extern SettingsV2 g_v2;

// 从 SD /weread/settings_v2.json 加载/保存设置
void v2_settings_load();
void v2_settings_save();

// NTP 校时并写入 PaperS3 BM8563 硬件 RTC（UTC+8 北京时间）
void v2_rtc_sync_from_ntp();

// 获取当前 HH:MM 字符串（优先读硬件 RTC，断网依然精准）
String v2_get_clock_hhmm();

// 检测 BMI270 陀螺仪是否 180° 倒握，返回目标 rotation (0 或 2)，无变化返回 -1
int v2_check_imu_rotation(int current_rot);

// 从 SD /pic/ 目录找一张自定义锁屏壁纸（jpg/png），找不到返回空串
String v2_find_custom_lock_image();

// 默认优雅书封（SD /pic/sleep_default.jpg，无封面书籍休眠时优先显示）
String v2_find_default_sleep_image();

// 关机轮播壁纸（SD /pic/poweroff_*.jpg 按顺序轮播并持久化索引）
String v2_next_poweroff_image();

