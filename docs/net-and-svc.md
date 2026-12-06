# 任务 F：网络平台层、BLE 配网与云端 C 客户端说明

本文档记录任务 F（`ui/orb_platform_net.h`、固件/模拟器实现、`svc/` 纯 C 云客户端、`ui/sys/orb_sys_prov.*` 最小配网系统页）的依赖、设计与实测结果。

---

## 1. macOS 模拟器构建依赖（Homebrew）

模拟器通过 `libwebsockets`（WSS/WS）和系统 `libcurl`（HTTPS/SSE/multipart）真实连接 `api.mosi.cn` 与 `img.mosi.cn`，并通过 `libpng` + `jpeg-turbo` 完成 512×512 PNG→JPEG 转码：

```sh
brew install sdl2 libpng libwebsockets cjson jpeg-turbo pkg-config
```

构建与运行：

```sh
cmake -G Ninja -B sim/build sim
cmake --build sim/build -j

# 运行 5 条真实云端链路冒烟测试（默认从 ~/.config/orb-badge/secrets.env 读取 MOSS_API_KEY）
./sim/build/svc_smoke --out-json docs/probe-logs/svc_smoke_summary.json

# 生成配网系统页无界面截图
./sim/build/orb_sim --script sim/scripts/p1_net_capture.txt --out docs/screenshots/p1/net
```

### 新增模拟器键位与脚本命令

全部封装在 `sim/src/sim_net_cli.c`（不与已有键位 `H/B/Space/F/M/P/WASD/Esc` 冲突）：

- 交互快捷键：`N` 键切换 BLE 配网 / 网络状态系统覆盖页。
- 无界面脚本命令：
  - `net_prov`：显示 BLE 配网二维码页
  - `net_connecting <ssid>`：切换为连接中状态
  - `net_connected <ssid> <ip>`：切换为已连接状态（显示 Wi-Fi 名与 IP）
  - `net_hide`：关闭系统覆盖页

---

## 2. PNG 解码与 512×512 基线 JPEG 编码评估

| 方案 | 固件 Flash 增量 | PSRAM 峰值占用（512×512 PNG） | 结论 |
| --- | --- | --- | --- |
| **`espressif/libpng` + `espressif/esp_new_jpeg`（已采用）** | **0 KB 额外组件**（Waveshare BSP 的 `esp_lv_decoder` 已默认拉入并链接两者） | ~768 KB RGB888（16 字节对齐 PSRAM）+ ~770 KB 原始 PNG + ≤256 KB JPEG 输出（总计 < 1.9 MB / 8 MB PSRAM） | 通过 `png_create_read_struct_2` 自定义 PSRAM 分配器，零额外 Flash 体积；`esp_new_jpeg` 使用 ESP32-S3 SIMD 加速编码 4:2:0 基线 JPEG，并自动在 >256 KB 时步进降质 |
| LVGL 自带 `lodepng` | ~50 KB Flash | 解码内部同时持有压缩流 + 完整 RGBA 缓冲（~2.5 MB），仍需额外引入 JPEG 编码器 | 冗余引入第二套 PNG 解码器，未选用 |
| `pngle` | ~18 KB Flash | 流式逐行解码峰值略低，但仍需额外引入依赖组件与 JPEG 编码器 | 仓库已有 `espressif/libpng`，无必要新增外部依赖 |

模拟器端对应使用 `libpng` + `libjpeg-turbo`（强制 4:2:0 基线 JPEG、禁用渐进式），与固件行为完全一致。

---

## 3. BLE 配网与凭据存储

- **统一凭据接口**：`orb_net_get_api_key` / `orb_net_set_api_key` / `orb_net_has_api_key`。
  - 固件：存放在 NVS `"orb"` 命名空间键 `"moss_api_key"`（经 `orb_platform_kv_*`）。
  - 模拟器：优先读 KV 存储，其次环境变量 `MOSS_API_KEY`，最后回退读取 `~/.config/orb-badge/secrets.env`（可用 `ORB_SECRETS_PATH` 覆盖）。全程不打印、不提交密钥。
- **BLE 配网（ESP32-S3 仅支持 BLE）**：
  - 使用 ESP-IDF 官方 `wifi_provisioning` + `wifi_prov_scheme_ble`（NimBLE 栈，配网完成后经 `WIFI_PROV_SCHEME_BLE_EVENT_HANDLER_FREE_BTDM` 释放蓝牙控制器内存）。
  - 安全模式 `WIFI_PROV_SECURITY_1`，PoP 默认 `orb2026`，蓝牙广播名 `ORB_<MAC后3字节>`，二维码 JSON 遵循乐鑫官方 ESP BLE Provisioning App 格式。
  - 自定义 endpoint `"orb-config"` 接收 MOSS API Key（兼容 `{"api_key":"..."}`、`{"moss_api_key":"..."}` 或纯文本 Key）并写入 NVS。
  - Wi-Fi 为标准 STA 模式，兼容路由器与手机热点；连上拿到 IP 后自动启动 SNTP（`ntp.aliyun.com` / `cn.pool.ntp.org` / `pool.ntp.org`），所有 HTTPS/WSS 建连前调用 `orb_net_sntp_sync()` 确保 TLS 证书有效期校验通过。
- **配网系统页（`ui/sys/orb_sys_prov.c`）**：
  - 位于主页 5 应用之外（渲染在 `lv_layer_top()`），使用 LVGL 9.5 内置 `lv_qrcode` 生成二维码；右滑关闭，无返回按钮。
  - 备注：内置 20px 字库为 GB2312 一级汉字子集，不含二级字“鑫”，因此配网提示文案采用 `"用 ESP BLE App 扫码配网"` 以避免缺字方块；若后续集成需要显示“乐鑫”，可将“鑫”加入 `tools/fonts/charset_cjk_common.txt` 并重新生成字库。

---

## 4. 真实云端冒烟测试与 Python 探针时延对比

原始脱敏汇总见 `docs/probe-logs/svc_smoke_summary.json`（全部 5 项 `all_passed: true`，Live 总时长 `50.8 s` < 5 分钟上限，生图 `1` 张 ≤ 2 张上限）。

| 接口 / 指标 | C 客户端实测 (`svc_smoke`) | Python 探针基线 (`docs/api-notes.md`) | 说明 |
| --- | --- | --- | --- |
| **MOSS Live (`svc_live`)** | | | |
| 建连 + 握手就绪 (`session_attached → media.configured`) | **468 ms** | 477 ms | 基本一致，C 客户端略快 |
| Turn 1 说完 → 首个音频帧 | **1,296 ms** | 1,318.0 ms | 16kHz PCM16 下行 257 帧，最大 3,200 B |
| Turn 1 说完 → `set_emotion` 工具回调 | **1,643 ms** | 1,567.0 ms | 实测收到 `love (0.60)` 与 `happy (0.70)`，并异步回传 `function_call_output` + `response.create` |
| Turn 1 说完 → 首个回复文本 | **1,534 ms** | 1,661.7 ms | 略快于 Python 探针 |
| 打断 (`barge-in`) + 10s 看门狗 | **全部命中** | 实测存在打断后静默 | 正确收到 `response.audio.stop` → 回传 `playback.stopped` → `response.interrupted`，随后 10s 看门狗干净复位 |
| **实时转写 (`svc_asr_rt`, 22s 会议片段)** | | | |
| `session.created` | **415 ms** | ~250–400 ms | 含 `keyterms` 参数 |
| 首包音频 → 首个 `partial` | **1,118 ms** | 1,087.8 ms | 50 ms (1600 B) Base64 分块 |
| 首包音频 → 首个 `done` | **6,423 ms** | 6,323.4 ms | 识别出 `S01, S02` 双说话人，共 4 段 done / 29 条 partial |
| `session.stop` → `session.completed` | **914 ms**（关闭码 `1000`） | 536.2–809.4 ms | 发送纯 `{"type":"session.stop"}`（无 `event_id`），无 `1002` 报错 |
| **短句文件转写 (`svc_asr_file`, 4.16s)** | | | |
| PCM 封装 WAV + multipart 上传总耗时 | **495 ms**（HTTP 200） | 419.8–422.0 ms | 文本完全准确：“等一下先别讲了，换个话题，用一句话夸夸我吧。” |
| **会议纪要 (`svc_llm`, `nex-n2.6` 流式 SSE)** | | | |
| 流式首块延迟 (TTFT, 含思考) | **745 ms** | 629.1 ms | 模型快照 `nex-n2.6-2026-11-05` |
| 流式正文首字延迟 (`delta.content`) | **9,659 ms** | 19,928.8 ms | 跳过 `3,516` 字符 `reasoning_content`，仅回调正文 `1,754` 字符 |
| 流式总耗时 | **11,640 ms** | 23,935.0 ms | 421 chunks，usage `271 / 1446 / 1717`（输入较短 22s 片段） |
| **文生图 (`svc_imagegen`, 512×512, `xianxia`, 1 张)** | | | |
| API 生图耗时（关闭水印，`enhance=false`） | **8,345 ms** | 8,820 ms | HTTP 200，512×512 |
| PNG 立即下载耗时 | **819 ms** (`787,976 B`) | 562.4 ms (`787,976 B`) | 字节数与探针完全一致 |
| PNG → 512² 基线 4:2:0 JPEG + ORBM v1 写入 | **9 ms** (`JPEG 104,604 B`, `ORBM 105,277 B`) | 1.25 ms（仅 PIL 解码） | 远低于 256 KB 单帧上限；ORBM 头部、JPEG SOI/EOI 与 IEEE CRC32 校验全部通过 |

---

## 5. ESP32-S3 固件体积增量 (`idf.py size`)

对比基准 `68dd06f`（ESP32-S3 目标）与任务 F 合入后（含 Wi-Fi STA、NimBLE BLE 配网、`espressif/esp_websocket_client` 1.8.0、`esp_http_client`、`mbedtls` + `esp_crt_bundle`、`orb_net`、`svc`、`lv_qrcode`）：

| 指标 | 基线 (`68dd06f`) | 任务 F 构建结果 | 增量 |
| --- | ---: | ---: | ---: |
| `orb_badge.bin` | 1,517,712 B (`0x172890`, 59% free) | 2,071,568 B (`0x1f9c10`, 44% free) | **+553,856 B (+540.9 KB)** |
| Flash Code (`.text`) | 449,736 B | 903,648 B | **+453,912 B (+443.3 KB)** |
| Flash Data (`.rodata` + `.appdesc`) | 867,260 B | 930,388 B | **+63,128 B (+61.6 KB)** |
| DIRAM (`.text` + `.data` + `.bss` + `.vectors`) | 204,499 B (59.84%) | 256,419 B (75.03%, 85 KB free) | **+51,920 B (+50.7 KB)** |

3.5 MB OTA 分区仍剩余 **44%（1.52 MB）** 空间；配网完成后自动释放 BLE 控制器内存。

---

## 6. 实板确认 TODO

1. **手机 BLE 配网端到端实测**：使用乐鑫官方 iOS/Android **ESP BLE Provisioning** App 扫描 `ui/sys/orb_sys_prov` 二维码，验证 Security 1（PoP `orb2026`）、路由器与手机热点连接、以及通过自定义 endpoint `"orb-config"` 写入 MOSS API Key 到 NVS。
2. **实板 SNTP 与 TLS 证书链校验**：首次冷启动连网后确认 `ntp.aliyun.com` 校时延迟，以及 `esp_crt_bundle_attach` 对 `api.mosi.cn` 与 `img.mosi.cn` 的 TLS 握手内存峰值（内部 SRAM 剩余裕量）。
3. **ESP32-S3 上 PNG→JPEG 转码实测耗时与 PSRAM 峰值**：在实板 240 MHz + 80 MHz Octal PSRAM 上测量 `orb_net_png_to_jpeg()`（`espressif/libpng` + `espressif/esp_new_jpeg`）处理 770 KB 512×512 PNG 的真实耗时与并发 Wi-Fi/LVGL 时的帧率表现。
4. **BLE 释放后内部 SRAM 回收确认**：确认 `WIFI_PROV_SCHEME_BLE_EVENT_HANDLER_FREE_BTDM` 在配网完成后正确释放 BLE 控制器 SRAM，保证后续 WSS + TLS + I2S 音频并发运行不发生内存碎片或分配失败。
5. **“鑫”字形补齐（可选）**：若产品要求配网提示必须显示“用乐鑫 App 扫码配网”，需在集成阶段向 `tools/fonts/charset_cjk_common.txt` 补充“鑫”字并重跑 `./tools/fonts/generate_fonts.sh`。
6. **弱网 WS 背压与慢关闭实板复核**：在弱 Wi-Fi / 高丢包环境下实测 MOSS Live 与会议实时转写的 WS TX 背压退让（确认音频突发时不挤占控制帧配额、`playback.stopped` 与 `session.stop` 可重试送达），以及关闭连接耗时 > 1 s 时无 watchdog 告警或异常复位。

---

## 7. WebSocket TX 背压治理、控制帧预留与慢网络关闭（p2pre R6）

### 7.1 平台接口扩展（`ui/orb_platform_net.h`）

在保持原有 `orb_ws_send_text`（默认 `ORB_WS_TX_CONTROL`）与 `orb_ws_send_binary`（默认 `ORB_WS_TX_AUDIO`）语义不变的前提下，新增：

- **显式背压返回码**：`ORB_NET_ERR_QUEUE_FULL = -9`，区分「已入队（`ORB_NET_OK`）」、「队列满（`ORB_NET_ERR_QUEUE_FULL`）」与「连接未就绪/已关闭（`ORB_NET_ERR_CLOSED`）」。
- **分级发送接口**：`orb_ws_send_text_ex(ws, text, len, tx_class)` 与 `orb_ws_send_binary_ex(ws, data, len, tx_class)`，允许 `svc_asr_rt` 将 Base64 文本音频帧归入 `ORB_WS_TX_AUDIO`，避免挤占控制帧配额。
- **写出结果回报与统计**：`orb_ws_config_t.on_tx_result`（回报每帧实际写出结果 `ORB_WS_TX_OUTCOME_SENT` / `FAILED` / `DROPPED`，在释放 `q_mu` 后触发且销毁期静默）与 `orb_ws_get_tx_stats()`（查询累计入队/写出/失败/关闭丢弃与当前排队计数）。

### 7.2 FIFO 分级配额（`firmware/components/orb_net/orb_net_ws.c`、`sim/src/sim_net.c`）

- 总容量：`48` 项 / `96 KiB`。
- 音频上限（`ORB_WS_TX_AUDIO`，含 Live Binary PCM 与 ASR Base64 文本音频）：`32` 项 / `72 KiB`。
- 控制帧专属预留（`ORB_WS_TX_CONTROL`）：至少 **`16` 项** 与 **`24 KiB`**（且允许在未达总上限时使用剩余空间），保证高吞吐音频满载时 `playback.chunk.completed` / `playback.completed` / `playback.stopped` / `ping` / `session.stop` 仍有专属容量。

### 7.3 协议层与业务层背压不丢失保证

- **`svc_live.c`**：`svc_live_chunk_played()`、`try_send_playback_completed()`、`svc_live_playback_stopped()` 仅在 WS 入队返回 `ORB_NET_OK` 后才推进 `chunks_played` / `completed_sent` / `stopped_sent`；未成功入队的 `playback.completed` 与 `playback.stopped` 标记为待重试，由 `svc_live_poll()` 补发；`ping` 仅在入队成功后更新 `last_ping_ms`；控制帧底层写出失败通过 `on_tx_result` 经 `on_error("ws_tx_failed", ...)` 上报。
- **`ui/apps/moss/orb_moss_live.c`**：`ack_q` 出队发送遇到背压（`ORB_NET_ERR_QUEUE_FULL` / `TIMEOUT` / `NOMEM`）时通过 `ack_q_push_front_locked()` 放回队头等待下一拍重试，绝不更新已完成统计或误打 `(tx)` 日志；队列满时停止从 `chunk_q` 拉取，且必要时仅淘汰较旧分块回执以保留 `playback.stopped`。
- **`svc_asr_rt.c` + `ui/apps/meeting/orb_meeting_live.c`（R9 修订）**：
  - Base64 音频帧经 `ORB_WS_TX_AUDIO` 入队，失败时不推进 `event_seq` 且保留 `pcm_buf`；`orb_meeting_live.c` 改为 `uplink_peek()` + 成功入队后再 `uplink_consume()`（并按单调 `uplink_head_seq` 消除与 `meeting_mic_cb` 并发覆盖的重叠计数），遇到瞬时 `ORB_NET_ERR_QUEUE_FULL` 时原帧保留在环头，队列恢复后按原顺序送达，绝不静默丢帧。
  - 仅在持续背压或断线导致本地 16 KiB（~500 ms）上行环真正触顶溢出时计入丢帧统计（`dropped_audio_bytes` / `dropped_audio_frames` / `dropped_audio_ms` / `drop_gap_count`），通过 `orb_meeting_push_audio_drop()` 在录制界面给出克制的琥珀色提示条（`缓冲超限 · 遗漏 X.X 秒`，首次溢出触发一次 `ORB_FB_WARN`，长按停止时自动让位避免遮挡），并在逐字稿与生成的 Markdown 纪要（含 LLM 与兜底两条路径）追加 `## 录音遗漏标记` 注明遗漏时长与时段。
  - `svc_asr_rt.c` 用独立叶锁 `mu` 保护 `ready` / `completed` / `closed` / `stop_state` 与按序控制帧队列 `ctrl_fifo`，通过 `svc_asr_rt_stop_state()` 严格区分「未请求（`IDLE`）」「已入队待写出（`ENQUEUED`）」「底层已写出（`SENT`）」与「写出失败或关闭丢弃（`FAILED`）」，彻底消除 TX 回调先于调用方置位或跨线程竞态。`orb_meeting_live.c` 在停止阶段消费该状态：对连接仍存活时的 `session.stop` 写出失败有界重试（最多 3 次），若连接已断开、控制帧被关闭丢弃或重试耗尽则立即按断线退出，不再空等 10 秒 `session.completed`。
  - **R10 音频 TX 回执与关闭/重连缺口记账（阻塞 3）**：`svc_asr_rt.c` 不再忽略 `ORB_WS_TX_AUDIO` 类的 TX 回执。`send_audio_chunk()` 在入队前以叶锁 `mu` 向 `audio_fifo[64]` 登记 `{seq, pcm_bytes, wire_len}`（若 `orb_ws_send_text_ex()` 返回 `QUEUE_FULL` / `CLOSED` 则按 `seq` 回滚，不误计缺口、完整保留瞬时 `QUEUE_FULL` 重试与控制帧预留配额）；`svc_asr_rt_handle_tx_result()` 在收到 `FAILED` / `DROPPED` 回执时累计 `audio_dropped_bytes` 并触发新增的 `on_audio_drop(dropped_pcm_bytes, ud)` 回调（不触发 `on_error` 以免干扰控制帧错误路径）；`svc_asr_rt_destroy()` 在 `orb_ws_destroy()` join 完毕且不再有迟到回调后，将 `audio_fifo` 中残余未确认音频及 `pcm_buf` 未冲刷尾部一次性结算给 `on_audio_drop`，做到关闭/重连零漏记、零重复计数且不做重送。`ui/apps/meeting/orb_meeting_live.c` 经 `on_asr_audio_drop` 复用现有 `mtg_record_dropped_audio_bytes()`（主动中止时由 `aborting` 屏蔽），更新会议缺口统计、逐字稿 `[录音遗漏 MM:SS 网络中断，部分语音未录入]`、录制 UI 提示与 Markdown `## 录音遗漏标记`（回归用例：`test_asr_audio_tx_receipt_failed_dropped_and_destroy_settlement`、`test_meeting_ws_dropped_and_failed_audio_marks_gap_and_summary`）。
- **底层 WS 发送返回值与未完成关闭回执（`orb_net_ws.c`、`sim_net.c`）**：
  - 固件 `orb_net_ws.c` 对齐 ESP-IDF `esp_websocket_client.c:742–768`（正长度写入返回 `0` 时 SDK 已触发 `abort_connection` 并返回 `0`），模拟器 `sim_net.c` 对齐 `lws_write()` 契约：凡 `r < 0 || (size_t)r < node->len`（含正长度消息返回 `0` 及短写）一律上报 `ORB_WS_TX_OUTCOME_FAILED`（`ORB_NET_ERR_IO`），仅 `0` 长度消息返回 `0` 视为 `SENT`。
  - 明确未完成关闭回执语义：`orb_ws_close()` 不再提前覆盖 `last_close_code = 1000`；若 `esp_websocket_client_close_with_code()` 返回失败、连接尚未建立即关闭、或写失败导致连接中止，均强制停止客户端、将剩余排队帧按严格 FIFO 上报 `ORB_WS_TX_OUTCOME_DROPPED`（`ORB_NET_ERR_CLOSED`），并以异常码 `1006` 发出单次 `ORB_WS_EVT_CLOSED`（销毁期内仍保持静默防 UAF）。

### 7.4 慢网络关闭与释放顺序（> 1 s）

- 结合 `esp_websocket_client.c`（`send_close` 写帧 `portMAX_DELAY`，随后等待 `STOPPED_BIT` 超时后设 `REQUESTED_STOP_BIT` 并再等 `websocket_task` 完成 1 s `poll_read` / 1 s `poll_connection_closed`），将 `ORB_WS_TX_CLOSE_TIMEOUT_MS` 由 `1000 ms` 提升至 `2000 ms`（`svc_live` / `svc_asr_rt` 优雅关闭等待由 `120 ms` 放宽至 `250 ms`）。
- 拥有者 `orb_ws_destroy()` 始终严格执行 **`join TX 任务（portMAX_DELAY）→ esp_websocket_client_stop() → esp_websocket_client_destroy() → 释放 ws 结构体`**；进入销毁前即在 `q_mu` 下置位 `destroying` 并抑制迟到回调与 `rx_buf` 再分配。
- 主机测试（`firmware/components/orb_net/orb_net_ws_host_test.h` + `test_fw_orb_net_ws_slow_close_over_1s_join_order_no_uaf`）直接编译固件 `orb_net_ws.c`，模拟 1.1 s close 发送延迟 + 超 2 s `STOPPED` 等待 + 迟到 RX 事件，在 ASan/UBSan 与 TSan 下均验证顺序严格满足且零 UAF、零数据竞争。

### 7.5 p2pre R6 固件体积复核（`idf.py size`）

对比 `p2pre` 基线（`80142b8`）与 R6 修复后（ESP32-S3）：

| 指标 | `p2pre` 基线 (`80142b8`) | R6 构建结果 | 增量 |
| --- | ---: | ---: | ---: |
| `orb_badge.bin` | 2,745,856 B（剩余 924,160 B / 25.18%） | 2,749,136 B（剩余 920,880 B / 25.09%） | **+3,280 B (+3.2 KB)** |
| DIRAM (`.text` + `.data` + `.bss` + `.vectors`) | 169,879 B (49.71%, 剩余 171,881 B) | 169,879 B (49.71%, 剩余 171,881 B) | **0 B** |

### 7.6 p2pre R9 固件体积复核（`idf.py size`）

对比 `p2pre` 基线（`32278f8`）与 R9 修复后（ESP32-S3）：

| 指标 | `p2pre` 基线 (`32278f8`) | R9 构建结果 | 增量 |
| --- | ---: | ---: | ---: |
| `orb_badge.bin` | 2,759,392 B（剩余 910,624 B / 24.81%） | 2,766,272 B（剩余 903,744 B / 24.62%） | **+6,880 B (+6.7 KB)** |
| DIRAM (`.text` + `.data` + `.bss` + `.vectors`) | 170,103 B (49.77%, 剩余 171,657 B) | 170,415 B (49.86%, 剩余 171,345 B) | **+312 B (+0.09%)** |

`orb_ws_tx`（5,120 B 片内栈）静态栈深审计通过（最小剩余余量 **+1,536 B**）。

### 7.7 p2pre R10 固件体积复核（`idf.py size`）

对比 `p2pre` 基线（`499331d`）与 R10 修复后（ESP32-S3，含 Blocker 1/2/3）：

| 指标 | `p2pre` 基线 (`499331d`) | R10 构建结果 | 增量 |
| --- | ---: | ---: | ---: |
| `orb_badge.bin` | 2,772,512 B（剩余 897,504 B / 24.46%） | 2,772,192 B（剩余 897,824 B / 24.46%） | **-320 B** |
| DIRAM (`.text` + `.data` + `.bss` + `.vectors`) | 170,599 B (49.92%, 剩余 171,161 B) | 170,599 B (49.92%, 剩余 171,161 B) | **0 B** |

`orb_ws_tx`（5,120 B 片内栈）静态栈深审计通过（8/8 调用链全部通过，最小剩余余量 **+1,536 B**；新增音频丢帧回调链 `asr_ws_tx_result_cb` 32 B → `svc_asr_rt_handle_tx_result` 32 B → `on_asr_audio_drop` 32 B → `mtg_record_dropped_audio_bytes` 224 B，且在 `esp_websocket_client_send_*` 返回后执行）。
