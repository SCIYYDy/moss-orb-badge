# 持续集成（CI）与本地复现指南

本文档说明 [`.github/workflows/ci.yml`](../.github/workflows/ci.yml) 的流水线结构、依赖与缓存策略、预计耗时，以及在本地逐项复现全部 CI 检查的命令。

> **安全与离线原则**：CI 全程不使用任何 API Key / GitHub Secrets，不访问 MOSS 云端接口。

---

## 1. Workflow 概览（`.github/workflows/ci.yml`）

- **触发条件**：`push` 到 `main` / `p2pre`、任意 `pull_request`，以及手动 `workflow_dispatch`。
- **并发策略**：同一分支/PR 上有新提交时自动取消旧 PR 运行。
- **两个并行 Job**：

| Job | Runner / 镜像 | 检查内容 | 产物（Artifact） |
| --- | --- | --- | --- |
| `firmware` | `ubuntu-latest` + 容器 `espressif/idf:v5.5.5` | 构建 ESP32-S3 固件（含 1 次失败重试）、将 `idf.py size` 摘要写入 Job Summary、校验静态 DIRAM `<= DIRAM_MAX_PCT`（默认 `75.0%`）、运行 `tools/stack/` 自测与 Xtensa 栈帧/调用链审计（`check_stack_frames.py`） | `firmware-esp32s3`（`orb_badge.bin`、`assets.bin`、`bootloader.bin`、`partition-table.bin`、`flash_args`） |
| `simulator` | `macos-latest`（Apple Silicon） | 构建模拟器与全部纯 C 单测、`ctest --no-tests=error` 一次性跑完全部离线用例（实际组数由 `ctest -N` 获取，当前 8 组；启用凭据隔离）、以 `--fake` + `SDL_VIDEODRIVER=dummy` 无界面跑完 `sim/scripts/` 下全部非 net 截图脚本并校验预期截图数与关键帧 SHA-256 唯一性 | `sim-screenshots`（各非 net 脚本生成的 PNG 截图） |

### 为什么模拟器 Job 选择 `macos-latest`

1. 仓库的模拟器（`sim/`）面向 macOS + Homebrew 设计，`sim/CMakeLists.txt` 默认扫描 `/opt/homebrew` 下的 `sdl2`、`libpng`、`libwebsockets`、`cjson`（含 `/opt/homebrew/opt/cjson/include/cjson`）与 `jpeg-turbo`。
2. `macos-latest`（Apple Silicon ARM64）与开发者本机编译器（AppleClang）和依赖版本完全一致，避免 Linux 发行版 `libcjson-dev` 头文件路径及旧版 `libwebsockets-dev` API 差异导致的 CI 独有问题。
3. 公开仓库上 `macos-latest` 免费，且配合 Homebrew 下载缓存与 LVGL v9.5.0 源码缓存后耗时很短。

---

## 2. 缓存策略与预计耗时

### 缓存项
- **固件 Job**：
  - `IDF_COMPONENT_CACHE_PATH` + `firmware/managed_components`：按 `firmware/dependencies.lock` 与 `firmware/**/idf_component.yml` 哈希缓存，避免每次重新从组件注册表下载 27 个组件。
  - `CCACHE_DIR`（`IDF_CCACHE_ENABLE=1`）：缓存编译对象，显著缩短增量构建时间。
  - **组件注册表重试**：`components.espressif.com` 偶发返回空 JSON，构建步骤失败时会清理 0 字节缓存文件并在 10 秒后自动重试一次。
- **模拟器 Job**：
  - `~/Library/Caches/Homebrew`：缓存 Homebrew bottle 下载（配合 `HOMEBREW_NO_AUTO_UPDATE=1`）。
  - `.cache/lvgl-9.5.0`：缓存 LVGL v9.5.0 源码树，通过 `-DORB_LVGL_DIR` 传入 CMake，省去每次 `FetchContent` 下载。

### 预计耗时（两 Job 并行）

| 阶段 | 冷缓存（首次） | 热缓存（命中） |
| --- | ---: | ---: |
| `firmware`（容器拉取 + 依赖 + 编译 + size 检查 + 上传） | ~4–5 min | ~1.5–2.5 min |
| `simulator`（brew 装依赖 + LVGL + 编译 + ctest + 9 套截图 + 上传） | ~2–3 min | ~1–1.5 min |
| **总墙钟耗时** | **~4–5 min** | **~1.5–2.5 min** |

---

## 3. 离线纯 C 单测一览（`sim/tests/`）

所有单测共用轻量断言或测试辅助宏（[`sim/tests/orb_test.h`](../sim/tests/orb_test.h)），由 `ctest` 统一执行；`sim/CMakeLists.txt` 与 CI 均为所有单测注入 `ORB_DISABLE_HOST_SECRETS=1`、空临时 `HOME`、不存在的 `ORB_SECRETS_PATH` 与空 `MOSS_API_KEY`，确保**不联网、不读宿主机密钥**：

| CTest 名称 | 可执行文件 | 覆盖范围 |
| --- | --- | --- |
| `orb_media` | `test_orb_media` | IEEE CRC32、元数据 JSON 默认值与未知字段忽略、单帧/多帧往返、原子替换与回滚、损坏文件（魔数/版本/CRC/截断/空文件/错尺寸/越界与溢出索引/损坏 JSON）、超大帧（`> 256 KiB` 拒绝与 `== 256 KiB` 通过）、帧数为 `0` 与超上限（`> 1800`）边界 |
| `svc_live` | `test_svc_live` | 回放 `docs/probe-logs/live_probe.jsonl` 全部 702 行（305 条 RX JSON + 201 帧二进制音频），断言 `set_emotion` 参数解析与去重、强度裁剪、`response.audio.context` 与二进制帧精确配对、播放回执（`playback.chunk.completed` / `playback.completed`）及工具回执（`conversation.item.create` / `response.create`）JSON 字段、Turn 4 打断序列（`response.audio.stop` → `playback.stopped` → `response.interrupted`）与 10 秒回复看门狗 |
| `svc_asr_rt` | `test_svc_asr_rt` | 回放 `docs/probe-logs/asr_probe.jsonl` 全部 98 行，断言 `partial` 仅接受严格更大 `revision`（拒绝重复/倒退及 `done` 后的晚到 `partial`）、`done` 覆盖（含无 `revision` 及 `speaker` + `speaker_status:"unresolved"` 共存）、`seg_0004`/`seg_0009` 说话人修正（`S03 → S01`）、50ms PCM 分块与尾包 flush、以及 `session.stop` 报文严格为 `{"type":"session.stop"}`（不含 `event_id`） |
| `ribbon_v5` | `test_ribbon_v5` | 固定笔画输入验证 v5 飘带影响区像素数、根部位移恒为 0、增益与摆幅沿笔画递增并在末端达到最大、全屏位移场及平滑切线无 NaN/Inf、同步与分块异步重建完全一致、退化重合笔画安全无 NaN，以及 `orb_media_fx_defaults()` 与 `docs/media-format.md` 逐字段一致 |
| `moss_emotion_rules` | `test_moss_emotion_rules` | 校验 `orb_moss_emotion_rules` 规则表元数据、600ms 情绪兜底状态机、迟到 `set_emotion` 工具覆盖，以及短附和与打断场景 |
| `orb_ota_setup` | `test_orb_ota_setup` | 校验 API Key 脱敏、会议纪要保留上限与挂画空间回收、`/setup` 与 `/api/setup/*` / `/api/ota*` 回环 HTTP 集成测试，以及设置项与擦除流程 |
| `moss_duplex` | `test_moss_duplex` | 校验 MOSS Live 全双工仅服务端停播状态机、`input.speech.*` 拒识边界与真打断刷新队列行为 |
| `orb_power` | `test_orb_power` | 校验休眠/唤醒代次竞态、强制唤醒亮度同步、触控唤醒抬手吞噬与 PWR 键不回主页手势 |

> 注：实际注册总数以 `ctest --test-dir sim/build -N` 输出为准（当前 8 组），CI Job Summary 由 `ctest -N` 动态读取。

---

## 4. 本地复现全部 CI 命令

以下命令均在仓库根目录执行。

### 4.1 固件构建 + DIRAM 阈值校验（与 CI 一致）

```sh
source ~/esp/esp-idf/export.sh
(cd firmware && idf.py build)
```

校验静态 DIRAM 是否不超过 `75.0%`（可修改 `DIRAM_MAX_PCT` 验证失败分支）：

```sh
DIRAM_MAX_PCT=75.0 python3 - <<'PY'
import json, os, subprocess, sys
max_pct = float(os.environ.get("DIRAM_MAX_PCT", "75.0"))
map_file = "firmware/build/orb_badge.map"
print(subprocess.check_output([sys.executable, "-m", "esp_idf_size", map_file], text=True))
data = json.loads(subprocess.check_output(
    [sys.executable, "-m", "esp_idf_size", "--format", "json", map_file], text=True))
pct = data["used_diram_ratio"] * 100.0
print(f"DIRAM: {data['used_diram']:,} / {data['diram_total']:,} B ({pct:.2f}%), limit <= {max_pct:.1f}%")
if pct > max_pct:
    sys.exit(1)
PY
```

核对将上传的 4 个固件产物：

```sh
ls -lh \
  firmware/build/orb_badge.bin \
  firmware/build/assets.bin \
  firmware/build/bootloader/bootloader.bin \
  firmware/build/partition_table/partition-table.bin
```

运行 Xtensa 栈帧与调用链审计及其回归自测（与 CI 一致）：

```sh
python3 -m unittest discover -s tools/stack -p "test_*.py" -v
python3 tools/stack/check_stack_frames.py \
  --elf firmware/build/orb_badge.elf \
  --objdump "$(command -v xtensa-esp32s3-elf-objdump)" \
  --sdkconfig firmware/sdkconfig
```

> 若安装了 Docker，也可直接用与 CI 相同的官方镜像验证固件构建：
> ```sh
> docker run --rm -v "$PWD":/project -w /project/firmware espressif/idf:v5.5.5 idf.py build
> ```

### 4.2 模拟器构建 + 全量单测（`ctest`）

macOS 依赖（首次安装）：

```sh
brew install cmake ninja pkg-config sdl2 libpng libwebsockets cjson jpeg-turbo
```

构建并一次性跑完全部离线单测（实际组数由 `ctest --test-dir sim/build -N` 查看，当前 8 组；`sim/CMakeLists.txt` 已为全部 CTest 用例自动设置 `ORB_DISABLE_HOST_SECRETS=1` 与空临时 `HOME`）：

```sh
cmake -G Ninja -B sim/build sim
cmake --build sim/build -j
ctest --test-dir sim/build --output-on-failure --no-tests=error -V
```

### 4.3 无界面跑全部非 net 截图脚本（离线假后端）

```sh
SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy bash -euo pipefail -c '
  empty_home="$(mktemp -d)"
  trap "rm -rf $empty_home" EXIT
  export ORB_DISABLE_HOST_SECRETS=1
  export HOME="$empty_home"
  export ORB_SECRETS_PATH="$empty_home/nonexistent_secrets.env"
  unset MOSS_API_KEY
  rm -rf /tmp/orb-ci-screenshots
  mkdir -p /tmp/orb-ci-screenshots
  for script in sim/scripts/*.txt; do
    name="$(basename "$script" .txt)"
    case "$name" in *net*) echo "Skipping $script"; continue ;; esac
    echo "=== Running $script ==="
    ./sim/build/orb_sim --fake --script "$script" --out "/tmp/orb-ci-screenshots/$name"
  done
  find /tmp/orb-ci-screenshots -name "*.png" | sort
'
```
