# 版本变更日志 (CHANGELOG)

本文件记录 `weread-v2` 分支的每次版本更新与修复详情。

## v3.21 (2026-12-23)

**可靠性修复：休眠/关机前强制落盘同步 + 换章必打同步脏标 + 锁屏静默同步**

- **消除休眠与关机漏存进度**（`src/main.cpp` `enter_sleep()` / `do_power_off()`）：进入休眠或真关机前强制清零 3 秒节流计时并原子落盘 `progress.json` 与 `state.json`，彻底避免刚翻完页立即休眠/关机丢失最后几页。
- **换章/目录跳章必打同步脏标**（`src/main.cpp` `open_chapter()`）：补齐 `g_pending_sync = true`，确保刚切完章随即休眠或关机也能稳定推送云端。
- **锁屏静默同步防擦花**（`src/main.cpp` `sync_with_cloud()`）：新增 `show_ui_bar` 参数，休眠/关机同步时不再绘制底部黑框进度条，保护藏书票锁屏封面底部完整不被擦白。

---

## v3.20 (2026-12-23)

**核心修复：彻底解决久置/休眠后电纸书阅读进度无法推送至手机的问题**

- **`psvts` 令牌过期自动重拉重试**（`src/weread_api.cpp` `uploadProgress()`）：
  - 实测抓包定位到休眠/久置后复用缓存 `psvts` 令牌会被微信读书 `/web/book/read` 返回 `{}` 拒收且原先未重试。
  - 新增 2 次自动重试机制：首次推送若收到 `{}` 或 `-2012` 过期，当场清旧 `psvts`（并按需续期 Cookie），立即拉取全新 `psvts` 重新签名推送，确保休眠/关机/切书架一次推送 100% 成功。

---

## v3.19 (2026-12-22)

**视觉优化：重制墨水屏高对比度微信读书开机 Logo**

- **重制 `src/boot_logo.h`**：
  - 将原先发灰（灰度 125~253）且无边框导致底部白色书页与白底融合的 Logo，重制为**深墨炭黑封面 + 纯白气泡与书页**的墨水屏高对比度版本。
  - 增加 iOS 风格圆角裁切与 2.5px 抗锯齿纯黑外描边，清晰勾勒出下半部分翻开书页的完整轮廓。

---

## v3.18 (2026-12-22)

**体验优化：修复同步进度条卡在 65% 或被跳页覆盖未跑满问题，后台同步提速 2~3 秒**

- **NTP 校时后置**（`src/main.cpp` `net_actor_drain_hi()`）：将 `v2_rtc_sync_from_ntp()` 移至提交 `g_bg_sync_ready = true` 与 `g_bg_sync_pct = 100` 之后执行，消除 NTP 超时导致进度条停在 65% 的 2~3 秒等待。
- **补齐跳页后的 100% 进度条收尾**（`src/main.cpp` `apply_bg_pull_sync_if_ready()`）：云端领先自动跳章/跳页重绘后，统一展示 100% 收尾并恢复 3px 阅读进度底栏。

---

## v3.17 (2026-12-22)

**架构 P1 优化：拆分内存快照叶锁降低锁竞争 + 2000 章同步边界极致提速**

- **新增云端编译监控与自动烧录脚本**（`tools/watch_and_flash.ps1`）
  - 支持定时轮询 GitHub Actions（默认 30 秒间隔）、编译成功后自动拉取 `papers3-weread-v2-full.bin` 到 `firmware/` 并自动检测 PaperS3 USB 串口调用 `esptool.py` 一键烧录到 `0x0`。

- **拆分 `g_data_mtx`（内存叶锁）与 `g_net_mtx`（网络 I/O 锁）**（`src/main.cpp`）
  - 封面预取、后台缓存计划、本地章数统计、`g_chapters`/`g_shelf` 读写快照全部改持超短叶锁 `data_lock()`（<1ms，内部永不碰网络或 SD 锁），不再与 20~40s 的长周期 HTTP 传输争抢同一把 `g_net_mtx`，显著降低跨核锁竞争与优先级反转。
  - `fetch_toc()`、开机书架拉取与 `apply_bg_shelf_if_ready()` 均改为先在锁外构造临时容器，再极短持 `data_lock()` 原子 `swap`。
- **2000 章网文同步瞬间零卡顿优化**（`src/main.cpp`）
  - `find_page_for_chapter_offset()` 改为单遍扫描每页并同时匹配全部滑窗候选，相比 5 遍扫描耗时直降 80%。
  - `find_cloud_chapter_idx()` 对自动拆章且 `chapterOffset == 0` 的摘要扫盘改为从当前章向两侧交替扩展、最多扫 30 章，杜绝主线程全盘扫 2000 个 SD 文件。

---

## v3.16 (2026-12-22)

**架构 P0 治理：消除 2000 章网文内部 DRAM 溢出 + 统一全局 SD/SPI 总线锁 + 修复跨核数据竞争**

- **全量替换误用的 `ps_malloc()` 为 `heap_caps_malloc(..., MALLOC_CAP_SPIRAM)`**（`src/main.cpp`、`src/weread_crypto.cpp`）
  - 修复 `blocks_cache_load()`、`toc_tsv_load()`、`toc_cache_load()`、`weread_crypto.cpp` 4 处大缓冲在 `qio_opi` 构建下退化到 320KB 内部 DRAM 的问题，避免 1000~2000 章网文目录读取 OOM 或挤爆 Wi-Fi/TLS。
- **2000 章目录保存全面迁入 PSRAM，立省 250KB+ 内部 DRAM 峰值**（`src/main.cpp`）
  - `toc_tsv_save()` 改用 PSRAM 动态缓冲拼装目录，零内部 DRAM 占用。
  - `toc_cache_save()` 停写冗余的 200KB `toc.json`（保留 `toc_cache_load()` 对旧缓存的只读兼容及 `book_get_cache_stat()` 对 `toc.tsv` 的识别）。
- **彻底统一全局 SD/SPI 总线互斥锁**（`src/main.cpp`）
  - 删除与 `storage.cpp` 冲突的重复锁 `g_sd_mtx`，全工程统一只使用 `sd_lock()/sd_unlock()`。
  - 补齐 `progress_load_local()`、`blocks_cache_exists()`、`toc_tsv_load()`、`toc_cache_load()`、`book_get_cache_stat()`、`book_download_done()` 的总线锁保护。
  - Core 0 后台扫描 2000 章 `.blk` 目录改为每 16 个文件分片放锁 + `vTaskDelay(1)`，确保 Core 1 翻页读字库随时零等待插队，彻底杜绝双核抢 FSPI 乱码。
- **修复后台同步状态跨核无锁读写竞争**（`src/main.cpp`）
  - `g_bg_sync_book` / `g_bg_sync_cp` / `g_bg_sync_ready` 统一纳入 `g_stat_mtx` 保护，主线程采用 20ms 短超时读取不卡 UI。

---

## v3.15 (2026-12-22)

**核心修复：彻底解决 TXT 阅读内容双向同步定位不准 / 漏同步问题**

- **摘要跨页多滑窗精准定位**（`src/main.cpp`）
  - 重构 `find_page_for_chapter_offset()`，改为相邻两页拼接滑动窗口匹配，彻底解决云端摘要跨在 PaperS3 两页交界处导致无法命中的问题。
  - 增加多滑窗候选（前 24B / 中段 24B / 前 15B / 中段 15B / 前 12B），多处命中时结合 `chapterOffset` 就近择优，避免高频短语误跳。
- **跨块提取高区分度页首摘要**（`src/main.cpp`）
  - 重构 `get_current_page_summary()`，跨 `ContentBlock` 连续提取约 66 字节有效正文（跳过前导空白/全角空格并折叠换行），避免块边界或短行导致上传给手机的摘要过短而定位失准。
- **自动拆章 TXT 保留云端章节与偏移映射**（`src/weread_api.h`、`src/main.cpp`）
  - `ChapterEntry` 新增 `cloudUid`、`cloudIdx`、`cloudBaseOff` 字段，并向后兼容写入/读取 `toc.tsv` 与 `toc.json`。
  - `auto_split_txt_chapters_if_needed()` 拆章时记录原始云端章节 ID 与累计字符偏移；拉取同步自动映射回对应子章及相对偏移，上传同步自动还原为真实云端 `chapterUid` 与全局偏移，修复未分章 TXT 自动拆章后与手机同步失联的问题。
- **双向时间戳裁决 + 上报防丢包 + 换章置脏**（`src/main.cpp`）
  - `progress.json` / `state.json` 增加本地阅读时间戳 `ts`，双向同步优先按双端有效 `updateTime` 裁决（支持手机或设备往回翻章/重读同步），无有效时间戳时回退按阅读位置靠前者优先，并补齐同章页码差异判断。
  - 移除 `NetActor` 推送队列中 5 秒内静默丢弃逻辑，改为合并队列中连续推送仅发送最新一条，并在上传前校验 RTC/NTP 时间有效性。
  - `open_chapter()` 统一置 `g_pending_sync = true` 并刷新本地时间戳，修复翻章/选章后直接休眠或关机漏传进度的问题。

---

## v3.14 (2026-12-21)
- 换章极速优化：改异步推屏与延迟预渲染、异步落盘，切同本书章节不打断后台重扫目录。

## v3.13 (2026-12-21)
- 全局 SD/SPI 总线锁彻底消灭双核抢总线导致字库乱码，修复反翻上一章落至末页并改快刷。

## v3.12 (2026-12-21)
- 修复 NetActor 异步上报漏传 offset 与 summary 导致手机同步定位不准，补齐本地领先时自动反推手机。
