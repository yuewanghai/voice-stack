#!/usr/bin/env python3
"""生成 voice-stack 5.0 文档用 SVG。

只依赖标准库。所有图共用一套浅色视觉；改图先改这里。
用法：python3 tools/docs/gen_5_0_diagrams.py
"""
from pathlib import Path
import html

OUT = Path(__file__).resolve().parents[2] / "docs" / "diagrams"
OUT.mkdir(parents=True, exist_ok=True)

INK = "#1f2329"
MUTED = "#646a73"
LINE = "#d9dee7"
BRAND = "#4d6bfe"
RED = "#f54a45"
AMBER = "#ff8800"
GREEN = "#34c724"
BG = "#f7f8fa"
CARD = "#ffffff"
FONT = "Noto Sans CJK SC, Microsoft YaHei, PingFang SC, sans-serif"
MONO = "JetBrains Mono, Consolas, monospace"


def esc(s):
    return html.escape(str(s), quote=True)


def header(w, h, title, sub):
    return f'''<svg xmlns="http://www.w3.org/2000/svg" width="{w}" height="{h}" viewBox="0 0 {w} {h}">
<defs>
  <marker id="arrow" viewBox="0 0 10 10" refX="9" refY="5" markerWidth="7" markerHeight="7" orient="auto-start-reverse">
    <path d="M 0 0 L 10 5 L 0 10 z" fill="{BRAND}"/>
  </marker>
  <marker id="arrowRed" viewBox="0 0 10 10" refX="9" refY="5" markerWidth="7" markerHeight="7" orient="auto-start-reverse">
    <path d="M 0 0 L 10 5 L 0 10 z" fill="{RED}"/>
  </marker>
  <filter id="shadow" x="-8%" y="-8%" width="116%" height="120%">
    <feDropShadow dx="0" dy="2" stdDeviation="4" flood-color="#101828" flood-opacity="0.06"/>
  </filter>
</defs>
<rect width="{w}" height="{h}" fill="{BG}"/>
<text x="40" y="42" font-family="{FONT}" font-size="24" font-weight="700" fill="{INK}">{esc(title)}</text>
<text x="40" y="66" font-family="{FONT}" font-size="13" fill="{MUTED}">{esc(sub)}</text>
'''


def box(x, y, w, h, title, lines=(), fill=CARD, stroke=LINE, title_color=INK, mono=False):
    out = [f'<rect x="{x}" y="{y}" width="{w}" height="{h}" rx="10" fill="{fill}" stroke="{stroke}" stroke-width="1.2" filter="shadow"/>']
    out.append(f'<text x="{x+16}" y="{y+28}" font-family="{FONT}" font-size="15" font-weight="700" fill="{title_color}">{esc(title)}</text>')
    for i, line in enumerate(lines):
        family = MONO if mono else FONT
        out.append(f'<text x="{x+16}" y="{y+50+i*19}" font-family="{family}" font-size="12" fill="{MUTED}">{esc(line)}</text>')
    return "\n".join(out)


def label(x, y, text, color=MUTED, size=12, anchor="start", weight="normal"):
    return f'<text x="{x}" y="{y}" font-family="{FONT}" font-size="{size}" font-weight="{weight}" fill="{color}" text-anchor="{anchor}">{esc(text)}</text>'


def arrow(x1, y1, x2, y2, color=BRAND, marker="arrow", width=2):
    return f'<line x1="{x1}" y1="{y1}" x2="{x2}" y2="{y2}" stroke="{color}" stroke-width="{width}" marker-end="url(#{marker})"/>'


def tag(x, y, text, color=BRAND):
    return (f'<rect x="{x}" y="{y}" width="{max(52, len(text)*9+18)}" height="22" rx="11" fill="{color}" opacity="0.10" stroke="{color}" stroke-opacity="0.35"/>'
            f'<text x="{x+10}" y="{y+15}" font-family="{FONT}" font-size="11" fill="{color}">{esc(text)}</text>')


def polyline(points, color=BRAND, marker="arrow", width=2):
    d = " ".join(f"{x},{y}" for x, y in points)
    return f'<polyline points="{d}" fill="none" stroke="{color}" stroke-width="{width}" marker-end="url(#{marker})"/>'


def pipeline():
    w, h = 1200, 560
    s = [header(w, h, "ASR 运行时流水线（5.0）", "控制面 dispatch 与数据面 feed_pcm 分离；快照是完整状态推送")]
    # host
    s.append(box(40, 140, 220, 110, "Fcitx5 / Controller", ["热键、焦点、preedit", "每 1 s 发 lease", "按 seq/sid 去重"]))
    # T0
    s.append(box(340, 80, 200, 110, "ASR T0 命令队列", ["dispatch(JSON)", "校验 + 投递", "不等网络"]))
    # capture
    s.append(box(340, 270, 220, 110, "capture", ["PipeWire → ring 1024 ms", "16 kHz / mono / S16", "begin / end / set_active"]))
    # T1
    s.append(box(640, 250, 230, 150, "ASR T1 工作线程", ["聚合 100/128/160/192 ms", "上行队列 + WebSocket", "入站事件 + 快照聚合", "feed_pcm 串行"]))
    # cloud
    s.append(box(920, 270, 220, 110, "DashScope ASR", ["run-task / finish-task", "partial / final", "task-finished"]))
    # snapshot bottom
    s.append(box(640, 440, 230, 70, "快照推送", ["20 ms 合并 / 500 ms 心跳 · 2048 B 预算"], fill="#f2f6fd"))

    s.append(arrow(260, 175, 340, 135))
    s.append(label(200, 128, "dispatch", size=11))
    s.append(arrow(260, 220, 340, 300))
    s.append(label(250, 245, "begin / end", size=11, anchor="end"))
    s.append(arrow(560, 320, 640, 320))
    s.append(label(566, 310, "feed_pcm", size=11))
    s.append(arrow(870, 295, 920, 295))
    s.append(label(874, 285, "音频帧", size=11))
    s.append(arrow(920, 345, 870, 345))
    s.append(label(895, 338, "partial", size=10, anchor="middle"))
    s.append(arrow(755, 400, 755, 440))
    s.append(label(765, 425, "事件", size=11))
    s.append(polyline([(640, 475), (300, 475), (300, 175), (260, 175)], color=AMBER))
    s.append(label(350, 465, "snapshot_cb：完整 JSON，整体替换", color=AMBER, size=12, weight="700"))

    s.append(tag(40, 500, "T0 只投递", BRAND))
    s.append(tag(150, 500, "T1 唯一 writer", GREEN))
    s.append(tag(300, 500, "租约看门狗 250 ms", RED))
    s.append(label(40, 535, "注：capture 的 PipeWire 实时线程不进入 ASR；feed_pcm 只在 T1 调用。", size=11))
    s.append("</svg>")
    (OUT / "asr-pipeline.svg").write_text("\n".join(s), encoding="utf-8")


def state():
    w, h = 1200, 640
    s = [header(w, h, "ASR 状态机与租约收尾（5.0）", "五态快照 + 软/硬两阶段租约；finishing 期不判租约")]
    # state boxes
    s.append(box(60, 270, 170, 70, "idle", ["stop / cancel → 0"], title_color=GREEN))
    s.append(box(320, 120, 180, 70, "starting", ["run-task 已发"], title_color=BRAND))
    s.append(box(580, 120, 180, 70, "streaming", ["音频上行 / partial"], title_color=BRAND))
    s.append(box(840, 120, 180, 70, "finishing", ["flush + finish-task"], title_color=AMBER))
    s.append(box(580, 400, 180, 70, "failed", ["last_error 可见"], title_color=RED))

    s.append(arrow(230, 285, 320, 165))
    s.append(label(232, 225, "start", size=12, weight="700"))
    s.append(arrow(500, 155, 580, 155))
    s.append(label(505, 143, "TaskStarted", size=12))
    s.append(arrow(760, 155, 840, 155))
    s.append(label(755, 105, "stop / cancel", size=11, anchor="middle"))
    s.append(label(590, 215, "墙钟 1013 / 硬租约 1012 → finishing", color=RED, size=10))
    # starting / streaming -> failed（起始阶段错误同样落 failed，图面只画主线）
    s.append(arrow(670, 190, 670, 400, color=RED, marker="arrowRed"))
    s.append(label(682, 320, "1006/1007/1008/1009", color=RED, size=10))
    s.append(label(320, 215, "starting 的鉴权/超时错误也直接落 failed", color=RED, size=10))
    # finishing -> idle (bottom route)
    s.append(polyline([(840, 190), (840, 240), (145, 240), (145, 270)], color=GREEN))
    s.append(label(535, 258, "task-finished / 1.5 s reset → idle", color=GREEN, size=11, anchor="middle"))
    # failed -> idle
    s.append(arrow(580, 435, 230, 330, color=GREEN))
    s.append(label(370, 395, "cancel → idle", color=GREEN, size=11))

    # lease timeline
    y = 510
    s.append(f'<line x1="60" y1="{y}" x2="1120" y2="{y}" stroke="{LINE}" stroke-width="2"/>')
    for x, t, c in [(60, "0", INK), (260, "1 s 续租", BRAND), (500, "3 s 软到期", AMBER), (780, "4.5 s 硬到期", RED), (1060, "6 s 上限", RED)]:
        s.append(f'<circle cx="{x}" cy="{y}" r="5" fill="{c}"/>')
        s.append(label(x, y-14, t, color=c, size=11, anchor="middle"))
    s.append(label(60, y+28, "软到期：suspect + warn，不杀任务", size=11))
    s.append(label(500, y+28, "观察窗：补租清 suspect，late_count+1", size=11, color=AMBER))
    s.append(label(780, y+28, "硬到期：last_error=1012，进入 finishing", size=11, color=RED))
    s.append(label(1060, y+28, "未 finished → Reset", size=11, color=RED, anchor="middle"))
    s.append(label(60, 605, "墙钟 300 s 是第二条兜底：租约续着但松键事件丢失时，只有墙钟能停。", size=12))
    s.append("</svg>")
    (OUT / "asr-state.svg").write_text("\n".join(s), encoding="utf-8")


def ui_flow():
    w, h = 1200, 620
    s = [header(w, h, "端到端输入法时序（5.0）", "按键 → 采集 → ASR → 云端 → 快照 → 上屏")]
    xs = [100, 320, 540, 760, 1000]
    names = ["用户 / 热键", "Controller", "capture", "ASR", "DashScope"]
    for x, n in zip(xs, names):
        s.append(f'<rect x="{x-80}" y="90" width="160" height="44" rx="8" fill="{CARD}" stroke="{LINE}"/>')
        s.append(label(x, 118, n, color=INK, size=13, anchor="middle", weight="700"))
        s.append(f'<line x1="{x}" y1="134" x2="{x}" y2="540" stroke="{LINE}" stroke-dasharray="5 5"/>')

    def msg(y, a, b, text, color=BRAND):
        x1, x2 = xs[a], xs[b]
        s.append(f'<line x1="{x1}" y1="{y}" x2="{x2}" y2="{y}" stroke="{color}" stroke-width="2" marker-end="url(#arrow)"/>')
        s.append(label((x1+x2)/2, y-7, text, color=color, size=11, anchor="middle"))

    msg(175, 0, 1, "按下 / 松开 / Esc", INK)
    msg(235, 1, 2, "begin(task) · end() · set_active", BRAND)
    msg(295, 1, 3, "dispatch start · lease · stop", BRAND)
    msg(355, 2, 3, "feed_pcm（pre-roll + 实时）", GREEN)
    msg(415, 3, 4, "WebSocket 音频帧", BRAND)
    msg(470, 4, 3, "partial / final / task-finished", AMBER)
    msg(525, 3, 1, "snapshot_cb：composing + committed_tail", AMBER)
    # note
    s.append(label(60, 575, "顺序约束：松键时先 end() 收尾音，再 dispatch(stop)；lease 在 UI 线程，每 1 s 一次。", size=12, color=RED))
    s.append("</svg>")
    (OUT / "ui-flow.svg").write_text("\n".join(s), encoding="utf-8")


if __name__ == "__main__":
    pipeline()
    state()
    ui_flow()
    print("generated:", *(str(OUT / n) for n in ("asr-pipeline.svg", "asr-state.svg", "ui-flow.svg")))
