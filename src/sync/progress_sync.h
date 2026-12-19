#pragma once

#include <Arduino.h>
#include <string>

class BookHandle;

struct ProgressSyncConfig
{
    bool enabled = false;
    std::string server_url;       // e.g. "http://192.168.1.100:8765" or "https://sync.example.com"
    std::string api_token;        // matches server .env API_TOKEN
    std::string device_id = "papers3-01";
    bool auto_connect_wifi = true;
    bool auto_pull_on_open = true;
    bool auto_push_on_sleep = true;
    uint32_t timeout_ms = 4000;
};

/**
 * PaperS3 <-> 中转服务 <-> 微信读书 进度同步客户端
 * 配置文件位于 SD 卡根目录: /sync_config.json
 * 迁移至云服务器时只需修改 SD 卡中的 server_url，无需重新编译固件。
 */
class ProgressSync
{
public:
    static bool loadConfig(bool force_reload = false);
    static const ProgressSyncConfig &getConfig();

    // 打开书籍时拉取云端进度；若微信读书侧更新则自动跳转并保存书签
    static bool pullAndApply(BookHandle *book);

    // 切书或进入锁屏休眠前上报当前阅读进度
    static bool pushProgress(BookHandle *book, uint32_t reading_seconds = 60);

private:
    static bool ensureWiFiConnected(bool &opened_by_sync);
    static void releaseWiFiIfNeeded(bool opened_by_sync);
    static bool isSyncableBook(const BookHandle *book);

    static ProgressSyncConfig s_cfg;
    static bool s_cfg_loaded;
};

