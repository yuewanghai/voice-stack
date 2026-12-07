# -*- coding: utf-8 -*-
"""生成流水线示意图（手绘 SVG，避免依赖 mermaid-cli 的 chromium）"""
import os, subprocess

FONT = "国标黑体, Source Han Mono SC, sans-serif"
OUT = "/home/yuewanghai/Documents/Voice stack/work/vs300/docs/img"
os.makedirs(OUT, exist_ok=True)

INK = "#1f2733"
SUB = "#5b6775"
LINE = "#c8d0da"

def esc(s):
    return s.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;")

def text(x, y, s, size=15, color=INK, anchor="start", weight="normal", family=FONT, opacity=1):
    return (f'<text x="{x}" y="{y}" font-family="{family}" font-size="{size}" fill="{color}" '
            f'text-anchor="{anchor}" font-weight="{weight}" opacity="{opacity}">{esc(s)}</text>')

def block(x, y, lines, size=15, color=INK, anchor="middle", lh=None, weight="normal", family=FONT):
    lh = lh or int(size * 1.45)
    out = []
    y0 = y - (len(lines) - 1) * lh / 2
    for i, ln in enumerate(lines):
        out.append(text(x, y0 + i * lh, ln, size, color, anchor, weight, family))
    return "".join(out)

def box(x, y, w, h, fill="#ffffff", stroke="#8d99a8", rx=10, dash=None, sw=1.6, op=1):
    d = f' stroke-dasharray="{dash}"' if dash else ""
    return (f'<rect x="{x}" y="{y}" width="{w}" height="{h}" rx="{rx}" ry="{rx}" fill="{fill}" '
            f'fill-opacity="{op}" stroke="{stroke}" stroke-width="{sw}"{d}/>')

def arrow(x1, y1, x2, y2, color="#3f6ea8", dash=None, sw=1.8, head=9):
    d = f' stroke-dasharray="{dash}"' if dash else ""
    if abs(x2 - x1) < 1.5:
        hy = y2 - head if y2 > y1 else y2 + head
        seg = f'<line x1="{x1}" y1="{y1}" x2="{x1}" y2="{hy}" stroke="{color}" stroke-width="{sw}"{d}/>'
        tri = f'<polygon points="{x1},{y2} {x1-5},{hy} {x1+5},{hy}" fill="{color}"/>'
    else:
        hx = x2 - head if x2 > x1 else x2 + head
        seg = f'<line x1="{x1}" y1="{y1}" x2="{hx}" y2="{y2}" stroke="{color}" stroke-width="{sw}"{d}/>'
        tri = f'<polygon points="{x2},{y2} {hx},{y2-5} {hx},{y2+5}" fill="{color}"/>'
    return seg + tri

def elbow(pts, color="#3f6ea8", dash=None, sw=1.8):
    d = f' stroke-dasharray="{dash}"' if dash else ""
    body = " ".join(f"{x},{y}" for x, y in pts[:-1])
    x1, y1 = pts[-2]; x2, y2 = pts[-1]
    seg = f'<polyline points="{body}" fill="none" stroke="{color}" stroke-width="{sw}"{d}/>'
    if abs(x2 - x1) < 1.5:
        back = 9 if y2 > y1 else -9
        tri = f'<polygon points="{x2},{y2} {x2-5},{y2-back} {x2+5},{y2-back}" fill="{color}"/>'
    else:
        back = 9 if x2 > x1 else -9
        tri = f'<polygon points="{x2},{y2} {x2-back},{y2-5} {x2-back},{y2+5}" fill="{color}"/>'
    return seg + tri


def d1():
    W, H = 1700, 920
    s = [f'<svg xmlns="http://www.w3.org/2000/svg" width="{W}" height="{H}" viewBox="0 0 {W} {H}">',
         f'<rect width="{W}" height="{H}" fill="#ffffff"/>']
    s.append(text(36, 44, "图 1  音频流水线与职责边界（推荐入口 feed_pcm_ex）", 24, INK, weight="bold"))
    s.append(text(36, 70, "库内完成下混、重采样、切帧与启动缓冲；宿主只按回调节拍投递原始块", 15, SUB))

    for y0, h, fill, st, label in [
        (92, 200, "#F3F7FC", "#dbe6f4", "宿主 / 调用方"),
        (292, 330, "#FBFAF3", "#ece7d6", "库内 qwen-asr-core 3.0.6"),
        (622, 130, "#F0F8F4", "#d9ece2", "云端 DashScope"),
    ]:
        s.append(box(24, y0, W - 48, h, fill, st, rx=14, sw=1.2))
        s.append(box(38, y0 + 10, 206, 30, "#ffffff", st, rx=8, sw=1.2))
        s.append(block(141, y0 + 30, [label], 14, SUB, "middle", weight="bold"))

    # ---------- 宿主
    s.append(box(160, 150, 210, 84, "#ffffff", "#93a1b2", rx=10))
    s.append(block(265, 192, ["采集回调", "48 kHz · N ch · 20 ms"], 15, INK, lh=22))
    s.append(box(400, 150, 240, 84, "#ffffff", "#93a1b2", rx=10))
    s.append(block(520, 192, ["feed_pcm_ex()", "原始块原样传入"], 15, INK, lh=22))
    s.append(box(400, 96, 240, 44, "#ffffff", "#93a1b2", rx=8, dash="5 4", sw=1.3))
    s.append(block(520, 122, ["按键按下 → start_task()"], 14, SUB))
    s.append(box(700, 96, 230, 44, "#ffffff", "#93a1b2", rx=8, dash="5 4", sw=1.3))
    s.append(block(815, 122, ["按键松开 → flush_and_finish()"], 13, SUB))
    s.append(box(1250, 150, 360, 84, "#eaf1fb", "#93a1b2", rx=10))
    s.append(block(1430, 188, ["事件回流 → 宿主决策", "partial / final / 失败 → 上屏或弃句"], 15, INK, lh=24))

    s.append(arrow(370, 192, 400, 192))
    s.append(arrow(520, 140, 520, 150, "#9aa6b5", "5 3", 1.4))

    # ---------- 库内链
    chain = [
        (420, 180, ["下混", "→ 单声道"]),
        (620, 200, ["重采样", "→ 16 kHz（soxr）"]),
        (840, 150, ["累积 acc", "不足一帧留存"]),
        (1010, 220, ["切整帧", "frame_ms × 32 B", "100 / 128 / 160 / 192"]),
        (1240, 240, ["命令队列", "Starting 缓冲", "上行积压 ≤ 20 s"]),
        (1500, 150, ["发送泵", "WS 上行"]),
    ]
    for x, w, lines in chain:
        s.append(box(x, 350, w, 96, "#ffffff", "#c0a97c", rx=10))
        s.append(block(x + w / 2, 396, lines, 14 if len(lines) > 2 else 15, INK, lh=21))

    s.append(arrow(520, 234, 520, 350))
    s.append(text(530, 300, "同步调用", 13, SUB, "start"))
    for x1, x2 in [(600, 620), (820, 840), (990, 1010), (1220, 1240), (1470, 1500)]:
        s.append(arrow(x1, 398, x2, 398))

    # 松手 → 队列
    s.append(elbow([(815, 140), (815, 324), (1355, 324), (1355, 350)], "#9aa6b5", "5 3", 1.5))
    s.append(text(1090, 316, "FinishTask 入队", 12, SUB, "start"))

    # ---------- 云端
    s.append(box(1150, 646, 470, 84, "#ffffff", "#8ab8a1", rx=10))
    s.append(block(1385, 682, ["DashScope 流式 ASR", "run-task / finish-task · partial / sentence-final"], 14, INK, lh=24))
    s.append(arrow(1355, 446, 1355, 646))
    s.append(text(1338, 486, "整帧上行", 13, SUB, "end"))

    # 事件回流
    s.append(elbow([(1620, 688), (1660, 688), (1660, 192), (1610, 192)]))

    # 注入缝
    s.append(box(1318, 498, 74, 124, "none", "#e2a878", rx=8, dash="5 4", sw=1.4))
    s.append(box(950, 520, 340, 66, "#fff8f2", "#e2a878", rx=10, dash="5 4", sw=1.4))
    s.append(block(1120, 544, ["测试注入缝（仅测试期）"], 13, "#8a5a2a", lh=18))
    s.append(block(1120, 568, ["nft drop ｜ ss -K ｜ 本地代理"], 12, "#8a5a2a", lh=18))
    s.append(elbow([(1290, 553), (1318, 553)], "#e2a878", "5 4", 1.3))

    # 底部
    s.append(box(64, 764, 620, 132, "#ffffff", "#c9b9d8", rx=12, dash="6 5", sw=1.5))
    s.append(text(84, 794, "旧契约（兼容用，不是主路径）", 15, "#6b4f88", weight="bold"))
    s.append(block(84, 828, ["feed_pcm_frame()：宿主自送 16 kHz 整帧（frame_ms × 32 B），",
                             "长度不符当场 1002；不经下混 / 重采样 / 切帧。"], 13, INK, "start", lh=23))
    s.append(text(84, 880, "这条路径的加工全部由宿主自负。", 13, SUB))

    s.append(text(740, 794, "三条边界要点", 15, INK, weight="bold"))
    for i, ln in enumerate([
        "① 宿主两件事：按回调节拍丢原始块；松手调一次 flush_and_finish。",
        "② 切帧在库内（abi.rs:745），宿主不再自负 1002。",
        "③ 事件回流是控制环：失败 → 弃句或重建，不是单向音频流。",
    ]):
        s.append(text(740, 828 + i * 30, ln, 14, INK))

    s.append('</svg>')
    return "\n".join(s)


def d2():
    W, H = 1700, 1050
    s = [f'<svg xmlns="http://www.w3.org/2000/svg" width="{W}" height="{H}" viewBox="0 0 {W} {H}">',
         f'<rect width="{W}" height="{H}" fill="#ffffff"/>']
    s.append(text(36, 44, "图 2  一次按键的时序与延迟口径", 24, INK, weight="bold"))
    s.append(text(36, 70, "T1 / T2 从按键起算，T3 / T4 从松手起算；四段不能相加成一个“延迟”", 15, SUB))

    lifes = [("宿主", 300, "#3f6ea8"), ("库内", 850, "#b8873f"), ("云端", 1400, "#3f8a6a")]
    for name, x, c in lifes:
        s.append(box(x - 90, 96, 180, 52, "#ffffff", c, rx=10, sw=1.6))
        s.append(block(x, 128, [name], 17, INK, weight="bold"))
        s.append(f'<line x1="{x}" y1="148" x2="{x}" y2="900" stroke="{LINE}" stroke-width="1.4" stroke-dasharray="5 5"/>')

    def msg(y, a, b, label, color):
        x1 = lifes[a][1]; x2 = lifes[b][1]
        return arrow(x1, y, x2, y, color) + text((x1 + x2) / 2, y - 10, label, 14, color, "middle")

    for r in [
        (190, 0, 1, "按键按下 → start_task()", "#3f6ea8"),
        (236, 1, 2, "建链 + run-task", "#b8873f"),
        (282, 2, 1, "task-started（握手完成）", "#3f8a6a"),
        (328, 1, 0, "TASK_STARTED 事件", "#b8873f"),
        (430, 0, 1, "feed_pcm_ex() 每 20 ms 一块", "#3f6ea8"),
        (476, 1, 2, "整帧上行（每 audio_frame_ms 一帧）", "#b8873f"),
        (542, 2, 1, "partial #1（非空文本）", "#3f8a6a"),
        (588, 1, 0, "Intermediate 事件 → 上屏首字", "#b8873f"),
        (650, 0, 1, "按键松开 → flush_and_finish()", "#3f6ea8"),
        (696, 1, 2, "残块 + finish-task", "#b8873f"),
        (742, 2, 1, "sentence-final / task-finished", "#3f8a6a"),
        (788, 1, 0, "SentenceFinal / TASK_FINISHED", "#b8873f"),
    ]:
        s.append(msg(*r))

    s.append(box(500, 334, 770, 60, "#F3F7FC", "#dbe6f4", rx=8, sw=1.2))
    s.append(text(520, 358, "① 首个整帧未凑满（≤ 1 个 audio_frame_ms）：这段音频进 Starting 缓冲，不丢", 13, SUB))
    s.append(text(520, 382, "② 库内聚帧后才上行；宿主始终不切帧", 13, SUB))

    # 时长条
    for x, y1, y2, c, label, ly, anchor in [
        (104, 190, 588, "#b8873f", "T2 首字", 606, "middle"),
        (128, 190, 328, "#3f6ea8", "T1 握手", 180, "middle"),
        (128, 650, 788, "#3f8a6a", "T3 收尾", 640, "middle"),
    ]:
        s.append(f'<rect x="{x}" y="{y1}" width="10" height="{y2-y1}" rx="5" fill="{c}" fill-opacity="0.30"/>')
        s.append(text(x + 5, ly, label, 13, c, anchor))

    s.append(box(64, 928, 1572, 82, "#FAFAFA", "#d6dbe2", rx=12, sw=1.2))
    s.append(text(88, 956, "口径：", 15, INK, weight="bold"))
    s.append(text(88, 984, "T1 = TASK_STARTED − 按键　｜　T2 = 首个非空 partial − 按键　｜　T3 = final 上屏 − 松手　｜　T4 = TASK_FINISHED − 松手（比 T3 多一次 finish-task 往返）", 14, INK))
    s.append(text(88, 1004, "T3 不能取 TASK_FINISHED；T1、T2 也不含上一次按键残留的状态。", 12, SUB))

    s.append('</svg>')
    return "\n".join(s)


def d3():
    W, H = 1700, 700
    s = [f'<svg xmlns="http://www.w3.org/2000/svg" width="{W}" height="{H}" viewBox="0 0 {W} {H}">',
         f'<rect width="{W}" height="{H}" fill="#ffffff"/>']
    s.append(text(36, 44, "图 3  两条入口的职责划分", 24, INK, weight="bold"))
    s.append(text(36, 70, "同一件事只做一次：走 feed_pcm_ex 时宿主再切帧，等于把库内的活重做一遍", 15, SUB))

    s.append(box(48, 104, 1604, 226, "#F4FAF6", "#cde5d5", rx=14, sw=1.2))
    s.append(text(72, 138, "A. feed_pcm_ex（3.0 推荐）", 18, "#2f6b47", weight="bold"))
    s.append(box(72, 158, 300, 84, "#ffffff", "#3f8a6a", rx=10))
    s.append(block(222, 200, ["宿主：采集回调", "48 kHz · N 声道 · 任意块长"], 14, INK, lh=22))
    s.append(arrow(372, 200, 470, 200, "#3f8a6a"))
    s.append(text(421, 190, "原样传", 13, SUB, "middle"))
    s.append(box(470, 158, 700, 84, "#ffffff", "#3f8a6a", rx=10, dash="5 4"))
    s.append(text(500, 184, "库内：下混 → 重采样 16 kHz → 累积 → 切整帧 → 启动缓冲/队列", 15, INK, "start"))
    s.append(text(500, 214, "宿主不参与任何一格；切帧粒度由 audio_frame_ms 决定，宿主只声明采样率与声道", 13, SUB, "start"))
    s.append(arrow(1170, 200, 1268, 200, "#3f8a6a"))
    s.append(box(1268, 158, 360, 84, "#ffffff", "#3f8a6a", rx=10))
    s.append(block(1448, 200, ["WS 上行 → 云端", "整帧，长度恒定 = frame_ms × 32 B"], 14, INK, lh=22))
    s.append(text(72, 296, "宿主零校验负担；采样率中途变化（48k → 44.1k）由库重建重采样器。", 13, "#2f6b47"))

    s.append(box(48, 348, 1604, 226, "#FDF7F2", "#ecd6bf", rx=14, sw=1.2))
    s.append(text(72, 382, "B. feed_pcm_frame（旧契约，仅兼容已适配宿主）", 18, "#8a5a2a", weight="bold"))
    s.append(box(72, 402, 300, 84, "#ffffff", "#d09a5f", rx=10))
    s.append(block(222, 444, ["宿主：下混 + 重采样", "+ 切整帧（16 kHz s16le）"], 14, INK, lh=22))
    s.append(arrow(372, 444, 470, 444, "#d09a5f"))
    s.append(text(421, 434, "整帧", 13, SUB, "middle"))
    s.append(box(470, 402, 380, 84, "#ffffff", "#d09a5f", rx=10))
    s.append(block(660, 444, ["库：只校验长度", "len ≠ frame_ms × 32 → 1002"], 14, INK, lh=22))
    s.append(arrow(850, 444, 968, 444, "#d09a5f"))
    s.append(box(968, 402, 220, 84, "#ffffff", "#d09a5f", rx=10))
    s.append(block(1078, 444, ["入队", "（不再加工）"], 14, INK, lh=22))
    s.append(arrow(1188, 444, 1268, 444, "#d09a5f"))
    s.append(box(1268, 402, 360, 84, "#ffffff", "#d09a5f", rx=10))
    s.append(block(1448, 444, ["WS 上行 → 云端", "同一条链路"], 14, INK, lh=22))
    s.append(text(72, 540, "非整帧、或漏了重采样，都在这一跳被 1002 挡下；调用方自负错位风险。", 13, "#8a5a2a"))

    s.append(box(48, 596, 1604, 80, "#FAFAFA", "#d6dbe2", rx=12, sw=1.2))
    s.append(text(72, 624, "选型判据：", 15, INK, weight="bold"))
    s.append(text(72, 650, "宿主能拿到原生采样率与声道 → 走 A。只有宿主已把音频规整成 16 kHz 整帧（例如自带重采样链）时，才走 B。", 14, INK))
    s.append(text(72, 668, "两条路径共用同一个会话状态机与同一条 WS 链路，差别只在“谁负责把音频变成整帧”。", 12, SUB))

    s.append('</svg>')
    return "\n".join(s)


for name, fn in (("pipeline-flow", d1), ("pipeline-timing", d2), ("pipeline-entries", d3)):
    svg = fn()
    sp = os.path.join(OUT, name + ".svg")
    open(sp, "w", encoding="utf-8").write(svg)
    subprocess.run(["rsvg-convert", "-w", "2550", "-o", os.path.join(OUT, name + ".png"), sp], check=True)
    print("ok", sp)
