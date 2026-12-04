# moss-orb-badge

[![CI](https://github.com/SCIYYDy/moss-orb-badge/actions/workflows/ci.yml/badge.svg)](https://github.com/SCIYYDy/moss-orb-badge/actions/workflows/ci.yml)
![ESP-IDF v5.5.5](https://img.shields.io/badge/ESP--IDF-v5.5.5-blue)
![LVGL 9](https://img.shields.io/badge/LVGL-9-brightgreen)
![Status WIP](https://img.shields.io/badge/Status-WIP-orange)

基于 Waveshare ESP32-S3-Touch-AMOLED-1.75C 的圆形吧唧造型交互终端固件，集全双工语音伙伴、电子吧唧、物理沙漏、体感小游戏、会议纪要与设备设置于一体。

> **moss-orb-badge** is an open-source firmware and macOS simulator project for the circular Waveshare ESP32-S3-Touch-AMOLED-1.75C badge. Built on ESP-IDF v5.5.5 and LVGL 9, it connects directly to cloud AI services without a custom backend—featuring an emotional voice companion, wireless photo/GIF/video badge display, physics-based hourglass, motion-controlled mini-game, live meeting transcription, and on-device settings / OTA.

<p align="center">
  <img src="docs/readme/hero_banner.png" alt="moss-orb-badge 主页与 6 个应用总览（macOS 模拟器截图）" width="100%" />
</p>

<p align="center">
  <sub>注：以下界面截图与动图均由 macOS 桌面模拟器（<code>orb_sim --fake</code>）渲染生成。</sub>
</p>

<table align="center">
  <tr>
    <td align="center"><img src="docs/readme/home_swipe.gif" width="210" alt="主页滑动切换（模拟器）" /><br /><sub>主页滑动切换</sub></td>
    <td align="center"><img src="docs/readme/moss_emotions.gif" width="210" alt="MOSS 情绪切换（模拟器）" /><br /><sub>MOSS 情绪切换</sub></td>
    <td align="center"><img src="docs/readme/frame_motion.gif" width="210" alt="电子挂画动效（模拟器）" /><br /><sub>电子挂画动效</sub></td>
  </tr>
</table>

---

## 功能与交互

| 预览 | 应用 | 核心功能 | 交互方式 |
| :---: | :--- | :--- | :--- |
| <a href="docs/readme/app_moss.png"><img src="docs/readme/app_moss.png" width="88" alt="MOSS Live 情绪伙伴" /></a> | **MOSS Live 情绪伙伴** | 接入 MOSS Live 全双工语音模型，实时对话、问答与随时打断；屏幕显示简笔画脸，支持 8 种由模型函数工具实时驱动的情绪（独立配色与动画） | 轻点脸部开始说话或打断；摇一摇会晕，倾斜时眼睛随动，扣过来静音睡觉 |
| <a href="docs/readme/app_frame.png"><img src="docs/readme/app_frame.png" width="88" alt="电子挂画 / 电子吧唧" /></a> | **电子挂画 / 电子吧唧** | 手机与板子同一 Wi-Fi（或连手机热点）下扫码打开网页，从相册选图片、GIF 或视频上传；手机浏览器负责裁剪与转码，支持「自适应 / 最高画质」两档及可选圆形取景框与花纹边框；板端仅保存 1 个文件，蓝牙仅用于配网 | 扫码上传替换展示内容 |
| <a href="docs/readme/app_hourglass.png"><img src="docs/readme/app_hourglass.png" width="88" alt="电子沙漏" /></a> | **电子沙漏** | 沙粒实时物理模拟，随机身倾斜按重力流动 | 翻转开始计时；手指沿屏幕边缘画圈设定时长（类表冠交互） |
| <a href="docs/readme/app_snake.png"><img src="docs/readme/app_snake.png" width="88" alt="体感小游戏" /></a> | **体感小游戏** | 首发体感贪吃蛇，在圆形场地中运行 | 倾斜机身控制转向 |
| <a href="docs/readme/app_meeting_recording.png"><img src="docs/readme/app_meeting_recording.png" width="88" alt="会议纪要" /></a> | **会议纪要** | 基于 `moss-transcribe-diarize-flash` 实时转写并区分说话人，屏幕滚动显示字幕；结束后由 `Nex-N2.6` 生成纪要（[纪要完成页预览](docs/readme/app_meeting_summary.png)） | 同 Wi-Fi 下扫码在线查看或下载 Markdown |
| <a href="docs/readme/app_settings.png"><img src="docs/readme/app_settings.png" width="88" alt="设置" /></a> | **设置** | 集中管理 BLE 重新配网、扫码配置/擦除 API Key、亮屏时间与亮度调节、提示音开关、在线/网页 OTA 升级及恢复出厂 | 列表点按进入子页，长按确认擦除或重置 |

### 设计语言与全局规则

- **视觉风格**：纯黑底色，每个应用拥有一个主光色，大号细字，界面布局顺应圆形屏幕。
- **全局交互**：右滑返回，电源键回主页。
- **反馈机制**：机身无振动马达，需要触感反馈时以很短的“哒”声配合屏幕微动效代替。

---

## 硬件规格

官方资料见 [waveshareteam/ESP32-S3-Touch-AMOLED-1.75C](https://github.com/waveshareteam/ESP32-S3-Touch-AMOLED-1.75C)（圆形吧唧造型，带 CNC 铝壳，可装锂电池）。

| 模块 | 规格说明 |
| :--- | :--- |
| **主控与存储** | ESP32-S3R8，8MB PSRAM；Flash 官方资料写有 16MB 与 32MB 两种，待实板确认 |
| **屏幕** | 1.75 英寸圆形 AMOLED，466×466 分辨率，CO5300 驱动（QSPI） |
| **触控** | CST9217 电容触控 |
| **音频** | ES8311 + 板载喇叭；ES7210 双麦克风，另有一路回采用于回声消除 |
| **传感器与电源** | QMI8658 六轴 IMU、AXP2101 电源管理 |
| **未配备外设** | 无 microSD 卡槽、无独立 RTC、无振动马达 |

---

## 系统架构

板子直连云端接口，**无需自建后端**；API Key 在配网时写入板端 NVS，不写进固件。界面层 `ui/` 由 ESP32-S3 固件与 macOS SDL 模拟器共用。

```mermaid
flowchart LR
    subgraph Device["ESP32-S3 固件 / macOS SDL 模拟器"]
        UI["ui/ (LVGL 9 共享界面)"]
        BSP["BSP (waveshare/esp32_s3_touch_amoled_1_75c) & ESP-IDF v5.5.5"]
        NVS["NVS (配网时写入 API Key)"]
        UI <--> BSP
        BSP <--> NVS
    end

    subgraph Cloud["云端直连服务 (无自建后端)"]
        MOSS["MOSS Live (全双工语音 + 情绪工具)"]
        ASR["moss-transcribe-diarize-flash (实时转写)"]
        SUM["Nex-N2.6 (会议纪要生成)"]
    end

    Phone["手机浏览器 (BLE 配网 / 同 Wi-Fi 扫码传图与看纪要)"]

    Phone -.->|"BLE 配网"| NVS
    Phone <-->|"同 Wi-Fi / 热点 HTTP"| BSP
    BSP <-->|"直连"| MOSS
    BSP <-->|"直连"| ASR
    BSP <-->|"直连"| SUM
```

---

## 目录说明

> [!NOTE]
> 目前项目处于早期开发阶段，以下部分目录尚未合入主干。

- `firmware/`：ESP-IDF v5.5.5 固件工程（目标芯片 `esp32s3`，基于官方 BSP `waveshare/esp32_s3_touch_amoled_1_75c`）
- `ui/`：与平台无关的 LVGL 9 界面代码，固件与 macOS 模拟器共用
- `sim/`：macOS SDL 模拟器
- `assets/`：合成提示音等共享素材
- `tools/`：字体与音效生成、接口验证脚本
- `docs/`：设计与联调记录

---

## 快速开始

完整说明见 [`docs/architecture.md`](docs/architecture.md) 第 6 节。

1. **克隆仓库**

   ```sh
   git clone https://github.com/SCIYYDy/moss-orb-badge.git
   cd moss-orb-badge
   ```

2. **构建固件**（ESP-IDF v5.5.5，目标 `esp32s3` 已写在 `sdkconfig.defaults`）

   ```sh
   source ~/esp/esp-idf/export.sh
   cd firmware && idf.py build
   ```

   字库会单独打包成 `assets.bin`，`idf.py flash` 时自动烧到 assets 分区。

3. **macOS 模拟器**（需要 `brew install cmake ninja pkg-config sdl2 libpng libwebsockets cjson jpeg-turbo`）

   ```sh
   cmake -G Ninja -B sim/build sim && cmake --build sim/build -j
   ./sim/build/orb_sim --fake        # 假后端，不联网
   ./sim/build/orb_sim               # 真实云端，需在 ~/.config/orb-badge/secrets.env 写 MOSS_API_KEY
   ```

   鼠标模拟触控，WASD/方向键模拟倾斜，空格摇晃，F 翻转，H 电源键回主页。

---

## 路线图

- **第一阶段（已完成）**：固件骨架搭建、Mac 模拟器、5 个应用 UI、云端直连 C 客户端与联调验证
- **当前阶段（到货前改进）**：CI 自动构建与测试、熄屏防烧屏策略、OTA 升级、网页端配置 API Key、「设置」第 6 应用与全双工打断优化
- **第二阶段（等实板到货后）**：外设逐项驱动验证（屏幕、触控、双麦回采、功放、IMU、PMIC）、应用逐个上板与整机功耗打磨

---

## 许可证

[MIT](LICENSE)。字体等第三方资源沿用其各自的许可证（如 OFL），随资源文件一起保留。
