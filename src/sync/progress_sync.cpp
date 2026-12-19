#include "sync/progress_sync.h"

#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <WiFi.h>

#include "SD/SDWrapper.h"
#include "device/wifi_hotspot_manager.h"
#include "globals.h"
#include "text/book_handle.h"

static constexpr const char *SYNC_CONFIG_PATH = "/sync_config.json";

ProgressSyncConfig ProgressSync::s_cfg;
bool ProgressSync::s_cfg_loaded = false;

bool ProgressSync::loadConfig(bool force_reload)
{
    if (s_cfg_loaded && !force_reload)
    {
        return s_cfg.enabled;
    }

    s_cfg = ProgressSyncConfig{};
    s_cfg_loaded = true;

    if (!SDW::SD.exists(SYNC_CONFIG_PATH))
    {
        Serial.println("[SYNC] /sync_config.json not found on SD card, sync disabled");
        return false;
    }

    File f = SDW::SD.open(SYNC_CONFIG_PATH, "r");
    if (!f)
    {
        Serial.println("[SYNC] Failed to open /sync_config.json");
        return false;
    }

    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, f);
    f.close();

    if (err)
    {
        Serial.printf("[SYNC] JSON parse error in %s: %s\n", SYNC_CONFIG_PATH, err.c_str());
        return false;
    }

    s_cfg.enabled = doc["enabled"] | false;
    s_cfg.server_url = doc["server_url"] | "";
    s_cfg.api_token = doc["api_token"] | "";
    s_cfg.device_id = doc["device_id"] | "papers3-01";
    s_cfg.auto_connect_wifi = doc["auto_connect_wifi"] | true;
    s_cfg.auto_pull_on_open = doc["auto_pull_on_open"] | true;
    s_cfg.auto_push_on_sleep = doc["auto_push_on_sleep"] | true;
    s_cfg.timeout_ms = doc["timeout_ms"] | 4000;

    // 去掉 server_url 末尾多余的斜杠
    while (!s_cfg.server_url.empty() && s_cfg.server_url.back() == '/')
    {
        s_cfg.server_url.pop_back();
    }

    if (s_cfg.server_url.empty())
    {
        s_cfg.enabled = false;
    }

    Serial.printf("[SYNC] Config loaded: enabled=%d, url=%s, device=%s\n",
                  s_cfg.enabled ? 1 : 0,
                  s_cfg.server_url.c_str(),
                  s_cfg.device_id.c_str());
    return s_cfg.enabled;
}

const ProgressSyncConfig &ProgressSync::getConfig()
{
    if (!s_cfg_loaded)
    {
        loadConfig(false);
    }
    return s_cfg;
}

bool ProgressSync::isSyncableBook(const BookHandle *book)
{
    if (!book || !book->isOpen())
    {
        return false;
    }
    const std::string &path = book->filePath();
    // 跳过内置示例书（/spiffs/），仅同步用户 SD 卡书籍
    if (path.rfind("/spiffs/", 0) == 0)
    {
        return false;
    }
    return book->getFileSize() > 0;
}

bool ProgressSync::ensureWiFiConnected(bool &opened_by_sync)
{
    opened_by_sync = false;
    if (WiFi.status() == WL_CONNECTED)
    {
        return true;
    }
    if (!s_cfg.auto_connect_wifi || !g_wifi_hotspot)
    {
        return false;
    }
    if (g_wifi_hotspot->connectToWiFiFromToken())
    {
        opened_by_sync = true;
        return true;
    }
    return false;
}

void ProgressSync::releaseWiFiIfNeeded(bool opened_by_sync)
{
    if (opened_by_sync && g_wifi_hotspot)
    {
        g_wifi_hotspot->disconnectWiFiDeferred(200);
    }
}

bool ProgressSync::pullAndApply(BookHandle *book)
{
    if (!loadConfig(false) || !s_cfg.auto_pull_on_open || !isSyncableBook(book))
    {
        return false;
    }

    bool opened_by_sync = false;
    if (!ensureWiFiConnected(opened_by_sync))
    {
        Serial.println("[SYNC] Pull skipped: WiFi unavailable");
        return false;
    }

    g_wifi_http_active = true;
    HTTPClient http;
    String url = String(s_cfg.server_url.c_str()) + "/api/v1/sync/pull";
    http.setTimeout(s_cfg.timeout_ms);
    if (!http.begin(url))
    {
        g_wifi_http_active = false;
        releaseWiFiIfNeeded(opened_by_sync);
        return false;
    }

    http.addHeader("Content-Type", "application/json");
    if (!s_cfg.api_token.empty())
    {
        http.addHeader("X-API-Token", s_cfg.api_token.c_str());
    }

    JsonDocument req;
    req["device_id"] = s_cfg.device_id;
    req["book_name"] = book->getBookName();
    req["file_size"] = (uint64_t)book->getFileSize();
    req["byte_offset"] = (uint64_t)book->position();
    req["digest"] = book->getCurrentDigest();

    String payload;
    serializeJson(req, payload);

    int code = http.POST(payload);
    bool applied = false;

    if (code == 200)
    {
        String body = http.getString();
        JsonDocument resp;
        if (deserializeJson(resp, body) == DeserializationError::Ok)
        {
            const char *action = resp["action"] | "noop";
            if (strcmp(action, "jump") == 0)
            {
                size_t target_offset = (size_t)(resp["target_byte_offset"] | (uint64_t)0);
                if (target_offset < book->getFileSize())
                {
                    size_t target_page = 0;
                    if (book->isPagesLoaded() && book->findPageIndexForPosition(target_offset, target_page))
                    {
                        book->jumpToPage(target_page);
                    }
                    else
                    {
                        book->setPosition(target_offset);
                    }
                    book->saveBookmark();
                    applied = true;
                    Serial.printf("[SYNC] Pulled newer progress -> offset=%u (page=%u)\n",
                                  (unsigned)target_offset,
                                  (unsigned)target_page);
                }
            }
            else
            {
                Serial.printf("[SYNC] Pull result: action=%s\n", action);
            }
        }
    }
    else
    {
        Serial.printf("[SYNC] Pull HTTP error: %d\n", code);
    }

    http.end();
    g_wifi_http_active = false;
    releaseWiFiIfNeeded(opened_by_sync);
    return applied;
}

bool ProgressSync::pushProgress(BookHandle *book, uint32_t reading_seconds)
{
    if (!loadConfig(false) || !s_cfg.auto_push_on_sleep || !isSyncableBook(book))
    {
        return false;
    }

    bool opened_by_sync = false;
    if (!ensureWiFiConnected(opened_by_sync))
    {
        Serial.println("[SYNC] Push skipped: WiFi unavailable");
        return false;
    }

    g_wifi_http_active = true;
    HTTPClient http;
    String url = String(s_cfg.server_url.c_str()) + "/api/v1/sync/push";
    http.setTimeout(s_cfg.timeout_ms);
    if (!http.begin(url))
    {
        g_wifi_http_active = false;
        releaseWiFiIfNeeded(opened_by_sync);
        return false;
    }

    http.addHeader("Content-Type", "application/json");
    if (!s_cfg.api_token.empty())
    {
        http.addHeader("X-API-Token", s_cfg.api_token.c_str());
    }

    JsonDocument req;
    req["device_id"] = s_cfg.device_id;
    req["book_name"] = book->getBookName();
    req["file_size"] = (uint64_t)book->getFileSize();
    req["byte_offset"] = (uint64_t)book->position();
    req["digest"] = book->getCurrentDigest();
    req["reading_seconds"] = reading_seconds;

    String payload;
    serializeJson(req, payload);

    int code = http.POST(payload);
    bool ok = (code == 200);
    Serial.printf("[SYNC] Push result: HTTP %d, book=%s, offset=%u\n",
                  code,
                  book->getBookName().c_str(),
                  (unsigned)book->position());

    http.end();
    g_wifi_http_active = false;
    releaseWiFiIfNeeded(opened_by_sync);
    return ok;
}

