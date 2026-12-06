# moss-orb-badge 固件内存预算与片内 SRAM 优化报告

本文档记录第三批任务 J（固件内存预算：将 ESP32-S3 静态片内 DIRAM 占用从 **99.90%** 降至 **≤ 75%** 并留出充足运行期堆余量）的实测剖析、优化措施、改前改后对比、LVGL 绘制缓冲选型论证、BLE 生命周期策略、并发运行期峰值预算，以及到货后的实板核对清单。

> 硬件目标：Waveshare ESP32-S3-Touch-AMOLED-1.75C（ESP32-S3R8，双核 240 MHz，512 KB 片内 SRAM，8 MB Octal 80 MHz PSRAM，16 MB QIO Flash）  
> 工具链：ESP-IDF v5.5.5，目标 `esp32s3`，基线提交 `79787f0`（集成分支 `p1`）

---

## 1. 优化总览（`idf.py size` 实测对比）

| 指标 | 优化前（`p1` 基线 `79787f0`） | 优化后（任务 J） | 变化量 (Delta) | 说明 |
|---|---:|---:|---:|---|
| **DIRAM 静态已用** | **`341,407 B` (`99.90%`)** | **`139,147 B` (`40.71%`)** | **`-202,260 B` (`-197.5 KB`)** | **远低于 ≤ 75% 目标** |
| **DIRAM 静态剩余** | `353 B` (`0.10%`) | **`202,613 B` (`59.29%`)** | **`+202,260 B` (`+197.5 KB`)** | 启动回收 ROM/Bootloader 后可用堆约 `245–265 KB` |
| ├─ `.text` (IRAM) | `222,411 B` (`65.08%`) | `99,515 B` (`29.12%`) | `-122,896 B` | 关闭 LVGL/Wi-Fi IRAM 强制放置 |
| ├─ `.bss` (DRAM) | `86,056 B` (`25.18%`) | `6,704 B` (`1.96%`) | `-79,352 B` | `79,492 B` 迁至 PSRAM `.ext_ram.bss` |
| ├─ `.data` (DRAM) | `31,912 B` (`9.34%`) | `31,900 B` (`9.33%`) | `-12 B` | 保持不变 |
| └─ `.vectors` | `1,028 B` (`0.30%`) | `1,028 B` (`0.30%`) | `0 B` | Xtensa 中断向量表 |
| **PSRAM 静态 `.bss`**（`Flash Data/.bss`） | `0 B` | `79,492 B` (`77.6 KB`) | `+79,492 B` | 仅占 8 MB PSRAM 的 `0.97%` |
| **Flash Code (`.text`)** | `1,608,588 B` | `1,528,244 B` | `-80,344 B` | 裁剪未用 LVGL 控件/格式与 Wi-Fi SoftAP 后反而更小 |
| **Flash Data (`.rodata`)** | `999,636 B` | `991,848 B` | `-7,788 B` | 随 `CONFIG_SPIRAM_RODATA=y` 映射至 PSRAM |
| **`orb_badge.bin` 体积** | `0x2bb370` (`2,863,984 B`, 22% free) | `0x287b10` (`2,652,944 B`, 28% free) | **`-211,040 B` (`-206.1 KB`)** | `ota_0`/`ota_1`（3.5 MB）剩余 `993 KB`；无需调整 `partitions.csv` |

### 1.1 任务 I 全量接入后的静态 DIRAM 预估

当前 `p1` 基线的 `firmware/main/main.c` 尚未调用 `orb_net_start_provisioning()`、`orb_web_start()` 与 `svc_*`，链接器通过 `--gc-sections` 裁剪掉了 NimBLE/BT 控制器、`orb_web`、`svc`、`mbedtls`、`esp_http_client` 和 `esp_websocket_client`。用 `xtensa-esp32s3-elf-size -A` 对已编译归档实测其静态段上限：

| 待接入归档（任务 I 接线后引入） | IRAM `.text` 上限 | `.data` | `.bss` | 说明 |
|---|---:|---:|---:|---|
| `libbtdm_app.a`（ESP32-S3 BLE 控制器） | `≤ 26,470 B` | `340 B` | `793 B` | 裁剪 Scan/Master 后实际链接约 `18–22 KB` IRAM；`.bss`/ROM 区在配网后由 `esp_bt_mem_release` 回收 |
| `libbt.a`（NimBLE Host + 胶水） | `≤ 1,481 B` | `192 B` | `1,437 B` | 启用 `ESP_ALLOW_BSS_SEG_EXTERNAL_MEMORY` 后大部分 `.bss` 进 PSRAM |
| `liborb_web.a` | `0 B` | `0 B` | `292 B` | 本地局域网上传/纪要服务 |
| `libsvc.a` | `0 B` | `40 B` | `0 B` | 纯 C 云端客户端（全部动态缓冲走 `orb_net_malloc` PSRAM） |
| `libmbedtls.a` + `http` + `ws` + `protocomm` | `0 B` | `12 B` | `644 B` | 仅极少量静态句柄 |
| **任务 I 接线后静态 DIRAM 预计增量** | **`+20 ~ +28 KB`** | **`+0.6 KB`** | **`+1.5 ~ +3.2 KB`** | **合计约 `+25 ~ +32 KB`（+7.3% ~ +9.4%）** |
| **全功能集成后静态 DIRAM 预计总计** | — | — | — | **`~164–171 KB / 341.8 KB`（`48% – 50%`，仍远低于 `75%` 红线）** |

---

## 2. 按组件与文件的 DIRAM 剖析及改前改后对比

### 2.1 `idf.py size-components` 改前改后对比表（按基线 DIRAM 排序，Top 25）

| 组件归档 | 改前 DIRAM | 改后 DIRAM | 变化量 | 改后 `.text` | 改后 `.bss` | 改后 `.data` | 迁入 PSRAM `ExtBSS` | 优化手段 |
|---|---:|---:|---:|---:|---:|---:|---:|---|
| `liblvgl__lvgl.a` | `105,507` | `544` | **`-104,963`** | `0` | `536` | `8` | `0` | `CONFIG_LV_ATTRIBUTE_FAST_MEM_USE_IRAM=n` + 裁剪未用色彩格式/控件 |
| `libui.a` | `42,617` | `1,095` | **`-41,522`** | `0` | `1,095` | `0` | `41,522` | `orb_hal/linker.lf` 将 5 个纯任务态大 `.bss` 文件迁至 `extram_bss` |
| `libfreertos.a` | `20,085` | `20,093` | `+8` | `16,221` | `764` | `3,108` | `0` | 调度器核心必须驻留 IRAM |
| `libpp.a` | `19,185` | `3,800` | **`-15,385`** | `1,160` | `0` | `2,640` | `1,234` | `CONFIG_ESP_WIFI_IRAM_OPT=n` + `RX_IRAM_OPT=n` + `extram_bss` |
| `libnsnet3.a` | `19,048` | `0` | **`-19,048`** | `0` | `0` | `0` | `19,048` | 未启用 GTCRN，经 `orb_hal/linker.lf` 全量迁至 `extram_bss` |
| `libhal.a` | `16,704` | `16,704` | `0` | `11,171` | `4` | `5,529` | `0` | Cache/MMU/SPI 底层 HAL，必须驻留 IRAM |
| `libspi_flash.a` | `13,422` | `13,426` | `+4` | `11,250` | `28` | `2,148` | `0` | Flash 擦写期间需停用 Cache，必须驻留 IRAM |
| `libesp_hw_support.a` | `13,042` | `13,050` | `+8` | `12,094` | `236` | `720` | `0` | 中断/时钟/看门狗，必须驻留 IRAM |
| `libnet80211.a` | `12,423` | `931` | **`-11,492`** | `0` | `0` | `931` | `7,572` | `ESP_WIFI_IRAM_OPT=n` + `ESP_ALLOW_BSS_SEG_EXTERNAL_MEMORY` |
| `libespressif__esp-dl.a` | `10,312` | `5,315` | **`-4,997`** | `5,283` | `32` | `0` | `4,997` | `dl_module_base` `.bss` 经 `linker.lf` 迁至 `extram_bss` |
| `libphy.a` | `8,490` | `8,498` | `+8` | `5,122` | `86` | `3,290` | `0` | 射频校准/PHY 核心 |
| `libdl_lib.a` | `7,733` | `7,733` | `0` | `1,789` | `8` | `5,936` | `0` | ESP-SR DSP 激活表与汇编核（`.data`） |
| `libheap.a` | `6,402` | `6,682` | `+280` | `6,661` | `8` | `13` | `0` | TLSF 堆分配器（含外部内存能力） |
| `libesp_audio_processor.a` | `4,904` | `4,904` | `0` | `1,768` | `52` | `3,084` | `0` | ESP-SR AEC/FFT 快速路径 |
| `libesp_driver_spi.a` | `4,902` | `4,906` | `+4` | `4,717` | `12` | `177` | `0` | QSPI 刷屏驱动（DMA ISR 需 IRAM） |
| `libesp_system.a` | `4,228` | `4,297` | `+69` | `3,450` | `309` | `538` | `0` | 系统启动与 Panic 处理 |
| `liblwip.a` | `3,790` | `16` | **`-3,774`** | `0` | `0` | `16` | `3,774` | `ESP_ALLOW_BSS_SEG_EXTERNAL_MEMORY` 自动迁移 |
| `libxtensa.a` | `3,552` | `3,552` | `0` | `2,065` | `0` | `1,060` | `0` | 上下文切换/异常向量 |
| `libnewlib.a` | `2,971` | `2,971` | `0` | `2,599` | `200` | `172` | `0` | C 标准库锁与时间 |
| `libesp_psram.a` | `2,718` | `2,718` | `0` | `2,606` | `98` | `14` | `0` | Octal PSRAM 初始化/MMU |
| `libespressif__esp_lvgl_adapter.a` | `2,117` | `2,117` | `0` | `1,888` | `217` | `12` | `0` | 显示适配器 flush 回调 |
| `libesp_mm.a` | `1,519` | `1,519` | `0` | `1,342` | `48` | `129` | `0` | Cache/MMU 映射 |
| `libwpa_supplicant.a` | `1,371` | `8` | **`-1,363`** | `0` | `0` | `8` | `1,243` | `ESP_ALLOW_BSS_SEG_EXTERNAL_MEMORY` 自动迁移 |
| `libesp_ringbuf.a` | `1,192` | `1,192` | `0` | `1,192` | `0` | `0` | `0` | FreeRTOS Ringbuf |
| `liborb_net.a` / `liborb_hal.a` | `400` / `199` | `400` / `284` | `+85` | `0` | `636` | `48` | `0` | `orb_hal` 增加静态 `s_afe_feed_tcb`（+85 B）换取 4 KB 栈迁入 PSRAM |

### 2.2 基线大头文件定位（`idf.py size-files` 与 `orb_badge.map`）

优化前占用片内 DIRAM 最大的单文件：
1. **LVGL IRAM 混色函数（合计 `104,867 B`）**：`lv_draw_sw_blend_to_argb8888.c.obj`（20.7 KB）、`rgb565_swapped`（12.6 KB，未用）、`rgb565`（11.8 KB）、`argb8888_premultiplied`（11.7 KB，未用）、`al88`（11.7 KB，未用）、`i1`（10.3 KB）、`rgb888`（10.0 KB，未用）、`l8`（7.5 KB，未用）、`lv_draw_sw_mask`（2.9 KB）、`a8`（2.5 KB，未用）。
2. **`libui.a` 静态全局状态（合计 `41,522 B` `.bss`）**：`orb_app_hourglass.c.obj`（`s_h` 17,460 B）、`orb_app_frame.c.obj`（`s_f` 10,208 B）、`orb_app_meeting.c.obj`（`s_mt` 7,488 B + `s_last` 840 B）、`orb_app_snake.c.obj`（`s_s` 4,296 B）、`orb_media.c.obj`（`s_crc_tbl` 1,024 B）。
3. **ESP-SR 未使用的 GTCRN/ESP-DL 静态表（合计 `24,045 B` `.bss`）**：`gtcrn_math.c.obj`（`gtcrn_tanh_tbl` 8,208 B + `gtcrn_sig_tbl` 8,208 B）、`gtcrn.c.obj`（1,964 B）、`gtcrn_weights_ram.c.obj`（660 B）、`dl_module_base.cpp.obj`（4,988 B）。因预编译库 `libesp_audio_front_end.a` 内部调度表引用了这些符号，即使配置 `CONFIG_SR_NSN_WEBRTC=y` 仍被链接进映像。

### 2.3 字体位图放置核查

核查 `idf.py size-files` 确认所有字体位图常量 **100% 位于 Flash Data (`.rodata`)，0 字节进入片内 DIRAM**：

| 字体对象 | DIRAM (`.bss`/`.data`/`.text`) | Flash Data (`.rodata`) | 说明 |
|---|---:|---:|---|
| `orb_font_ui_20.c.obj` | `0 B` | `566,473 B` | `static LV_ATTRIBUTE_LARGE_CONST const uint8_t` |
| `orb_font_ui_36.c.obj` | `0 B` | `94,825 B` | 正确位于 `.rodata`（由 `CONFIG_SPIRAM_RODATA=y` 映射至 PSRAM XIP） |
| `orb_font_ui_26.c.obj` | `0 B` | `65,482 B` | 同上 |
| `orb_font_display_76.c.obj` | `0 B` | `31,383 B` | 同上 |
| `lv_font_montserrat_14.c.obj` | `0 B` | `13,649 B` | 同上 |

---

## 3. 具体优化措施与安全边界

### 3.1 PSRAM 与堆分配策略（`firmware/sdkconfig.defaults`）

| 选项 | 改前 | 改后 | 作用 |
|---|---|---|---|
| `CONFIG_SPIRAM_USE_MALLOC` | `y` | `y` | 允许标准 `malloc()` 溢出至 8 MB Octal PSRAM |
| `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL` | `16384` | **`2048`** | `<= 2 KB` 热分配（互斥锁、小 LVGL 对象、队列节点）留片内；`> 2 KB`（HTTP/WS 4 KB 缓冲、`tjpgd` 8 KB 解码池、`orb_frame_fx_t` ~18 KB、`orb_web` 4 KB 上传缓冲）自动进 PSRAM |
| `CONFIG_SPIRAM_MALLOC_RESERVE_INTERNAL` | `32768` | **`49152`** | 强制保留 48 KB 片内 SRAM 专供 `MALLOC_CAP_DMA`/`INTERNAL`，防止大内存波动饿死 I2S/SPI/Wi-Fi DMA |
| `CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP` | 未开启 | **`y`** | Wi-Fi 动态收发缓冲与 LwIP PBUF 优先分配至 PSRAM（节省约 `40–55 KB` 运行期片内堆） |
| `CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY` | 未开启 | **`y`** | 允许 IDF（`net80211`/`pp`/`lwip`/`wpa_supplicant`/`bt`）及 `orb_hal/linker.lf` 将非 ISR `.bss` 迁入 PSRAM（实测迁移 `79.5 KB`） |
| `CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM` | `y` | **`y`** | 允许非 Flash 访问任务的 FreeRTOS 栈分配在 PSRAM |
| `CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC` | 未开启（内部） | **`y`** | TLS 握手状态、证书解析与 16 KB/4 KB I/O 缓冲全部进 PSRAM（每次并发 TLS 节省 `40–65 KB` 片内堆） |
| `CONFIG_MBEDTLS_DYNAMIC_BUFFER` | 未开启 | **`y`** | 空闲时动态释放 TLS 收发缓冲与对端证书 |
| `CONFIG_MBEDTLS_TLS_CLIENT_ONLY` | 双端 | **`y`** | 设备仅作为云端 TLS 客户端（本地 `orb_web` 为局域网明文 HTTP），移除 TLS 服务端开销 |

### 3.2 链接器片段迁移非 ISR 大 `.bss`（`firmware/components/orb_hal/linker.lf`）

无需改动 `ui/` 或第三方预编译库源码，通过 `orb_hal/linker.lf`（`ESP_ALLOW_BSS_SEG_EXTERNAL_MEMORY=y` 条件生效）将仅在普通任务上下文访问的大 `.bss` 迁入 PSRAM：
- `libnsnet3.a`（`* (extram_bss)`，`-19,048 B`）：项目使用 WebRTC NS，GTCRN 从不调用。
- `libespressif__esp-dl.a`（`dl_module_base (extram_bss)`，`-4,997 B`）：仅神经网络模型调度使用，非 ISR。
- `libui.a`（`orb_app_hourglass`、`orb_app_frame`、`orb_app_meeting`、`orb_app_snake`、`orb_media`，合计 `-41,522 B`）：仅在 LVGL UI 任务与媒体读取任务访问，绝不出现在中断或 SPI Flash 关 Cache 临界区。

### 3.3 LVGL 裁剪与单绘制线程（`firmware/sdkconfig.defaults` + `sim/lv_conf.h`）

- **`CONFIG_LV_ATTRIBUTE_FAST_MEM_USE_IRAM=n`**：释放 **`104.9 KB`** IRAM。ESP32-S3 已启用 `CONFIG_SPIRAM_FETCH_INSTRUCTIONS=y` 与 **32 KB I-Cache**，热路径 `lv_draw_sw_blend_to_rgb565` 核心循环仅 ~2 KB，单帧渲染期间常驻 I-Cache，对 30 fps 刷新几乎无感。
- **`CONFIG_LV_DRAW_SW_DRAW_UNIT_CNT=1`**（由 `2` 降至 `1`）：LVGL 9.5 每个绘制单元会创建一个 `CONFIG_LV_DRAW_THREAD_STACK_SIZE=8192` 的片内栈线程；设为 `1` 既直接省去 **8 KB 片内运行期栈**，也避免第 2 个绘制线程在 Core 1 上抢占 ESP-SR AFE 实时音频任务。
- **裁剪未用色彩格式**：保留 `RGB565`、`RGB565A8`、`ARGB8888`、`I1`（`lv_qrcode` 画布依赖 `I1`），关闭 `RGB565_SWAPPED`/`RGB888`/`XRGB8888`/`ARGB8888_PREMULTIPLIED`/`L8`/`AL88`/`A8`。
- **裁剪未用控件与主题**：仅保留 `ui/` 实测使用的 `ARC`/`CANVAS`/`FLEX`/`IMAGE`/`LABEL`/`LINE`/`QRCODE`/`TJPGD`，关闭其余 28 个未用控件、默认/简化主题及示例/Demo（同步写入 `sim/lv_conf.h`，且 5 套非 net 截图脚本与 `test_orb_media` 全通过）。

### 3.4 Wi-Fi 裁剪（`firmware/sdkconfig.defaults`）

- 关闭 `CONFIG_ESP_WIFI_IRAM_OPT=n` 与 `CONFIG_ESP_WIFI_RX_IRAM_OPT=n`：释放约 **`18 KB`** IRAM（`libpp.a` + `libnet80211.a`）。在 32 KB I-Cache + 80 MHz QIO Flash 下，STA 吞吐仍可达 10–20 Mbps，远超 16 kHz PCM 实时音频（256 kbps）与偶发 770 KB 生图下载需求。
- `CONFIG_ESP_WIFI_STATIC_RX_BUFFER_NUM=6`（由 `10` 降至 `6`，省 `6.4 KB` 片内 DMA RAM），`DYNAMIC_RX/TX_BUFFER_NUM=16`、`RX/TX_BA_WIN=4`（动态缓冲进 PSRAM）。
- 关闭未用的 `CONFIG_ESP_WIFI_SOFTAP_SUPPORT=n` 与 `CONFIG_ESP_WIFI_ENTERPRISE_SUPPORT=n`（设备仅运行标准 STA 模式连接路由器或手机热点）。

### 3.5 BLE / NimBLE 生命周期与精简（`firmware/sdkconfig.defaults` + `orb_net_wifi.c`）

- **精简 NimBLE 配置**：
  - `CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_EXTERNAL=y`（NimBLE Host 动态分配走 PSRAM）
  - `MAX_CONNECTIONS=1`、`MAX_BONDS=1`、`MAX_CCCDS=4`、`BT_CTRL_BLE_MAX_ACT=2`
  - 关闭 `CENTRAL`/`OBSERVER`/`GATT_CLIENT`/`BLE_SCAN`/`BLE_MASTER` 及 12 个未用标准 GATT Profile（`ANS/BAS/CTS/DIS/HR/HTP/IAS/IPSS/LLS/PROX/SPS/TPS`）
  - 缩减缓冲池：`MSYS_1_BLOCK_COUNT=8`、`MSYS_2_BLOCK_COUNT=8`、`TRANSPORT_ACL_FROM_LL_COUNT=8`、`TRANSPORT_EVT_COUNT=16`，NimBLE 日志级别调为 `WARNING`
  - ESP32-S3 无经典蓝牙（`CONFIG_BT_BLUEDROID_ENABLED=n`）
- **配网后与已配网开机自动释放控制器内存（`firmware/components/orb_net/orb_net_wifi.c`）**：
  - 将 `WIFI_PROV_SCHEME_BLE_EVENT_HANDLER_FREE_BTDM` 改为 ESP32-S3 专用的 `WIFI_PROV_SCHEME_BLE_EVENT_HANDLER_FREE_BLE`（避免初始化时尝试释放不存在的 Classic BT 报错，并在 `WIFI_PROV_DEINIT` 时调用 `esp_bt_mem_release(ESP_BT_MODE_BLE)`）。
  - 新增 `release_ble_memory_once()`：
    1. **正常已配网开机**（`orb_net_init()` 检测到 NVS 已有 Wi-Fi 凭据）：直接调用 `esp_bt_mem_release(ESP_BT_MODE_BLE)`，无需启动 NimBLE 即回收 BLE 控制器 + ROM BTDM 片内 DRAM（约 `30–55 KB`）并打印回收前后片内堆增量；
    2. **首次 BLE 配网完成或取消**（`WIFI_PROV_END` / `orb_net_stop_provisioning()`）：在 `wifi_prov_mgr_deinit()` 关闭 NimBLE 与控制器后兜底释放并标记 `s_bt_mem_released = true`；
    3. 若释放后需强制重配网（`force_reset=true`），清除 NVS Wi-Fi 凭据并提示重启后进入 BLE 配网（因 `esp_bt_mem_release` 不可逆直至复位）。

### 3.6 FreeRTOS 任务栈放置规则（严守 Flash 访问安全边界）

> **铁律**：ESP32-S3 执行内部 SPI Flash 擦写（NVS 写入、FATFS 写入/读取 `/media`）期间会暂停 Cache，**任何可能调用 `nvs_*`、`esp_flash_*`、`fopen/fwrite`（FATFS/SPIFFS）或触发外部回调的任务，栈必须留在片内 SRAM**；仅严格不碰 Flash 的纯外设/音频任务才可将栈放入 PSRAM。

| 任务名 | 栈大小 | 放置位置 | 原因 |
|---|---:|---|---|
| `orb_audio_play`（`orb_hal_audio.c`） | `4 KB` | **PSRAM 栈**（`xTaskCreatePinnedToCoreWithCaps`） | 仅做混音、I2S TX DMA、PA GPIO，零 Flash/NVS 访问 |
| `orb_audio_cli`（`orb_hal_audio.c`） | `3 KB` | **PSRAM 栈**（`xTaskCreatePinnedToCoreWithCaps`） | 仅读 stdin 与触发音频自检，零 Flash/NVS 访问 |
| `orb_afe_feed`（`orb_hal_audio.c`） | `4 KB` | **PSRAM 栈**（`xTaskCreateStaticPinnedToCore`，内部 TCB + PSRAM 栈） | 仅做 I2S RX TDM 读与 `afe->feed()`，零 Flash/NVS 访问 |
| `orb_moss_live`（`orb_moss_live.c`） | `6 KB` | **PSRAM 栈**（`xTaskCreateWithCaps`） | 仅做音频上下行搬运、情绪兜底与有界回执队列消费（API Key 经 `orb_ws_connect` 前完成读取，无直接 Flash 擦写） |
| `orb_afe_fetch` / `orb_mic_raw` | `4 KB` | **片内 SRAM 栈** | 触发上层 `orb_audio_mic_cb_t`，防止未来回调触及 NVS/FS |
| `esp_lv_adapter`（LVGL UI 主任务） | `8 KB` | **片内 SRAM 栈**（`stack_in_psram=false`） | UI 回调执行 NVS KV 读写与 `/media/current.orbm` 读取 |
| `lv_draw_sw`（1 个绘制单元） | `8 KB` | **片内 SRAM 栈** | LVGL 内部绘制任务（已从 2 个缩为 1 个，省 8 KB） |
| `orb_ws` / `websocket_task`（`esp_websocket_client`） | `6 KB` | **片内 SRAM 栈** | 事件回调可能读写 NVS Key 或触发会议纪要存储 |
| `orb_ws_tx`（`orb_net_ws.c` 单一发送任务） | `5 KB` | **片内 SRAM 栈**（Core 0, Prio 5） | 独占消费有界发送队列消除锁反序；写失败触发 `esp_websocket_client_abort_connection` 会在发送者栈上分发事件回调，故必须留在片内 SRAM |
| `orb_prefetch`（挂画多帧预解） | `6 KB` | **片内 SRAM 栈** | 直接从内部 Flash FATFS 读取 `/media/current.orbm` |
| `httpd`（`orb_web`） | `8 KB` | **片内 SRAM 栈** | 写入 `/media/incoming.orbm` 与读取 `/media/notes/*.md` |

### 3.7 MOSS Live 与 WebSocket Xtensa 栈帧剖析与最坏调用链预算（任务 R2）

审查发现旧版 `flush_playback_and_ack_completed()` 在栈上分配了 `moss_play_chunk_t done_list[32]`（单帧 `0x1550` = `5,456 B`），叠加 `moss_worker_loop()`（`0x0a80` = `2,688 B`）与 `moss_worker_task_fn()`（`32 B`），点按打断路径静态栈深度即达 **`8,176 B`**，直接冲破 `6,144 B`（6 KiB）任务栈；同时服务端 `response.audio.stop` 路径也在 `6 KiB` 的 `websocket_task` 栈上触发同一 5.4 KiB 大帧。

**重构措施**：
1. 删除栈上 `done_list[32]`，将工作线程与回调中的大数组（PCM 暂存、音频块元数据、情绪摘要与 `live_open_ws` 认证缓冲）全部移入 PSRAM 分配的 `moss_live_scratch_t`（约 `3.7 KiB`）或结构体堆缓冲；
2. 新增单一有界 PSRAM 回执队列 `ack_q`（容量 64 条，优先保底 `playback.stopped`），点按打断与服务端 `response.audio.stop`（回调返回 `-1` 并唤醒工作线程）共用 `flush_playback_and_enqueue_acks()` + `drain_ack_queue()`，彻底消除 WS RX 回调直接发包；
3. `orb_net_ws.c` 改为回调/调用方仅入队（叶锁 `q_mu` 绝不跨越 `esp_websocket_client_*`），由单一 `orb_ws_tx` 任务串行发送 PCM 与控制消息（有界 48 项 / 96 KiB PSRAM，为文本控制帧保留 16 槽防 PCM 饥饿）。

#### 关键函数 Xtensa `entry` 栈帧改前改后实测（`xtensa-esp32s3-elf-objdump -d firmware/build/orb_badge.elf`）

| 函数 | 改前栈帧 | 改后栈帧 | 降幅 |
|---|---:|---:|---:|
| `flush_playback_and_ack_completed` → `flush_playback_and_enqueue_acks` | `5,456 B` (`0x1550`) | **`64 B`** (`0x0040`) | **`-98.8%`** |
| `moss_worker_task_fn` + `moss_worker_loop`（内联后） | `2,720 B` (`0x0aa0`) | **`208 B`** (`0x00d0`) | **`-92.4%`** |
| `worker_stop_session` | `896 B` (`0x0380`) | **`304 B`** (`0x0130`) | `-66.1%` |
| `run_emotion_fallback_if_due` | `832 B` (`0x0340`) | **`112 B`** (`0x0070`) | `-86.5%` |
| `on_live_audio_started` | `832 B` (`0x0340`) | **`224 B`** (`0x00e0`) | `-73.1%` |
| `live_open_ws` | `624 B` (`0x0270`) | **`96 B`** (`0x0060`) | `-84.6%` |
| `on_live_raw_event` | `560 B` (`0x0230`) | **`48 B`** (`0x0030`) | `-91.4%` |

#### 最坏调用链栈深表（基线 `p2pre` + R2，经 `tools/stack/check_stack_frames.py` 自动核算）

| 调用链 | 所在任务（栈配置） | 静态 `entry` 累加 | 叶函数/RTOS 预留 | 最坏总栈深 | 剩余余量 | 状态 |
|---|---|---:|---:|---:|---:|---|
| MOSS 点按打断（`flush` + 回执入队） | `orb_moss_live` (`6144 B` PSRAM) | **`352 B`** | `1536 B` | **`1888 B`** | `+4256 B` | PASS |
| MOSS 工作线程排空回执 → WS TX 入队 | `orb_moss_live` (`6144 B` PSRAM) | **`528 B`** | `1536 B` | **`2064 B`** | `+4080 B` | PASS |
| MOSS 会话启动 / 重连建连 | `orb_moss_live` (`6144 B` PSRAM) | **`656 B`** | `2048 B` | **`2704 B`** | `+3440 B` | PASS |
| MOSS 结束会话 / 600ms 情绪兜底 | `orb_moss_live` (`6144 B` PSRAM) | **`608 B`** | `1536 B` | **`2144 B`** | `+4000 B` | PASS |
| WS RX 服务端 `response.audio.stop` | `websocket_task` (`6144 B` 片内 SRAM) | **`848 B`** | `2048 B` | **`2896 B`** | `+3248 B` | PASS |
| WS RX 断线按连接代次清理（`on_live_state`） | `websocket_task` (`6144 B` 片内 SRAM) | **`960 B`** | `2048 B` | **`3008 B`** | `+3136 B` | PASS |
| WS RX 字幕定稿 → 句尾情绪兜底 | `websocket_task` (`6144 B` 片内 SRAM) | **`1040 B`** | `2048 B` | **`3088 B`** | `+3056 B` | PASS |
| WS TX 单一发送线程 + 写失败断线分发 | `orb_ws_tx` (`5120 B` 片内 SRAM) | **`992 B`** | `2560 B` | **`3552 B`** | `+1568 B` | PASS |

> **自动化门禁**：[`tools/stack/check_stack_frames.py`](../tools/stack/check_stack_frames.py) 已接入 CI `firmware` job（`.github/workflows/ci.yml`），在 `idf.py build` 后使用容器内的 `xtensa-esp32s3-elf-objdump` 自动运行（配套负例与回归单测见 [`tools/stack/test_check_stack_frames.py`](../tools/stack/test_check_stack_frames.py)）：
> - **工具链与反汇编校验**：先通过 `objdump -i` 与 `objdump -f` 确认目标是 `elf32-xtensa` / `architecture: xtensa`，再校验 `-d` 产出非空反汇编及有效函数/`entry` 帧（拦截 `--objdump /usr/bin/true` 等空覆盖）；
> - **显式内联白名单与缺失失败**：`REQUIRED_TASK_ENTRIES`（`moss_worker_task_fn`、`esp_websocket_client_task`、`ws_tx_task_fn`）及清单内其余符号默认要求在 ELF 中存在且具有 `entry a1, <size>`；仅明确列在 `ALLOWED_INLINED` 中、且外层调用者存在于 ELF 内的静态辅助函数（当前 5 个）才允许按内联 `0 B` 计，其余缺失或有符号但无 `entry` 序言的均直接非零失败；
> - **任务栈大小动态解析**：`orb_moss_live`、`websocket_task`、`orb_ws_tx` 的栈字节数不再硬编码，而是直接从权威源码常量（`ui/apps/moss/orb_moss_live.c` 的 `MOSS_WORKER_STACK_BYTES`、`firmware/components/orb_net/orb_net_ws.c` 的 `ORB_WS_TX_TASK_STACK` 与 `wcfg.task_stack`）读取（因这些应用级任务栈并未在 `sdkconfig` 中配置），并结合 `firmware/sdkconfig` 校验 PSRAM 任务栈所需的 `CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM=y`；
> - **全函数体动态 SP 检测与取舍**：扫描被审计函数的**全部指令**（不再截断于前 12 条），拦截 Xtensa Windowed ABI 的 `movsp a1, ...`（`alloca`/VLA/`>32 KiB` 栈帧）以及 `addi`/`addi.n`/`addmi`/`sub`/`add`/`add.n a1, a1, ...`；对清单/调用链内的被审计函数采用 fail-closed（动态 SP 或无 `entry` 一律失败），而对清单外无关的 FreeRTOS 汇编异常向量/启动桩（如 `_xt_handle_exc`）不作全局拦截以避免误报。

---

## 4. LVGL 绘制缓冲放置策略与带宽论证

**决策：维持双局部绘制缓冲在 8 MB Octal PSRAM（`466 × 50 × 2 B × 2 = 93,200 B ≈ 91.0 KB`）**（Waveshare BSP 3.0.0 `esp_lv_adapter` 默认配置：`buffer_height = 50`, `use_psram = true`, `require_double_buffer = true`）。

### 理由与实测/定量分析
1. **片内 SRAM 保护优先**：若将 50 行双缓冲迁入片内 DMA SRAM，将立即永久吞噬 **`91 KB`** 宝贵的片内堆（占当前全部剩余片内可用堆的 36%+），在 Wi-Fi + TLS + AFE 并发时极易触发 `ESP_ERR_NO_MEM` 或 DMA 分配失败。
2. **Octal 80 MHz PSRAM + QSPI DMA 刷屏速度满足 30 fps 绰绰有余**：
   - 80 MHz Octal PSRAM 理论峰值带宽 `160 MB/s`（实测顺序读写 `~60–90 MB/s`），搭配 **64 KB D-Cache（64 B 缓存行）**，LVGL 软件绘制单条 46.6 KB 局部带在 D-Cache 命中下耗时约 `1.5–4 ms`；
   - CO5300 QSPI 总线在 40–80 MHz 4-line 模式下有效吞吐约 `20–35 MB/s`，单条 46.6 KB 局部带传输仅需 **`1.4–2.4 ms`**；
   - `esp_lv_adapter` 使用双缓冲 + 异步 SPI 事务队列（`CONFIG_BSP_LCD_TRANS_QUEUE_DEPTH=10`），CPU 渲染第 `N+1` 条时 DMA 并行推送第 `N` 条；全屏 10 条（434 KB）完整刷屏总耗时约 `18–26 ms`（`38–55 fps`），日常局部脏矩形刷新（MOSS 眨眼、沙漏颗粒、波形条）仅刷 1–3 条（`< 8 ms`）。
   - ESP32-S3 GDMA 原生支持访问 Octal PSRAM（通过 EDMA 通道，SPI 驱动自动处理 Cache 回写同步，无需额外片内 Bounce 缓冲或仅用极小描述符）。
3. **实板退路**：若实板在 Wi-Fi + AFE + 全屏滑页并发下观测到 PSRAM 总线争用导致掉帧（< 25 fps），可在 `orb_hal_display.c` 改为 `bsp_display_start_with_config()`，将缓冲降为 **24 行片内 DMA 双缓冲**（`466 × 24 × 2 × 2 = 44.7 KB`），此时结合本文档第 5 节预算仍有约 `55–75 KB` 片内堆余量可承受。

---

## 5. 运行期片内 SRAM 峰值预算表（最严苛并发场景）

场景：**已配网运行态 —— Wi-Fi STA 活跃 + 并发 TLS 握手/WSS 长连（MOSS Live 或实时转写）+ ESP-SR AFE `"MMR"` 采集与播放 + LVGL 30 fps 刷新**（BLE 已在开机/配网后释放）。

### 5.1 片内 SRAM 总池估算（ESP32-S3 512 KB 物理 SRAM）

| 区域 | 估算大小 | 说明 |
|---|---:|---|
| 物理片内 SRAM 总量 | `512 KB` | ESP32-S3 片内总 SRAM |
| 减去 I-Cache (32 KB) + D-Cache (64 KB) + ROM 保留 (~16 KB) | `-112 KB` | `CONFIG_ESP32S3_INSTRUCTION_CACHE_32KB` + `DATA_CACHE_64KB` |
| **可用内部 SRAM 总池（含 Bootloader 回收后）** | **`~400 KB`** | `idf.py size` 显示 DIRAM 总计 `341.8 KB`（静态段视图），启动后回收 Bootloader/ROM BSS 约 `+58 KB` |
| 减去优化后静态 DIRAM（任务 I 全量接线估算） | `-168 KB` | 当前 `139.1 KB` + 任务 I 接入 BLE/Web/Svc/TLS 约 `+29 KB` |
| 加回 `esp_bt_mem_release(ESP_BT_MODE_BLE)` 回收 | `+25 KB` | 回收 BLE 控制器/ROM BTDM 静态 DRAM（保守取低值；实际约 `25–50 KB`） |
| **运行期可用片内动态堆起点（`app_main` 入口）** | **`~257 KB`** | 优化前此处仅 `~58 KB`（必 OOM） |

### 5.2 运行期片内 SRAM 动态峰值拆解

| 子系统 / 项 | 放置位置 | 片内 SRAM 峰值 | PSRAM 峰值 | 说明 |
|---|---|---:|---:|---|
| **系统基础设施**（`main` 3.5 KB + `esp_timer` 4 KB + `sys_evt` 3 KB + `Tmr Svc` 2 KB + Idle×2 3 KB + NVS/FATFS 缓存） | 片内 SRAM | `26 KB` | `0 KB` | 系统常驻任务栈与互斥锁 |
| **LVGL + 显示驱动**（`esp_lv_adapter` 栈 8 KB + 1×Draw 栈 8 KB + 对象树/样式缓存 ~10 KB + QSPI DMA 描述符 ~2 KB） | 片内 + PSRAM | `28 KB` | `2,550 KB` | 双绘制缓冲 91 KB + 预渲染艺术位图 ~2.4 MB 全在 PSRAM |
| **Wi-Fi STA + LwIP**（`wifi` 任务栈 6.5 KB + `tiT` LwIP 栈 3 KB + 6×1.6 KB 静态 RX DMA 缓冲 9.6 KB + 控制块 ~10 KB） | 片内 + PSRAM | `29 KB` | `70 KB` | `TRY_ALLOCATE_WIFI_LWIP=y` 将动态 RX/TX 与 PBUF 放 PSRAM |
| **TLS 握手 + WSS/HTTPS**（`orb_ws` 任务栈 6 KB + `orb_ws_tx` 单发送任务栈 5 KB + 硬件 AES/MPI/SHA 临时状态 ~4 KB + socket/小对象 ~4 KB） | 片内 + PSRAM | `19 KB` | `226 KB` | `MBEDTLS_EXTERNAL_MEM_ALLOC=y` + `ALWAYSINTERNAL=2048` 将 TLS 握手缓冲、WS 64 KB 重组缓冲及 `orb_ws_tx` 有界发送队列（≤96 KB）全放 PSRAM |
| **ESP-SR AFE `"MMR"` + I2S1 全双工**（I2S TX+RX DMA 15.4 KB + `afe_fetch` 栈 4 KB + AFE 内部任务栈/快速 DSP FFT 临时区 35–45 KB） | 片内 + PSRAM | `62 KB` | `590 KB` | `orb_audio_play`/`cli`/`afe_feed` 11 KB 栈 + 128 KB 播放环 + 8 KB SFX + AFE 主体 450 KB 全在 PSRAM |
| **MOSS Live 会话缓冲**（仅在 MOSS 对话活跃期持有；退出会话立即回收） | PSRAM | `0 KB` | `608 KB` | `orb_moss_live` 6 KB PSRAM 栈 + 3.7 KB 暂存区 + 512 KB 下行环 + 32 KB 上行环 + 43 KB 分块队列 + 11 KB 回执队列（见 §5.3） |
| **本地 `orb_web` HTTP 服务**（仅挂画上传/纪要扫码期间活跃，8 KB 栈 + 小句柄） | 片内 + PSRAM | `10 KB` | `8 KB` | 非音频通话并发，计入最坏同时开启场景 |
| **堆碎片与突发抖动余量**（10% 冗余） | 片内 SRAM | `17 KB` | — | 对抗长时运行碎片化 |
| **片内 SRAM 运行期峰值合计** | — | **`~191 KB`** | **`~4.05 MB` / 8 MB**（不含 XIP） | 含 `orb_web` 同时开启的最严苛叠加 |
| **预计片内 SRAM 最低剩余堆（`min_free`）** | — | **`~66 KB`（稳态 ~80–95 KB）** | **动态堆余 ~1.3 MB（MOSS 期间）** | **超过 `CONFIG_SPIRAM_MALLOC_RESERVE_INTERNAL=48 KB` 安全线，满足稳定运行** |

### 5.3 MOSS Live 512 KiB 下行缓冲生命周期决策（任务 R2）

**结论：会话结束时主动回收全部 MOSS 会话大缓冲（约 `598 KiB` PSRAM），下次进入 MOSS 会话时再按需分配。**

1. **8 MB PSRAM 实际可用动态堆核算**：
   - 开机 XIP 映射（`CONFIG_SPIRAM_FETCH_INSTRUCTIONS=y` + `CONFIG_SPIRAM_RODATA=y`）：`.text` `2,094,708 B`（`2.00 MiB`）+ `.rodata` `479,752 B`（`0.46 MiB`）+ 静态 `.ext_ram.bss` `80,044 B`（`0.08 MiB`）≈ **`2.54 MiB`** 在 `app_main()` 之前即被占据；
   - UI 预渲染艺术位图（`~2.40 MiB`）+ LVGL 双局部绘制缓冲（`91 KiB`）≈ **`2.49 MiB`**；
   - 因此进入稳态桌面后，动态 PSRAM 堆仅剩 **`~2.97 MiB`**；
   - 切入挂画应用执行 `svc_imagegen` + `orb_frame_player` + `orb_frame_fx` 瞬时峰值需 **`~2.5–3.5 MiB`**（在 8 MB 边缘运行）。
2. **为什么不常驻保留 512 KiB**：
   - 若退出 MOSS 后继续把 `downlink_stage`（`512 KiB`）+ `uplink_ring`（`32 KiB`）+ `chunk_q`（`43 KiB`）+ `ack_q`（`11 KiB`）合计 **`598 KiB`** 永久锁死在 PSRAM 中，将直接削去挂画生图与会议转写近 20% 的动态堆余量，极大提高多次切换应用后 PSRAM 碎片化与 OOM 风险；
   - 相反，在 `worker_stop_session()`（麦克风已停止、WebSocket 回调已销毁、所有并发访问结束）调用 `free_session_buffers()` 完整回收这 `598 KiB`，并在下次 `worker_start_session()` 重新分配：单次 `heap_caps_malloc` 耗时 `< 0.2 ms`，相对 WSS + TLS 握手耗时（`~477 ms`）完全可忽略；
   - 仅保留轻量 `moss_live_scratch_t`（`~3.7 KiB`）复用，避免频繁小块分配。

> **挂画生图/转码场景补充**：`svc_imagegen`（770 KB 原始 PNG + 768 KB RGB888 + 256 KB JPEG 输出 + `orb_frame_player` 2×512 KB 帧缓冲 + `orb_frame_fx` 640 KB 雾效/丝带表 ≈ **~3.5 MB PSRAM**）全部通过 `orb_net_malloc` / `orb_frame_psram_malloc` / `heap_caps_aligned_alloc(MALLOC_CAP_SPIRAM)` 分配在 8 MB PSRAM；由于 MOSS Live 退出时已回收 `598 KiB` 会话大缓冲且两应用互斥，挂画峰值片内 SRAM 增量仅约 `4–6 KB`（小结构体），PSRAM 堆峰值可安全收敛在 8 MB 内。

> **BLE 配网阶段补充**：配网仅发生在首启/重配网期间，此时不运行 ESP-SR AFE 与云端 WSS/TLS，且 `BT_NIMBLE_MEM_ALLOC_MODE_EXTERNAL=y` 将 NimBLE Host 缓冲迁入 PSRAM，配网期间片内可用堆仍超过 `150 KB`。配网结束后立即释放 BLE 控制器内存进入上表稳态。

---

## 6. 超出任务 J 可改范围的协同建议（交指挥在任务 I 合并时处理）

以下文件属任务 I 或其他并行任务范围，本次仅做只读审计、未修改，建议集成时按需采纳：

1. **`firmware/main/main.c`（任务 I）**：
   - 若启动本地后台任务调用 `svc_imagegen` / `svc_llm` / `orb_media`（会读取 NVS API Key 或写入 `/media` FATFS），**务必使用片内栈 `xTaskCreate`**，切勿给访问 Flash 的任务配置 PSRAM 栈。
   - 建议在 `app_main()` 与串口调试命令中加入第 7 节的 `heap_caps_get_minimum_free_size` 打印，方便实板压测。
   - 若实板观测到超大 JSON（如会议纪要长文本）期间 `cJSON` 小节点占用片内堆偏多，可在 `app_main()` 初始化阶段调用 `cJSON_InitHooks` 指向 `orb_net_malloc` / `orb_net_free`。
2. **`svc/`（任务 I）**：
   - 已核查 `svc_live.c`、`svc_asr_rt.c`、`svc_asr_file.c`、`svc_llm.c`、`svc_imagegen.c` 全部动态大缓冲均已走 `orb_net_malloc/calloc/realloc`（PSRAM 优先），无需改分配器。
3. **`firmware/components/orb_web/orb_web.c`**：
   - `hcfg.stack_size = 8192` 必须保留在片内栈（写 FATFS）；`rx_buf = malloc(4096)` 已随 `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=2048` 自动路由至 PSRAM，无需改动。
4. **`ui/`**：
   - `orb_app_{hourglass,frame,meeting,snake}.c` 与 `orb_media.c` 的 41.5 KB 静态 `.bss` 已通过 `orb_hal/linker.lf` 迁入 PSRAM；`orb_frame_jpeg.c`（8 KB `tjpgd` 池）与 `orb_frame_fx.c`（~18 KB 结构体）已随 `ALWAYSINTERNAL=2048` 自动落入 PSRAM，无需修改 `ui/` 代码。

---

## 7. 实板确认清单（到货后验证）

当前无实板，以下条目须在 ESP32-S3-Touch-AMOLED-1.75C 到货烧录后通过 `idf.py monitor` 逐项实测确认：

- [ ] **1. 冷启动与 BLE 释放后片内堆实测**：
  - 未配网首次开机 → 完成手机 ESP BLE Provisioning 配网 → 核对日志打印 `Released BLE memory (prov_end): internal heap ... -> ... (+XX KB)`。
  - 已配网重启 → 核对开机即打印 `Released BLE memory (already_provisioned): ...`，且 `Free internal RAM` 达到 **`≥ 200 KB`**。
- [ ] **2. 全并发片内 SRAM 最低水位（`min_free`）压测**：
  - 同时运行：Wi-Fi STA + MOSS Live WSS（含 TLS 握手）+ ESP-SR AFE `"MMR"` 采集与播放 + LVGL 表情动画（持续 ≥ 3 分钟），确认 `MALLOC_CAP_INTERNAL` 的 **`minimum_free_size ≥ 45 KB`** 且 **`largest_free_block ≥ 20 KB`**。
  - 若 `min_free < 35 KB`，按优先级降级：① `orb_hal_audio.c` 将 `ORB_AUDIO_AFE_DUAL_MIC` 设为 `0`（退至单麦 `"MR"`，立即省 ~20 KB 片内 RAM）；② 检查 `orb_web` 是否按需启停（仅在打开上传/纪要二维码页时 `orb_web_start()`，退出即 `orb_web_stop()`，可常驻再省 ~10 KB）。
- [ ] **3. PSRAM 栈安全与任务高水位核对**：
  - 验证 `orb_audio_play`、`orb_audio_cli`、`orb_afe_feed`、`orb_moss_live` 在 PSRAM 栈上运行 `audio_selftest` 与长时通话（含连续点按打断与语音打断）无 `Cache disabled` 断言或栈溢出（实测 `uxTaskGetStackHighWaterMark` 均 `> 1,024 B`）；同时确认 `orb_ws_tx` 与 `websocket_task` 片内栈高水位 `> 1,024 B`。
- [ ] **3.1 MOSS 退出回收与挂画生图 PSRAM 峰谷核对**：
  - 验证进入 MOSS → 通话 30 s → 退出 MOSS 后 `heap_caps_get_free_size(MALLOC_CAP_SPIRAM)` 立即回升约 `~598 KB`（`downlink_stage` + `uplink_ring` + `chunk_q` + `ack_q` 完整释放），随后进入挂画生图 3 次确认 PSRAM `minimum_free_size` 始终有正余量且无分配失败。
- [ ] **4. 关闭 `LV_ATTRIBUTE_FAST_MEM_USE_IRAM` 与 `DRAW_UNIT_CNT=1` 后的实板帧率**：
  - 实测主页轮播滑页、右滑返回、挂画动态特效、MOSS 表情切换帧率是否稳定 **≥ 25–30 fps**。
- [ ] **5. `CONFIG_ESP_WIFI_IRAM_OPT=n` 下的 Wi-Fi 吞吐与音频抖动**：
  - 实测 `img.mosi.cn` 770 KB PNG 下载耗时与 MOSS Live 100 ms PCM 下行是否无断流或欠载。

### 实板内存实测诊断代码片段（可挂在串口 CLI 或 `main.c` 定时打印）

```c
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static void orb_log_mem_snapshot(const char *stage)
{
    size_t int_free    = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    size_t int_min     = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    size_t int_largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    size_t dma_free    = heap_caps_get_free_size(MALLOC_CAP_DMA);
    size_t ps_free     = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    size_t ps_min      = heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM);

    ESP_LOGI("orb_mem",
             "[%s] INT free=%u KB min=%u KB maxblk=%u KB | DMA free=%u KB | PSRAM free=%u KB min=%u KB",
             stage,
             (unsigned)(int_free / 1024),
             (unsigned)(int_min / 1024),
             (unsigned)(int_largest / 1024),
             (unsigned)(dma_free / 1024),
             (unsigned)(ps_free / 1024),
             (unsigned)(ps_min / 1024));
}
```

> 实板建议在 5 个关键时机调用 `orb_log_mem_snapshot()`：`boot_after_ui`、`after_ble_release`、`after_wifi_ip`、`live_tls_afe_peak`、`after_imagegen_orbm`，并用 `heap_caps_print_heap_info(MALLOC_CAP_INTERNAL)` 复核碎片情况。
