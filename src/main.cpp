// main.cpp — PaperS3 微信读书阅读器
// 流程：初始化 → WiFi(无配置/失败进配网门户) → 拉书架(cookie 过期进扫码登录) → 书架(封面,最近阅读排序)
//       → 书籍详情(封面/简介/热门评论/继续阅读/下载整本) → 图文混排正文
// 交互：阅读页 左半=上页 右半=下页 顶部=回书架；书架 点行=详情 底部=翻页 右上=字体/WiFi/登录；详情/字体页 顶部=返回
// 刷新：翻页 epd_fast 异步推送（不等波形），每 8 次翻页一次 epd_quality 全刷清残影
// 触摸：独立 10ms 高频任务采集，主循环只消费事件
// 存储：配置/进度/章节缓存均存 SD /weread/（配置 SPIFFS 回退）；封面插图缓存 /weread/img/
#include <M5Unified.h>
#include <WiFi.h>
#include <SPIFFS.h>
#include <SD.h>
#include <SPI.h>
#include <ArduinoJson.h>
#include <algorithm>
#include <unordered_set>
#include <string>
#include <time.h>
#include <mbedtls/platform.h>
#include <esp_heap_caps.h>
#include <nvs_flash.h>
#include <nvs.h>
#include <esp_system.h>
#include "config.h"
#include "storage.h"
#include "weread_client.h"
#include "weread_api.h"
#include "edcbook_font.h"
#include "img_render.h"
#include "boot_logo.h"
#include "provision.h"
#include "weread_login.h"
#include "network_diag.h"
#include "v2_settings.h"
#include "ble_pager.h"
#include "wallpapers_builtin.h"
#include <esp_sleep.h>
// qrcodegen 的枚举 Ecc::LOW/HIGH 与 Arduino 的 LOW/HIGH 宏冲突，包含前先 undef
#undef LOW
#undef HIGH
#include "qrcodegen.hpp"

static M5Canvas canvas(&M5.Display);
static M5Canvas next_canvas(&M5.Display); // 8MB PSRAM 下一页预渲染画布
static bool g_next_canvas_ok = false;
static bool g_prerender_valid = false;
static int  g_prerender_ch = -1;
static int  g_prerender_page = -1;
static bool g_prerender_dark = false;
static String g_prerender_book;

static std::vector<BookEntry> g_shelf;
static std::vector<ChapterEntry> g_chapters;
static String g_format; // epub / txt
static BookEntry g_cur_book; // 当前书（开书时从书架复制；快速恢复时从 state.json 重建，不依赖书架已加载）

// ---------- 阅读器状态 ----------
enum Screen { SCR_SHELF, SCR_BOOK, SCR_READING, SCR_FONT, SCR_TOC, SCR_SETTINGS };
static Screen g_screen = SCR_SHELF;
static Screen g_settings_return_screen = SCR_READING; // v2.21: 记录从书架还是阅读页进的设置，点返回准确回去
static bool g_reader_menu_open = false;      // v2: 沉浸阅读页底部快捷菜单开关
static unsigned long g_last_auto_turn_ms = 0; // v2: 自动翻页计时
static int  g_cur_rotation = 0;              // v2: 当前屏幕方向 (0=正握, 2=180°倒握)
static bool g_pending_sync = false;          // v2: 离线翻页脏标记，有网时补推
static unsigned long g_center_tap_ms = 0;    // v2: 双击中间休眠计时
static bool g_center_tap_pending = false;    // v2: 等待区分单击(呼菜单)与双击(休眠)
static int g_shelf_page = 0;          // 书架当前页
static int g_book_idx = -1;           // 当前书（g_shelf 下标）
static int g_ch_idx = 0;              // 当前章（g_chapters 下标）
static String g_title;                // 当前章标题
static std::vector<ContentBlock> g_blocks; // 当前章图文块
struct Cursor { int blk; int off; };  // 分页游标：第 blk 块的 off 字节处
static std::vector<Cursor> g_pages;   // 每页起始游标
static int g_page = 0;                // 当前页
static int g_fast_count = 0;          // 快刷计数（每 N 次插一次全刷）
#define FULL_REFRESH_EVERY 8          // 每 N 次快刷做一次 quality 全刷清残影
#define SHELF_PER_PAGE 5              // 书架每页本数（封面行布局）
static unsigned long g_last_progsave_ms = 0; // 进度本地保存节流
static unsigned long g_last_activity = 0;    // 最后操作时间（闲置自动休眠用）
#define AUTO_SLEEP_MS (5UL * 60 * 1000)      // 闲置 5 分钟自动休眠
#define UI_FONT_PATH "/font/霞鹜文楷30.bin"   // v2.2: 30px 精致 UI 字体（绝不超出按钮框，缺失时自动回退 _大.bin）
#define UI_FONT_FALLBACK "/font/霞鹜文楷_大.bin"
static EdcFont g_ui_font;                    // UI 字体（固定，保证菜单永远可显示）
static EdcFont g_read_font;                  // 正文字体（阅读页内可切换，只影响正文）
static String g_read_font_path = UI_FONT_PATH; // 当前正文字体路径（字体选择页打勾用）
static volatile bool g_stage_ui_ok = false;    // 主任务拉取时允许画进度屏（防后台任务并发画屏）

// 前置声明（定义在后面的函数）
static void paginate_current();
static void render_page(epd_mode_t mode, bool wait);
static void shelf_relogin();
static void sort_shelf_recent();
static bool book_img_off(const String& bookId);
static String resolve_img(const String& ref);
static bool blocks_cache_exists(const String& bookId, const String& chapterUid);
static void blocks_cache_save(const String& bookId, const String& chapterUid, const std::vector<ContentBlock>& blocks);
static void render_settings();
static void handle_settings_touch(int x, int y);
static void invalidate_prerender() { g_prerender_valid = false; }
static void sync_with_cloud(bool is_push, bool allow_wifi_connect = true, bool show_ui_bar = true);

// ---------- 触摸事件队列（touch_task → loop，支持点击 + 水平滑动翻页） ----------
struct TouchPoint { int16_t x, y, dx, dy; bool is_swipe; };
static QueueHandle_t g_touch_q = nullptr;

// 触摸采集任务：10ms 高频采集，手指按下即响应点击（超跟手！），按下后横向拖超 55px 才判滑动
static void touch_task(void*) {
    bool pressing = false;
    bool sent_swipe = false;
    int16_t sx = 0, sy = 0;
    unsigned long last_evt_ms = 0;
    while (true) {
        M5.update();
        if (M5.Touch.isEnabled()) {
            auto& t = M5.Touch.getDetail();
            if (t.wasPressed()) {
                pressing = true;
                sent_swipe = false;
                sx = t.x; sy = t.y;
                unsigned long now = millis();
                if (now - last_evt_ms > 70) {
                    last_evt_ms = now;
                    TouchPoint pt{ sx, sy, 0, 0, false };
                    xQueueSend(g_touch_q, &pt, 0);
                }
            } else if (pressing && !sent_swipe && t.isPressed()) {
                int16_t dx = t.x - sx;
                int16_t dy = t.y - sy;
                if (abs(dx) >= 60 && abs(dx) > abs(dy) * 2) {
                    sent_swipe = true;
                    last_evt_ms = millis();
                    TouchPoint pt{ sx, sy, dx, dy, true };
                    xQueueSend(g_touch_q, &pt, 0);
                }
            } else if (t.wasReleased()) {
                pressing = false;
                sent_swipe = false;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

// 等待一次点按，超时返回 false（进入前丢弃旧事件）
static bool wait_tap(unsigned long timeout_ms) {
    if (!g_touch_q) { delay(timeout_ms); return false; }
    xQueueReset(g_touch_q);
    TouchPoint pt;
    return xQueueReceive(g_touch_q, &pt, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

// ---------- 屏幕辅助 ----------
// EPD 阻塞刷新：setEpdMode 必须在 pushSprite 之前（写入时按模式抖动位深），pushSprite 自动触发异步刷新
static void epd_flush(epd_mode_t mode) {
    M5.Display.setEpdMode(mode);
    unsigned long t0 = millis();
    canvas.pushSprite(0, 0);
    M5.Display.waitDisplay(); // 等波形物理播放完
    Serial.printf("[刷新] mode=%d 耗时 %lu ms\n", (int)mode, millis() - t0);
}

// EPD 非阻塞刷新：推送后立即返回，波形由后台任务播放 —— 翻页用，点按不会被刷新阻塞/丢弃
static void epd_flush_async(epd_mode_t mode) {
    M5.Display.setEpdMode(mode);
    unsigned long t0 = millis();
    while (M5.Display.displayBusy()) delay(1); // 仅更新队列满才等（极端连翻）
    canvas.pushSprite(0, 0);
    Serial.printf("[刷新-异步] mode=%d 推送耗时 %lu ms\n", (int)mode, millis() - t0);
}

// ---------- v2 墨水屏 4 阶极简灰阶常量 (RGB565) ----------
static inline uint16_t gray565(uint8_t g) {
    return ((uint16_t)(g & 0xF8) << 8) | ((uint16_t)(g & 0xFC) << 3) | (g >> 3);
}
static const uint16_t COL_V2_BLACK      = 0x0000; // #000000 纯黑主墨
static const uint16_t COL_V2_WHITE      = 0xFFFF; // #FFFFFF 纸白
static const uint16_t COL_V2_DARK_GRAY  = 0x5AEB; // ~#5A5A5A 次级信息（作者/进度/时间）
static const uint16_t COL_V2_MID_GRAY   = 0x9492; // ~#949494 辅助标签/章节名
static const uint16_t COL_V2_LIGHT_GRAY = 0xD69A; // ~#D6D6D6 细分割线/进度条底轨
static const uint16_t COL_V2_SOFT_BG    = 0xF79E; // ~#F4F4F4 极浅卡片底色
static const uint16_t COL_V2_DARK_SUB   = 0xAD55; // ~#AAAAAA 深色模式次级文字
static const uint16_t COL_V2_DARK_TRACK = 0x4208; // ~#424242 深色模式进度条底轨

// 高性能批量像素字形绘制：startWrite + 16阶预计算LUT + 支持任意前景色/深色反白 + 支持任意画布
static int drawTextToCanvas(M5Canvas& dst, EdcFont& font, const String& utf8,
                            int x, int y, int scale, uint8_t fg_g, uint8_t bg_g, bool bold) {
    if (!font.loaded()) {
        dst.setTextColor(gray565(fg_g), gray565(bg_g));
        dst.drawString(utf8, x, y);
        return x + utf8.length() * 12;
    }
    // v2.11 梦大同款零残影秘诀：无闪模式(epd_fastest)为1-bit驱动，必须输出纯黑/纯白二值墨水，
    // 消除中间灰阶像素，翻页时每个像素才能获得满幅擦除电压，彻底抑制上一页虚影！
    bool binary_1bit = (g_v2.refresh_mode <= 1) && (fg_g == 0 || fg_g == 255);
    static const uint8_t INK_CURVE[16] = { 0, 0, 0, 1, 2, 4, 6, 8, 10, 12, 13, 14, 15, 15, 15, 15 };
    uint16_t lut[16];
    uint16_t solid_fg = gray565(fg_g);
    uint8_t cutoff = binary_1bit ? 9 : 12;
    for (int i = 0; i < 16; i++) {
        if (binary_1bit) {
            lut[i] = solid_fg;
        } else {
            int a = INK_CURVE[i];
            int out = ((int)bg_g * a + (int)fg_g * (15 - a)) / 15;
            lut[i] = gray565((uint8_t)out);
        }
    }

    const uint8_t* p = (const uint8_t*)utf8.c_str();
    int cx = x;
    std::vector<uint8_t> pix;
    int passes = bold ? 2 : 1;

    dst.startWrite();
    while (*p) {
        uint32_t cp = EdcFont::nextCodepoint(p);
        if (cp == 0) break;
        int idx = font.findGlyph((uint16_t)cp);
        if (idx < 0) { cx += font.fontHeight() / 2 * scale; continue; }
        int w, h, xo, yo, adv;
        if (!font.decodeGlyph(idx, pix, w, h, xo, yo, adv)) {
            cx += (adv > 0 ? adv : font.fontHeight() / 2) * scale;
            continue;
        }
        for (int pass = 0; pass < passes; pass++) {
            int bx = cx + xo * scale + pass;
            int by = y + yo * scale;
            if (scale == 1) {
                for (int row = 0; row < h; row++) {
                    int py = by + row;
                    if ((unsigned)py >= (unsigned)SCREEN_H) continue;
                    const uint8_t* rp = pix.data() + row * w;
                    for (int col = 0; col < w; col++) {
                        uint8_t g = rp[col];
                        if (g >= cutoff) continue;
                        int px = bx + col;
                        if ((unsigned)px < (unsigned)SCREEN_W) {
                            dst.writePixel(px, py, lut[g]);
                        }
                    }
                }
            } else {
                for (int row = 0; row < h; row++) {
                    const uint8_t* rp = pix.data() + row * w;
                    for (int col = 0; col < w; col++) {
                        uint8_t g = rp[col];
                        if (g >= cutoff) continue;
                        dst.writeFillRect(bx + col * scale, by + row * scale, scale, scale, lut[g]);
                    }
                }
            }
        }
        cx += (adv > 0 ? adv : w) * scale;
    }
    dst.endWrite();
    return cx;
}

// 支持满行两端对齐（Justify）的批量字形绘制：将剩余像素均匀分布到字符间隙，让左右边缘像纸质书一样笔直
static int drawTextJustifiedToCanvas(M5Canvas& dst, EdcFont& font, const String& utf8,
                                     int x, int y, int target_w, bool justify,
                                     uint8_t fg_g, uint8_t bg_g, bool bold) {
    if (!justify || !font.loaded()) {
        return drawTextToCanvas(dst, font, utf8, x, y, 1, fg_g, bg_g, bold);
    }
    std::vector<uint16_t> cps;
    const uint8_t* p = (const uint8_t*)utf8.c_str();
    while (*p) {
        uint32_t cp = EdcFont::nextCodepoint(p);
        if (cp == 0) break;
        cps.push_back((uint16_t)cp);
    }
    if (cps.size() < 4) return drawTextToCanvas(dst, font, utf8, x, y, 1, fg_g, bg_g, bold);
    int raw_w = font.textWidth(utf8);
    int extra = target_w - raw_w;
    if (extra < 2 || extra > 48) return drawTextToCanvas(dst, font, utf8, x, y, 1, fg_g, bg_g, bold);

    bool binary_1bit = (g_v2.refresh_mode <= 1) && (fg_g == 0 || fg_g == 255);
    static const uint8_t INK_CURVE[16] = { 0, 0, 0, 1, 2, 4, 6, 8, 10, 12, 13, 14, 15, 15, 15, 15 };
    uint16_t lut[16];
    uint16_t solid_fg = gray565(fg_g);
    uint8_t cutoff = binary_1bit ? 9 : 12;
    for (int i = 0; i < 16; i++) {
        if (binary_1bit) {
            lut[i] = solid_fg;
        } else {
            int a = INK_CURVE[i];
            int out = ((int)bg_g * a + (int)fg_g * (15 - a)) / 15;
            lut[i] = gray565((uint8_t)out);
        }
    }

    int gaps = (int)cps.size() - 1;
    int cx_acc = 0;
    int passes = bold ? 2 : 1;
    std::vector<uint8_t> pix;
    int cx = x;

    dst.startWrite();
    for (size_t i = 0; i < cps.size(); i++) {
        int idx = font.findGlyph(cps[i]);
        if (idx < 0) { cx += font.fontHeight() / 2; continue; }
        int w, h, xo, yo, adv;
        if (!font.decodeGlyph(idx, pix, w, h, xo, yo, adv)) {
            cx += (adv > 0 ? adv : font.fontHeight() / 2);
            continue;
        }
        for (int pass = 0; pass < passes; pass++) {
            int bx = cx + xo + pass;
            int by = y + yo;
            for (int row = 0; row < h; row++) {
                int py = by + row;
                if ((unsigned)py >= (unsigned)SCREEN_H) continue;
                const uint8_t* rp = pix.data() + row * w;
                for (int col = 0; col < w; col++) {
                    uint8_t g = rp[col];
                    if (g >= cutoff) continue;
                    int px = bx + col;
                    if ((unsigned)px < (unsigned)SCREEN_W) dst.writePixel(px, py, lut[g]);
                }
            }
        }
        cx += (adv > 0 ? adv : w);
        if ((int)i < gaps) {
            int next_acc = (extra * (int)(i + 1)) / gaps;
            cx += (next_acc - cx_acc);
            cx_acc = next_acc;
        }
    }
    dst.endWrite();
    return cx;
}

static int drawTextFontScaled(EdcFont& font, const String& utf8, int x, int y, int scale) {
    return drawTextToCanvas(canvas, font, utf8, x, y, scale, 0, 255, false);
}

static int drawTextFont(EdcFont& font, const String& utf8, int x, int y) {
    return drawTextToCanvas(canvas, font, utf8, x, y, 1, 0, 255, false);
}

// 仿粗体：x+1 二次绘制
static int drawTextFontEx(EdcFont& font, const String& utf8, int x, int y, int scale, bool bold) {
    return drawTextToCanvas(canvas, font, utf8, x, y, scale, 0, 255, bold);
}

// UI 字体便捷封装（支持纯黑、中灰、浅灰、黑底白字）
static int drawUI(const String& s, int x, int y) { return drawTextToCanvas(canvas, g_ui_font, s, x, y, 1, 0, 255, false); }
static int drawUIBold(const String& s, int x, int y) { return drawTextToCanvas(canvas, g_ui_font, s, x, y, 1, 0, 255, true); }
static int drawUIGray(const String& s, int x, int y, uint8_t fg = 95, uint8_t bg = 255, bool bold = false) {
    return drawTextToCanvas(canvas, g_ui_font, s, x, y, 1, fg, bg, bold);
}
static int drawUIWhiteOnBlack(const String& s, int x, int y, bool bold = false) {
    return drawTextToCanvas(canvas, g_ui_font, s, x, y, 1, 255, 0, bold);
}
static int drawRead(const String& s, int x, int y) { return drawTextToCanvas(canvas, g_read_font, s, x, y, 1, 0, 255, false); }
static int drawReadStyleTo(M5Canvas& dst, const String& s, int x, int y, uint8_t style, bool dark) {
    uint8_t fg = dark ? 255 : 0;
    uint8_t bg = dark ? 0 : 255;
    if (style == 1) return drawTextToCanvas(dst, g_read_font, s, x, y, 2, fg, bg, true);
    if (style >= 2 && style <= 4) return drawTextToCanvas(dst, g_read_font, s, x, y, 1, fg, bg, true);
    return drawTextToCanvas(dst, g_read_font, s, x, y, 1, fg, bg, false);
}
static int drawReadStyle(const String& s, int x, int y, uint8_t style) {
    return drawReadStyleTo(canvas, s, x, y, style, g_v2.dark_mode);
}

// 测量文本宽度
static int textWidthFont(EdcFont& font, const String& utf8) {
    if (!font.loaded()) return utf8.length() * 8;
    return font.textWidth(utf8);
}
static int textWidthUI(const String& s)   { return textWidthFont(g_ui_font, s); }
static int textWidthRead(const String& s) { return textWidthFont(g_read_font, s); }

// 按像素宽度截断字符串（超宽加 …）
static String truncate_px(const String& s, int max_w) {
    if (textWidthUI(s) <= max_w) return s;
    String out;
    const uint8_t* p = (const uint8_t*)s.c_str();
    while (*p) {
        const uint8_t* q = p;
        uint32_t cp = EdcFont::nextCodepoint(p);
        if (cp == 0) break;
        String ch((const char*)q, (unsigned int)(p - q));
        if (textWidthUI(out + ch + "…") > max_w) break;
        out += ch;
    }
    return out + "…";
}

// ---------- v2 通用极简墨水屏控件 ----------
static void draw_v2_switch(M5Canvas& dst, int x, int y, bool on) {
    if (on) {
        dst.fillRoundRect(x, y, 56, 28, 14, COL_V2_BLACK);
        dst.fillCircle(x + 42, y + 14, 11, COL_V2_WHITE);
    } else {
        dst.fillRoundRect(x, y, 56, 28, 14, COL_V2_WHITE);
        dst.drawRoundRect(x, y, 56, 28, 14, COL_V2_MID_GRAY);
        dst.drawRoundRect(x + 1, y + 1, 54, 26, 13, COL_V2_MID_GRAY);
        dst.fillCircle(x + 14, y + 14, 10, COL_V2_MID_GRAY);
    }
}

static void draw_v2_book_placeholder(M5Canvas& dst, int x, int y, int w, int h, const String& title) {
    dst.fillRoundRect(x, y, w, h, 8, COL_V2_SOFT_BG);
    dst.drawRoundRect(x, y, w, h, 8, COL_V2_MID_GRAY);
    dst.drawFastVLine(x + 12, y + 2, h - 4, COL_V2_LIGHT_GRAY);
    dst.drawFastVLine(x + 13, y + 2, h - 4, COL_V2_LIGHT_GRAY);
    // 取前 2~4 个 UTF-8 字符居中绘制
    std::vector<String> chars;
    const uint8_t* p = (const uint8_t*)title.c_str();
    while (*p && chars.size() < 4) {
        const uint8_t* q = p;
        EdcFont::nextCodepoint(p);
        chars.push_back(String((const char*)q, (unsigned int)(p - q)));
    }
    int fh = g_ui_font.loaded() ? g_ui_font.fontHeight() : 30;
    if (chars.size() <= 2) {
        String s; for (auto& c : chars) s += c;
        int tw = textWidthUI(s);
        drawTextToCanvas(dst, g_ui_font, s, x + 12 + max(0, (w - 12 - tw) / 2), y + (h - fh) / 2, 1, 95, 242, true);
    } else {
        String l1 = chars[0] + chars[1];
        String l2 = chars[2] + (chars.size() > 3 ? chars[3] : "");
        int w1 = textWidthUI(l1), w2 = textWidthUI(l2);
        drawTextToCanvas(dst, g_ui_font, l1, x + 12 + max(0, (w - 12 - w1) / 2), y + h / 2 - fh - 2, 1, 95, 242, true);
        drawTextToCanvas(dst, g_ui_font, l2, x + 12 + max(0, (w - 12 - w2) / 2), y + h / 2 + 2, 1, 95, 242, true);
    }
}

static int v3_get_filtered_battery();

// 精致状态栏（支持任意画布 & 深色模式）：蓝牙微标 + Wi-Fi + 电量数字 + 圆角电池（v2.20 深炭灰柔和对比）
static int draw_status_icons_to(M5Canvas& dst, int y = 14, bool dark = false) {
    uint16_t col = dark ? gray565(195) : gray565(68);
    uint8_t fg_g = dark ? 195 : 68;
    uint8_t bg_g = dark ? 0 : 255;

    // 电池图标（v3.3: 使用中值+EMA+单调防回弹滤波后的稳定电量，彻底告别 79%↔77% 乱飘！）
    int bx = SCREEN_W - 60, by = y + 6;
    dst.drawRoundRect(bx, by, 34, 18, 3, col);
    dst.fillRect(bx + 34, by + 5, 3, 8, col);
    int pct = v3_get_filtered_battery();
    if (pct < 0) pct = 0;
    int fill_w = max(2, 28 * pct / 100);
    dst.fillRect(bx + 3, by + 3, fill_w, 12, col);

    // 电量百分比文字
    String ptxt = String(pct) + "%";
    int pw = textWidthUI(ptxt);
    int px = bx - pw - 8;
    drawTextToCanvas(dst, g_ui_font, ptxt, px, y - 2, 1, fg_g, bg_g, false);

    // Wi-Fi 图标
    int wx = px - 30;
    if (WiFi.status() == WL_CONNECTED) {
        int cx = wx + 12, cy = y + 22;
        dst.fillCircle(cx, cy, 2, col);
        for (int r = 7; r <= 13; r += 6) {
            for (int a = -50; a <= 50; a += 12) {
                float rad = a * PI / 180.0f;
                dst.fillCircle(cx + (int)(r * sin(rad)), cy - (int)(r * cos(rad)), 1, col);
            }
        }
    } else {
        dst.drawLine(wx + 4, y + 8, wx + 20, y + 22, col);
        dst.drawLine(wx + 20, y + 8, wx + 4, y + 22, col);
    }

    // 蓝牙翻页器微标（开启时显示）
    int left_x = wx;
    if (g_v2.ble_pager_enabled) {
        int lx = wx - 20, ly = y + 6;
        dst.drawFastVLine(lx + 6, ly, 18, col);
        dst.drawLine(lx + 6, ly, lx + 12, ly + 5, col);
        dst.drawLine(lx + 12, ly + 5, lx + 2, ly + 13, col);
        dst.drawLine(lx + 2, ly + 5, lx + 12, ly + 13, col);
        dst.drawLine(lx + 12, ly + 13, lx + 6, ly + 18, col);
        left_x = lx;
    }
    return left_x;
}

static int draw_status_icons(int y = 14) {
    return draw_status_icons_to(canvas, y, false);
}

static void screen_msg(const String& line1, const String& line2 = "", const String& line3 = "") {
    canvas.fillSprite(TFT_WHITE);
    if (g_ui_font.loaded()) { // 中文字体已加载：用 UI 字体画（内置字体没有中文）
        drawUI(line1, 24, 60);
        if (line2.length()) drawUI(line2, 24, 150);
        if (line3.length()) drawUI(line3, 24, 240);
    } else {
        canvas.setTextColor(TFT_BLACK, TFT_WHITE);
        canvas.setTextDatum(TL_DATUM);
        canvas.setTextSize(2);
        canvas.drawString(line1, 20, 30);
        canvas.drawString(line2, 20, 70);
        canvas.drawString(line3, 20, 110);
    }
    epd_flush(epd_mode_t::epd_quality);
}

// 开机首屏：微信读书图标 + 底部细进度条（无闪白屏，进度条局部快刷推进）
static void show_splash_progress(int pct, bool first_draw = false) {
    if (first_draw) {
        canvas.fillSprite(TFT_WHITE);
        int lx = (SCREEN_W - BOOT_LOGO_W) / 2, ly = 260;
        for (int yy = 0; yy < BOOT_LOGO_H; yy++)
            for (int xx = 0; xx < BOOT_LOGO_W; xx++) {
                uint8_t v = BOOT_LOGO[yy * BOOT_LOGO_W + xx];
                canvas.drawPixel(lx + xx, ly + yy, canvas.color565(v, v, v));
            }
    }
    int bw = 240, bh = 8, bx = (SCREEN_W - bw) / 2, by = 480;
    canvas.fillRoundRect(bx, by, bw, bh, 4, COL_V2_WHITE);
    canvas.drawRoundRect(bx, by, bw, bh, 4, COL_V2_BLACK);
    int fw = max(6, bw * constrain(pct, 0, 100) / 100);
    canvas.fillRoundRect(bx, by, fw, bh, 4, COL_V2_BLACK);
    epd_flush(first_draw ? epd_mode_t::epd_quality : epd_mode_t::epd_fast);
}

static void show_splash(const String& subtitle = "") {
    show_splash_progress(15, true);
    (void)subtitle;
}

// 首屏状态行：文字叠加在首屏底部（快刷，不做全屏慢闪；用于 连接WiFi/加载书架 等进度提示）
static void splash_status(const String& text) {
    canvas.fillRect(0, 660, SCREEN_W, 80, TFT_WHITE); // 只清状态区
    drawUI(text, (SCREEN_W - textWidthUI(text)) / 2, 680);
    epd_flush(epd_mode_t::epd_fast);
}

// ---------- v2.21 带「‹ 取消返回」按钮的 WiFi 配网门户封装 ----------
static bool g_prov_cancelled = false;
static void prov_screen_msg(const String& line1, const String& line2 = "", const String& line3 = "") {
    canvas.fillSprite(COL_V2_WHITE);
    // 顶部明确返回栏
    drawUIBold("‹ 取消返回", 24, 18);
    canvas.drawFastHLine(24, 66, SCREEN_W - 48, COL_V2_BLACK);

    drawUIBold(line1, 28, 120);
    if (line2.length()) drawUI(line2, 28, 200);
    if (line3.length()) drawUI(line3, 28, 270);

    canvas.drawFastHLine(28, 360, SCREEN_W - 56, COL_V2_LIGHT_GRAY);
    drawUI("1. 手机连热点 PaperS3-阅读器", 28, 396);
    drawUI("2. 浏览器打开 192.168.4.1 配网", 28, 452);
    drawUI("3. 点左上角「取消返回」随时退出", 28, 508);
    epd_flush(epd_mode_t::epd_fast);
}
static bool prov_cancel_check() {
    TouchPoint pt;
    while (g_touch_q && xQueueReceive(g_touch_q, &pt, 0) == pdTRUE) {
        if (pt.y < 84) {
            g_prov_cancelled = true;
            return true;
        }
    }
    return false;
}
static void open_wifi_portal(const char* boot_error = "") {
    g_prov_cancelled = false;
    if (g_touch_q) xQueueReset(g_touch_q);
    run_provisioning_portal(prov_screen_msg, boot_error, prov_cancel_check);
    if (g_touch_q) xQueueReset(g_touch_q);
}

// ---------- 二维码登录页（带「‹ 取消返回」按钮） ----------
static bool g_qr_cancelled = false;
static bool qr_cancel_check() {
    TouchPoint pt;
    while (g_touch_q && xQueueReceive(g_touch_q, &pt, 0) == pdTRUE) {
        if (pt.y < 80) {
            g_qr_cancelled = true;
            return true;
        }
    }
    return false;
}

static void render_qr(const String& url, const String& status) {
    using qrcodegen::QrCode;
    QrCode qr = QrCode::encodeText(url.c_str(), QrCode::Ecc::LOW);
    canvas.fillSprite(TFT_WHITE);
    drawUIBold("‹ 取消返回", 24, 18);
    String ttl = "微信扫码登录";
    drawUIBold(ttl, SCREEN_W - 24 - textWidthUI(ttl), 18);
    canvas.drawFastHLine(24, 66, SCREEN_W - 48, COL_V2_BLACK);

    int size = qr.getSize();
    int scale = 400 / size; if (scale < 2) scale = 2;
    int px = scale * size;
    int ox = (SCREEN_W - px) / 2, oy = 180;
    canvas.fillRect(ox - 16, oy - 16, px + 32, px + 32, TFT_WHITE);
    canvas.drawRect(ox - 16, oy - 16, px + 32, px + 32, TFT_BLACK);
    for (int y = 0; y < size; y++)
        for (int x = 0; x < size; x++)
            if (qr.getModule(x, y))
                canvas.fillRect(ox + x * scale, oy + y * scale, scale, scale, TFT_BLACK);

    drawUI(status, 24, oy + px + 40);
    drawUI("登录后自动加载书架 · 点左上角可取消", 24, oy + px + 96);
    epd_flush(epd_mode_t::epd_quality);
}

// 扫码登录循环：用户点「取消返回」立即退出；失败/超时后点顶部返回、点中下部重试
static bool do_qr_login() {
    while (true) {
        g_qr_cancelled = false;
        if (g_touch_q) xQueueReset(g_touch_q);
        if (weread_login::run(render_qr, screen_msg, 240000, qr_cancel_check)) return true;
        if (g_qr_cancelled) return false;
        Serial.println("[login] 未完成，点屏幕中下部重试 / 点顶部返回");
        TouchPoint pt;
        if (!g_touch_q || xQueueReceive(g_touch_q, &pt, pdMS_TO_TICKS(120000)) != pdTRUE) return false;
        if (pt.y < 80) return false;
    }
}

// ---------- 配置小助手：改单个字段（保留其它字段） ----------
static void config_set(const String& key, const String& value) {
    JsonDocument doc;
    File f = open_config_read();
    if (f) { deserializeJson(doc, f); f.close(); }
    doc[key] = value;
    File w = open_config_write();
    if (w) { serializeJson(doc, w); w.close(); }
}

// ---------- 版式设置：加载/保存（v0.2.9） ----------
// 行距/段距/首行缩进三档（默认 1/1/2 = 标准/四分之一/两字符）
static int g_line_spacing = 1;
static int g_para_gap_mode = 1;
static int g_para_indent = 2;

// 从 config.json 读三档
static void layout_load() {
    File f = open_config_read();
    if (!f) return;
    JsonDocument doc;
    if (deserializeJson(doc, f)) { f.close(); return; }
    f.close();
    g_line_spacing  = doc["line_spacing"] | 1;
    g_para_gap_mode = doc["para_gap"]     | 1;
    g_para_indent   = doc["para_indent"]  | 2;
    // 防越界（配置文件被手动改坏）
    g_line_spacing  = constrain(g_line_spacing, 0, 2);
    g_para_gap_mode = constrain(g_para_gap_mode, 0, 2);
    g_para_indent   = constrain(g_para_indent, 0, 2);
}

// 改某一项后立即落盘 + 重排（分页/渲染共用参数函数，改完即生效）
static void layout_apply() {
    config_set("line_spacing", String(g_line_spacing));
    config_set("para_gap",     String(g_para_gap_mode));
    config_set("para_indent",  String(g_para_indent));
    paginate_current();
    g_page = constrain(g_page, 0, (int)g_pages.size() - 1);
}

// ---------- v3.3 手机级电池电量滤波算法（7点中值去毛刺 + EMA滑动平均 + 充放电单调限速防回弹） ----------
// 原理：PaperS3 靠 ADC 测锂电池电压，墨水屏刷新/Wi-Fi 发射瞬间压降 30~50mV 会让原始电量乱跳 2~3%。
// 算法：1) 7点滑动中值滤波滤除瞬时压降毛刺；2) EMA(alpha=0.15)平滑；
//       3) 未充电时严格单调递减（绝不回弹，每 20s 最多降 1%，需低于显示值 0.7% 迟滞阈值）；
//          充电时严格单调递增（每 15s 最多升 1%）。Core 1 单核采样，Core 0 只读缓存防 I2C 争抢。
static volatile int  g_cached_batt = -1;
static volatile bool g_cached_charging = false;
// v3.16: SD/SPI 总线统一只使用 storage.h 全局递归锁 sd_lock()/sd_unlock()，彻底消除双锁分裂导致的双核抢总线乱码！

static void v3_sample_power_if_due(bool force = false) {
    static unsigned long last_ms = 0;
    static unsigned long last_step_ms = 0;
    static int   win[7] = {0};
    static int   win_n = 0;
    static int   win_idx = 0;
    static float ema = -1.0f;
    static bool  inited = false;
    static bool  prev_chg = false;

    if (!force && inited && millis() - last_ms < 5000) return;
    last_ms = millis();

    bool chg = (M5.Power.isCharging() == m5::Power_Class::is_charging_t::is_charging);
    g_cached_charging = chg;

    if (!inited) {
        // 开机连续采 5 次取中值，避开开机浪涌初始化
        int boot_s[5]; int bn = 0;
        for (int i = 0; i < 5; i++) {
            int b = M5.Power.getBatteryLevel();
            if (b >= 0 && b <= 100) boot_s[bn++] = b;
            delay(8);
        }
        int init_b = 80;
        if (bn > 0) {
            std::sort(boot_s, boot_s + bn);
            init_b = boot_s[bn / 2];
        }
        for (int i = 0; i < 7; i++) win[i] = init_b;
        win_n = 7; win_idx = 0;
        ema = (float)init_b;
        g_cached_batt = init_b;
        prev_chg = chg;
        last_step_ms = millis();
        inited = true;
        return;
    }

    int raw = M5.Power.getBatteryLevel();
    if (raw < 0 || raw > 100) return;

    // 1) 7 点滑动窗口中值滤波
    win[win_idx] = raw;
    win_idx = (win_idx + 1) % 7;
    if (win_n < 7) win_n++;
    int tmp[7];
    for (int i = 0; i < win_n; i++) tmp[i] = win[i];
    std::sort(tmp, tmp + win_n);
    int med = tmp[win_n / 2];

    // 2) EMA 平滑
    ema = ema * 0.85f + (float)med * 0.15f;

    // 充放电状态切换时，重置步进计时器
    if (chg != prev_chg) {
        prev_chg = chg;
        last_step_ms = millis();
    }

    // 3) 非对称单调防抖 + 限速步进
    int disp = g_cached_batt;
    if (disp < 0) disp = med;
    unsigned long now = millis();
    if (!chg) {
        // 放电模式：只允许向下步进，绝不回弹（迟滞 0.7%，每 20s 最多降 1%）
        if (ema <= (float)disp - 0.7f && (now - last_step_ms >= 20000UL)) {
            disp = max(0, disp - 1);
            last_step_ms = now;
        }
    } else {
        // 充电模式：只允许向上步进（迟滞 0.7%，每 15s 最多升 1%）
        if (ema >= (float)disp + 0.7f && (now - last_step_ms >= 15000UL)) {
            disp = min(100, disp + 1);
            last_step_ms = now;
        }
    }
    g_cached_batt = disp;
}

static int v3_get_filtered_battery() {
    if (g_cached_batt < 0) v3_sample_power_if_due(true);
    return max(0, (int)g_cached_batt);
}

static bool sd_atomic_write_json(const String& path, const JsonDocument& doc) {
    if (!storage_sd_ok()) return false;
    // v3.8: 先在内存中整块序列化，再一次 bulk f.write() 落盘（杜绝 ArduinoJson 逐字节写 SD 的 100 倍慢速！）
    std::string buf;
    serializeJson(doc, buf);
    if (buf.empty()) return false;
    sd_lock();
    String tmp = path + ".tmp";
    File w = SD.open(tmp.c_str(), "w");
    bool ok = false;
    if (w) {
        size_t n = w.write((const uint8_t*)buf.data(), buf.size());
        w.flush();
        w.close();
        if (n == buf.size()) {
            if (SD.exists(path.c_str())) SD.remove(path.c_str());
            ok = SD.rename(tmp.c_str(), path.c_str());
        } else {
            SD.remove(tmp.c_str());
        }
    }
    sd_unlock();
    return ok;
}

static bool sd_atomic_write_text(const String& path, const String& content) {
    if (!storage_sd_ok()) return false;
    sd_lock();
    String tmp = path + ".tmp";
    File w = SD.open(tmp.c_str(), "w");
    bool ok = false;
    if (w) {
        size_t n = w.print(content);
        w.flush();
        w.close();
        if (n == content.length()) {
            if (SD.exists(path.c_str())) SD.remove(path.c_str());
            ok = SD.rename(tmp.c_str(), path.c_str());
        } else {
            SD.remove(tmp.c_str());
        }
    }
    sd_unlock();
    return ok;
}

// ---------- 阅读进度：本地（SD /weread/progress.json）+ 云端上传 ----------
static long g_local_prog_ts = 0; // 当前书本地最后阅读时间戳（unix 秒，供双向同步裁决）

static void progress_save_local(const String& bookId, int ch_idx, int page) {
    if (!storage_sd_ok()) return;
    if (millis() - g_last_progsave_ms < 3000) return; // 翻页节流 3s
    g_last_progsave_ms = millis();
    JsonDocument doc;
    sd_lock();
    File f = SD.open("/weread/progress.json", "r");
    if (f) { deserializeJson(doc, f); f.close(); }
    sd_unlock();
    JsonObject o = doc[bookId].to<JsonObject>();
    o["c"] = ch_idx; o["p"] = page;
    long now_ts = (long)time(nullptr);
    if (now_ts > 1700000000L) {
        o["ts"] = now_ts;
        if (g_cur_book.bookId == bookId) g_local_prog_ts = now_ts;
    }
    // v0.3.0：加存书名（离线书架兜底用，避免"未知书名"）
    if (g_cur_book.bookId == bookId && g_cur_book.title.length()) o["t"] = g_cur_book.title;
    sd_atomic_write_json("/weread/progress.json", doc);

    // 同步写"上次阅读位置"标记：任何方式重启（含电源键硬复位）后开机直接恢复到本页
    JsonDocument st;
    st["bookId"] = bookId;
    st["c"] = ch_idx;
    st["p"] = page;
    if (now_ts > 1700000000L) st["ts"] = now_ts;
    st["title"] = g_cur_book.title;   // 快速恢复用（不依赖书架加载）
    st["cover"] = g_cur_book.cover;
    st["format"] = g_format;
    sd_atomic_write_json("/weread/state.json", st);
}

static bool progress_load_local(const String& bookId, int& ch_idx, int& page, long* out_ts = nullptr) {
    ch_idx = 0; page = 0;
    if (out_ts) *out_ts = 0;
    if (!storage_sd_ok()) return false;
    sd_lock();
    File f = SD.open("/weread/progress.json", "r");
    if (!f) { sd_unlock(); return false; }
    JsonDocument doc;
    DeserializationError e = deserializeJson(doc, f);
    f.close();
    sd_unlock();
    if (e || !doc[bookId].is<JsonObject>()) return false;
    ch_idx = doc[bookId]["c"] | 0;
    page   = doc[bookId]["p"] | 0;
    if (out_ts) *out_ts = doc[bookId]["ts"] | 0L;
    return ch_idx > 0 || page > 0;
}

static uint64_t fnv1a_64(const char* s, size_t n) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < n; i++) { h ^= (uint8_t)s[i]; h *= 1099511628211ULL; }
    return h;
}

static volatile bool g_prog_dirty = false;
static unsigned long g_prog_dirty_ms = 0;
static unsigned long g_prerender_due_ms = 0;

static void progress_mark_dirty() {
    g_prog_dirty = true;
    g_prog_dirty_ms = millis();
}

static void progress_flush_if_dirty(bool force = false) {
    if (!g_prog_dirty) return;
    if (!force && millis() - g_prog_dirty_ms < 2500) return;
    g_prog_dirty = false;
    g_last_progsave_ms = 0; // 允许落盘
    progress_save_local(g_cur_book.bookId, g_ch_idx, g_page);
}
static SemaphoreHandle_t g_net_mtx = nullptr;  // 仅保护网络 TLS/HTTP 会话 WR（长周期 I/O 锁）
static SemaphoreHandle_t g_data_mtx = nullptr; // v3.17: 叶锁，仅保护 g_shelf/g_chapters/g_cur_book 内存快照（持有 <1ms，内部绝不碰网络/SD锁）
static void net_lock()    { if (g_net_mtx) xSemaphoreTakeRecursive(g_net_mtx, portMAX_DELAY); }
static void net_unlock()  { if (g_net_mtx) xSemaphoreGiveRecursive(g_net_mtx); }
static void data_lock()   { if (g_data_mtx) xSemaphoreTakeRecursive(g_data_mtx, portMAX_DELAY); }
static void data_unlock() { if (g_data_mtx) xSemaphoreGiveRecursive(g_data_mtx); }

// v3.0: 进度上传已合入 g_net_hi_q (NetActor 高优指令队列)
static QueueHandle_t g_prefetch_q = nullptr;  // PrefetchJob，预取下一章（带 bookId 校验防脏配对）
static QueueHandle_t g_coverpf_q = nullptr;   // int（书架页号），预取相邻页封面
static volatile unsigned long g_shelf_cover_new = 0; // 当前页有新封面缓存成功的时刻（后台置位，主循环防抖重绘）
static QueueHandle_t g_imgpre_q = nullptr;    // int（章下标），补下当前章插图

// ---------- v2.16 Wi-Fi 临界资源引用计数锁（彻底杜绝多线程并发抢占 Wi-Fi 导致断流/锁死！） ----------
// 锁序铁律：永远先申请 WifiLease（内部短持 g_wifi_mtx 后立即释放），再按需持 g_net_mtx；绝不反向嵌套，数学上杜绝死锁！
static SemaphoreHandle_t g_wifi_mtx = nullptr;
static int               g_wifi_users = 0;
static bool              g_offline_mode = false;

static bool wifi_acquire(unsigned long timeout_ms = 3500) {
    if (!g_wifi_mtx) return false;
    xSemaphoreTake(g_wifi_mtx, portMAX_DELAY);
    if (WiFi.status() == WL_CONNECTED) {
        g_wifi_users++;
        xSemaphoreGive(g_wifi_mtx);
        return true;
    }
    if (WR.wifi_list.empty() && WR.wifi_ssid.isEmpty()) {
        xSemaphoreGive(g_wifi_mtx);
        return false;
    }
    Serial.printf("[WiFi资源] 线程申请联网 (当前占用=%d)...\n", g_wifi_users);
    bool ok = WR.connectWiFiMulti(timeout_ms);
    if (ok) {
        g_offline_mode = false;
        g_wifi_users++;
    } else {
        if (g_wifi_users == 0) WiFi.disconnect(true, false);
        g_offline_mode = true;
    }
    xSemaphoreGive(g_wifi_mtx);
    return ok;
}

static void wifi_release(bool allow_disconnect = true) {
    if (!g_wifi_mtx) return;
    xSemaphoreTake(g_wifi_mtx, portMAX_DELAY);
    if (g_wifi_users > 0) g_wifi_users--;
    if (allow_disconnect && g_wifi_users == 0 && g_screen == SCR_READING && WiFi.status() == WL_CONNECTED) {
        Serial.println("[WiFi资源] 引用归零，安全关闭 Wi-Fi 射频省电");
        WiFi.disconnect(true, false);
    }
    xSemaphoreGive(g_wifi_mtx);
}

struct WifiLease {
    bool held = false;
    bool acquire(unsigned long tmo = 3500) {
        if (held) return true;
        held = wifi_acquire(tmo);
        return held;
    }
    void release(bool allow_disc = true) {
        if (held) { held = false; wifi_release(allow_disc); }
    }
    ~WifiLease() { release(true); }
};

struct PrefetchJob { char bookId[32]; int next1; };

// ---------- v2.17 独立核心(Core 0) 全书架无脑后台静默缓存引擎 ----------
// 优先级 1：当前正在看的书（从当前章往后一路缓存到全书末尾，再补前面已看章节）
// 优先级 2：书架上其余所有书（自动拉目录 + 全本静默缓存，打 done.flag 永不重复下）
// 安全护航：Core 0 独立并行不卡阅读、WifiLease 互斥防抢占、失败每 30s 重试、电量<20%未充电暂停护航
static volatile uint32_t g_pf5_seq = 0;
static volatile int      g_pf5_ch_idx = -1;
static volatile bool     g_pf5_paused = false;
static char              g_pf5_book[48] = {0};

static volatile bool g_pf5_active_running = false; // v3.14: 正在缓存同一本书时切章绝不打断重扫目录！

static void trigger_prefetch_next5(const String& bookId, int ch_idx) {
    if (!bookId.length() || ch_idx < 0) return;
    bool same_book = (strcmp(g_pf5_book, bookId.c_str()) == 0);
    strlcpy(g_pf5_book, bookId.c_str(), sizeof(g_pf5_book));
    g_pf5_ch_idx = ch_idx;
    if (!same_book || !g_pf5_active_running) {
        g_pf5_seq++;
    }
}

static volatile bool g_bg_sync_running = false;
static volatile bool g_boot_done = false;          // v2.25: 必须等 setup() 彻底完成后，Core 0 后台线程才允许启动！
static volatile bool g_boot_shelf_synced = false;  // v2.25: 开机已在线拉过书架时置 true，避免重复拉
static SemaphoreHandle_t g_stat_mtx = nullptr;     // v2.25: 保护 g_cache_stats 与 g_pending_shelf（杜绝双核竞争卡死）
static std::vector<BookEntry> g_pending_shelf;
static volatile bool g_pending_shelf_ready = false;
static volatile bool g_shelf_stat_updated = false; // v2.27: 后台算完精确已下章数后自动刷新一次书架显示

static bool book_download_done(const String& bookId, int total);
static void book_download_done_mark(const String& bookId, int total);
static bool toc_cache_load(const String& bookId, std::vector<ChapterEntry>& out, String& format);
static void toc_cache_save(const String& bookId, const std::vector<ChapterEntry>& chs, const String& format);
struct BookCacheStat { int cached = 0; int total = 0; bool done = false; bool bgdl = false; bool scanned = false; bool full_scanned = false; };
static std::map<String, BookCacheStat> g_cache_stats;
static BookCacheStat book_get_cache_stat(const String& bookId, bool force_rescan = false, bool allow_dir_scan = false);
static void book_bgdl_enable(const String& bookId);
static void shelf_cache_save();
static bool g_popup_menu_open = false;
static void show_shelf(bool fast = false);

static void book_save_count_file(const String& bookId, int cnt, int total = 0);
static void apply_bg_shelf_if_ready(bool redraw = true) {
    if (g_pending_shelf_ready && g_stat_mtx) {
        std::vector<BookEntry> fresh;
        if (xSemaphoreTake(g_stat_mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
            if (g_pending_shelf_ready) {
                fresh.swap(g_pending_shelf);
                g_pending_shelf_ready = false;
            }
            xSemaphoreGive(g_stat_mtx);
        }
        if (!fresh.empty()) {
            data_lock();
            g_shelf.swap(fresh);
            sort_shelf_recent();
            data_unlock();
            shelf_cache_save();
            Serial.printf("[后台书架] 主线程已安全合入 %d 本书\n", (int)g_shelf.size());
            if (redraw && g_screen == SCR_SHELF && !g_popup_menu_open) {
                g_shelf_stat_updated = false;
                show_shelf(true);
                return;
            }
        }
    }
    if (redraw && g_shelf_stat_updated) {
        static unsigned long last_sr = 0;
        if (g_screen != SCR_SHELF) {
            g_shelf_stat_updated = false;
        } else if (!g_popup_menu_open && (last_sr == 0 || millis() - last_sr > 2000)) {
            g_shelf_stat_updated = false;
            last_sr = millis();
            show_shelf(true);
        }
    }
}

// ---------- v3.0 单所有权 Core 0 网络大管家 (NetActor) + 高/低双优指令队列 ----------
// 架构铁律：开机后 Core 0 仅运行唯一网络线程 net_actor_worker，独占 WR(TLS/HTTP) 与后台联网；
// 高优队列(g_net_hi_q: 手动刷书架 / 云端进度同步 / 进度上报)永远优先插队，每下完 1 章即检查让路！
enum NetHiType : uint8_t { NET_HI_PULL_SYNC = 1, NET_HI_REFRESH_SHELF = 2, NET_HI_PUSH_PROGRESS = 3 };
struct NetHiCmd {
    NetHiType type;
    char bookId[48];
    char uid[32];
    int cidx;
    int pct;
    int offset;        // v3.12: 精准段内字符偏移（个人导入 TXT 双向精准定位必备！）
    char summary[160]; // v3.12: 当前页首句摘要（供微信读书精准匹配到页）
};
static QueueHandle_t g_net_hi_q = nullptr;
static SemaphoreHandle_t g_shelf_refresh_sem = nullptr;
static volatile bool g_shelf_refresh_ok = false;
static String g_shelf_refresh_err;

// 云端同步状态（由 Core 0 NetActor 产出，Core 1 loop() 消费并绘制底部进度条）
static volatile bool g_bg_sync_ready = false;
static volatile int  g_bg_sync_pct = 0; // 0=空闲, 25=连WiFi, 65=查进度, 100=完成
static int           g_bg_sync_drawn_pct = 0;
static String g_bg_sync_book;
static weread_api::CloudProgress g_bg_sync_cp;

static bool net_actor_drain_hi(WifiLease& lease) {
    if (!g_net_hi_q) return false;
    bool did_any = false;
    NetHiCmd cmd;
    while (xQueueReceive(g_net_hi_q, &cmd, 0) == pdTRUE) {
        did_any = true;
        if (cmd.type == NET_HI_PULL_SYNC) {
            String bid(cmd.bookId);
            if (!bid.length()) continue;
            g_bg_sync_running = true;
            if (g_stat_mtx && xSemaphoreTake(g_stat_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
                g_bg_sync_ready = false;
                xSemaphoreGive(g_stat_mtx);
            } else {
                g_bg_sync_ready = false;
            }
            g_bg_sync_pct = 25;
            bool ok = false;
            bool wifi_ok = false;
            weread_api::CloudProgress cp;
            if (lease.acquire(3500)) {
                wifi_ok = true;
                g_bg_sync_pct = 65;
                if (WR.hasValidCookie()) {
                    net_lock();
                    String err;
                    ok = weread_api::getBookProgress(bid, cp, err);
                    if (!ok) Serial.println("[NetActor] 拉取进度失败: " + err);
                    net_unlock();
                }
            }
            if (ok) {
                if (g_stat_mtx && xSemaphoreTake(g_stat_mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
                    g_bg_sync_book = bid;
                    g_bg_sync_cp = cp;
                    g_bg_sync_ready = true;
                    xSemaphoreGive(g_stat_mtx);
                }
                g_bg_sync_pct = 100;
            } else {
                g_bg_sync_pct = 0;
            }
            // v3.18: NTP 校时移到提交同步结果与 100% 之后执行，避免 NTP 超时卡住进度条在 65% 停顿 2~3 秒！
            if (wifi_ok) v2_rtc_sync_from_ntp();
            g_bg_sync_running = false;
        } else if (cmd.type == NET_HI_REFRESH_SHELF) {
            bool ok = false;
            String err;
            if (lease.acquire(4500)) {
                std::vector<BookEntry> fresh;
                net_lock();
                // v3.2: 正常刷新直接拉书架（省掉 3 秒多余 tryRenew TLS 握手），仅遇到 -2012 过期才续期重试！
                ok = weread_api::getBookshelf(fresh, err) && !fresh.empty();
                if (!ok && err.indexOf("-2012") >= 0 && WR.hasValidCookie() && WR.tryRenew()) {
                    err = "";
                    fresh.clear();
                    ok = weread_api::getBookshelf(fresh, err) && !fresh.empty();
                }
                net_unlock();
                if (ok) {
                    if (g_stat_mtx && xSemaphoreTake(g_stat_mtx, pdMS_TO_TICKS(500)) == pdTRUE) {
                        g_pending_shelf = fresh;
                        g_pending_shelf_ready = true;
                        xSemaphoreGive(g_stat_mtx);
                    }
                    g_boot_shelf_synced = true;
                    g_offline_mode = false;
                    Serial.printf("[NetActor] 手动刷新书架成功，共 %d 本\n", (int)fresh.size());
                } else {
                    Serial.println("[NetActor] 手动刷新书架失败: " + err);
                }
            } else {
                err = "WiFi 未连接";
            }
            g_shelf_refresh_ok = ok;
            g_shelf_refresh_err = err;
            if (g_shelf_refresh_sem) xSemaphoreGive(g_shelf_refresh_sem);
        } else if (cmd.type == NET_HI_PUSH_PROGRESS) {
            // 合并队列中连续的进度推送，始终只发最新一条，不再静默丢弃！
            NetHiCmd next_cmd;
            while (xQueuePeek(g_net_hi_q, &next_cmd, 0) == pdTRUE && next_cmd.type == NET_HI_PUSH_PROGRESS) {
                xQueueReceive(g_net_hi_q, &cmd, 0);
            }
            if (lease.acquire(3500)) {
                if ((long)time(nullptr) < 1700000000L) v2_rtc_sync_from_ntp();
                net_lock();
                String err;
                if (weread_api::uploadProgress(cmd.bookId, cmd.uid, cmd.cidx, cmd.pct, err, cmd.offset, String(cmd.summary)))
                    Serial.printf("[NetActor] 精准进度已上传 uid=%s ch=%d off=%d (%d%%)\n", cmd.uid, cmd.cidx, cmd.offset, cmd.pct);
                else
                    Serial.println("[NetActor] 进度上传失败: " + err);
                net_unlock();
            }
        }
    }
    return did_any;
}

static void net_actor_run_low_queues(WifiLease& lease) {
    // 1. 下一章预取（优先于封面和整书）
    PrefetchJob pf;
    if (g_prefetch_q && xQueueReceive(g_prefetch_q, &pf, 0) == pdTRUE) {
        BookEntry b;
        ChapterEntry ch;
        bool valid = false;
        data_lock();
        if (g_cur_book.bookId.length() && g_cur_book.bookId == pf.bookId &&
            pf.next1 >= 1 && pf.next1 <= (int)g_chapters.size()) {
            b = g_cur_book;
            ch = g_chapters[pf.next1 - 1];
            valid = true;
        }
        data_unlock();
        if (valid && !blocks_cache_exists(b.bookId, ch.chapterUid) && lease.acquire(3500)) {
            net_lock();
            std::vector<ContentBlock> blocks;
            String err;
            if (!weread_api::getChapterBlocks(b.bookId, ch, blocks, err)) {
                delay(1500);
                weread_api::getChapterBlocks(b.bookId, ch, blocks, err);
            }
            if (!blocks.empty()) {
                blocks_cache_save(b.bookId, ch.chapterUid, blocks);
                if (!book_img_off(b.bookId))
                    for (auto& blk : blocks) if (blk.is_image) resolve_img(blk.text);
            }
            net_unlock();
        }
        return;
    }
    // 2. 书架封面预取（每张封面之间检查高优队列，随时让路！）
    int cp_page;
    if (g_coverpf_q && xQueueReceive(g_coverpf_q, &cp_page, 0) == pdTRUE) {
        const int MAXJ = 3 * SHELF_PER_PAGE;
        String jobs[3 * SHELF_PER_PAGE]; int job_page[3 * SHELF_PER_PAGE]; int nj = 0;
        data_lock();
        for (int pg = cp_page - 1; pg <= cp_page + 1; pg++) {
            int start = pg * SHELF_PER_PAGE;
            if (pg < 0 || start >= (int)g_shelf.size()) continue;
            int end = min(start + SHELF_PER_PAGE, (int)g_shelf.size());
            for (int i = start; i < end; i++) {
                if (!g_shelf[i].cover.length()) continue;
                jobs[nj] = g_shelf[i].cover; job_page[nj] = pg; nj++;
                if (nj >= MAXJ) break;
            }
        }
        data_unlock();
        // 锁外过滤已缓存封面，确保 data_lock() 绝不触碰 SD/IO
        int filt = 0;
        for (int j = 0; j < nj; j++) {
            if (img_render::cached(jobs[j]).length()) continue;
            if (filt != j) { jobs[filt] = jobs[j]; job_page[filt] = job_page[j]; }
            filt++;
        }
        nj = filt;
        bool new_for_current = false;
        if (nj > 0 && lease.acquire(3500)) {
            for (int j = 0; j < nj; j++) {
                if (uxQueueMessagesWaiting(g_net_hi_q) > 0) { net_actor_drain_hi(lease); break; }
                String cp = resolve_img(jobs[j]);
                if (cp.length()) {
                    img_render::ensure_thumb(cp);
                    if (job_page[j] == g_shelf_page && g_screen == SCR_SHELF) new_for_current = true;
                }
                vTaskDelay(pdMS_TO_TICKS(200));
            }
        }
        if (new_for_current) g_shelf_cover_new = millis();
        return;
    }
    // 3. 当前章插图补下
    int imgpre_ch;
    if (g_imgpre_q && xQueueReceive(g_imgpre_q, &imgpre_ch, 0) == pdTRUE) {
        if (lease.acquire(3500)) {
            net_lock();
            if (g_cur_book.bookId.length() && imgpre_ch == g_ch_idx) {
                for (auto& blk : g_blocks) {
                    if (!blk.is_image || img_render::cached(blk.text).length()) continue;
                    resolve_img(blk.text);
                }
            }
            net_unlock();
        }
    }
}

static void net_actor_worker(void*) {
    uint32_t last_seq = 0;
    bool need_retry = false;
    unsigned long next_retry_ms = 0;
    int wifi_fail_streak = 0; // v2.22: 户外无网退避计数（连续 3 次连不上 Wi-Fi 自动拉长至 10 分钟省电）

    for (;;) {
        if (!g_boot_done) {
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
        {
            WifiLease lease;
            // 最高优先级：永远第一时间清空高优队列（手动刷新书架 / 同步进度 / 进度上报）
            if (g_net_hi_q && uxQueueMessagesWaiting(g_net_hi_q) > 0) {
                net_actor_drain_hi(lease);
                continue;
            }
            // 次优先级：下一章预取 / 封面 / 插图
            if ((g_prefetch_q && uxQueueMessagesWaiting(g_prefetch_q) > 0) ||
                (g_coverpf_q && uxQueueMessagesWaiting(g_coverpf_q) > 0) ||
                (g_imgpre_q && uxQueueMessagesWaiting(g_imgpre_q) > 0)) {
                net_actor_run_low_queues(lease);
                continue;
            }
        }

        if (g_pf5_paused || (g_screen != SCR_READING && g_screen != SCR_SHELF)) {
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
        uint32_t cur_seq = g_pf5_seq;
        bool due = (!g_boot_shelf_synced) || (cur_seq != last_seq) || (need_retry && (long)(millis() - next_retry_ms) >= 0);
        if (!due) {
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
        // v3.1: 不论是否连网/电量如何，先把书架上缺 count.txt 的书做一次 0.3s 纯本地统计并刷新书架显示！
        {
            std::vector<String> ids;
            data_lock();
            for (size_t i = 0; i < g_shelf.size(); i++) {
                if (g_shelf[i].bookId.length()) ids.push_back(String(g_shelf[i].bookId.c_str()));
            }
            data_unlock();
            bool any_newly_scanned = false;
            for (size_t i = 0; i < ids.size(); i++) {
                bool need_sc = true;
                if (g_stat_mtx && xSemaphoreTake(g_stat_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
                    auto it = g_cache_stats.find(ids[i]);
                    if (it != g_cache_stats.end() && (it->second.full_scanned || it->second.done)) need_sc = false;
                    xSemaphoreGive(g_stat_mtx);
                }
                if (need_sc) {
                    book_get_cache_stat(ids[i], false, true);
                    g_shelf_stat_updated = true; // v3.2: 每扫完一本立刻触发书架显示，不等后面所有书
                }
            }
        }
        // v3.0 低电量保护：只读 Core 1 采样的原子缓存变量，绝不跨核碰 I2C 总线！
        int batt = g_cached_batt;
        bool charging = g_cached_charging;
        if (!charging && batt >= 0 && batt < 20) {
            need_retry = true;
            next_retry_ms = millis() + 30000UL;
            continue;
        }

        last_seq = cur_seq;
        WifiLease lease;

        // v2.25 第 0 步：上电秒开后后台静默刷新一次书架清单（仅同步“有哪些书”，通过 g_pending_shelf 安全交给主线程）
        if (!g_boot_shelf_synced && WR.hasValidCookie()) {
            if (lease.acquire(3500)) {
                wifi_fail_streak = 0;
                String serr;
                std::vector<BookEntry> fresh;
                net_lock();
                bool sok = weread_api::getBookshelf(fresh, serr) && !fresh.empty();
                net_unlock();
                if (sok) {
                    if (g_stat_mtx && xSemaphoreTake(g_stat_mtx, pdMS_TO_TICKS(500)) == pdTRUE) {
                        g_pending_shelf = fresh;
                        g_pending_shelf_ready = true;
                        xSemaphoreGive(g_stat_mtx);
                    }
                    g_boot_shelf_synced = true;
                    Serial.printf("[后台书架] 上电静默刷新成功，共 %d 本书\n", (int)fresh.size());
                } else {
                    Serial.println("[后台书架] 上电刷新失败: " + serr);
                }
            } else {
                wifi_fail_streak++;
                unsigned long wait_ms = (wifi_fail_streak >= 3) ? (10UL * 60 * 1000) : 30000UL;
                need_retry = true;
                next_retry_ms = millis() + wait_ms;
                continue;
            }
        }

        String active_bid(g_pf5_book);
        int base_ch = g_pf5_ch_idx;

        // 1. 收集待缓存书单（先极短锁快照书 ID，SD 目录扫描完全放在锁外执行，绝不卡主线程和网络锁！）
        struct BookPlan { String bookId; String title; int start_ch; bool is_active; };
        std::vector<BookPlan> candidates;
        data_lock();
        if (active_bid.length() && g_cur_book.bookId == active_bid) {
            candidates.push_back(BookPlan{ active_bid, String(g_cur_book.title.c_str()), max(0, base_ch), true });
        }
        for (size_t i = 0; i < g_shelf.size(); i++) {
            String sbid(g_shelf[i].bookId.c_str());
            if (!sbid.length() || sbid == active_bid) continue;
            candidates.push_back(BookPlan{ sbid, String(g_shelf[i].title.c_str()), 0, false });
        }
        data_unlock();

        std::vector<BookPlan> plans;
        for (size_t i = 0; i < candidates.size(); i++) {
            if (g_pf5_paused || (g_screen != SCR_READING && g_screen != SCR_SHELF)) break;
            if (candidates[i].is_active) {
                plans.push_back(candidates[i]);
            } else {
                BookCacheStat st = book_get_cache_stat(candidates[i].bookId, false, true);
                if (!st.done && (st.cached > 0 || st.bgdl)) {
                    plans.push_back(candidates[i]);
                }
            }
        }

        if (plans.empty()) { need_retry = false; continue; }

        bool any_missing_at_all = false;
        bool any_fail = false;

        for (size_t pi = 0; pi < plans.size(); pi++) {
            if (g_pf5_paused || g_pf5_seq != cur_seq || (g_screen != SCR_READING && g_screen != SCR_SHELF)) break;
            const BookPlan& bp = plans[pi];

            // 获取本书目录（全部用局部 vector，绝不污染主线程的 g_chapters！）
            std::vector<ChapterEntry> chs;
            String fmt;
            if (bp.is_active) {
                data_lock();
                if (g_cur_book.bookId == bp.bookId) chs = g_chapters;
                data_unlock();
            } else {
                if (!toc_cache_load(bp.bookId, chs, fmt)) {
                    if (!lease.acquire(3500)) { any_fail = true; break; }
                    String err;
                    net_lock();
                    bool tok = weread_api::getChapterInfos(bp.bookId, chs, fmt, err);
                    net_unlock();
                    if (tok && !chs.empty()) {
                        toc_cache_save(bp.bookId, chs, fmt);
                    } else {
                        Serial.printf("[全书架同步] 拉目录失败 《%s》: %s\n", bp.title.c_str(), err.c_str());
                        any_fail = true;
                        break;
                    }
                }
            }
            if (chs.empty()) continue;
            if (book_download_done(bp.bookId, (int)chs.size())) continue; // 已整本缓存完，跳过

            int total = (int)chs.size();
            int start_idx = constrain(bp.start_ch, 0, total - 1);

            // v3.10: 用紧凑 64-bit FNV-1a 哈希有序数组代替 unordered_set<string>（省 50KB 内部 DMA SRAM，彻底消灭 esp-aes 内存不足！）
            std::vector<uint64_t> cached_hashes;
            cached_hashes.reserve(min(total + 32, 2048));
            {
                String dir_path = String(SD_CACHE_DIR) + "/" + bp.bookId;
                sd_lock();
                File d = SD.open(dir_path.c_str());
                if (d) {
                    File e;
                    int sc = 0;
                    while ((e = d.openNextFile())) {
                        if (!e.isDirectory()) {
                            const char* nm = e.name();
                            if (nm) {
                                const char* slash = strrchr(nm, '/');
                                const char* base = slash ? (slash + 1) : nm;
                                size_t blen = strlen(base);
                                if (blen > 4 && strcmp(base + blen - 4, ".blk") == 0) {
                                    cached_hashes.push_back(fnv1a_64(base, blen));
                                }
                            }
                        }
                        e.close();
                        if ((++sc & 15) == 0) {
                            sd_unlock();
                            vTaskDelay(1); // v3.16: 分片放锁让 Core 1 翻页读字库随时零等待插队！
                            sd_lock();
                        }
                    }
                    d.close();
                }
                sd_unlock();
            }
            std::sort(cached_hashes.begin(), cached_hashes.end());
            cached_hashes.erase(std::unique(cached_hashes.begin(), cached_hashes.end()), cached_hashes.end());
            int exact_cached = (int)cached_hashes.size();
            if (g_stat_mtx && xSemaphoreTake(g_stat_mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
                BookCacheStat& st = g_cache_stats[bp.bookId];
                st.cached = exact_cached;
                st.total = total;
                st.scanned = true;
                st.full_scanned = true;
                xSemaphoreGive(g_stat_mtx);
            }
            book_save_count_file(bp.bookId, exact_cached, total);
            g_shelf_stat_updated = true;

            g_pf5_active_running = bp.is_active;
            int done_cnt = 0;
            bool book_failed = false;

            for (int step = 0; step < total; step++) {
                if (g_net_hi_q && uxQueueMessagesWaiting(g_net_hi_q) > 0) {
                    net_actor_drain_hi(lease); // v3.0: 每章间优先响应高优指令（刷新/同步/上报）！
                }
                if (g_pf5_paused || g_pf5_seq != cur_seq || (g_screen != SCR_READING && g_screen != SCR_SHELF)) {
                    book_failed = true;
                    break;
                }
                int ci = (start_idx + step) % total;
                char fn_buf[64];
                int fn_len = snprintf(fn_buf, sizeof(fn_buf), "ch_%s.blk", chs[ci].chapterUid.c_str());
                uint64_t fh = fnv1a_64(fn_buf, (size_t)fn_len);
                if (std::binary_search(cached_hashes.begin(), cached_hashes.end(), fh)) {
                    done_cnt++;
                    if ((step & 63) == 63) vTaskDelay(1); // O(log N) 内存命中，零堆分配
                    continue;
                }
                any_missing_at_all = true;
                if (!lease.acquire(3500)) {
                    wifi_fail_streak++;
                    unsigned long wait_ms = (wifi_fail_streak >= 3) ? (10UL * 60 * 1000) : 30000UL;
                    Serial.printf("[全书架同步] 暂无法联网(连续第%d次)，%lu 秒后后台重试\n",
                                  wifi_fail_streak, wait_ms / 1000UL);
                    any_fail = true;
                    book_failed = true;
                    next_retry_ms = millis() + wait_ms;
                    break;
                }
                wifi_fail_streak = 0; // 连网成功立即清零退避计数
                std::vector<ContentBlock> blocks;
                String err;
                net_lock();
                bool ok = weread_api::getChapterBlocks(bp.bookId, chs[ci], blocks, err);
                net_unlock();
                if (ok) {
                    if (blocks.empty()) {
                        // 空章节落盘占位，避免单个空章卡死整本后台下载进度
                        ContentBlock ph; ph.is_image = false; ph.style = 0; ph.text = "（本章无正文内容）";
                        blocks.push_back(ph);
                    }
                    blocks_cache_save(bp.bookId, chs[ci].chapterUid, blocks);
                    auto ins_it = std::lower_bound(cached_hashes.begin(), cached_hashes.end(), fh);
                    if (ins_it == cached_hashes.end() || *ins_it != fh) cached_hashes.insert(ins_it, fh);
                    done_cnt++;
                    int cur_cached = (int)cached_hashes.size();
                    if (g_stat_mtx && xSemaphoreTake(g_stat_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
                        BookCacheStat& st = g_cache_stats[bp.bookId];
                        st.cached = cur_cached;
                        st.total = total;
                        st.full_scanned = true;
                        xSemaphoreGive(g_stat_mtx);
                    }
                    if (done_cnt % 5 == 0 || cur_cached >= total) {
                        book_save_count_file(bp.bookId, cur_cached, total);
                        g_shelf_stat_updated = true;
                        Serial.printf("[全书架同步] 《%s》后台缓存进度 %d/%d\n",
                                      bp.title.c_str(), cur_cached, total);
                    }
                } else {
                    Serial.printf("[全书架同步] 《%s》第%d章失败: %s，30 秒后重试\n",
                                  bp.title.c_str(), ci + 1, err.c_str());
                    any_fail = true;
                    book_failed = true;
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(60));
                int bnow = g_cached_batt;
                bool chg = g_cached_charging;
                if (!chg && bnow >= 0 && bnow < 20) {
                    Serial.println("[全书架同步] 电量低于 20%，暂停后台整书缓存");
                    any_fail = true;
                    book_failed = true;
                    break;
                }
            }

            g_pf5_active_running = false;
            if (!book_failed && done_cnt == total) {
                book_download_done_mark(bp.bookId, total);
                Serial.printf("[全书架同步] 《%s》全本 %d 章已全部静默缓存完毕！\n", bp.title.c_str(), total);
            }
            if (any_fail) break;
        }

        if (any_fail) {
            need_retry = true;
            if (wifi_fail_streak < 3) next_retry_ms = millis() + 30000UL;
        } else {
            need_retry = false;
            wifi_fail_streak = 0;
            if (any_missing_at_all) {
                Serial.println("[全书架同步] 已加入队列的书籍全部缓存完毕，自动关 Wi-Fi 省电！");
            }
        }
    }
}

// v3.0: net_worker 已合并入唯一 Core 0 网络大管家 net_actor_worker

static int calc_current_chapter_offset();
static String get_current_page_summary();
static void get_cloud_chapter_and_offset(int ch_idx, int local_off, String& out_uid, int& out_cidx, int& out_off);

// 上传当前进度（非阻塞：直接推入 NetActor 高优指令队列，携带精准 offset + summary；force 跳过节流粗筛）
static void maybe_upload_progress(bool force) {
    if (!g_cur_book.bookId.length() || g_ch_idx >= (int)g_chapters.size() || g_pages.empty()) return;
    if (!force) {
        static unsigned long last_enqueue = 0;
        if (millis() - last_enqueue < 30000) return; // 主侧节流粗筛
        last_enqueue = millis();
    }
    if (!g_net_hi_q) return;
    NetHiCmd cmd{};
    cmd.type = NET_HI_PUSH_PROGRESS;
    BookEntry& b = g_cur_book;
    String cloud_uid;
    int cloud_cidx = 0, cloud_off = 0;
    get_cloud_chapter_and_offset(g_ch_idx, calc_current_chapter_offset(), cloud_uid, cloud_cidx, cloud_off);
    strlcpy(cmd.bookId, b.bookId.c_str(), sizeof(cmd.bookId));
    strlcpy(cmd.uid, cloud_uid.c_str(), sizeof(cmd.uid));
    cmd.cidx = cloud_cidx;
    // v3.2: 修复原先误用本章节页码百分比(如29/35=83%)覆盖整书进度并上传云端的 Bug，统一改为整书进度！
    cmd.pct = g_chapters.empty() ? 0 : (int)((long)(g_ch_idx + 1) * 100 / (long)g_chapters.size());
    cmd.offset = cloud_off;
    String sm = get_current_page_summary();
    strlcpy(cmd.summary, sm.c_str(), sizeof(cmd.summary));
    xQueueSend(g_net_hi_q, &cmd, 0);
    // 本地书架进度同步更新（显示用）
    b.progress = cmd.pct; b.progressChapterUid = cloud_uid;
    b.readUpdateTime = (uint32_t)time(nullptr);
    for (size_t i = 0; i < g_shelf.size(); i++) {
        if (g_shelf[i].bookId == b.bookId) {
            g_shelf[i].progress = b.progress;
            g_shelf[i].progressChapterUid = b.progressChapterUid;
            break;
        }
    }
}

// ---------- 缓存目录（按书分目录：/weread/cache/<bookId>/，互不错串，可整本清除） ----------
static String book_cache_dir(const String& bookId) {
    String d = String(SD_CACHE_DIR) + "/" + bookId;
    SD.mkdir(SD_WEREAD_DIR);
    SD.mkdir(SD_CACHE_DIR);
    SD.mkdir(d.c_str());
    return d;
}

// 章节块缓存：<bookId>/ch_<uid>.blk
// 格式：首行 "B1"，之后每块："I <url>\n" 或 "T <字节数>\n<原始字节>"
static String blocks_cache_path(const String& bookId, const String& chapterUid) {
    return book_cache_dir(bookId) + "/ch_" + chapterUid + ".blk";
}

static bool blocks_cache_load(const String& bookId, const String& chapterUid, std::vector<ContentBlock>& out) {
    if (!storage_sd_ok()) return false;
    sd_lock();
    File f = SD.open(blocks_cache_path(bookId, chapterUid), "r");
    if (!f) { sd_unlock(); return false; }
    size_t sz = f.size();
    if (sz < 3 || sz > 2 * 1024 * 1024) { f.close(); sd_unlock(); return false; }
    // v3.16: 必须用 heap_caps_malloc(MALLOC_CAP_SPIRAM) 真正落入 PSRAM（本构建 ps_malloc 恒返回 NULL）
    char* buf = (char*)heap_caps_malloc(sz + 1, MALLOC_CAP_SPIRAM);
    if (!buf) buf = (char*)malloc(sz + 1);
    if (!buf) { f.close(); sd_unlock(); return false; }
    size_t rn = f.read((uint8_t*)buf, sz);
    f.close();
    sd_unlock();
    buf[rn] = '\0';

    size_t pos = 0;
    auto read_line = [&](String& dst) -> bool {
        if (pos >= rn) return false;
        size_t start = pos;
        while (pos < rn && buf[pos] != '\n') pos++;
        size_t end = pos;
        if (pos < rn && buf[pos] == '\n') pos++;
        while (end > start && (buf[end - 1] == '\r' || buf[end - 1] == ' ' || buf[end - 1] == '\t')) end--;
        dst = "";
        if (end > start) dst.concat(buf + start, (unsigned int)(end - start));
        return true;
    };

    String magic;
    if (!read_line(magic) || magic != "B7") { free(buf); return false; }
    out.clear();
    String head;
    while (read_line(head)) {
        if (head.startsWith("I ")) {
            ContentBlock b; b.is_image = true; b.text = head.substring(2); b.text.trim();
            out.push_back(b);
        } else if (head.startsWith("T ")) {
            int sp = head.indexOf(' ', 2);
            int style = 0, len = 0;
            if (sp > 0) { style = head.substring(2, sp).toInt(); len = head.substring(sp + 1).toInt(); }
            if (len <= 0 || len > 200000 || pos + (size_t)len > rn) break;
            ContentBlock b; b.is_image = false; b.style = (uint8_t)style;
            b.text.reserve(len);
            b.text.concat(buf + pos, (unsigned int)len);
            pos += (size_t)len;
            out.push_back(b);
            while (pos < rn && (buf[pos] == '\r' || buf[pos] == '\n')) pos++;
        }
    }
    free(buf);
    return !out.empty();
}

static bool blocks_cache_exists(const String& bookId, const String& chapterUid) {
    if (!storage_sd_ok()) return false;
    sd_lock();
    bool ex = SD.exists(blocks_cache_path(bookId, chapterUid));
    sd_unlock();
    return ex;
}

// 整本下载完成标记：<bookId>/done.flag 存章节总数；与当前目录数一致才算"已下载"
// （目录变多（出新章）则失效，按钮恢复可点，可补下载新章）
// v0.3.0：书架列表缓存（离线模式用，在线拉书架成功后保存）
static void shelf_cache_save() {
    if (!storage_sd_ok() || g_shelf.empty()) return;
    JsonDocument doc;
    JsonArray arr = doc.to<JsonArray>();
    for (auto& b : g_shelf) {
        JsonObject o = arr.add<JsonObject>();
        o["id"] = b.bookId; o["t"] = b.title; o["a"] = b.author;
        o["c"] = b.cover; o["f"] = b.format; o["p"] = b.progress;
    }
    sd_atomic_write_json("/weread/shelf_cache.json", doc);
    Serial.printf("[缓存] 书架列表已保存（%d 本）\n", g_shelf.size());
}

// v0.3.0：离线模式书架——先读书架缓存（完整元数据），没有再扫 SD 缓存目录（兜底）
static void shelf_load_offline() {
    g_shelf.clear();
    if (!storage_sd_ok()) { Serial.println("[离线] SD 不可用"); return; }
    // 先读书架缓存（在线时保存的完整元数据）
    File cf = SD.open("/weread/shelf_cache.json", "r");
    if (cf) {
        JsonDocument doc;
        if (deserializeJson(doc, cf) == DeserializationError::Ok) {
            for (JsonObject o : doc.as<JsonArray>()) {
                BookEntry b;
                b.bookId = o["id"] | "";
                b.title = o["t"] | "未知书名";
                b.author = o["a"] | "";
                b.cover = o["c"] | "";
                b.format = o["f"] | "epub";
                b.progress = o["p"] | 0;
                g_shelf.push_back(b);
            }
            cf.close();
            Serial.printf("[离线] 书架缓存加载 %d 本\n", g_shelf.size());
            return;
        }
        cf.close();
    }
    // 书架缓存没有/坏了：扫 SD 缓存目录兜底（只有已下载的书，元数据可能不全）
    Serial.println("[离线] 无书架缓存，扫描已下载目录");
    JsonDocument prog_doc;
    File pf = SD.open("/weread/progress.json", "r");
    if (pf) { deserializeJson(prog_doc, pf); pf.close(); }
    File root = SD.open("/weread/cache");
    if (!root) { Serial.println("[离线] 无缓存目录"); return; }
    File dir = root.openNextFile();
    while (dir) {
        if (dir.isDirectory()) {
            String bookId = String(dir.name()).substring(String("/weread/cache/").length());
            String detail_path = String(dir.path()) + "/detail.json";
            if (SD.exists(detail_path.c_str())) {
                File f = SD.open(detail_path, "r");
                if (f) {
                    JsonDocument doc;
                    if (deserializeJson(doc, f) == DeserializationError::Ok) {
                        BookEntry b;
                        b.bookId = bookId.c_str();
                        b.title = doc["title"] | "";
                        b.author = doc["author"] | "";
                        b.cover = doc["cover"] | "";
                        if (!b.title.length() && prog_doc[bookId].is<JsonObject>()) {
                            b.title = prog_doc[bookId]["t"] | "";
                        }
                        if (!b.title.length()) b.title = "未知书名";
                        String toc_path = String(dir.path()) + "/toc.json";
                        if (SD.exists(toc_path.c_str())) {
                            File tf = SD.open(toc_path, "r");
                            if (tf) {
                                JsonDocument tdoc;
                                if (deserializeJson(tdoc, tf) == DeserializationError::Ok) {
                                    b.format = tdoc["f"] | "epub";
                                }
                                tf.close();
                            }
                        }
                        if (!b.format.length()) b.format = "epub";
                        b.progress = 0;
                        g_shelf.push_back(b);
                    }
                    f.close();
                }
            }
        }
        dir.close();
        dir = root.openNextFile();
    }
    root.close();
    Serial.printf("[离线] 扫描到 %d 本已下载的书\n", g_shelf.size());
}

// g_cache_stats 已前置声明

static void book_save_count_file(const String& bookId, int cnt, int total) {
    if (!storage_sd_ok() || !bookId.length() || cnt < 0) return;
    String content = (total > 0) ? (String(cnt) + "/" + String(total) + "\n") : (String(cnt) + "\n");
    sd_atomic_write_text(book_cache_dir(bookId) + "/count.txt", content);
}

static void book_bgdl_enable(const String& bookId) {
    if (!storage_sd_ok() || !bookId.length()) return;
    File f = SD.open(book_cache_dir(bookId) + "/bgdl.flag", "w");
    if (f) { f.println("1"); f.close(); }
    if (g_stat_mtx && xSemaphoreTake(g_stat_mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
        g_cache_stats[bookId].bgdl = true;
        xSemaphoreGive(g_stat_mtx);
    }
    g_pf5_seq++; // 立刻唤醒 Core 0 后台线程开始下载本书
}

// v2.25 线程安全且零卡顿的缓存统计：
// - UI 线程(allow_dir_scan=false) 只读内存缓存或 3 个小标记文件(done.flag / bgdl.flag / count.txt)，耗时 < 1ms，绝不遍历目录！
// - Core 0 线程(allow_dir_scan=true) 在缺少 count.txt 时后台遍历一次目录并持久化 count.txt，此后每次开机毫秒级命中！
static BookCacheStat book_get_cache_stat(const String& bookId, bool force_rescan, bool allow_dir_scan) {
    if (!storage_sd_ok() || !bookId.length()) return BookCacheStat{};
    if (g_stat_mtx && xSemaphoreTake(g_stat_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        auto it = g_cache_stats.find(bookId);
        if (!force_rescan && it != g_cache_stats.end() && it->second.scanned) {
            if (!allow_dir_scan || it->second.full_scanned || it->second.done) {
                BookCacheStat res = it->second;
                xSemaphoreGive(g_stat_mtx);
                return res;
            }
        }
        xSemaphoreGive(g_stat_mtx);
    }

    BookCacheStat st;
    st.scanned = true;
    String dir_path = String(SD_CACHE_DIR) + "/" + bookId;
    sd_lock();
    bool dir_ex = SD.exists(dir_path.c_str());
    if (dir_ex) {
        st.bgdl = SD.exists((dir_path + "/bgdl.flag").c_str());
        File df = SD.open((dir_path + "/done.flag").c_str(), "r");
        if (df) {
            int n = df.readStringUntil('\n').toInt();
            df.close();
            if (n > 0) { st.done = true; st.total = n; st.cached = n; st.full_scanned = true; }
        }
        if (!st.done) {
            File cf = SD.open((dir_path + "/count.txt").c_str(), "r");
            if (cf) {
                String line = cf.readStringUntil('\n');
                cf.close();
                int sl = line.indexOf('/');
                if (sl > 0) {
                    st.cached = line.substring(0, sl).toInt();
                    st.total  = line.substring(sl + 1).toInt();
                } else {
                    st.cached = line.toInt();
                }
                st.full_scanned = true;
            } else if (allow_dir_scan) {
                sd_unlock();
                // 仅允许 Core 0 后台线程做一次目录遍历，算完写入 count.txt 以后永不再扫
                int toc_total = 0;
                {
                    std::vector<ChapterEntry> tchs; String tfmt;
                    if (toc_cache_load(bookId, tchs, tfmt)) toc_total = (int)tchs.size();
                }
                sd_lock();
                File d = SD.open(dir_path.c_str());
                if (d) {
                    File e;
                    int sc = 0;
                    while ((e = d.openNextFile())) {
                        if (!e.isDirectory()) {
                            const char* nm = e.name();
                            if (nm) {
                                size_t nlen = strlen(nm);
                                if (nlen > 4 && strcmp(nm + nlen - 4, ".blk") == 0) st.cached++;
                            }
                        }
                        e.close();
                        if ((++sc & 15) == 0) {
                            sd_unlock();
                            vTaskDelay(1); // 每 16 个文件让出 CPU/SPI 总线，绝不阻塞 Core 1 读字库！
                            sd_lock();
                        }
                    }
                    d.close();
                }
                sd_unlock();
                st.total = toc_total;
                st.full_scanned = true;
                book_save_count_file(bookId, st.cached, st.total);
                sd_lock();
            } else {
                // UI 线程快速判断：若目录里已有 toc.tsv / toc.json 说明已有下载进度，标 -1 并立刻唤醒 Core 0 算完精确章数！
                if (SD.exists((dir_path + "/toc.tsv").c_str()) || SD.exists((dir_path + "/toc.json").c_str())) {
                    st.cached = -1;
                    g_pf5_seq++;
                }
            }
        }
    } else {
        st.full_scanned = true;
    }
    sd_unlock();

    if (g_stat_mtx && xSemaphoreTake(g_stat_mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
        g_cache_stats[bookId] = st;
        xSemaphoreGive(g_stat_mtx);
    }
    return st;
}

static bool book_download_done(const String& bookId, int total) {
    if (!storage_sd_ok() || total <= 0) return false;
    sd_lock();
    File f = SD.open(book_cache_dir(bookId) + "/done.flag", "r");
    if (!f) { sd_unlock(); return false; }
    int n = f.readStringUntil('\n').toInt();
    f.close();
    sd_unlock();
    return n == total;
}
static void book_download_done_mark(const String& bookId, int total) {
    if (!storage_sd_ok()) return;
    File f = SD.open(book_cache_dir(bookId) + "/done.flag", "w");
    if (f) { f.println(total); f.close(); }
    book_save_count_file(bookId, total);
    if (g_stat_mtx && xSemaphoreTake(g_stat_mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
        BookCacheStat& st = g_cache_stats[bookId];
        st.done = true; st.total = total; st.cached = total; st.scanned = true; st.full_scanned = true;
        xSemaphoreGive(g_stat_mtx);
    }
}

static void blocks_cache_save(const String& bookId, const String& chapterUid, const std::vector<ContentBlock>& blocks) {
    if (!storage_sd_ok() || blocks.empty()) return;
    // v3.8: 先在内存拼整块再 1 次 bulk f.write()，减少 99% SPI 事务，极度降低与 UI 抢 SD 总线！
    std::string out_buf;
    out_buf.reserve(16384);
    out_buf += "B7\n";
    char hdr[40];
    for (auto& b : blocks) {
        if (b.is_image) {
            out_buf += "I ";
            out_buf.append(b.text.c_str(), b.text.length());
            out_buf += '\n';
        } else {
            int hn = snprintf(hdr, sizeof(hdr), "T %d %u\n", (int)b.style, (unsigned)b.text.length());
            out_buf.append(hdr, hn);
            out_buf.append(b.text.c_str(), b.text.length());
            out_buf += '\n';
        }
    }
    sd_lock();
    SD.mkdir(SD_WEREAD_DIR);
    SD.mkdir(SD_CACHE_DIR);
    String path = blocks_cache_path(bookId, chapterUid);
    String tmp = path + ".tmp";
    bool existed = SD.exists(path.c_str());
    File f = SD.open(tmp.c_str(), "w");
    bool ok = false;
    if (f) {
        size_t wn = f.write((const uint8_t*)out_buf.data(), out_buf.size());
        f.flush();
        f.close();
        if (wn == out_buf.size()) {
            if (SD.exists(path.c_str())) SD.remove(path.c_str());
            ok = SD.rename(tmp.c_str(), path.c_str());
        } else {
            SD.remove(tmp.c_str());
        }
    }
    sd_unlock();
    if (!ok) return;
    if (!existed) {
        int new_cnt = -1, cur_tot = 0;
        if (g_stat_mtx && xSemaphoreTake(g_stat_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
            auto it = g_cache_stats.find(bookId);
            if (it != g_cache_stats.end() && it->second.full_scanned) {
                it->second.cached++;
                new_cnt = it->second.cached;
                cur_tot = it->second.total;
            }
            xSemaphoreGive(g_stat_mtx);
        }
        if (new_cnt > 0 && (new_cnt % 5 == 0)) book_save_count_file(bookId, new_cnt, cur_tot);
    }
}

// ---------- 图片解析统一入口 ----------
// http(s) 直链 → img_render::fetch；tarimg:/epubimg: 标记（EPUB 整包防御路径）暂未实现跳过；
// 兼容旧缓存里错误归一化的 weread.qq.com/../ 形态（Web 阅读器 UI 装饰图，非书籍内容）→ 跳过
static String resolve_img(const String& ref) {
    if (ref.startsWith("tarimg:") || ref.startsWith("epubimg:")) return "";
    if (ref.indexOf("weread.qq.com/../") >= 0 || ref.indexOf("weread.qq.com/Images/") >= 0) return "";
    net_lock();   // 图片下载会话与后台预取任务互斥
    String p = img_render::fetch(ref);
    net_unlock();
    return p;
}

// ---------- 版式参数（v0.2.9：行距/段距/首行缩进可调，存 config.json） ----------
// 中文排版规范：版心左右等宽居中；段首缩进两个中文字符；段间距 > 行间距
// 动态左右边距（4档可调）：0=极窄(12px), 1=窄(20px,默认), 2=中(30px), 3=宽(42px)
static int body_margin() {
    static const int margins[4] = { 12, 20, 30, 42 };
    return margins[constrain(g_v2.margin_mode, 0, 3)];
}
#define BODY_MARGIN body_margin()
static int page_max_w()     { return SCREEN_W - 2 * body_margin(); }
static int ui_line_h()      { return (g_ui_font.loaded() ? g_ui_font.fontHeight() : 22) + 12; }

// 行距档位：0=紧凑(+12) 1=标准(+18，约1.5x黄金行距) 2=宽松(+26)
static int read_line_h() {
    int base = (g_read_font.loaded() ? g_read_font.fontHeight() : 28);
    int gap = (g_line_spacing == 0) ? 12 : (g_line_spacing == 2) ? 26 : 18;
    return base + gap;
}

static int page_area_h()    { return SCREEN_H - 76 - 82; } // 版心高：顶76 + 底82，绝不与底栏页码/时间撞车

// 段间距档位：0=无 1=标准(0.45x行距) 2=宽松(0.75x行距)
static int para_gap() {
    if (g_para_gap_mode == 0) return 0;
    return (read_line_h() * ((g_para_gap_mode == 2) ? 75 : 45)) / 100;
}

// 首行缩进档位：0=无 1=1字符 2=2字符，存 config.json "para_indent"
static int para_indent_w() {
    if (g_para_indent == 0) return 0;
    int cw = (g_read_font.loaded() ? g_read_font.textWidth("一") : 18);
    return cw * g_para_indent;
}

// 是否段首：块起点或前一字符是换行
static bool is_para_start(const String& text, int idx) {
    return idx <= 0 || text[idx - 1] == '\n';
}
static int page_max_img_h() { return page_area_h() - 120; } // 标题/页脚/上下留白后的图片最大高

// 计算从 idx 开始的一行（按版心像素宽度折行）的结束 offset；分页与渲染共用，保证页与页衔接一致
// 中文行首禁则标点判定（避免句号、逗号、感叹号等孤零零掉到行首）
static bool is_kinsoku_no_start(uint32_t cp) {
    switch (cp) {
        case 0xFF0C: case 0x3002: case 0xFF01: case 0xFF1F:
        case 0xFF1B: case 0xFF1A: case 0x3001: case 0x201D:
        case 0x2019: case 0xFF09: case 0x300B: case 0x300D:
        case 0x300F: case 0x2026: case ',': case '.': case '!': case '?': case ';': case ':': case ')':
            return true;
        default: return false;
    }
}

// font：测宽用字体（正文=g_read_font，UI=g_ui_font）；wscale：宽度倍率（h1 放大 2 倍时传 2.0）
static int next_line_end(EdcFont& font, const String& text, int idx, int max_w, float wscale = 1.0f) {
    int tlen = text.length();
    int end = idx, prev_end = idx, w = 0;
    while (end < tlen) {
        uint8_t c = (uint8_t)text[end];
        if (c == '\n') { end++; break; }
        int step = (c < 0x80) ? 1 : (c < 0xE0 ? 2 : (c < 0xF0 ? 3 : 4));
        if (end + step > tlen) step = tlen - end;
        String ch = text.substring(end, end + step);
        int cw = font.loaded() ? (int)(font.textWidth(ch) * wscale) : (int)((c < 0x80 ? 8 : 16) * wscale);
        if (w + cw > max_w && end > idx) {
            const uint8_t* np = (const uint8_t*)(text.c_str() + end);
            uint32_t next_cp = EdcFont::nextCodepoint(np);
            if (is_kinsoku_no_start(next_cp) && prev_end > idx + 3) {
                end = prev_end;
            }
            break;
        }
        prev_end = end;
        w += cw; end += step;
    }
    return (end == idx) ? idx + 1 : end; // 防死循环
}

// 画一段多行文字（自动折行，限 max_lines 行），返回结束 y（UI 内容，用 UI 字体测宽/行高）
static int draw_paragraph(const String& text, int x, int y, int max_w, int max_lines) {
    int lines = 0, idx = 0, lh = ui_line_h();
    while (idx < (int)text.length() && lines < max_lines) {
        int end = next_line_end(g_ui_font, text, idx, max_w);
        String line = text.substring(idx, end);
        line.trim();
        if (line.length()) { drawUI(line, x, y); y += lh; lines++; }
        idx = end;
    }
    return y;
}

// ---------- 图片块尺寸（分页/渲染共用，保证一致） ----------
// 缩放规则与 img_render::draw 一致：等比缩进 max_w × max_img_h，永不上采样
static int img_scaled_h(int w, int h) {
    if (w <= 0 || h <= 0) return 0;
    float s = min((float)page_max_w() / w, (float)page_max_img_h() / h);
    if (s > 1.0f) s = 1.0f;
    return (int)(h * s);
}

// 取图片块高度：仅查缓存（不触发下载），未缓存用估算高；下载后若与估算不符会触发重新分页
#define IMG_EST_H 300 // 未下载插图的估算高度（分页占位用）
static int img_block_h(const String& url) {
    String p = img_render::cached(url);
    if (!p.length()) return IMG_EST_H;
    int w, h;
    if (!img_render::size(p, w, h)) return IMG_EST_H;
    return img_scaled_h(w, h);
}

// ---------- 书架 ----------
static void sort_shelf_recent() { // 最近阅读在前（无进度记录的保持原顺序在后）
    std::stable_sort(g_shelf.begin(), g_shelf.end(),
        [](const BookEntry& a, const BookEntry& b) { return a.readUpdateTime > b.readUpdateTime; });
}

static int shelf_per_page() { return SHELF_PER_PAGE; }
static int shelf_row_h()    { return (SCREEN_H - 140) / SHELF_PER_PAGE; }

// ---------- 全局弹出式菜单（v0.2.9：所有页面点右上角状态栏图标弹出 睡眠/WiFi/登录） ----------
// g_popup_menu_open 已前置声明

// 前向声明（enter_sleep / do_power_off 在文件后面定义；shelf_relogin 66 行已声明）
static void enter_sleep();
static void do_power_off();

// 画弹出菜单（右上角下拉，覆盖在当前页面上，含 睡眠/关机/WiFi/登录）
static void draw_popup_menu() {
    if (!g_popup_menu_open) return;
    const char* items[4];
    if (g_offline_mode) {
        items[0] = "睡眠"; items[1] = "关机"; items[2] = "重连 WiFi"; items[3] = "WiFi 配网";
    } else {
        items[0] = "睡眠"; items[1] = "关机"; items[2] = "WiFi 配网"; items[3] = "重新登录";
    }
    const int MW = 164, MH = 4 * 54 + 24;
    const int MX = SCREEN_W - 20 - MW, MY = 50;
    canvas.fillRoundRect(MX + 3, MY + 3, MW, MH, 10, TFT_LIGHTGRAY);
    canvas.fillRoundRect(MX, MY, MW, MH, 10, TFT_WHITE);
    canvas.drawRoundRect(MX, MY, MW, MH, 10, TFT_BLACK);
    canvas.drawRoundRect(MX + 1, MY + 1, MW - 2, MH - 2, 9, TFT_BLACK);
    for (int i = 0; i < 4; i++) {
        int iy = MY + 12 + i * 54;
        drawUI(items[i], MX + 24, iy + 10);
    }
}

// 处理弹出菜单触摸（返回 true=已处理，调用方不再继续）
static bool handle_popup_menu_touch(int x, int y) {
    if (!g_popup_menu_open) return false;
    const int MW = 164, MH = 4 * 54 + 24;
    const int MX = SCREEN_W - 20 - MW, MY = 50;
    if (x < MX || x > MX + MW || y < MY || y > MY + MH) {
        g_popup_menu_open = false;
        return true;
    }
    int row = (y - MY - 12) / 54;
    if (row == 0) {
        g_popup_menu_open = false;
        Serial.println("[菜单] 睡眠");
        enter_sleep();
    } else if (row == 1) {
        g_popup_menu_open = false;
        Serial.println("[菜单] 关机");
        do_power_off();
    } else if (g_offline_mode) {
        if (row == 2) {
            g_popup_menu_open = false;
            Serial.println("[菜单] 手动重连 WiFi");
            screen_msg("正在重连 WiFi...", "扫描可见网络");
            if (WR.connectWiFiMulti()) {
                g_offline_mode = false;
                screen_msg("WiFi 已连接", "重启加载书架");
                delay(1500);
                ESP.restart();
            } else {
                screen_msg("重连失败", "仍是离线模式");
                delay(1000);
            }
        } else if (row == 3) {
            g_popup_menu_open = false;
            open_wifi_portal("");
        }
    } else {
        if (row == 2) {
            g_popup_menu_open = false;
            open_wifi_portal("");
        } else if (row == 3) {
            g_popup_menu_open = false;
            shelf_relogin();
        }
    }
    return true;
}

static void show_shelf(bool fast) {
    g_shelf_cover_new = 0;
    bool transition = (g_screen != SCR_SHELF);
    if (transition && g_screen == SCR_READING) {
        g_reader_menu_open = false;
        progress_flush_if_dirty(true); // v3.10: 离开阅读页时把脏进度立刻落盘
        maybe_upload_progress(true); // v2.25: 异步推云端，秒进书架绝不阻塞等待网络锁！
    }
    g_screen = SCR_SHELF;
    canvas.fillSprite(COL_V2_WHITE);

    // 顶栏：大标题「书架」+ 书本数 + 显眼「刷新」「设置」双胶囊 + 状态图标
    drawUIBold("书架", 24, 16);
    String cnt_s = String(g_shelf.size()) + "本";
    drawUIGray(cnt_s, 102, 20, 95, 255, false);
    canvas.drawRoundRect(184, 14, 72, 38, 19, COL_V2_BLACK);
    drawUI("刷新", 184 + (72 - textWidthUI("刷新")) / 2, 18);
    canvas.drawRoundRect(264, 14, 72, 38, 19, COL_V2_BLACK);
    drawUI("设置", 264 + (72 - textWidthUI("设置")) / 2, 18);
    draw_status_icons(16);
    canvas.drawFastHLine(24, 70, SCREEN_W - 48, COL_V2_LIGHT_GRAY);

    int row_h = (SCREEN_H - 166) / SHELF_PER_PAGE;
    int total_pages = max(1, ((int)g_shelf.size() + SHELF_PER_PAGE - 1) / SHELF_PER_PAGE);
    g_shelf_page = constrain(g_shelf_page, 0, total_pages - 1);

    int start = g_shelf_page * SHELF_PER_PAGE;
    int end = min(start + SHELF_PER_PAGE, (int)g_shelf.size());
    for (int i = start; i < end; i++) {
        int y = 86 + (i - start) * row_h;
        BookEntry& b = g_shelf[i];
        int cw = 88, ch = min(122, row_h - 24);
        String cp = b.cover.length() ? img_render::cached(b.cover) : "";
        int drawn = cp.length() ? img_render::draw(&canvas, cp, 28, y + 6, cw, ch) : 0;
        if (drawn <= 0) {
            draw_v2_book_placeholder(canvas, 28, y + 6, cw, ch, b.title);
        } else {
            canvas.drawRoundRect(28, y + 6, cw, ch, 6, COL_V2_LIGHT_GRAY);
        }
        int tx0 = 136;
        drawUIBold(truncate_px(b.title, SCREEN_W - tx0 - 28), tx0, y + 8);
        // v2.23: 显示每本书的缓存状态；全新未下载的书提供显眼「+后台下载」确认胶囊按钮！
        BookCacheStat cst = book_get_cache_stat(b.bookId);
        if (b.author.length()) {
            drawUIGray(truncate_px(b.author, SCREEN_W - tx0 - 196), tx0, y + 48, 95, 255, false);
        }
        if (cst.done) {
            String ds = "已缓存";
            drawUIGray(ds, SCREEN_W - 28 - textWidthUI(ds), y + 48, 68, 255, false);
        } else if (cst.cached > 0) {
            String ds = (cst.total > 0)
                      ? (String(cst.cached) + "/" + String(cst.total) + "章")
                      : ("已下" + String(cst.cached) + "章");
            drawUIGray(ds, SCREEN_W - 28 - textWidthUI(ds), y + 48, 68, 255, false);
        } else if (cst.cached < 0) {
            String ds = "统计中...";
            drawUIGray(ds, SCREEN_W - 28 - textWidthUI(ds), y + 48, 68, 255, false);
        } else if (cst.bgdl) {
            String ds = "后台下载中";
            drawUIGray(ds, SCREEN_W - 28 - textWidthUI(ds), y + 48, 68, 255, false);
        } else {
            // 新书未下载：画「+后台下载」确认按键
            int bx = SCREEN_W - 156, by = y + 44, bw = 128, bh = 36;
            canvas.drawRoundRect(bx, by, bw, bh, 18, COL_V2_BLACK);
            drawUI("+后台下载", bx + (bw - textWidthUI("+后台下载")) / 2, by + 3);
        }
        // v3.7: 优先按「本地已读章 / 本书总章数」计算真实整书百分比，彻底杜绝云端脏值 83% 污染书架显示！
        int prog = constrain(b.progress, 0, 100);
        if (cst.total > 0) {
            int lch = 0, lpg = 0;
            if (progress_load_local(b.bookId, lch, lpg)) {
                prog = constrain((int)((long)(lch + 1) * 100 / cst.total), 0, 100);
                b.progress = prog;
            }
        }
        int bar_y = y + ch - 12;
        int bar_w = SCREEN_W - tx0 - 102;
        canvas.fillRoundRect(tx0, bar_y, bar_w, 5, 2, COL_V2_LIGHT_GRAY);
        if (prog > 0) {
            int fw = max(4, bar_w * prog / 100);
            canvas.fillRoundRect(tx0, bar_y, fw, 5, 2, COL_V2_BLACK);
        }
        String pg = String(prog) + "%";
        drawUIGray(pg, SCREEN_W - 28 - textWidthUI(pg), bar_y - 18, 95, 255, false);

        if (i < end - 1) {
            canvas.drawFastHLine(tx0, y + row_h - 4, SCREEN_W - tx0 - 28, COL_V2_LIGHT_GRAY);
        }
    }

    // 底部圆角翻页栏
    canvas.drawFastHLine(28, SCREEN_H - 76, SCREEN_W - 56, COL_V2_LIGHT_GRAY);
    canvas.drawRoundRect(28, SCREEN_H - 60, 120, 44, 22, COL_V2_MID_GRAY);
    drawUIGray("‹ 上页", 28 + (120 - textWidthUI("‹ 上页")) / 2, SCREEN_H - 54, 95, 255, false);

    String pg = String(g_shelf_page + 1) + " / " + String(total_pages);
    drawUIGray(pg, (SCREEN_W - textWidthUI(pg)) / 2, SCREEN_H - 54, 95, 255, false);

    canvas.drawRoundRect(SCREEN_W - 148, SCREEN_H - 60, 120, 44, 22, COL_V2_BLACK);
    canvas.drawRoundRect(SCREEN_W - 147, SCREEN_H - 59, 118, 42, 21, COL_V2_BLACK);
    drawUI("下页 ›", SCREEN_W - 148 + (120 - textWidthUI("下页 ›")) / 2, SCREEN_H - 54);

    draw_popup_menu();
    static int fast_n = 0;
    int fr_n = (g_v2.full_refresh_every > 0) ? g_v2.full_refresh_every : 1000;
    if (fast && ++fast_n % fr_n) epd_flush(epd_mode_t::epd_fast);
    else { epd_flush(epd_mode_t::epd_quality); fast_n = 0; }
    if (transition && g_touch_q) xQueueReset(g_touch_q);
    if (g_coverpf_q) { int p = g_shelf_page; xQueueOverwrite(g_coverpf_q, &p); }
}

// ---------- 目录缓存（SD /weread/cache/toc_<bookId>.json；目录很少变） ----------
static String toc_cache_path(const String& bookId) {
    return book_cache_dir(bookId) + "/toc.json"; // 按书分目录（早期平铺文件已废弃）
}

static String toc_tsv_path(const String& bookId) {
    return book_cache_dir(bookId) + "/toc.tsv"; // v3.9: 极速纯文本目录缓存（1471章解析仅 ~8ms，免 JSON DOM 树！）
}

static void toc_tsv_save(const String& bookId, const std::vector<ChapterEntry>& chs, const String& format) {
    if (!storage_sd_ok() || chs.empty()) return;
    // v3.16: 全程在 PSRAM 拼装 2000+ 章目录缓冲，零内部 DRAM 占用！
    size_t cap = chs.size() * 64 + 256;
    char* buf = (char*)heap_caps_malloc(cap, MALLOC_CAP_SPIRAM);
    bool in_psram = (buf != nullptr);
    if (!buf) buf = (char*)malloc(cap);
    if (!buf) return;
    size_t len = 0;
    auto ensure = [&](size_t add) -> bool {
        if (len + add <= cap) return true;
        size_t ncap = max(cap * 2, len + add + 4096);
        char* nb = in_psram ? (char*)heap_caps_realloc(buf, ncap, MALLOC_CAP_SPIRAM) : (char*)realloc(buf, ncap);
        if (!nb) return false;
        buf = nb; cap = ncap;
        return true;
    };
    auto append_mem = [&](const char* s, size_t n) {
        if (!n || !ensure(n)) return;
        memcpy(buf + len, s, n);
        len += n;
    };
    auto append_ch = [&](char c) {
        if (!ensure(1)) return;
        buf[len++] = c;
    };

    append_mem("T1\t", 3);
    append_mem(format.c_str(), format.length());
    append_ch('\n');
    char idx_buf[16];
    for (const auto& ce : chs) {
        append_mem(ce.chapterUid.c_str(), ce.chapterUid.length());
        append_ch('\t');
        int n = snprintf(idx_buf, sizeof(idx_buf), "%d", ce.chapterIdx);
        append_mem(idx_buf, (size_t)n);
        append_ch('\t');
        const char* ts = ce.title.c_str();
        size_t tlen = ce.title.length();
        if (ensure(tlen)) {
            for (size_t k = 0; k < tlen; k++) {
                char c = ts[k];
                buf[len++] = (c == '\t' || c == '\r' || c == '\n') ? ' ' : c;
            }
        }
        append_ch('\t');
        append_mem(ce.tar.c_str(), ce.tar.length());
        if (ce.cloudUid.length()) {
            append_ch('\t');
            append_mem(ce.cloudUid.c_str(), ce.cloudUid.length());
            append_ch('\t');
            int n2 = snprintf(idx_buf, sizeof(idx_buf), "%d", ce.cloudIdx);
            append_mem(idx_buf, (size_t)n2);
            append_ch('\t');
            int n3 = snprintf(idx_buf, sizeof(idx_buf), "%d", ce.cloudBaseOff);
            append_mem(idx_buf, (size_t)n3);
        }
        append_ch('\n');
    }
    String path = toc_tsv_path(bookId);
    sd_lock();
    String tmp = path + ".tmp";
    File w = SD.open(tmp.c_str(), "w");
    if (w) {
        size_t wn = w.write((const uint8_t*)buf, len);
        w.flush(); w.close();
        if (wn == len) {
            if (SD.exists(path.c_str())) SD.remove(path.c_str());
            SD.rename(tmp.c_str(), path.c_str());
        } else {
            SD.remove(tmp.c_str());
        }
    }
    sd_unlock();
    free(buf);
}

static bool toc_tsv_load(const String& bookId, std::vector<ChapterEntry>& out, String& format) {
    if (!storage_sd_ok()) return false;
    sd_lock();
    File f = SD.open(toc_tsv_path(bookId), "r");
    if (!f) { sd_unlock(); return false; }
    size_t sz = f.size();
    if (sz < 4 || sz > 2 * 1024 * 1024) { f.close(); sd_unlock(); return false; }
    char* buf = (char*)heap_caps_malloc(sz + 1, MALLOC_CAP_SPIRAM);
    if (!buf) buf = (char*)malloc(sz + 1);
    if (!buf) { f.close(); sd_unlock(); return false; }
    size_t rn = f.read((uint8_t*)buf, sz);
    f.close();
    sd_unlock();
    buf[rn] = '\0';

    size_t pos = 0;
    size_t nl = 0;
    while (nl < rn && buf[nl] != '\n') nl++;
    if (nl < 3 || buf[0] != 'T' || buf[1] != '1' || buf[2] != '\t') { free(buf); return false; }
    size_t flen = nl - 3;
    if (flen > 0 && buf[3 + flen - 1] == '\r') flen--;
    format = "";
    if (flen > 0) format.concat(buf + 3, (unsigned int)flen);
    pos = (nl < rn) ? (nl + 1) : rn;

    out.clear();
    out.reserve(1024);
    while (pos < rn) {
        size_t le = pos;
        while (le < rn && buf[le] != '\n') le++;
        size_t e = le;
        if (e > pos && buf[e - 1] == '\r') e--;
        // fields: uid \t idx \t title \t tar（直接原地写 '\0' 切片，零拷贝极速赋值给 PsString！）
        char* p = buf + pos;
        size_t len = e - pos;
        p[len] = '\0';
        char* t1 = (char*)memchr(p, '\t', len);
        if (t1) {
            *t1 = '\0';
            size_t r1 = len - (size_t)(t1 - p) - 1;
            char* t2 = (char*)memchr(t1 + 1, '\t', r1);
            if (t2) {
                *t2 = '\0';
                size_t r2 = len - (size_t)(t2 - p) - 1;
                char* t3 = (char*)memchr(t2 + 1, '\t', r2);
                ChapterEntry ce;
                ce.chapterUid = p;
                ce.chapterIdx = atoi(t1 + 1);
                if (t3) {
                    *t3 = '\0';
                    ce.title = t2 + 1;
                    char* f4 = t3 + 1;
                    size_t r3 = len - (size_t)(f4 - p);
                    char* t4 = (char*)memchr(f4, '\t', r3);
                    if (t4) {
                        *t4 = '\0';
                        if (*f4 != '\0') ce.tar = f4;
                        char* f5 = t4 + 1;
                        size_t r4 = len - (size_t)(f5 - p);
                        char* t5 = (char*)memchr(f5, '\t', r4);
                        if (t5) {
                            *t5 = '\0';
                            if (*f5 != '\0') ce.cloudUid = f5;
                            char* f6 = t5 + 1;
                            size_t r5 = len - (size_t)(f6 - p);
                            char* t6 = (char*)memchr(f6, '\t', r5);
                            if (t6) {
                                *t6 = '\0';
                                ce.cloudIdx = atoi(f6);
                                ce.cloudBaseOff = atoi(t6 + 1);
                            } else {
                                ce.cloudIdx = atoi(f6);
                            }
                        }
                    } else if (*f4 != '\0') {
                        ce.tar = f4;
                    }
                } else {
                    ce.title = t2 + 1;
                }
                if (ce.chapterUid.length()) out.push_back(std::move(ce));
            }
        }
        pos = (le < rn) ? (le + 1) : rn;
    }
    free(buf);
    return !out.empty();
}

static bool toc_cache_load(const String& bookId, std::vector<ChapterEntry>& out, String& format) {
    if (!storage_sd_ok()) return false;
    // v3.9: 优先走极速 toc.tsv (~8ms)，缺失时兼容旧 toc.json 并自动升级为 toc.tsv！
    if (toc_tsv_load(bookId, out, format)) return true;
    sd_lock();
    File f = SD.open(toc_cache_path(bookId), "r");
    if (!f) { sd_unlock(); return false; }
    size_t sz = f.size();
    if (sz == 0 || sz > 2 * 1024 * 1024) { f.close(); sd_unlock(); return false; }
    char* buf = (char*)heap_caps_malloc(sz + 1, MALLOC_CAP_SPIRAM);
    if (!buf) buf = (char*)malloc(sz + 1);
    JsonDocument doc;
    DeserializationError e;
    if (buf) {
        size_t rn = f.read((uint8_t*)buf, sz);
        f.close();
        sd_unlock();
        buf[rn] = '\0';
        e = deserializeJson(doc, buf, rn);
        free(buf);
    } else {
        e = deserializeJson(doc, f);
        f.close();
        sd_unlock();
    }
    if (e) { out.clear(); return false; }
    format = doc["f"] | "";
    out.clear();
    JsonArray arr = doc["c"].as<JsonArray>();
    out.reserve(arr.size());
    for (JsonObject c : arr) {
        ChapterEntry ce;
        ce.chapterUid = c["u"].as<String>();
        ce.title      = c["t"].as<String>();
        ce.chapterIdx = c["i"] | 0;
        ce.tar        = c["tar"].as<String>();
        if (!c["cu"].isNull()) {
            ce.cloudUid     = c["cu"].as<String>();
            ce.cloudIdx     = c["ci"] | 0;
            ce.cloudBaseOff = c["co"] | 0;
        }
        if (ce.chapterUid.length()) out.push_back(ce);
    }
    if (!out.empty()) toc_tsv_save(bookId, out, format);
    return !out.empty();
}

static void toc_cache_save(const String& bookId, const std::vector<ChapterEntry>& chs, const String& format) {
    if (!storage_sd_ok() || chs.empty()) return;
    // v3.16: 仅写极速 PSRAM 缓冲版 toc.tsv，彻底消除 2000 章网文构建 250KB 内部 DRAM JsonDocument 导致 OOM/WiFi 断流！
    toc_tsv_save(bookId, chs, format);
}

static String g_chapters_book_id; // v3.6: 记住内存中 g_chapters 归属的 bookId，重复点同一本书 0ms 复用！

// 拉目录到 g_chapters（先内存命中，再 SD 整块缓存，未命中走网络并缓存；网络段加锁与后台任务互斥）
static bool fetch_toc(const String& bookId, String& err) {
    if (g_chapters_book_id == bookId && !g_chapters.empty()) {
        Serial.printf("[目录] 内存直出 %s %d 章 (0ms)\n", bookId.c_str(), g_chapters.size());
        return true;
    }
    if (toc_cache_load(bookId, g_chapters, g_format)) {
        g_chapters_book_id = bookId;
        Serial.printf("[目录] 缓存命中 %s %d 章\n", bookId.c_str(), g_chapters.size());
        return true;
    }
    data_lock();
    g_chapters.clear(); // 先清掉别的书的目录：否则网络失败时会把错目录存进新书的缓存（脏配对污染源！）
    g_chapters_book_id = "";
    data_unlock();
    // 偶发连接失败（sock<0）最多试 3 次，退避 1.5s/3s
    std::vector<ChapterEntry> fresh_chs;
    String fresh_fmt;
    for (int attempt = 0; attempt < 3 && fresh_chs.empty(); attempt++) {
        if (attempt) delay(1500 * attempt);
        net_lock();
        weread_api::getChapterInfos(bookId, fresh_chs, fresh_fmt, err);
        net_unlock();
    }
    if (fresh_chs.empty()) return false;
    data_lock();
    g_chapters.swap(fresh_chs);
    g_format = fresh_fmt;
    g_chapters_book_id = bookId;
    data_unlock();
    toc_cache_save(bookId, g_chapters, g_format);
    return true;
}
// ---------- 详情缓存（SD /weread/cache/detail_<bookId>.json；简介+评论，命中即离线可读） ----------
static String detail_cache_path(const String& bookId) {
    return book_cache_dir(bookId) + "/detail.json";
}

static bool detail_cache_load(const String& bookId, BookDetail& d, std::vector<Review>& revs) {
    if (!storage_sd_ok()) return false;
    File f = SD.open(detail_cache_path(bookId), "r");
    if (!f) return false;
    JsonDocument doc;
    DeserializationError e = deserializeJson(doc, f);
    f.close();
    if (e) return false;
    d.intro     = doc["i"] | "";
    d.publisher = doc["p"] | "";
    revs.clear();
    for (JsonObject r : doc["r"].as<JsonArray>()) {
        Review rv;
        rv.nick    = r["n"].as<String>();
        rv.content = r["c"].as<String>();
        if (rv.content.length()) revs.push_back(rv);
    }
    return (doc["ok"] | false) || d.intro.length() || !revs.empty();
}

static void detail_cache_save(const String& bookId, const BookDetail& d, const std::vector<Review>& revs) {
    if (!storage_sd_ok()) return;
    JsonDocument doc;
    doc["ok"] = true;         // v3.4: 个人导入 TXT 无简介无热评也要落盘，避免每次点进详情白发 4 次 HTTP！
    doc["title"] = d.title;   // v0.3.0：离线书架用（书名/作者/封面）
    doc["author"] = d.author;
    doc["cover"] = d.cover;
    doc["i"] = d.intro;
    doc["p"] = d.publisher;
    JsonArray arr = doc["r"].to<JsonArray>();
    for (auto& rv : revs) {
        JsonObject r = arr.add<JsonObject>();
        r["n"] = rv.nick; r["c"] = rv.content;
    }
    sd_atomic_write_json(detail_cache_path(bookId), doc);
}

// ---------- 插图开关（按书记忆，SD /weread/imgoff.json；图多的书关掉后不下载不渲染） ----------
static bool book_img_off(const String& bookId) {
    if (!storage_sd_ok()) return false;
    File f = SD.open("/weread/imgoff.json", "r");
    if (!f) return false;
    JsonDocument doc;
    DeserializationError e = deserializeJson(doc, f);
    f.close();
    return !e && (doc[bookId] | false);
}

static void book_img_off_set(const String& bookId, bool off) {
    if (!storage_sd_ok()) return;
    JsonDocument doc;
    File f = SD.open("/weread/imgoff.json", "r");
    if (f) { deserializeJson(doc, f); f.close(); }
    if (off) doc[bookId] = true;
    else doc.remove(bookId);
    File w = SD.open("/weread/imgoff.json", "w");
    if (w) { serializeJson(doc, w); w.close(); }
}

// ---------- 书籍详情页 ----------
static BookDetail g_detail;
static std::vector<Review> g_reviews;

static void render_book_detail() {
    g_screen = SCR_BOOK;
    canvas.fillSprite(COL_V2_WHITE);
    BookEntry& b = g_cur_book;
    String title = g_detail.title.length() ? g_detail.title : b.title.c_str();
    String author = g_detail.author.length() ? g_detail.author : b.author.c_str();

    // 顶栏
    drawUIBold("‹ 书架", 28, 18);
    draw_status_icons(16);
    canvas.drawFastHLine(28, 68, SCREEN_W - 56, COL_V2_LIGHT_GRAY);

    // 左侧圆角封面（v3.4: 只读本地缓存，绝不在 UI 线程阻塞联网拉封面！）
    String cp = b.cover.length() ? img_render::cached(b.cover) : "";
    int drawn = cp.length() ? img_render::draw(&canvas, cp, 28, 92, 168, 232) : 0;
    if (drawn <= 0) {
        draw_v2_book_placeholder(canvas, 28, 92, 168, 232, title);
    } else {
        canvas.drawRoundRect(28, 92, 168, 232, 8, COL_V2_LIGHT_GRAY);
    }

    // 右侧标题/作者/进度条
    int x0 = 218, y = 96;
    y = draw_paragraph(title, x0, y, SCREEN_W - x0 - 28, 2) + 8;
    if (author.length()) { drawUIGray(truncate_px(author, SCREEN_W - x0 - 28), x0, y, 95); y += ui_line_h(); }
    if (g_detail.publisher.length()) { drawUIGray(truncate_px(g_detail.publisher, SCREEN_W - x0 - 28), x0, y, 145); y += ui_line_h(); }

    // v3.7: 详情页优先按「已读章 / 总章数」算真实整书进度，与阅读底栏 100% 一致（不再受云端脏值 83% 误导）
    int prog = constrain(b.progress, 0, 100);
    if (!g_chapters.empty()) {
        int lch = 0, lpg = 0;
        if (progress_load_local(b.bookId, lch, lpg)) {
            prog = constrain((int)((long)(lch + 1) * 100 / (long)g_chapters.size()), 0, 100);
            b.progress = prog;
            if (g_book_idx >= 0 && g_book_idx < (int)g_shelf.size() && g_shelf[g_book_idx].bookId == b.bookId) {
                g_shelf[g_book_idx].progress = prog;
            }
        }
    }
    int bar_y = 278;
    int bar_w = SCREEN_W - x0 - 28;
    canvas.fillRoundRect(x0, bar_y, bar_w, 6, 3, COL_V2_LIGHT_GRAY);
    if (prog > 0) canvas.fillRoundRect(x0, bar_y, max(6, bar_w * prog / 100), 6, 3, COL_V2_BLACK);
    String pg_s = "已读 " + String(prog) + "% · " + String(g_chapters.size()) + " 章";
    drawUIGray(pg_s, x0, bar_y + 14, 95);

    // 主次胶囊按钮：实心黑底白字「继续阅读」(宽232) + 白底黑框「下载进度」(宽236，彻底不出圈！)
    BookCacheStat dst = book_get_cache_stat(b.bookId);
    bool dl_done = dst.done || book_download_done(b.bookId, g_chapters.size());
    canvas.fillRoundRect(28, 356, 232, 64, 32, COL_V2_BLACK);
    drawUIWhiteOnBlack("继续阅读", 28 + (232 - textWidthUI("继续阅读")) / 2, 372, true);

    canvas.fillRoundRect(276, 356, 236, 64, 32, COL_V2_WHITE);
    canvas.drawRoundRect(276, 356, 236, 64, 32, COL_V2_BLACK);
    canvas.drawRoundRect(277, 357, 234, 62, 31, COL_V2_BLACK);
    String dl_label = dl_done ? "已缓存完毕"
                    : (dst.cached > 0 && dst.total > 0) ? (String(dst.cached) + "/" + String(dst.total) + "章")
                    : (dst.cached > 0) ? ("已下" + String(dst.cached) + "章")
                    : (dst.cached < 0) ? "统计中..."
                    : dst.bgdl ? "后台下载中" : "后台下载";
    dl_label = truncate_px(dl_label, 212);
    drawUI(dl_label, 276 + (236 - textWidthUI(dl_label)) / 2, 372);

    // 功能选项圆角卡：查看目录 + 正文插图显示开关
    canvas.drawRoundRect(28, 446, SCREEN_W - 56, 112, 14, COL_V2_LIGHT_GRAY);
    canvas.drawRoundRect(29, 447, SCREEN_W - 58, 110, 13, COL_V2_LIGHT_GRAY);
    String toc_s = "查看目录（共 " + String(g_chapters.size()) + " 章）";
    drawUI(toc_s, 48, 458);
    drawUIGray("›", SCREEN_W - 56, 458, 145);
    canvas.drawFastHLine(48, 502, SCREEN_W - 96, COL_V2_LIGHT_GRAY);
    drawUI("正文插图显示", 48, 514);
    draw_v2_switch(canvas, SCREEN_W - 104, 516, !book_img_off(b.bookId));

    // 内容简介
    int iy = 584;
    if (g_detail.intro.length()) {
        drawUIGray("内容简介", 28, iy, 145);
        iy += ui_line_h();
        draw_paragraph(g_detail.intro, 28, iy, SCREEN_W - 56, 6);
    }

    draw_popup_menu();
    epd_flush(epd_mode_t::epd_fast); // v3.4: 详情页用快刷秒进（0.3s 代替 1.7s）
    if (g_touch_q) xQueueReset(g_touch_q);
}

static void continue_reading();

// v3.11: 书架点书直接秒进阅读页，彻底跳过书籍详情页（0ms 内存目录 / 8ms toc.tsv → <0.4s 直出正文）
static void open_book_and_read(int shelf_idx) {
    unsigned long t0 = millis();
    g_book_idx = shelf_idx;
    g_cur_book = g_shelf[shelf_idx];
    BookEntry& b = g_cur_book;
    String err;

    // 若本地尚无目录缓存，先短连 WiFi 拉一次目录
    if (!(g_chapters_book_id == b.bookId && !g_chapters.empty()) &&
        !SD.exists(toc_tsv_path(b.bookId).c_str()) &&
        !SD.exists(toc_cache_path(b.bookId).c_str())) {
        screen_msg("正在打开...", b.title);
        WifiLease lease;
        lease.acquire(4000);
        if (!fetch_toc(b.bookId, err)) {
            Serial.println("[错误] 目录: " + err);
            if (err.indexOf("-2012") >= 0 && WR.rtDead()) {
                screen_msg("登录已过期", "点按屏幕扫码登录");
                wait_tap(60000);
                if (do_qr_login()) open_book_and_read(shelf_idx);
                else show_shelf(true);
                return;
            }
            screen_msg("目录获取失败", err);
            delay(1200);
            show_shelf(true);
            return;
        }
    } else if (!fetch_toc(b.bookId, err)) {
        screen_msg("目录读取失败", err);
        delay(1000);
        show_shelf(true);
        return;
    }

    Serial.printf("[秒开阅读] 《%s》目录就绪 %d 章 (%lu ms)\n", b.title.c_str(), g_chapters.size(), millis() - t0);
    continue_reading();
}

static void open_book_detail(int shelf_idx) {
    unsigned long t0 = millis();
    g_book_idx = shelf_idx;
    g_cur_book = g_shelf[shelf_idx];
    BookEntry& b = g_cur_book;
    String err;
    g_detail = BookDetail();
    g_reviews.clear();

    // v3.4 极速进详情：个人导入 TXT (CB_ 开头) 本就没有出版简介和热评，直接跳过 4 次阻塞 HTTP，秒进！
    bool is_personal_txt = (strncmp(b.bookId.c_str(), "CB_", 3) == 0);
    if (is_personal_txt || detail_cache_load(b.bookId, g_detail, g_reviews)) {
        Serial.println(is_personal_txt ? "[详情] 个人导入书，跳过联网简介直出" : "[详情] 缓存命中");
    } else {
        screen_msg("加载详情...", b.title);
        WifiLease lease;
        if (lease.acquire(3500)) {
            net_lock();
            weread_api::getBookDetail(b.bookId, g_detail, err);
            weread_api::getHotReviews(b.bookId, g_reviews, 2, err);
            net_unlock();
            detail_cache_save(b.bookId, g_detail, g_reviews);
        }
    }

    if (!fetch_toc(b.bookId, err)) {
        Serial.println("[错误] 目录: " + err);
        if (err.indexOf("-2012") >= 0 && WR.rtDead()) {
            // wr_rt 已被服务器判死，续期无路，引导扫码重登后重试进详情
            screen_msg("登录已过期", "点按屏幕扫码登录");
            wait_tap(60000);
            if (do_qr_login()) open_book_detail(shelf_idx);
            else show_shelf();
            return;
        }
        screen_msg("目录获取失败", err);
        if (g_touch_q) xQueueReset(g_touch_q);
        return;
    }
    Serial.printf("[详情] 《%s》 %d 章 评论 %d 条 (加载耗时 %lu ms)\n", b.title.c_str(), g_chapters.size(), g_reviews.size(), millis() - t0);
    render_book_detail();
    Serial.printf("[详情] 渲染总耗时 %lu ms\n", millis() - t0);
}

// ---------- 打开书 / 章 ----------
static void open_chapter(int ch_idx, int page = 0);

// 正文获取失败处理页：显示原因，点按=重试，顶部=返回详情/书架；30s 无操作视为返回
static bool chapter_fail_wait(const String& err) {
    String hint = err.indexOf("HTTP -1") >= 0 || err.indexOf("请求失败") >= 0 ? "网络连接失败，检查 WiFi 或稍后再试"
                : err.indexOf("2012") >= 0 ? "登录过期，返回后点右上角登录重扫"
                : "可能被风控，稍后再试";
    canvas.fillSprite(TFT_WHITE);
    drawUIBold("正文获取失败", 24, 140);
    drawUI(truncate_px(err, 440), 24, 240);
    drawUI(hint, 24, 320);
    canvas.drawFastHLine(16, 380, SCREEN_W - 32, TFT_BLACK);
    drawUI("点按屏幕 = 重试", 24, 430);
    drawUI("点顶部 = 返回", 24, 500);
    epd_flush(epd_mode_t::epd_quality);
    if (g_touch_q) xQueueReset(g_touch_q);
    TouchPoint pt;
    if (!g_touch_q || xQueueReceive(g_touch_q, &pt, pdMS_TO_TICKS(30000)) != pdTRUE) return false;
    return pt.y >= 70; // 中下部=重试，顶部=返回
}

// ---------- v2.3 精准到段双向同步（Unicode 字符偏移 + 全章去空格摘要匹配 + 后台非阻塞拉取） ----------
static int utf8_char_count(const String& s, int max_bytes) {
    int lim = min(max_bytes, (int)s.length());
    int cnt = 0;
    const uint8_t* p = (const uint8_t*)s.c_str();
    for (int i = 0; i < lim; i++) {
        if ((p[i] & 0xC0) != 0x80) cnt++;
    }
    return cnt;
}

static String strip_ws_for_match(const String& s) {
    String out;
    out.reserve(s.length());
    for (size_t i = 0; i < s.length(); i++) {
        uint8_t c = (uint8_t)s[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        // 跳过全角空格 U+3000 (E3 80 80)
        if (c == 0xE3 && i + 2 < s.length() && (uint8_t)s[i + 1] == 0x80 && (uint8_t)s[i + 2] == 0x80) {
            i += 2;
            continue;
        }
        out += (char)c;
    }
    return out;
}

static void get_cloud_chapter_and_offset(int ch_idx, int local_off, String& out_uid, int& out_cidx, int& out_off) {
    if (g_chapters.empty()) { out_uid = ""; out_cidx = 0; out_off = max(0, local_off); return; }
    int idx = constrain(ch_idx, 0, (int)g_chapters.size() - 1);
    const ChapterEntry& ch = g_chapters[idx];
    if (ch.cloudUid.length()) {
        out_uid = ch.cloudUid.c_str();
        out_cidx = ch.cloudIdx;
        out_off = max(0, ch.cloudBaseOff + max(0, local_off));
    } else {
        out_uid = ch.chapterUid.c_str();
        out_cidx = ch.chapterIdx;
        out_off = max(0, local_off);
    }
}

static int find_cloud_chapter_idx(const weread_api::CloudProgress& cp) {
    if (cp.chapterUid.length()) {
        for (int i = 0; i < (int)g_chapters.size(); i++) {
            if (g_chapters[i].chapterUid == cp.chapterUid) return i;
        }
    }
    // 自动拆章 TXT 兼容：匹配原始 cloudUid（或 cloudIdx），按 chapterOffset / summary 定位子章
    int first_auto = -1, last_auto_by_off = -1;
    for (int i = 0; i < (int)g_chapters.size(); i++) {
        if (!g_chapters[i].cloudUid.length()) continue;
        bool match = (cp.chapterUid.length() && g_chapters[i].cloudUid == cp.chapterUid) ||
                     (!cp.chapterUid.length() && cp.chapterIdx > 0 && g_chapters[i].cloudIdx == cp.chapterIdx);
        if (!match) continue;
        if (first_auto < 0) first_auto = i;
        if (cp.chapterOffset > 0 && g_chapters[i].cloudBaseOff <= cp.chapterOffset) {
            last_auto_by_off = i;
        }
    }
    if (first_auto >= 0) {
        if (last_auto_by_off >= 0) return last_auto_by_off;
        // 云端 chapterOffset 为 0 时，从当前章向两侧交替扩展最多扫 30 个子章（绝不在主线程全盘扫 2000 个 SD 文件！）
        String clean_sm = strip_ws_for_match(cp.summary);
        if (clean_sm.length() >= 9 && g_cur_book.bookId.length()) {
            int kl = min((int)clean_sm.length(), 18);
            while (kl < (int)clean_sm.length() && ((uint8_t)clean_sm[kl] & 0xC0) == 0x80) kl++;
            String key = clean_sm.substring(0, kl);
            int total_ch = (int)g_chapters.size();
            int center = constrain(g_ch_idx, first_auto, total_ch - 1);
            int scanned = 0;
            for (int delta = 0; delta < total_ch && scanned < 30; delta++) {
                const int cands[2] = { center + delta, center - delta };
                for (int s = 0; s < (delta == 0 ? 1 : 2) && scanned < 30; s++) {
                    int i = cands[s];
                    if (i < first_auto || i >= total_ch) continue;
                    if (!g_chapters[i].cloudUid.length()) continue;
                    if (cp.chapterUid.length() && g_chapters[i].cloudUid != cp.chapterUid) continue;
                    scanned++;
                    std::vector<ContentBlock> tmp_blks;
                    if (!blocks_cache_load(g_cur_book.bookId, g_chapters[i].chapterUid, tmp_blks)) continue;
                    for (const auto& blk : tmp_blks) {
                        if (blk.is_image) continue;
                        if (strip_ws_for_match(blk.text).indexOf(key) >= 0) return i;
                    }
                }
            }
        }
        return first_auto;
    }
    if (cp.chapterIdx > 0) {
        for (int i = 0; i < (int)g_chapters.size(); i++) {
            if (g_chapters[i].chapterIdx == cp.chapterIdx) return i;
        }
        // 兜底：若 chapterIdx 刚好是 1-based 序号且在范围内
        if (cp.chapterIdx <= (int)g_chapters.size()) return cp.chapterIdx - 1;
    }
    return -1;
}

static int calc_page_chapter_offset(int p) {
    if (g_pages.empty() || p < 0 || p >= (int)g_pages.size()) return 0;
    Cursor c = g_pages[p];
    int total = 0;
    for (int i = 0; i < c.blk && i < (int)g_blocks.size(); i++) {
        if (!g_blocks[i].is_image) total += utf8_char_count(g_blocks[i].text, g_blocks[i].text.length());
    }
    if (c.blk >= 0 && c.blk < (int)g_blocks.size() && !g_blocks[c.blk].is_image) {
        total += utf8_char_count(g_blocks[c.blk].text, c.off);
    }
    return total;
}

// 计算当前页起始位置在章内的 Unicode 字符偏移（与微信读书 chapterOffset 单位严格一致）
static int calc_current_chapter_offset() {
    return calc_page_chapter_offset(g_page);
}

// 跨 ContentBlock 提取当前页开头约 66 字节有效正文摘要（避免块边界/短标题导致摘要过短）
static String get_current_page_summary() {
    if (g_pages.empty() || g_page < 0 || g_page >= (int)g_pages.size()) return "";
    Cursor c = g_pages[g_page];
    String out;
    out.reserve(76);
    bool last_space = true; // 跳过开头空白
    for (int i = c.blk; i < (int)g_blocks.size() && (int)out.length() < 66; i++) {
        if (g_blocks[i].is_image) continue;
        int start = (i == c.blk) ? c.off : 0;
        const String& txt = g_blocks[i].text;
        int blen = (int)txt.length();
        for (int pos = start; pos < blen && (int)out.length() < 66; ) {
            uint8_t ch = (uint8_t)txt[pos];
            if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
                if (!last_space && out.length() > 0) { out += ' '; last_space = true; }
                pos++;
                continue;
            }
            // 跳过全角空格 U+3000 (E3 80 80)
            if (ch == 0xE3 && pos + 2 < blen && (uint8_t)txt[pos + 1] == 0x80 && (uint8_t)txt[pos + 2] == 0x80) {
                if (!last_space && out.length() > 0) { out += ' '; last_space = true; }
                pos += 3;
                continue;
            }
            int clen = 1;
            if ((ch & 0xE0) == 0xC0) clen = 2;
            else if ((ch & 0xF0) == 0xE0) clen = 3;
            else if ((ch & 0xF8) == 0xF0) clen = 4;
            if (pos + clen > blen) break;
            if ((int)out.length() + clen > 66 && out.length() > 0) { i = (int)g_blocks.size(); break; }
            for (int k = 0; k < clen; k++) out += txt[pos + k];
            last_space = false;
            pos += clen;
        }
        if (!last_space && out.length() > 0 && (int)out.length() < 66) { out += ' '; last_space = true; }
    }
    out.trim();
    return out;
}

static String get_page_text_slice(int p) {
    if (p < 0 || p >= (int)g_pages.size()) return "";
    Cursor c1 = g_pages[p];
    Cursor c2 = (p + 1 < (int)g_pages.size()) ? g_pages[p + 1] : Cursor{ (int)g_blocks.size(), 0 };
    String out;
    for (int b = c1.blk; b <= c2.blk && b < (int)g_blocks.size(); b++) {
        if (g_blocks[b].is_image) continue;
        int s = (b == c1.blk) ? c1.off : 0;
        int e = (b == c2.blk) ? c2.off : (int)g_blocks[b].text.length();
        if (s < e) out += g_blocks[b].text.substring(s, e);
    }
    return out;
}

// UTF-8 字符边界安全子串 [start_byte, start_byte + want_bytes)
static String utf8_slice_at(const String& s, int start_byte, int want_bytes) {
    int len = (int)s.length();
    if (start_byte >= len || want_bytes <= 0) return "";
    int st = start_byte;
    while (st < len && ((uint8_t)s[st] & 0xC0) == 0x80) st++;
    int ed = min(len, st + want_bytes);
    while (ed < len && ((uint8_t)s[ed] & 0xC0) == 0x80) ed++;
    if (ed <= st) return "";
    return s.substring(st, ed);
}

static int find_page_for_chapter_offset(int target_off, const String& summary, bool* matched_by_summary = nullptr) {
    if (matched_by_summary) *matched_by_summary = false;
    if (g_pages.empty()) return 0;

    // 1. 优先用去空格摘要在相邻两页拼接窗口中做多滑窗精确匹配（彻底解决跨页断句与开头差异）
    String clean_sm = strip_ws_for_match(summary);
    if (clean_sm.length() >= 9) {
        std::vector<String> keys;
        auto add_key = [&](const String& k) {
            if (k.length() < 9) return;
            for (const auto& ex : keys) if (ex == k) return;
            keys.push_back(k);
        };
        int sm_len = (int)clean_sm.length();
        if (sm_len >= 24) {
            add_key(utf8_slice_at(clean_sm, 0, 24));
            if (sm_len >= 36) add_key(utf8_slice_at(clean_sm, sm_len / 3, 24));
        }
        if (sm_len >= 15) {
            add_key(utf8_slice_at(clean_sm, 0, 15));
            if (sm_len >= 24) add_key(utf8_slice_at(clean_sm, sm_len / 3, 15));
        }
        add_key(utf8_slice_at(clean_sm, 0, min(sm_len, 12)));

        // v3.17: 单遍扫描整章每页并同时匹配全部滑窗候选（相比 5 遍扫描耗时直降 80%，超大单章同步瞬间无感！）
        int npages = (int)g_pages.size();
        int nkeys = (int)keys.size();
        std::vector<int> best_p(nkeys, -1);
        std::vector<int> best_dist(nkeys, 0x7fffffff);
        String cur_clean = strip_ws_for_match(get_page_text_slice(0));
        for (int p = 0; p < npages; p++) {
            String nxt_clean = (p + 1 < npages) ? strip_ws_for_match(get_page_text_slice(p + 1)) : "";
            String win = cur_clean;
            if (nxt_clean.length()) {
                win += utf8_slice_at(nxt_clean, 0, min((int)nxt_clean.length(), 160));
            }
            int cur_len = (int)cur_clean.length();
            int page_off = -1;
            for (int k = 0; k < nkeys; k++) {
                if (best_p[k] >= 0 && target_off <= 0) continue; // 无偏移参考时已命中首处则跳过
                int hit = win.indexOf(keys[k]);
                if (hit >= 0 && hit < cur_len) {
                    if (target_off > 0) {
                        if (page_off < 0) page_off = calc_page_chapter_offset(p);
                        int dist = abs(page_off - target_off);
                        if (best_p[k] < 0 || dist < best_dist[k]) { best_p[k] = p; best_dist[k] = dist; }
                    } else {
                        best_p[k] = p;
                    }
                }
            }
            if (best_p[0] >= 0 && target_off <= 0) break; // 最强滑窗已命中且无需比对距离，提前结束
            cur_clean = std::move(nxt_clean);
        }
        for (int k = 0; k < nkeys; k++) {
            if (best_p[k] >= 0) {
                if (matched_by_summary) *matched_by_summary = true;
                Serial.printf("[同步] 摘要跨页精确命中第 %d/%d 页 (keyIdx=%d keyLen=%d)\n",
                              best_p[k] + 1, npages, k, (int)keys[k].length());
                return best_p[k];
            }
        }
    }

    // 2. 回退用 Unicode 字符偏移定位
    if (target_off <= 0) return 0;
    int best_p = 0;
    for (int p = 0; p < (int)g_pages.size(); p++) {
        int acc = calc_page_chapter_offset(p);
        if (acc <= target_off) best_p = p;
        else break;
    }
    return best_p;
}

static bool ensure_wifi_short_connect(bool& opened_by_sync) {
    opened_by_sync = false;
    if (wifi_acquire(3500)) {
        opened_by_sync = true; // 由调用方通过 wifi_release() 安全释放引用计数
        return true;
    }
    return false;
}

// 底部清晰同步进度条（局部刷新 y=932..954，绝不闪动正文，纯黑框+黑填充，0=清除恢复底栏）
static void draw_sync_bottom_bar(int pct) {
    bool dark = g_v2.dark_mode && (g_screen == SCR_READING);
    uint16_t bg = dark ? COL_V2_BLACK : COL_V2_WHITE;
    uint16_t fg = dark ? COL_V2_WHITE : COL_V2_BLACK;
    int bx = 28, by = SCREEN_H - 26, bw = SCREEN_W - 56, bh = 14;
    M5.Display.setEpdMode(epd_mode_t::epd_fast);
    while (M5.Display.displayBusy()) delay(1);
    if (pct <= 0) {
        M5.Display.fillRect(bx - 2, by - 2, bw + 4, bh + 4, bg);
        // 恢复阅读页底部的 3px 全宽整书阅读进度条（v3.12: 同步修复此处仍用章节页码比例的遗漏）
        if (g_screen == SCR_READING && !g_pages.empty() && !g_chapters.empty()) {
            uint16_t track_bg = dark ? COL_V2_DARK_TRACK : COL_V2_LIGHT_GRAY;
            M5.Display.fillRect(28, SCREEN_H - 18, bw, 3, track_bg);
            float ch_frac = (float)(g_page + 1) / (float)g_pages.size();
            float ratio = constrain(((float)g_ch_idx + ch_frac) / (float)g_chapters.size(), 0.0f, 1.0f);
            int fw = (ratio > 0.0f) ? min(bw, max(4, (int)(bw * ratio + 0.5f))) : 0;
            M5.Display.fillRect(28, SCREEN_H - 18, fw, 3, fg);
        }
        M5.Display.display(bx - 2, by - 2, bw + 4, bh + 4);
        return;
    }
    int fw = max(12, (bw - 4) * constrain(pct, 0, 100) / 100);
    M5.Display.fillRoundRect(bx, by, bw, bh, 7, bg);
    M5.Display.drawRoundRect(bx, by, bw, bh, 7, fg);
    M5.Display.drawRoundRect(bx + 1, by + 1, bw - 2, bh - 2, 6, fg);
    M5.Display.fillRoundRect(bx + 2, by + 2, fw, bh - 4, 5, fg);
    M5.Display.display(bx - 2, by - 2, bw + 4, bh + 4);
}

// v3.0: 云端进度同步已并入 Core 0 唯一网络大管家 NetActor 的高优指令队列 g_net_hi_q
static void start_bg_pull_sync(const String& bookId) {
    if (!bookId.length() || !g_net_hi_q) return;
    if (WR.wifi_list.empty() && WR.wifi_ssid.isEmpty()) return;
    NetHiCmd cmd{};
    cmd.type = NET_HI_PULL_SYNC;
    strlcpy(cmd.bookId, bookId.c_str(), sizeof(cmd.bookId));
    xQueueSend(g_net_hi_q, &cmd, 0);
}

static void apply_bg_pull_sync_if_ready() {
    // 实时把后台同步进度映射到底部 14px 进度条（主线程安全绘制）
    int cur_pct = g_bg_sync_pct;
    if (cur_pct != g_bg_sync_drawn_pct) {
        g_bg_sync_drawn_pct = cur_pct;
        if (g_screen == SCR_READING && !g_reader_menu_open) {
            draw_sync_bottom_bar(cur_pct);
        }
    }
    if (!g_bg_sync_ready) return;
    String sync_book;
    weread_api::CloudProgress cp;
    if (g_stat_mtx) {
        if (xSemaphoreTake(g_stat_mtx, pdMS_TO_TICKS(20)) != pdTRUE) return; // 短超时不卡 UI，下帧再消费
        if (!g_bg_sync_ready) { xSemaphoreGive(g_stat_mtx); return; }
        g_bg_sync_ready = false;
        sync_book = g_bg_sync_book;
        cp = g_bg_sync_cp;
        xSemaphoreGive(g_stat_mtx);
    } else {
        g_bg_sync_ready = false;
        sync_book = g_bg_sync_book;
        cp = g_bg_sync_cp;
    }

    if (g_screen == SCR_READING && g_cur_book.bookId == sync_book && !g_chapters.empty()) {
        int cloud_ch_idx = find_cloud_chapter_idx(cp);
        int local_ch_off = calc_current_chapter_offset();
        int rel_cloud_off = (cloud_ch_idx >= 0) ? max(0, cp.chapterOffset - g_chapters[cloud_ch_idx].cloudBaseOff) : cp.chapterOffset;
        bool summary_hit = false;
        int cloud_p = (cloud_ch_idx == g_ch_idx) ? find_page_for_chapter_offset(rel_cloud_off, cp.summary, &summary_hit) : -1;

        bool same_pos = (cloud_ch_idx == g_ch_idx) && (cloud_p == g_page);
        bool cloud_wins = false;
        bool local_wins = false;
        if (!same_pos) {
            if (cloud_ch_idx < 0) {
                local_wins = true;
            } else if (cp.updateTime > 1700000000L && g_local_prog_ts > 1700000000L && abs(cp.updateTime - g_local_prog_ts) > 5) {
                if (cp.updateTime > g_local_prog_ts + 5) cloud_wins = true;
                else local_wins = true;
            } else {
                if (cloud_ch_idx > g_ch_idx) cloud_wins = true;
                else if (cloud_ch_idx < g_ch_idx) local_wins = true;
                else if (cloud_p > g_page || (!summary_hit && rel_cloud_off > local_ch_off + 20)) cloud_wins = true;
                else if (g_page > cloud_p || (!summary_hit && local_ch_off > rel_cloud_off + 20)) local_wins = true;
            }
        }

        if (cloud_wins) {
            Serial.printf("[同步线程] 云端更新/领先 (云端 ch=%d off=%d ts=%ld -> 本地 ch=%d page=%d off=%d ts=%ld)，无感跟进\n",
                          cloud_ch_idx + 1, cp.chapterOffset, cp.updateTime, g_ch_idx + 1, g_page + 1, local_ch_off, g_local_prog_ts);
            g_cur_book.progressChapterUid = cp.chapterUid;
            g_cur_book.progress = cp.progress;
            if (cloud_ch_idx != g_ch_idx) {
                open_chapter(cloud_ch_idx, 0);
                rel_cloud_off = max(0, cp.chapterOffset - g_chapters[g_ch_idx].cloudBaseOff);
            }
            int target_p = find_page_for_chapter_offset(rel_cloud_off, cp.summary);
            if (target_p != g_page) {
                g_page = constrain(target_p, 0, max(0, (int)g_pages.size() - 1));
                invalidate_prerender();
                render_page(epd_mode_t::epd_fast, true);
            }
            g_pending_sync = false;
            g_local_prog_ts = max(cp.updateTime, (long)time(nullptr));
            g_last_progsave_ms = 0;
            progress_save_local(g_cur_book.bookId, g_ch_idx, g_page);
            // v3.18: 跳页重绘后补完 100% 进度条收尾并恢复 3px 底栏，保持视觉反馈一致
            if (g_screen == SCR_READING && !g_reader_menu_open) {
                draw_sync_bottom_bar(100);
                delay(250);
                draw_sync_bottom_bar(0);
            }
        } else {
            if (local_wins) {
                Serial.printf("[同步线程] 本地更新/领先 (本地 ch=%d page=%d off=%d ts=%ld -> 云端 ch=%d off=%d ts=%ld)，异步精准推送至手机\n",
                              g_ch_idx + 1, g_page + 1, local_ch_off, g_local_prog_ts, cloud_ch_idx + 1, cp.chapterOffset, cp.updateTime);
                maybe_upload_progress(true);
            } else {
                Serial.printf("[同步线程] 两端进度已一致 (ch=%d page=%d)\n", g_ch_idx + 1, g_page + 1);
            }
            if (g_screen == SCR_READING && !g_reader_menu_open) {
                draw_sync_bottom_bar(100);
                delay(350);
                draw_sync_bottom_bar(0);
            }
        }
    }
    g_bg_sync_pct = 0;
    g_bg_sync_drawn_pct = 0;
}

// 双向智能同步：先查云端进度，进度只进不退绝不覆盖手机；同步完若在阅读中立即断 WiFi 省电
static void sync_with_cloud(bool is_push, bool allow_wifi_connect, bool show_ui_bar) {
    if (!g_cur_book.bookId.length() || g_chapters.empty()) return;
    bool show_bar = show_ui_bar && (g_screen == SCR_READING && !g_reader_menu_open);
    if (show_bar) draw_sync_bottom_bar(20);
    bool opened_wifi = false;
    if (WiFi.status() != WL_CONNECTED) {
        if (!allow_wifi_connect || !ensure_wifi_short_connect(opened_wifi)) {
            if (is_push) g_pending_sync = true; // 离线看书打脏标记，回家补推
            if (show_bar) draw_sync_bottom_bar(0);
            return;
        }
    }
    if (show_bar) draw_sync_bottom_bar(60);

    net_lock();
    weread_api::CloudProgress cp;
    String err;
    bool got_cloud = weread_api::getBookProgress(g_cur_book.bookId, cp, err);
    int cloud_ch_idx = got_cloud ? find_cloud_chapter_idx(cp) : -1;

    int local_ch_off = calc_current_chapter_offset();
    int rel_cloud_off = (cloud_ch_idx >= 0) ? max(0, cp.chapterOffset - g_chapters[cloud_ch_idx].cloudBaseOff) : cp.chapterOffset;
    bool summary_hit = false;
    int cloud_p = (cloud_ch_idx == g_ch_idx) ? find_page_for_chapter_offset(rel_cloud_off, cp.summary, &summary_hit) : -1;

    bool same_pos = (cloud_ch_idx == g_ch_idx) && (cloud_p == g_page);
    bool cloud_wins = false;
    bool local_wins = false;
    if (!same_pos) {
        if (cloud_ch_idx >= 0) {
            if (cp.updateTime > 1700000000L && g_local_prog_ts > 1700000000L && abs(cp.updateTime - g_local_prog_ts) > 5) {
                if (cp.updateTime > g_local_prog_ts + 5) cloud_wins = true;
                else local_wins = true;
            } else {
                if (cloud_ch_idx > g_ch_idx) cloud_wins = true;
                else if (cloud_ch_idx < g_ch_idx) local_wins = true;
                else if (cloud_p > g_page || (!summary_hit && rel_cloud_off > local_ch_off + 20)) cloud_wins = true;
                else if (g_page > cloud_p || (!summary_hit && local_ch_off > rel_cloud_off + 20)) local_wins = true;
            }
        } else if (is_push) {
            local_wins = true;
        }
    }

    if (cloud_wins) {
        // 云端更新/领先 → 电纸书主动跟进跳转！
        Serial.printf("[同步] 云端更新/领先 (云端 ch=%d off=%d ts=%ld -> 本地 ch=%d page=%d off=%d ts=%ld)，跳转跟进\n",
                      cloud_ch_idx + 1, cp.chapterOffset, cp.updateTime, g_ch_idx + 1, g_page + 1, local_ch_off, g_local_prog_ts);
        g_cur_book.progressChapterUid = cp.chapterUid;
        g_cur_book.progress = cp.progress;
        net_unlock();
        if (g_screen == SCR_READING) {
            if (cloud_ch_idx != g_ch_idx) {
                open_chapter(cloud_ch_idx, 0);
                rel_cloud_off = max(0, cp.chapterOffset - g_chapters[g_ch_idx].cloudBaseOff);
            }
            int target_p = find_page_for_chapter_offset(rel_cloud_off, cp.summary);
            if (target_p != g_page) {
                g_page = constrain(target_p, 0, max(0, (int)g_pages.size() - 1));
                invalidate_prerender();
                render_page(epd_mode_t::epd_fast, true);
            }
            g_pending_sync = false;
            g_local_prog_ts = max(cp.updateTime, (long)time(nullptr));
            g_last_progsave_ms = 0;
            progress_save_local(g_cur_book.bookId, g_ch_idx, g_page);
        }
    } else if ((is_push || g_pending_sync) && (local_wins || !got_cloud)) {
        // 本地更新/领先 → 精确上传真实云端 chapterUid + chapterOffset + summary
        if ((long)time(nullptr) < 1700000000L) v2_rtc_sync_from_ntp();
        String cloud_uid;
        int cloud_cidx = 0, cloud_off = 0;
        get_cloud_chapter_and_offset(g_ch_idx, local_ch_off, cloud_uid, cloud_cidx, cloud_off);
        int book_pct = (int)((long)(g_ch_idx + 1) * 100 / max(1, (int)g_chapters.size()));
        String sm = get_current_page_summary();
        if (weread_api::uploadProgress(g_cur_book.bookId, cloud_uid, cloud_cidx, book_pct, err, cloud_off, sm)) {
            Serial.printf("[同步] 已精准推送至微信读书: uid=%s ch=%d off=%d (%d%%)\n", cloud_uid.c_str(), g_ch_idx + 1, cloud_off, book_pct);
            g_cur_book.progress = book_pct;
            g_cur_book.progressChapterUid = cloud_uid;
            g_pending_sync = false;
        } else {
            Serial.println("[同步] 推送失败: " + err);
            g_pending_sync = true;
        }
        net_unlock();
    } else {
        Serial.println("[同步] 两端进度已一致，无需操作");
        g_pending_sync = false;
        net_unlock();
    }

    if (show_bar) {
        draw_sync_bottom_bar(100);
        delay(350);
        draw_sync_bottom_bar(0);
    }
    if (WiFi.status() == WL_CONNECTED) v2_rtc_sync_from_ntp(); // 同步完成后再校准时钟（10分钟内自动跳过）
    // 按需短连省电：阅读中同步完成且本章已缓存时，立即断 Wi-Fi 射频
    if (opened_wifi && g_screen == SCR_READING) {
        wifi_release(true);
    } else if (opened_wifi) {
        wifi_release(false);
    }
}

// v3.4 极速秒开继续阅读：零阻塞直接从本地进度秒进阅读页（<0.4s），云端最新进度交给 Core 0 NetActor 高优队列后台无感跟进！
static void continue_reading() {
    if (!g_cur_book.bookId.length() || g_chapters.empty()) return;
    BookEntry& b = g_cur_book;
    int ch_idx = 0, page = 0;
    int loc_ch = 0, loc_page = 0;
    long loc_ts = 0;
    bool has_loc = progress_load_local(b.bookId, loc_ch, loc_page, &loc_ts);
    g_local_prog_ts = loc_ts;

    int srv_ch = -1;
    if (b.progressChapterUid.length()) {
        for (int i = 0; i < (int)g_chapters.size(); i++)
            if (g_chapters[i].chapterUid == b.progressChapterUid || g_chapters[i].cloudUid == b.progressChapterUid) { srv_ch = i; break; }
    }

    if (has_loc && (srv_ch < 0 || loc_ch >= srv_ch)) {
        ch_idx = loc_ch;
        page = loc_page;
    } else if (srv_ch >= 0) {
        ch_idx = srv_ch;
        page = 0;
    }

    ch_idx = constrain(ch_idx, 0, (int)g_chapters.size() - 1);
    Serial.printf("[继续阅读] 秒开 ch=%d page=%d，后台静默同步云端最新进度\n", ch_idx + 1, page + 1);
    open_chapter(ch_idx, page);
    g_local_prog_ts = loc_ts;
    g_pending_sync = false;
    start_bg_pull_sync(b.bookId); // 交由 Core 0 NetActor 高优队列后台拉手机最新进度，绝不卡开书！
}

// 下载进度屏（含进度条），异步推送不阻塞
static void draw_download_progress(const String& title, int done, int total, int fetched) {
    canvas.fillSprite(TFT_WHITE);
    drawUI("下载整本", 24, 60);
    drawUI(truncate_px(title, 440), 24, 150);
    drawUI(String("进度 ") + done + "/" + total + (fetched ? String(" (新 ") + fetched + ")" : ""), 24, 240);
    // 进度条
    int bw = SCREEN_W - 48;
    canvas.drawRect(24, 300, bw, 26, TFT_BLACK);
    if (total > 0) canvas.fillRect(26, 302, (int)((long)(bw - 4) * done / total), 22, TFT_BLACK);
    drawUI("点按屏幕取消", 24, 390);
    epd_flush_async(epd_mode_t::epd_fast);
}

// ---------- v2.6 自动解析未分章 TXT 目录（手机导入 TXT 后微信读书若未分章，下载完自动按中文章节标题提取目录） ----------
static bool is_txt_chapter_heading(const String& raw) {
    String s = raw;
    s.trim();
    if (s.length() < 4 || s.length() > 72) return false;
    // 1. 常见特殊章节名
    if (s.startsWith("楔子") || s.startsWith("序章") || s.startsWith("序言") ||
        s.startsWith("引子") || s.startsWith("尾声") || s.startsWith("番外") ||
        s.startsWith("Chapter ") || s.startsWith("CHAPTER ")) {
        return true;
    }
    // 2. 标准中文章节：第 [数字/汉字数字] 章/回/节/卷/集/部/篇
    if (s.startsWith("第")) {
        const char* p = s.c_str() + 3; // 跳过 "第" (3 bytes UTF-8)
        int num_chars = 0;
        while (*p && num_chars < 12) {
            if (*p >= '0' && *p <= '9') { p++; num_chars++; continue; }
            // 常见汉字数字 UTF-8
            static const char* CN_NUMS[] = { "零","一","二","三","四","五","六","七","八","九","十","百","千","万","两","〇" };
            bool matched = false;
            for (auto cn : CN_NUMS) {
                if (strncmp(p, cn, 3) == 0) { p += 3; num_chars++; matched = true; break; }
            }
            if (!matched) break;
        }
        if (num_chars > 0) {
            static const char* UNITS[] = { "章","回","节","卷","集","部","篇" };
            for (auto u : UNITS) {
                if (strncmp(p, u, 3) == 0) return true;
            }
        }
    }
    return false;
}

static bool auto_split_txt_chapters_if_needed(const String& bookId) {
    // 只有当云端返回章节数极少（<=3章，说明微信读书没把这本 TXT 拆开）时才介入兜底拆章
    if (g_chapters.empty() || g_chapters.size() > 3) return false;
    std::vector<ChapterEntry> new_chs;
    int split_idx = 0;

    for (size_t ci = 0; ci < g_chapters.size(); ci++) {
        std::vector<ContentBlock> blks;
        if (!blocks_cache_load(bookId, g_chapters[ci].chapterUid, blks)) continue;
        // 保留原始云端章节映射，确保拆章后双向同步仍能精准映射回云端 chapterUid + 字符偏移
        String orig_cloud_uid = g_chapters[ci].cloudUid.length() ? String(g_chapters[ci].cloudUid.c_str()) : String(g_chapters[ci].chapterUid.c_str());
        int orig_cloud_idx = g_chapters[ci].cloudUid.length() ? g_chapters[ci].cloudIdx : g_chapters[ci].chapterIdx;
        int orig_base_off = g_chapters[ci].cloudBaseOff;
        int running_chars = 0;
        int sub_start_chars = 0;
        // 把本大章的纯文本拼起来按行扫描标题
        String cur_title = g_chapters[ci].title;
        std::vector<ContentBlock> cur_blocks;
        String cur_buf;
        auto flush_sub = [&]() {
            cur_buf.trim();
            if (cur_buf.length()) {
                ContentBlock b; b.is_image = false; b.style = 0; b.text = cur_buf;
                cur_blocks.push_back(b);
                cur_buf = "";
            }
            if (!cur_blocks.empty()) {
                split_idx++;
                ChapterEntry ce;
                ce.chapterUid = "auto_" + String(split_idx);
                ce.title = cur_title.length() ? cur_title : ("第" + String(split_idx) + "章");
                ce.chapterIdx = split_idx;
                ce.cloudUid = orig_cloud_uid;
                ce.cloudIdx = orig_cloud_idx;
                ce.cloudBaseOff = orig_base_off + sub_start_chars;
                blocks_cache_save(bookId, ce.chapterUid, cur_blocks);
                new_chs.push_back(ce);
                cur_blocks.clear();
            }
        };

        for (auto& blk : blks) {
            if (blk.is_image) continue;
            int pos = 0, len = blk.text.length();
            while (pos < len) {
                int nl = blk.text.indexOf('\n', pos);
                if (nl < 0) nl = len;
                int line_chars = utf8_char_count(blk.text.substring(pos, nl), nl - pos) + ((nl < len) ? 1 : 0);
                String line = blk.text.substring(pos, nl);
                line.trim();
                if (is_txt_chapter_heading(line) && (cur_buf.length() > 120 || !cur_blocks.empty())) {
                    flush_sub();
                    sub_start_chars = running_chars;
                    cur_title = line;
                } else {
                    if (cur_buf.length() > 40000) {
                        ContentBlock b; b.is_image = false; b.style = 0; b.text = cur_buf;
                        cur_blocks.push_back(b);
                        cur_buf = "";
                    }
                    cur_buf += line;
                    cur_buf += '\n';
                }
                running_chars += line_chars;
                pos = nl + 1;
            }
        }
        flush_sub();
    }

    if (new_chs.size() >= 3) {
        g_chapters = new_chs;
        toc_cache_save(bookId, g_chapters, "txt");
        Serial.printf("[TXT目录] 自动解析提取出 %d 个章节！\n", (int)g_chapters.size());
        return true;
    }
    return false;
}

// 下载整本：v2.16 优先从当前阅读章节往后下载（先把后面要看的章秒缓存完，再补前面已看过的），点按随时取消
static void download_all() {
    if (!g_cur_book.bookId.length() || g_chapters.empty()) return;
    WifiLease lease;
    lease.acquire(4000);
    BookEntry& b = g_cur_book;
    int total = g_chapters.size(), done = 0, fetched = 0;
    int start_ch = 0, tmp_p = 0;
    progress_load_local(b.bookId, start_ch, tmp_p);
    start_ch = constrain(start_ch, 0, max(0, total - 1));
    unsigned long t0 = millis();
    draw_download_progress(b.title, 0, total, 0); // 立即显示，别让用户等
    for (int step = 0; step < total; step++) {
        int i = (start_ch + step) % total;
        // 取消检测（触摸任务在后台填充队列）
        // v0.2.8：点取消时置 g_net_cancel——进行中的 HTTP 请求完成后后续请求不再发起，
        // 最坏堵 1 个 HTTP 超时（20s）而不是整章 4 请求 × 2 层重试（数分钟）
        TouchPoint pt;
        if (g_touch_q && xQueuePeek(g_touch_q, &pt, 0)) {
            xQueueReceive(g_touch_q, &pt, 0);
            xQueueReset(g_touch_q);
            weread_api::g_net_cancel = true; // 通知网络层停止后续请求
            // v2.26: 修复原先未持锁却调用 net_unlock / 又漏释放 net_lock 导致整机永久死锁的 Bug！
            unsigned long wait0 = millis();
            while (millis() - wait0 < 25000) {
                delay(200);
                if (xSemaphoreTakeRecursive(g_net_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
                    xSemaphoreGiveRecursive(g_net_mtx);
                    break;
                }
            }
            weread_api::g_net_cancel = false;
            screen_msg("下载已取消", b.title, String("已完成 ") + done + "/" + total);
            render_book_detail();
            return;
        }
        ChapterEntry& ch = g_chapters[i];
        g_last_activity = millis(); // 下载期间保持活跃：防止完成后闲置计时器过期立即休眠
        if (blocks_cache_exists(b.bookId, ch.chapterUid)) { done++; }
        else {
            std::vector<ContentBlock> blocks;
            String err;
            net_lock();
            // v0.2.8：去掉外层整章重试（内层 request_retry 已够；外层重试是数分钟卡死的放大器）
            // 失败章节记入失败列表，整本下载完后统一报告，不再原地死等
            bool ok = weread_api::getChapterBlocks(b.bookId, ch, blocks, err);
            net_unlock();
            if (ok && !blocks.empty()) {
                blocks_cache_save(b.bookId, ch.chapterUid, blocks);
                done++; fetched++;
            } else {
                Serial.printf("[下载] 第%d章失败: %s\n", i + 1, err.c_str());
            }
        }
        // 每 3 章或每 1.2 秒刷新一次进度条，避免每章都等墨水屏刷新拖慢整本下载速度！
        static unsigned long last_dl_ui = 0;
        if (done == total || done % 3 == 0 || millis() - last_dl_ui > 1200) {
            last_dl_ui = millis();
            draw_download_progress(b.title, done, total, fetched);
        }
    }
    Serial.printf("[下载] 完成 %d/%d 新拉 %d 耗时 %lus\n", done, total, fetched, (millis() - t0) / 1000);
    if (done == total && total > 0) { // 全量完成才打标：部分完成不标（补漏时按钮还可用）
        bool extracted = auto_split_txt_chapters_if_needed(b.bookId);
        book_download_done_mark(b.bookId, g_chapters.size());
        Serial.println("[下载] 已标记 done.flag");
        if (extracted) {
            screen_msg("下载并提取目录完成", b.title, "已自动解析 " + String(g_chapters.size()) + " 章");
            delay(1200);
        } else {
            screen_msg("下载完成", b.title, String(done) + "/" + String(total) + " 章");
        }
    } else {
        screen_msg("下载完成", b.title, String(done) + "/" + String(total) + " 章");
    }
    lease.release(false);
    render_book_detail();
}

// 串口直读（跳过详情页）：N:C
static void open_book(int shelf_idx, int ch_idx_1based = 1) {
    BookEntry& b = g_shelf[shelf_idx];
    screen_msg("拉取目录...", b.title);
    String err;
    if (!fetch_toc(b.bookId, err)) {
        screen_msg("目录获取失败", err); Serial.println("[错误] 目录: " + err);
        if (g_touch_q) xQueueReset(g_touch_q);
        return;
    }
    g_book_idx = shelf_idx;
    g_cur_book = g_shelf[shelf_idx];
    Serial.printf("[目录] 《%s》 %d 章 format=%s\n", b.title.c_str(), g_chapters.size(), g_format.c_str());
    if (ch_idx_1based < 1 || ch_idx_1based > (int)g_chapters.size()) ch_idx_1based = 1;
    open_chapter(ch_idx_1based - 1);
}

// ---------- v2.18 侧键“按一下开机、再按一下关机” NVS 状态标记 ----------
static uint8_t nvs_get_was_running() {
    nvs_handle_t h;
    uint8_t v = 0;
    if (nvs_open("pwr", NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, "run", &v);
        nvs_close(h);
    }
    return v;
}
static void nvs_set_was_running(uint8_t v) {
    nvs_handle_t h;
    if (nvs_open("pwr", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "run", v);
        nvs_commit(h);
        nvs_close(h);
    }
}

// ---------- v2.12 优雅真关机（优先 TF 卡 /pic/poweroff_*.jpg，内置 3 张水墨/眠猫壁纸自动轮播 + 关机前同步） ----------
static void do_power_off() {
    Serial.println("[关机] 准备真关机，先清运行标记、同步进度并轮播关机壁纸...");
    nvs_set_was_running(0); // 标记已关机：下次按侧键将正常开机！
    g_pf5_paused = true;
    g_reader_menu_open = false;
    g_center_tap_pending = false;
    if (g_cur_book.bookId.length()) {
        g_last_progsave_ms = 0; // v3.21: 关机前强制落盘，绝不被 3s 节流跳过！
        progress_save_local(g_cur_book.bookId, g_ch_idx, g_page);
        if (g_pending_sync) sync_with_cloud(true, true, false); // 关机静默同步，不画底部条
    }
    if (WR.cookiesDirty()) { WR.saveCookiesToConfig(); WR.clearCookiesDirty(); }
    WiFi.disconnect(true, false);

    canvas.fillSprite(COL_V2_WHITE);
    String wall = v2_next_poweroff_image();
    int drawn = wall.length() ? img_render::draw(&canvas, wall, 0, 0, SCREEN_W, SCREEN_H) : 0;
    if (drawn <= 0) {
        // 使用内置 3 张 540x960 极简水墨/眠猫关机壁纸轮播（无需手动拷 TF 卡即可直接生效！）
        int idx = g_v2.poweroff_img_idx % 3;
        g_v2.poweroff_img_idx = (idx + 1) % 3;
        v2_settings_save();
        canvas.drawJpg(BUILTIN_POWEROFF_WALLS[idx], BUILTIN_POWEROFF_LENS[idx], 0, 0);
        Serial.printf("[关机壁纸] 使用内置轮播第 %d/3 张\n", idx + 1);
    }
    // 底部极简双线藏书票关机标签卡
    int cx = 110, cy = SCREEN_H - 90, cw = SCREEN_W - 220, ch = 56;
    canvas.fillRoundRect(cx, cy, cw, ch, 12, COL_V2_WHITE);
    canvas.drawRoundRect(cx, cy, cw, ch, 12, COL_V2_BLACK);
    canvas.drawRoundRect(cx + 3, cy + 3, cw - 6, ch - 6, 9, COL_V2_BLACK);
    String hint = "已关机 · 短按侧键开机";
    drawUI(hint, (SCREEN_W - textWidthUI(hint)) / 2, cy + 12);
    epd_flush(epd_mode_t::epd_quality);
    M5.Display.waitDisplay();
    delay(80);
    M5.Power.powerOff();
}

// ---------- v2.12 梦大同款「藏书票 Ex-Libris」优雅休眠书封（内置水墨书封零配置生效 + 静默同步 + 硬件双击唤醒） ----------
static void enter_sleep() {
    Serial.println("[睡眠] 瞬间进入休眠...");
    g_pf5_paused = true;
    g_reader_menu_open = false;
    g_center_tap_pending = false;

    // 1. 先立刻强制保存本地进度与 state.json，并 0 等待立即把藏书票锁屏画面刷上屏
    if (g_cur_book.bookId.length()) {
        g_last_progsave_ms = 0; // v3.21: 休眠前强制落盘，绝不被 3s 节流跳过！
        progress_save_local(g_cur_book.bookId, g_ch_idx, g_page);
        JsonDocument doc;
        doc["bookId"] = g_cur_book.bookId;
        doc["c"] = g_ch_idx;
        doc["p"] = g_page;
        doc["title"] = g_cur_book.title;
        doc["cover"] = g_cur_book.cover;
        doc["format"] = g_format;
        sd_atomic_write_json("/weread/state.json", doc);
    }

    canvas.fillSprite(COL_V2_WHITE);
    int drawn = 0;
    if (g_v2.custom_lock_img) {
        String wall = v2_find_custom_lock_image();
        if (wall.length()) {
            drawn = img_render::draw(&canvas, wall, 0, 0, SCREEN_W, SCREEN_H);
        }
    }
    if (drawn <= 0 && g_cur_book.bookId.length()) {
        BookEntry& b = g_cur_book;
        String cp = b.cover.length() ? img_render::cached(b.cover) : "";
        drawn = cp.length() ? img_render::draw(&canvas, cp, 0, 0, SCREEN_W, SCREEN_H - 180) : 0;
    }
    if (drawn <= 0) {
        String def_wall = v2_find_default_sleep_image();
        if (def_wall.length()) {
            drawn = img_render::draw(&canvas, def_wall, 0, 0, SCREEN_W, SCREEN_H);
        }
    }
    if (drawn <= 0) {
        // 直接绘制内置 540x960 水墨古籍书封（无需拷 TF 卡即刻生效！）
        canvas.drawJpg(WALL_SLEEP_DEFAULT, WALL_SLEEP_DEFAULT_LEN, 0, 0);
    }

    // 底部梦大风格「藏书票 Ex-Libris」双线留白书籍信息卡
    int card_x = 36, card_y = SCREEN_H - 216, card_w = SCREEN_W - 72, card_h = 184;
    canvas.fillRect(card_x, card_y, card_w, card_h, COL_V2_WHITE);
    canvas.drawRect(card_x, card_y, card_w, card_h, COL_V2_BLACK);
    canvas.drawRect(card_x + 1, card_y + 1, card_w - 2, card_h - 2, COL_V2_BLACK);
    canvas.drawRect(card_x + 6, card_y + 6, card_w - 12, card_h - 12, COL_V2_BLACK);

    String tag = "EX LIBRIS · 正在阅读";
    drawUIGray(tag, (SCREEN_W - textWidthUI(tag)) / 2, card_y + 18, 95);
    canvas.drawFastHLine(card_x + 48, card_y + 56, card_w - 96, COL_V2_LIGHT_GRAY);

    if (g_cur_book.bookId.length()) {
        String t = truncate_px(String("《") + g_cur_book.title.c_str() + "》", card_w - 40);
        drawUIBold(t, (SCREEN_W - textWidthUI(t)) / 2, card_y + 68);
        int book_pct = g_chapters.empty() ? g_cur_book.progress : (int)((long)(g_ch_idx + 1) * 100 / g_chapters.size());
        String sub = "第 " + String(g_ch_idx + 1) + " 章 · 已读 " + String(book_pct) + "%";
        drawUIGray(sub, (SCREEN_W - textWidthUI(sub)) / 2, card_y + 110, 95);
    }
    String hint = "双击屏幕唤醒";
    drawUI(hint, (SCREEN_W - textWidthUI(hint)) / 2, card_y + 144);

    epd_flush(epd_mode_t::epd_quality);
    M5.Display.waitDisplay();

    // 2. 屏幕已经锁好定格后，再静默做最后一次进度同步（不画底部进度条以免弄花锁屏封面！），推完立刻断 WiFi 进浅睡
    if (g_touch_q) xQueueReset(g_touch_q);
    if (g_cur_book.bookId.length() && g_pending_sync) {
        sync_with_cloud(true, true, false);
    }
    if (WR.cookiesDirty()) { WR.saveCookiesToConfig(); WR.clearCookiesDirty(); }
    WiFi.disconnect(true, false);

    // 若锁屏刚同步的那 2-3 秒里用户就已经点屏想唤醒了，直接取消休眠秒醒！
    {
        TouchPoint early_pt;
        if (g_touch_q && xQueueReceive(g_touch_q, &early_pt, 0) == pdTRUE) {
            Serial.println("[睡眠] 锁屏同步期间检测到触摸，直接取消休眠秒醒！");
            g_pf5_paused = false;
            M5.Display.wakeup();
            g_last_activity = millis();
            g_last_auto_turn_ms = millis();
            if (g_screen == SCR_READING && !g_pages.empty()) {
                invalidate_prerender();
                render_page(epd_mode_t::epd_fast, true);
            } else {
                show_shelf();
            }
            if (g_touch_q) xQueueReset(g_touch_q);
            return;
        }
    }

    // 等待双击休眠的手指完全抬起，避免立刻误唤醒
    unsigned long lift_t0 = millis();
    while (gpio_get_level(GPIO_NUM_48) == 0 && millis() - lift_t0 < 600) delay(15);
    delay(120);
    if (g_touch_q) xQueueReset(g_touch_q);

    // 3. 浅睡循环：每 1 小时静默唤醒一次测电量；满足 (1h且<30%) 或 (48h) 则彻底断电 powerOff
    //    注意：不单独调 M5.Display.sleep()，由 M5.Power.lightSleep 统一休眠外设并保持 GPIO48 触摸中断有效！
    int sleep_hours = 0;
    Serial.println("[睡眠] 进入浅睡（双击唤醒；每小时检查电量，满1h<30%或满48h彻底断电）");
    while (true) {
        M5.Power.lightSleep(3600ULL * 1000000ULL, true); // 1 小时定时唤醒 + GPIO48 触摸唤醒

        if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_TIMER) {
            sleep_hours++;
            int pct = M5.Power.getBatteryLevel();
            Serial.printf("[睡眠] 定时巡检: 已浅睡 %d 小时, 电量 %d%%\n", sleep_hours, pct);
            if ((sleep_hours >= 1 && pct >= 0 && pct < 30) || sleep_hours >= 48) {
                Serial.println("[睡眠] 达到真休眠条件，切换到轮播关机壁纸并执行彻底断电");
                do_power_off();
                return;
            }
            continue;
        }

        // v2.18 防误触双击唤醒：
        // 1) 必须先确认第一击手指彻底抬起（GPIO48 连续保持高电平 >= 60ms，过滤长按/口袋压屏/FT3267 60Hz 脉冲抖动）
        if (g_touch_q) xQueueReset(g_touch_q);
        unsigned long rel_deadline = millis() + 400;
        int high_streak = 0;
        while (millis() < rel_deadline) {
            if (gpio_get_level(GPIO_NUM_48) == 1) {
                high_streak += 10;
                if (high_streak >= 60) break;
            } else {
                high_streak = 0;
            }
            delay(10);
        }
        if (high_streak < 60) {
            Serial.println("[睡眠] 未检测到有效抬手（疑似压屏/误触），继续浅睡");
            continue;
        }
        if (g_touch_q) xQueueReset(g_touch_q);

        // 2) 收紧窗口至 500ms，要求第二击落在屏幕有效内区（排除边缘握持误触）并稳定按下
        unsigned long deadline = millis() + 500;
        bool double_tap = false;
        TouchPoint pt;
        while (millis() < deadline) {
            if (g_touch_q && xQueueReceive(g_touch_q, &pt, pdMS_TO_TICKS(15)) == pdTRUE) {
                if (pt.x >= 50 && pt.x <= SCREEN_W - 50 && pt.y >= 100 && pt.y <= SCREEN_H - 100) {
                    double_tap = true;
                    break;
                }
            }
        }
        if (double_tap) {
            Serial.println("[睡眠] 检测到有效内区双击，秒醒！");
            unsigned long rel2 = millis() + 400;
            while (gpio_get_level(GPIO_NUM_48) == 0 && millis() < rel2) delay(10);
            break;
        }
        Serial.println("[睡眠] 非有效双击，继续浅睡防误触");
    }

    // 4. 唤醒恢复：立刻显示原界面（秒开不等待），后台异步同步进度不卡触摸
    g_pf5_paused = false;
    M5.Display.wakeup();
    g_last_activity = millis();
    g_last_auto_turn_ms = millis();
    if (g_screen == SCR_READING && !g_pages.empty()) {
        invalidate_prerender();
        render_page(epd_mode_t::epd_quality, true);
        start_bg_pull_sync(g_cur_book.bookId); // 后台静默同步，完全不阻塞翻页
    } else {
        show_shelf();
    }
    if (g_touch_q) xQueueReset(g_touch_q);
}

// 休眠恢复：开机时若存在一次性标记 /weread/state.json，直接回到上次阅读页
static bool try_restore_reading() {
    if (!storage_sd_ok()) return false;
    File f = SD.open("/weread/state.json", "r");
    if (!f) return false;
    JsonDocument doc;
    DeserializationError e = deserializeJson(doc, f);
    f.close();
    // 不删标记：它随翻页持续重写，永远指向最近阅读位置（回书架时会显式删除）
    if (e) return false;
    String bid = doc["bookId"] | "";
    int c = doc["c"] | 0, p = doc["p"] | 0;
    if (!bid.length()) return false;

    // 书架已加载则找下标（预取/详情上下文用）；快速恢复时书架可能还没加载，不依赖它
    g_book_idx = -1;
    for (int i = 0; i < (int)g_shelf.size(); i++)
        if (g_shelf[i].bookId == bid) { g_book_idx = i; break; }

    // 恢复当前书上下文（字段全部来自 state.json，不依赖书架）
    g_cur_book.bookId = bid;
    g_cur_book.title  = doc["title"] | "";
    g_cur_book.cover  = doc["cover"] | "";
    g_format          = doc["format"] | "";
    if (g_book_idx >= 0) g_cur_book = g_shelf[g_book_idx]; // 书架有则用全量

    // 目录必须命中缓存，否则放弃（走正常书架流程）
    if (!toc_cache_load(bid, g_chapters, g_format)) {
        Serial.println("[睡眠] 目录无缓存，放弃快速恢复");
        g_cur_book.bookId = ""; // 重置，防"当前书=A、目录=B"错位
        g_book_idx = -1;
        return false;
    }
    c = constrain(c, 0, (int)g_chapters.size() - 1);
    long saved_ts = doc["ts"] | 0L;
    Serial.printf("[睡眠] 恢复《%s》ch=%d page=%d\n", g_cur_book.title.c_str(), c, p);
    open_chapter(c, p);
    g_local_prog_ts = saved_ts;
    g_pending_sync = false;
    if (g_screen == SCR_READING) {
        start_bg_pull_sync(g_cur_book.bookId); // 开机秒开后在后台静默核对云端进度，绝不卡住屏幕操作！
    }
    return g_screen == SCR_READING;
}

static void open_chapter(int ch_idx, int page) {
    unsigned long t0 = millis();
    if (!g_cur_book.bookId.length() || ch_idx < 0 || ch_idx >= (int)g_chapters.size()) return;
    invalidate_prerender();
    BookEntry& b = g_cur_book;
    ChapterEntry& ch = g_chapters[ch_idx];
    g_title = ch.title; // 提前设置：拉取进度屏要用（否则显示上一章的旧标题）

    // v2.26: 先无锁查 SD 缓存！命中时完全不碰 net_lock()，彻底消除翻章被 Core 0 后台下载阻塞的优先级反转！
    bool from_cache = blocks_cache_load(b.bookId, ch.chapterUid, g_blocks);
    bool opened_wifi_for_ch = false;
    if (from_cache) {
        Serial.printf("[缓存] 命中 %s_%s %d 块\n", b.bookId.c_str(), ch.chapterUid.c_str(), g_blocks.size());
    } else {
        screen_msg("拉取正文...", ch.title);
        if (WiFi.status() != WL_CONNECTED) {
            ensure_wifi_short_connect(opened_wifi_for_ch);
        }
        net_lock();
        String err;
        // v2.15: 去掉单章拉取期间的 4 次中间刷屏(每次耗时 250ms)，直接省下整整 1 秒！
        g_stage_ui_ok = false;
        bool ok = weread_api::getChapterBlocks(b.bookId, ch, g_blocks, err);
        if (!ok) {
            // e_0 偶发 sock 连接失败（实测重试即恢复）：等 2 秒自动重试一次再报错
            Serial.println("[正文] 首次失败，2s 后重试: " + err);
            delay(2000);
            ok = weread_api::getChapterBlocks(b.bookId, ch, g_blocks, err);
        }
        g_stage_ui_ok = false;
        if (!ok) {
            net_unlock();
            if (opened_wifi_for_ch) wifi_release(true); // v2.26: 修复直接 WiFi.disconnect 导致的引用计数泄漏
            Serial.println("[错误] 正文: " + err);
            // 失败页：点按=重试，顶部=返回（详情/书架）
            if (chapter_fail_wait(err)) { open_chapter(ch_idx, page); return; }
            if (g_chapters.size() && g_book_idx >= 0) render_book_detail();
            else show_shelf();
            return;
        }
        blocks_cache_save(b.bookId, ch.chapterUid, g_blocks);
        net_unlock();
    }
    if (opened_wifi_for_ch) {
        wifi_release(true);
    }

    g_ch_idx = ch_idx;
    g_title = ch.title;
    g_last_activity = millis(); // 拉取/预取可能耗时较长，完成后重置闲置计时
    Serial.printf("[正文] 《%s》%s %d 块%s\n", b.title.c_str(), ch.title.c_str(), g_blocks.size(),
                  from_cache ? "（缓存）" : "");
    paginate_current();
    // v3.13: page < 0 表示反翻上一章直接落到最后一页！
    g_page = (page < 0) ? max(0, (int)g_pages.size() - 1) : constrain(page, 0, max(0, (int)g_pages.size() - 1));
    g_fast_count = 0;
    g_screen = SCR_READING;
    Serial.printf("[分页] 共 %d 页，起始第 %d 页\n", g_pages.size(), g_page + 1);
    epd_mode_t ch_mode = (g_v2.refresh_mode == 3) ? epd_mode_t::epd_quality : epd_mode_t::epd_fast;
    render_page(ch_mode, false); // v3.14: 换章异步推屏 + 延迟预渲染 + 异步落盘，缓存命中时 <0.35s 秒换章！
    if (g_touch_q) xQueueReset(g_touch_q);
    g_pending_sync = true;
    { long now_ts = (long)time(nullptr); if (now_ts > 1700000000L) g_local_prog_ts = now_ts; }
    progress_mark_dirty();
    g_pending_sync = true; // v3.21: 换章/跳目录同样打同步脏标，保证随后休眠/关机必推云端！
    trigger_prefetch_next5(b.bookId, g_ch_idx);
    if (g_imgpre_q) xQueueOverwrite(g_imgpre_q, &g_ch_idx);
    Serial.printf("[换章总耗时] ch=%d 缓存=%d 耗时 %lu ms\n", ch_idx + 1, (int)from_cache, millis() - t0);
}

// ---------- 正文分页（图文混排，像素级；段首缩进两字符 + 段间距） ----------
// 把 g_blocks 切成页：记录每页起始游标（空行被 trim 不占行，与渲染逻辑一致）
static void paginate_current() {
    g_pages.clear();
    g_pages.push_back({0, 0});
    Cursor cur{0, 0};
    int y = 0, H = page_area_h(), max_w = page_max_w();
    int lh = read_line_h(), pg_gap = para_gap();
    while (cur.blk < (int)g_blocks.size()) {
        ContentBlock& b = g_blocks[cur.blk];
        if (b.is_image) {
            if (book_img_off(g_cur_book.bookId)) { cur.blk++; cur.off = 0; continue; } // 插图关闭：整块跳过
            int need = img_block_h(b.text) + lh / 2; // 图后间距
            if (y + need > H && y > 0) { // 放不下整块移下页
                g_pages.push_back({cur.blk, 0});
                y = 0;
                continue;
            }
            y += need;
            cur.blk++; cur.off = 0;
        } else {
            if (cur.off >= (int)b.text.length()) { cur.blk++; cur.off = 0; continue; }
            uint8_t st = b.style;
            int blh = (st == 1) ? lh * 2 : lh;          // h1 行高放大（2x 渲染）
            float wsc = (st == 1) ? 2.0f : 1.0f;         // h1 宽度倍率
            bool para = (st == 0) && is_para_start(b.text, cur.off); // 标题不做首行缩进
            int indent = para ? para_indent_w() : 0;
            int end = next_line_end(g_read_font, b.text, cur.off, max_w - indent, wsc);
            String line = b.text.substring(cur.off, end);
            line.trim();
            if (line.length()) {
                int need = blh + ((para && y > 0) ? pg_gap : 0); // 段首行额外加段间距（页首不加）
                if (y + need > H && y > 0) {
                    g_pages.push_back({cur.blk, cur.off});
                    y = 0;
                    continue; // 本行移下页，重新评估
                }
                y += need;
            }
            cur.off = end;
        }
    }
}

// ---------- v2 沉浸式阅读页绘制（支持绘制到 canvas 或 PSRAM 预渲染画布 next_canvas） ----------
static bool render_page_into(M5Canvas& dst, int page_idx, bool allow_net_img, bool& has_image_out) {
    has_image_out = false;
    if (g_pages.empty() || page_idx < 0 || page_idx >= (int)g_pages.size()) return false;

    bool dark = g_v2.dark_mode;
    uint16_t bg_col    = dark ? COL_V2_BLACK : COL_V2_WHITE;
    uint8_t  bg_g      = dark ? 0 : 255;
    uint8_t  sub_fg_g  = dark ? 195 : 68; // v2.20: 页眉页脚用深炭灰(#444444)，比纯黑正文柔和又不发淡
    uint16_t track_bg  = dark ? COL_V2_DARK_TRACK : COL_V2_LIGHT_GRAY;
    uint16_t track_fg  = dark ? COL_V2_WHITE : COL_V2_BLACK;

    dst.fillSprite(bg_col);

    // 极简顶栏（章节名中灰 + 右上状态栏，去掉死黑横线）
    drawTextToCanvas(dst, g_ui_font, truncate_px(g_title, 260), 28, 12, 1, sub_fg_g, bg_g, false);
    draw_status_icons_to(dst, 12, dark);

    int lh = read_line_h(), pg_gap = para_gap();
    int max_w = page_max_w();
    int H = 80 + page_area_h();
    int y = 74;

    int img_total = 0, img_no = 0;
    for (auto& b : g_blocks) if (b.is_image) img_total++;

    Cursor cur = g_pages[page_idx];
    while (cur.blk < (int)g_blocks.size()) {
        ContentBlock& b = g_blocks[cur.blk];
        if (b.is_image) {
            if (book_img_off(g_cur_book.bookId)) { cur.blk++; cur.off = 0; continue; }
            has_image_out = true;
            img_no++;
            String cp = img_render::cached(b.text);
            String p = cp;
            if (!cp.length()) {
                if (!allow_net_img) return false; // 预渲染阶段不阻塞下载图片
                drawTextToCanvas(dst, g_ui_font, String("下载插图 ") + img_no + "/" + img_total + "...",
                                 BODY_MARGIN, SCREEN_H - 56, 1, sub_fg_g, bg_g, false);
                epd_flush_async(epd_mode_t::epd_fast);
                TouchPoint pt;
                if (g_touch_q && xQueuePeek(g_touch_q, &pt, 0)) {
                    xQueueReset(g_touch_q);
                    screen_msg("已取消", g_cur_book.title, "点按重进");
                    return false;
                }
                p = resolve_img(b.text);
            }
            int h = 0;
            if (p.length()) {
                int iw, ih;
                if (img_render::size(p, iw, ih) && !cp.length() && allow_net_img) {
                    if (img_scaled_h(iw, ih) != IMG_EST_H) {
                        paginate_current();
                        g_page = constrain(g_page, 0, (int)g_pages.size() - 1);
                        return false;
                    }
                }
                h = img_render::draw(&dst, p, BODY_MARGIN, y, max_w, page_max_img_h());
            }
            if (h <= 0) {
                drawTextToCanvas(dst, g_ui_font, "[图片]", BODY_MARGIN, y, 1, sub_fg_g, bg_g, false);
                h = lh;
            }
            y += h + lh / 2;
            cur.blk++; cur.off = 0;
            if (y > SCREEN_H - 80) break;
        } else {
            if (cur.off >= (int)b.text.length()) { cur.blk++; cur.off = 0; continue; }
            uint8_t st = b.style;
            int blh = (st == 1) ? lh * 2 : lh;
            float wsc = (st == 1) ? 2.0f : 1.0f;
            bool para = (st == 0) && is_para_start(b.text, cur.off);
            int indent = para ? para_indent_w() : 0;
            int end = next_line_end(g_read_font, b.text, cur.off, max_w - indent, wsc);
            String line = b.text.substring(cur.off, end);
            line.trim();
            if (line.length()) {
                int need = blh + ((para && y > 74) ? pg_gap : 0);
                if (y + need > H && y > 74) break;
                if (para && y > 74) y += pg_gap;
                // 判断是否为段落末行（遇到换行符或块尾则不拉伸对齐，满行则启用两端对齐）
                bool is_para_end = (end >= (int)b.text.length()) || (end > 0 && b.text[end - 1] == '\n');
                if (st == 0 && !is_para_end) {
                    drawTextJustifiedToCanvas(dst, g_read_font, line, BODY_MARGIN + indent, y,
                                              max_w - indent, true, dark ? 255 : 0, dark ? 0 : 255, false);
                } else {
                    drawReadStyleTo(dst, line, BODY_MARGIN + indent, y, st, dark);
                }
                // v2.3: 1x1 纯黑/纯白点阵虚线（每 5px 一点）：视觉轻盈如浅灰笔记本底格，且任何刷新波形都绝不消失！
                if (g_v2.show_underline && st == 0) {
                    int uy = y + (g_read_font.loaded() ? g_read_font.fontHeight() : 32) + 5;
                    uint16_t ucol = dark ? COL_V2_WHITE : COL_V2_BLACK;
                    int x1 = BODY_MARGIN, x2 = SCREEN_W - BODY_MARGIN;
                    for (int ux = x1; ux < x2; ux += 5) {
                        dst.drawPixel(ux, uy, ucol);
                    }
                }
                y += blh;
            }
            cur.off = end;
        }
    }

    // v2.24 极简底栏：左下角整书阅读进度(%) + 右下角硬件 RTC 时间 + 整书全宽进度条（不再显示本章节页码）
    float book_ratio = 0.0f;
    if (!g_chapters.empty()) {
        float ch_frac = g_pages.empty() ? 1.0f : (float)(page_idx + 1) / (float)g_pages.size();
        book_ratio = ((float)g_ch_idx + ch_frac) / (float)g_chapters.size();
        if (book_ratio < 0.0f) book_ratio = 0.0f;
        if (book_ratio > 1.0f) book_ratio = 1.0f;
    }
    char pct_buf[24];
    snprintf(pct_buf, sizeof(pct_buf), "%.1f%%", book_ratio * 100.0f);
    drawTextToCanvas(dst, g_ui_font, String(pct_buf), 28, SCREEN_H - 56, 1, sub_fg_g, bg_g, false);

    String clk = v2_get_clock_hhmm();
    drawTextToCanvas(dst, g_ui_font, clk, SCREEN_W - 28 - textWidthUI(clk), SCREEN_H - 56, 1, sub_fg_g, bg_g, false);

    int bar_w = SCREEN_W - 56;
    dst.fillRect(28, SCREEN_H - 18, bar_w, 3, track_bg);
    int fw = (book_ratio > 0.0f) ? max(4, (int)(bar_w * book_ratio + 0.5f)) : 0;
    if (fw > bar_w) fw = bar_w;
    dst.fillRect(28, SCREEN_H - 18, fw, 3, track_fg);
    return true;
}

// 绘制沉浸阅读页的快捷菜单（点击屏幕中间呼出，纯白底 + 2px 黑边）
static void draw_reader_quick_menu() {
    if (!g_reader_menu_open) return;

    // 顶部返回栏（左「‹ 书架」，中书名，右「夜间/日间」+「全刷」）
    canvas.fillRect(0, 0, SCREEN_W, 72, COL_V2_WHITE);
    canvas.drawFastHLine(0, 71, SCREEN_W, COL_V2_BLACK);
    canvas.drawFastHLine(0, 72, SCREEN_W, COL_V2_BLACK);
    drawUIBold("‹ 书架", 24, 20);
    drawUIGray(truncate_px(g_cur_book.title, 180), 144, 20, 95);

    const char* dm_lbl = g_v2.dark_mode ? "日间" : "夜间";
    canvas.fillRoundRect(SCREEN_W - 198, 15, 84, 42, 21, COL_V2_BLACK);
    drawUIWhiteOnBlack(dm_lbl, SCREEN_W - 198 + (84 - textWidthUI(dm_lbl)) / 2, 20);

    canvas.fillRoundRect(SCREEN_W - 104, 15, 82, 42, 21, COL_V2_WHITE);
    canvas.drawRoundRect(SCREEN_W - 104, 15, 82, 42, 21, COL_V2_BLACK);
    drawUI("全刷", SCREEN_W - 104 + (82 - textWidthUI("全刷")) / 2, 20);

    // 底部快捷菜单卡
    int my = SCREEN_H - 244;
    canvas.fillRect(0, my, SCREEN_W, 244, COL_V2_WHITE);
    canvas.drawFastHLine(0, my, SCREEN_W, COL_V2_BLACK);
    canvas.drawFastHLine(0, my + 1, SCREEN_W, COL_V2_BLACK);

    // 第 1 行：上章 / 章节进度 / 下章
    canvas.drawRoundRect(24, my + 22, 108, 44, 22, COL_V2_MID_GRAY);
    drawUI("‹ 上章", 24 + (108 - textWidthUI("‹ 上章")) / 2, my + 28);

    int book_pct = g_chapters.empty() ? 0 : (int)((long)(g_ch_idx + 1) * 100 / g_chapters.size());
    String ch_s = "第 " + String(g_ch_idx + 1) + " 章 · " + String(book_pct) + "%";
    drawUIGray(ch_s, (SCREEN_W - textWidthUI(ch_s)) / 2, my + 28, 95);

    canvas.drawRoundRect(SCREEN_W - 132, my + 22, 108, 44, 22, COL_V2_MID_GRAY);
    drawUI("下章 ›", SCREEN_W - 132 + (108 - textWidthUI("下章 ›")) / 2, my + 28);

    canvas.drawFastHLine(24, my + 90, SCREEN_W - 48, COL_V2_LIGHT_GRAY);

    // 第 2 行：4 个大按钮（目录 / 版式 / 自动翻 / 设置）
    const char* labels[4] = { "目录", "版式", g_v2.auto_turn_sec > 0 ? "停翻" : "自动翻", "设置" };
    int bw = 110;
    int gap = (SCREEN_W - 48 - 4 * bw) / 3;
    for (int i = 0; i < 4; i++) {
        int bx = 24 + i * (bw + gap);
        int by = my + 118;
        bool active = (i == 2 && g_v2.auto_turn_sec > 0);
        if (active) {
            canvas.fillRoundRect(bx, by, bw, 76, 14, COL_V2_BLACK);
            drawUIWhiteOnBlack(labels[i], bx + (bw - textWidthUI(labels[i])) / 2, by + 22);
        } else {
            canvas.fillRoundRect(bx, by, bw, 76, 14, COL_V2_WHITE);
            canvas.drawRoundRect(bx, by, bw, 76, 14, COL_V2_MID_GRAY);
            drawUI(labels[i], bx + (bw - textWidthUI(labels[i])) / 2, by + 22);
        }
    }
}

// v2.19 右下角时间自动跳分局部刷新（仅刷右下角 124x40px，绝不闪动正文！）
static String g_last_drawn_hhmm;
static String g_prerender_hhmm;
static void prerender_next_page();

static void refresh_clock_corner_if_minute_changed() {
    if (g_screen != SCR_READING || g_reader_menu_open || g_pages.empty()) return;
    static unsigned long last_chk = 0;
    if (millis() - last_chk < 3000) return;
    last_chk = millis();

    String now_hm = v2_get_clock_hhmm();
    if (now_hm == "--:--" || now_hm == g_last_drawn_hhmm) return;
    g_last_drawn_hhmm = now_hm;

    bool dark = g_v2.dark_mode;
    uint16_t bg = dark ? COL_V2_BLACK : COL_V2_WHITE;
    uint8_t fg_g = dark ? 195 : 68;
    uint8_t bg_g = dark ? 0 : 255;

    const int cw = 124, ch = 40;
    const int cx = SCREEN_W - 24 - cw;
    const int cy = SCREEN_H - 58;
    M5Canvas spr(&M5.Display);
    spr.setColorDepth(16);
    if (spr.createSprite(cw, ch)) {
        spr.fillSprite(bg);
        int tw = textWidthUI(now_hm);
        drawTextToCanvas(spr, g_ui_font, now_hm, max(0, cw - 4 - tw), 2, 1, fg_g, bg_g, false);
        M5.Display.setEpdMode(epd_mode_t::epd_fast);
        while (M5.Display.displayBusy()) delay(1);
        spr.pushSprite(cx, cy);
        spr.deleteSprite();
    }
    // 同步刷新预渲染下一页里的时钟（若已预渲染且分钟过期，重新预渲染）
    if (g_prerender_valid && g_prerender_hhmm != now_hm) {
        invalidate_prerender();
        prerender_next_page();
    }
}

// 后台预渲染下一页到 8MB PSRAM 画布（触摸优先：若队列里已有新点按则直接让路不阻塞！）
static void prerender_next_page() {
    g_prerender_valid = false;
    if (!g_next_canvas_ok || g_screen != SCR_READING || g_reader_menu_open) return;
    if (g_touch_q && uxQueueMessagesWaiting(g_touch_q) > 0) return; // 触摸优先，绝不抢占翻页！
    int np = g_page + 1;
    if (np >= (int)g_pages.size()) return;
    bool has_img = false;
    if (render_page_into(next_canvas, np, false, has_img)) {
        g_prerender_valid = true;
        g_prerender_book = g_cur_book.bookId;
        g_prerender_ch = g_ch_idx;
        g_prerender_page = np;
        g_prerender_dark = g_v2.dark_mode;
        g_prerender_hhmm = v2_get_clock_hhmm();
    }
}

// 渲染第 g_page 页
static void render_page(epd_mode_t mode, bool wait) {
    bool has_img = false;
    if (!render_page_into(canvas, g_page, true, has_img)) {
        if (!g_pages.empty()) render_page_into(canvas, g_page, true, has_img);
    }
    g_last_drawn_hhmm = v2_get_clock_hhmm();
    draw_reader_quick_menu();
    draw_popup_menu();
    epd_mode_t real_mode = (has_img && mode == epd_mode_t::epd_fastest) ? epd_mode_t::epd_fast : mode;
    if (wait) epd_flush(real_mode); else epd_flush_async(real_mode);
    // v3.14: 统一延迟 180ms 在 loop() 空闲时预渲染下一页，不再同步阻塞换章与首次开书！
    if (!g_reader_menu_open) {
        g_prerender_valid = false;
        g_prerender_due_ms = millis() + 180;
    }
}

// 翻页：优先命中 PSRAM 预渲染画布（0ms 绘制 + epd_fastest 瞬时推屏）；平时翻页零联网极度省电
static void turn_page(int delta) {
    if (g_screen != SCR_READING || g_pages.empty()) return;
    if (g_reader_menu_open) {
        g_reader_menu_open = false;
        render_page(epd_mode_t::epd_fast, true);
        return;
    }
    int np = g_page + delta;
    if (np >= (int)g_pages.size()) {
        if (g_ch_idx + 1 < (int)g_chapters.size()) {
            invalidate_prerender();
            open_chapter(g_ch_idx + 1);
            return;
        }
        if (g_page == (int)g_pages.size() - 1) return;
        np = g_pages.size() - 1;
    } else if (np < 0) {
        if (g_ch_idx > 0) {
            invalidate_prerender();
            open_chapter(g_ch_idx - 1, -1); // v3.13: 反翻上一章自动落到上一章最后一页
            return;
        }
        if (g_page == 0) return;
        np = 0;
    }

    g_page = np;
    g_fast_count++;
    g_last_auto_turn_ms = millis();
    g_pending_sync = true; // 记为本地新进度，退出/休眠时统一短连推云端（翻页过程 0 联网）
    { long now_ts = (long)time(nullptr); if (now_ts > 1700000000L) g_local_prog_ts = now_ts; }

    bool do_full = (g_v2.refresh_mode == 3) ||
                   ((g_v2.full_refresh_every > 0) && (g_fast_count % g_v2.full_refresh_every == 0));
    // v2.10 梦大同款 0 闪屏秒翻页策略：
    // 0=无闪(epd_fastest + 每8页中缝epd_fast微清防中部残影), 1=快刷(epd_fast), 2=清晰(epd_text), 3=印刷(epd_quality)
    if (!do_full && g_v2.refresh_mode == 0 && !g_v2.dark_mode && (g_fast_count % 8 == 0)) {
        M5.Display.setEpdMode(epd_mode_t::epd_fast);
        M5.Display.fillRect(0, 476, SCREEN_W, 8, TFT_WHITE);
        M5.Display.waitDisplay();
    }
    epd_mode_t base_mode = (g_v2.refresh_mode == 0) ? epd_mode_t::epd_fastest
                         : (g_v2.refresh_mode == 1) ? epd_mode_t::epd_fast
                         : epd_mode_t::epd_text;
    epd_mode_t mode = do_full ? epd_mode_t::epd_quality : base_mode;

    unsigned long t0 = millis();
    // 命中 PSRAM 预渲染缓存：直接 0ms 推屏！
    if (delta == 1 && g_prerender_valid && g_next_canvas_ok &&
        g_prerender_book == g_cur_book.bookId &&
        g_prerender_ch == g_ch_idx &&
        g_prerender_page == g_page &&
        g_prerender_dark == g_v2.dark_mode) {
        M5.Display.setEpdMode(mode);
        while (M5.Display.displayBusy()) delay(1);
        next_canvas.pushSprite(0, 0);
        if (do_full) M5.Display.waitDisplay();
        g_last_drawn_hhmm = g_prerender_hhmm;
        unsigned long t1 = millis();
        // v3.10: 翻页热路径 0 次 SD 写入、0 次同步预渲染！延迟 180ms 预渲染、闲置 2.5s 异步落盘，连翻丝滑到底！
        progress_mark_dirty();
        g_prerender_valid = false;
        g_prerender_due_ms = millis() + 180;
        Serial.printf("[翻页-PSRAM秒刷] %d/%d 推屏 %lu ms\n",
                      g_page + 1, (int)g_pages.size(), t1 - t0);
        return;
    }

    render_page(mode, false);
    unsigned long t1 = millis();
    progress_mark_dirty();
    Serial.printf("[翻页] %d/%d 渲染+推送 %lu ms\n", g_page + 1, (int)g_pages.size(), t1 - t0);
}

// ---------- v2.2 阅读与设备设置面板（高对比纯黑文字 + 新增行宽边距与行下虚线） ----------
static void draw_seg_pills_v2(int x, int y, const char* const* opts, int count, int active_idx, int pw, int gap) {
    int cx = x;
    int fh = g_ui_font.loaded() ? g_ui_font.fontHeight() : 30;
    int ty = y + max(2, (40 - fh) / 2);
    for (int i = 0; i < count; i++) {
        if (i == active_idx) {
            canvas.fillRoundRect(cx, y, pw, 40, 20, COL_V2_BLACK);
            drawUIWhiteOnBlack(opts[i], cx + (pw - textWidthUI(opts[i])) / 2, ty);
        } else {
            canvas.fillRoundRect(cx, y, pw, 40, 20, COL_V2_WHITE);
            canvas.drawRoundRect(cx, y, pw, 40, 20, COL_V2_BLACK);
            drawUI(opts[i], cx + (pw - textWidthUI(opts[i])) / 2, ty);
        }
        cx += pw + gap;
    }
}

static void render_settings() {
    g_screen = SCR_SETTINGS;
    canvas.fillSprite(COL_V2_WHITE);

    const char* back_lbl = (g_settings_return_screen == SCR_SHELF) ? "‹ 返回书架" : "‹ 返回阅读";
    drawUIBold(back_lbl, 24, 18);
    String title = "阅读与设备设置";
    drawUIBold(title, SCREEN_W - 28 - textWidthUI(title), 18);
    canvas.drawFastHLine(24, 62, SCREEN_W - 48, COL_V2_BLACK);

    // 分组 1：排版与显示（左右边距/刷新模式/虚线/深色/全刷间隔）
    int y = 72;
    drawUIBold("排版与显示", 28, y);
    y += 34;
    canvas.drawRoundRect(24, y, SCREEN_W - 48, 300, 14, COL_V2_BLACK);
    drawUI("左右边距", 42, y + 14);
    static const char* M_OPTS[4] = { "极窄", "窄", "中", "宽" };
    draw_seg_pills_v2(204, y + 10, M_OPTS, 4, constrain(g_v2.margin_mode, 0, 3), 70, 8);
    canvas.drawFastHLine(42, y + 60, SCREEN_W - 84, COL_V2_LIGHT_GRAY);

    drawUI("刷新质量", 42, y + 74);
    static const char* RM_OPTS[4] = { "无闪", "快刷", "清晰", "印刷" };
    draw_seg_pills_v2(204, y + 70, RM_OPTS, 4, constrain(g_v2.refresh_mode, 0, 3), 70, 8);
    canvas.drawFastHLine(42, y + 120, SCREEN_W - 84, COL_V2_LIGHT_GRAY);

    drawUI("行下浅色虚线", 42, y + 134);
    draw_v2_switch(canvas, SCREEN_W - 102, y + 136, g_v2.show_underline);
    canvas.drawFastHLine(42, y + 180, SCREEN_W - 84, COL_V2_LIGHT_GRAY);

    drawUI("深色模式", 42, y + 194);
    draw_v2_switch(canvas, SCREEN_W - 102, y + 196, g_v2.dark_mode);
    canvas.drawFastHLine(42, y + 240, SCREEN_W - 84, COL_V2_LIGHT_GRAY);

    drawUI("全刷间隔", 42, y + 254);
    static const char* FR_OPTS[4] = { "5", "8", "12", "20" };
    int fr_idx = (g_v2.full_refresh_every == 5) ? 0 : (g_v2.full_refresh_every == 12) ? 2 : (g_v2.full_refresh_every == 20) ? 3 : 1;
    draw_seg_pills_v2(204, y + 250, FR_OPTS, 4, fr_idx, 70, 8);

    // 分组 2：交互与握持（左右手/自动翻页/180°倒握）
    y += 314;
    drawUIBold("交互与握持", 28, y);
    y += 34;
    canvas.drawRoundRect(24, y, SCREEN_W - 48, 180, 14, COL_V2_BLACK);
    drawUI("翻页习惯", 42, y + 14);
    static const char* HAND_OPTS[2] = { "右手", "左手" };
    draw_seg_pills_v2(314, y + 10, HAND_OPTS, 2, g_v2.left_hand_mode ? 1 : 0, 90, 10);
    canvas.drawFastHLine(42, y + 60, SCREEN_W - 84, COL_V2_LIGHT_GRAY);

    drawUI("自动翻页", 42, y + 74);
    static const char* AUTO_OPTS[4] = { "关", "6s", "10s", "15s" };
    int at_idx = (g_v2.auto_turn_sec == 6) ? 1 : (g_v2.auto_turn_sec == 10) ? 2 : (g_v2.auto_turn_sec == 15) ? 3 : 0;
    draw_seg_pills_v2(204, y + 70, AUTO_OPTS, 4, at_idx, 70, 8);
    canvas.drawFastHLine(42, y + 120, SCREEN_W - 84, COL_V2_LIGHT_GRAY);

    drawUI("180° 倒握旋转", 42, y + 134);
    draw_v2_switch(canvas, SCREEN_W - 102, y + 136, g_v2.auto_rotate_180);

    // 分组 3：外设与锁屏（蓝牙/自选壁纸）
    y += 194;
    drawUIBold("外设与锁屏", 28, y);
    y += 34;
    canvas.drawRoundRect(24, y, SCREEN_W - 48, 120, 14, COL_V2_BLACK);
    drawUI("蓝牙翻页器", 42, y + 14);
    draw_v2_switch(canvas, SCREEN_W - 102, y + 16, g_v2.ble_pager_enabled);
    canvas.drawFastHLine(42, y + 60, SCREEN_W - 84, COL_V2_LIGHT_GRAY);

    drawUI("锁屏画面", 42, y + 74);
    static const char* LOCK_OPTS[2] = { "书封面", "自选图" };
    draw_seg_pills_v2(256, y + 70, LOCK_OPTS, 2, g_v2.custom_lock_img ? 1 : 0, 118, 12);

    // 底部 3 个显眼设备操作按钮：WiFi 配网 / 扫码登录 / 关机（再也不用盲猜隐藏图标！）
    int ay = 834, ah = 54, aw = 154, agap = 15;
    const char* act_labels[3] = { "WiFi 配网", "扫码登录", "关机" };
    for (int i = 0; i < 3; i++) {
        int ax = 24 + i * (aw + agap);
        if (i == 2) {
            canvas.fillRoundRect(ax, ay, aw, ah, 27, COL_V2_BLACK);
            drawUIWhiteOnBlack(act_labels[i], ax + (aw - textWidthUI(act_labels[i])) / 2, ay + 12);
        } else {
            canvas.fillRoundRect(ax, ay, aw, ah, 27, COL_V2_WHITE);
            canvas.drawRoundRect(ax, ay, aw, ah, 27, COL_V2_BLACK);
            canvas.drawRoundRect(ax + 1, ay + 1, aw - 2, ah - 2, 26, COL_V2_BLACK);
            drawUI(act_labels[i], ax + (aw - textWidthUI(act_labels[i])) / 2, ay + 12);
        }
    }

    // 底部提示（纯黑清晰）
    String tip = "字体与统一字号请在菜单「版式」中调整";
    drawUI(tip, (SCREEN_W - textWidthUI(tip)) / 2, SCREEN_H - 42);

    epd_flush(epd_mode_t::epd_fast);
    if (g_touch_q) xQueueReset(g_touch_q);
}

static void handle_settings_touch(int x, int y) {
    if (y < 70) {
        if (g_settings_return_screen == SCR_SHELF || g_pages.empty()) {
            show_shelf();
        } else {
            g_screen = SCR_READING;
            g_reader_menu_open = false;
            invalidate_prerender();
            render_page(epd_mode_t::epd_quality, true);
        }
        return;
    }
    // 底部 3 个设备操作按钮 (y = 824..904): WiFi 配网 / 扫码登录 / 关机
    if (y >= 824 && y <= 904) {
        if (x < 188) {
            open_wifi_portal("");
            render_settings();
            return;
        } else if (x < 358) {
            shelf_relogin();
            return;
        } else {
            do_power_off();
            return;
        }
    }
    bool changed = false;
    bool need_repaginate = false;
    // 分组 1: y = 106 .. 406 (5 行，每行 60px)
    if (y >= 106 && y < 166 && x >= 196) {
        g_v2.margin_mode = constrain((x - 204) / 78, 0, 3);
        changed = true; need_repaginate = true;
    } else if (y >= 166 && y < 226 && x >= 196) {
        g_v2.refresh_mode = constrain((x - 204) / 78, 0, 3);
        changed = true;
    } else if (y >= 226 && y < 286) {
        g_v2.show_underline = !g_v2.show_underline;
        changed = true;
    } else if (y >= 286 && y < 346) {
        g_v2.dark_mode = !g_v2.dark_mode;
        changed = true;
    } else if (y >= 346 && y <= 406 && x >= 196) {
        int idx = constrain((x - 204) / 78, 0, 3);
        const int vals[4] = { 5, 8, 12, 20 };
        g_v2.full_refresh_every = vals[idx];
        changed = true;
    }
    // 分组 2: y = 454 .. 634 (3 行，每行 60px)
    else if (y >= 454 && y < 514 && x >= 300) {
        g_v2.left_hand_mode = (x >= 410);
        changed = true;
    } else if (y >= 514 && y < 574 && x >= 196) {
        int idx = constrain((x - 204) / 78, 0, 3);
        const int vals[4] = { 0, 6, 10, 15 };
        g_v2.auto_turn_sec = vals[idx];
        g_last_auto_turn_ms = millis();
        changed = true;
    } else if (y >= 574 && y <= 634) {
        g_v2.auto_rotate_180 = !g_v2.auto_rotate_180;
        changed = true;
    }
    // 分组 3: y = 682 .. 808 (2 行，每行 60px)
    else if (y >= 682 && y < 742) {
        g_v2.ble_pager_enabled = !g_v2.ble_pager_enabled;
        ble_pager_set_enabled(g_v2.ble_pager_enabled);
        changed = true;
    } else if (y >= 742 && y <= 812 && x >= 240) {
        g_v2.custom_lock_img = (x >= 380);
        changed = true;
    }

    if (changed) {
        v2_settings_save();
        if (need_repaginate) {
            paginate_current();
            g_page = constrain(g_page, 0, max(0, (int)g_pages.size() - 1));
        }
        invalidate_prerender();
        render_settings();
    }
}

// ---------- 版式设置（v2.7：字体家族与统一字号彻底解耦，任意字体均支持 5 档统一字号缩放） ----------
static std::vector<String> g_fonts;       // 按字体家族去重后的最高清母版 /font/*.bin 路径
static std::vector<String> g_font_labels; // 纯净字体家族名（去掉 30/36/_大/_小 后缀）
#define FONT_SIZE_ROW_Y0 84
#define LAYOUT_ROW_Y0    142
#define LAYOUT_ROW_H     46   // 版式设置项行高（行距/段距/首行缩进 3 行）
#define FONT_LIST_Y0     (LAYOUT_ROW_Y0 + 3 * LAYOUT_ROW_H + 18) // 字体列表起始 y
#define FONT_ROW_H       50
static const int UNIFIED_FONT_SIZES[5] = { 26, 30, 34, 38, 44 };

static String font_family_name(const String& full_path) {
    String n = full_path;
    int sl = n.lastIndexOf('/');
    if (sl >= 0) n = n.substring(sl + 1);
    if (n.endsWith(".bin")) n = n.substring(0, n.length() - 4);
    if (n.endsWith("_大") || n.endsWith("_中") || n.endsWith("_小") || n.endsWith("-大") || n.endsWith("-小")) {
        n = n.substring(0, n.length() - 4);
    }
    while (n.length() > 3 && isDigit(n[n.length() - 1])) {
        n.remove(n.length() - 1);
    }
    while (n.length() > 3 && (n[n.length() - 1] == '_' || n[n.length() - 1] == '-')) {
        n.remove(n.length() - 1);
    }
    return n;
}

// 档位标签（UI 显示用）
static const char* LINE_SPACING_NAMES[] = { "紧凑", "标准", "宽松" };
static const char* PARA_GAP_NAMES[]     = { "无", "四分之一行", "半行" };
static const char* PARA_INDENT_NAMES[]  = { "无", "1 字符", "2 字符" };

// 画一个黑色胶囊按钮（选中实心黑底，未选空心框，无文字标签——用户点胶囊直觉选档）
static void draw_capsule(int x, int y, int w, bool selected) {
    const int H = 32;
    if (selected) {
        canvas.fillRoundRect(x, y, w, H, H / 2, TFT_BLACK); // 实心黑底
    } else {
        canvas.drawRoundRect(x, y, w, H, H / 2, TFT_BLACK); // 空心框
        canvas.drawRoundRect(x + 1, y + 1, w - 2, H - 2, H / 2 - 1, TFT_BLACK); // 加粗边框
    }
}

// 版式页状态（改完不实时退出，点 × 才重排回阅读页）
static bool g_layout_dirty = false; // 有未保存的改动

// 字体列表预览页缓存：整屏 565 位图存 SD，key=字体清单+当前字体+版式三档（换字体/换选择/改版式自动失效）
#define FONT_PAGE_IMG "/weread/cache/fontpage.bin"
#define FONT_PAGE_KEY "/weread/cache/fontpage.key"

static String fontpage_key() {
    String k = "v6|" + g_read_font_path + "|" + String(g_v2.font_size_px) + "|" + String(g_line_spacing) + "|" + String(g_para_gap_mode) + "|" + String(g_para_indent) + "|";
    for (auto& f : g_fonts) { k += f; k += ';'; }
    return k;
}

static bool fontpage_try_load(const String& key) {
    if (!storage_sd_ok()) return false;
    File kf = SD.open(FONT_PAGE_KEY, "r");
    if (!kf) return false;
    String old = kf.readString(); kf.close();
    if (old != key) return false; // 字体清单或当前选择变了 → 失效
    File f = SD.open(FONT_PAGE_IMG, "r");
    if (!f) return false;
    const size_t BYTES = (size_t)SCREEN_W * SCREEN_H * 2;
    uint16_t* buf = (uint16_t*)heap_caps_malloc(BYTES, MALLOC_CAP_SPIRAM);
    if (!buf) { f.close(); return false; }
    size_t n = f.read((uint8_t*)buf, BYTES);
    f.close();
    if (n != BYTES) { heap_caps_free(buf); return false; }
    canvas.pushImage(0, 0, SCREEN_W, SCREEN_H, buf);
    heap_caps_free(buf);
    epd_flush(epd_mode_t::epd_quality);
    if (g_touch_q) xQueueReset(g_touch_q);
    Serial.println("[字体] 预览页缓存命中");
    return true;
}

static void fontpage_save(const String& key) {
    if (!storage_sd_ok()) return;
    const size_t BYTES = (size_t)SCREEN_W * SCREEN_H * 2;
    uint16_t* buf = (uint16_t*)heap_caps_malloc(BYTES, MALLOC_CAP_SPIRAM);
    if (!buf) return;
    canvas.readRect(0, 0, SCREEN_W, SCREEN_H, buf);
    File f = SD.open(FONT_PAGE_IMG, "w");
    if (f) { f.write((uint8_t*)buf, BYTES); f.close(); }
    heap_caps_free(buf);
    File kf = SD.open(FONT_PAGE_KEY, "w");
    if (kf) { kf.print(key); kf.close(); }
    Serial.println("[字体] 预览页已缓存");
}

static void render_fonts() {
    // 预览要逐个加载十几款字体（几秒），先给个即时反馈
    canvas.fillSprite(TFT_WHITE);
    drawUI("加载字体预览...", 24, 400);
    epd_flush(epd_mode_t::epd_fast);

    canvas.fillSprite(COL_V2_WHITE);
    drawUIBold("‹ 返回", 24, 18);
    drawUIBold("版式与字体", (SCREEN_W - textWidthUI("版式与字体")) / 2, 18);
    canvas.fillRoundRect(SCREEN_W - 104, 12, 80, 42, 21, COL_V2_BLACK);
    drawUIWhiteOnBlack("完成", SCREEN_W - 104 + (80 - textWidthUI("完成")) / 2, 17);
    canvas.drawFastHLine(24, 68, SCREEN_W - 48, COL_V2_BLACK);

    // ---- 统一字号行（与字体彻底解耦，5 档像素字号统一调节） ----
    drawUI("正文字号", 24, FONT_SIZE_ROW_Y0 + 6);
    static const char* SZ_LABELS[5] = { "26", "30", "34", "38", "44" };
    int sz_idx = 2;
    for (int i = 0; i < 5; i++) if (UNIFIED_FONT_SIZES[i] == g_v2.font_size_px) sz_idx = i;
    draw_seg_pills_v2(174, FONT_SIZE_ROW_Y0, SZ_LABELS, 5, sz_idx, 62, 7);

    // ---- 版式三行（行距/段距/首行缩进）：带清晰中文标签的胶囊按钮 ----
    int y = LAYOUT_ROW_Y0;
    static const char* LS_OPTS[3] = { "紧凑", "标准", "宽松" };
    static const char* PG_OPTS[3] = { "无", "标准", "宽松" };
    static const char* PI_OPTS[3] = { "无", "1字", "2字" };
    int cx = SCREEN_W - 24 - 3 * 100 - 2 * 8;
    drawUI("行间距", 24, y + 4);
    draw_seg_pills_v2(cx, y, LS_OPTS, 3, constrain(g_line_spacing, 0, 2), 100, 8);
    y += LAYOUT_ROW_H;
    drawUI("段间距", 24, y + 4);
    draw_seg_pills_v2(cx, y, PG_OPTS, 3, constrain(g_para_gap_mode, 0, 2), 100, 8);
    y += LAYOUT_ROW_H;
    drawUI("首行缩进", 24, y + 4);
    draw_seg_pills_v2(cx, y, PI_OPTS, 3, constrain(g_para_indent, 0, 2), 100, 8);
    y += LAYOUT_ROW_H;

    // 分隔线
    canvas.drawFastHLine(24, y + 4, SCREEN_W - 48, COL_V2_BLACK);
    y += 18;

    // ---- 字体家族列表（已按家族去重，任选一款均可配合上方统一字号缩放） ----
    String cur_fam = font_family_name(g_read_font_path);
    EdcFont preview;
    for (size_t i = 0; i < g_fonts.size() && y < SCREEN_H - 56; i++) {
        String name = (i < g_font_labels.size()) ? g_font_labels[i] : font_family_name(g_fonts[i]);
        bool cur = (name == cur_fam || g_fonts[i] == g_read_font_path);
        if (cur) drawUIBold("√", 24, y);
        if (preview.load(g_fonts[i].c_str())) {
            preview.setTargetHeight(32);
            drawTextFont(preview, name, 60, y);
        } else {
            drawUI(name, 60, y);
        }
        y += FONT_ROW_H;
    }
    // 弹出菜单（最后画，覆盖在内容上）
    draw_popup_menu();
    epd_flush(epd_mode_t::epd_quality);
    if (g_touch_q) xQueueReset(g_touch_q);
}

static void show_fonts() {
    g_fonts.clear();
    g_font_labels.clear();
    struct FamBest { String path; size_t fsize; };
    std::map<String, FamBest> families;
    File dir = SD.open("/font");
    if (dir) {
        File e;
        while ((e = dir.openNextFile())) {
            if (!e.isDirectory()) {
                String n = e.name();
                if (n.endsWith(".bin") && !n.startsWith("._")) {
                    String full = "/font/" + n;
                    String fam = font_family_name(full);
                    size_t sz = e.size();
                    auto it = families.find(fam);
                    if (it == families.end() || sz > it->second.fsize) {
                        families[fam] = FamBest{ full, sz };
                    }
                }
            }
            e.close();
        }
        dir.close();
    }
    for (auto& kv : families) {
        g_font_labels.push_back(kv.first);
        g_fonts.push_back(kv.second.path);
    }
    Serial.printf("[字体] 发现 %d 个独立字体家族\n", (int)g_fonts.size());
    g_screen = SCR_FONT;
    String key = fontpage_key();
    if (!fontpage_try_load(key)) {
        render_fonts();
        fontpage_save(key);
    }
}

// 返回阅读页并重绘当前页（字体没变时也可用来退出字体页）
static void back_to_reading() {
    g_screen = SCR_READING;
    render_page(epd_mode_t::epd_quality, true);
    if (g_touch_q) xQueueReset(g_touch_q);
}

static void apply_font(int i) {
    invalidate_prerender();
    Serial.println("[字体] 切换 → " + g_fonts[i]);
    if (g_read_font.load(g_fonts[i].c_str()) && g_read_font.nativeHeight() > 8 && g_read_font.nativeHeight() < 200) {
        g_read_font.setTargetHeight(g_v2.font_size_px);
        g_read_font_path = g_fonts[i];
        config_set("font", g_fonts[i]);
        Serial.printf("[字体] 已切换，原生=%d 统一字号=%d，重新分页\n", g_read_font.nativeHeight(), g_read_font.fontHeight());
    } else {
        Serial.println("[字体] 加载失败/字高异常，保持原字体");
        g_read_font.load(g_read_font_path.c_str());
        g_read_font.setTargetHeight(g_v2.font_size_px);
        screen_msg("字体加载失败", g_fonts[i].substring(g_fonts[i].lastIndexOf('/') + 1));
        delay(1500);
    }
    // 正文字体变化 → 版式变化，重新分页并立即回阅读页看效果
    paginate_current();
    g_page = constrain(g_page, 0, (int)g_pages.size() - 1);
    back_to_reading();
}

// ---------- 目录屏（正文左上角点章节名进入；顶部返回正文，底部翻页） ----------
static int g_toc_page = 0;
#define TOC_LIST_Y0 120

static int toc_row_h() { return ui_line_h() + 10; }
static int toc_per_page() { return (SCREEN_H - TOC_LIST_Y0 - 70) / toc_row_h(); }

static void render_toc() {
    canvas.fillSprite(COL_V2_WHITE);
    drawUIBold("目录", 24, 18);
    drawUIGray(truncate_px(g_cur_book.title, 260), 110, 18, 95);
    drawUIBold("返回", SCREEN_W - 24 - textWidthUI("返回"), 18);
    canvas.drawFastHLine(24, 68, SCREEN_W - 48, COL_V2_LIGHT_GRAY);

    int per = toc_per_page();
    int total_pages = max(1, ((int)g_chapters.size() + per - 1) / per);
    g_toc_page = constrain(g_toc_page, 0, total_pages - 1);
    int start = g_toc_page * per;
    int end = min(start + per, (int)g_chapters.size());
    int y = TOC_LIST_Y0, lh = toc_row_h();
    for (int i = start; i < end; i++) {
        String line = (i == g_ch_idx ? "→ " : "  ") + truncate_px(g_chapters[i].title, 420);
        drawUI(line, 24, y);
        y += lh;
    }

    // 底部：«10 / 上页 / 页码 / 下页 / 10»（千章网文快速跳转）
    canvas.drawFastHLine(24, SCREEN_H - 64, SCREEN_W - 48, COL_V2_LIGHT_GRAY);
    drawUI("«10", 20, SCREEN_H - 48);
    drawUI("‹上页", 104, SCREEN_H - 48);
    String pg = String(g_toc_page + 1) + "/" + String(total_pages);
    drawUIBold(pg, (SCREEN_W - textWidthUI(pg)) / 2, SCREEN_H - 48);
    drawUI("下页›", SCREEN_W - 186, SCREEN_H - 48);
    drawUI("10»", SCREEN_W - 76, SCREEN_H - 48);
    // 弹出菜单（最后画，覆盖在内容上）
    draw_popup_menu();
    epd_flush_async(epd_mode_t::epd_fast); // 菜单页用快刷+不阻塞：翻目录时保持点按响应
    // 不重置触摸队列：渲染期间点的会排队补处理（长目录翻页不再"点了没反应"）
}

static void show_toc() {
    if (g_chapters.empty()) return;
    g_toc_page = g_ch_idx / toc_per_page(); // 跳到当前章所在页
    g_screen = SCR_TOC;
    render_toc();
    if (g_touch_q) xQueueReset(g_touch_q); // 仅进入时清一次（防上个界面的残留点按）
}

static void handle_toc_touch(int x, int y) {
    // 弹出菜单打开时：优先处理菜单项（点菜单外关闭）
    if (handle_popup_menu_touch(x, y)) {
        render_toc(); // 重绘（关菜单或执行菜单项后）
        return;
    }
    // 顶栏「刷新」胶囊 (x=180..258, y<64)：v3.0 走 NetActor 高优指令队列，UI 线程绝不直接碰 WR！
    if (y < 64 && x >= 180 && x <= 258) {
        Serial.println("[书架] 用户点击刷新书架 → 投递 NetActor 高优指令");
        screen_msg("正在同步书架...", "拉取手机新导入的书籍");
        if (g_net_hi_q && g_shelf_refresh_sem) {
            xSemaphoreTake(g_shelf_refresh_sem, 0); // 清空历史信号
            NetHiCmd cmd{};
            cmd.type = NET_HI_REFRESH_SHELF;
            xQueueSend(g_net_hi_q, &cmd, pdMS_TO_TICKS(100));
            if (xSemaphoreTake(g_shelf_refresh_sem, pdMS_TO_TICKS(15000)) == pdTRUE) {
                if (g_shelf_refresh_ok) {
                    apply_bg_shelf_if_ready(false); // v3.2: 只合入数据不重复刷屏，下面统一快刷一次！
                } else {
                    screen_msg("书架刷新失败", g_shelf_refresh_err, "已保留本地书架");
                    delay(1200);
                }
            } else {
                screen_msg("同步超时", "网络繁忙，请稍后重试");
                delay(1000);
            }
        }
        show_shelf(true);
        return;
    }
    // 顶栏「设置」胶囊 (x=260..344, y<64)：直接进设备与阅读设置（含 WiFi 配网/扫码登录/关机）
    if (y < 64 && x >= 260 && x <= 344) {
        g_settings_return_screen = SCR_SHELF;
        render_settings();
        return;
    }
    // 右上角状态栏图标区域（y<50, x>SCREEN_W-120）：弹出菜单
    if (y < 50 && x > SCREEN_W - 120) {
        g_popup_menu_open = !g_popup_menu_open;
        render_toc();
        return;
    }
    if (y < 70) { back_to_reading(); return; } // 顶部：返回正文
    if (y > SCREEN_H - 70) {                   // 底部：«10 / 上页 / 下页 / 10»
        int total_pages = max(1, ((int)g_chapters.size() + toc_per_page() - 1) / toc_per_page());
        int delta = (x < 96) ? -10 : (x < SCREEN_W / 2) ? -1 : (x > SCREEN_W - 96) ? 10 : 1;
        g_toc_page = constrain(g_toc_page + delta, 0, total_pages - 1);
        render_toc();
        return;
    }
    if (y < TOC_LIST_Y0) return;
    int row = (y - TOC_LIST_Y0) / toc_row_h();
    int idx = g_toc_page * toc_per_page() + row;
    if (row < toc_per_page() && idx < (int)g_chapters.size()) {
        Serial.printf("[触摸] 目录选章 %d. %s\n", idx + 1, g_chapters[idx].title.c_str());
        open_chapter(idx);
    }
}

// ---------- 触摸 ----------
static void handle_shelf_touch(int x, int y) {
    // 弹出菜单打开时：优先处理菜单项（点菜单外关闭）
    if (handle_popup_menu_touch(x, y)) {
        show_shelf(true); // 重绘（关菜单或执行菜单项后）
        return;
    }
    // 顶栏「刷新」胶囊 (x=180..258, y<64)：v3.0 走 NetActor 高优指令队列，UI 线程绝不直接碰 WR！
    if (y < 64 && x >= 180 && x <= 258) {
        Serial.println("[书架] 用户点击刷新书架 → 投递 NetActor 高优指令");
        screen_msg("正在同步书架...", "拉取手机新导入的书籍");
        if (g_net_hi_q && g_shelf_refresh_sem) {
            xSemaphoreTake(g_shelf_refresh_sem, 0); // 清空历史信号
            NetHiCmd cmd{};
            cmd.type = NET_HI_REFRESH_SHELF;
            xQueueSend(g_net_hi_q, &cmd, pdMS_TO_TICKS(100));
            if (xSemaphoreTake(g_shelf_refresh_sem, pdMS_TO_TICKS(15000)) == pdTRUE) {
                if (g_shelf_refresh_ok) {
                    apply_bg_shelf_if_ready(false); // v3.2: 只合入数据不重复刷屏，下面统一快刷一次！
                } else {
                    screen_msg("书架刷新失败", g_shelf_refresh_err, "已保留本地书架");
                    delay(1200);
                }
            } else {
                screen_msg("同步超时", "网络繁忙，请稍后重试");
                delay(1000);
            }
        }
        show_shelf(true);
        return;
    }
    // 顶栏「设置」胶囊 (x=260..344, y<64)：直接进设备与阅读设置（含 WiFi 配网/扫码登录/关机）
    if (y < 64 && x >= 260 && x <= 344) {
        g_settings_return_screen = SCR_SHELF;
        render_settings();
        return;
    }
    // 右上角状态栏图标区域（y<50, x>SCREEN_W-120）：弹出菜单
    if (y < 50 && x > SCREEN_W - 120) {
        g_popup_menu_open = !g_popup_menu_open;
        show_shelf(true);
        return;
    }
    // 底部翻页区
    if (y > SCREEN_H - 70) {
        g_shelf_page += (x < SCREEN_W / 2) ? -1 : 1;
        show_shelf(true);
        Serial.printf("[触摸] 书架翻页 → %d\n", g_shelf_page + 1);
        return;
    }
    // 行 → 检查是否点了新书的「+后台下载」按钮，否则进书籍详情
    int row_h = (SCREEN_H - 166) / SHELF_PER_PAGE;
    int row = (y - 86) / row_h;
    int idx = g_shelf_page * SHELF_PER_PAGE + row;
    if (y >= 86 && row >= 0 && row < SHELF_PER_PAGE && idx < (int)g_shelf.size()) {
        int ry = 86 + row * row_h;
        BookCacheStat cst = book_get_cache_stat(g_shelf[idx].bookId);
        if (!cst.done && cst.cached == 0 && !cst.bgdl && x >= SCREEN_W - 168 && y >= ry + 34 && y <= ry + 90) {
            Serial.printf("[书架] 用户确认后台下载新书: 《%s》\n", g_shelf[idx].title.c_str());
            book_bgdl_enable(g_shelf[idx].bookId);
            show_shelf(true);
            return;
        }
        Serial.printf("[触摸] 直进阅读 %d. %s\n", idx + 1, g_shelf[idx].title.c_str());
        open_book_and_read(idx);
    }
}

static void handle_book_touch(int x, int y) {
    if (handle_popup_menu_touch(x, y)) {
        render_book_detail();
        return;
    }
    // 顶部栏：左侧「‹ 书架」，右侧状态栏菜单
    if (y < 70) {
        if (x < 160) { Serial.println("[触摸] 返回书架"); show_shelf(); return; }
        if (x > SCREEN_W - 140) { g_popup_menu_open = !g_popup_menu_open; render_book_detail(); return; }
    }
    // 主次胶囊按钮区 (y=356..420)
    if (y >= 346 && y <= 430) {
        if (x >= 20 && x <= 264)  { Serial.println("[触摸] 继续阅读"); continue_reading(); return; }
        if (x >= 272 && x <= 520) {
            BookCacheStat dst = book_get_cache_stat(g_cur_book.bookId);
            if (dst.done || book_download_done(g_cur_book.bookId, g_chapters.size())) {
                Serial.println("[触摸] 已缓存完毕，忽略重复下载");
                return;
            }
            Serial.println("[触摸] 用户确认加入 Core 0 后台下载队列（不阻塞阅读）");
            book_bgdl_enable(g_cur_book.bookId);
            render_book_detail();
            return;
        }
    }
    // 功能选项圆角卡 (y=446..558)
    if (y >= 446 && y < 502) {
        Serial.println("[触摸] 详情进目录");
        show_toc();
        return;
    }
    if (y >= 502 && y <= 564) {
        bool now = !book_img_off(g_cur_book.bookId);
        book_img_off_set(g_cur_book.bookId, now);
        Serial.printf("[触摸] 插图开关 → %s\n", now ? "关" : "开");
        render_book_detail();
        return;
    }
}

static void handle_reading_touch(const TouchPoint& pt) {
    int x = pt.x, y = pt.y;

    // 1. 水平滑动手势翻页（仅菜单关闭时生效，左右手直觉一致）
    if (pt.is_swipe && !g_reader_menu_open) {
        g_center_tap_pending = false;
        turn_page(pt.dx < 0 ? 1 : -1);
        return;
    }

    // 2. 沉浸式阅读快捷菜单打开时的交互
    if (g_reader_menu_open) {
        g_center_tap_pending = false;
        // 顶部返回栏 (y < 76)
        if (y < 76) {
            if (x < 140) {
                g_reader_menu_open = false;
                if (storage_sd_ok()) SD.remove("/weread/state.json");
                show_shelf(true); // v3.11: 回书架改用快刷，避免 1.7s 慢刷吃掉后续点击
                return;
            }
            if (x >= SCREEN_W - 204 && x < SCREEN_W - 108) {
                // 一键切换夜间/日间模式
                g_v2.dark_mode = !g_v2.dark_mode;
                v2_settings_save();
                invalidate_prerender();
                render_page(epd_mode_t::epd_quality, true);
                return;
            }
            if (x >= SCREEN_W - 108) {
                // 手动全刷清残影 + 主动双向同步一次
                g_reader_menu_open = false;
                invalidate_prerender();
                render_page(epd_mode_t::epd_quality, true);
                sync_with_cloud(true, true);
                return;
            }
            return;
        }
        // 底部快捷菜单卡 (y >= SCREEN_H - 244)
        int my = SCREEN_H - 244;
        if (y >= my) {
            // 第 1 行：上章 / 下章
            if (y < my + 90) {
                if (x < 150 && g_ch_idx > 0) {
                    g_reader_menu_open = false;
                    invalidate_prerender();
                    open_chapter(g_ch_idx - 1);
                } else if (x > SCREEN_W - 150 && g_ch_idx + 1 < (int)g_chapters.size()) {
                    g_reader_menu_open = false;
                    invalidate_prerender();
                    open_chapter(g_ch_idx + 1);
                }
                return;
            }
            // 第 2 行：4 个大按钮（目录 / 版式 / 自动翻 / 设置）
            int col = constrain((x - 24) * 4 / (SCREEN_W - 48), 0, 3);
            if (col == 0) { g_reader_menu_open = false; show_toc(); return; }
            if (col == 1) { g_reader_menu_open = false; show_fonts(); return; }
            if (col == 2) {
                g_v2.auto_turn_sec = (g_v2.auto_turn_sec > 0) ? 0 : 10;
                g_last_auto_turn_ms = millis();
                v2_settings_save();
                g_reader_menu_open = false;
                render_page(epd_mode_t::epd_fast, true);
                return;
            }
            if (col == 3) { g_reader_menu_open = false; g_settings_return_screen = SCR_READING; render_settings(); return; }
            return;
        }
        // 点击中间正文空白区：收起菜单
        g_reader_menu_open = false;
        render_page(epd_mode_t::epd_fast, true);
        return;
    }

    // 3. 顶部最左上角章节标题点击：进目录 (y < 52 && x < 180)
    if (y < 52 && x < 180) {
        g_center_tap_pending = false;
        show_toc();
        return;
    }

    // 4. 精准正中央菜单/双击休眠热区 (x∈[160,380], y∈[300,660])：不抢占上下半屏翻页！
    bool in_center = (x >= 160 && x <= 380 && y >= 300 && y <= 660);
    if (in_center) {
        unsigned long now = millis();
        if (g_center_tap_pending && (now - g_center_tap_ms) <= 280) {
            g_center_tap_pending = false;
            Serial.println("[触摸] 双击中间，立刻进入休眠");
            enter_sleep();
            return;
        }
        g_center_tap_pending = true;
        g_center_tap_ms = now;
        return;
    }

    // 5. 直觉化翻页热区：上三分之一(y<300)或左侧(右手模式) = 上一页；下三分之一(y>660)或右侧 = 下一页
    g_center_tap_pending = false;
    bool go_prev = (y < 300) || (g_v2.left_hand_mode ? (x > 380 && y <= 660) : (x < 160 && y <= 660));
    turn_page(go_prev ? -1 : 1);
}

static void handle_font_touch(int x, int y) {
    // 顶部左侧「‹ 返回」或右侧「完成」按钮（大热区，好点不误触）
    if (y < 68 && (x < 130 || x > SCREEN_W - 120)) {
        if (g_layout_dirty) {
            layout_apply(); // 有改动才重排
            g_layout_dirty = false;
        }
        back_to_reading();
        return;
    }
    // 弹出菜单打开时：优先处理菜单项（点菜单外关闭）
    if (handle_popup_menu_touch(x, y)) {
        render_fonts(); // 重绘（关菜单或执行菜单项后）
        return;
    }
    // 右上角状态栏图标区域（y<50, x>SCREEN_W-120，但排除 × 区域）：弹出菜单
    if (y < 50 && x > SCREEN_W - 120 && x <= SCREEN_W - 60) {
        g_popup_menu_open = !g_popup_menu_open;
        render_fonts();
        return;
    }
    if (y < 60) return; // 顶部其它区域忽略（防误触）

    // 统一字号行 (y = FONT_SIZE_ROW_Y0 .. FONT_SIZE_ROW_Y0 + 46)
    if (y >= FONT_SIZE_ROW_Y0 - 4 && y < LAYOUT_ROW_Y0 - 4 && x >= 166) {
        int idx = constrain((x - 174) / 69, 0, 4);
        int new_sz = UNIFIED_FONT_SIZES[idx];
        if (g_v2.font_size_px != new_sz) {
            g_v2.font_size_px = new_sz;
            v2_settings_save();
            g_read_font.setTargetHeight(g_v2.font_size_px);
            g_layout_dirty = true;
            invalidate_prerender();
            render_fonts();
        }
        return;
    }

    // 版式三行（行距/段距/首行缩进）：黑色胶囊点选
    if (y >= LAYOUT_ROW_Y0 && y < LAYOUT_ROW_Y0 + 3 * LAYOUT_ROW_H) {
        int row = (y - LAYOUT_ROW_Y0) / LAYOUT_ROW_H;
        int* val = (row == 0) ? &g_line_spacing : (row == 1) ? &g_para_gap_mode : &g_para_indent;
        int cx = SCREEN_W - 24 - 3 * 100 - 2 * 8;
        for (int i = 0; i < 3; i++) {
            if (x >= cx && x < cx + 100) {
                if (*val != i) {
                    *val = i;
                    g_layout_dirty = true;
                    render_fonts();
                }
                return;
            }
            cx += 100 + 8;
        }
        return;
    }

    // 字体列表
    if (y < FONT_LIST_Y0) return; // 分隔线区域忽略
    int row = (y - FONT_LIST_Y0) / FONT_ROW_H;
    if (row >= 0 && row < (int)g_fonts.size()) {
        apply_font(row); // 换字体立即重排（字体变化必须重排才能看效果）
    }
}

// ---------- 书架页"登录"入口：登录成功后重新拉书架 ----------
static void shelf_relogin() {
    if (do_qr_login()) {
        String err;
        std::vector<BookEntry> fresh_shelf;
        net_lock();
        bool ok = weread_api::getBookshelf(fresh_shelf, err) && !fresh_shelf.empty();
        net_unlock();
        if (ok) {
            data_lock();
            g_shelf.swap(fresh_shelf);
            data_unlock();
        }
        if (ok) {
            Serial.printf("[书架] %d 本\n", g_shelf.size());
            sort_shelf_recent();
        } else {
            screen_msg("书架获取失败", err, "点按继续");
            wait_tap(60000);
        }
    }
    show_shelf();
}

// ---------- 串口配置写入 ----------
// 通过串口发送一行 JSON 写配置文件（SD 优先），格式：
//   CFG {"wifi_ssid":"..","wifi_pass":"..","wr_vid":"..","wr_skey":"..","wr_rt":"..","api_key":""}
static bool try_serial_config() {
    if (!Serial.available()) return false;
    String line = Serial.readStringUntil('\n');
    line.trim();
    if (!line.startsWith("CFG ")) return false;
    String json = line.substring(4);
    File f = open_config_write();
    if (!f) { Serial.println("[cfg] 写入失败"); return false; }
    f.print(json); f.close();
    Serial.println("[cfg] 已写入配置文件，重新加载...");
    return WR.loadConfig();
}

// 拉正文进度屏：接口层每个阶段（reader/e_0/e_1/e_3）打点触发
// 注意：打点也可能来自后台预取任务（net_worker）——只有主任务拉取时才允许画屏，否则两个任务共画一张画布会崩
static void chapter_stage_ui(const char* stage, int cur, int total) {
    if (!g_stage_ui_ok) return;
    canvas.fillSprite(TFT_WHITE);
    drawUIBold("拉取正文...", 24, 180);
    drawUI(truncate_px(g_title, 400), 24, 260);
    // 简易进度条 + 阶段名
    int bw = SCREEN_W - 48;
    canvas.drawRect(24, 330, bw, 22, TFT_BLACK);
    canvas.fillRect(26, 332, (int)((long)(bw - 4) * cur / total), 18, TFT_BLACK);
    drawUI(String(stage) + "  " + cur + "/" + total, 24, 380);
    epd_flush(epd_mode_t::epd_fast);
}

void setup() {
    auto cfg = M5.config();
    cfg.clear_display = false; // v2.7: 禁止 M5.begin() 开机额外闪白清屏，直接上微信读书 Logo！
    M5.begin(cfg);
    Serial.begin(115200);
    delay(150);
    Serial.println("\n=== PaperS3 微信读书 ===");
    // NVS 自愈：损坏/未初始化时擦除重建（否则 esp_wifi_init 报 4353，热点和联网全废）
    {
        esp_err_t nerr = nvs_flash_init();
        if (nerr == ESP_ERR_NVS_NO_FREE_PAGES || nerr == ESP_ERR_NVS_NEW_VERSION_FOUND) {
            Serial.printf("[nvs] 初始化失败(%d)，擦除重建\n", (int)nerr);
            nvs_flash_erase();
            nerr = nvs_flash_init();
        }
        Serial.printf("[nvs] init=%d\n", (int)nerr);
    }
    // v2.18 侧键“按一下开机、再按一下关机”逻辑：
    // 开机运行期间 NVS run=1；若在运行中短按侧键触发硬件复位（非软件 ESP.restart），则立刻切换为优雅关机！
    esp_reset_reason_t rst = esp_reset_reason();
    uint8_t was_running = nvs_get_was_running();
    Serial.printf("[PWR] reset_reason=%d was_running=%u\n", (int)rst, (unsigned)was_running);
    if (was_running == 1 && rst != ESP_RST_SW && rst != ESP_RST_DEEPSLEEP) {
        Serial.println("[PWR] 检测到运行中短按侧键 → 立即执行优雅关机（轮播关机壁纸并断电）");
        nvs_set_was_running(0);
        M5.Display.setRotation(0);
        canvas.setColorDepth(16);
        canvas.setPsram(true);
        canvas.createSprite(SCREEN_W, SCREEN_H);
        static SPIClass sdSPI_off(FSPI);
        sdSPI_off.begin(39, 40, 38, 47);
        if (SD.begin(47, sdSPI_off, 40000000)) {
            storage_note_sd(true);
            v2_settings_load();
            const char* ui_path = SD.exists(UI_FONT_PATH) ? UI_FONT_PATH : UI_FONT_FALLBACK;
            g_ui_font.load(ui_path);
        }
        do_power_off();
        return;
    }
    nvs_set_was_running(1); // 标记已开机：下次运行中短按侧键即关机！

    weread_api::chapter_stage_cb = chapter_stage_ui; // 拉正文进度打点 → 屏幕进度条

    // mbedTLS 内存分配改走 PSRAM（DRAM 长期近满导致 mbedtls_ssl_setup -0x7F00，
    // 简介/评论等请求因此发不出去；PSRAM 8MB 足够。性能影响可忽略，失败回退内部）
    mbedtls_platform_set_calloc_free(
        [](size_t n, size_t size) -> void* {
            void* p = heap_caps_malloc(n * size, MALLOC_CAP_SPIRAM);
            if (!p) p = malloc(n * size);
            if (p) memset(p, 0, n * size);
            return p;
        },
        heap_caps_free);

    M5.Display.setRotation(0); // 竖屏 540x960（rotation=2 倒置 180°，0 为正立阅读方向）
    M5.Display.setEpdMode(epd_mode_t::epd_quality);
    // 关键：EPD 必须先 clear + 全屏刷新一次，否则 frame buffer 是上电随机值
    // v2.1: 去掉开机冗余全屏清白刷屏，避免开机狂闪
    canvas.setColorDepth(16);
    canvas.setPsram(true);
    canvas.createSprite(SCREEN_W, SCREEN_H);
    // 在 8MB PSRAM 中创建下一页预渲染双缓冲画布
    next_canvas.setColorDepth(16);
    next_canvas.setPsram(true);
    g_next_canvas_ok = (next_canvas.createSprite(SCREEN_W, SCREEN_H) != nullptr);
    Serial.printf("[PSRAM] 下一页预渲染画布: %s (剩余 PSRAM=%u KB)\n",
                  g_next_canvas_ok ? "OK" : "降级直绘", (unsigned)(ESP.getFreePsram() / 1024));
    // v2.7: 上电立刻亮微信读书 Logo + 进度条(20%)，绝不先白闪两轮！
    show_splash_progress(20, true);

    // 触摸采集任务（10ms 高频，渲染/刷新期间也不丢点按）
    g_touch_q = xQueueCreate(8, sizeof(TouchPoint));
    xTaskCreatePinnedToCore(touch_task, "touch", 4096, NULL, 3, NULL, 1);

    // USB 插入检测（GPIO5，UserDemo 同款）：接着 USB 时禁止自动休眠
    gpio_reset_pin(GPIO_NUM_5);
    gpio_set_direction(GPIO_NUM_5, GPIO_MODE_INPUT);

    // 后台网络任务（Core 0：Wi-Fi 临界资源引用计数锁 + 独立同步线程 + 独立 5 章预缓存线程）
    g_wifi_mtx = xSemaphoreCreateMutex();
    g_net_mtx = xSemaphoreCreateRecursiveMutex();
    g_data_mtx = xSemaphoreCreateRecursiveMutex();
    g_stat_mtx = xSemaphoreCreateMutex();
    g_net_hi_q = xQueueCreate(8, sizeof(NetHiCmd));
    g_shelf_refresh_sem = xSemaphoreCreateBinary();
    g_prefetch_q = xQueueCreate(1, sizeof(PrefetchJob));
    g_coverpf_q = xQueueCreate(1, sizeof(int));
    g_imgpre_q = xQueueCreate(1, sizeof(int));
    // v3.0: Core 0 只保留唯一网络大管家 net_actor_worker（省 18KB SRAM，物理消灭多线程抢 WR/WiFi！）
    xTaskCreatePinnedToCore(net_actor_worker, "netactor", 16384, NULL, 1, NULL, 0);
    v3_sample_power_if_due(true); // 开机先在 Core 1 采样一次电量/充电状态供 Core 0 只读缓存

    // 探测 SD 卡；配置/缓存/字体都依赖它（storage 层配置优先 SD，缺失回退 SPIFFS）
    // PaperS3 SD 用 SPI 模式：CS=47, SCK=39, MOSI=38, MISO=40
    {
        static SPIClass sdSPI(FSPI);
        sdSPI.begin(39 /*SCK*/, 40 /*MISO*/, 38 /*MOSI*/, 47 /*CS*/);
        if (SD.begin(47 /*CS*/, sdSPI, 40000000)) {
            Serial.printf("[SD] 挂载成功(SPI) 容量 %llu MB 已用 %llu MB\n",
                          SD.totalBytes() / 1048576, SD.usedBytes() / 1048576);
            storage_note_sd(true);
            SD.mkdir(SD_WEREAD_DIR);
            SD.mkdir(SD_CACHE_DIR);
            img_render::begin();
        } else {
            Serial.println("[SD] SPI 挂载失败（无卡或引脚/卡问题）");
            storage_note_sd(false);
        }
    }

    if (!SPIFFS.begin(true)) { screen_msg("SPIFFS 挂载失败"); Serial.println("SPIFFS fail"); return; }

    // 先读配置，再加载双字体：UI 固定文楷（保证菜单永远可显示），正文用配置字体（失败回滚文楷）
    WR.loadConfig();
    layout_load();
    v2_settings_load();
    ble_pager_set_enabled(g_v2.ble_pager_enabled);
    if (storage_sd_ok()) {
        // 优先加载 30px 精致 UI 字体（绝不超出胶囊按钮框），缺失时回退 _大.bin
        const char* ui_path = SD.exists(UI_FONT_PATH) ? UI_FONT_PATH : UI_FONT_FALLBACK;
        if (g_ui_font.load(ui_path)) {
            Serial.printf("[font] UI %s 字高=%d\n", ui_path, g_ui_font.fontHeight());
        } else {
            Serial.println("[font] UI 字体加载失败（菜单将缺中文）");
        }
        // 若未自定义正文字体，优先加载精致的 36px 霞鹜文楷，找不到回退大号文楷
        if (WR.cfg_font.length()) {
            g_read_font_path = WR.cfg_font;
        } else if (SD.exists("/font/霞鹜文楷36.bin")) {
            g_read_font_path = "/font/霞鹜文楷36.bin";
        } else {
            g_read_font_path = UI_FONT_FALLBACK;
        }
        if (!g_read_font.load(g_read_font_path.c_str()) ||
            g_read_font.nativeHeight() < 8 || g_read_font.nativeHeight() > 200) {
            Serial.println("[font] 正文字体加载失败/异常，回滚文楷");
            g_read_font.load(UI_FONT_FALLBACK);
            g_read_font_path = UI_FONT_FALLBACK;
        }
        g_read_font.setTargetHeight(g_v2.font_size_px);
        Serial.printf("[font] 正文 %s 原生=%d 统一字号=%d\n", g_read_font_path.c_str(), g_read_font.nativeHeight(), g_read_font.fontHeight());
    }
    show_splash_progress(70, false); // 进度条推进到 70%（局部快刷，不闪全屏）

    // v2.3 极速秒开：若上次正在看书且 SD 已有目录与当前章缓存，立刻秒进阅读页，把 Wi-Fi 与进度同步放到后台跑（不卡屏幕操作！）
    if (storage_sd_ok() && WR.wifi_ssid.length() > 0 && SD.exists("/weread/state.json")) {
        shelf_load_offline();
        if (try_restore_reading()) {
            Serial.println("[秒开] 已从本地缓存瞬间恢复阅读，云端进度将在后台静默同步");
            if (g_touch_q) xQueueReset(g_touch_q);
            g_last_activity = millis();
            g_boot_done = true; // v2.25: setup 完成后再放行 Core 0 后台线程
            return;
        }
    }

    // ---- WiFi 配置检查：只判 WiFi 是否配置（未登录走后面的扫码流程，不该回配网） ----
    bool have_cfg = WR.wifi_ssid.length() > 0;
    if (!have_cfg) {
        Serial.println("[提示] 未配置 WiFi，5 秒内可串口发 CFG {...}");
        unsigned long t0 = millis();
        bool got = false;
        while (millis() - t0 < 5000) {
            if (try_serial_config() && WR.wifi_ssid.length()) {
                got = true; break;
            }
            delay(50);
        }
        if (!got) run_provisioning_portal(screen_msg, "未配置 WiFi"); // 永不返回（成功后重启）
    } else {
        Serial.printf("[cfg] 已加载保存的配置 ssid=%s\n", WR.wifi_ssid.c_str());
    }

    // 静默连接 WiFi（不额外刷屏）
    // v0.3.0：多账号扫描连接（扫到哪个已存 AP 连哪个）
    if (!WR.connectWiFiMulti()) {
        Serial.println("[错误] 所有已存 WiFi 都连不上");
        // 离线模式：不进配网门户，直接进书架看缓存书（用户可点右上角手动重连/配网）
        g_offline_mode = true;
        screen_msg("WiFi 未连接", "显示已下载的书", "点右上角图标重连");
        delay(1000); // 提示缩短：书架页已有"离线"标记+断开图标，不用长等
    } else {
        g_offline_mode = false;
    }
    if (!g_offline_mode) v2_rtc_sync_from_ntp(); // 校时并写入 PaperS3 BM8563 硬件 RTC

    // 无登录态 → 直接扫码登录（有 WiFi 配置就不该回配网门户；离线模式跳过）
    if (!g_offline_mode && !WR.hasValidCookie()) {
        Serial.println("[login] 无登录态，进入扫码登录");
        if (!do_qr_login()) {
            screen_msg("登录未完成", "点按屏幕重启");
            wait_tap(600000);
            ESP.restart();
        }
    }

    // 主动续期：wr_skey 是短效令牌（几小时过期），有 wr_rt 就能换新，不用天天扫码
    if (!g_offline_mode && WR.hasValidCookie()) {
        if (WR.tryRenew()) Serial.println("[cfg] 令牌已续期");
        else Serial.println("[cfg] 续期失败（若书架也 401 才需要重扫）");
    }

    // ---- 拉书架（离线模式跳过，直接进书架看缓存书）----
    if (!g_offline_mode) {
        splash_status("正在加载书架...");
        String err;
        if (!weread_api::getBookshelf(g_shelf, err) || g_shelf.empty()) {
            if (err.indexOf("-2012") >= 0) {
                Serial.println("[login] cookie 过期(-2012)，先试 renewal 续期");
                if (WR.tryRenew()) {
                    err = "";
                    splash_status("正在加载书架...");
                    weread_api::getBookshelf(g_shelf, err); // 续期成功重拉
                }
            }
            if (err.indexOf("-2012") >= 0) { // 续期也不行（wr_rt 死了）→ 扫码
                Serial.println("[login] 续期失败，进入扫码登录");
                if (do_qr_login()) {
                    err = "";
                    splash_status("正在加载书架...");
                    if (!weread_api::getBookshelf(g_shelf, err) || g_shelf.empty()) {
                        screen_msg("书架获取失败", err, "点按屏幕重启");
                        wait_tap(600000);
                        ESP.restart();
                    }
                } else {
                    screen_msg("登录未完成", "点按屏幕重启");
                    wait_tap(600000);
                    ESP.restart();
                }
            } else if (err.length() || g_shelf.empty()) {
                screen_msg("书架获取失败", err, "点按屏幕重启");
                wait_tap(600000);
                ESP.restart();
            }
        }
    } else {
        Serial.println("[离线] 跳过书架加载，显示已下载的书");
        // 离线模式：扫描 SD 缓存目录，构造简易书架（只有已下载的书）
        shelf_load_offline();
    }
    Serial.printf("[书架] %d 本%s\n", g_shelf.size(), g_offline_mode ? "（离线模式，只显示已下载）" : "");
    if (!g_offline_mode) {
        sort_shelf_recent();
        shelf_cache_save(); // v0.3.0：在线拉书架成功后保存缓存（离线模式用）
        for (size_t i = 0; i < g_shelf.size(); i++) // 排序后打印，串口序号与屏幕一致
            Serial.printf("  %d. %s [%s] 进度%d%%\n", i + 1, g_shelf[i].title.c_str(), g_shelf[i].bookId.c_str(), g_shelf[i].progress);
    }
    if (!g_offline_mode) g_boot_shelf_synced = true; // 开机已在线拉过书架，无需后台重复拉
    if (g_touch_q) xQueueReset(g_touch_q); // 清掉启动期间的点按
    if (!try_restore_reading()) show_shelf(); // 有睡眠标记则直接回上次阅读页
    g_last_activity = millis();
    g_pf5_seq++; // v3.1: 开机后唤醒 NetActor 执行一次本地章数统计 + 已有进度续传
    g_boot_done = true; // v2.25: setup 彻底完成，放行 Core 0 后台线程
}

void loop() {
    // v3.0: Core 1 单核定时采样 I2C 电源状态缓存（每 5s 一次，彻底消灭 Core 0 跨核碰 I2C！）
    v3_sample_power_if_due();
    // v2.3: 后台同步结果到位后，无感跟进手机最新进度并关闭 Wi-Fi 省电
    apply_bg_pull_sync_if_ready();
    // v2.25: 后台书架刷新/缓存章数统计到位后，主线程安全合入 g_shelf
    apply_bg_shelf_if_ready();

    // v3.10: 翻页后延迟预渲染下一页 + 闲置 2.5s 批量落盘进度（完全移出翻页热路径！）
    if (g_prerender_due_ms && g_screen == SCR_READING && !g_reader_menu_open && (long)(millis() - g_prerender_due_ms) >= 0) {
        g_prerender_due_ms = 0;
        if (!g_touch_q || uxQueueMessagesWaiting(g_touch_q) == 0) prerender_next_page();
    }
    progress_flush_if_dirty(false);

    // v2.19: 右下角时间每跳 1 分钟自动局部刷新（绝不闪动正文）
    refresh_clock_corner_if_minute_changed();

    // 触摸事件（由 touch_task 高频采集，翻页渲染/刷新期间也不丢）
    TouchPoint pt;
    if (g_touch_q && xQueueReceive(g_touch_q, &pt, 0)) {
        g_last_activity = millis();
        g_last_auto_turn_ms = millis();
        switch (g_screen) {
            case SCR_READING:  handle_reading_touch(pt); break;
            case SCR_BOOK:     handle_book_touch(pt.x, pt.y); break;
            case SCR_FONT:     handle_font_touch(pt.x, pt.y); break;
            case SCR_TOC:      handle_toc_touch(pt.x, pt.y); break;
            case SCR_SETTINGS: handle_settings_touch(pt.x, pt.y); break;
            default:           handle_shelf_touch(pt.x, pt.y); break;
        }
    }

    // 处理“单击中间呼出菜单”延迟确认（280ms 内无第二击则立刻呼出菜单，否则已触发双击休眠）
    if (g_center_tap_pending && g_screen == SCR_READING && (millis() - g_center_tap_ms > 280)) {
        g_center_tap_pending = false;
        g_reader_menu_open = true;
        render_page(epd_mode_t::epd_fast, true);
    }

    // 功能 6：自动翻页定时器（仅沉浸阅读且菜单关闭时生效）
    if (g_screen == SCR_READING && !g_reader_menu_open && g_v2.auto_turn_sec > 0 && !g_pages.empty()) {
        if (millis() - g_last_auto_turn_ms >= (unsigned long)g_v2.auto_turn_sec * 1000UL) {
            g_last_auto_turn_ms = millis();
            g_last_activity = millis();
            turn_page(1);
        }
    }

    // 功能 7：180° 倒握自动旋转检测（BMI270 陀螺仪）
    if (g_screen == SCR_READING && !g_reader_menu_open) {
        int new_rot = v2_check_imu_rotation(g_cur_rotation);
        if (new_rot >= 0) {
            g_cur_rotation = new_rot;
            M5.Display.setRotation(g_cur_rotation);
            invalidate_prerender();
            render_page(epd_mode_t::epd_quality, true);
            Serial.printf("[IMU] 检测到 180° 倒握，旋转屏幕至 %d\n", g_cur_rotation);
        }
    }

    // 功能 9：蓝牙翻页器轮询
    if (g_screen == SCR_READING && g_v2.ble_pager_enabled) {
        int ble_delta = ble_pager_poll_delta();
        if (ble_delta != 0) {
            g_last_activity = millis();
            turn_page(ble_delta);
        }
    }

    // 后台封面到位重绘：在书架页且整批预取结束、安稳 1.5s 后补一次渲染（每批最多一次）
    if (g_shelf_cover_new) {
        static unsigned long last_cr = 0;
        if (g_screen != SCR_SHELF) g_shelf_cover_new = 0;
        else if (millis() - g_shelf_cover_new > 1500 && millis() - last_cr > 8000) {
            g_shelf_cover_new = 0;
            last_cr = millis();
            show_shelf(true);
        }
    }

    // 串口指令
    if (Serial.available()) {
        g_last_activity = millis();
        String line = Serial.readStringUntil('\n');
        line.trim();
        if (line.startsWith("CFG ")) {
            File f = open_config_write();
            if (f) { f.print(line.substring(4)); f.close(); Serial.println("[cfg] 已写入"); WR.loadConfig(); }
            return;
        }
        // 翻页/返回/功能入口（串口等价触摸，调试用）
        if (line == "n") { turn_page(1); return; }
        if (line == "p") { turn_page(-1); return; }
        if (line == "s") { show_shelf(); return; }
        if (line == "t") { show_toc(); return; }
        if (line == "set") { render_settings(); return; }
        if (line == "dark") { g_v2.dark_mode = !g_v2.dark_mode; v2_settings_save(); invalidate_prerender(); render_page(epd_mode_t::epd_quality, true); return; }
        if (line == "sync") { sync_with_cloud(true, true); return; }
        if (line == "sleep") { enter_sleep(); return; }
        if (line == "bench") {
            unsigned long b0 = millis();
            for (int k = 0; k < 5; k++) { turn_page(1); delay(350); }
            Serial.printf("[BENCH] 连续翻 5 页总耗时 %lu ms\n", millis() - b0);
            return;
        }
        if (line == "tp") { g_toc_page++; render_toc(); return; } // 目录下一页
        if (line == "tm") { g_toc_page--; render_toc(); return; } // 目录上一页
        if (line.startsWith("ts ")) { // 目录选章 N(1 起)
            int i = line.substring(3).toInt();
            if (i >= 1 && i <= (int)g_chapters.size()) open_chapter(i - 1);
            return;
        }
        if (line == "dl") { download_all(); return; } // 下载整本（测试用）
        if (line == "sp") { g_shelf_page++; show_shelf(true); return; }  // 书架下一页
        if (line == "sm") { g_shelf_page--; show_shelf(true); return; }  // 书架上一页
        if (line == "wifi") { run_provisioning_portal(screen_msg, ""); return; } // 进配网门户
        if (line == "login") { shelf_relogin(); return; }                        // 进扫码登录
        if (line.startsWith("netdiag")) { // 分层网络诊断：不发 cookie，不打印用户内容
            int rounds = line.substring(7).toInt();
            if (rounds <= 0) rounds = 6;
            net_lock();
            network_diag::run((unsigned)rounds);
            net_unlock();
            return;
        }
        if (line.startsWith("netapi")) { // 生产 API 路径压测：发现有 cookie 但只输出脱敏统计
            int rounds = line.substring(6).toInt();
            if (rounds <= 0) rounds = 10;
            net_lock();
            network_diag::run_api((unsigned)rounds);
            net_unlock();
            return;
        }
        if (line == "cookie") { // 导出当前 cookie（调试用，供电脑端脚本测试接口）
            Serial.printf("COOKIE wr_vid=%s wr_skey=%s wr_rt=%s\n",
                          WR.getCookie("wr_vid").c_str(), WR.getCookie("wr_skey").c_str(), WR.getCookie("wr_rt").c_str());
            return;
        }
        if (line == "usb") { // 诊断：USB/充电状态（自动休眠门控用）
            Serial.printf("[usb] GPIO5(USB_DET)=%d isCharging=%d\n",
                          gpio_get_level(GPIO_NUM_5), (int)M5.Power.isCharging());
            return;
        }
        if (line == "time") { // 诊断：当前时钟（签名请求 ct 依赖正确校时）
            Serial.printf("[time] unix=%lu millis=%lu\n", (unsigned long)time(nullptr), (unsigned long)(millis() / 1000));
            return;
        }
        if (line == "status") { // v3.5 只读状态查询（绝不触发刷屏）
            const char* sn = (g_screen == SCR_SHELF) ? "SHELF" : (g_screen == SCR_BOOK) ? "BOOK"
                           : (g_screen == SCR_READING) ? "READING" : (g_screen == SCR_TOC) ? "TOC"
                           : (g_screen == SCR_FONT) ? "FONT" : "SETTINGS";
            Serial.printf("[status] scr=%s book=%s ch=%d/%d page=%d/%d batt=%d%% chg=%d hi_q=%u int_ram=%uKB\n",
                          sn, g_cur_book.title.c_str(), g_ch_idx + 1, (int)g_chapters.size(),
                          g_page + 1, (int)g_pages.size(), (int)g_cached_batt, (int)g_cached_charging,
                          g_net_hi_q ? (unsigned)uxQueueMessagesWaiting(g_net_hi_q) : 0U,
                          (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));
            return;
        }
        if (line == "books") { // 打印当前书架（测试用）
            for (size_t i = 0; i < g_shelf.size(); i++)
                Serial.printf("  %d. %s [%s]\n", i + 1, g_shelf[i].title.c_str(), g_shelf[i].bookId.c_str());
            return;
        }
        if (line == "imgoff") { // 切换当前书插图开关（卡下载时解围用）
            bool now = !book_img_off(g_cur_book.bookId);
            book_img_off_set(g_cur_book.bookId, now);
            Serial.printf("[img] 插图开关 → %s\n", now ? "关" : "开");
            if (g_screen == SCR_READING && !g_pages.empty()) render_page(epd_mode_t::epd_quality, true);
            return;
        }
        if (line == "dbgpages") { // 调试：按渲染走行打印每页首/末行，查页间断行
            int lh = read_line_h(), pg_gap = para_gap(), max_w = page_max_w(), H = 80 + page_area_h();
            for (int pg = 0; pg < (int)g_pages.size(); pg++) {
                Cursor cur = g_pages[pg];
                int y = 80;
                String firstLine, lastLine;
                bool overflow = false;
                while (cur.blk < (int)g_blocks.size()) {
                    ContentBlock& b = g_blocks[cur.blk];
                    if (b.is_image) {
                        if (book_img_off(g_cur_book.bookId)) { cur.blk++; cur.off = 0; continue; }
                        int h = img_block_h(b.text);
                        y += h + lh / 2;
                        cur.blk++; cur.off = 0;
                        if (y > SCREEN_H - 60) { overflow = true; break; }
                        continue;
                    }
                    if (cur.off >= (int)b.text.length()) { cur.blk++; cur.off = 0; continue; }
                    uint8_t st = b.style;
                    int blh = (st == 1) ? lh * 2 : lh;
                    float wsc = (st == 1) ? 2.0f : 1.0f;
                    bool para = (st == 0) && is_para_start(b.text, cur.off);
                    int indent = para ? para_indent_w() : 0;
                    int end = next_line_end(g_read_font, b.text, cur.off, max_w - indent, wsc);
                    String l = b.text.substring(cur.off, end); l.trim();
                    if (l.length()) {
                        int need = blh + ((para && y > 80) ? pg_gap : 0);
                        if (y + need > H && y > 80) { overflow = true; break; }
                        if (para && y > 80) y += pg_gap;
                        if (!firstLine.length()) firstLine = l;
                        lastLine = l;
                        y += blh;
                    }
                    cur.off = end;
                }
                // 渲染停止点 vs 分页器给的下页起点：不一致就是有文本被跳过（断行实锤）
                String gap;
                if (pg + 1 < (int)g_pages.size()) {
                    Cursor nx = g_pages[pg + 1];
                    if (cur.blk == nx.blk && cur.off < nx.off) {
                        gap = g_blocks[cur.blk].text.substring(cur.off, nx.off);
                        gap.trim();
                    }
                }
                Serial.printf("页%d(%d:%d) y=%d 首[%s] 尾[%s]%s%s\n", pg + 1, g_pages[pg].blk, g_pages[pg].off, y,
                              firstLine.substring(0, 30).c_str(),
                              lastLine.substring(0, 30).c_str(),
                              overflow ? "" : "（未满）",
                              gap.length() ? (" 跳过[" + gap + "]").c_str() : "");
            }
            Serial.println("[dbgpages] end");
            return;
        }
        if (line == "wipe") { // 清掉登录态与阅读状态（还原干净机器，测首次开机用）
            if (storage_sd_ok()) {
                SD.remove("/weread/config.json");
                SD.remove("/weread/state.json");
                SD.remove("/weread/progress.json");
            }
            Serial.println("[wipe] 已清除 config/state/progress，重启后进配网门户");
            return;
        }
        if (line == "imgs") { // 导出当前章图片块 URL（图片问题调试用）
            int i = 0;
            for (auto& b : g_blocks) if (b.is_image) Serial.printf("[img块 %d] %s\n", ++i, b.text.c_str());
            Serial.printf("[img块] 共 %d 个\n", i);
            return;
        }
        if (line.startsWith("dbgch ")) { // 调试：拉指定书章走生产解码路径并打印文本（错字定位用）
            int sp = line.indexOf(' ', 6);
            String bid = line.substring(6, sp > 0 ? sp : line.length());
            String cuid = sp > 0 ? line.substring(sp + 1) : "1";
            ChapterEntry ce; ce.chapterUid = cuid;
            std::vector<ContentBlock> blocks;
            String err;
            net_lock();
            bool ok = weread_api::getChapterBlocks(bid, ce, blocks, err);
            net_unlock();
            Serial.printf("[dbgch] ok=%d err=%s 块数=%d\n", ok, err.c_str(), (int)blocks.size());
            int chars = 0;
            for (auto& b : blocks) {
                if (b.is_image) continue;
                Serial.println("----block----");
                Serial.println(b.text);
                chars += b.text.length();
                if (chars > 6000) break;
            }
            Serial.println("[dbgch] end");
            return;
        }
        if (line == "fonts") { // 诊断：列出 /font/*.bin 并逐个试加载
            File dir = SD.open("/font");
            if (!dir) { Serial.println("[fonts] /font 目录打不开"); return; }
            File e;
            while ((e = dir.openNextFile())) {
                String n = e.name();
                if (e.isDirectory() || !n.endsWith(".bin")) { e.close(); continue; }
                // 读 5 字节头：u32 char_count + u8 font_height
                uint8_t hdr[5] = {0};
                int rn = e.read(hdr, 5);
                uint32_t cc = rn == 5 ? (hdr[0] | (hdr[1] << 8) | ((uint32_t)hdr[2] << 16) | ((uint32_t)hdr[3] << 24)) : 0;
                Serial.printf("[fonts] %s 大小=%d 头=%d 字符数=%u 字高=%d ",
                              n.c_str(), (int)e.size(), rn, cc, rn == 5 ? hdr[4] : -1);
                e.close();
                // 试加载到正文字体（不改 g_read_font_path，纯验证）
                EdcFont t;
                bool ok = t.load(n.c_str());
                Serial.printf("→ load=%s\n", ok ? "OK" : "失败");
            }
            dir.close();
            return;
        }
        if (line.startsWith("font ")) { // font N：切到第 N 个字体（同字体页点选）
            if (g_fonts.empty()) show_fonts();
            int i = line.substring(5).toInt();
            if (i >= 1 && i <= (int)g_fonts.size() && g_book_idx >= 0) apply_font(i - 1);
            return;
        }
        // 选书：N = 详情页；N:C = 直读第 C 章（跳过详情，调试用）
        int colon = line.indexOf(':');
        int n = line.toInt();
        int chIdx = (colon > 0) ? line.substring(colon + 1).toInt() : 1;
        if (n >= 1 && n <= (int)g_shelf.size()) {
            if (colon > 0) open_book(n - 1, chIdx);
            else open_book_detail(n - 1);
        }
    }

    // 闲置自动休眠（充电中=接着 USB 就不睡；浅睡不返回；失败兜底会回来继续跑）
    bool usb_in = (M5.Power.isCharging() == m5::Power_Class::is_charging_t::is_charging);
    if (millis() - g_last_activity > AUTO_SLEEP_MS && !usb_in) enter_sleep();

    // keep-alive 会话闲置关闭（释放 DRAM，防后续请求 TLS 内存不足 -0x7F00）
    static unsigned long last_hk = 0;
    if (millis() - last_hk > 5000) {
        last_hk = millis();
        weread_api::housekeeping();
        img_render::housekeeping();
        WR.housekeeping(); // v0.2.8：普通 API 会话也闲置关闭
    }

    // cookie 被服务器轮换后定期落盘（否则重启读旧 cookie → -2012 又要扫码）
    static unsigned long last_ck_save = 0;
    if (WR.cookiesDirty() && millis() - last_ck_save > 60000) {
        last_ck_save = millis();
        WR.saveCookiesToConfig();
        WR.clearCookiesDirty();
        Serial.println("[cfg] 轮换 cookie 已写回");
    }

    // v2 按需短连省电：阅读期间不再后台每 30 秒偷偷重连 Wi-Fi 耗电
    // 仅在开书、唤醒、退出阅读、休眠前或用户手动点同步/全刷时短连 Wi-Fi，用完即断。
    delay(5);
}

// ESP-IDF 兼容入口：创建独立任务运行 setup/loop
#ifdef __cplusplus
extern "C"
{
#endif
    static void MainTask(void *pvParameters)
    {
        setup();
        while (true) {
            loop();
        }
    }

    void app_main(void)
    {
        BaseType_t rc = xTaskCreatePinnedToCore(MainTask, "MainTask", 32768, NULL, 2, NULL, 1);
        (void)rc;
    }
#ifdef __cplusplus
}
#endif
