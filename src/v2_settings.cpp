#include "v2_settings.h"
#include "storage.h"
#include <M5Unified.h>
#include <SD.h>
#include <ArduinoJson.h>
#include <algorithm>
#include <time.h>
#include <esp_sntp.h>

SettingsV2 g_v2;
static const char* SETTINGS_V2_PATH = "/weread/settings_v2.json";

void v2_settings_load() {
    if (!storage_sd_ok()) return;
    File f = SD.open(SETTINGS_V2_PATH, "r");
    if (!f) return;
    JsonDocument doc;
    if (!deserializeJson(doc, f)) {
        g_v2.dark_mode = doc["dark_mode"] | false;
        g_v2.full_refresh_every = doc["full_refresh_every"] | 20;
        if (g_v2.full_refresh_every != 10 && g_v2.full_refresh_every != 20 &&
            g_v2.full_refresh_every != 30 && g_v2.full_refresh_every != 0) {
            g_v2.full_refresh_every = 20;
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
        if (g_v2.margin_mode < 0 || g_v2.margin_mode > 3) g_v2.margin_mode = 1;
        g_v2.show_underline = doc["show_underline"] | true;
        g_v2.font_size_px = doc["font_size_px"] | 34;
        if (g_v2.font_size_px != 26 && g_v2.font_size_px != 30 && g_v2.font_size_px != 34 &&
            g_v2.font_size_px != 38 && g_v2.font_size_px != 44) {
            g_v2.font_size_px = 34;
        }
        g_v2.refresh_mode = doc["refresh_mode"] | 0;
        if (g_v2.refresh_mode < 0 || g_v2.refresh_mode > 3) g_v2.refresh_mode = 0;
        g_v2.poweroff_img_idx = doc["poweroff_img_idx"] | 0;
        if (g_v2.poweroff_img_idx < 0) g_v2.poweroff_img_idx = 0;
        g_v2.poweroff_img_idx = doc["poweroff_img_idx"] | 0;
        if (g_v2.poweroff_img_idx < 0) g_v2.poweroff_img_idx = 0;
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
    doc["font_size_px"] = g_v2.font_size_px;
    doc["refresh_mode"] = g_v2.refresh_mode;
    doc["poweroff_img_idx"] = g_v2.poweroff_img_idx;
    serializeJson(doc, f);
    f.close();
}

void v2_rtc_sync_from_ntp() {
    static unsigned long s_last_ntp_ok_ms = 0;
    // 10 分钟内已经校准过则跳过等待，加快同步速度
    if (s_last_ntp_ok_ms > 0 && (millis() - s_last_ntp_ok_ms < 10UL * 60 * 1000)) return;

    // 强制等待真实 NTP 报文完成（不能只看 getLocalTime，否则会被 BM8563 旧错误时间短路跳过！）
    sntp_set_sync_status(SNTP_SYNC_STATUS_RESET);
    configTime(0, 0, "ntp.aliyun.com", "cn.pool.ntp.org", "time.nist.gov");
    unsigned long t0 = millis();
    while (sntp_get_sync_status() != SNTP_SYNC_STATUS_COMPLETED && millis() - t0 < 3000) {
        delay(50);
    }
    if (sntp_get_sync_status() == SNTP_SYNC_STATUS_COMPLETED) {
        s_last_ntp_ok_ms = millis();
        time_t now = time(nullptr);
        struct tm utc_tm;
        gmtime_r(&now, &utc_tm);
        if (M5.Rtc.isEnabled()) {
            // 读取当前 BM8563 时间，只有误差 >= 60 秒（或未初始化）时才写入校准
            auto cur = M5.Rtc.getDateTime();
            bool need_write = (cur.date.year < 2024 || cur.date.year > 2099);
            if (!need_write) {
                struct tm rtm = {};
                rtm.tm_year = cur.date.year - 1900;
                rtm.tm_mon  = cur.date.month - 1;
                rtm.tm_mday = cur.date.date;
                rtm.tm_hour = cur.time.hours;
                rtm.tm_min  = cur.time.minutes;
                rtm.tm_sec  = cur.time.seconds;
                // 粗略同日/跨日秒差判断（mktime 在 UTC 模式下等价 timegm）
                time_t rtc_t = mktime(&rtm);
                long diff = (long)(now - rtc_t);
                if (diff < 0) diff = -diff;
                if (diff >= 60) need_write = true;
            }
            if (need_write) {
                m5::rtc_datetime_t dt;
                dt.date.year = utc_tm.tm_year + 1900;
                dt.date.month = utc_tm.tm_mon + 1;
                dt.date.date = utc_tm.tm_mday;
                dt.date.weekDay = utc_tm.tm_wday;
                dt.time.hours = utc_tm.tm_hour;
                dt.time.minutes = utc_tm.tm_min;
                dt.time.seconds = utc_tm.tm_sec;
                M5.Rtc.setDateTime(dt);
                Serial.printf("[RTC] 误差>=1分钟，已校准北京时间(UTC+8): %02d:%02d\n",
                              (dt.time.hours + 8) % 24, dt.time.minutes);
            } else {
                Serial.printf("[RTC] 时钟误差<1分钟，无需写入 (%02d:%02d)\n",
                              (utc_tm.tm_hour + 8) % 24, utc_tm.tm_min);
            }
        }
    } else {
        Serial.println("[RTC] NTP 校时超时，暂保持原时钟");
    }
}

String v2_get_clock_hhmm() {
    char buf[16] = "--:--";
    if (M5.Rtc.isEnabled()) {
        auto dt = M5.Rtc.getDateTime();
        if (dt.date.year >= 2024 && dt.date.year <= 2099) {
            snprintf(buf, sizeof(buf), "%02d:%02d", (dt.time.hours + 8) % 24, dt.time.minutes);
            return String(buf);
        }
    }
    time_t now = time(nullptr);
    if (now > 1700000000) {
        now += 8 * 3600;
        struct tm tm_info;
        gmtime_r(&now, &tm_info);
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

String v2_find_default_sleep_image() {
    if (!storage_sd_ok()) return "";
    if (SD.exists("/pic/sleep_default.jpg")) return "/pic/sleep_default.jpg";
    if (SD.exists("/pic/sleep_default.png")) return "/pic/sleep_default.png";
    return "";
}

String v2_next_poweroff_image() {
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
            int sl = low.lastIndexOf('/');
            String base = (sl >= 0) ? low.substring(sl + 1) : low;
            if (base.startsWith("poweroff_") && (base.endsWith(".jpg") || base.endsWith(".jpeg") || base.endsWith(".png"))) {
                if (!n.startsWith("/")) n = "/pic/" + n;
                imgs.push_back(n);
            }
        }
        f.close();
        if (imgs.size() >= 20) break;
    }
    dir.close();
    if (imgs.empty()) return v2_find_default_sleep_image();
    std::sort(imgs.begin(), imgs.end());
    int idx = g_v2.poweroff_img_idx % (int)imgs.size();
    String pick = imgs[idx];
    g_v2.poweroff_img_idx = (idx + 1) % (int)imgs.size();
    v2_settings_save();
    Serial.printf("[关机壁纸] 轮播第 %d/%d 张: %s\n", idx + 1, (int)imgs.size(), pick.c_str());
    return pick;
}

