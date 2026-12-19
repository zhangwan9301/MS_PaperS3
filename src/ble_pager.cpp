#include "ble_pager.h"
#include "sdkconfig.h"

static bool s_ble_enabled = false;
static bool s_ble_connected = false;

void ble_pager_set_enabled(bool enabled) {
    if (s_ble_enabled == enabled) return;
    s_ble_enabled = enabled;
#if defined(CONFIG_BT_ENABLED) && CONFIG_BT_ENABLED
    Serial.printf("[BLE] 蓝牙翻页器 %s\n", enabled ? "已开启扫描" : "已关闭");
#else
    if (enabled) {
        Serial.println("[BLE] 提示：当前固件为保证 TLS 内存充裕未启用 BT 栈，已保留开关配置");
    }
    s_ble_connected = false;
#endif
}

bool ble_pager_is_connected() {
    return s_ble_enabled && s_ble_connected;
}

int ble_pager_poll_delta() {
    if (!s_ble_enabled) return 0;
    return 0;
}
