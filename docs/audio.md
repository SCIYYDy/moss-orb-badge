# moss-orb-badge 音频平台层设计、内存与实板验证文档

本文档记录任务 G（音频平台层：采集、播放、回声消除）的接口契约、ESP32-S3 固件链路、ESP-SR AFE 配置与内存预算、端到端时延估算、macOS 模拟器实现与验证结果，以及到货后的实板确认清单。

---

## 1. 平台契约 (`ui/orb_platform_audio.h`)

固件与模拟器共用统一的 16 kHz 单声道 `s16le` 流式音频接口，向上层应用（MOSS Live 实时对话、会议纪要实时转写、挂画短句转写）屏蔽底层硬件与操作系统差异：

| 参数 | 固定规格 | 说明 |
|---|---|---|
| 采样率 | `16,000 Hz` (`ORB_AUDIO_SAMPLE_RATE`) | 与 MOSS Live / ASR 云端接口零重采样直连 |
| 声道数 | `1`（单声道，`ORB_AUDIO_CHANNELS`） | 固件经 AFE 输出单声道；模拟器重采样并下混为单声道 |
| 位深 / 字节序 | `s16le`（`int16_t`） | 小端有符号 16-bit PCM |
| 麦克风回调帧长 | `20 ms = 320 samples = 640 bytes` | 无论底层 AFE 帧长（16 ms/32 ms）或 CoreAudio 块大小如何，均经重分帧 FIFO 保证严格 20 ms 回调 |

### 1.1 核心接口能力
- **麦克风流**：`orb_audio_mic_start(cfg, cb, user_ctx)` / `orb_audio_mic_stop()` / `orb_audio_mic_get_rms()`
  - 回调 `orb_audio_mic_frame_t` 提供：20 ms PCM 数据（开启 AEC 时为回声消除+降噪后的干净语音频谱）、归一化音量 RMS `[0.0f, 1.0f]`、VAD 人声状态 `vad_speech`、`aec_active` 标志与单调时间戳 `timestamp_ms`。
  - 回调在音频线程触发（**非 LVGL 线程**），推 UI 状态时须通过 `lv_async_call()` 转发。
- **播放流**：`orb_audio_play_write()` / `orb_audio_play_flush()` / `orb_audio_play_get_played_samples()` / `orb_audio_play_get_played_ms()` / `orb_audio_play_reset_played_samples()` / `orb_audio_play_get_rms()`
  - **已播放样本计数**：仅统计经 `orb_audio_play_write()` 实际送入 DAC 的样本数（不含提示音），供 MOSS Live 精确发送 `playback.chunk.completed` 与打断回执 `played_audio_ms`。
  - **打断立即清空**：`orb_audio_play_flush()` 立即丢弃播放环形缓冲中所有未播样本，并将当前播放 RMS 归零，同时返回 flush 瞬间的 `played_samples` 快照（不自动清零计数器，避免先 flush 后读导致丢失 `played_audio_ms`）。
  - **嘴形动画 RMS**：`orb_audio_play_get_rms()` 线程安全返回当前 20 ms 输出帧的归一化 RMS `[0.0f, 1.0f]`，空闲或 flush 后立即归零。
- **提示音共存策略（混音共存，Additive Mixing）**：
  - `orb_platform_play_sound()` / `orb_platform_play_tone()`（22–38 ms 短触感替代音效）不再阻塞 LVGL 线程，而是异步合成/写入独立提示音槽，由播放任务与主语音流**实时混音**：
  - 提示音与语音流重叠时，语音流柔和闪避至 `0.7x`（约 `-3 dB`）后与提示音叠加，并做 `int16_t` 饱和限幅（`[-32768, 32767]`）。
  - 提示音**不计入** `played_samples`，也**不会被** `orb_audio_play_flush()` 打断，确保 MOSS 说话期间点击 UI 触发轻响时，语音流不断流、回执计数不偏移。
- **功放 PA（GPIO46）自动门控**：
  - 开机默认关闭（`LOW`），彻底消除静态底噪。
  - 语音流或提示音任一非空且主音量 `> 0` 时自动拉高（`HIGH`），首帧做 2 ms（32 样本）线性淡入防“噗”声，并留 5 ms 功放唤醒时间。
  - 两者均清空后持续输出静音并等待 `200 ms` 尾声窗口（跨过 MOSS Live 100 ms 分块间的网络抖动，避免句中频繁开关 PA 产生爆音），超时后自动拉低 `GPIO46` 关断功放。
- **全局主音量控制、软限幅与响度上限（`ui/orb_volume.h/.c` + 设置页「音量」）**：
  - 范围 `0..100`（步进 `10`，`0` 为静音），默认 `70`，持久化于 KV 键 `"aud_vol"`（圆弧拖动期间仅实时调音不写 NVS，松手或离开页面时防抖落盘），在 `orb_ui_init()` 阶段优先加载并下发至 `orb_audio_play_set_volume()`，覆盖全部扬声器输出路径（MOSS 语音、会议、挂画、沙漏及 UI 提示音）。恢复出厂设置时自动清除 `"aud_vol"` 并恢复默认 `70`。
  - **两级无削波响度链路（基于实板 MOSS 下行电平与小腔体喇叭上限标定）**：
    - 实测 MOSS 下行语音电平均值 RMS 约 `-25.1 dBFS`（峰值 `-6.0` 至 `-13.0 dBFS`）；由 Waveshare 官方原理图（`ESP32-S3-Touch-AMOLED-1.75.pdf`）核实硬件链路为：`ES8311`（`AVDD = A3V3 = 3.3 V`，差分满幅约 `1.0–1.8 Vrms`，仅通过 `DAC_REG32` 调节 `-95.5..+32.0 dB`）→ `R26 = R28 = 150 kΩ` → `NS4150B`（`VDD = VCC3V3 = 3.3 V`，BTL 差分增益 `A_VD = 240 kΩ / 150 kΩ = 1.6 V/V = +4.08 dB`，8 Ω 负载不削波正弦上限约 `0.32–0.54 W`）→ `1511` 8 Ω 小腔体喇叭（额定 `0.7–1.0 W`，谐振频率约 `750–950 Hz`）。
    - **软件前级（Voice EQ + 4:1 DRC + 后置 910 Hz 反谐振陷波 + C¹ 软限幅）**：语音流经 **4 阶 450 Hz Butterworth 高通滤波**（两级级联 2 阶 BW2 biquad，`Q=0.7071`，`-24 dB/oct`，彻底削减 `<450 Hz` 1511 喇叭大冲程非线性失真并为 `90–350 Hz` 低频双讲检测留出 `>20–35 dB` 无回声频窗）→ 临场感峰值均衡（`+3.5 dB @ 2500 Hz, Q=0.8`）→ 快起慢放 `4:1` 语音压缩器（`+13.5 dB` 补偿、`-18 dBFS` 阈值、`-46 dBFS` 底噪门限）→ **后置 2 阶腔体反谐振陷波（`-8.0 dB @ 910 Hz, Q=1.5`）**（精准压平 1.75C 手表腔体 `+20 dB` 声学谐振峰、显著降低喇叭冲程失真并恢复 `+6 dB` ES7210 麦克风无削波余量）→ 与提示音混音并经 C¹ 平滑软限幅器（`-8.5 dBFS` / `12288` 以下纯线性，严格封顶于 `-6.02 dBFS` / `16384`）。
    - **ES8311 双模式 DAC 曲线与 ES7210 增益标定**：因 `NS4150B VDD = 3.3 V == ES8311 AVDD = 3.3 V`（`hw_gain = 0 dB`），非双工模式安装 `{0: -96.0, 10: -22.8, 100: +6.0}`（100% 达 `+6.0 dB / 0xCB`）；**MOSS 全双工 AEC 激活期自动切至 1.75C 实板标定线性曲线 `{0: -96.0, 10: -22.8, 70: -5.0, 100: -2.0}`**（70% 维持 `-5.0 dB / 0xB5`，100% 收敛至 `-2.0 dB / 0xBB`），配合 ES7210 `MIC1/2 = 21.0 dB`、`MIC3(REF) = 30.0 dB`、静音参考归零门限（`< -54 dBFS -> 0`）、`+512` 样本管线群延迟对齐及 PA `OFF -> ON` `160 ms` 静音预热，退出 AEC 自动切回非双工曲线并重新应用当前音量；全双工期间 PA 空闲自动关断维持 `3000 ms`（非双工 `200 ms`）。
  - **自适应播放抖动缓冲（Jitter Buffer，`orb_jbuf_ctrl_t`）**：`orb_hal_audio.c` 在每轮语音起播（`audio.started`）预缓冲 `95 ms`（单块 100 ms 即起播），播放中若遇真实断流则柔和淡出并自适应抬升至 `160 ms → 180 ms`（最久等待 `1.5 s` 兜底，下一轮复位 `95 ms`）；缓冲期间不推进 `played_samples`、喇叭输出静音，保持字幕对齐与硬件 AEC 参考完全精确。
  - **调音预览音**：在设置「音量」页拖动圆弧跨档（`≥ 120 ms` 节流）或点按 `-`/`+` 调整至 `> 0` 档位时都会触发短促 `"da"` 预览音（即使「提示音」开关已关，仍播放预览音）。

---

## 2. 固件音频链路与通道映射（1.75C）

```mermaid
flowchart LR
    subgraph Hardware["Waveshare ESP32-S3-Touch-AMOLED-1.75C"]
        MIC1["MIC1 (模拟麦 1)"] --> ES7210["ES7210 4ch ADC\nI2C1 0x40 (8-bit 0x80)"]
        MIC2["MIC2 (模拟麦 2)"] --> ES7210
        SPK_FB["喇叭回采信号"] -->|"硬件电阻衰减 -> MIC3"| ES7210
        ES8311["ES8311 DAC\nI2C1 0x18 (8-bit 0x30)"] --> PA["PA 功放\nGPIO46 自动门控"] --> SPK["扬声器"]
        PA -.->|"模拟回采"| SPK_FB
    end

    subgraph ESP32S3["ESP32-S3R8 (I2S1 全双工 Master, 16 kHz, MCLK=4.096 MHz)"]
        ES7210 -->|"DIN=GPIO10\n4-slot TDM (S0:M1, S1:M3_Ref, S2:M2, S3:NC)"| FEED["orb_afe_feed\nCore 1 (Prio 6)\n重排为 MMR"]
        FEED --> AFE["ESP-SR AFE v2.6.2\nAFE_TYPE_VC + LOW_COST\nAEC + 2-Mic SE + WebRTC NS/VAD\n(PSRAM 优先)"]
        AFE --> FETCH["orb_afe_fetch\nCore 1 (Prio 5)\n重分帧为 20 ms (320 样本)"]
        FETCH -->|"orb_audio_mic_cb_t"| APP["上层应用 (Live / ASR)"]
        APP -->|"orb_audio_play_write"| RING["128 KB 播放环形缓冲\n(PSRAM, 4.096 s)"]
        SFX["orb_platform_play_sound\n8 KB 提示音槽 (PSRAM)"] --> MIX["orb_audio_play\nCore 1 (Prio 6)\n混音 + RMS + PA 门控"]
        RING --> MIX
        MIX -->|"DOUT=GPIO8\nSTD (2x32-bit 槽对齐 64 BCLK)"| ES8311
    end
```

### 2.1 引脚与总线核对（以 BSP 3.0.0 为准）

| 信号 / 芯片 | 引脚 / 地址 | 核对来源 |
|---|---|---|
| I2C1 总线（共享） | `SCL = GPIO14`, `SDA = GPIO15` | `bsp/esp32_s3_touch_amoled_1_75c.h` |
| ES8311 DAC（播放） | 8-bit `0x30`（7-bit `0x18`） | `ES8311_CODEC_DEFAULT_ADDR` / BSP 3.0.0 |
| ES7210 ADC（采集） | 8-bit `0x80`（7-bit `0x40`） | `ES7210_CODEC_DEFAULT_ADDR` / BSP 3.0.0 |
| I2S1 `MCLK` | `GPIO16` (`4.096 MHz = 256 × 16 kHz`) | `BSP_I2S_MCLK` |
| I2S1 `BCLK / SCLK` | `GPIO9` (`1.024 MHz = 64 × 16 kHz`) | `BSP_I2S_SCLK` |
| I2S1 `LRCK / WS` | `GPIO45` (`16 kHz`, 50% 占空比) | `BSP_I2S_LCLK` |
| I2S1 `DOUT`（播放） | `GPIO8` | `BSP_I2S_DOUT` |
| I2S1 `DIN / DSIN`（采集） | `GPIO10` | `BSP_I2S_DSIN` |
| 功放使能 `PA` | `GPIO46`（高电平有效） | `BSP_POWER_AMP_IO` |

### 2.2 全双工时钟锁定与 ES7210 TDM 通道顺序
1. **为什么不直接调用 `bsp_audio_init(NULL)`**：BSP 3.0.0 默认将 I2S1 RX/TX 均初始化为 `22050 Hz` 单声道 STD 模式，且 `bsp_audio_codec_microphone_init()` 未开启 `MIC3` 导致 ES7210 不进入 TDM 模式。我们在 `orb_hal_audio.c` 中直接建立 I2S1 全双工：**TX 为 STD 模式，RX 为 4-slot TDM 模式**。
2. **先开 RX 再开 TX**：先以 `4 ch × 16-bit`（64 BCLK/LRCK）打开 ES7210，再以 `1 ch × 16-bit` 打开 ES8311；`esp_codec_dev` 会自动把 TX 槽宽扩展为 `2 × 32-bit`（同样 64 BCLK/LRCK），保证双工时钟严丝合缝，且播放启停无需关闭/重配 I2S 通道，避免影响采集流与 AEC 相位。
3. **ES7210 TDM 槽序 vs 物理增益掩码（关键易错点）**：
   - ES7210 使能 3 路及以上通道后进入 TDM 模式（`REG12 = 0x02`，LRCK 50% 占空比 I2S-TDM），其串行输出槽序为：
     - **Slot 0** = 物理 `MIC1`
     - **Slot 1** = 物理 `MIC3`（喇叭回采参考信号 `R`）
     - **Slot 2** = 物理 `MIC2`
     - **Slot 3** = 物理 `MIC4`（未接）
   - 而 `esp_codec_dev_set_in_channel_gain()` 的 `channel_mask` 按物理引脚编号（bit0=`MIC1`、bit1=`MIC2`、bit2=`MIC3`、bit3=`MIC4`）。因此初始化时为 `MIC1`/`MIC2` 设 `24.0 dB`，为 `MIC3`（高电平喇叭回采）设 `0.0 dB` 防止削波。
   - `orb_afe_feed` 读取 4-slot TDM 后按 `[Slot0, Slot2, Slot1]` 重排为 **`"MMR"`**（满足 ESP-SR 文档“参考通道放最后一位”的要求）。

### 2.3 ESP-SR AFE 配置与双麦 `"MMR"` vs 单麦 `"MR"` 评估
- 当前默认配置：`ORB_AUDIO_AFE_DUAL_MIC = 1`，即 **`"MMR"`**（2 麦 + 1 硬件参考），参数如下：
  - `AFE_TYPE_VC` + `AFE_MODE_LOW_COST`（含非线性残余回声抑制 NLP）
  - `aec_init = true`、`aec_mode = AEC_MODE_VOIP_LOW_COST`、`aec_filter_length = 4`（64 ms 滤波尾长）
  - `se_init = true`（双麦空间增强/BSS）
  - `ns_init = true`（`WebRTC NS`，`ns_model_name = NULL`，**零 Flash 模型分区需求**）
  - `vad_init = true`（`WebRTC VAD`, `VAD_MODE_2`，`vad_model_name = NULL`）
  - `wakenet_init = false`、`agc_init = false`
  - `memory_alloc_mode = AFE_MEMORY_ALLOC_MORE_PSRAM`、`afe_perferred_core = 1`
- **实时开销评估与退路**：
  - 在 ESP32-S3（240 MHz 双核 PIE SIMD + 80 MHz Octal PSRAM）上，`"MMR"` + `LOW_COST` + WebRTC NS/VAD 预计占用 **Core 1 约 22–30% CPU**；Wi-Fi/TLS 与 LVGL（预渲染位图 20–30 fps）主跑 Core 0，双核负载均衡可承受。
  - 若实板联调时在并发 Wi-Fi + TLS + LVGL 满帧动画下出现内部 SRAM 吃紧或 Core 1 抢占，只需将 `orb_hal_audio.c` 中的 `ORB_AUDIO_AFE_DUAL_MIC` 设为 `0`，即无缝退回单麦加参考 **`"MR"`**（关闭双麦 SE/BSS，AFE 算力降至约 10–15% 单核，且省下约 20 KB 内部 RAM）。

---

## 3. 内存与镜像占用分析

### 3.1 `idf.py size` 实测增量（ESP32-S3，`p1` 基线 `68dd06f` → 任务 G）

| 指标 | 基线 (`p1`) | 任务 G（含 `esp-sr` 2.6.2） | 增量 (Delta) | 剩余 / 说明 |
|---|---:|---:|---:|---|
| `orb_badge.bin` 固件大小 | `1,517,712 B` (`0x172890`) | `2,147,616 B` (`0x20c520`) | **`+629,904 B` (+615.1 KB)** | `ota_0` (3.5 MB) 仍余 **1.45 MB (41%)** |
| Flash Code (`.text`) | `449,736 B` | `1,006,792 B` | **`+557,056 B` (+544.0 KB)** | `dl_lib` 171 KB + `esp-dl` 139 KB + `audio_processor` 79 KB + `nsnet3`/`wakenet` 等 |
| Flash Data (`.rodata`) | `867,260 B` | `920,644 B` | **`+53,384 B` (+52.1 KB)** | 未启用 WakeNet/MultiNet/NSNet 权重，无需 `model` 分区 |
| **DIRAM（静态内部 RAM）** | `204,499 B` (59.84%) | `248,831 B` (72.81%) | **`+44,332 B` (+43.3 KB)** | 静态剩余 **`92,929 B` (~90.8 KB)** |
| ├─ `.iram0.text` | `184,803 B` | `195,167 B` | `+10,364 B` | `esp-dl` 5.3 KB + `dl_lib` 1.8 KB + `audio_processor` 1.8 KB |
| ├─ `.dram0.data` | `14,732 B` | `23,844 B` | `+9,112 B` | `dl_lib` 5.9 KB + `audio_processor` 3.1 KB |
| └─ `.dram0.bss` | `3,936 B` | `28,792 B` | `+24,856 B` | 其中 `libnsnet3.a` 静态占 19.0 KB、`esp-dl` 占 5.0 KB |

> 注：我们自己的 `liborb_hal.a` 全部静态内部 RAM 仅占 **`194 B`**（Flash `9,074 B`），所有大缓冲均动态分配在 PSRAM。

### 3.2 运行时动态内存分布（内部 SRAM vs 8 MB Octal PSRAM）

| 模块 / 缓冲区 | 存放位置 | 大小 | 说明 |
|---|---|---:|---|
| 播放流环形缓冲 (`s_play_ring`) | **PSRAM** | `128 KB` | 4.096 秒 @ 16 kHz mono s16le，抗 Live 突发 10–30 块下发 |
| 提示音混音槽 (`s_sfx_buf`) | **PSRAM** | `8 KB` | 256 ms @ 16 kHz |
| AFE 采集/重分帧工作缓冲 (`tdm_buf`, `afe_in`, `fifo`) | **PSRAM** | `~12 KB` | 采集启动时分配，停止时释放 |
| ESP-SR AFE 运行时状态 (`AFE_MEMORY_ALLOC_MORE_PSRAM`) | **PSRAM（主体）** | `~350–500 KB` | 延迟线、AFE ringbuf、BSS/AEC 状态 |
| `orb_audio_selftest()` 3 秒录音缓冲 | **PSRAM（按需）** | `96 KB` | 仅自检期间分配，结束立即释放 |
| I2S1 TX + RX DMA 描述符与缓冲（`6 × 160` 帧 × 8 B × 2） | **内部 DMA SRAM** | `~15.4 KB` | 硬件 DMA 必须位于内部 SRAM |
| 音频 FreeRTOS 任务栈（`play` 4 KB + `cli` 3 KB + 采集时 `feed` 4 KB + `fetch` 4 KB + AFE 内部任务） | **内部 SRAM** | `~18–24 KB` | 空闲时仅 `play`+`cli` 约 7 KB |
| ESP-SR AFE 内部快速 DSP/FFT 临时区（估算） | **内部 SRAM** | `~25–45 KB` | 启动时将在日志中打印实测 `int_ram` / `psram` 差值 |

> **关键观察**：链接 `esp-sr` 2.6.2 后静态 DIRAM 余量约 `90.8 KB`（ESP32-S3 启动后加上 bootloader/heap 回收区域，实际可用内部动态堆约 `150–190 KB`）。`orb_audio_mic_start()` 已打印精确的 `int_ram` 与 `psram` 占用差值，到货后第一时间可核对是否需要切换为 `"MR"` 或裁剪 `esp-sr` 中的 `libnsnet3.a` 静态 `.bss`。

---

## 4. 端到端延迟估算

### 4.1 上行采集链路（人声 → `orb_audio_mic_cb_t`）

| 环节 | 估算延迟 | 说明 |
|---|---:|---|
| ES7210 ADC 群延迟 | `~1–2 ms` | Σ-Δ ADC 滤波延迟 |
| I2S1 RX DMA 读块（256 样本 @ 16 kHz） | `16 ms` | DMA 描述符粒度 10 ms，凑满 1 个 AFE feed chunk |
| ESP-SR AFE 处理（AEC + SE + WebRTC NS/VAD） | `16–32 ms` | 1 帧 STFT 窗 + 调度 |
| 20 ms 重分帧 FIFO（256→320 样本 LCM 抖动） | `4–20 ms` | 保证回调恒定 320 样本 |
| **上行总计** | **`~40–70 ms`** | 远低于云端 1.3 s 端到端响应基线 |

### 4.2 下行播放链路（`orb_audio_play_write()` → 喇叭发声）

| 环节 | 估算延迟 | 说明 |
|---|---:|---|
| 播放任务帧粒度 | `20 ms` | 每次混音并提交 320 样本 |
| I2S1 TX DMA 管道（6 × 10 ms，典型深度 2–3 描述符） | `20–40 ms` | 实际随写入节奏在 20–60 ms 之间 |
| PA 唤醒（仅从静音起播的首包） | `+5 ms` | 连续播放期间为 `0 ms` |
| **下行总计（稳态）** | **`~40–60 ms`** | 打断 `orb_audio_play_flush()` 后约 20–40 ms 彻底静音 |

### 4.3 AEC 硬件参考对齐
- `MIC3` 直接采自 PA/喇叭端模拟回采信号，与 `MIC1`/`MIC2` 共享同一颗 ES7210 芯片与同一组 BCLK/LRCK，因此**回采参考信号与麦克风之间几乎只有声学传播延迟（约 0.2–2 ms）**，天然不存在数字缓冲漂移。
- `aec_filter_length = 4`（64 ms 回声尾长）足够覆盖小体积桌面摆件的壳体共振与近场桌面反射。

---

## 5. macOS SDL2 模拟器实现与验证

### 5.1 实现要点 (`sim/src/sim_audio.h` / `sim/src/sim_audio.c`)
- **实时采集与播放**：使用 SDL2 `SDL_OpenAudioDevice` + `SDL_AudioStream` 在 Mac 原生采样率/声道与 `16 kHz mono s16le` 之间自动重采样。
- **提示音混音共存**：`sim_platform.c` 中的 `orb_platform_play_sound()` / `orb_platform_play_tone()` 统一转发至 `sim_audio.c`，开机将 `assets/sfx/*.wav`（22050 Hz）一次性重采样到 16 kHz，与主播放流在同一回调中做 `-3 dB` 闪避叠加混音。
- **无回声消除提示**：**模拟器没有回声消除（`frame->aec_active == false`），联调实时语音对话（MOSS Live）时请务必佩戴耳机**，避免扬声器声音回灌麦克风导致误打断。
- **文件输入模式 `--mic-file <wav>`**：
  - 内置独立 RIFF/WAVE 解析与重采样器（支持 8/16/24/32-bit PCM 与 32-bit float、任意声道与采样率，自动下混单声道并重采样至 16 kHz），无需依赖 SDL 音频设备，在交互窗口模式与 `--script` 无界面模式下均可工作。
  - 文件播完后自动补零输出静音（方便触发云端 VAD 尾静音判停）。

### 5.2 新增 CLI 参数
- `--mic-file <wav>`：用指定 WAV 文件代替 Mac 麦克风作为输入流。
- `--audio-selftest`：运行 3 秒录音 → 回放 → `flush` + 提示音混音自检。
- `--audio-out <wav>`：配合 `--audio-selftest` 将 3 秒录音保存为 16 kHz 单声道 WAV 并回读验证。

### 5.3 模拟器实测验证记录
1. **实麦 3 秒录存 WAV 并回放**：
   ```sh
   ./sim/build/orb_sim --audio-selftest --audio-out /tmp/sim_live_3s.wav
   ```
   - 采集 `48,000` 样本（`150 × 20 ms` 帧），环境底噪 RMS `0.0061`（`-44.3 dBFS`，峰值 `2592`）。
   - 保存 WAV 精确 `96,044` 字节（`44 B` 头 + `96,000 B` PCM），回读校验通过。
   - 回放完成：`played=48000 samples (3000 ms)`，`pa_was_on=1`，空闲 200 ms 后 `pa_after_idle=0`；`flush` 立即清零排队缓冲（`buffered_after=0`）。
2. **`--mic-file` 文件输入模式（48 kHz 立体声 3 秒多段正弦波 WAV）**：
   - 输入构造：0–1 s 幅度 `0.25`（理论 RMS `0.1768`）、1–2 s 幅度 `0.50`（理论 RMS `0.3536`）、2–3 s 幅度 `0.10`（理论 RMS `0.0707`）。
   - 实测回调结果：150 帧完整回调，3 段平均 RMS 分别为 **`0.1768`、`0.3535`、`0.0707`**，与理论值吻合至小数点后 4 位；播放期间 500 ms 处混入 `ORB_SOUND_TICK`，最终 `played=48000` 样本精确无漂移。

---

## 6. 实板验证清单（到货后逐项确认）

当前无实板，固件仅验证编译链接通过。板子到货后，连接 USB 串口（`idf.py monitor`），输入串口命令 **`audio_selftest`**（或 `selftest`）即可触发 `orb_audio_selftest()`，按以下清单逐项核对：

- [ ] **1. I2C1 地址与编解码器探测**：确认开机日志打印 `ES8311=ok, ES7210=ok`，无 I2C NACK 报错（ES8311 `0x18`、ES7210 `0x40`）。
- [ ] **2. ES7210 TDM 4-slot 通道顺序核对**：观察 `orb_audio_selftest()` 第一阶段 1 kHz 测试音期间打印的 `TDM Slot 0..3` RMS：
  - 预期：`Slot 1`（物理 `MIC3` 回采）响应最干净且与喇叭信号高度相关；`Slot 0` (`MIC1`) 与 `Slot 2` (`MIC2`) 拾取环境/声学信号；`Slot 3` (`MIC4`) 接近底噪。
  - 若实板原理图有差异，调整 `orb_hal_audio.c` 顶部的 `ORB_ES7210_SLOT_MIC1/MIC2/REF`。
- [ ] **3. MIC1/MIC2 与 MIC3 增益调优（防削波）**：
  - 正常距离（30–50 cm）说话时，确认 `MIC1`/`MIC2` 峰值落在 `3,000–18,000`（`-20` 至 `-5 dBFS`），必要时调 `ORB_ES7210_MIC_GAIN_DB`（当前 `24.0 dB`）。
  - 喇叭最大常用音量（70–85%）播放时，确认 `MIC3` 参考通道峰值 **< 28,000**（绝不削波，否则线性 AEC 失效）；若削波或偏弱，调整 `ORB_ES7210_REF_GAIN_DB`（当前 `0.0 dB`）或 ES8311 音量上限。
- [ ] **4. 喇叭失真与 PA 开关爆音/底噪**：
  - 确认开机静置与播放结束 200 ms 后 `PA GPIO46=LOW`，贴耳无明显电流底噪。
  - 确认起播与停播无明显“噗”声；若仍有爆音，微调 2 ms 淡入长度与 `pa_set(true)` 后 5 ms 延时。
  - 确认 70%–85% 音量下 1 kHz 测试音与语音回放无破音失真。
- [ ] **5. AEC 延迟对齐与双讲（Barge-in）效果**：
  - 播放持续人声同时近场说话，录制并回放 AFE 输出，确认扬声器回声衰减充分（ERLE 目标 > 20 dB）且近端人声无严重“吃字”或抽吸感。
  - 若回声残留明显，先排查 `MIC3` 削波与相位/槽序，再评估 `aec_filter_length`（4→6）或 `AEC_MODE_VOIP_HIGH_PERF`。
- [ ] **6. 双麦 `"MMR"` 实时 CPU 与内部 RAM 压测**：
  - 同时开启 Wi-Fi + WSS TLS + LVGL 20–30 fps 动画 + AFE `"MMR"` 采集 + 播放，检查 `orb_audio_mic_start()` 打印的 `int_ram` 剩余堆与 FreeRTOS 任务水位、`lv_timer` 帧率。
  - 若内部 RAM 低于 40 KB 或出现 I2S 丢帧，将 `ORB_AUDIO_AFE_DUAL_MIC` 切至 `0`（退到单麦 `"MR"`）并记录原因。

---

## 7. 全双工与拒识（任务 F）

### 7.1 端到端全双工链路与硬件/系统 AEC 分工

MOSS Live 采用**持续上行、服务端判停与打断**的全双工架构：客户端在非断线且未静音状态下（包括 MOSS 正在播放、工具调用往返、打断之后、10 秒回复看门狗期间）始终上传 16 kHz 单声道 s16le 音频，由云端统一决定语义判停、拒识（无关自言自语、远处电视声、短附和「嗯」）与真实打断（`response.audio.stop`）。

| 平台 | 采集 / 播放后端 | 回声消除（AEC）来源 | `frame->aec_active` | 上行持续性确认 |
|---|---|---|---|---|
| **ESP32-S3 固件** | I2S1 全双工（TX STD ES8311 + RX 4-slot TDM ES7210） | ESP-SR AFE v2.6.2 `"MMR"`（`MIC3` 硬件喇叭回采参考，NLP + 2-Mic SE + WebRTC NS/VAD） | `true` | `orb_moss_live.c` 以 `enable_aec=true` 启动 `afe_feed_task` / `afe_fetch_task`；播放启停与 `orb_audio_play_flush()` 不碰 RX/AFE 任务，上行经 32 KB PSRAM 环持续喂给 MOSS。 |
| **macOS 模拟器（默认）** | CoreAudio AudioUnit `kAudioUnitSubType_VoiceProcessingIO` (`sim/src/sim_audio_vpio.c`) | macOS 系统级语音处理 I/O（Bus 0 播放自动作为 Bus 1 采集 AEC 参考） | `enable_aec=true` 时为 `true`（MOSS）；`false` 时动态设 `BypassVoiceProcessing=1` | 外放实测 8.2 s 播放期间播放均值 RMS `0.0397`（峰值 `0.1185`），VPIO 采集均值压低至 `0.0037`（`-48.6 dBFS`，>20 dB 回声抑制），无自身回声误打断（`false_echo_stops=0`）。 |
| **macOS 模拟器（`--no-aec` / `--mic-file` / 非 Apple）** | SDL2 `SDL_OpenAudioDevice` + `SDL_AudioStream` (`sim/src/sim_audio.c`) | 无（需佩戴耳机） | `false` | `--no-aec` 或环境变量 `ORB_SIM_NO_AEC=1` 或 VPIO 初始化失败时透明回退 SDL2 路径；`--script` 无头模式不打开硬件音频设备。 |

### 7.2 macOS `VoiceProcessingIO` 对其他模拟器应用的影响

- **MOSS Live（`enable_aec = true`）**：`BypassVoiceProcessing = 0`，开启系统 AEC + NS + AGC；UI 提示音（`orb_platform_play_sound`）同样经 `render_mixed_16k_locked()` 送入 VPIO Bus 0，自动纳入 AEC 参考，不会触发回声。
- **会议纪要（`orb_meeting_live.c`）与挂画录音（`orb_frame_live.c`）**：
  - 两者均以 `enable_aec = false, enable_ns = true, enable_vad = true` 调用 `orb_audio_mic_start()`。
  - 在 VPIO 模式下，`sim_audio.c` 根据 `cfg->enable_aec` 动态设置 `kAUVoiceIOProperty_BypassVoiceProcessing = 1`，避免激进 AEC/AGC 压低会议多说话人或远场人声，同时保留 16 kHz 单声道实时回调（严格 320 样本 / 20 ms 重分帧 FIFO）。
  - **系统级副作用说明**：只要 `VoiceProcessingIO` AudioUnit 处于运行状态，macOS 会将蓝牙耳机（如 AirPods）切换至 16 kHz HFP/SCO 通话模式，并可能轻度闪避其他 macOS 应用的外放音量；若仅录制多说话人会议且不希望切换蓝牙通话模式或闪避系统音频，可加 `--no-aec` 启动模拟器以回退 SDL2 采集。

### 7.3 打断与拒识的音频边界

- **本地绝不因 VAD 停播**：`moss_mic_cb()` 仅将回声消除后的 20 ms 帧写入 32 KB PSRAM 上行环，不检查 `frame->vad_speech` 做本地停播。
- **语音打断仅由服务端 `response.audio.stop` 停播**（本条限定为**语音打断**）：收到 `input.speech.started` 时播放继续，仅在外圈叠加随麦克风音量起伏的细微青绿「在听」光环；若随后收到 `input.speech.stopped` 而无 `response.audio.stop`（拒识），光环 360 ms 平滑淡出、MOSS 继续说完，且该被拒识 `turn` 的尾包 `input.transcript.done`（即便跨越 `SPEAKING → READY` 边界才到达）不会覆盖字幕、`pending_user_text` 或误武装 10 秒看门狗；仅收到 `response.audio.stop` 才立即调用 `orb_audio_play_flush()`、经单一有界 PSRAM 回执队列有序回传 `playback.chunk.completed` 与 `playback.stopped`、切换至听的状态并触发 `orb_feedback`。
- **点按人脸打断为本地立即停播**：区别于上述语音打断规则，用户在 `SPEAKING` 状态主动点按屏幕人脸属于显式本地中断手势，工作线程立即调用 `orb_audio_play_flush()` 停播，经同一条单一有界回执队列（`ack_q`，无栈上大数组）按序发送已完成分块的 `playback.chunk.completed` 与 `playback.stopped(played_audio_ms)`，切回 `LISTENING` 且持续保持上行麦克风流。
- **断线代次清理与单一 WebSocket 发送线程**：任意建连/断线终止均经 `ORB_WS_EVT_CLOSED` 通知状态机并递增连接代次 `conn_gen`，立即停播并清空下行暂存环、分块队列、待发回执、字幕与看门狗；ESP32-S3 端 `orb_net_ws.c` 将 PCM 上行与控制回执统一入队，由单一 `orb_ws_tx` 任务串行发送，消除回调与发送路径之间的锁反序。
- **上行非阻塞调度**：`orb_moss_live.c` 上行环由 16 KB 扩至 **64 KB PSRAM**（2.0 s），取消每轮 4 帧发送上限（扩至 32 帧全量排空），在工作线程每轮下行处理（`drain_downlink_stage` / 有界回执排空 `drain_ack_queue`）**前后各排空一次上行**，轮询间隔由 16 ms 收紧至 10 ms；同时 `svc_live.c` 收窄 `live->mu` 锁域（不持锁执行回调与发送），实测所有 SPEAKING 期间上行丢字节数为 **0 B**。

---

## 8. 1.75C MOSS 全双工六级双讲打断融合架构（v2）

为根治实桌 100% 音量下小喇叭非线性失真、黑盒 `AFE_TYPE_FD` `NLP_AGGR` 吞噬低 SER 双讲人声、无保持 3:1 扩展器自拆 `S02` 与 `B_jaec` 误锁等叠加问题，`enable_aec == true` 路径采用六级解耦融合管线（**`enable_aec == false` 会议/挂画录音继续完全隔离保留原 `AFE_TYPE_VC + WebRTC NS + WebRTC VAD` 路径不变**）：

1. **Stage 1（双工播音线性化与 PA 长保持）**：全双工 AEC 激活期切至 ES8311 线性化曲线（`70% -> -3.6 dB / 0xB8`，`100% -> +1.5 dB / 0xC2`）、下行 DSP 升级为 **4 阶 450 Hz Butterworth HPF** + `2.5 kHz +3.5 dB` Peaking EQ + `+13.5 dB` 4:1 DRC，并将全双工期 PA 空闲关断延长至 `3000 ms`。
2. **Stage 2（ES7210 模拟前端重平衡与双麦 LTI 同相合成）**：`MIC1/MIC2 = 24.0 dB`、`MIC3_REF = 27.0 dB`、`MIC4 = 0.0 dB`；前 8 个有效 32 ms 块（RMS `> -50 dBFS`）计算零延迟互相关 $\rho_{12}$，`rho_12 >= +0.55` 时启用严格 LTI 均值 `(MIC1+MIC2+1)>>1`，否则自动回退单麦 `MIC1` 并输出警告，同时统计 `clip_m1/m2/m3`（`|x| >= 32700`）。
3. **Stage 3（直调 `esp_aec.h` 常驻纯线性 FP32 AEC + 双路预 NLP DTD + G.168 CNG）**：
   - 绕过黑盒 `AFE_TYPE_FD` 与 `aec_nlp_process()`，直接调用 `aec_create_from_config(AEC_MODE_FD_HIGH_PERF, flen=4, SPIRAM)` 与 `aec_linear_process()`，3 × 512-sample 工作缓冲采用 `heap_caps_aligned_alloc(16, ..., MALLOC_CAP_INTERNAL)` 严格 16 字节对齐（3 KB 内部 SRAM）；
   - 实例跨 WS 重连常驻，仅离开 MOSS（`orb_audio_aec_release()`）、切入非 AEC 录音或发散重置时释放/重建；内置冷启动保护（1500 ms 活跃播音或 `ERLE_lin >= 12 dB` 连续 160 ms 提前退出，期间 `-18 dB` 压制）与发散保护（纯远端 `ERLE_lin < 8 dB` 连续 `> 300 ms` 触发重建并记 `aec_diverge++`）；
   - `orb_aec_post_t`（`ui/orb_volume.{h,c}`）按 4×128 样本（8 ms）子块运行 **A 路（相干线性残差超额）+ B 路（90–350 Hz 2 阶带通低频基音带）**预 NLP 双讲检测：纯静默豁免直通；双讲 `4 ms` 无损释放至 `1.0f` 并保持 `280 ms`；纯播音收敛态压至 `-12 dB (0.25f)`（冷启动/发散态 `-18 dB / 0.125f`）并混入功率匹配 G.168 一阶粉红 TPDF 舒适噪声（`-60..-56 dBFS`），压低 GCC-PHAT `PNR < 5.2` 避免锁死 `B_jaec`。
4. **Stage 4（两级播音压低）**：`render_mixed_frame()` 无锁组合 `fminf(s_local_preduck_gain, s_server_duck_gain)`：
   - **Tier-1 本地相干预压低**：连续 16 子块（128 ms）强双讲约 30 ms 平滑压至 `0.40f (-8.0 dB)`，`650 ms` 无云端确认且本地双讲结束后 180 ms 恢复并计 `dtd_false++`；15 s 内 3 次无确认自动抬高 Tier-1 门限 `+2.0 dB` 持续 30 s；
   - **Tier-2 云端确认深度压低**：收到 `input.speech.started` 调用 `orb_audio_play_set_duck(true)` 同步确认云端介入并压至 `0.20f (-14.0 dB)`，复用全部 P0-4 恢复路径。
5. **Stage 5（语句级 `360 ms` 保持恒增益上行电平器）**：彻底废除逐样本 3:1 扩展器，改为 20 ms 真 RMS 施密特门控（`-39.5 dBFS` 2 帧开门 / `-36.0 dBFS` 单帧快开 / `-42.5 dBFS` 关门 / `18` 帧 `360 ms` 恒增益保持 / `+12.5 dB` 线性增益 / `10 ms` 爬升 / `180 ms` 回落 / C¹ 软限幅 `<= 29204`），并接收 `dtd_near_active` 实现双讲零吞字。
6. **Stage 6（`[MOSS_DIAG:5s]` 观测埋点）**：新增 `clip_m1/m2/m3`、`m12(sum|single,rho)`、`erle_lin`、`dtd(trig/false)`、`preduck/srvduck`、`aec_diverge`。

---

## 9. 22 频带频域 Wiener 残余回声抑制器（RES v3，根治漏音与打不断）

### 9.1 根因与架构升级动机
在 1.75C 实桌外放（`vol=70%/100%`）下，ESP 线性 `aec_linear_process` 后的残余回声电平为 `-46..-38 dBFS`，与自然桌面双讲人声（`-44..-36 dBFS`）同级（**SER ≈ 0 dB**）。全频标量门（v2 `orb_aec_post`）无法同时放行人声与抑制回声：一旦开门 `g=1.0` 并叠加 `+15 dB` 上行增益，残余回声与人声一起放上云端，且说完后的 `400 ms` DTD 保持 + `360 ms` 上行保持被回声续命会产生 `0.56–1.64 s` 回声尾巴，诱发云端误建 `S02` 说话人与 `room_multi_party=true`，进而将后续真打断判为 `addr=others` 丢弃。

v3 引入 **22 频带频域 Wiener RES（`ui/orb_res.{h,c}`）**，`enable_aec == false`（会议/挂画）、`svc/` 与 `poc05` 服务端保持 **0 改动**：

```
(prev_mic_512, prev_ref_512, lin_512)
  ├─► orb_aec_post_process_512(..., out_512=NULL)   [纯 info 模式：DTD hint / Tier-1 / 冷启动 / 发散 / ERLE，无全频门控]
  └─► orb_res_process_512(s_res_inst, ...)          [22 频带 Wiener RES + 整形 CNG + near_present/far_active]
        └─► PSRAM SPSC (pcm + hop_near/hop_far)
              └─► orb_uplink_dsp_process_frame_ex(..., near_present, far_active)
                    ├─ far_active && !near_present : target=1.0f（30 ms 平滑回落，严禁开门/严禁续 hold，ul_open_far_only_ms==0）
                    ├─ far_active && near_present  : rms >= -50 dBFS 立即抬 +15 dB（5.6234x）
                    └─ !far_active（空闲）         : -39.5 单帧 / -43.0 两帧开门，360 ms 恒增益防 S02，C¹ 软限幅 < 29204
```

### 9.2 `ui/orb_res.{h,c}` 关键规格与内存/CPU 预算
- **时频变换**：`N = 512`（32 ms 窗）、`HOP = 256`（16 ms 移）、`sqrt-Hann` WOLA 完美重构（算法延迟 `+16 ms` / 256 样本，远端静默直通误差 `<= 1 LSB`，支持 `out == lin` 原地零拷贝）。
- **22 ERB 频带边界（Hz）**：`0, 100, 200, 300, 400, 510, 630, 770, 920, 1080, 1270, 1480, 1720, 2000, 2320, 2700, 3150, 3700, 4400, 5300, 6400, 7700, 8000`。
- **残余回声功率谱估计**：
  - `Y = FFT(w·(mic - lin))`（线性 AEC 自身回声估计）、`X = FFT(w·ref)`、`L = FFT(w·lin)`；
  - 混响尾音包络 `P_tilde_Y[b] = max(P_Y[b], delta * P_tilde_Y[b])`（`delta = 0.58`，`P_tilde_X` 同理）；
  - `S_hat[b] = eta[b] * P_tilde_Y[b] + nu[b] * P_tilde_X[b]`，纯远端逐带自适应（`eta` 升 `0.25`/降 `0.01` 限 `[1e-4, 2.0]`；`nu` 升 `0.10`/降 `0.01` 限 `[1e-6, 0.3]`）；
  - 学习冻结条件：`cold_start`、或 `>= 4` 个频带超 `4*(S_hat+N)`、或低频人声基音带（Bands 1..3 = 100–400 Hz，位于 450 Hz 喇叭高通阻带外）出现 `>= -55 dBFS` 超额能量、或 `dtd_hint` 为真。
- **Wiener 增益与冷启动/舒适噪声**：
  - `G[b] = max(G_min, sqrt(max(0, 1 - beta * S_hat[b] / (P_L[b] + eps))))`，`beta = 2.8`，稳态 `G_min = -30 dB`，冷启动期全带钳制 `G_min_cold = -36 dB` 防止未收敛回声泄漏；下降即时生效，上升限速 `<= +6 dB/hop`；
  - 被压低频带注入带级整形 TPDF 舒适噪声 `N[b]*(1 - G[b]^2)`（总电平严格封顶 `<= -60 dBFS`，远端 `< -56 dBFS` 静默豁免不加噪且最小统计跟踪 `N[b]`）。
- **近端语音判定 `near_present` 与 Tier-1 预压低**：
  - 宽带超额能量 `phi >= -47.0 dBFS`（`>= 3` 频带）或 100–400 Hz 基音带 `phi_low >= -45.0 dBFS` 经 `2 hop (32 ms)` 确认（`>= -38 dBFS` 强基音 1 hop 快确），0 尾挂（说完 `+80 ms` 内迅速归零），兼顾 `-44 dBFS` 轻声双讲检出与 `-51/-48/-47 dBFS` 远场同事 / `< 80 ms` 敲桌零误触；
  - 连续 `>= 6` 确认 hop（`112 ms > 104 ms`）输出 `tier1_near_req` 触发本地 `-10 dB` 预压低。
- **M3 回声自锁根治（`ui/orb_volume.c`）**：
  - 删除 `orb_aec_post` Path A / `t1_a` 的裸 `erle_db <= 9.5` 分支（强制 90–320 Hz 低频 `snr_low` 佐证），并在 hold 期间强制维持 5 子块确认，杜绝单次低 ERLE 回声尖峰无限续 hold；
  - 通过 `orb_aec_post_set_ext_near()` 用 RES `near_present` 驱动 `far_unconv` 发散检测，不再被 DTD hold 屏蔽。
- **内存、栈帧与 ESP32-S3 SIMD 性能**：
  - `sizeof(orb_res_t) = 8,800 B`（全部大缓冲在结构体内，板端常驻 PSRAM 随 `s_aec_inst` 生命周期，WS 重连调用 `orb_res_reset_transients()` 保留 `eta/nu/noise`，退出 MOSS 或切非 AEC 时调用 `orb_res_deinit()` + `free()` 零泄漏）；
  - Xtensa 静态栈审计：`orb_res_process_512 = 48 B`、`orb_res_process_512_ex = 128 B`（均远低于 `<= 256 B` 上限），由 `tools/stack/check_stack_frames.py` 强制门禁；
  - ESP32-S3 启用 `espressif__dl_fft`（`dl_rfft_f32_run / dl_irfft_f32_run` + 2 KB 16B 对齐内部 SRAM 临时区），与宿主机便携 C FFT 误差 **`<= 1 LSB`**；实板耗时 **`orb_res_process_512 = 1.58–1.75 ms/32 ms`**（门禁 `<= 2.0 ms`），`aec_direct_feed_loop` 单块总耗时 **`7.11–7.14 ms/32 ms`**（门禁 `<= 8.0 ms`）。

### 9.3 诊断埋点与回滚开关
- **`[MOSS_DIAG:5s]` 新增字段**：`res_g=%.1fdB res_echo=%.1fdBFS res_out=%.1fdBFS near_ms=%u far_ms=%u ul_open_far_only_ms=%u`（纯播音期 `ul_open_far_only_ms` 恒为 `0`）。
- **编译回滚开关 `ORB_RES_ENABLE`**（默认 `1`）：设为 `0` 时关闭 RES 并回退至 `b764cca` 安全上行门控参数（`-41/-37.5/-44/-40 dBFS`、`280 ms` hold、`+13.5 dB`，绝不回退至 `3521a74` 漏音参数）。
