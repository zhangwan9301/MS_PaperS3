#include "v2_settings.h"
#include "storage.h"
#include <M5Unified.h>
#include <SD.h>
#include <ArduinoJson.h>
#include <time.h>

SettingsV2 g_v2;
static const char* SETTINGS_V2_PATH = "/weread/settings_v2.json";

void v2_settings_load() {
    if (!storage_sd_ok()) return;
    File f = SD.open(SETTINGS_V2_PATH, "r");
    if (!f) return;
    JsonDocument doc;
    if (!deserializeJson(doc, f)) {
        g_v2.dark_mode = doc["dark_mode"] | false;
        g_v2.full_refresh_every = doc["full_refresh_every"] | 6;
        if (g_v2.full_refresh_every != 4 && g_v2.full_refresh_every != 6 &&
            g_v2.full_refresh_every != 10 && g_v2.full_refresh_every != 15) {
            g_v2.full_refresh_every = 6;
        }
        g_v2.left_hand_mode = doc["left_hand_mode"] | false;
        g_v2.auto_turn_sec = doc["auto_turn_sec"] | 0;
        if (g_v2.auto_turn_sec != 0 && g_v2.auto_turn_sec != 6 &&
            g_v2.auto_turn_sec != 10 && g_v2.auto_turn_sec != 15) {
            g_v2.auto_turn_sec = 0;
        }
        g_v2.auto_rotate_180 = doc["auto_rotate_180"] | true;
        g_v2.custom_lock_img = doc["custom_lock_img"] | false;
        g_v2.ble_pager_enabled = doc["ble_pager_enabled"] | false;
        g_v2.margin_mode = doc["margin_mode"] | 1;
        if (g_v2.margin_mode < 0 || g_v2.margin_mode > 2) g_v2.margin_mode = 1;
        g_v2.show_underline = doc["show_underline"] | true;
    }
    f.close();
}

void v2_settings_save() {
    if (!storage_sd_ok()) return;
    if (!SD.exists("/weread")) SD.mkdir("/weread");
    File f = SD.open(SETTINGS_V2_PATH, "w");
    if (!f) return;
    JsonDocument doc;
    doc["dark_mode"] = g_v2.dark_mode;
    doc["full_refresh_every"] = g_v2.full_refresh_every;
    doc["left_hand_mode"] = g_v2.left_hand_mode;
    doc["auto_turn_sec"] = g_v2.auto_turn_sec;
    doc["auto_rotate_180"] = g_v2.auto_rotate_180;
    doc["custom_lock_img"] = g_v2.custom_lock_img;
    doc["ble_pager_enabled"] = g_v2.ble_pager_enabled;
    doc["margin_mode"] = g_v2.margin_mode;
    doc["show_underline"] = g_v2.show_underline;
    serializeJson(doc, f);
    f.close();
}

void v2_rtc_sync_from_ntp() {
    // UTC+8 北京时间校时（同时保留 unix time 给微信读书签名）
    configTime(8 * 3600, 0, "ntp.aliyun.com", "pool.ntp.org", "time.nist.gov");
    struct tm tm_info;
    if (getLocalTime(&tm_info, 1500)) {
        if (M5.Rtc.isEnabled()) {
            m5::rtc_datetime_t dt;
            dt.date.year = tm_info.tm_year + 1900;
            dt.date.month = tm_info.tm_mon + 1;
            dt.date.date = tm_info.tm_mday;
            dt.date.weekDay = tm_info.tm_wday;
            dt.time.hours = tm_info.tm_hour;
            dt.time.minutes = tm_info.tm_min;
            dt.time.seconds = tm_info.tm_sec;
            M5.Rtc.setDateTime(dt);
            Serial.printf("[RTC] NTP 校时并写入硬件时钟: %04d-%02d-%02d %02d:%02d\n",
                          dt.date.year, dt.date.month, dt.date.date,
                          dt.time.hours, dt.time.minutes);
        }
    }
}

String v2_get_clock_hhmm() {
    char buf[16] = "--:--";
    if (M5.Rtc.isEnabled()) {
        auto dt = M5.Rtc.getDateTime();
        if (dt.date.year >= 2024 && dt.date.year <= 2099) {
            snprintf(buf, sizeof(buf), "%02d:%02d", dt.time.hours, dt.time.minutes);
            return String(buf);
        }
    }
    time_t now = time(nullptr);
    if (now > 1700000000) {
        struct tm tm_info;
        localtime_r(&now, &tm_info);
        snprintf(buf, sizeof(buf), "%02d:%02d", tm_info.tm_hour, tm_info.tm_min);
    }
    return String(buf);
}

int v2_check_imu_rotation(int current_rot) {
    if (!g_v2.auto_rotate_180 || !M5.Imu.isEnabled()) return -1;
    static unsigned long last_check = 0;
    if (millis() - last_check < 800) return -1;
    last_check = millis();

    float ax = 0, ay = 0, az = 0;
    if (!M5.Imu.getAccel(&ax, &ay, &az)) return -1;
    // 平放桌面（|az| 很大）时不触发旋转
    if (fabsf(az) > 0.85f) return -1;

    int candidate = -1;
    // PaperS3 竖屏正握与倒握（留 0.55g 滞回防抖）
    if (ay > 0.55f) candidate = 0;
    else if (ay < -0.55f) candidate = 2;

    static int last_cand = -1;
    static int stable_cnt = 0;
    if (candidate >= 0 && candidate != current_rot) {
        if (candidate == last_cand) {
            if (++stable_cnt >= 2) {
                stable_cnt = 0;
                return candidate;
            }
        } else {
            last_cand = candidate;
            stable_cnt = 1;
        }
    } else {
        stable_cnt = 0;
        last_cand = -1;
    }
    return -1;
}

String v2_find_custom_lock_image() {
    if (!storage_sd_ok() || !SD.exists("/pic")) return "";
    File dir = SD.open("/pic");
    if (!dir) return "";
    std::vector<String> imgs;
    File f;
    while ((f = dir.openNextFile())) {
        String n = f.name();
        if (!f.isDirectory()) {
            String low = n;
            low.toLowerCase();
            if (low.endsWith(".jpg") || low.endsWith(".jpeg") || low.endsWith(".png")) {
                if (!n.startsWith("/")) n = "/pic/" + n;
                imgs.push_back(n);
            }
        }
        f.close();
        if (imgs.size() >= 20) break;
    }
    dir.close();
    if (imgs.empty()) return "";
    static size_t idx = 0;
    String pick = imgs[idx % imgs.size()];
    idx++;
    return pick;
}

