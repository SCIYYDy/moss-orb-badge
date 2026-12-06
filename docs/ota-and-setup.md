# OTA 升级、「设置」应用与首次使用流程、存储技术债设计文档

> 对应任务：Phase 2 · 任务 C（`p2-ota-setup`，含需求变更 `msg_f0bdbafe3544`）  
> 目标平台：ESP32-S3（Waveshare ESP32-S3-Touch-AMOLED-1.75-C，466×466 圆屏，16 MB Flash / 8 MB OPI PSRAM）与 macOS 桌面模拟器

---

## 1. 「设置」应用与首次使用流程

### 1.1 主页入口与按键约定

- **主页第 6 个应用（末位）**：「设置」（`id = "settings"`，[ui/apps/orb_app_settings.c](../ui/apps/orb_app_settings.c)），在 [ui/apps/orb_apps.c](../ui/apps/orb_apps.c) 注册为第 6 个应用；主页光球图标为冷灰/银白拉丝质感 8 齿齿轮光球（`ORB_ART_SETTINGS`），与 MOSS、电子挂画、电子沙漏、贪吃蛇、会议纪要风格统一。
- **取消长按 PWR 打开系统页**：不再占用 PWR 长按事件，**PWR 长按完整留给任务 B（深度睡眠）**；短按 PWR 在非首次配置/非 OTA 写入期间维持返回主页。
- **单套职责划分**：手机网页 `/setup` **只负责填写 MOSS API Key 与固件/字库 OTA 上传**，亮屏时间、亮度、提示音、恢复出厂等设备设置仅在板端「设置」应用调节，不做两套。

### 1.2 首次使用开机状态机

开机完成 `orb_platform_fs_init()`、`orb_net_init()`、字库挂载与 `orb_ui_init()` 后，主流程调用 `orb_sys_boot_evaluate()`（[ui/sys/orb_sys_setup.c](../ui/sys/orb_sys_setup.c)）：

```
开机启动
  ├─ NVS 无已保存 Wi-Fi 凭据
  │     └─► 自动进入「设置」应用（onboarding 锁定模式）→ 自动弹出 BLE 配网页（orb_sys_prov）
  │           └─► Wi-Fi 配网并连上路由器拿到 IP
  │                 ├─ 已有 API Key ──► 自动结束首次使用并回到主页（Home）
  │                 └─ 无 API Key   ──► 自动跳转至「设置 → API Key → 扫码设置」二维码页
  ├─ 有 Wi-Fi 凭据，但 NVS 无 MOSS API Key
  │     └─► 自动进入「设置」应用（onboarding 锁定模式）→ 直接停在「API Key → 扫码设置」页
  │           └─► 手机扫码打开 http://<board-ip>/setup?token=<一次性> 提交 Key
  │                 └─► 板子调用非计费 GET /v1/models 校验
  │                       ├─ 失败：屏幕实时显示红色错误原因（不消耗 token，可直接重试）
  │                       └─ 通过：写 NVS → 屏幕实时显示绿色「配置成功 ••••末4位」
  │                                → 1.5s 后自动结束首次使用并返回主页
  └─ 有 Wi-Fi 凭据且已有 API Key
        └─► 直接停留在主页（Home）
```

> 实现细节：`firmware/components/orb_net/orb_net_wifi.c` 在检测到 NVS 中已有 SSID 时，在发起 `esp_wifi_connect()` 前立即将状态置为 `ORB_WIFI_CONNECTING` 并填充已保存 SSID，消除开机检测竞态；首次使用期间禁用右滑与短按 PWR 退回主页，确保 Wi-Fi 与 API Key 都配好后才回主页。

### 1.3 「设置」应用结构（7 项大行列表 + 二级/三级页）

主界面为纯黑底 `#000000` 竖向滚动大行列表（卡片 `312×74 px`，一屏完整呈现 3–4 行，每行左侧极简几何图标 + 标题 + 当前值，零缺字、零裁切）；点入对应二级页，右滑返回上一级（三级回二级、二级回列表、列表回主页）：

1. **Wi-Fi**：列表首行同时展示网络名与局域网 IP；二级页展示连接状态 / 网络名 / IP，提供 **「重新配网」** 按钮进入已有 BLE 配网页（若 ESP32-S3 本次开机已释放 BLE 控制器内存，则清除 Wi-Fi 凭据后提示并自动重启进入 BLE 配网）。
2. **API Key**：列表显示「已设置 ••••末4位」或「未设置」；二级页展示当前状态并提供两个动作：
   - **「扫码设置」**：展示指向 `http://<ip>/setup?token=<一次性>` 的二维码，手机提交后板端用非计费 `GET /v1/models` 校验通过才写 NVS，**屏幕实时同步显示成功脱敏回显或失败原因**。
   - **「擦除 Key」**（仅已设置时可点）：**长按 1.5 秒环形进度确认**（`lv_arc` 0→100% + `orb_feedback`），确认后调用 `orb_moss_live_shutdown()` / `orb_meeting_live_shutdown()` / `orb_frame_live_shutdown()` **断开正在用 Key 的云连接**，再通过 `orb_net_clear_api_key()` 擦除 NVS 中的 `moss_api_key`。
3. **亮屏时间**：单选 `30 秒` / `1 分钟` / `5 分钟` / `永不`，调用 `ui/orb_power.h` 的 `orb_power_get/set_screen_off_s()`（值 `30 / 60 / 300 / 0`，KV 键名 `pwr_off_s`）。
4. **亮度**：居中的 270° **LVGL 圆弧滑块（`lv_arc`）**，范围 `20–100%`，中心 76px 实时数值，拖动即时生效并调用 `orb_power_get/set_brightness()`（KV 键名 `pwr_bright`）；本页仅响应左缘右滑返回，避免与圆弧拖动冲突。
5. **提示音**：`开启` / `关闭`，沿用 `orb_feedback_is_muted()` / `orb_feedback_set_muted()`（KV 键名 `fb_mute`）。
6. **固件升级**：列表显示当前 `git describe` 版本号；二级页展示版本与运行分区槽位，提供 **「检查更新」**（异步拉取 `manifest.json` 并在发现新版时提供「立即升级」）和 **「网页上传固件」**（展示 `/setup?token=<一次性>` 二维码），两种途径写入时均触发全局 OTA 圆环进度屏。
7. **恢复出厂**（移交他人前清理个人数据）：**长按 2 秒环形进度确认**，调用 `orb_settings_execute_factory_reset()` 依次执行并校验结果：
   - **先同时闭锁三类写入屏障并递增重置代次**：`orb_reset_barrier_begin()`（冻结全部 Web 变更入口并递增代次）、`orb_meeting_persist_barrier_begin()`（冻结会议纪要持久化）与 `orb_media_write_barrier_begin()`（冻结 `/media` ORBM 写入）；
   - 断开 MOSS / Meeting / Frame 活跃云连接，并等待在途 OTA worker（`orb_ota_quiesce_for_reset()`）、Web 写入者（`orb_reset_barrier_wait_quiesce()`）及 `/media` 写入者（`orb_media_write_barrier_wait_quiesce()`）安全停止或取消后再开始擦除；已通过令牌验证但在途等待外部请求的 Web 请求（如等待 `/v1/models` 返回后再落盘的 `/api/setup/key`）在提交前校验代次，旧代次一律返回 `503` 拒写；
   - 通过各模块导出的幂等清理 API 与区分 `ORB_KV_NOT_FOUND` / `ORB_KV_ERR_IO` 的 `orb_platform_kv_*_ex()` 接口擦除并复核：API Key（`orb_net_clear_api_key()` 内部已按 `OK / NOT_FOUND` 判成并回读核验 `NOT_FOUND`，设置层不再重复擦 `"moss_api_key"`，仅验证 `!orb_net_has_api_key()`）、Wi-Fi（`orb_net_clear_wifi()`）、电子挂画（`orb_media_wipe_all()`）、会议纪要与 6 个 `mtg_last_*` KV（`orb_meeting_notes_wipe_all()` + 仅回读核验 `NOT_FOUND` 不重复擦）、OTA 事务/暂存/备份文件与 `ota_manifest`/`ota_txn`/旧 `ota_txn_*` KV（`orb_ota_factory_reset()`）；
   - 擦除并复核剩余应用与系统 KV（`pwr_off_s`、`pwr_bright`、`fb_mute`、`hg_min`、`snake_best`、`moss_duplex_tip`），任何 KV I/O 读/删错误均明确计入失败汇总而非误判为空；
   - **汇总全部清理结果通过后**才显示「已重置，正在重启...」并触发重启；若任一步骤失败则释放三个冻结标志（代次保持递增）、显示失败模块汇总（`重置失败: ...`）、不重启并允许长按重试。

### 1.4 网页 `/setup` 接口规范

页面位于 [web/setup.html](../web/setup.html)，经 `firmware/components/orb_web/pack_assets.py` 预 gzip 嵌入固件，零外部 CDN 依赖；`firmware/components/orb_web/orb_web.c` 与 `sim/src/sim_web.c` 实现完全一致：

| 路径 | 方法 | 鉴权 | 说明 |
|---|---|---|---|
| `/setup` | `GET` | 仅局域网来源 | 设置与 OTA 单页应用；自动读取 `?token=<once>`；自动摘要与可选手动核对框分离并绑定当前文件（防换文件沿用旧 SHA） |
| `/api/setup/status` | `GET` | 仅局域网来源 | Wi-Fi SSID、IP、`has_api_key`、后 4 位 `api_key_masked`、固件/字库版本、`ota_protocol_version`（当前 `2`）与槽位 |
| `/api/setup/key` | `POST` | 局域网 + 一次性 `X-Orb-Token` | 严格 JSON 校验（超限 413 / 超时 408 / 畸形 400 / 重置中 503）；调用 `orb_setup_validate_api_key()`（非计费 `GET /v1/models`）；提交前校验重置代次，旧代次返回 `503` 不写 NVS；成功写 NVS、轮换 token 并统一通知二维码刷新；**失败返回 422/502、实时通知屏幕且不消耗 token** |
| `/api/ota/status` | `GET` | 仅局域网来源 | OTA 状态、进度、版本、槽位、`ota_protocol_version`、回滚待确认标志（不泄露 `reboot_token`） |
| `/api/ota` | `POST` | 局域网 + 一次性 `X-Orb-Token` | **强制要求 64 位十六进制 `X-Orb-Sha256`**（缺失/非法返回 400）；经统一事务句柄 `orb_ota_stream_*_ex` 流式写 `app` 或 `assets`（带总时限、空闲超时与每片重置检测），并发/待重启锁定返回 `409`，空间不足返回 `507`，重置中返回 `503`，成功轮换 token 并返回一次性 `reboot_token` |
| `/api/ota/check` | `POST` | 局域网（自定义地址须 `X-Orb-Token`） | 默认/已配置地址支持局域网无令牌检查；**自定义不同 `manifest_url` 必须携带有效令牌且仅允许合规 HTTPS（配置上限 240 B）+ 有界重定向（≤5 跳，单跳 `Location` 上限 2 KiB 放 PSRAM）**；返回含 `ota_protocol_version`；JSON 超限返回 413、畸形/非对象返回 400 |
| `/api/ota/apply` | `POST` | 局域网 + 一次性 `X-Orb-Token` | 严格 JSON 与协议校验；获取统一 `ONLINE` 独占句柄启动后台在线组合升级任务，轮换主令牌时**立即走统一回调 `on_token_rotated` 刷新屏端二维码**，返回一次性 `reboot_token` |
| `/api/ota/reboot` | `POST` | 局域网 + `reboot_token` | **先验 `orb_ota_can_reboot()`，经 `orb_ota_commit_reboot()` 延迟提交 NVS 事务与 `esp_ota_set_boot_partition()` 并原子切换为 `REBOOTING`**；未完成返回 `409 Conflict`，提交落盘失败返回 `500` 且均不消耗令牌；重置中返回 `503` |
| `/api/ota/cancel` | `POST` | 局域网 + `reboot_token` 或主令牌 | 显式安全取消 `READY_REBOOT` 事务（常规路径未触碰 `otadata`，防御路径先确保当前槽 `VALID` 且候选槽在 `otadata` 中失效后再清事务与暂存；若回退写入失败则原样保留事务与暂存并返回失败），无待重启事务时返回 `409` |

- **统一令牌轮换通知**：所有会轮换主令牌的路径（`/api/media`、`/api/setup/key`、`/api/ota`、`/api/ota/apply`、消费主令牌的 `/api/ota/reboot` 及 `orb_web_rotate_token()`）均通过 `on_token_rotated` 回调统一触发 `main.c` 刷新屏端二维码，避免在线升级启动后下载失败导致屏端二维码残留过期令牌。

- **Key 回显脱敏**：后端与页面仅回显末 4 位（`****xxxx` / 屏幕 `••••xxxx`），短于 5 字符仅返回 `****`；认证头与临时栈缓冲使用 `volatile` 循环即时清零。

### 1.5 乐鑫官方 ESP BLE Provisioning App 自定义 endpoint 调研结论

- **结论**：App Store / Google Play 上架的乐鑫成品 App（**ESP BLE Provisioning**）**不支持**向固件自定义 protocomm endpoint（如早期 `"orb-config"`）输入任意业务数据；自定义 endpoint 仅通过官方原生 SDK（`ESPDevice.sendData(path:data:)` / `sendDataToCustomEndPoint`）或 `esp_prov.py` CLI 暴露。
- **决策**：主路径彻底改为 **BLE 仅配 Wi-Fi → 局域网 `/setup` 填 Key**；`orb_net_wifi.c` 中的 `"orb-config"` 仅保留作开发期 CLI 兼容（可通过 `ORB_NET_DISABLE_LEGACY_BLE_KEY_EP` 关闭），不再作为主路径。

### 1.6 局域网明文 HTTP 传 Key 风险与缓解措施

- **固有风险**：局域网 `http://<lan-ip>/setup` 为明文 HTTP，同 Wi-Fi 网段内恶意监听或 ARP 欺骗可能窃取 `api_key` 与一次性 `token`。板端未采用自签名 HTTPS，是因为内网动态 IP 无法签发公信 CA 证书，手机相机扫码会触发强安全阻断且显著增加内部 DRAM 压力。
- **已落地缓解**：
  1. 48-bit 随机一次性扫码令牌（`X-Orb-Token`），成功写操作后立即轮换；
  2. 严格局域网来源校验（`peer_is_lan()` 仅放行 RFC1918 私网与回环地址）；
  3. 仅回显后 4 位、日志不打印明文 Key、内存用毕清零；
  4. 前端内置纯 JS FIPS 180-4 SHA-256，克服明文 HTTP 非安全上下文禁用 `crypto.subtle` 的限制；
  5. `/setup` 页面明示仅在可信家庭 Wi-Fi 或个人热点下提交。

---

## 2. NVS 加密评估结论（不开）

> **最终决策**：**主人已决定不开启 NVS 加密**。代码与配置保持默认关闭，且**不提供任何开启开关**。

- **技术评估依据**：
  - ESP32-S3 的两种官方 NVS 加密方案——**HMAC 外设方案**（`CONFIG_NVS_SEC_KEY_PROTECT_USING_HMAC`）与 **Flash Encryption 方案**（`CONFIG_NVS_SEC_KEY_PROTECT_USING_FLASH_ENC`）——均会在首次启动或烧录配置时**不可逆地烧录芯片 eFuse**（消耗 `BLOCK_KEYx` 或永久改变 Flash 加密引导流程），对个人桌面开发/调试与后续二手重置维护成本过高。
  - 本设备为个人随身桌面摆件，在用户交接前已提供**「设置 → 恢复出厂」**（长按 2 秒彻底擦除 NVS API Key、Wi-Fi、媒体与设置），在物理移交场景下足以防护凭据泄露。
- **构建产物核查**（`firmware/sdkconfig`）：
  - `# CONFIG_NVS_ENCRYPTION is not set`
  - `# CONFIG_FLASH_ENCRYPTION_ENABLED is not set`
  - `# CONFIG_SECURE_BOOT is not set`

---

## 3. OTA 升级设计

### 3.1 回滚保护与开机自检

- 在 [firmware/sdkconfig.defaults](../firmware/sdkconfig.defaults) 开启 `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`。
- **HAL / 显示 / 触控初始化失败也进入回滚重启**：`firmware/main/main.c` 中当 `orb_hal_init() != ESP_OK` 时，立即调用 `orb_ota_init()` 检查是否处于 `PENDING_VERIFY`，若是则以 `display_ok = false` 调用 `orb_ota_run_boot_self_test()` 触发回滚重启，不再静默返回导致坏启动卡死。
- **LVGL 自检探针静态生命周期**：自检探针信号量改用静态 `StaticSemaphore_t`（永不 `vSemaphoreDelete`）+ 原子代次/武装标志（`gen`/`armed`）+ 超时后在 LVGL 锁内尽力 `lv_async_call_cancel()`，彻底消除 3 秒超时后晚到回调对已释放句柄 `xSemaphoreGive` 的 UAF 风险。
- 处于 `ESP_OTA_IMG_PENDING_VERIFY` 的新固件开机完成初始化后，由 `orb_ota_run_boot_self_test()` 检查 8 项条件：开机字库事务应用无失败（`!s_boot_assets_apply_failed`）、`/media` 挂载无失败（`!s_boot_media_mount_failed`）、显示初始化、UI 初始化、字库就绪、`orb_net_init()` 通过、LVGL 任务 3 秒异步探针存活、内部堆空闲 `>= 32 KiB`。全部通过才调用 `esp_ota_mark_app_valid_cancel_rollback()` 并清理字库回滚备份 `/media/.ota_assets_bak.bin`，否则立即回滚重启。
- **刻意不要求当前 Wi-Fi 路由器在线**，防止用户在无网环境或换路由器开机导致合法新固件被误回滚。

### 3.2 两种升级途径、`manifest.json` 与长重定向策略

1. **网页上传（`POST /api/ota`）**：通过「设置 → 固件升级 → 网页上传固件」扫码打开 `/setup`，前端纯 JS 计算 SHA-256（与可选手动核对框分离并按文件序号 `fileSeq` 绑定，哈希就绪前禁用提交按钮），**强制携带 `X-Orb-Sha256`**；4 KB 流式写入目标 OTA 槽位（带总时限 180 s / 空闲 30 s 超时），首包校验 ESP32-S3 镜像头（`0xE9`、`chip_id=0x0009`、`esp_app_desc_t`），末包复核全量 SHA-256 后设置启动分区，返回一次性 `reboot_token` 提示重启；屏幕与网页同步刷新进度。
2. **在线检查（`POST /api/ota/check` + `POST /api/ota/apply`）**：从可配置 URL（默认 `https://github.com/SCIYYDy/moss-orb-badge/releases/latest/download/manifest.json`，持久化于 NVS `ota_manifest`，配置上限 `ORB_OTA_CONFIG_URL_MAX = 240 B`）读取清单；固件侧严格限制 `https://`（模拟器允许回环测试）并采用手动有界重定向循环（`disable_auto_redirect = true`，最多 5 跳，逐跳校验 HTTPS 并阻断 HTTPS→HTTP 降级）。针对 GitHub Releases / AWS S3 签名跳转 URL 往往超过 340 字符的实际场景，重定向 `Location` 独立采用 **`ORB_OTA_REDIRECT_URL_MAX = 2048 B`（分配在 PSRAM，`buffer_size_tx = 3072`）并显式检测截断**（超限立即拒绝）。
3. **打包与发布脚本**：
   - [tools/fonts/pack_assets.py](../tools/fonts/pack_assets.py) 支持 `--resource-version N`（默认 `1`），保持 ORBA 头偏移 4 固定为容器格式版本 `1`，并在包内写入受头 CRC32 保护的 `"orb_assets_meta.json"`（`{"format_version":1,"resource_version":N}`）；
   - [tools/release/make_manifest.py](../tools/release/make_manifest.py) 自动解析 `orb_badge.bin` 的 `esp_app_desc_t.version`（`git describe`）与 `assets.bin` 的 `orb_assets_meta.json`，在清单顶层输出 `ota_protocol_version`（默认 `2`），在 `assets` 下分别输出 `format_version` 与 `resource_version`（并将 `resource_version` 与 `--min-assets-version` 对比，不再用容器格式版本冒充资源版本），本地生成并 `--verify` `manifest.json`（**不发布 GitHub Release**）。

### 3.3 统一 OTA 所有权、原子持久恢复与协议版本门控（R5 加固）

- **统一 OTA 独占所有权（R5 阻塞 1）**：
  - 在线（`ONLINE`）、手工流式（`MANUAL`）、待重启（`READY_REBOOT`）、重启中（`REBOOTING`）与恢复出厂（`RESETTING`）共用单一 `orb_ota_owner_t` 状态机与单调非零 `orb_ota_txn_handle_t` 句柄，句柄贯穿 `orb_ota_stream_{begin,write,end,abort}_ex()` 全生命周期。
  - 在线 worker 启动时拿到 `ONLINE` 独占句柄，在字库暂存（`defer_commit = true`）与 app 下载之间的空隙**绝不释放所有权**；此期间任何手工字库/固件上传均返回 `ORB_OTA_ERR_BUSY`（HTTP `409`）。
  - 事务提交后所有权锁定在 `READY_REBOOT`，拒绝所有新 OTA 直到调用 `orb_ota_commit_reboot()` 重启，或经 `orb_ota_cancel_pending()` / `POST /api/ota/cancel` 显式安全回退启动槽并清暂存与事务；`orb_ota_factory_reset()` 与 `orb_ota_request_reboot()` 走同一所有权协调路径，重置前先通知并等待在线 worker 退出。
- **单 blob 原子持久事务与非破坏性 `/media` 挂载（R5 阻塞 2）**：
  - 所有事务状态与备份摘要合并为一个 168 字节自校验结构 `ota_txn_record_t`（含魔数 `OTXN`、协议版本、状态、`target_slot`/`prev_slot`、`app_sha`/`assets_sha`/`bak_sha` 与 IEEE CRC32），通过 `txn_save_and_verify()` 以单条 NVS blob `"ota_txn"` 落盘并**立即回读 `memcmp` 校验**。
  - `firmware/main/main.c` 开机先无条件调用 `orb_ota_apply_pending_assets_on_boot()`：先读 NVS `"ota_txn"`，再调用 `orb_platform_fs_init_with_policy(allow_format)`——默认 `format_if_mount_failed = false`，**仅当 NVS 无 I/O 错误且无待处理/恢复事务时才允许自动格式化**，杜绝唯一回滚备份 `/media/.ota_assets_bak.bin` 在挂载异常时被格式化销毁。
  - 擦除 `assets` Flash 前，将旧字库备份摘要与 `APPLYING` 状态合并为**一次** `txn_save_and_verify()` 提交；若写/提交/回读任一失败则立即中止并**不触碰 Flash**；`/media` 挂载失败或持久写失败均会置位失败标志并传入 `orb_ota_run_boot_self_test()`，确保 `PENDING_VERIFY` 新固件不会被误确认。
- **跨旧固件回滚约束：OTA 事务协议版本 v2 门控（R5 阻塞 3 设计取舍）**：
  - **现实前提**：当前硬件尚未到货，**没有任何外部设备运行过历史提交 `d57c370`**，所有实板的首次安装均通过 USB 烧录当前最新固件。因此无需在板端维护跨历史 NVS 键格局的复杂迁移路径，采用低成本协议版本门控即可彻底防止不兼容组合升级。
  - **协议约束**：当前运行固件与 `manifest.json` 均上报 `ota_protocol_version = 2`（`/api/setup/status`、`/api/ota/status`、`/api/ota/check`、`/api/info` 均有暴露）。**只有当前运行固件的 OTA 事务协议版本 `>= 2` 时才允许组合 OTA（`app + assets`）**；协议版本 `< 2` 的固件只允许 `app-only` 升级——若清单要求 `min_assets_version > cur.assets_version` 则直接返回 `ORB_OTA_ERR_VERSION_MATCH` 拒绝，若字库为可选项则自动降级为 `app-only`（不修改 `assets` 分区）。
- **ORBA 容器格式版本与资源版本分离**：
  - ORBA 头偏移 4 固定为容器格式版本 `ORB_ORBA_FORMAT_VERSION = 1`（与零拷贝加载器 `orb_fonts.c` 严格匹配）。
  - 字库资源版本（`resource_version`）由可选 CRC32 保护元数据条目 `"orb_assets_meta.json"`（`{"format_version":1,"resource_version":N}`）携带，兼容旧版 4 条目 ORBA v1 包（默认资源版本 `1`）。升级时将清单声明的 `format_version`、`resource_version`/`version`、`min_assets_version`、CRC32 与实际包内容交叉校验。
- **无持久暂存空间时不原地擦写 `assets` & 回收前复核**：
  - **已选方案 A（保留原字库并返回空间错误 `ORB_OTA_ERR_SPACE` / HTTP `507`）**，彻底移除原地擦写 `mmap` 字库路径。
  - **不选方案 B（新增第二个 2 MB `assets_1` 分区）的理由**：当前 16 MB Flash 分区表仅余 384 KiB 未分配空间，新增 2 MiB `assets_1` 必须将 `media`（FATFS）从 6.5 MiB 压缩至 4.5 MiB（-31%），直接挤压电子挂画与会议纪要容量，且会破坏分区表兼容性。
  - **低空间零误删会议纪要（R8 阻塞 2 加固）**：`/media` 空间紧张时，无论是 `POST /api/media` 还是 `assets` OTA，均先在 PSRAM 内完整预校验整个包，并在真正写入与提交阶段采用**两级可恢复回收事务（`orb_notes_reclaim_txn_*`）**：
    1. **Tier 1（当前剩余空间 `>= payload + 4 KiB`）**：不删任何纪要，先执行 `open → 分块 write → close/fsync → rename/atomic_replace`；仅在提交成功后才回收最旧纪要以补足提交后保留余量（挂画 `32 KiB`、单字库 `64 KiB`、组合 OTA `cur_assets + 96 KiB`）；任一写盘/重命名失败删 **0** 份纪要。
    2. **Tier 2（当前剩余空间 `< payload + 4 KiB` 但 `free + notes >= required`）**：通过 `orb_notes_reclaim_txn_begin()` 将最小前缀的最旧纪要完整快照至 PSRAM 后再临时移除释放空间；若无法安全完成快照（如超配额/内存不足），直接返回 HTTP `507` / `ORB_OTA_ERR_SPACE` 且删 **0** 份纪要；随后执行 `open → write → close/fsync → rename/atomic_replace`，**仅在提交成功后**调用 `orb_notes_reclaim_txn_commit()` 释放快照并补足保留余量，任一步失败则先删临时文件再调用 `orb_notes_reclaim_txn_rollback()` 原样还原全部被暂移纪要（精确字节内容与原始 `mtime`，若正处于恢复出厂屏障则不还原）。

### 3.3.1 第三轮复验加固（R8）

1. **取消 App OTA 不再暴露已取消镜像（R8 阻塞 1）**：
   - **ESP-IDF v5.5.5 依据**：在开启 `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y` 时，`components/app_update/esp_ota_ops.c:113–121, 581–596` 中 `esp_ota_set_boot_partition()` 会把目标槽以 `ESP_OTA_IMG_NEW` 写入另一 `otadata` 扇区。若下载完成即提前切槽，取消时再次调用 `esp_ota_set_boot_partition(running)` 会把当前槽写成 `NEW` 而将已取消的候选槽留在另一有效扇区；随后重启时 `components/bootloader_support/src/bootloader_utility.c:398–404, 447–451` 会把当前槽由 `NEW → PENDING_VERIFY`，若此时断电则下次重启标为 `ABORTED` 并选中已取消槽启动。
   - **修复方案**：`stream_end_locked()` 校验完成后只锁定 `READY_REBOOT` 并在内存中暂存候选分区与待提交事务，**推迟 NVS `ota_txn` 写入与 `esp_ota_set_boot_partition()` 至用户显式确认重启的 `orb_ota_commit_reboot()`**（网页 `POST /api/ota/reboot` 与屏端 `READY_REBOOT` 轻触确认均走该入口；网页端先调用 `orb_ota_commit_reboot()` 成功再消耗 `reboot_token`，落盘失败返回 `500` 可直接重试）。因此 `READY_REBOOT` 期间断电或取消始终保持原运行槽的 `VALID` 扇区不动。
   - **防御性回退与失败闭环**：若因异常路径启动槽已被切走，`revert_boot_partition_to_running()` 严格按序执行 `esp_ota_set_boot_partition(running)` → `esp_ota_mark_app_valid_cancel_rollback()`（保证当前槽立刻为 `VALID` 而非 `NEW`，对应 `esp_ota_ops.c:912–942`）→ `esp_ota_invalidate_inactive_ota_data_slot()`（擦除已取消候选扇区，对应 `esp_ota_ops.c:1041–1097`）并复核后置条件；若回退写入失败，`orb_ota_cancel_pending()` 与 `orb_ota_factory_reset()` 立即返回 `false`，**绝不清理 `ota_txn` 与暂存文件**。
   - **模拟器真实双扇区建模**：`sim/src/sim_ota.c` 按 ESP-IDF v5.5.5 语义完整建模双扇区 `otadata[2]`（`ota_seq`、CRC32、`NEW / PENDING_VERIFY / VALID / INVALID / ABORTED`、`bootloader_utility.c` 选择与回滚），覆盖「取消→重启→未确认即断电→再重启」与回退写失败回归。
2. **无 Key 时恢复出厂幂等化（R8 重要 1）**：
   - `orb_net_clear_api_key()`（固件 `orb_net_wifi.c` 与模拟器 `sim_net.c`）改为调用 `orb_platform_kv_erase_ex()`，将 `ORB_KV_OK` 与 `ORB_KV_NOT_FOUND` 均视为成功并立即回读 `orb_platform_kv_get_str_ex() == ORB_KV_NOT_FOUND`，仅在 KV I/O 错误时返回 `false`；同时 `orb_platform_kv_erase()` 亦按 `OK || NOT_FOUND` 幂等返回。
   - `ui/apps/orb_app_settings.c` 删除对 `"moss_api_key"` 的重复擦除、`mtg_last_*` 改为仅回读 `NOT_FOUND`，并在单独「擦除 Key」长按确认页检查返回值；`sim/src/sim_platform.c` 为 KV 增加类型标签（`I32 / STR / BLOB`），对齐 ESP-IDF NVS 的类型隔离语义。
3. **旧字库三态检查、组合 OTA 强制备份与 NVS 整区擦除保守启动（R8 重要 2）**：
   - **三态检查**：`inspect_installed_assets_partition()` 与模拟器同构函数拆分为 `ASSETS_INSPECT_VALID`（完好）、`ASSETS_INSPECT_INVALID`（已读通但确认为空/损坏）与 `ASSETS_INSPECT_ERR_CHECK`（找不到分区、Flash 读 I/O 错误或 OOM）。
   - **强制备份门控**：在线组合 OTA 在下载前、`stream_begin_locked(defer_commit=true)` 与开机应用三处均执行门控——遇 `ASSETS_INSPECT_ERR_CHECK` 一律拒绝组合 OTA；从已正常运行的确认槽发起的组合 OTA 写入 `OTA_TXN_FLAG_REQUIRE_BAK`，开机 `orb_ota_apply_pending_assets_on_boot()` 遇 `ERR_CHECK` 或 `INVALID` 时**禁止跳过备份直接擦写 Flash**，立置失败标志令 `PENDING_VERIFY` 自检失败并回滚至旧槽；单槽单独字库 OTA（`ORB_OTA_TARGET_ASSETS`）仍允许修复空白/损坏的 `assets` 分区。
   - **NVS 初始化整区擦除故障路径**：按 ESP-IDF v5.5.5 `components/nvs_flash/src/nvs_pagemanager.cpp:131`，全新出厂全 `0xFF` Flash 调用 `nvs_flash_init()` 直接返回 `ESP_OK`（仍走新板首次自动格式化 `/media` 路径）；仅当既有 NVS 满页损坏或版本不兼容返回 `ESP_ERR_NVS_NO_FREE_PAGES` / `ESP_ERR_NVS_NEW_VERSION_FOUND` 时，`firmware/components/orb_hal/orb_hal_platform.c` 才会执行 `nvs_flash_erase()`（且不再 `ESP_ERROR_CHECK` 崩溃，而是返回错误）并锁存 `s_nvs_erased_on_boot = true`（经 `orb_platform_nvs_was_erased_on_boot()` 暴露）。因整区擦除已丢失先前的 `ota_txn` 记录，`orb_ota_apply_pending_assets_on_boot()` 检测到 `nvs_erased == true` 后强制进入**保守启动路径**：
     - 挂载 `/media` 强制 `allow_format = false`，绝不自动格式化销毁 `/media/.ota_assets_bak.bin`；
     - **绝不擦写**失去事务校验绑定的 `/media/.ota_assets.bin`；
     - 若当前处于 `PENDING_VERIFY` 新槽：置位 `s_boot_assets_apply_failed = true`、保留备份并让自检失败触发 Bootloader 回滚回已验证旧槽；
     - 若当前处于已确认槽或回滚后的旧槽：若在位 `assets` 经检查为 `VALID` 则保持原样并清理残余暂存/备份；若确认为 `INVALID` 且存在 `/media/.ota_assets_bak.bin`，则对该备份执行完整 ORBA 结构与 CRC32 校验后尽力恢复回 Flash（若为 `ERR_CHECK` 则维持保守不动且保留备份）。

### 3.3.2 第四轮复验收尾加固（R10）

1. **移除「先删纪要 + 内存快照回滚」路径（R10 阻塞 1）**：
   - **背景**：R8 的 Tier 2 紧空间回收先将会议纪要读入 PSRAM 快照再删除磁盘纪要，一旦后续暂存写入与快照回写双双失败（如媒体卷掉线/持续 I/O 错误）或中途掉电，已删纪要将永久丢失。
   - **设计取舍**：彻底删除 `orb_notes_reclaim_txn_*` 快照回收代码（[ui/sys/orb_notes_policy.h](../ui/sys/orb_notes_policy.h)、[ui/sys/orb_sys_setup.c](../ui/sys/orb_sys_setup.c)）。在字库暂存（`orb_ota.c` / `sim_ota.c`）和挂画上传（`orb_web.c` / `sim_web.c`）中，**新文件提交前绝不删除任何会议纪要**——若不删纪要即放不下（`free_b < size + 4096`），立即返回空间不足（`ORB_OTA_ERR_SPACE` / HTTP `507`）；仅当新文件原子提交（`rename` / `orb_media_atomic_replace`）成功后，才按保留规则清理旧纪要维持余量。
   - **回归用例**：`test_r10_blocker1_persistent_fault_preserves_notes`（同时阻断暂存写入与纪要回写，复验字库 OTA、流中途空间收缩与挂画上传三路径下纪要文件数、内容与总字节数均零损失）。
2. **跨启动 NVS 重建后的字库备份保护与恢复（R10 阻塞 2）**：
   - **背景**：`s_nvs_erased_on_boot` 仅在 NVS 整区擦除当次启动为 `true`。若早刷 `assets` 中途断电、回滚启动时发生 NVS 重建且 `/media` 当次不可用，再下一次重启时 `nvs_erased == false` 且无 `ota_txn`，原逻辑会允许自动格式化 `/media` 或无条件删除 `/media/.ota_assets_bak.bin`。
   - **设计取舍**：不再把备份保护绑定在单次启动标志 `s_nvs_erased_on_boot` 上。开机 `orb_ota_apply_pending_assets_on_boot()`（及 `sim_ota.c` 同构路径）在 `txn_st == NONE` 且非 `PENDING_VERIFY` 时，先检查在位 `assets` 分区状态，仅当确认 `ASSETS_INSPECT_VALID` 时才允许 `/media` 首次自动格式化；统一 `nvs_erased || txn_st == NONE` 后的备份处理——`PENDING_VERIFY` 绝不删备份；确认槽/回滚槽上若 `assets` 为 `INVALID` 则校验 `/media/.ota_assets_bak.bin` 的 ORBA/CRC32 并恢复回 Flash，若为 `ERR_CHECK` 或恢复失败则保留备份；**备份文件仅在确认当前在位 `assets` 有效且无任何事务/待校验槽需要它时才允许删除**。
   - **回归用例**：`test_r10_blocker2_nvs_erase_next_boot_recovers_backup`（早刷中途断电 → 回滚启动 NVS 重建且 `/media` 不可用 → 下次启动复核 `allow_format == false`、`ERR_CHECK`/恢复断电保留备份、`/media` 恢复后成功还原 v1 字库再清备份）。

### 3.4 模拟器与实板 OTA 差异

| 维度 | ESP32-S3 实板（`firmware/components/orb_ota/`） | macOS 模拟器（`sim/src/sim_ota.c`） |
|---|---|---|
| 镜像头 / ORBA CRC32 / SHA-256 | mbedTLS 真实全量校验 + ORBA 格式/资源版本交叉校验 | 纯 C FIPS 180-4 SHA-256 + 同口径镜像头/ORBA 交叉校验 |
| 存储、双扇区 `otadata` 与 KV | `esp_ota_*` 真实双扇区 `otadata` + NVS 类型化 KV；`assets` 经 `/media/.ota_assets.bin` 与备份 `/media/.ota_assets_bak.bin` 按槽应用与回滚恢复 | 真实 ESP-IDF v5.5.5 双扇区 `otadata[2]` 模型（`NEW/PENDING_VERIFY/VALID/INVALID/ABORTED`）+ 类型化 KV + 路径级 FS 故障注入（`open/short-write/close-fsync/rename`）+ NVS 擦除与旧字库检查故障注入 |
| 重启与回滚 | 真实 `esp_restart()` + Bootloader `PENDING_VERIFY` 回滚 + HAL 失败回滚 | `sim_ota_test_simulate_boot()` 完整镜像 Bootloader 双扇区选择/回滚、未确认断电与旧版字库恢复逻辑 |

---

## 4. 两项技术债清理

1. **删除重复的 `orb_web_fs.*`**：已删除 `firmware/components/orb_web/orb_web_fs.{h,c}`，[orb_web.c](../firmware/components/orb_web/orb_web.c) 全面改用统一的 [ui/orb_platform_fs.h](../ui/orb_platform_fs.h) 与 [ui/media/orb_media.h](../ui/media/orb_media.h)。
2. **会议纪要保留上限与挂画预写回收**：
   - 接口：[ui/sys/orb_notes_policy.h](../ui/sys/orb_notes_policy.h)，实现：[ui/apps/meeting/orb_meeting_live.c](../ui/apps/meeting/orb_meeting_live.c)。
   - `/media/notes/` 保留上限为 **最近 20 份文件** 或 **总计 1 MiB（`1,048,576 B`）**，**先到者触发**，按 `(mtime, filename)` 升序删最旧。
   - 写入新纪要或网页 `POST /api/media` 上传挂画、字库 OTA 暂存前，先做容量与格式校验；**新文件提交前绝不删除任何已有纪要**，不删纪要即放不下时直接返回 `507` / `ORB_OTA_ERR_SPACE`，仅在新文件原子提交成功后按保留规则清理旧纪要维持余量。

---

## 5. 固件体积与 DIRAM 变化（`idf.py size`）

对比第三轮复验基线 `p2pre`（`32278f8`）、合入 R9 后的 `p2pre`（`cd2194a`）与当前 R8 最终构建（ESP-IDF v5.5.5，目标 `esp32s3`）：

| 指标 | 第三轮基线 `p2pre` (`32278f8`) | 合入 R9 后 `p2pre` (`cd2194a`) | R8 基线 `p2pre` (`499331d`) | R10 最终构建 | 纯 R10 变化（较 `499331d`） | 说明 |
|---|---:|---:|---:|---:|---:|---|
| `orb_badge.bin` | `2,759,392 B` (`0x2a1ae0`) | `2,766,272 B` | `2,772,512 B` (`0x2a4e20`) | **`2,772,192 B` (`0x2a4ce0`)** | **`-320 B`** | 3.5 MiB 分区剩余 `897,824 B` (**24.46% 空闲**；移除快照回收逻辑净减代码) |
| Total image size | `2,759,267 B` | — | `2,772,391 B` | **`2,772,075 B`** | **`-316 B`** | 含 R10 全部 3 项修复 |
| **DIRAM Used** | **`170,103 B` (49.77%)** | **`170,415 B` (49.86%)** | **`170,599 B` (49.92%)** | **`170,599 B` (49.92%)** | **`0 B` (0.00%)** | 剩余 **`171,161 B`** / `341,760 B`（低于 50%） |
| ├ DIRAM `.text` | `117,971 B` (34.52%) | — | `118,155 B` (34.57%) | `118,155 B` (34.57%) | `0 B` | |
| ├ DIRAM `.data` | `33,264 B` (9.73%) | — | `33,264 B` (9.73%) | `33,264 B` (9.73%) | `0 B` | |
| ├ DIRAM `.bss` | `17,840 B` (5.22%) | — | `18,152 B` (5.31%) | `18,152 B` (5.31%) | `0 B` | |
| └ DIRAM `.vectors` | `1,028 B` (0.30%) | — | `1,028 B` (0.30%) | `1,028 B` (0.30%) | `0 B` | |
| Flash Code (`.text`) | `2,119,948 B` | — | `2,129,944 B` | `2,129,532 B` | `-412 B` | |
| Flash Data | `567,108 B` | — | `570,068 B` | `570,164 B` | `+96 B` | |
| `assets.bin` | `1,466,032 B` | `1,466,032 B` | `1,466,032 B` | **`1,466,032 B`** | **`0 B`** | 含 `orb_assets_meta.json`（2 MiB 分区剩余 **30.1%**） |

- **栈与控件核查**：`orb_ota_worker`（8 KB）、`orb_ota_chk`（6 KB）、`httpd`（10 KB）均使用**内部 SRAM 栈**以安全访问 Flash / NVS / FATFS；R10 移除快照回收代码后仅保留小栈帧清理路径（`orb_ota_apply_pending_assets_on_boot` 768 B）；`python3 tools/stack/check_stack_frames.py` 8/8 调用链与 14/14 自测全部通过；仅使用已开启的 LVGL 控件（`ARC` / `FLEX` / `IMAGE` / `LABEL` / `LINE` / `QRCODE`）。

---

## 6. 设计取舍与合并注意事项（供独立代码审查 & 指挥合并）

1. **与任务 B 的 `ui/orb_power.h` 电源管理合并**：
   - 新增头文件 [ui/orb_power.h](../ui/orb_power.h)，并已合入任务 B 的强符号实现 [ui/orb_power.c](../ui/orb_power.c)（原先的临时弱符号桩已移除）。
2. **范围外最小改动清单（请指挥合并核对）**：
   - [ui/orb_orb_art.h](../ui/orb_orb_art.h) & [ui/orb_orb_art.c](../ui/orb_orb_art.c)：末尾追加 `ORB_ART_SETTINGS` 枚举与冷灰/银白 8 齿齿轮光球渲染，供 `orb_launcher.c` 渲染主页第 6 个应用。
   - [ui/orb_platform_net.h](../ui/orb_platform_net.h)：追加 `orb_net_clear_api_key()` 与 `orb_net_clear_wifi()` 声明（由 `orb_net_wifi.c` 和 `sim_net.c` 实现）。
   - [ui/orb_app.c](../ui/orb_app.c)（`+8 / -3` 行）：仅在 `orb_ui_tick()` 中增加 `!orb_sys_is_home_blocked()` 门控（防止首次配置/OTA 写入中短按 PWR 退出）、调用 `orb_sys_tick(now_ms)`、以及在 `orb_sys_is_overlay_active()` 时跳过底层 `process_pointer()`；**完全不触碰 PWR 长按，完整留给任务 B**。
3. **字库覆盖验证**：
   - `python3 tools/fonts/check_coverage.py` 全量通过（`ui_20`、`ui_26`、`ui_36` 均为 0 缺字）；R1 新增提示文案严格复用已收录汉字及 ASCII 模块标签，不增加字库重生成负担。
4. **截图自查发现并修复的真实缺陷**：
   - 修复 `lv_layer_top()` 默认可滚动导致右滑关闭覆盖层后残留 `+71 px` 弹性偏移的问题（显式清 `LV_OBJ_FLAG_SCROLLABLE` / `SCROLL_CHAIN` 并用 `lv_obj_delete_async()`），同步修复 `orb_sys_prov.c`。
   - 优化「设置」首行 Wi-Fi 为「首行右对齐 SSID + 次行青色 IP」并固定行高 `24 px`，彻底消除长 SSID+IP 换行裁切；精简亮度页底部提示为单行。

---

## 7. 截图自查清单（`docs/screenshots/p2pre/ota-setup/`）

共 18 张，已全部逐张目视核查通过（脚本：[sim/scripts/p2_ota_setup_capture.txt](../sim/scripts/p2_ota_setup_capture.txt)）：

- `01_home_6th_settings.png`：主页轮播第 6 个应用「设置」（银白齿轮光球 + 6 指示点）
- `02_settings_list_top.png`：设置列表首屏（Wi-Fi SSID+IP / API Key 已设置 ••••9f2a / 亮屏时间 / 亮度）
- `03_settings_list_scrolled.png`：设置列表滚动后（亮度 / 提示音 / 固件升级 / 恢复出厂）
- `04_settings_wifi.png`：Wi-Fi 二级页（状态 / 网络 / IP / 重新配网）
- `05_settings_apikey_unset.png`：API Key 二级页（未设置态，擦除 Key 灰显禁用）
- `06_settings_apikey_qr.png`：API Key 扫码设置二维码页（`/setup?token=...`）
- `07_settings_apikey_qr_ok.png`：扫码设置实时结果反馈（绿色边框 + `配置成功 ••••9f2a`）
- `08_settings_apikey_set.png`：API Key 二级页（已设置态 `MOSS Key ••••9f2a`，擦除 Key 激活）
- `09_settings_apikey_erase_hold.png`：擦除 Key 长按 1.5s 环形进度确认（65% 实拍）
- `10_settings_screen_off.png`：亮屏时间单选页（30 秒 / 1 分钟 / 5 分钟 / 永不）
- `11_settings_brightness.png`：亮度 270° 圆弧滑块（20–100%，中心 80%）
- `12_settings_sound.png`：提示音开启 / 关闭单选页
- `13_settings_ota.png`：固件升级二级页（版本号 / 槽位 / 检查更新 / 网页上传固件）
- `14_settings_factory_reset_hold.png`：恢复出厂长按 2s 环形进度确认（64% 实拍）
- `15_first_use_auto_ble_prov.png`：首次使用无 Wi-Fi → 开机自动进设置 BLE 配网
- `16_first_use_auto_apikey_qr.png`：首次使用有 Wi-Fi 无 Key → 开机自动停在设置「首次配置」扫码页
- `17_ota_flashing_64pct.png`：OTA 写入进度 64%
- `18_ota_ready_reboot.png`：OTA 校验通过 100% 提示重启

---

## 8. 实板验证 TODO 清单（未烧录、未碰串口）

- [ ] **首次使用全链路**：擦除 NVS 上电 → 确认自动进「设置」弹出 BLE 配网 → 用官方 ESP BLE Provisioning App 配 Wi-Fi → 自动切到「设置 → API Key 扫码设置」→ 手机填错 Key 确认屏幕实时报 401 且可不重扫重试 → 填对 Key 确认仅显后 4 位并 1.5s 后自动回主页 → 重启确认直进主页。
- [ ] **「设置」7 项实板联调**：验证 Wi-Fi 重新配网（含 BLE 内存已释放时清凭据自动重启路径）、擦除 Key 长按 1.5s 断开 MOSS/Meeting 连接、亮屏时间与亮度调节（与任务 B `orb_power` 强符号实现联调，验证实际息屏与背光调节）、提示音静音开关。
- [ ] **恢复出厂实测**：长按 2s 确认后，检查 NVS Key/Wi-Fi/设置与 `/media/` 挂画/纪要均已清空，重启后自动进入首次使用流程。
- [ ] **组合 OTA 事务与全断电点实板演练**：在双槽均含可启动镜像的实板上实测：字库暂存后 app 失败/断电不改旧字库、早刷 `assets` 中途断电后 Bootloader 回滚旧槽并自动恢复 `/media/.ota_assets_bak.bin`、跨资源版本 ORBA v1（含 `orb_assets_meta.json`）升级与回滚。
- [ ] **显示/触控坏启动回滚与探针实测**：注入 `orb_hal_display_init()` 失败验证 `PENDING_VERIFY` 立即触发回滚重启；验证 `/media` 空间不足返回 `507` 且运行中 `mmap` 字库零损伤。
- [ ] **恢复出厂并发屏障实测**：在会议摘要生成中退出并触发长按 2s 恢复出厂，确认 800 ms 重启前旧纪要绝不复活，且 `ota_manifest`、`hg_min`、`snake_best`、Key/Wi-Fi/挂画/纪要均已清空。
- [ ] **在线升级失败后二维码刷新实测**：在手机 `/setup` 触发在线升级并人为制造下载失败，验证设备端二维码已随主令牌轮换自动刷新且重扫立即生效。
- [ ] **R8 取消 OTA 后连续断电实测**：在双槽均含镜像的实板上发起 app/组合 OTA 至 `READY_REBOOT`，取消后再断电复位两次，读取 `otadata` 验证原运行槽维持 `VALID`、已取消候选槽不可被 Bootloader 选中。
- [ ] **R8/R10 无 Key 恢复出厂与紧空间写盘实测**：先单独擦除 API Key 再长按 2 秒恢复出厂，验证不误报失败且正常重启；在 `/media` 接近满载含多份会议纪要时验证挂画/字库上传直接返回 `507` 且已有纪要零删除，以及 NVS 满页擦除后跨次重启仍自动恢复 `/media/.ota_assets_bak.bin` 且不误格式化 `/media`。
