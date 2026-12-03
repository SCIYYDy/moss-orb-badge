# 第一阶段第二批：并行任务的边界约定

六个任务同时从 `p1` 分支开工，各自提交到自己的分支，由指挥统一合并。为了合并时不冲突，以下文件和目录各归一个任务所有，其他任务只读不改。

| 任务 | 独占可改 |
|---|---|
| A · MOSS 情绪脸 | `ui/apps/orb_app_moss.c`、`ui/apps/moss/` |
| B · 沙漏和贪吃蛇 | `ui/apps/orb_app_hourglass.c`、`ui/apps/orb_app_snake.c`、`ui/apps/hourglass/`、`ui/apps/snake/` |
| C · 挂画显示和动效 | `ui/apps/orb_app_frame.c`、`ui/apps/frame/`、`ui/media/`、`ui/orb_platform_fs.h` 及其固件和模拟器实现 |
| D · 上传网页和板端 HTTP | `web/`、`firmware/components/orb_web/`、`tools/web-dev/` |
| E · 会议纪要界面 | `ui/apps/orb_app_meeting.c`、`ui/apps/meeting/` |
| F · 网络和云接口客户端 | `ui/orb_platform_net.h` 及其固件和模拟器实现、`svc/` |
| G · 音频平台 | `ui/orb_platform_audio.h` 及其固件和模拟器实现 |

## 共享文件的处理

- `ui/CMakeLists.txt`、`sim/CMakeLists.txt`、`firmware/main/CMakeLists.txt`、`firmware/main/idf_component.yml`、`firmware/sdkconfig.defaults`：可以**追加**自己的源文件、依赖或配置项，不要重排或删除别人的内容。改动尽量少，合并冲突由指挥处理。
- 所有任务都不改 `ui/orb_platform.h`、`ui/orb_app.*`、`ui/orb_launcher.*`、`ui/orb_theme.*` 和 `ui/orb_feedback.*`。确实需要改的，在报告里说明原因，由指挥统一改。新增平台能力放进新的 `orb_platform_xxx.h`。
- 模拟器的键位和脚本命令：新加的放进自己的源文件，并在报告里列出来。如果和已有键位冲突，先在报告里提出，由指挥协调。

## 应用和云服务解耦（A、C、E 和 F 之间）

应用不直接调用网络。每个联网应用在自己的目录里定义一个后端接口：

- `orb_xxx_backend_t`：应用向后端发出的请求，函数指针结构体，例如开始会话、停止、打断。
- `orb_xxx_*` 推送函数：后端调用这些函数把状态推给界面，例如状态、情绪、文本、音量。所有推送都要求在 LVGL 线程里调用；后端从其他线程推送时，经 `lv_async_call` 转回 LVGL 线程。

应用自带一个**假后端** `orb_xxx_fake_backend`，按脚本推送事件，用来在模拟器里演示和截图。真实后端由后续的集成任务用 F 的客户端接上，A、C、E 不需要等 F。

F 的客户端只依赖 `orb_platform_net.h`，不依赖音频和界面。音频由 G 提供，二者在集成时再接起来。
