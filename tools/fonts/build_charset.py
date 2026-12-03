#!/usr/bin/env python3
"""Build reproducible Chinese + punctuation character sets for LVGL binary fonts.

Outputs:
  - charset_cjk_common.txt : All 6,763 GB2312 Simplified Chinese characters (L1 + L2)
                             plus CJK punctuation, fullwidth/common symbols,
                             colloquial/modern chat characters outside GB2312 (e.g. 啰),
                             and every non-ASCII glyph used in ui/ string literals.
  - charset_cjk_title.txt  : Compact UI/headline subset for 26px & 36px fonts covering
                             all app titles, preset names, buttons, and ui/ fixed copy.
"""

import os
import re
import sys

# Standard CJK punctuation, fullwidth symbols, and common technical/math symbols
# (no emoji; pure typography + UI copy symbols)
CJK_PUNCT = (
    "，。、；：？！“”‘’（）【】《》〈〉「」『』〔〕—–…·•～"
    "￥％＃＆＊＋－＝／＼｜＠°℃℉×÷±≤≥≠≈∞‰§※²³"
    "→←↑↓★☆●○◆◇■□▲△✓✗"
)

# Common spoken/chat/modern Chinese characters outside GB2312 (deduplicated against GB2312).
# Note: 嗯/嘞/呗/鑫/喔 are already in GB2312 Level 2; 啰 (U+5570) and others below are outside GB2312.
EXTRA_CHAT_CJK = (
    "啰呃唔喵噜哒咔嚓咚砰嗖咻蹦蹭溜逛囧怼撩嗑撸尬飒萌炫飙"
    "欸诶噢嗨哒哔嘀哒嗒嘟"
    "犇淼焱垚喆堃镕玥宸梓涵睿曦晟煜炜焓潇澜瀚汐沐霖霏雯霆霁霓岚嵘巅"
    "璀璨熠曜穹寰璃琉琅琥珀玳瑁"
    "氪酋"
)

# Guaranteed UI characters covering all 5 apps, presets, system states, dates, settings.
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
    "国风仙侠赛博霓虹梦幻童话星空宇宙暗黑史诗日系动漫"
    "青金流光暖金光粒霓虹星尘浮雪熔岩炽焰花瓣微光描飘带动效开关撤销保留放弃"
    "轻点生成识别语音中正在收音松手识别启动生图绘制画面扫码上传新挂画配网乐鑫"
)


def collect_gb2312_hanzi() -> list[str]:
    """Return all 6,763 GB2312 Simplified Chinese characters (L1 rows 16-55 + L2 rows 56-87)."""
    chars: list[str] = []
    for row in range(16, 88):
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


def collect_ui_string_literals(repo_root: str) -> str:
    """Collect all non-ASCII characters appearing in C string literals under ui/."""
    ui_dir = os.path.join(repo_root, "ui")
    if not os.path.isdir(ui_dir):
        return ""
    chars: set[str] = set()
    for root, _, files in os.walk(ui_dir):
        if "fonts" in root.split(os.sep):
            continue
        for fn in sorted(files):
            if not fn.endswith((".c", ".h")):
                continue
            with open(os.path.join(root, fn), "r", encoding="utf-8", errors="ignore") as f:
                src = f.read()
            for m in re.finditer(r'"((?:[^"\\]|\\.)*)"', src):
                for ch in m.group(1):
                    if ord(ch) >= 0x80 and not ch.isspace():
                        chars.add(ch)
    return "".join(sorted(chars))


def dedup_sorted(chars: str) -> str:
    return "".join(sorted(set(ch for ch in chars if not ch.isspace() and ord(ch) >= 0x80)))


def main() -> None:
    script_dir = os.path.dirname(os.path.abspath(__file__))
    repo_root = os.path.abspath(os.path.join(script_dir, "..", ".."))
    out_dir = sys.argv[1] if len(sys.argv) > 1 else script_dir
    os.makedirs(out_dir, exist_ok=True)

    gb_hanzi = collect_gb2312_hanzi()
    assert len(gb_hanzi) == 6763, f"Expected 6763 GB2312 hanzi, got {len(gb_hanzi)}"
    ui_literals = collect_ui_string_literals(repo_root)

    full_cjk = dedup_sorted("".join(gb_hanzi) + CJK_PUNCT + EXTRA_CHAT_CJK + UI_ESSENTIALS + ui_literals)
    title_cjk = dedup_sorted(CJK_PUNCT + UI_ESSENTIALS + ui_literals)

    full_path = os.path.join(out_dir, "charset_cjk_common.txt")
    title_path = os.path.join(out_dir, "charset_cjk_title.txt")

    with open(full_path, "w", encoding="utf-8") as f:
        f.write(full_cjk)
    with open(title_path, "w", encoding="utf-8") as f:
        f.write(title_cjk)

    extra_outside_gb = sorted(set(full_cjk) - set(gb_hanzi))
    print(f"GB2312 hanzi: {len(gb_hanzi)}")
    print(f"Wrote {len(full_cjk)} chars to {full_path} (+{len(extra_outside_gb)} non-GB2312 symbols/chat chars)")
    print(f"Wrote {len(title_cjk)} chars to {title_path} (covers all {len(ui_literals)} ui/ literal chars)")


if __name__ == "__main__":
    main()
