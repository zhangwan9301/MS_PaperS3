#pragma once
#include <Arduino.h>
// 启动配网门户（成功后自动重启设备；支持通过 cancel_cb 点击返回随时退出）：
// 开 AP "PaperS3-阅读器"（开放无密码）+ captive DNS + Web 配网页 http://192.168.4.1
void run_provisioning_portal(void (*ui)(const String&, const String&, const String&),
                             const char* boot_error,
                             bool (*cancel_cb)() = nullptr);
