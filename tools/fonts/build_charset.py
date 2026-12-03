#!/usr/bin/env python3
"""Build reproducible Chinese + punctuation character sets for LVGL font generation.

Outputs:
  - gb2312_l1.txt : All 3,755 GB2312 Level-1 common Simplified Chinese characters
                    plus CJK punctuation and extra UI glyphs (e.g. 贪, 纪, 晕).
  - title_subset.txt : Compact ~600-char subset for large 36px titles/headings
                       (all app titles, common UI verbs/nouns, numbers, dates).
"""

import os
import sys

CJK_PUNCT = "，。、；：？！“”‘’（）【】《》—…·～￥°×÷＋－＝"

# Guaranteed UI characters covering all 5 apps, system states, dates, settings,
# and common Chinese UI copy (ensures nothing is ever missing even if outside L1).
UI_ESSENTIALS = (
    "电子挂画沙漏贪吃蛇会议纪要主页返回设置亮度音量电量充电蓝牙无线网络"
    "轻点进入左右滑切换松手回弹摇晃翻转倾斜转向暂停继续开始停止重置计时"
    "专注休息倒计分秒时天地日月年周星期一二三四五六七八九十零百千万"
    "开心难过思考在听说话晕了生气惊讶平静困了兴奋期待好奇害羞委屈加油"
    "已收到发来画面图片动画加载等待连接断开成功失败错误提示确定取消完成"
    "保存删除刷新校准重启关机休眠唤醒静音播放录音转写摘要二维码扫描打开"
    "首轮演示我们放到下周可以接口这冻结硬件那边还需要再打版样今日天气温度"
    "应用框架占位模块预览模式当前状态重力感应按键长按短按单机离线在线同步"
    "高分记录新纪录游戏结束重新再来得分等级速度方向上下前后内外大小多少"
    "声音提示静音震动屏幕自动熄屏常亮夜间护眼关于版本固件设备编号存储空间"
    "情绪伴侣极简圆屏智能徽章交互体验"
)


def collect_gb2312_level1() -> list[str]:
    """Return all 3,755 GB2312 Level-1 Simplified Chinese characters (rows 16-55)."""
    chars = []
    for row in range(16, 56):
        b1 = 0xA0 + row
        for col in range(1, 95):
            if row == 55 and col >= 90:
                continue
            b2 = 0xA0 + col
            try:
                ch = bytes([b1, b2]).decode("gb2312")
                chars.append(ch)
            except UnicodeDecodeError:
                pass
    return chars


def dedup_sorted(chars: str) -> str:
    return "".join(sorted(set(ch for ch in chars if not ch.isspace())))


def main() -> None:
    out_dir = sys.argv[1] if len(sys.argv) > 1 else os.path.dirname(os.path.abspath(__file__))
    os.makedirs(out_dir, exist_ok=True)

    l1 = collect_gb2312_level1()
    full_cjk = dedup_sorted("".join(l1) + CJK_PUNCT + UI_ESSENTIALS)
    title_cjk = dedup_sorted(CJK_PUNCT + UI_ESSENTIALS)

    full_path = os.path.join(out_dir, "charset_cjk_common.txt")
    title_path = os.path.join(out_dir, "charset_cjk_title.txt")

    with open(full_path, "w", encoding="utf-8") as f:
        f.write(full_cjk)
    with open(title_path, "w", encoding="utf-8") as f:
        f.write(title_cjk)

    print(f"Wrote {len(full_cjk)} chars to {full_path}")
    print(f"Wrote {len(title_cjk)} chars to {title_path}")


if __name__ == "__main__":
    main()
