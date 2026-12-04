# moss-orb-badge 电源管理、防烧屏与续航设计文档

本文档记录 `moss-orb-badge`（目标硬件：Waveshare **ESP32-S3-Touch-AMOLED-1.75C**）的全局空闲熄屏、AMOLED 防烧屏、低功耗休眠架构、**PWR 长按 3 s 深度睡眠 vs AXP2101 关机取舍结论**、分状态电流与续航估算，以及到货后的实板电流实测点清单。

---

## 1. 全局空闲策略、可配设置接口与防烧屏设计

亮屏时间与用户亮度在 `ui/orb_power.h` 提供设置接口并经 `orb_platform_kv_*` 持久化（由独立「设置」应用调用，本模块不构建设置界面）；其余防烧屏与安全策略采用合理固定值：

### 1.1 设置对接接口与 KV 键名（`ui/orb_power.h`）

| 接口 | KV 键名 | 取值范围 / 默认值 | 生效与边界说明 |
| --- | --- | --- | --- |
| `uint32_t orb_power_get_screen_off_s(void)`<br>`void orb_power_set_screen_off_s(uint32_t s)` | `pwr_off_s` (`int32`) | 可选 `30`、`60`、`300`、`0`（永不自动熄屏）；**默认 `60`** | 立即生效并写 KV；降亮度固定为熄屏前 `30 s`（`0` 永不熄屏或 `30 s` 档跳过降亮度阶段，避免 `30 - 30 = 0 s` 立刻变暗）；不影响扣放熄屏与挂画 4 h 防烧屏上限。 |
| `uint8_t orb_power_get_brightness(void)`<br>`void orb_power_set_brightness(uint8_t pct)` | `pwr_bright` (`int32`) | `20–100`；**默认 `80`** | 立即生效并写 KV；降亮度（`× 30%`，默认 `24%`）与挂画夜间降亮度（`× 35%`，默认 `28%`）均在用户亮度基础上按比例计算（下限 `5%`）。 |
| `uint8_t orb_power_get_applied_brightness(void)` | — | `0–100` | 只读查询当前实际下发给面板的有效亮度（供调试/模拟器查看）。 |

| 策略项 | 默认值 | 行为说明 |
| --- | --- | --- |
| 降亮度阈值 | `screen_off_s - 30 s`（默认 `30 s`） | 无触摸、无按键、无明显 IMU 动作（`Δa ≥ 0.22 g` 或 `|ω| ≥ 45 °/s`）时，亮度按用户亮度 `× 30%` 比例降低（默认 `80% → 24%`）；`screen_off_s == 0` 或 `≤ 30` 时不降亮度。 |
| 自动熄屏阈值 | `screen_off_s`（默认 `60 s`） | AMOLED 发送 `DISPOFF (0x28)` + `SLPIN (0x10)`、亮度清零、暂停 LVGL 定时器与绘制任务、关闭功放、QMI8658 切 21 Hz 低功耗运动中断（`INT1=GPIO21`）、Wi-Fi 切 `WIFI_PS_MAX_MODEM`、释放 `ESP_PM_NO_LIGHT_SLEEP` 锁进入 Tickless Light Sleep。 |
| 扣放 / 翻回 | 立即 | 检测到扣放（`az < -0.55 g`）立即熄屏（不受 `screen_off_s` 和常亮锁影响）；翻回正面（`az > 0.55 g`）立即唤醒。扣放期间轻微桌面震动若仍面朝下则忽略。 |
| 唤醒防误触 | 首触吞噬 | 轻点（CST9217 `INT=GPIO11`）、拿起（QMI8658 WoM `INT1=GPIO21`）或按 PWR 唤醒；**唤醒后的第一下触摸由顶层透明 `wake_shield` 全程拦截至抬手，只用于唤醒、绝不传给主页或应用**。 |
| 熄屏断 MOSS | 自动断开 | 任何途径进入熄屏前触发 `orb_power_register_sleep_cb` 回调，MOSS 若处于连接/对话中立即调用 `be->stop()` 断开 WSS，防止按分钟计费。 |
| 挂画防烧屏平移 | 每 `2.5 min` 平移 `1–4 px` | 8 点循环轨道（`±4 px` 内，步长 `2–4 px`），经 `4 s` Smoothstep 平滑滑移；利用 512×512 源图四周 `23 px` 余量（即使叠加 `±9 px` 视差仍 `≤ 13 px`），FX 开/关路径均生效且无裁边。 |
| 挂画夜间降亮度 | `22:00–07:00` → `× 35%` | 仅在 `orb_platform_wall_time()` 返回 `valid == true`（即固件 SNTP 校时完成后）生效，按用户亮度 `× 35%` 比例降低（默认 `80% → 28%`）。 |
| 挂画 4 h 兜底熄屏 | `4 h` (`14,400 s`) | 挂画常亮且持续 4 小时无任何交互时自动熄屏（不受用户 `screen_off_s` 设置影响），拿起或轻点唤醒。 |
| 静态 UI 元素微移 | 每 `2.5 min` `±2 px` | 主页标题、提示、页码点、电量胶囊及非挂画应用容器 `app_host` 在长时亮屏时同步半幅微移（安全留白 `18 px` 内零裁切）。 |
| 低电与充电指示 | `< 15%` / 充电中 | 主页顶部安全弧（`y=34`）展示克制胶囊：正常放电 `15–100%` 完全隐藏；`< 15%` 显示珊瑚红低电胶囊；充电中显示翠绿闪电与百分比。 |

### 1.2 应用常亮锁（`orb_power_hold`）接线汇总

| 应用 | 文件 | 锁标识 | 持有条件 | 释放时机 |
| --- | --- | --- | --- | --- |
| 电子挂画 | `ui/apps/orb_app_frame.c` | `ORB_POWER_HOLD_FRAME` | 进入挂画常亮（走防烧屏/夜间 35%/4 h 上限） | `frame_on_exit` |
| MOSS 对话 | `ui/apps/orb_app_moss.c` | `ORB_POWER_HOLD_MOSS` | `CONNECTING` / `LISTENING` / `THINKING` / `SPEAKING` | `IDLE` / `ERROR` / 熄屏回调 / `moss_on_exit` |
| 会议纪要 | `ui/apps/orb_app_meeting.c` | `ORB_POWER_HOLD_MEETING` | `RECORDING` / `RECONNECTING` / `GENERATING` | `IDLE` / `SUMMARY` / `ERROR` / `meeting_on_exit` |
| 电子沙漏 | `ui/apps/orb_app_hourglass.c` | `ORB_POWER_HOLD_HOURGLASS` | `HG_STATE_RUNNING`（计时中保持亮屏） | `PAUSED` / `DONE`（到期释放并刷新一次活动，30 s 后可降亮度）/ `IDLE` / `hourglass_on_exit` |
| 贪吃蛇 | `ui/apps/orb_app_snake.c` | `ORB_POWER_HOLD_SNAKE` | `SNAKE_STATE_PLAYING` | `READY` / `PAUSED` / `OVER` / `snake_on_exit` |

---

## 2. 深度睡眠与关机评估（PWR 长按 3 s）：结论与实现

### 2.1 GPIO3 能否作为 ESP32-S3 深度睡眠唤醒源？

- **SoC 硅片层面：可以。** ESP32-S3 的 RTC GPIO 覆盖 **GPIO0–GPIO21**，`GPIO3` 对应 **`RTC_GPIO3`**，原生支持通过 `esp_sleep_enable_ext0_wakeup(GPIO_NUM_3, 1)` 或 `esp_sleep_enable_ext1_wakeup_io(1ULL << 3, ESP_EXT1_WAKEUP_ANY_HIGH)`（配合 `rtc_gpio_pulldown_en(GPIO_NUM_3)` 防浮空误唤醒）从 Deep Sleep 唤醒。
- **板级硬件约束**：
  1. Waveshare 1.75C 上 PWR 键同时关联 AXP2101 的 `PWRON` 与 ESP32-S3 `GPIO3`（有效电平待实板核对）。AXP2101 默认硬件长按强关时间为 `6 s`（`REG 0x27`），因此软件 **长按 `3 s`** 会在硬件强断电前平稳触发。
  2. 进入睡眠/关机前必须等待 `GPIO3` 释放（代码带 2 s 超时），否则 `ext1 ANY_HIGH` 会在手指未松开时立即误唤醒。

### 2.2 AXP2101 软件关机 vs ESP32-S3 深度睡眠取舍

| 对比维度 | AXP2101 软件关机（`REG 0x10 bit 0 = 1`） | ESP32-S3 深度睡眠（`ext1 GPIO3`） |
| --- | --- | --- |
| **整机待机电流** | **~30–50 µA**（切断全部 DCDC/LDO，外设完全断电） | **~0.5–2.5 mA**（ESP32-S3 本身 ~10–30 µA，但 PSRAM / CO5300 / CST9217 / ES8311 / ES7210 / DCDC 静态损耗仍在 AXP2101 供电轨上） |
| **500 mAh 电池存放时长** | **> 1 年**（主要受电芯自放电限制） | **~7–35 天** |
| **唤醒方式** | 短按物理 PWR 键经 AXP2101 `PWRON` 上电开机 | 短按物理 PWR 键经 `GPIO3 (RTC_GPIO3)` `ext1` 唤醒 |
| **唤醒速度** | 冷启动（~1.5 s） | **同样为冷启动（~1.5 s）**，SRAM/PSRAM 均丢失 |
| **USB 插入行为** | 插 USB 充电时 AXP2101 维持自主充电管理 | 插 USB 时可正常进深睡并由 GPIO3 唤醒 |
| **不可逆风险** | 零（`REG 0x10` 为易失寄存器，不写 eFuse/OTP） | 零 |

### 2.3 最终结论与已实现方案

**结论：由于本产品长按 PWR 3 s 关机后无需定时自唤醒（仅需按 PWR 键唤醒），且两种方案唤醒均为冷启动，电池供电下「AXP2101 软件关机」在功耗上具有 10–50 倍绝对优势；但考虑到插 USB 调试/充电场景以及无实板前对 `PWRON` 硬件连线的防御性兼容，采用「主备双保险」实现（`firmware/components/orb_hal/orb_hal_power.c`）：**

1. **前置清理**：等待 PWR 释放（最长 2 s）→ CO5300 进入 `DISPOFF + SLPIN + DSTBON (0x4F)` → 强关功放 `GPIO46=0` → QMI8658 `DISABLE_ALL` → `esp_wifi_stop()`。
2. **主路径（电池供电且 AXP2101 在线）**：读取并置位 AXP2101 `REG 0x10 bit 0`（`POWER_OFF`），切断所有供电轨进入 **~30–50 µA** 真关机；按物理 PWR 键即开机。
3. **兜底路径（USB VBUS 接入、AXP2101 无响应，或 150 ms 后未断电）**：自动配置 `rtc_gpio_pulldown_en(GPIO3)` + `esp_sleep_enable_ext1_wakeup_io(1ULL << 3, ESP_EXT1_WAKEUP_ANY_HIGH)`，调用 `esp_deep_sleep_start()` 进入 ESP32-S3 深度睡眠。

---

## 3. 固件低功耗实现与资源开销

### 3.1 低功耗链路

- **`firmware/sdkconfig.defaults`**：开启 `CONFIG_PM_ENABLE=y`、`CONFIG_FREERTOS_USE_TICKLESS_IDLE=y`、`CONFIG_FREERTOS_IDLE_TIME_BEFORE_SLEEP=3`、`CONFIG_PM_POWER_DOWN_CPU_IN_LIGHT_SLEEP=y`。
- **动态调频（DFS）**：`orb_hal_power_configure_pm()` 配置 `80–240 MHz` + `light_sleep_enable = true`。亮屏期间持有 `ESP_PM_NO_LIGHT_SLEEP` 锁（保留 80–240 MHz 动态降频，确保 QSPI/I2C/I2S 时钟稳定）；熄屏后释放该锁，FreeRTOS Tickless Idle 自动进入轻度睡眠。
- **零额外任务栈**：熄屏/唤醒硬件序列由 `app_main()` 既有主循环通过二值信号量 `orb_hal_power_service_sleep_wait()` 驱动，不新建后台任务、零额外片内任务栈开销，同时彻底规避 LVGL 任务内调用 `esp_lv_adapter_pause()` 与 QSPI 刷屏的竞态。
- **熄屏硬件动作**：
  - 显示：`esp_lv_adapter_pause()` 停 LVGL 刷新和内部 tick 定时器 → CO5300 亮度归 0 + `DISPOFF (0x28)` + `SLPIN (0x10)`（省去 `DSTBON`，唤醒仅 ~120 ms，无需 1.2 s 完整复位）。
  - 音频：`orb_hal_audio_force_pa_off()` 清空播放缓冲并立刻拉低 `GPIO46`。
  - IMU：`orb_hal_imu_set_low_power_wom(true)` 关闭陀螺仪、加速度计降为 `21 Hz` 低功耗模式，写入 `CAL1_L = 120 mg`、`CAL1_H = 0x02`、发 `CTRL9 = 0x08` 锁存 WoM 并开启 `CTRL1 INT1_EN`（`GPIO21` 唤醒）。
  - Wi-Fi：亮屏 `WIFI_PS_MIN_MODEM`，熄屏 `WIFI_PS_MAX_MODEM`。
  - 唤醒源：`GPIO11`（CST9217 Touch INT 低电平）、`GPIO21`（QMI8658 WoM 高电平）、`GPIO3`（PWR 高电平）。

### 3.2 `idf.py size` 体积与 DIRAM 对比（基线 `19d5640` vs 本任务）

| 指标 | 基线（`p2pre`） | 本任务（含 `PM_ENABLE` + `TICKLESS_IDLE`） | 变化量 |
| --- | ---: | ---: | ---: |
| **DIRAM 已用** | `145,127 B` (`42.46%`) | `149,623 B` (`43.78%`) | `+4,496 B` (`+4.39 KB`) |
| **DIRAM 剩余** | `196,633 B` (`57.54%`) | `192,137 B` (`56.22%`) | `-4,496 B`（仍远低于 75% 红线） |
| **Flash Code (`.text`)** | `1,811,408 B` | `1,833,940 B` | `+22,532 B` |
| **`orb_badge.bin` 体积** | `0x23a010` (`2,334,736 B`, 36% free) | `0x241960` (`2,365,792 B`, 36% free) | `+31,056 B` (`+30.3 KB`) |

---

## 4. 分状态电流估算与电池续航表

### 4.1 器件电流估算依据（3.7 V 标称锂电池，AXP2101 DCDC 效率按 ~88% 折算电池端电流）

| 子系统 | 典型工况 | 估算电流（电池端） | 依据 |
| --- | --- | ---: | --- |
| **ESP32-S3R8 + 8 MB Octal PSRAM** | 240 MHz 全速 + QSPI/动效渲染 | `75–95 mA` | ESP32-S3 数据手册（双核 240 MHz + Octal PSRAM 80 MHz 读写） |
| | 80–160 MHz DFS（主页/轻交互） | `38–55 mA` | ESP32-S3 DFS 80 MHz 典型值 + PSRAM 空闲 |
| | Tickless Light Sleep（CPU 断电） | `0.25–0.8 mA` | ESP32-S3 Light Sleep（`~240 µA`）+ PSRAM 自刷新/板级静态 |
| **Wi-Fi STA** | `WIFI_PS_MIN_MODEM`（连接待机） | `18–25 mA` | ESP32-S3 Modem Sleep DTIM=1–3 均值 |
| | `WIFI_PS_MAX_MODEM`（熄屏浅睡） | `1.5–4.5 mA` | 仅周期醒来监听 AP Beacon（DTIM=3 约 300 ms 醒一次） |
| | 实时 WSS 语音流 + TLS | `+45–65 mA` | 持续 16 kHz 上下行小包 TX/RX 占空比 |
| **CO5300 1.75" 466² AMOLED** | 纯黑底 UI（APL ~15%，100% 亮度） | `18–28 mA` | 1.75" 圆屏 OLED 全白 ~130–160 mA，纯黑像素不发光 |
| | 电子挂画白天（APL ~50%，100% 亮度） | `55–75 mA` | 全屏彩色画作中位发光面积 |
| | 电子挂画夜间（APL ~50%，35% 亮度） | `22–32 mA` | CO5300 DCS `0x51` 35% 亮度缩放 + 驱动静态电流 ~6 mA |
| | 降亮度待机（APL ~15%，30% 亮度） | `8–12 mA` | 30% 亮度 + 驱动静态电流 |
| | 熄屏（`DISPOFF` + `SLPIN`） | `< 0.15 mA` | AMOLED 升压关闭（若仅刷黑像素不进 `SLPIN` 仍耗 ~10–15 mA） |
| **CST9217 触控** | 活跃扫描 / 熄屏等待触摸中断 | `4 mA` / `1.0 mA` | 典型电容触控 Active vs Monitor 模式 |
| **QMI8658 6 轴 IMU** | 125 Hz 6 轴 / 21 Hz 低功耗 WoM | `0.95 mA` / `0.04 mA` | QMI8658 数据手册（关陀螺仪省 ~0.75 mA） |
| **ES8311 + ES7210 + PA (GPIO46)** | PA 关待机 / 语音通话播放 | `3 mA` / `50–80 mA` | 待机仅 Codec 偏置；中音量功放均值 ~50–80 mA（峰值 250 mA+） |
| **AXP2101 关机态** | `REG 0x10 bit 0 = 1` | `0.03–0.05 mA` | AXP2101 数据手册关机静态电流 |

### 4.2 整机分状态电流汇总

| 整机状态 | 估算区间（电池端） | 典型均值 | 关键功耗来源 |
| --- | ---: | ---: | --- |
| **S1. MOSS 实时通话 / 会议录音**（100% 亮度） | `210–260 mA` | **`235 mA`** | ESP32-S3+AFE + Wi-Fi 音频流 + 功放/双麦 + 亮屏 |
| **S2. 电子挂画白天常亮**（100% 亮度 + 30 fps 动效） | `140–175 mA` | **`155 mA`** | 满屏 AMOLED (~65 mA) + CPU/PSRAM 30 fps + Wi-Fi MIN_MODEM |
| **S3. 电子挂画夜间常亮**（35% 亮度 + 30 fps 动效） | `95–125 mA` | **`110 mA`** | 35% AMOLED (~27 mA) + CPU/PSRAM + Wi-Fi MIN_MODEM |
| **S4. 亮屏常规交互**（主页/沙漏/贪吃蛇，100% 亮度） | `85–115 mA` | **`100 mA`** | 纯黑底 AMOLED (~23 mA) + DFS 80–240 MHz + Wi-Fi MIN_MODEM |
| **S5. 30 s 降亮度待机**（30% 亮度） | `55–75 mA` | **`65 mA`** | 30% AMOLED (~10 mA) + DFS 80 MHz + Wi-Fi MIN_MODEM |
| **S6. 熄屏浅睡（Wi-Fi 保持连接）** | `4–9 mA` | **`6 mA`** | Tickless Light Sleep + Wi-Fi MAX_MODEM + Touch Monitor + WoM |
| **S7. 熄屏浅睡（离线 / 无 Wi-Fi）** | `1.5–3.5 mA` | **`2.5 mA`** | Tickless Light Sleep + Touch Monitor + Codec 静态 |
| **S8. 长按 PWR 3 s 关机（AXP2101 关机）** | `0.03–0.05 mA` | **`0.04 mA`** | 仅 PMIC 静态泄漏（极低） |
| **S9. 深度睡眠兜底（ESP Deep Sleep `ext1`）** | `0.5–2.5 mA` | **`1.5 mA`** | 仅在无 AXP2101 或 USB 路径启用 |

### 4.3 常见电池容量续航估算表

> 按 3.7 V 锂电池 **90% 有效可用容量**（3.35 V 截止）折算，即 `可用 mAh = 标称 mAh × 0.90`。

| 场景 / 典型均值电流 | **300 mAh**（可用 270） | **500 mAh**（可用 450） | **800 mAh**（可用 720） | **1200 mAh**（可用 1080） |
| --- | ---: | ---: | ---: | ---: |
| **持续 MOSS 语音通话**（235 mA） | `1.1 h` | `1.9 h` | `3.1 h` | `4.6 h` |
| **持续电子挂画 · 白天 100%**（155 mA） | `1.7 h` | `2.9 h` | `4.6 h` | `7.0 h` |
| **持续电子挂画 · 夜间 35%**（110 mA） | `2.5 h` | `4.1 h` | `6.5 h` | `9.8 h` |
| **持续亮屏常规交互**（100 mA） | `2.7 h` | `4.5 h` | `7.2 h` | `10.8 h` |
| **纯熄屏浅睡 · Wi-Fi 保活**（6 mA） | `45 h` (~1.9 天) | `75 h` (~3.1 天) | `120 h` (~5.0 天) | `180 h` (~7.5 天) |
| **纯熄屏浅睡 · 离线**（2.5 mA） | `108 h` (~4.5 天) | `180 h` (~7.5 天) | `288 h` (~12 天) | `432 h` (~18 天) |
| **日用混合场景 A（桌面随身徽章）**\* | `~0.9 天` | `~1.5 天` | `~2.4 天` | `~3.6 天` |
| **日用混合场景 B（桌搭挂画 2 h/天）**\*\* | `~0.5 天` | `~0.8 天` | `~1.3 天` | `~2.0 天` |
| **PWR 3 s 关机存放（AXP2101, 40 µA）** | `> 9 个月` | `> 1 年` | `> 1 年` | `> 1 年` |

- \* **日用混合场景 A（随身徽章）**：每天 15 min MOSS 通话（58.8 mAh）+ 30 min 常规亮屏（50 mAh）+ 20 min 挂画（51.7 mAh）+ 22.9 h 熄屏 Wi-Fi 浅睡（137.5 mAh）≈ **`298 mAh / 天`**。
- \*\* **日用混合场景 B（桌搭挂画）**：每天 10 min MOSS（39.2 mAh）+ 20 min 常规（33.3 mAh）+ 2 h 白天挂画（310 mAh）+ 21.5 h 熄屏浅睡（129 mAh）≈ **`512 mAh / 天`**（若长期做桌面挂画，建议接 USB-C 供电）。

---

## 5. 模拟器验证与快捷键

模拟器支持完整的亮度缩放、纯黑熄屏、首触吞噬、加速时钟、模拟电量与 SNTP 夜间时钟：

- **交互快捷键**（`./sim/build/orb_sim`）：
  - `T`：切换 `10x` 时间加速（3 s 降亮度、6 s 熄屏、15 s 挂画像素平移）
  - `L`：循环切换模拟电量（`86% 正常` → `12% 低电` → `68% 充电中`）
  - `K`：切换模拟 SNTP 时间（`23:00` 夜间 35% ↔ `14:00` 日间 100%）
  - `U`：模拟拿起（轻柔 IMU 动作唤醒）
  - `F`：扣放熄屏 ↔ 翻回唤醒
- **无界面脚本命令**（示例：`sim/scripts/p2_power_capture.txt`）：
  - `fast_forward <ms>` / `ff <ms>`：快速推进虚拟时钟并步进电源状态机
  - `power_battery <pct> <charging 0|1> [usb 0|1]`：注入电量/充电状态
  - `power_time <hour> <min> [valid 0|1]`：注入 SNTP 本地时间
  - `power_set_bright <pct>` / `power_set_off_s <s>`：调整用户亮度与自动熄屏秒数并写 KV
  - `power_pickup` / `power_pwr_hold` / `power_status`

运行命令：

```sh
./sim/build/orb_sim --script sim/scripts/p2_power_capture.txt --out docs/screenshots/p2pre/power
```

---

## 6. 实板电流测试点与硬件确认 TODO

到货后请使用 Power Profiler Kit II（PPK2）或高精度电流表串接 **电池座正极（VBAT，拔掉 USB-C）** 逐项测量并更新第 4 节实测值：

1. **测量点 1 — 亮屏基线（主页 100% / 30% 亮度）**：核对 DFS 80–240 MHz 是否生效（串口查看 `esp_pm_dump_locks`），记录 100% 与 30% 亮度均值电流。
2. **测量点 2 — 电子挂画 100% vs 夜间 35%**：确认 CO5300 DCS `0x51` 35% 亮度下整机电流降幅是否符合 ~40–50 mA 预期，观察 2.5 分钟 4 s 平滑平移是否肉眼无跳动。
3. **测量点 3 — 熄屏浅睡（Wi-Fi 连网 vs 断网）**：
   - 验证 CO5300 `DISPOFF (0x28)` + `SLPIN (0x10)` 组合是否将屏耗降至 `< 0.2 mA` 且 `SLPOUT (0x11)` 120 ms 唤醒无花屏；
   - 验证 Tickless Light Sleep 是否正常进入（`esp_pm_dump_locks` 无遗留锁，I2S/ES8311/ES7210 空闲时不拉高静态电流；若 ES8311/ES7210 空闲耗电 > 3 mA，需在熄屏时增加 Codec standby 寄存器写入）；
   - 验证 `GPIO46`（PA）在熄屏瞬间电压为 `0 V`。
4. **测量点 4 — 唤醒源与防误触实测**：
   - 验证 QMI8658 WoM（`CAL1_L=120 mg`, `CTRL9=0x08`, `CTRL1 INT1_EN`）在 `GPIO21` 上是否准确输出高电平脉冲，以及桌面轻敲不误唤醒、拿起必唤醒；
   - 验证 CST9217 `GPIO11` 低电平唤醒后，第一下触摸确实被 `wake_shield` 吞噬、不误触进入应用；
   - 验证扣放熄屏后桌面微震不误唤醒，翻回正面立即亮屏，且 MOSS 在扣放/超时熄屏时立刻断开 WSS。
5. **测量点 5 — PWR 长按 3 s 关机与唤醒**：
   - 确认 `GPIO3` 实际有效电平（高/低）及与 AXP2101 `PWRON` 的硬件关系，以及 AXP2101 硬件强关时长（`REG 0x27`）；
   - 电池模式下测量长按 PWR 3 s 后 AXP2101 关机静态电流（目标 `< 100 µA`）及短按 PWR 能否正常开机；
   - USB 接入模式下验证 `ext1 GPIO3` Deep Sleep 兜底路径的电流与唤醒恢复。
6. **测量点 6 — AXP2101 电量计与充电状态**：
   - 核对 `REG 0xA4`（电量百分比）、`REG 0x00 bit 5`（VBUS）和 `REG 0x01 bits [6:5]`（充电状态）是否与真实电池电压及充电灯一致，确认 `< 15%` 低电胶囊和充电胶囊准确切换。
