<div align="center">

# moss-orb-badge

**把全双工 AI 语音伙伴、手绘纯像素流动挂画、360° 穿墙黑白像素贪吃蛇与重力物理沙漏，装进一块 1.75 寸圆形 AMOLED 吧唧。**

<sub>Open-source ESP32-S3 firmware &amp; macOS LVGL 9.5 simulator for Waveshare ESP32-S3-Touch-AMOLED-1.75C — zero custom backend required.</sub>

<p>
  <a href="https://github.com/SCIYYDy/moss-orb-badge/actions/workflows/ci.yml"><img src="https://github.com/SCIYYDy/moss-orb-badge/actions/workflows/ci.yml/badge.svg" alt="CI" /></a>
  <img src="https://img.shields.io/badge/MCU-ESP32--S3R8-red" alt="ESP32-S3R8" />
  <img src="https://img.shields.io/badge/ESP--IDF-v5.5.5-blue" alt="ESP-IDF v5.5.5" />
  <img src="https://img.shields.io/badge/LVGL-v9.5.0-brightgreen" alt="LVGL v9.5.0" />
  <a href="LICENSE"><img src="https://img.shields.io/badge/License-MIT-lightgrey" alt="MIT License" /></a>
</p>

</div>

<table align="center">
  <tr>
    <td align="center" width="50%">
      <img src="docs/readme/moss_emotions.gif" width="260" alt="MOSS 全双工语音伙伴真实模拟器动图" /><br />
      <strong>MOSS 全双工语音伙伴</strong><br />
      <sub>实时滚动字幕 · 声纹律动 · 语义灵动表情切换</sub>
    </td>
    <td align="center" width="50%">
      <img src="docs/readme/frame_motion.gif" width="260" alt="电子挂画手绘纯像素飘带流动真实模拟器动图" /><br />
      <strong>电子挂画 · 纯像素飘带流动</strong><br />
      <sub>手指划出流向 · 云海湖面像素沿轨迹丝滑流动</sub>
    </td>
  </tr>
  <tr>
    <td align="center" width="50%">
      <img src="docs/readme/snake_nokia.gif" width="260" alt="圆形 360 度穿墙诺基亚黑白像素贪吃蛇真实模拟器动图" /><br />
      <strong>360° 穿墙黑白像素贪吃蛇</strong><br />
      <sub>诺基亚复古像素 · 360° 连续游走 · 圆形对径穿墙吃豆</sub>
    </td>
    <td align="center" width="50%">
      <img src="docs/readme/hourglass_flow.gif" width="260" alt="重力感应物理沙漏真实模拟器动图" /><br />
      <strong>重力感应物理沙漏</strong><br />
      <sub>边缘表冠旋钮调时 · 倾斜机身金沙随重力实时偏转</sub>
    </td>
  </tr>
</table>

<p align="center">
  <sub>以上 4 组动图均由本仓库 <code>./sim/build/orb_sim --fake</code> 桌面模拟器实时渲染录制，与 ESP32-S3 真机共享 100% 同一套 <code>ui/</code> LVGL 9.5 代码。</sub>
</p>

---

## 极速体验（Quick Start）

### 1 分钟跑起本机桌面模拟器（无需开发板）

> 需要 macOS + Homebrew 依赖：`brew install cmake ninja pkg-config sdl2 libpng libwebsockets cjson jpeg-turbo`

```sh
git clone https://github.com/SCIYYDy/moss-orb-badge.git
cd moss-orb-badge
cmake -G Ninja -B sim/build sim && cmake --build sim/build -j
./sim/build/orb_sim --fake        # 离线假后端，开箱体验全部 6 个应用
```

> **模拟器键鼠映射**：鼠标点击/拖拽模拟触控 · `W/A/S/D` 或方向键模拟机身倾斜 · `Space` 摇晃 · `F` 翻转 · `H` 电源键回主页。  
> 若需连接真实云端语音与转写服务，可在本地环境变量或用户配置目录提供 `MOSS_API_KEY` 后运行 `./sim/build/orb_sim`。

### 真机编译与烧录（Waveshare ESP32-S3-Touch-AMOLED-1.75C）

> 需要 ESP-IDF `v5.5.5`（目标芯片 `esp32s3` 已写入 `firmware/sdkconfig.defaults`）

```sh
source ~/esp/esp-idf/export.sh
cd firmware
idf.py build
idf.py flash monitor              # 字库自动打包为 assets.bin 并随主固件烧录
```

<p align="center">
  <img src="docs/readme/hero_banner.png" alt="moss-orb-badge 桌面启动器与 6 大应用界面总览" width="100%" />
</p>

---

## 硬件规格与实板亮点

面向官方圆形金属吧唧开发板 [waveshareteam/ESP32-S3-Touch-AMOLED-1.75C](https://github.com/waveshareteam/ESP32-S3-Touch-AMOLED-1.75C) 深度调优，板端直连云端接口，**无需自建后端**：

| 维度 | 规格 / 实板表现 |
| :--- | :--- |
| **主控与存储** | ESP32-S3R8（240 MHz 双核，8 MB Octal PSRAM）+ 16 MB QIO Flash（双 OTA 分区 + 独立 `assets` / `media` 分区） |
| **圆屏与触控** | 1.75 英寸圆形 AMOLED，466×466 分辨率（CO5300 QSPI），CST9217 电容触控，纯黑底色防烧屏 |
| **全双工音频链路** | ES8311 功放 + ES7210 双麦与硬件回采通道；22 频带 Wiener RES v3 + 纯信息 DTD，支持 `-44 dBFS` 轻声随时打断 |
| **情绪与交互引擎** | 内置 408 条语义与共情上下文表情规则（8 种情绪实时平滑插值），配合 QMI8658 六轴 IMU 与 AXP2101 电源管理 |
| **局部脏瓦片渲染** | 电子挂画纯像素双相位飘带流动实板 `~29.8 fps`；圆形 360° 诺基亚黑白像素贪吃蛇锁帧 `30 fps`；语音生图流式转码零 PSRAM OOM |

---

## 详细功能特性与技术架构

> 想深入了解每个应用的交互细节、系统架构、目录组织或二次开发命令，可按需展开下方内容。

<details>
<summary><strong>6 大应用与桌面启动器详细特性（点击展开）</strong></summary>

<br />

<p align="center">
  <img src="docs/readme/home_swipe.gif" width="220" alt="6 应用圆形桌面跟手滑动切换（模拟器）" /><br />
  <sub>圆形桌面启动器：跟手滑动循环切换 6 个应用，右滑返回，电源键一键回主页</sub>
</p>

| 预览 | 应用 | 核心特性 | 交互方式 |
| :---: | :--- | :--- | :--- |
| <a href="docs/readme/app_moss.png"><img src="docs/readme/app_moss.png" width="84" alt="MOSS Live 情绪伙伴" /></a> | **MOSS 语音伙伴** | 直连 MOSS Live 全双工实时语音模型，支持随时打断；22 频带 RES + 硬件回采消回声；408 条语义规则与工具调用共同驱动 8 种灵动表情；单行平滑滚动字幕与声纹律动环 | 轻点脸部对话/打断；摇一摇变晕；倾斜视线随动；扣放桌面静音入睡 |
| <a href="docs/readme/app_frame.png"><img src="docs/readme/app_frame.png" width="84" alt="电子挂画" /></a> | **电子挂画 / 吧唧** | 全屏纯画面展示；支持**手绘纯像素双相位飘带流动**（直接在画作上划出云/水/衣袂流向，局部脏瓦片低开销流畅驱动）；支持**语音 AI 生图**（流式零 OOM 转码）与**同 Wi-Fi 扫码传图/GIF/视频** | 轻点唤出 3 键圆形 HUD（语音生图 / 描绘飘带 / 扫码传图）；长按画面直接语音生图 |
| <a href="docs/readme/app_hourglass.png"><img src="docs/readme/app_hourglass.png" width="84" alt="电子沙漏" /></a> | **电子沙漏** | 实时粒子重力物理模拟，金沙流束与底部沙堆随机身倾斜实时偏转堆积，配琥珀色圆环进度与计时完成脉动 | 手指沿屏幕边缘画圈（类表冠交互）设定时长；轻点暂停/继续，翻转重开 |
| <a href="docs/readme/app_snake.png"><img src="docs/readme/app_snake.png" width="84" alt="贪吃蛇" /></a> | **360° 像素贪吃蛇** | 纯黑 AMOLED 圆形像素框与诺基亚黑白像素美学；360° 开放连续轨迹游走 + 圆形对径穿墙传送门；30 fps 局部脏矩形刷新 | 倾斜机身或手指滑动 360° 连续转向，穿墙吃豆冲击最高分 |
| <a href="docs/readme/app_meeting_recording.png"><img src="docs/readme/app_meeting_recording.png" width="84" alt="会议纪要" /></a> | **会议纪要** | 基于 `moss-transcribe-diarize-flash` 实时流式语音转写并区分说话人（S1/S2），圆屏滚屏字幕；结束后由 `Nex-N2.6` 自动生成结构化纪要（[纪要页预览](docs/readme/app_meeting_summary.png)） | 轻点开始录音，长按结束生成纪要，同 Wi-Fi 扫码在线查看或下载 Markdown |
| <a href="docs/readme/app_settings.png"><img src="docs/readme/app_settings.png" width="84" alt="设置" /></a> | **设备设置** | 集中管理 BLE Wi-Fi 配网、扫码配置/擦除 API Key、亮屏时间、屏幕亮度、扬声器音量、提示音开关、六轴陀螺仪零偏校准、在线/网页 OTA 升级与恢复出厂 | 列表点按进入子页，关键擦除与重置需长按确认防误触 |

**全局设计语言**：纯黑 AMOLED 底色，每款应用独立主光色，大号细体圆屏安全区排版；因硬件无振动马达，采用短促合成“哒”音 + 屏幕微动效替代触感反馈。

</details>

<details>
<summary><strong>系统架构图（板端直连云端 · 零自建后端）</strong></summary>

<br />

界面层 `ui/` 由 ESP32-S3 固件与 macOS SDL2 模拟器完全共享；API Key 仅在配网/设置阶段写入板端 NVS，永不硬编码进固件或仓库。

```mermaid
flowchart LR
    subgraph Device["ESP32-S3 固件 / macOS SDL2 模拟器"]
        UI["ui/ (LVGL 9.5 共享界面 & 6 大应用)"]
        HAL["HAL / BSP (waveshare/esp32_s3_touch_amoled_1_75c) & ESP-IDF v5.5.5"]
        NVS["NVS (运行时写入 Wi-Fi & API Key)"]
        UI <--> HAL
        HAL <--> NVS
    end

    subgraph Cloud["云端直连服务 (无自建后端)"]
        MOSS["MOSS Live (全双工语音 + 情绪工具)"]
        ASR["moss-transcribe-diarize-flash (实时转写/说话人分离)"]
        SUM["Nex-N2.6 (会议纪要总结)"]
        IMG["云端图像生成 (语音生图流式转码)"]
    end

    Phone["手机浏览器 (BLE 配网 / 同 Wi-Fi 扫码传图、看纪要与网页 OTA)"]

    Phone -.->|"BLE 配网"| NVS
    Phone <-->|"同 Wi-Fi / 热点 HTTP"| HAL
    HAL <-->|"直连"| MOSS
    HAL <-->|"直连"| ASR
    HAL <-->|"直连"| SUM
    HAL <-->|"直连"| IMG
```

</details>

<details>
<summary><strong>目录结构与技术文档索引</strong></summary>

<br />

```text
moss-orb-badge/
├── ui/          # 平台无关 LVGL 9.5 C 界面层（6 应用、启动器、主题、像素引擎与字库加载器）
├── firmware/    # ESP-IDF v5.5.5 固件工程（esp32s3、音频 DSP/RES、云端服务、BLE/OTA/HTTP）
├── sim/         # macOS SDL2 桌面模拟器、20 套离线 C 单元测试与无头截图回归脚本
├── assets/      # 预构建 4bpp RLE 中英文字库与合成提示音 WAV
├── tools/       # 字库打包、Xtensa 栈帧静态审计、README 动图录制与接口探测脚本
└── docs/        # 架构、音频链路、内存预算、功耗、OTA 与 CI 设计文档
```

**核心技术文档**：
- [`docs/architecture.md`](docs/architecture.md) — 分层架构、目录约定与编译运行指南
- [`docs/audio.md`](docs/audio.md) — 双麦回采、硬件 AEC、22 频带 Wiener RES 与全双工打断链路
- [`docs/design-system.md`](docs/design-system.md) — 466×466 圆屏安全区、色彩体系与交互规范
- [`docs/memory-budget.md`](docs/memory-budget.md) — 内部 DIRAM / PSRAM 预算与零 OOM 设计
- [`docs/ota-and-setup.md`](docs/ota-and-setup.md) — BLE 配网、扫码设密、在线/网页 OTA 与恢复出厂
- [`docs/power.md`](docs/power.md) — 亮屏策略、防烧屏与低功耗状态机
- [`docs/media-format.md`](docs/media-format.md) — 电子挂画 `.orbm` / `.orbr` 紧凑二进制格式规范
- [`docs/ci.md`](docs/ci.md) — CI 固件构建、栈审计、单测与无头截图门禁说明

</details>

<details>
<summary><strong>开发者测试、栈审计与 README 动图复现命令</strong></summary>

<br />

```sh
# 1. 运行全部离线 C 单元测试（含全双工 DSP/RES、飘带引擎、贪吃蛇引擎、OTA、功耗等）
ctest --test-dir sim/build --output-on-failure --no-tests=error -V

# 2. 从真实模拟器重新录制全部 README 截图与 GIF 动图（需安装 ffmpeg）
python3 tools/readme/generate_readme_assets.py

# 3. Xtensa ELF 栈帧安全审计（需先完成 idf.py build）
python3 -m unittest discover -s tools/stack -p "test_*.py" -v
python3 tools/stack/check_stack_frames.py \
  --elf firmware/build/orb_badge.elf \
  --objdump "$(command -v xtensa-esp32s3-elf-objdump)" \
  --sdkconfig firmware/sdkconfig
```

</details>

---

## 许可证

本项目基于 [MIT](LICENSE) 许可证开源。字体等第三方资源沿用各自许可证（如 SIL OFL 1.1），随资源文件一并保留。
