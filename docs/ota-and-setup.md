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
   - **先开启会议持久化写入屏障并递增失效代次**（`orb_meeting_persist_barrier_begin()`），拒收所有旧会议任务的落盘消息与 KV 更新，消除 800 ms 重启窗口内旧纪要复活竞态；
   - 断开 MOSS / Meeting / Frame 活跃云连接；
   - 通过各模块导出的清理 API 擦除并校验：API Key（`orb_net_clear_api_key()`）、Wi-Fi（`orb_net_clear_wifi()`）、电子挂画（`orb_media_wipe_all()`）、会议纪要与 `mtg_last_*` KV（`orb_meeting_notes_wipe_all()`）、OTA 事务/暂存/备份文件与 `ota_manifest`/`ota_txn_*`/`ota_as_*` KV（`orb_ota_factory_reset()`）；
   - 擦除并复核剩余应用与系统 KV（`pwr_off_s`、`pwr_bright`、`fb_mute`、`hg_min`、`snake_best`、`moss_duplex_tip`）并恢复运行默认值；
   - **汇总全部清理结果通过后**才显示「已重置，正在重启...」并触发重启；若任一步骤失败则释放屏障、显示失败模块汇总（`重置失败: ...`）、不重启并允许长按重试。

### 1.4 网页 `/setup` 接口规范

页面位于 [web/setup.html](../web/setup.html)，经 `firmware/components/orb_web/pack_assets.py` 预 gzip 嵌入固件，零外部 CDN 依赖；`firmware/components/orb_web/orb_web.c` 与 `sim/src/sim_web.c` 实现完全一致：

| 路径 | 方法 | 鉴权 | 说明 |
|---|---|---|---|
| `/setup` | `GET` | 仅局域网来源 | 设置与 OTA 单页应用；自动读取 `?token=<once>`；自动摘要与可选手动核对框分离并绑定当前文件（防换文件沿用旧 SHA） |
| `/api/setup/status` | `GET` | 仅局域网来源 | Wi-Fi SSID、IP、`has_api_key`、后 4 位 `api_key_masked`、固件/字库版本与槽位 |
| `/api/setup/key` | `POST` | 局域网 + 一次性 `X-Orb-Token` | 严格 JSON 校验（超限 413 / 超时 408 / 畸形 400）；调用 `orb_setup_validate_api_key()`（非计费 `GET /v1/models`）；成功写 NVS、轮换 token 并统一通知二维码刷新；**失败返回 422/502、实时通知屏幕且不消耗 token** |
| `/api/ota/status` | `GET` | 仅局域网来源 | OTA 状态、进度、版本、槽位、回滚待确认标志（不泄露 `reboot_token`） |
| `/api/ota` | `POST` | 局域网 + 一次性 `X-Orb-Token` | **强制要求 64 位十六进制 `X-Orb-Sha256`**（缺失/非法返回 400）；流式写 `app` 或 `assets`（带总时限与空闲超时），空间不足返回 507，成功轮换 token 并通知二维码刷新，返回一次性 `reboot_token` |
| `/api/ota/check` | `POST` | 局域网（自定义地址须 `X-Orb-Token`） | 默认/已配置地址支持局域网无令牌检查；**自定义不同 `manifest_url` 必须携带有效令牌且仅允许合规 HTTPS + 有界重定向（≤5 跳）**；JSON 超限返回 413、畸形/非对象返回 400（绝不回落默认操作） |
| `/api/ota/apply` | `POST` | 局域网 + 一次性 `X-Orb-Token` | 严格 JSON 与协议校验；启动后台在线组合升级任务（同一事务），轮换主令牌时**立即走统一回调 `on_token_rotated` 刷新屏端二维码**，返回一次性 `reboot_token` |
| `/api/ota/reboot` | `POST` | 局域网 + `reboot_token` | **先验 `orb_ota_can_reboot()`（整笔事务完成且就绪）**，未完成返回 `409 Conflict` 且不消耗令牌；就绪后消费令牌并延迟重启 |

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
- 处于 `ESP_OTA_IMG_PENDING_VERIFY` 的新固件开机完成初始化后，由 `orb_ota_run_boot_self_test()` 检查 7 项条件：开机字库事务应用无失败、显示初始化、UI 初始化、字库就绪、`orb_net_init()` 通过、LVGL 任务 3 秒异步探针存活、内部堆空闲 `>= 32 KiB`。全部通过才调用 `esp_ota_mark_app_valid_cancel_rollback()` 并清理字库回滚备份 `/media/.ota_assets_bak.bin`，否则立即回滚重启。
- **刻意不要求当前 Wi-Fi 路由器在线**，防止用户在无网环境或换路由器开机导致合法新固件被误回滚。

### 3.2 两种升级途径与 `manifest.json`

1. **网页上传（`POST /api/ota`）**：通过「设置 → 固件升级 → 网页上传固件」扫码打开 `/setup`，前端纯 JS 计算 SHA-256（与可选手动核对框分离并按文件序号 `fileSeq` 绑定，哈希就绪前禁用提交按钮），**强制携带 `X-Orb-Sha256`**；4 KB 流式写入目标 OTA 槽位（带总时限 180 s / 空闲 30 s 超时），首包校验 ESP32-S3 镜像头（`0xE9`、`chip_id=0x0009`、`esp_app_desc_t`），末包复核全量 SHA-256 后设置启动分区，返回一次性 `reboot_token` 提示重启；屏幕与网页同步刷新进度。
2. **在线检查（`POST /api/ota/check` + `POST /api/ota/apply`）**：从可配置 URL（默认 `https://github.com/SCIYYDy/moss-orb-badge/releases/latest/download/manifest.json`，持久化于 NVS `ota_manifest`）读取清单；固件侧严格限制 `https://`（模拟器允许回环测试）并采用手动有界重定向循环（`disable_auto_redirect = true`，最多 5 跳，阻断 HTTPS→HTTP 降级与非合规协议）。
3. **生成与校验脚本**：[tools/release/make_manifest.py](../tools/release/make_manifest.py) 自动解析 `orb_badge.bin` 的 `esp_app_desc_t.version`（`git describe`）与 `assets.bin` 的 ORBA v1 头/CRC32，本地生成并 `--verify` `manifest.json`（**不发布 GitHub Release**）。

### 3.3 组合 OTA 原子事务、`assets` 防断电与回滚恢复、ORBA 版本分离

- **组合 OTA 同一事务（阻塞 3）**：
  1. 在线同时升级 `assets` + `app` 时，`assets` 采用 `defer_commit = true` 暂存到 `/media/.ota_assets.bin`，**绝不在 `app` 完成前写 NVS 事务提交标记或发布 `READY_REBOOT` / `reboot_required`**；若 `app` 下载失败或中途断电，清理暂存文件，旧 app 与旧字库完全不受影响，`/api/ota/reboot` 亦受 `orb_ota_can_reboot()` 门控返回 `409`。
  2. 仅当 `assets` 与 `app` **均校验通过**后，将目标槽位、上一槽位、`app` SHA-256/长度、`assets` SHA-256/资源版本/CRC32 打包写入 NVS（`ota_txn_*`，键名 ≤12 字符）并置 `TXN_COMMITTED`，随后才调用 `esp_ota_set_boot_partition()` 并开放 `READY_REBOOT`。
  3. **按槽应用与旧版恢复路径**：重启早期在 `mount_font_assets()` 之前，`orb_ota_apply_pending_assets_on_boot()` 核对当前运行槽位与运行镜像 SHA-256：
     - 若命中目标槽位（新槽）：先将当前 `assets` 分区备份到 `/media/.ota_assets_bak.bin`（记录备份 SHA/大小/版本），写 `TXN_APPLYING`，再刷入已验暂存包并整区回读校验 CRC32+SHA-256，置 `TXN_APPLIED_PEND_OK`；仅当新固件自检全部通过时才删除备份与事务。
     - 若因自检失败或刷写中途断电被 Bootloader 回滚回旧槽位（`running_slot != txn.slot` 且事务处于 `APPLYING` / `APPLIED_PEND_OK`）：启动流程自动使用 `/media/.ota_assets_bak.bin` 恢复旧版 `assets` 分区并复核完整性（若恢复中途再次断电，下次上电继续重试恢复直至完整）。
- **ORBA 容器格式版本与资源版本分离**：
  - ORBA 头偏移 4 固定为容器格式版本 `ORB_ORBA_FORMAT_VERSION = 1`（与零拷贝加载器 `orb_fonts.c` 严格匹配）。
  - 字库资源版本（`resource_version`）由可选 CRC32 保护元数据条目 `"orb_assets_meta.json"`（`{"format_version":1,"resource_version":N}`）携带，兼容旧版 4 条目 ORBA v1 包（默认资源版本 `1`）。升级时将清单声明的 `format_version`、`resource_version`/`version`、`min_assets_version`、CRC32 与实际包内容交叉校验，杜绝“清谎报版本”或不支持的格式版本进入写入。
- **无持久暂存空间时不原地擦写 `assets`（阻塞 4 设计取舍）**：
  - **已选方案 A（保留原字库并返回空间错误 `ORB_OTA_ERR_SPACE` / HTTP `507`）**，彻底移除原 PSRAM 原地擦写正在 `mmap` 的 `assets` 分区代码。
  - **不选方案 B（新增第二个 2 MB `assets_1` 分区）的理由**：当前 16 MB Flash 分区表仅余 384 KiB 未分配空间，新增 2 MiB `assets_1` 必须将 `media`（FATFS）从 6.5 MiB 压缩至 4.5 MiB（-31%），直接挤压电子挂画多帧 ORBM 与会议纪要容量，且会破坏现有设备分区表兼容性（无法通过在线 OTA 无损迁移分区表）。
  - **低空间零误删会议纪要**：`/media` 空间紧张但 `free + notes` 足够时，先在 PSRAM 预校验完整包（头 + 帧表/条目 + CRC32 + SHA-256），确认可提交后再精确回收所需最旧纪要并写盘；无效/超限/中断上传删 **0** 份纪要。

### 3.4 模拟器与实板 OTA 差异

| 维度 | ESP32-S3 实板（`firmware/components/orb_ota/`） | macOS 模拟器（`sim/src/sim_ota.c`） |
|---|---|---|
| 镜像头 / ORBA CRC32 / SHA-256 | mbedTLS 真实全量校验 + ORBA 格式/资源版本交叉校验 | 纯 C FIPS 180-4 SHA-256 + 同口径镜像头/ORBA 交叉校验 |
| 存储与双槽事务 | `esp_ota_*` 写 `ota_0`/`ota_1`；`assets` 经 `/media/.ota_assets.bin` 与备份 `/media/.ota_assets_bak.bin` 按槽应用与回滚恢复 | 内存双槽（`ota_0`/`ota_1`）+ 模拟 `assets` 分区 + 真实 `/media/` 暂存与备份恢复 + 4 处断电故障注入点 |
| 重启与回滚 | 真实 `esp_restart()` + Bootloader `PENDING_VERIFY` 回滚 + HAL 失败回滚 | `sim_ota_test_simulate_boot()` 完整镜像 Bootloader 回滚与旧版字库恢复逻辑 |

---

## 4. 两项技术债清理

1. **删除重复的 `orb_web_fs.*`**：已删除 `firmware/components/orb_web/orb_web_fs.{h,c}`，[orb_web.c](../firmware/components/orb_web/orb_web.c) 全面改用统一的 [ui/orb_platform_fs.h](../ui/orb_platform_fs.h) 与 [ui/media/orb_media.h](../ui/media/orb_media.h)。
2. **会议纪要保留上限与挂画预写回收**：
   - 接口：[ui/sys/orb_notes_policy.h](../ui/sys/orb_notes_policy.h)，实现：[ui/apps/meeting/orb_meeting_live.c](../ui/apps/meeting/orb_meeting_live.c)。
   - `/media/notes/` 保留上限为 **最近 20 份文件** 或 **总计 1 MiB（`1,048,576 B`）**，**先到者触发**，按 `(mtime, filename)` 升序删最旧。
   - 写入新纪要或网页 `POST /api/media` 上传挂画前，先用容量与 ORBM 格式头（低空间时在 PSRAM 全量预校验头/元数据/帧索引/CRC32）排除不可写或畸形请求，**仅在确认可提交后**才按最旧优先回收所需会议纪要；超大、畸形或中断上传删 **0** 份纪要。

---

## 5. 固件体积与 DIRAM 变化（`idf.py size`）

对比 `p2pre` 终验基线（commit `d57c370`，ESP-IDF v5.5.5，目标 `esp32s3`；当前分支已 rebase 到最新 `p2pre` `c4646c2`，合入 R2/R3/R4 + R1 全部修复）：

| 指标 | 终验基线 `p2pre` (`d57c370`) | R1 最终构建（含 `p2pre c4646c2`） | 变化量 | 说明 |
|---|---:|---:|---:|---|
| `orb_badge.bin` | `2,716,896 B` (`0x2974e0`) | `2,745,856 B` (`0x29e600`) | `+28,960 B` (+28.3 KiB) | 3.5 MiB 分区剩余 `0xe1a00` (**25% / 924.2 KiB 空闲**) |
| Total image size | `2,716,767 B` | `2,745,739 B` | `+28,972 B` | 含 R2+R3+R4+R1 全部修复 |
| **DIRAM Used** | **`168,871 B` (49.41%)** | **`169,879 B` (49.71%)** | **`+1,008 B`** | 剩余 **`171,881 B`** / `341,760 B`（仍低于 50%） |
| ├ DIRAM `.text` | — | `117,971 B` (34.52%) | — | |
| ├ DIRAM `.data` | — | `33,248 B` (9.73%) | — | |
| ├ DIRAM `.bss` | — | `17,632 B` (5.16%) | — | 含静态 LVGL 探针 `StaticSemaphore_t` |
| └ DIRAM `.vectors` | `1,028 B` | `1,028 B` (0.30%) | `0 B` | |
| Flash Code (`.text`) | — | `2,108,836 B` | — | |
| Flash Data | — | `564,612 B` | — | 含更新后的 `setup.html.gz`（9,239 B） |

- **栈与控件核查**：`orb_ota_worker`（10 KB）、`orb_ota_chk`（6 KB）、`httpd`（10 KB）均使用**内部 SRAM 栈**以安全访问 Flash / NVS / FATFS；预校验大缓冲放 PSRAM（`orb_net_malloc`）；仅使用已开启的 LVGL 控件（`ARC` / `FLEX` / `IMAGE` / `LABEL` / `LINE` / `QRCODE`）。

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
