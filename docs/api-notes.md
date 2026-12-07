# moss-orb-badge 云端接口实测与固件接入备忘

本文档记录在 macOS 上使用 `tools/probe/` 对 MOSS 三条云端接口与 `moss-tts-1.5-flash` 合成接口的实测结果、真实报文（已脱敏）、时延基线、TLS 证书链核对及 ESP32-S3 固件建议参数。

> 实测日期：2026-12-03  
> 原始脱敏日志目录：`docs/probe-logs/`

---

## 1. 接口连通性总览

| 能力 | 模型 / 接口 | 实测结果 | 备注 |
| --- | --- | --- | --- |
| 实时语音对话 (WSS) | `moss-live-1.0` (`wss://api.mosi.cn/v1/realtime?model=moss-live-1.0`) | **可连通并正常工作** | 虽然 `GET /v1/models` 列表未返回 `moss-live-1.0`，但该 Key 实际有权限直连并完成多轮语音对话、函数工具调用与打断停播。 |
| 实时会议转写 (WSS) | `moss-transcribe-diarize-flash-2026-09-02` (`wss://api.mosi.cn/v1/audio/transcriptions/realtime`) | **可连通并正常工作** | 支持说话人分离与 `partial`/`done` 增量更新；`session.stop` 不得携带 `event_id`。 |
| 会议纪要总结 (HTTPS) | `nex-n2.6` (`https://api.mosi.cn/v1/chat/completions`) | **可连通并正常工作** | 实际解析快照为 `nex-n2.6-2026-11-05`；默认启用推理（`reasoning_content` 先于 `content` 输出）。 |
| 语音合成辅助 (HTTPS) | `moss-tts-1.5-flash` (`GET /v1/audio/voices`, `POST /v1/audio/voices/warmup`, `POST /v1/audio/speech`) | **可连通并正常工作** | 预热与流式 PCM 合成均成功；流式 PCM 头返回采样率/声道/位深。 |

---

## 2. 实测协议细节与文档差异（以实测为准）

### 2.1 MOSS Live (`wss://api.mosi.cn/v1/realtime?model=moss-live-1.0`)

1. **`GET /v1/models` 未列出但可直接连接**：当前 Key 的 `/v1/models` 返回 15 个模型（含 `nex-n2.6`、`moss-transcribe-diarize-flash-2026-09-02`、`moss-tts-1.5-flash`），不包含 `moss-live-1.0`，但 WSS 握手与 `attach_session` 直接成功。
2. **下行 16kHz PCM 配置与响应**：
   - 发送 `media.configure` 请求下行 `pcm16 / 16000Hz` 后，`media.configured` 实测返回：
     - `profile`: `"custom"`
     - `output_audio`: `{"channels": 1, "format": "pcm16", "framing": "s16le", "sample_rate": 16000}`
     - `input_audio`: `{"channels": 1, "format": "pcm16", "framing": "s16le", "sample_rate": 16000}`
     - `playback`: `"client"`
     - 即使请求未开启视频，服务端仍会附带默认 `video` 抽帧参数（`interval_ms: 1000, jpeg_quality: 0.75, max_long_side: 512`）。
3. **工具调用 (`set_emotion`) 并不阻塞语音启动**：
   - 在指令中要求“每次回复前先调用 `set_emotion`”时，服务端先发出 `response.audio.started` 和前几包音频，约 250ms 后才在同一个 `run_id` 上下发 `response.function_call_arguments.done` 与 `response.done`（`output[].type == "function_call"`）。
   - 客户端回传 `conversation.item.create`（`function_call_output`）→ 收到 `conversation.item.created` → 发送 `response.create` 后，**原 `run_id` 继续顺畅播完后续音频直至 `response.audio.done` 和 `response.ended`**，未新建第二条 `run_id`，也没有明显卡顿语音流。
   - 因此 ESP32 固件应当把 `set_emotion` 当作**异步并行的 UI 表情驱动信号**：收到 `response.function_call_arguments.done` 时立即更新屏幕表情，同时尽快回传 `function_call_output` 与 `response.create`，不要阻塞音频播放队列。
4. **未在公开文档中详细列出的 `kind` 字段与 `backchannel`**：
   - `response.audio.started` 的 `data` 实测携带 `kind` 字段，例如 `"kind": "speech"`，以及短停顿附和时的 `"kind": "backchannel"`（实测对应文本 `"嗯"`）。
   - `input.transcript.updated` 的 `data` 实测同时携带 `"stable_text"`、`"text"` 和 `"turn"`。
5. **打断 (`barge-in`) 实测现象与风险**：
   - 模型说话期间继续上传用户语音，服务端正确触发 `input.speech.started` → `response.audio.stop`（`reason: "barge-in"`）→ 客户端清空队列并回复 `playback.stopped`（带 `played_audio_ms`）→ 服务端返回 `response.interrupted`（`reason: "barge-in"`）并正常完成新语音的 `input.transcript.done`。
   - **重要实测问题**：在两次测试中，打断触发后新语音的 `input.transcript.done` 虽正常到达，但随后 27 秒内服务端未再主动下发新一轮 `response.audio.started`（无任何 `error` 帧）。固件在收到打断后新语句的 `input.transcript.done` 时，必须设置**回复等待看门狗（如 8–10s）**，超时无响应则恢复空闲或提示用户重试，切勿死等。

#### MOSS Live 实测报文样例（已脱敏）

```json
// 1) 握手头（脱敏）
// Authorization: Bearer <REDACTED>

// 2) Client -> Server: attach_session
{"action": "attach_session", "session_id": null}

// 3) Server -> Client: session_attached
{"action": "session_attached", "data": {"delegation": "none", "memory_scope": "session", "session_id": "d575916b-db46-4bd6-a083-0c049620d598"}}

// 4) Client -> Server: session.update (节选)
{"action": "session.update", "session": {"persona": {"name": "小圆", "prompt": "..."}, "instructions": "...", "tools": [{"type": "function", "name": "set_emotion", "parameters": {"type": "object", "properties": {"emotion": {"type": "string", "enum": ["happy", "sad", "angry", "surprised", "thinking", "sleepy", "love", "neutral"]}, "intensity": {"type": "number", "minimum": 0.0, "maximum": 1.0}}, "required": ["emotion", "intensity"]}, "execution_mode": "sync"}]}}

// 5) Server -> Client: session.updated
{"action": "session.updated", "data": {"error": "", "tools": ["set_emotion"]}}

// 6) Client -> Server: media.configure (下行 16kHz PCM16)
{"action": "media.configure", "output_audio": {"format": "pcm16", "sample_rate": 16000}, "input_audio": {"format": "pcm16"}, "playback": "client"}

// 7) Server -> Client: media.configured
{"action": "media.configured", "data": {"available": {"input_audio": ["pcm16", "opus"], "output_audio": ["pcm16", "opus", "mp3"], "profiles": ["low", "standard"], "video_codecs": ["vp9", "vp8", "h264"]}, "error": "", "input_audio": {"channels": 1, "format": "pcm16", "framing": "s16le", "sample_rate": 16000}, "output_audio": {"channels": 1, "format": "pcm16", "framing": "s16le", "sample_rate": 16000}, "playback": "client", "profile": "custom", "video": {"interval_ms": 1000, "jpeg_quality": 0.75, "max_long_side": 512}}}

// 8) Server -> Client: 音频块前置上下文（紧跟一条 Binary PCM 帧）
{"action": "response.audio.context", "data": {"chunk_id": "1", "duration_ms": 100, "run_id": "run-c4f96e43-fd48-43c9-9af5-3bcaf28fee2d", "turn_id": "2"}}
// [Binary Frame: 3200 bytes = 100ms 16kHz mono s16le PCM]

// 9) Server -> Client: 工具调用 + Client 回执
{"action": "response.function_call_arguments.done", "data": {"arguments": "{\"emotion\": \"happy\", \"intensity\": 0.7}", "call_id": "call_f8e81391376f4d399e28e835", "item_id": "item_call_f8e81391376f4d399e28e835", "name": "set_emotion", "output_index": 0, "response_id": "run-c4f96e43-fd48-43c9-9af5-3bcaf28fee2d", "type": "response.function_call_arguments.done"}}
{"action": "conversation.item.create", "item": {"type": "function_call_output", "call_id": "call_f8e81391376f4d399e28e835", "output": "{\"status\": \"applied\", \"emotion\": \"happy\", \"intensity\": 0.7}"}}
{"action": "conversation.item.created", "data": {"item": {"call_id": "call_f8e81391376f4d399e28e835", "id": "item_call_f8e81391376f4d399e28e835", "type": "function_call_output"}, "type": "conversation.item.created"}}
{"action": "response.create", "response": {"call_ids": ["call_f8e81391376f4d399e28e835"]}}

// 10) Client 播放回执
{"action": "playback.chunk.completed", "run_id": "run-c4f96e43-fd48-43c9-9af5-3bcaf28fee2d", "turn_id": "2", "chunk_id": "1"}
{"action": "playback.completed", "run_id": "run-c4f96e43-fd48-43c9-9af5-3bcaf28fee2d", "turn_id": "2"}

// 11) 打断停播
{"action": "response.audio.stop", "data": {"reason": "barge-in", "run_id": "run-03f4951d-606b-4cfe-822f-4591decb7ef8", "turn_id": "4"}}
{"action": "playback.stopped", "run_id": "run-03f4951d-606b-4cfe-822f-4591decb7ef8", "turn_id": "4", "played_audio_ms": 60}
{"action": "response.interrupted", "data": {"reason": "barge-in", "run_id": "run-03f4951d-606b-4cfe-822f-4591decb7ef8", "text": "那我再", "turn_id": "4"}}
```

---

### 2.2 实时转写 (`moss-transcribe-diarize-flash-2026-09-02`)

1. **`session.stop` 严格禁止多余字段，且需区分「已入队」与「已写出」**：
   - 文档第 3 节（旧 playground 文档）写的 `{"type":"session.stop","event_id":"client-stop-1"}` 在第 5 节的 `moss-transcribe-diarize-flash-2026-09-02` 上会直接触发服务端关闭：`code=1002, reason="invalid client event"`，导致末尾约 8 秒音频丢失且收不到 `session.completed`。
   - 必须发送纯 `{"type":"session.stop"}`（不带 `event_id`），此时服务端补发完末尾分段的 `done`，再返回 `transcript.done` 与 `session.completed` 并以 `1000` 正常关闭。
   - 客户端 `svc_asr_rt` 通过叶锁与控制帧回执关联区分 `SVC_ASR_STOP_ENQUEUED` / `SVC_ASR_STOP_SENT` / `SVC_ASR_STOP_FAILED`：底层写出返回 `0`（正长度）或短写时按失败上报；若写出失败且连接仍存活则有界重试，若连接已关闭或帧在关闭时被丢弃则立即结束 `session.completed` 等待并转入已收集逐字稿总结。
2. **上行背压与缓冲极限遗漏标记**：
   - `orb_meeting_live` 上行音频采用 `peek + 成功入队后再 consume` 语义，瞬时 `ORB_NET_ERR_QUEUE_FULL` 不丢失已采音频且保留音频/控制帧配额与顺序；仅当持续背压/断线导致本地 16 KiB（~500 ms）环形缓冲真正触顶溢出时计入丢帧统计、在录制界面展示克制提示，并在逐字稿与生成的 Markdown 纪要中写入 `## 录音遗漏标记`。
3. **说话人标签与 `speaker_status` 实测行为**：
   - 每个分段的 `partial` 前 1–2 个 `revision` 通常不含 `speaker` 字段，到 `revision >= 3` 时才开始给出临时 `speaker`，且中途可能变化（本次实测观测到 `seg_0004`、`seg_0009` 从 `S03` 修正为 `S01`）。
   - `transcript.segment.done` 可能**同时包含 `speaker` 和 `"speaker_status": "unresolved"`**（例如短句 `seg_0007`），不能假设 `speaker_status == "unresolved"` 时就一定没有 `speaker` 字段；两人对话在短插句处也可能出现临时 `S03`。

#### 实时转写实测报文样例

```json
// session.created
{"type": "session.created", "session_id": "session_b2bb4b0a-a592-46b3-acd5-c78983976732", "task_id": "b2bb4b0a-a592-46b3-acd5-c78983976732", "model": "moss-transcribe-diarize-flash-2026-09-02", "input_audio_format": {"encoding": "pcm16", "sample_rate": 16000, "channels": 1, "byte_order": "little_endian"}}

// transcript.segment.partial (早期 revision 无 speaker)
{"type": "transcript.segment.partial", "segment_id": "seg_0001", "revision": 1, "start": 0, "end": 0.96, "text": "大家好。"}

// transcript.segment.done
{"type": "transcript.segment.done", "segment_id": "seg_0001", "start": 0, "end": 5.36, "text": "大家好，今天同步一下Orb Badge桌面小圆屏项目第一阶段的进展。", "speaker": "S01"}

// transcript.segment.done (带 unresolved 标记但仍有 speaker)
{"type": "transcript.segment.done", "segment_id": "seg_0007", "start": 30.7700625, "end": 35.9700625, "text": "本地只保留最近五场季奥MarkDown，通过热点网页扫码", "speaker": "S03", "speaker_status": "unresolved"}

// Client -> Server: session.stop (不可带 event_id)
{"type": "session.stop"}

// transcript.done & session.completed
{"type": "transcript.done", "segment_count": 15, "duration_seconds": 65.88, "usage": {"billable_audio_seconds": 65.88, "inference_audio_seconds": 806.6059375, "invocation_count": 148}}
{"type": "session.completed", "session_id": "session_b2bb4b0a-a592-46b3-acd5-c78983976732", "task_id": "b2bb4b0a-a592-46b3-acd5-c78983976732"}
```

---

### 2.3 文本总结 (`nex-n2.6`)

- 实际模型快照：`nex-n2.6-2026-11-05`。
- 即使设置 `reasoning_effort: "low"`，模型仍会先输出较长的 `reasoning_content`（本次流式测试中约占 19.9 秒才开始吐出正文 `delta.content`）。
- 流式模式下必须设置 `stream_options: {"include_usage": true}`，末尾在 `[DONE]` 前会出现一条 `choices: []` 的独立 `usage` 分片。

---

## 3. MOSS Live 下行音频分块字节分布

以 `output_audio: {"format": "pcm16", "sample_rate": 16000}`（16kHz 单声道 s16le，32,000 bytes/s，即 32 bytes/ms）实测两次，第二次完整三轮（总计 201 个二进制帧、564,384 bytes、17.637 秒音频）分布如下：

| 指标 | 实测值 |
| --- | --- |
| 总帧数 | 201 帧 |
| 最小字节数 | 116 bytes（首次探测最小 72 bytes） |
| 最大字节数 | **3,200 bytes**（对应 100.0 ms） |
| 均值 | 2,807.9 bytes（约 87.7 ms） |
| 中位数 | **3,200 bytes**（100.0 ms） |
| 3,200 bytes 占比 | **166 / 201（82.6%）** |
| 尾包 / 非整百毫秒包 | 35 帧（分布在 116–2,616 bytes，均为偶数） |

> 规律：服务端将稳态分块封顶在 **100 ms（3,200 bytes @ 16kHz PCM16）**，并在句首/句尾或打断边界产生小分片；每帧前必有一条 `response.audio.context` 携带 `chunk_id` 与 `duration_ms`。

---

## 4. 实测时延数据表

| 接口 / 指标 | 实测数值 | 说明 |
| --- | --- | --- |
| **MOSS Live (`moss-live-1.0`)** | | |
| WSS 建连 → `session_attached` | 477 ms | 含 TLS 握手 + `attach_session` RTT |
| Turn 1 用户说完 → 首个音频帧 | **1,318.0 ms** | 首次探测为 1,421.5 ms（含云端 VAD 尾静音判停约 480–570 ms） |
| Turn 1 用户说完 → `set_emotion` 工具调用 | **1,567.0 ms** | 首次探测为 1,761.9 ms |
| Turn 1 用户说完 → 首个文本输出 | **1,661.7 ms** | 首次探测为 1,903.5 ms |
| **实时转写 (`moss-transcribe-diarize-flash-2026-09-02`)** | | |
| 首包音频 → 首个 `partial` | **1,087.8 ms** | 50 ms 分片实时发送 |
| 首包音频 → 首个 `done` | **6,323.4 ms** | 首句结束约 5.36s + 约 0.96s 判停 |
| `session.stop` → `session.completed` | **536.2 ms** | 含末尾片段 flush |
| 65.88s 音频端到端总耗时 | **66.659 s** | 几乎零积压 |
| **会议纪要 (`nex-n2.6`)** | | |
| 非流式总耗时 | **27,579.8 ms** | `prompt=565`, `completion=2802` (`reasoning=2096`), `total=3367` |
| 流式首块延迟 (TTFT, 含思考) | **629.1 ms** | 首个 `delta.reasoning_content` |
| 流式正文首字延迟 (TTFT, `content`) | **19,928.8 ms** | 思考完成后才出正文 |
| 流式总耗时 | **23,935.0 ms** | 561 chunks; `prompt=565`, `completion=1971` (`reasoning=1265`), `total=2536` |
| **TTS (`moss-tts-1.5-flash`, 48kHz stereo PCM)** | | |
| 首字节延迟 (TTFB) | 约 400–800 ms | 详见 `docs/probe-logs/tts_gen.jsonl` |

---

## 5. 错误与关闭码记录

| 接口 | 触发条件 / 实测场景 | 观测到的错误 / 关闭码 |
| --- | --- | --- |
| 实时转写 WSS | `session.stop` 携带了 `"event_id": "client-stop-1"` | WebSocket Close **`1002`** (`invalid client event`)，未收到 `transcript.done` / `session.completed`。 |
| 实时转写 WSS | 正常发送 `{"type":"session.stop"}` 并等待收尾 | 收到 `transcript.done` → `session.completed` → WebSocket 正常关闭。 |
| 实时转写 WSS | 单帧超过 64 KiB 或非法 JSON/PCM | 文档规定：`1009`（消息过大）、`1002`（格式非法）、`1011`（服务端失败 + `error` 事件）。 |
| MOSS Live WSS | 正常结束调用 `ws.close(1000)` | 正常关闭；文档规定：首包非 `attach_session` 返回 `error(invalid_request)` 并 `1008` 关闭；并发满/维护返回 `1013`（`Session limit` / `Server draining`）。 |

---

## 6. TLS 证书链与 ESP-IDF v5.5 兼容性结论

使用 `openssl s_client -showcerts -connect api.mosi.cn:443 -servername api.mosi.cn` 实测抓链并与 ESP-IDF v5.5 官方根证书包（`components/mbedtls/esp_crt_bundle/cacrt_all.pem`，共 150 张根证书）比对：

1. **服务端下发链（共 3 级）**：
   - Depth 0：`CN=mosi.cn`，SAN 覆盖 `mosi.cn, *.mosi.cn, cdn.mosi.cn, www.mosi.cn`，有效期 `2026-01-05` 至 `2026-12-26`。
   - Depth 1：`CN=DigiCert Secure Site OV G2 TLS CN RSA4096 SHA256 2022 CA1`，由 `DigiCert Global Root G2` 签发，有效期至 `2032-12-14`。
   - Depth 2：`CN=DigiCert Global Root G2`（由 `DigiCert Global Root CA` 交叉签名的过渡证书，SHA256 `79:D5:7B:...`，有效期至 `2031-11-09`）。
2. **ESP-IDF v5.5 默认 `esp_crt_bundle` 核对结论**：
   - IDF v5.5 `Kconfig` 默认开启 `CONFIG_MBEDTLS_CERTIFICATE_BUNDLE=y` 与 `CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_DEFAULT_FULL=y`（打包 `cacrt_all.pem`）。
   - `cacrt_all.pem` 中**同时包含**自签名根证书 **`DigiCert Global Root G2`**（SHA256 `CB:3C:CB:B7:...`，有效期至 `2038-01-15`）以及 **`DigiCert Global Root CA`**（SHA256 `43:48:A0:E9:...`，有效期至 `2031-11-10`）。
   - 使用 `openssl verify -CAfile cacrt_all.pem` 验证服务端链返回 **`OK`**。
   - **结论**：ESP32-S3 固件保持默认的 `CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_DEFAULT_FULL=y` + `esp_crt_bundle_attach` 即可直接通过 `api.mosi.cn` 的 TLS 校验，**无需**硬编码或额外内置自定义 PEM（但务必在固件连接云端前通过 SNTP 校时，否则证书有效期校验会失败）。

---

## 7. 给 ESP32-S3 固件的建议参数

1. **音频分块大小（上行 / 下行）**：
   - 上行（Live & ASR）：固定 **16kHz / 单声道 / s16le**。推荐 **40 ms/帧（1,280 bytes PCM）** 或 **50 ms/帧（1,600 bytes PCM）**。
     - Live 直接发 Binary 帧（1,280 bytes）；
     - ASR 需 Base64 后包装 JSON 文本帧（1,600 bytes PCM → ~2,136 字符 Base64 → JSON 约 2.2 KiB，远低于 64 KiB 限制，适合 ESP32 WebSocket 客户端分片缓冲）。
   - 下行（Live）：配置 `output_audio: {"format": "pcm16", "sample_rate": 16000}`，服务端主流块为 **3,200 bytes（100 ms）**，单包最大按 **4,096 bytes** 预留接收缓冲区。
2. **环形缓冲 / 播放队列大小（PSRAM / DMA）**：
   - 下行每块最多 100 ms（3.2 KB），服务端会突发连续推送 4–10 块（实测首次突推 4 块 = 400 ms，后续一次突发可达 10–30 块）。
   - 建议下行播放队列至少预留 **64–128 KB**（约 2–4 秒 16kHz PCM16），按 `chunk_id` 与字节数绑定环形缓冲区偏移，播完一块（精确消耗完对应字节）立即发 `playback.chunk.completed`；I2S DMA 缓冲用 8×512B（~4 KB）即可。
   - 上行采集环形缓冲建议 **16 KB**（500 ms），防止 Wi-Fi 短暂抖动丢帧。
3. **超时设置**：
   - TLS/WS 建连超时：`10 s`。
   - Live 空闲/保活：发送 `{"action": "ping", "timestamp": ...}`，周期 **15–20 s**；`input.transcript.done` 后若超过 **10 s** 无 `response.audio.started`（含打断后异常静默场景），重置语音状态机为 Idle。
   - `nex-n2.6` 纪要 HTTP 请求：**务必开启 `stream: true`**，单块读取超时（`timeout_ms`）设为 **30 s**，总超时 **90–120 s**（因为模型会先进行约 15–20 s 的推理思考再输出正文；非流式同样需要至少 60 s 以上超时）。
4. **重连策略**：
   - Live：保存 `session_attached.data.session_id`；遇到非主动断线（或 `1013`）时采用指数退避（1s → 2s → 4s → 8s，上限 30s），重连后先尝试 `{"action": "attach_session", "session_id": "<saved>"}`，若返回失效错误再以 `session_id: null` 新建会话；**重连后必须重新发送 `session.update`（如需要）和 `media.configure` + `mic_state`**。
   - ASR：服务端明确不承诺断线续传；重连视为新会话，本地用递增 `segment_id` 偏移拼接已确认文本，避免覆盖旧会议内容。
   - 注意 Live 单连接最长 60 分钟且按连接时长计费（¥0.15/分钟）：固件仅在用户进入语音对话页/按住或开启对话模式时建立连接，退回表盘/待机或超过空闲阈值（例如 60s 无交互）应主动 `ws.close(1000)` 省钱。
5. **打断处理（语音打断 vs 点按人脸打断）**：
   - **语音打断（Voice Barge-in，仅服务端停播）**：客户端绝不因本地 VAD 或 `input.speech.started` 本地停播；仅在收到服务端 `response.audio.stop`（匹配当前 `run_id`/`turn_id`）时：
     1. 立即调用 `orb_audio_play_flush()` 停播并清空该 `run_id` 的下行暂存；
     2. 计算已完整播完的 chunk 与当前正在播 chunk 的已播毫秒数 `played_audio_ms`（未开始填 `0`），按序压入单一有界 PSRAM 回执队列（`on_audio_stop` 回调返回 `-1` 并唤醒工作线程，不在 WS RX 回调或栈上直接发包）；
     3. 工作线程先发已完成 chunk 的 `playback.chunk.completed`，再发 `playback.stopped`；
     4. 收到 `response.interrupted` 后清理本轮状态，继续保持上行麦克风流，等待下一轮回复（配合 10s 看门狗防静默）。
   - **点按人脸打断（Tap-on-Face Interrupt，显式本地立即停播）**：用户在 `SPEAKING` 状态主动点击屏幕人脸属于显式用户中断手势，工作线程立即本地调用 `orb_audio_play_flush()` 停播，经同一条单一有界回执队列按序发送已完成分块的 `playback.chunk.completed` 与 `playback.stopped(played_audio_ms)`，切回 `LISTENING` 并保持麦克风上行不中断。
6. **情绪事件处理 (`set_emotion`)**：
   - 收到 `response.function_call_arguments.done`（按 `call_id` 去重，忽略 `response.done` 中的重复项）：
     1. 立刻解析 `arguments` 中的 `emotion`（8 选 1）与 `intensity`（0–1），向 LVGL UI 任务投递表情切换事件（不阻塞 WS 收包线程）；
     2. 立即回传 `conversation.item.create`（`type: "function_call_output"`）；
     3. 收到 `conversation.item.created` 后立即回传 `response.create`（`call_ids: [call_id]`）。

---

## 8. 挂画「说一句话生图」全链路验证（生图）

本节对应 `tools/probe/image_probe.py`、`tools/probe/llm_speed_probe.py` 与 `tools/probe/short_asr_probe.py` 的实测结果（遵循需求调整：取消板端自动布局飘动框，改用全图风场 + 屏幕手动描边飘动，预设模板不预设丝巾/发带/旗帜，动效 JSON 改为全图风场参数）。

### 8.1 接口规格、尺寸限制与 URL 有效期

- **接口**：`POST https://api.mosi.cn/v1/images/generations`（模型 `moss-image-sft-1.0` / `moss-image-base-1.0`）
- **`size` 约束（文档 + 实测确认）**：宽与高各自须在 `256–2048` 之间且为 **16 的倍数**，总像素 ≤ `2,097,152`。
  - `480x480`（16×30）与 `512x512`（16×32）**均实测 HTTP 200 通过**；`466x466` 不是 16 的倍数不合法。
- **可见水印控制**：默认开启水印；传入 `"output_watermark": {"enabled": false}` 可关闭。
- **图片 URL 有效期**：`data[0].url` 指向 `img.mosi.cn`（阿里云 OSS 签名 URL，含 `Expires`、`OSSAccessKeyId`、`Signature`）。实测 `Expires - Last-Modified` 精确为 **86,400 秒（24 小时）**。板端拿到 URL 后应立即下载到 Flash/LittleFS 缓存，不可只保存 URL 长期回看。

### 8.2 问题 1（布局生图说明）

> 注：接需求调整，板端飘动方式改为「全图风场」与「屏幕手动沿元素描边」，不再依赖生图时指定矩形框。调整通知到达前已使用预算内的 3 张额度完成 `layout_1_silk` / `layout_2_hair` / `layout_3_banner` 实测（`docs/probe-logs/imagegen/layout_*_466.jpg`），结论留作参考：`moss-image-sft-1.0` 支持 `abs_centralized` + `yxyx` 布局 JSON，人物与指定元素基本落入各自矩形，但飘动丝巾/长发常与人物躯干跨框相连，固定矩形边界做纯列正弦位移会在接缝处产生撕裂感，确实不如全图风场和用户手描笔画自然。

### 8.3 问题 2：6 个高饱和风格预设模板与 `prompt_enhance` 对比

所有模板均遵循：高端游戏皮肤原画质感、不含任何具体游戏/IP 名称、主体居中、四角可被 466px 圆屏裁切、无圆形外框、无文字水印、且不预设丝巾/飘带/旗帜元素（完整模板与默认全图风场 JSON 见 `tools/probe/image_probe.py`）：

| 预设 ID | 风格 | 正向模板核心方向 | 负向词关键补充 | 默认全图风场参数（示例） |
| --- | --- | --- | --- | --- |
| `xianxia` | 国风仙侠 | 青金/朱砂流光、体积光、高饱和仙侠原画 | `modern clothing, sci-fi, monochrome, dull colors` | `amp=6.0, wl=140, spd=1.1, anchor=0.85` |
| `cyber` | 赛博霓虹 | 品红/电光青霓虹光影、金属全息反光 | `ancient, pastoral, low contrast, readable text, neon letters` | `amp=4.5, wl=110, spd=1.6, anchor=0.90` |
| `fairytale` | 梦幻童话 | 糖果水晶色彩、暖金星辉、柔雾光斑 | `horror, dark grim, gore, grayscale` | `amp=5.5, wl=160, spd=0.9, anchor=0.80` |
| `cosmos` | 星空宇宙 | 钴蓝/极光紫/炽金星尘、星环折射 | `daytime sky, flat cartoon, muddy brown, white margin` | `amp=3.5, wl=200, spd=0.6, anchor=0.50` |
| `dark_epic` | 暗黑史诗 | 熔岩炽红/黑曜石/冷冽蓝焰强对比 | `cute pastel, bright daytime, flat shading, chibi` | `amp=7.0, wl=120, spd=1.4, anchor=0.92` |
| `anime` | 日系动漫 | 剧场版赛璐璐厚涂、逆光丁达尔光斑 | `3d realistic photo, western comic, muddy, extra limbs` | `amp=5.0, wl=150, spd=1.0, anchor=0.85` |

- **`prompt_enhance` 开/关同种子（`seed=42026`）对比**（`xianxia` 与 `cyber`，样图见 `docs/probe-logs/imagegen/preset_*_466.jpg`）：
  - `prompt_enhance=false`：API 耗时 **19.24–19.28 s**（1024²）。预设模板本身已给出丰富质感与居中构图，成图主体集中、色调饱和干净。
  - `prompt_enhance=true`：API 耗时 **33.84–35.82 s**（增加 **+14.6～+16.5 s**，额外 **+¥0.03/张**）。增强器会扩写大量背景叙事（如仙侠增加远景灯笼亭台与金色光轨、赛博改为白色机甲加全息巨像与浮空车），画面更满但耗时翻近一倍、且会改写原有配色构图。
  - **建议**：挂画交互优先使用「用户短句 + 通用风格预设模板 + `prompt_enhance=false`」；仅在用户提供极短关键词（如“猫”“雪山”）且能接受 ~35s 等待时才可选开 `prompt_enhance=true`。

### 8.4 问题 3：`Nex-N2.6` 思考控制与 3 秒内方案

在 `tools/probe/llm_speed_probe.py` 中对 `nex-n2.6`（`POST /v1/chat/completions`）实测改写「一句话 + 预设 → 提示词 + 全图风场动效 JSON」：

| 测试配置 | HTTP 状态 | `ttft_any` | 正文首字 (`ttft_content`) | 总耗时 | 思考 Token / 长度 | 结论 |
| --- | --- | --- | --- | --- | --- | --- |
| `thinking: {"type": "disabled"}` | **400** | — | — | 166.9 ms | — | 报错：`Nex request rejected: Nex does not support disabling thinking` |
| `reasoning_effort: "none"` (`max_tokens=512`) | 200 | 597.2 ms | 未出正文 (`length`) | 3,968.1 ms | 512 / 847 chars | 非报错但仍强思考并耗尽预算 |
| `reasoning_effort: "minimal"` (`max_tokens=512`) | 200 | 653.3 ms | 3,513.3 ms | 3,606.4 ms | 497 / 1711 chars | 仅首字就超 3 秒且被截断 |
| `reasoning_effort: "low"` (`max_tokens=512`) | 200 | 765.0 ms | 2,116.9 ms | 5,606.8 ms | 255 / 1093 chars | 2.1s 后出正文，5.6s 仍未写完 |
| `reasoning_effort: "low"` (`max_tokens=1024`, `json_object`) | 200 | 783.4 ms | 1,676.2 ms | **4,374.3 ms** | 152 / 201 chars | 完整返回 wind FX JSON，但仍超过 3 秒目标 |

- **结论**：`nex-n2.6` **无法关闭思考**，即使设为 `low`/`minimal` 仍需 1.68–3.51 s 思考、完整输出 JSON 需 4.37–6+ s，**无法稳定满足 3 秒内完成**。
- **采用方案（不用 Nex）**：板端直接用 C 字符串将转写结果 `{user_text}` 拼入所选预设模板（耗时 ~0 ms），动效直接使用该预设自带的全图风场参数 JSON（`particle_type`, `particle_color`, `particle_dir`, `fog_density`, `wind_dir`, `wind_amplitude`, `wind_wavelength`, `wind_speed`, `wind_bottom_anchor`），需要更丰富画面时叠加 `prompt_enhance: true` 即可。

### 8.5 问题 4：按住说话短句转写对比（4.16s `interrupt.wav`）

| 方案 | 实测耗时明细 | 松手到拿到最终文本耗时 | 文本准确度 |
| --- | --- | --- | --- |
| 实时转写 WSS (`realtime`) | 建连 221–296 ms；首 `partial` 1,121–1,471 ms；`stop → done` **505.1–512.4 ms**；`stop → session.completed` **778.5–809.4 ms** | **~0.51 s**（会话收尾 ~0.80 s） | 完全准确 |
| 文件转写 HTTP (`POST /v1/audio/transcriptions`) | 单次上传 130 KB WAV + 同步返回总 RTT：**419.8–422.0 ms** | **~0.42 s** | 完全准确 |

- **板端选型建议**：按住说话 3–5 秒场景 **强烈建议用文件转写 HTTP (`POST /v1/audio/transcriptions`)**。松手后仅 ~420 ms 即可拿到最终文字（比实时转写 `session.stop` 收尾更快），音频仅 ~96–160 KB 易暂存 PSRAM，且固件无需维护 Base64 实时发送/接收双任务与 WS 状态机；仅当需要在按住屏幕过程中实时显示滚动字幕时再选用实时转写 WSS。

### 8.6 问题 5：尺寸对比、下载解码评估与费用/时延汇总

1. **实测生成与解码数据表**（共生成 13 张 ≤ 15 张上限；466px 圆裁 JPEG 共 13 张合计 `854,310 bytes` ≈ **0.815 MiB** ≤ 3 MB）：

| 分组 / 尺寸 | 像素数 | API 生成耗时 | 图片下载耗时 | 原始 PNG 大小 | Mac PIL 解码耗时 | ESP32-S3 解码/下载估算（推断） | 计费参考（文档规则） |
| --- | --- | --- | --- | --- | --- | --- | --- |
| `1024x1024` (`enhance=false`, 9张均值) | 1,048,576 | **19.47 s** (18.87–20.14 s) | 1.98 s | **3,148,566 B (3.00 MiB)** | 8.1 ms (5.93–10.26 ms) | 下载 ~2–6 s；解码 ~250–600 ms；需 2.0 MB RGB565 缓冲 | 若超 100 万像素按文档阶梯；≤100万为 ¥0.12/张 |
| `1024x1024` (`enhance=true`, 2张) | 1,048,576 | **33.84 / 35.82 s** | 1.98 / 3.02 s | 3,148,566 B (3.00 MiB) | 6.96 / 6.86 ms | 同上（端到端 ~36–42 s） | 基础价 + **¥0.03**/次 |
| `512x512` (`enhance=false`, `xianxia`) | **262,144** | **8.82 s** | **562.4 ms** | **787,976 B (769.5 KB)** | **1.25 ms** | 下载 ~0.5–1.5 s；解码 **~40–100 ms**；仅需 512 KB RGB565 | **¥0.12/张**（明确 ≤100 万像素） |
| `480x480` (`enhance=false`, `cyber`) | **230,400** | **8.25 s** | **509.2 ms** | **692,673 B (676.4 KB)** | **1.37 ms** | 下载 ~0.4–1.3 s；解码 **~35–90 ms**；仅需 450 KB RGB565 | **¥0.12/张**（明确 ≤100 万像素） |

> 注：`img.mosi.cn` 返回的 PNG 文件字节数几乎等于 `W × H × 3`（如 `1024×1024×3 = 3,145,728`，实际 PNG `3,148,566 B`），说明服务端使用无压缩/极低压缩 PNG 存储，Mac PIL 解码极快；ESP32-S3 估算基于 240 MHz Xtensa LX7 与 PSRAM 带宽相对桌面 ARM64 的经验倍率推断。

2. **最终尺寸建议**：
   - 在 466×466 圆屏上对比 `512x512`、`480x480` 与 `1024x1024` 缩图，**清晰度肉眼几乎无差异**（`480`/`512` 无任何发糊或锯齿）。
   - **推荐固件默认请求 `size: "512x512"`**（`prompt_enhance: false`）：相比 `1024x1024`，生成快一倍以上（**8.8s vs 19.5s**）、下载大小降为 **1/4**（770 KB vs 3.0 MB）、解码内存降为 **1/4**，且 `512` 相比屏幕直径 `466` 在四周恰好富余 **23 px** 边距，足以支撑陀螺仪视差平移（若 `480x480` 则只有 7 px 视差余量）。

---

## 9. MOSS Live `set_emotion` 漏调兜底策略（任务 D）

实测中 `moss-live-1.0` 并非每轮都会调用 `set_emotion`（如 `kind="backchannel"` 短附和 `"嗯"`、部分快速问答或模型偶发漏调）。若不处理，屏幕表情会一直停留在上一轮的情绪上。

### 9.1 600 ms 状态机与覆盖优先级 (`ui/apps/moss/orb_moss_live.c`)

1. **按轮次跟踪 (`run_id` / `turn_id`)**：`on_live_audio_started` 开启一轮（若 `set_emotion` 或 `output.transcript.updated` 略早到达则自动关联到同一轮），同时快照当前 `user_text`。
2. **600 ms 首字计时器**：以该轮首段非空 `output.transcript.updated` 到达时刻为 `t0`。工作线程每 `16 ms` 轮询检查：若 `now - t0 >= 600 ms` 且仍未收到本轮 `set_emotion`（且未发生 `barge-in` 打断），调用 `orb_moss_emotion_eval(bot_text, user_text, &ev)` 做本地规则判定：
   - **命中非 `neutral` 情绪**（`ev.matched == true`）：推送该情绪与强度到 UI，记为 `fallback`；
   - **未命中 / 保持 `neutral`**：不推送情绪切换（保持上一表情，记为 `保持`）；若直到 `output.transcript.done` 仍无 `set_emotion` 且此前 600 ms 尚处于 `保持`，对完整回复再复核一次以捕捉句尾情绪词。
3. **迟到工具调用覆盖与 LVGL 消费端仲裁**：若 600 ms 推送了 `fallback` 后同一轮又收到服务端 `set_emotion`，立即以服务端工具调用的 `emotion` 与 `intensity` 覆盖 UI，并在统计中记录 `tool(override)`。为消除工作线程（兜底）与 WS RX 线程（工具）并发投递 `lv_async_call` 的入队竞态，LVGL 消费端回调 `moss_ui_async_cb` 按 `(conn_gen, round_seq, emo_src)` 仲裁优先级：同轮次内 **`TOOL` 永远压过 `FALLBACK`**，且旧轮次消息绝不覆盖已应用的新轮次表情。
4. **显示层字幕 Emoji 过滤与原始文本保留**：`orb_moss_emotion_eval()` 始终消费服务端原始文本（保留 `😢`/`🎉`/`❤️` 等强情绪信号）；仅在 `orb_app_moss.c` 字幕显示层通过 `orb_moss_sanitize_subtitle()` 按 UTF-8 字素过滤无字形 Emoji（含 ZWJ 组合、肤色修饰、国旗序列、键帽数字），并将常见语义符号映射到字体已有字形（`✅/✔️`→`✓`、`❌/✖️`→`×`、`⭐/✨`→`★`、`➡️/⬅️/⬆️/⬇️`→`→/←/↑/↓`、`❗/⚠️`→`！`、`❓`→`？`）。
5. **会话统计**：每轮结算打印情绪来源（`tool` / `fallback` / `保持` / `tool(override)`），退出会话（`worker_stop_session`）时打印本会话总轮数与工具调用率 `tool_rate`。

### 9.2 数据驱动本地规则引擎 (`ui/apps/moss/orb_moss_emotion_rules.c/.h`)

- **零堆分配 / 零片内 DIRAM**：规则表 `s_emo_rules[]`（309 条中英文关键词、Emoji/颜文字、标点及否定抑制词）与上下文表 `s_ctx_rules[]` 均声明为 `static const`，在 ESP32-S3 上驻留 `.rodata`（Flash/PSRAM XIP），`.bss`/`.data` 为 `0 B`。
- **宁可保持 `neutral` 也不要错判**：
  - 阈值 `EMO_TRIGGER_THRESHOLD = 0.62f`，且互斥高分冲突（差值 `< 0.12f`）时退回 `neutral`；
  - `≤ 3` 字符且无明确情绪词的短附和（如 `"嗯"`）直接保持 `neutral`；
  - 英文采用 ASCII 大小写不敏感整词边界匹配（避免 `"sad"` 误命中 `"ambassador"`、`"love"` 误命中 `"glove"`）；
  - 否定/安抚短语通过负权重规则抵消正向子串（如 `"不开心"` → `HAPPY -1.0, SAD +0.85`；`"别难过"` → 抑制单纯 `SAD` 并转向 `LOVE`）。
- **用户话语联合参与**：当用户明显表达难过/委屈（`user_scores[SAD] >= 0.55`）且回复为非短附和时，自动抑制误判为 `happy` 并提升 `sad`/`love` 共情权重（例如用户说「我好难过」，bot 安慰「别难过啦，会好起来的」不会误判为 `happy`）。
- **验证**：`sim/tests/test_moss_emotion_rules.c`（57 条样例含 `docs/probe-logs/` 真实文本 + 48 条自编中英/Emoji/否定/上下文样例）总准确率 `57/57 (100.0%)`，`neutral` 误判率 `0`；5 轮注入状态机单测与真实云端单轮 `--live --mic-file`（`question.wav`）均通过。

---

## 10. MOSS Live 全双工与拒识协议实测（任务 F）

### 10.1 服务端事件与客户端状态机规则

`svc_live` 新增解析以下全双工上行事件，并通过 `svc_live_callbacks_t` 交由后端与 UI 联动：

| 服务端事件 | 实测报文结构 | 客户端处理规则 |
|---|---|---|
| `input.speech.started` | `{"action":"input.speech.started","data":{}}` | 经 `on_input_speech(true)` 通知后端；**绝不本地停播**。`svc_live` 与 `orb_moss_live` 在语音开始时记录该轮是否与播报重叠（`speech_during_speaking`）并重置 `speech_barge_in_accepted=false`。若当前处于 `SPEAKING`，调用 `orb_moss_push_user_speaking(true)` 在外圈叠加细微的麦克风音量光环，同时保持说话表情与嘴形动画。 |
| `input.speech.stopped` | `{"action":"input.speech.stopped","data":{}}` | 经 `on_input_speech(false)` 通知后端。**拒识归因不依赖事件到达瞬间是否仍处于 `SPEAKING`**：只要本段语音开始时与播报重叠且未收到该轮服务端 `response.audio.stop`（`speech_during_speaking && !speech_barge_in_accepted`），即使 `input.speech.stopped` 落在 `response.audio.done` 与末块 `playback.completed`（已切回 `READY`）之后，仍判定为**服务端拒识**，绑定对应 `turn`（或匿名拒识计数）、递增 `barge_in_rejections`、淡出外圈光环与未定稿字幕。 |
| `input.transcript.revised` | `{"action":"input.transcript.revised","data":{"text":"...","stable_text":"...","turn":"..."}}` | 经 `on_transcript_revised`（未注册时自动回退 `on_transcript_ex` / `on_transcript`）实时刷新用户字幕行，不切换说话状态；`SPEAKING` 期间暂存并发文本与 `turn`，**绝不提前覆盖 `pending_user_text`**（直到服务端真打断才晋升）。 |
| `input.transcript.done`（含 `SPEAKING → READY` 跨态尾包） | `{"action":"input.transcript.done","data":{"text":"...","turn":"2"}}` | **Turn 关联拒识边界**：无论 `input.speech.stopped` 在播报结束前到达还是在 `response.audio.done` + 末块 ACK 切回 `READY` 后到达，`svc_live` 与 `orb_moss_live` 均依据「语音开始时与播报重叠且未收到 `response.audio.stop`」及 `turn`（或无前置 partial 时的匿名拒识计数）完成拒识归因：命中拒识的尾包即使在 `READY` 到达，也**不写用户字幕、不覆盖 `pending_user_text` / `last_user_text`、不切 `THINKING`、且不武装 10 秒看门狗**。 |
| `response.audio.stop` + `response.interrupted` | `{"action":"response.audio.stop","data":{"reason":"barge-in","run_id":"...","turn_id":"1"}}` | **语音打断的唯一停播触发源**：收到后置位 `speech_barge_in_accepted=true`，立即 `orb_audio_play_flush()`，将已完成分块 `playback.chunk.completed` 与 `playback.stopped(played_audio_ms)` 压入单一有界回执队列由工作线程有序发送（不在 WS RX 回调直接发包），关闭并发光环、切换至 `LISTENING` 并触发 `orb_feedback(ORB_FB_TICK)`，同时保持上行不中断。若 WS TX 队列发生背压（`ORB_NET_ERR_QUEUE_FULL`），回执放回队头重试且**绝不丢弃 `playback.stopped`**；`svc_live` 仅在入队成功（`ORB_NET_OK`）后推进 `chunks_played` / `completed_sent`，并在 `svc_live_poll()` 中重试未发出的控制回执。 |
| 本地手势：点按人脸（仅 `SPEAKING` 时） | 客户端显式交互（无前置服务端事件） | **点按人脸打断为本地立即停播**：区别于「仅服务端停播」的语音打断规则，用户主动点脸立即调用 `orb_audio_play_flush()` 停播，经同一条单一有界回执队列按序发送 `playback.chunk.completed` 与 `playback.stopped(played_audio_ms)`，切回 `LISTENING` 且上行不中断。 |

### 10.2 模拟器 `--live --mic-file` 实测结果（1 条真打断 + 3 条拒识干扰）

全部场景在 MOSS 进入 `SPEAKING` 后约 0.6–1.0 s 注入目标音频，结果均与预期一致，且 **SPEAKING 期间上行丢帧均为 0 B**：

| 场景 | 注入音频内容 | 服务端事件时序摘要（相对会话起点） | 是否打断 | 说话期间上行统计 |
|---|---|---|---|---|
| **真打断（`barge_in.wav`）** | 「等一下，先别讲了，换个话题，用一句话夸夸我吧。」 | `+10763ms input.speech.started` → `+11743ms response.audio.stop (barge-in)` → `playback.stopped (played_ms=84)` → `+11767ms response.interrupted` → `+13197ms input.transcript.updated ("等一下")` → `+17994ms input.transcript.done` | **是（真打断）** | `dur=2813ms`, `sent=65,280 B (51 frames)`, `dropped=0 B`, `max_gap=82ms` |
| **拒识 1：远处电视新闻（`distract_tv.wav`）** | -37.4 dBFS 窄带新闻「据气象台今日消息，明后两天华北地区将有降温。」 | `+11007ms input.speech.started` → `+13479..16690ms input.transcript.updated` → `+16920ms input.speech.stopped`（无 `audio.stop`）→ `+17010ms input.transcript.done` | **否（拒识，继续说话）** | `dur=31391ms`, `sent=696,320 B (544 frames)`, `dropped=0 B`, `watchdog=0` |
| **拒识 2：无关自言自语（`distract_selftalk.wav`）** | -26.0 dBFS「哎呀，我水杯放哪儿去了。」 | `+8116ms input.speech.started` → `+10486..11277ms input.transcript.updated ("哎呀" / "哎呀，我水")` → `+11315ms input.speech.stopped`（无 `audio.stop`）→ `+11407ms input.transcript.done` → `+22886ms response.audio.done` → `+25501ms playback.completed (145/145 chunks)` | **否（拒识，完整说完 `runs_done=1`）** | `dur=18875ms`, `sent=423,680 B (331 frames)`, `dropped=0 B`, `max_gap=95ms`, `watchdog=0` |
| **拒识 3：短附和「嗯」（`distract_en.wav`）** | -29.0 dBFS 单字「嗯」 | 服务端直接静默过滤（无 `response.audio.stop`），MOSS 持续播报无中断 | **否（拒识，继续说话）** | `dur=30030ms`, `sent=696,320 B (544 frames)`, `dropped=0 B`, `watchdog=0` |

> **实测备注（改前 vs 改后）**：
> - 改前（16 KB 上行环、`burst < 4`、16 ms 轮询、回调持 `live->mu`）：基线真打断场景 `SPEAKING` 期间 `sent=70,400 B (55 frames)`, `dropped=0 B`, `max_gap=96ms`（`READY` 期间 `max_gap=114ms`）；但客户端未处理 `input.speech.*`，在 `+11465ms input.speech.started` 到 `+12378ms response.audio.stop` 的 913 ms 期间界面无任何响应，且拒识后若 `input.transcript.done` 在 `SPEAKING` 期间到达会错误武装 10 s 看门狗。
> - 改后（32 KB PSRAM 环、`burst < 32`、下行前后双排空、10 ms 轮询、缩窄 `live->mu` 锁域、仅 `READY` 武装看门狗）：`barge_in` 场景 `SPEAKING max_gap` 降至 `82 ms`（`READY max_gap` 降至 `99 ms`），真实实时线程（VPIO）`SPEAKING` 上行吞吐达 99.1% 实时率（`dropped=0 B`），且全部 3 类干扰音频在 `SPEAKING` 期间零误打断、零看门狗误触发。

---

## 11. MOSS 字幕单行跟随滚动与语音对齐（P3）

### 11.1 输出语音对齐算法 (`ui/apps/moss/orb_moss_align.c/.h`)

`moss-live-1.0` 不下发逐字时间戳，实测表明 `output.transcript.updated` 相对音频生成存在约 `0.5–1.0 s` 滞后；若直接以到达锚点 `(A_recv_ms, W_text)` 插值，会导致句中字幕系统性落后语音约 5–8 字（~1.1 s）。因此采用**会话自适应加权语速主估计 + 已到文本硬上限 + `audio.done` 收尾校正**：

1. **字符时长权重**：汉字 `1.0`；英文字母 `1/3`（每 3 字母 `1.0`）；数字每位 `0.6`；逗号/顿号/冒号/分号 `1.5`，句号/问号/叹号/省略号 `2.5`（停顿）；空白 `0.0`；轻量括号/引号 `0.2`。中文口语中标点平均将加权长度拉高约 **`1.12×`**（实测 `live_probe.jsonl` Run 1 `run-c4f96e43`：`77.0 / 69 = 1.116`；`run-df8fcdc5`：`120.0 / 107 = 1.121`）。
2. **主估计（轮初加权语速 × 已播放时长）**：
   - 本轮播放期间固定使用轮初锁定的 `run_rate_wps` 计算 `w_est = run_rate_wps * (P / 1000.0)`，其中 `P = (played_samples - run_start_sample) * 1000 / 16000`；
   - **初值依据**：两条已入库长回复样本的加权语速分别为 `live_probe.jsonl` Run 1（`run-c4f96e43`，69 字 / `14.56 s`：`4.74` 字/秒 / `5.29 w/s`）与 `run-df8fcdc5`（107 字 / `24.08 s`：`4.44` 字/秒 / `4.98 w/s`），均值 `5.14 w/s`，取 **`ORB_MOSS_ALIGN_DEFAULT_RATE_WPS = 5.15` 加权字/秒**（折合 `~4.60` 汉字/秒 × `1.12` 标点停顿系数）；
   - **会话内 EMA 自适应**：仅当本轮**文本完整、音频下发完成且本地实际播完**（`audio_done && text_done && playback_completed`），且**未被中途打断（`!frozen`）、未发生下行暂存丢块（`!audio_dropped`）**，且总音频 `>= 1,500 ms`、总加权字 `>= 4.0`（避免 `"嗯"` 等短附和干扰）时，才以真实值 `W_full / T` 按 `alpha = 0.35` 更新跨轮 EMA（夹持在 `[2.5, 7.5]` 加权字/秒）；不会在仅收到 `response.audio.done` 时提前学习。断线或退出会话时复位默认初值。
3. **统一快照与容量对齐**：对齐层容量为 **`ORB_MOSS_ALIGN_MAX_CHARS = 511`**（覆盖 `orb_moss_ticker` 512 B 缓冲区的全部合法 UTF-8 码点，彻底消除 256 码点后尾文永不显示的问题）。清洗入口 `orb_moss_sanitize_subtitle()` 统一去除 emoji、将 `\r`/`\n` 归一为空格、并在缓冲区满时严格按 UTF-8 边界截停，保证对齐层与显示层始终消费同一份快照。已到达文本加权长度 `W_arrived` 仅作为严格上界（`w_target <= W_arrived`），不再维护已废弃的到达锚点数组。按 `cum_w[i - 1] < cur_w` 映射回 UTF-8 字符下标，使屏上最新出现的字即为正在说出的字。
4. **`response.audio.done` 校正与丢块保护**：下行音频时长严格按实际写入 512 KiB 暂存环的样本数累计，发生溢出丢块时标记 `audio_dropped = true`（不计入丢弃时长且该轮不参与 EMA 学习）。收到 `response.audio.done` 后锁定总时长 `T = recv_audio_ms`；当全文也到达（`text_done`）时，在剩余播放窗口（上限 `1,000 ms`）内平滑过渡到 `(P / T) * W_full`（若 `audio.done` 早于 `output.transcript.done`，取 `max(w_est, (P / T) * W_arrived)` 避免未齐文本反向拉低位置），全程只进不退且限速。
5. **单通道合并快照、应用后确认与打断/停会语义**：
   - 用户行与 MOSS 行字幕的所有状态变化（`CLEAR`、`USER_TEXT`、`START`、`TEXT`、`PROGRESS`、`FREEZE`）收敛至后端单一 PSRAM 快照邮箱（`moss_sub_snapshot_t`，受 `play_mu` 保护），携带 `(gen, conn_gen, clear_seq, user_rev, bot_run_seq, bot_text_rev, bot_progress_rev, bot_freeze_rev)` 与严格单调 `uint64_t pub_ver`。任一变化只递增 `pub_ver`；发布时仅排入单个 LVGL 回调（`cb_pending` 去重），由 LVGL 线程读取最新快照按固定顺序 `CLEAR → USER → START → TEXT → FREEZE/PROGRESS` 原子应用，规避 LVGL 9.5 `lv_async_call`（`lv_timer_create` 头插）LIFO 倒序丢字，且无需逐次堆分配、不发生事件队列溢出。
   - **应用后确认（apply-after-ack）**：`applied_ver` 仅在 LVGL 回调实际完成 UI 推送后回写，不再以「排队成功」为确认；若 `orb_live_async_call` 失败，保持 `pub_ver > applied_ver` 由工作线程自动重试。旧 `pub_ver` 不可覆盖新版本；同轮仅文本修订缩短（`set_subtitle` 同步钳位）或显式 `FREEZE` 才允许下修可见字数。
   - `svc_live` 将 `output.transcript.*` 的 `data.run_id` 与 `response.ended` 透传给上层：早于 `response.audio.started` 到达的文本按 `run_id` 保守暂存（暂不提前直显，避免慢到语音在起播前泄字），附 `5 s` 无更新有效期（`MOSS_STAGED_TEXT_TTL_MS = 5000 ms`），到期无音频绑定且无显式终态即丢弃；仅在显式非取消 `response.ended` 且无音频时才确认纯文本直显；慢到的同轮 `audio.started` 始终恢复播放对齐与打断截断；打断过滤按 `run_id` 隔离，不会误吞下一轮纯文本。
   - **断线与显式停会清理**：连接截止代数 `conn_gen`（`play_mu`）为唯一真源，与字幕 `CLEAR` 请求在同一临界区内原子更新；显式停会（含息屏休眠 `moss_on_power_sleep`、60 s 空闲断开）在 LVGL 入口同步清两行，同时后端先推进 `active_gen` 再断开 WS 并以新 `(session_gen, conn_gen)` 可靠交付清理。
   - 清洗后为空的快照（如纯 emoji）仅清当前可见文字，保留 run 身份与进度上限；会话/轮次清理走显式 `CLEAR` 入口。
   - 收到 `response.audio.stop` 或点脸打断时以 `orb_audio_play_flush()` 样本精确冻结位置；`response.interrupted` 缺少或为非字符串 `text` 时传 `NULL`（保留冻结字数，不裁到 0），仅在存在有效非空校正前缀时作只下修不前进的裁切。
6. **内存与栈预算**：`orb_moss_align_t`、单通道快照邮箱（`sub_state` + LVGL 专用副本 `sub_ui_copy`）与 `align_clean_buf[512]` 均置于 PSRAM 分配的 `moss_live_scratch_t` 中，受 `play_mu` 非嵌套保护，字幕更新零堆分配，其余状态/表情/音量消息按类型紧凑分配，不占用静态片内 DRAM `.bss` 与 `6 KiB` 工作任务栈。

### 11.2 单行跟随滚动控件与左边缘 24 px 渐隐选型 (`ui/apps/moss/orb_moss_ticker.c/.h`)

两行字幕（用户行 `y=326, w=316, #9EE7FF`；MOSS 行 `y=360, w=276, #FFFFFF`）共用 `orb_moss_ticker_t`，去掉 `LV_LABEL_LONG_DOT` 截断：

- 文本宽度 `<=` 行宽时保持居中、不启用左渐隐；超过行宽时切换左对齐视窗，目标偏移 `target_x = 0.85 * W - text_w`（最新字停在行宽约 85% 处），右侧干净裁切不留省略号。
- 水平平移采用指数缓动（`tau = 65 ms`，约 150–250 ms 追上），仅在可见文本、取整像素偏移、渐隐强度或透明度变化时调用 `lv_obj_invalidate(t->obj)`，严格只重绘该行区域。
- **左边缘 24 px 渐隐选型（板上性能理由）**：
  1. `firmware/sdkconfig.defaults` 关闭了 `LV_DRAW_SW_SUPPORT_RGB888`，而 LVGL 9.5 的水平渐变矩形（`LV_GRAD_DIR_HOR`）依赖 `RGB888` 混色，因此不可用；
  2. 采用 `24 × 1` `ARGB8888` 常量表（`96 B` `.rodata`，`0 B` RAM）配合 `lv_draw_image(..., tile=1)` 覆盖左边缘 `24 × 26` 区域（仅 `624` 像素、1 个绘制任务 + 1 个 `lv_draw_label` 任务），比逐字 `lv_draw_letter`（15–20 个绘制任务）更省调度开销，且在 20 px 汉字跨边界时实现平滑逐像素溶解；
  3. 两行左渐隐区距圆心最大半径分别为 `197.8 px`（用户行）与 `206.0 px`（MOSS 行），均严格位于纯黑 `#000000` 内区（环境光晕半径 `160 px` 之外、外圈光环内缘 `>= 213 px` 之内），与真透明遮罩在任意文字透明度下数学等价。

### 11.3 对齐样本来源、提取脚本与回归验收

对齐测试样本统一通过 [`tools/probe/extract_moss_align_samples.py`](../tools/probe/extract_moss_align_samples.py) 提取、脱敏（截断完整 run UUID、校验不含密钥/Bearer）并以 JSONL 形式固化在 `sim/tests/fixtures/`：

- **`sim/tests/fixtures/moss_align_c4f96e43.jsonl`**（32 条 500 ms 采样，69 字 / `T=14,560 ms`）：直接由仓库内原始抓包日志 `docs/probe-logs/live_probe.jsonl` Run 1 通过 `--mode probe-jsonl --run-id run-c4f96e43-fd48-43c9-9af5-3bcaf28fee2d` 端到端复现提取。
- **`sim/tests/fixtures/moss_align_df8fcdc5.jsonl`**（69 条 500 ms 采样，107 字 / `W_full=120.0` / `T=24,080 ms`）：来源于 P3 开发期间 `orb_sim --live` 的 `[moss-live]` stdout 实采（从提交 `2b900f5` 保留并脱敏入库；当时的原始终端日志未随仓归档；后续新采集的 `[moss-live]` 日志均可用同一脚本 `--mode sim-log` 直接提取）。
- **参考真值说明**：下列回放表中的 `GT = weight_to_char((P / T) * W_full)` 为加权均匀代理参考（非人工逐音素标注）；为避免只测同源线性参考，单元测试另外包含独立的人工分句变速+停顿用例（`test_nonuniform_clause_timing_and_pause_accuracy`）。

`moss_align_df8fcdc5.jsonl` 关键采样点对比（改前：锚点主估计 vs 改后：速率主估计 `5.15 w/s` + 文本上限 + `audio.done` 校正）：

| 已播放 `P` | 已到文本 | 代理参考 `GT` | 改前：锚点主估计（偏差） | 改后：速率主估计（偏差） |
|---:|---:|---:|---:|---:|
| `360 ms` | `1` | `2` | `1` (`-1`) | **`1` (`-1`)** |
| `3,140 ms` | `17` | `16` | `9` (`-7`) | **`16` (`+0`)** |
| `5,940 ms` | `29` | `28` | `23` (`-5`) | **`29` (`+1`)** |
| `8,720 ms` | `40` | `39` | `34` (`-5`) | **`40` (`+1`)** |
| `12,000 ms` | `55` | `54` | `48` (`-6`) | **`55` (`+1`)** |
| `14,840 ms` | `69` | `67` | `62` (`-5`) | **`69` (`+2`)** |
| `17,880 ms` | `81` | `81` | `75` (`-6`) | **`81` (`+0`)** |
| `20,640 ms` | `94` | `94` | `86` (`-8`) | **`94` (`+0`)** |
| `22,360 ms` (`audio.done`) | `100` | `102` | `94` (`-8`) | **`100` (`-2`)** |
| `23,800 ms` | `105` | `107` | `104` (`-3`) | **`105` (`-2`)** |
| `24,080 ms` (结束) | `107` | `107` | `107` (`+0`) | **`107` (`+0`)** |

| 汇总指标（`ctest` 自动回放） | 结果 | 验收阈值 | 说明 |
|---|---:|---:|---|
| `moss_align_df8fcdc5.jsonl` 句中平均绝对偏差 / 最大落后 / 相对已到文本最大落后 | **`0.74` / `3` / `0` 字** | `<= 2.0` / `<= 4` / `<= 3` 字 | 改前锚点方案为 `6.07` / `9` 字 |
| `moss_align_c4f96e43.jsonl` 句中平均绝对偏差 / 最大落后 / 相对已到文本最大落后 | **`2.34` / `9` / `1` 字** | `<= 2.5` / `<= 10` / `<= 3` 字 | `live_probe.jsonl` Run 1 在第 50 字处存在服务端 1.5 s 文本停顿，物理上限为 9 字，相对已到文本仅滞后 1 字 |
| 非均匀分句变速 + 600 ms 停顿用例平均偏差 / 最大偏差 | **`0.63` / `2` 字** | `<= 2.5` / `<= 5` 字 | 独立分句时间戳，不依赖 `(P/T)*W_full` |
| 超前于已到文本次数 / 结束位置完整性 | **`0` 次 / `100%`** | `0` / `100%` | 两条样本分别精确收敛至 `107/107` 与 `69/69` |

上述样本回放与回归断言均已纳入 `sim/tests/test_moss_align.c`（`test_real_live_log_accuracy_regression`、`test_nonuniform_clause_timing_and_pause_accuracy`、`test_i2_ema_learns_only_after_natural_local_playback` 等）并接入 `ctest`。


