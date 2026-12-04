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
7. **恢复出厂**（移交他人前清理个人数据）：**长按 2 秒环形进度确认**，依次执行：
   - 断开 MOSS / Meeting / Frame 活跃云连接；
   - 擦除 NVS API Key（`orb_net_clear_api_key()`）与 Wi-Fi 配置（`orb_net_clear_wifi()`）；
   - 删除 `/media/` 下所有 `.orbm` 挂画、`/media/notes/` 全部会议纪要与 `/media/.ota_assets.bin`；
   - 擦除 `pwr_off_s`、`pwr_bright`、`fb_mute`、`ota_manifest_url`、`ota_assets_pend`、`ota_assets_ver` 等 KV 并恢复运行默认值；
   - 触发重启（实板 `esp_restart()`，模拟器模拟重启并自动调用 `orb_sys_boot_evaluate()` 进入首次使用流程）。

### 1.4 网页 `/setup` 接口规范

页面位于 [web/setup.html](../web/setup.html)，经 `firmware/components/orb_web/pack_assets.py` 预 gzip 嵌入固件，零外部 CDN 依赖；`firmware/components/orb_web/orb_web.c` 与 `sim/src/sim_web.c` 实现完全一致：

| 路径 | 方法 | 鉴权 | 说明 |
|---|---|---|---|
| `/setup` | `GET` | 仅局域网来源 | 设置与 OTA 单页应用；自动读取 `?token=<once>` 并清洗地址栏历史 |
| `/api/setup/status` | `GET` | 仅局域网来源 | Wi-Fi SSID、IP、`has_api_key`、后 4 位 `api_key_masked`、固件/字库版本与槽位 |
| `/api/setup/key` | `POST` | 局域网 + 一次性 `X-Orb-Token` | 调用 `orb_setup_validate_api_key()`（非计费 `GET /v1/models`）；成功写 NVS、轮换 token 并通知屏幕；**失败返回 422/502、实时通知屏幕错误原因且不消耗 token** |
| `/api/ota/status` | `GET` | 仅局域网来源 | OTA 状态、进度、版本、槽位、回滚待确认标志（不泄露 `reboot_token`） |
| `/api/ota` | `POST` | 局域网 + 一次性 `X-Orb-Token` | 流式写 `app` 或 `assets`，校验头/CRC32/SHA-256，成功轮换 token 并返回一次性 `reboot_token` |
| `/api/ota/check` | `POST` | 仅局域网来源 | 读取可配置 `manifest.json` URL（可选持久化 NVS）并校验兼容性 |
| `/api/ota/apply` | `POST` | 局域网 + 一次性 `X-Orb-Token` | 启动后台在线升级任务（先字库后固件），返回一次性 `reboot_token` |
| `/api/ota/reboot` | `POST` | 局域网 + `reboot_token` | 延迟 ~800 ms 重启设备 |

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
- 处于 `ESP_OTA_IMG_PENDING_VERIFY` 的新固件开机完成初始化后，由 `orb_ota_run_boot_self_test()` 检查 6 项条件：显示初始化、UI 初始化、字库就绪、`orb_net_init()` 通过、LVGL 任务 3 秒异步探针存活、内部堆空闲 `>= 32 KiB`。全部通过才调用 `esp_ota_mark_app_valid_cancel_rollback()`，否则立即回滚重启。
- **刻意不要求当前 Wi-Fi 路由器在线**，防止用户在无网环境或换路由器开机导致合法新固件被误回滚。

### 3.2 两种升级途径与 `manifest.json`

1. **网页上传（`POST /api/ota`）**：通过「设置 → 固件升级 → 网页上传固件」扫码打开 `/setup`，前端纯 JS 计算 SHA-256，4 KB 流式写入目标 OTA 槽位，首包校验 ESP32-S3 镜像头（`0xE9`、`chip_id=0x0009`、`esp_app_desc_t`），末包复核全量 SHA-256 后设置启动分区，返回一次性 `reboot_token` 提示重启；屏幕与网页同步刷新进度。
2. **在线检查（`POST /api/ota/check` + `POST /api/ota/apply`）**：从可配置 URL（默认 `https://github.com/SCIYYDy/moss-orb-badge/releases/latest/download/manifest.json`，持久化于 NVS）读取清单，支持 GitHub 302 重定向（4 KB 头缓冲、`max_redirection_count = 6`）。
3. **生成与校验脚本**：[tools/release/make_manifest.py](../tools/release/make_manifest.py) 自动解析 `orb_badge.bin` 的 `esp_app_desc_t.version`（`git describe`）与 `assets.bin` 的 ORBA v1 头/CRC32，本地生成并 `--verify` `manifest.json`（**不发布 GitHub Release**）。

### 3.3 `assets` 分区（字库）升级、版本匹配与防断电策略

- **版本匹配**：校验 `manifest.min_assets_version` 与运行字库版本；若新固件要求更高版本字库而未提供匹配 `assets`，拒绝升级；`both` 模式下先完成字库校验与暂存，再刷写固件。
- **防断电两阶段提交**：
  1. 运行时 `assets` 分区处于 `esp_partition_mmap()` 映射态，不直接擦写；OTA 先将 `assets.bin` 流式暂存到 `/media/.ota_assets.bin`，完整校验 ORBA v1 魔数、4 份字体条目边界、全量 IEEE CRC32 与 SHA-256 并 `fsync` 后，向 NVS 写入 `ota_assets_pend = 1`。
  2. 重启早期在 `orb_platform_fs_init()` 之后、**`mount_font_assets()` 之前**，`orb_ota_apply_pending_assets_on_boot()` 将已校验暂存文件写入 `assets` 分区并回读整区复核 CRC32，成功后才清 NVS 标记并删除暂存文件。
  3. **断电自愈**：若刷写 `assets` 中途断电，NVS `ota_assets_pend` 仍置位且 `/media/.ota_assets.bin` 完好，下次上电自动重入刷写完成恢复；若 `/media` 不可用则回退 PSRAM 暂存，且固件内建 ASCII fallback 字体保证可进入设置页恢复。

### 3.4 模拟器与实板 OTA 差异

| 维度 | ESP32-S3 实板（`firmware/components/orb_ota/`） | macOS 模拟器（`sim/src/sim_ota.c`） |
|---|---|---|
| 镜像头 / ORBA CRC32 / SHA-256 | mbedTLS 真实全量校验 | 纯 C FIPS 180-4 SHA-256 + 同口径镜像头/CRC32 校验 |
| 存储写入 | `esp_ota_*` 写 `ota_0`/`ota_1`；`assets` 经 `/media/.ota_assets.bin` 重启早刷入分区 | 内存流式校验，不修改宿主机可执行文件 |
| 重启与回滚 | 真实 `esp_restart()` + Bootloader 槽位切换 + 回滚取消 | 模拟重启：递增计数、更新运行版本、置 `pending_verify` 走自检；恢复出厂后重新触发 `orb_sys_boot_evaluate()` |

---

## 4. 两项技术债清理

1. **删除重复的 `orb_web_fs.*`**：已删除 `firmware/components/orb_web/orb_web_fs.{h,c}`，[orb_web.c](../firmware/components/orb_web/orb_web.c) 全面改用统一的 [ui/orb_platform_fs.h](../ui/orb_platform_fs.h) 与 [ui/media/orb_media.h](../ui/media/orb_media.h)。
2. **会议纪要保留上限与挂画预写回收**：
   - 接口：[ui/sys/orb_notes_policy.h](../ui/sys/orb_notes_policy.h)，实现：[ui/apps/meeting/orb_meeting_live.c](../ui/apps/meeting/orb_meeting_live.c)。
   - `/media/notes/` 保留上限为 **最近 20 份文件** 或 **总计 1 MiB（`1,048,576 B`）**，**先到者触发**，按 `(mtime, filename)` 升序删最旧。
   - 写入新纪要或网页 `POST /api/media` 上传挂画前，若剩余空间不足（含 256 KiB 安全余量），先自动按最旧优先删除会议纪要腾出空间，仍不足才返回 `507`。

---

## 5. 固件体积与 DIRAM 变化（`idf.py size`）

对比基线 `p2pre`（commit `19d5640`，ESP-IDF v5.5.5，目标 `esp32s3`）：

| 指标 | 基线 `p2pre` (`19d5640`) | 当前分支最终构建 | 变化量 | 说明 |
|---|---:|---:|---:|---|
| `orb_badge.bin` | `2,334,736 B` (`0x23a010`) | `2,665,648 B` (`0x28acb0`) | `+330,912 B` (+323.2 KiB) | 3.5 MiB 分区剩余 `0xf5350` (**27% / 980.8 KiB 空闲**) |
| Total image size | `2,334,627 B` | `2,665,527 B` | `+330,900 B` | |
| **DIRAM Used** | **`145,127 B` (42.46%)** | **`163,151 B` (47.74%)** | **`+18,024 B` (+17.6 KiB)** | 剩余 **`178,609 B`** / `341,760 B` |
| ├ DIRAM `.text` | `100,599 B` | `113,843 B` | `+13,244 B` | 主要来自首次链接 BLE 控制器 |
| ├ DIRAM `.data` | `32,540 B` | `33,112 B` | `+572 B` | |
| ├ DIRAM `.bss` | `10,960 B` | `15,168 B` | `+4,208 B` | |
| └ DIRAM `.vectors` | `1,028 B` | `1,028 B` | `0 B` | |
| Flash Code (`.text`) | `1,811,408 B` | `2,052,900 B` | `+241,492 B` | |
| Flash Data | `468,888 B` | `544,656 B` | `+75,768 B` | 含 `setup.html.gz` |

- **增量归因**：开机状态机首次真实调用 `orb_net_start_provisioning()` 使原本被 `--gc-sections` 裁剪的 NimBLE / `wifi_provisioning` 栈进入链接（约 `+14.6 KiB DIRAM / +214.6 KiB Flash`，已在 `docs/memory-budget.md` 预算内）；本次 OTA + 设置应用 + 网页净增仅约 **`+3.4 KiB DIRAM / +116 KiB Flash`**。
- **PSRAM 增量**：`ORB_ART_SETTINGS` 主页光球缓存新增约 `314 KiB` PSRAM（0 DIRAM）。
- **栈与控件核查**：`orb_ota_worker`（8 KB）、`orb_ota_chk`（6 KB）、`httpd`（10 KB）均使用**内部 SRAM 栈**以安全访问 Flash / NVS / FATFS；仅使用已开启的 LVGL 控件（`ARC` / `FLEX` / `IMAGE` / `LABEL` / `LINE` / `QRCODE`）。

---

## 6. 设计取舍与合并注意事项（供独立代码审查 & 指挥合并）

1. **与任务 B 的 `ui/orb_power.h` 临时弱符号桩**：
   - 新增头文件 [ui/orb_power.h](../ui/orb_power.h) 与临时弱符号实现 [ui/apps/settings/orb_power_stub.c](../ui/apps/settings/orb_power_stub.c)（使用 `__attribute__((weak))`，直接读写 KV `pwr_off_s` / `pwr_bright` 并调 `orb_platform_set_brightness()`）。
   - **合并指引**：合入任务 B 的强符号 `orb_power` 实现后，直接删除 `ui/apps/settings/orb_power_stub.c` 并去掉 `ui/CMakeLists.txt` 对应一行即可（若先合入也不会触发符号冲突）。
2. **范围外最小改动清单（请指挥合并核对）**：
   - [ui/orb_orb_art.h](../ui/orb_orb_art.h) & [ui/orb_orb_art.c](../ui/orb_orb_art.c)：末尾追加 `ORB_ART_SETTINGS` 枚举与冷灰/银白 8 齿齿轮光球渲染，供 `orb_launcher.c` 渲染主页第 6 个应用。
   - [ui/orb_platform_net.h](../ui/orb_platform_net.h)：追加 `orb_net_clear_api_key()` 与 `orb_net_clear_wifi()` 声明（由 `orb_net_wifi.c` 和 `sim_net.c` 实现）。
   - [ui/orb_app.c](../ui/orb_app.c)（`+8 / -3` 行）：仅在 `orb_ui_tick()` 中增加 `!orb_sys_is_home_blocked()` 门控（防止首次配置/OTA 写入中短按 PWR 退出）、调用 `orb_sys_tick(now_ms)`、以及在 `orb_sys_is_overlay_active()` 时跳过底层 `process_pointer()`；**完全不触碰 PWR 长按，完整留给任务 B**。
3. **字库 `ui_26` / `ui_36` 合并后刷新说明**：
   - `orb_font_ui_20.bin`（GB2312 全集）对所有新设置文案 **0 缺字**，且 `orb_app_settings.c` 中所有含新增汉字的标签均统一使用 `ORB_FONT_BODY`（20px），所有 18 张实拍截图均无缺字或回退错位（唯一用 `ui_26` 的标题 `"设置"` 已在 `ui_26` 内）。
   - 因 `assets/fonts/*.bin` 属于多分支共享二进制产物，本分支未改动；建议 5 个并行分支合并完成后统一执行一次 `tools/fonts/generate_fonts.sh`，即可把新增 26 个字符同步编入 `ui_26` / `ui_36` 使 `tools/fonts/check_coverage.py` 全绿通过。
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
- [ ] **本地上传与在线 OTA + 回滚保护**：实测 `/setup` 上传 `orb_badge.bin`、在线 `manifest.json`（含 GitHub 302 跳转）、开机自检通过调用 `esp_ota_mark_app_valid_cancel_rollback()`，以及未确认前复位触发自动回滚。
- [ ] **`assets` 字库防断电升级演练**：上传 `assets.bin` 重启确认早刷写日志与中文显示；模拟早刷期间断电一次确认下次上电按 NVS 标记与 `/media/.ota_assets.bin` 自动续刷恢复。
- [ ] **会议纪要保留上限与挂画空间回收**：灌入 >20 份与 >1 MiB 纪要验证自动裁剪；低空间上传挂画验证先清旧纪要再成功写入。
- [ ] **合并后字库刷新**：5 个并行任务合入后执行一次 `tools/fonts/generate_fonts.sh` 并复跑 `python3 tools/fonts/check_coverage.py` 验证全绿。
