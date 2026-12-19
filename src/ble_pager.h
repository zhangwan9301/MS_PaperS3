#pragma once
#include <Arduino.h>

// 蓝牙翻页器事件：0=无, +1=下一页, -1=上一页
void ble_pager_set_enabled(bool enabled);
bool ble_pager_is_connected();
int  ble_pager_poll_delta();
