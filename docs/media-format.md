# 挂画媒体文件格式 `ORBM` v1

板子只保存一个挂画文件：`/media/current.orbm`。media 分区为 FAT，挂载点是 `/media`。写入时先写 `/media/incoming.orbm`，写完校验通过后再 `rename` 覆盖，保证断电时不会留下半个文件。

浏览器上传页（JS）和生图流程（板端 C）都会生成这种文件。板端解析器只有一份，在 `ui/media/orb_media.c`。

## 画布

- 所有帧都是 **512×512 的基线 JPEG**（4:2:0，不用渐进式）。屏幕显示中间的 466×466，四周各留 23 px 给陀螺仪视差平移。
- 圆形取景、裁切、花纹边框、调色都在生成文件之前完成，板端只负责解码和叠加动效。
- 单帧最大 256 KB。静图只有 1 帧；动图和视频有多帧，帧率 `fps` 为 1–30。

## 布局（所有整数为小端）

| 偏移 | 长度 | 内容 |
|---|---|---|
| 0 | 4 | 魔数 `ORBM` |
| 4 | 2 | 版本，固定为 1 |
| 6 | 2 | 帧数 N（1–1800） |
| 8 | 2 | 宽 = 512 |
| 10 | 2 | 高 = 512 |
| 12 | 2 | fps × 100（例如 1500 表示 15 fps；静图为 0） |
| 14 | 2 | 保留，填 0 |
| 16 | 4 | 元数据 JSON 长度 M |
| 20 | M | 元数据 JSON（UTF-8） |
| 20+M | 8×N | 帧索引：每帧依次是 `uint32 offset`（从文件头算起）和 `uint32 size` |
| … | … | 各帧 JPEG 数据 |
| 文件末 | 4 | 前面所有字节的 CRC32（IEEE） |

## 元数据 JSON

```json
{
  "source": "upload|generate",
  "title": "可选，生图时为用户原话",
  "preset": "xianxia|cyber|fairytale|cosmos|dark_epic|anime|null",
  "created": "2026-12-03T15:20:00+08:00",
  "fx": {
    "enabled": true,
    "wind":    {"on": false, "mode": "field|row", "amp": 4, "wavelength": 150, "speed": 0.8, "anchor": 0.6},
    "ribbons": {"on": true, "algo": "v5", "feather": 1.5, "amp": 8, "radius": 12, "wavelength": 200, "speed": 0.5,
                "strokes": [[[218,109],[273,127],[364,105],[452,134]]]},
    "sheen":   {"on": true, "style": "holo|gold|white", "strength": 0.26, "width": 0.45, "gyro": true, "auto": true},
    "fog":     {"on": true, "density": 0.5, "color": "#fff6ec"},
    "particles": {"on": true, "type": "dust|petal|snow|ember|star|none", "color": "#ffd68c", "count": 40, "dir": "up|down|drift"},
    "parallax": {"on": true, "depth": 1.0}
  }
}
```

- 上面的数值就是唯一默认值（2026-12-03 主人定稿，不向用户开放调参）。风格预设只决定提示词、调色和粒子种类与颜色，不带飘动参数。以 `orb_media_fx_defaults()` 为准。
- 笔画坐标是**屏幕坐标**（466×466，左上角为原点）。第一个点是根部，固定不动；最后一个点是末端，摆幅最大。
- 缺失的字段按各项默认值处理。解析器必须忽略未知字段，以便以后扩展。
- 修改动效参数或笔画时只重写元数据（重写整个文件即可，帧数据原样拷贝）。
