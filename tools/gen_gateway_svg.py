#!/usr/bin/env python3
"""生成 ask-gateway 方案的三张 SVG：架构 / 状态机 / 时序。"""
import os

OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "docs", "diagrams")
BG = "#0f1115"
FG = "#e6e8ee"
MUTED = "#9aa0ab"
ACC = "#5b8cff"
ACC2 = "#2bb673"
WARN = "#e0a33e"
RED = "#e05a5a"

def esc(s):
    return s.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;")

def box(x, y, w, h, title, lines, stroke=ACC, fill="#171a21", ts=15, ls=12.5):
    out = [f'<rect x="{x}" y="{y}" width="{w}" height="{h}" rx="10" fill="{fill}" stroke="{stroke}" stroke-width="1.6"/>']
    out.append(f'<text x="{x+14}" y="{y+24}" fill="{FG}" font-size="{ts}" font-weight="600">{esc(title)}</text>')
    for i, l in enumerate(lines):
        out.append(f'<text x="{x+14}" y="{y+46+i*17}" fill="{MUTED}" font-size="{ls}">{esc(l)}</text>')
    return "\n".join(out)

def arrow(x1, y1, x2, y2, label="", dash=False, color=ACC):
    d = ' stroke-dasharray="6 5"' if dash else ""
    mid = f'<text x="{(x1+x2)/2}" y="{(y1+y2)/2-6}" fill="{MUTED}" font-size="11.5" text-anchor="middle">{esc(label)}</text>' if label else ""
    return (f'<line x1="{x1}" y1="{y1}" x2="{x2}" y2="{y2}" stroke="{color}" stroke-width="1.6"{d} '
            f'marker-end="url(#ah)"/>\n{mid}')

def head(w, h, title, sub=""):
    s = [f'<svg xmlns="http://www.w3.org/2000/svg" width="{w}" height="{h}" viewBox="0 0 {w} {h}">',
         '<defs><marker id="ah" viewBox="0 0 10 10" refX="9" refY="5" markerWidth="7" markerHeight="7" '
         'orient="auto-start-reverse"><path d="M 0 0 L 10 5 L 0 10 z" fill="#5b8cff"/></marker></defs>',
         f'<rect width="{w}" height="{h}" fill="{BG}"/>',
         f'<text x="26" y="34" fill="{FG}" font-size="19" font-weight="700">{esc(title)}</text>']
    if sub:
        s.append(f'<text x="26" y="56" fill="{MUTED}" font-size="12.5">{esc(sub)}</text>')
    return "\n".join(s)

# ---------------- 1. 架构 ----------------
def arch():
    w, h = 1360, 760
    p = [head(w, h, "ask-gateway 架构：一个宿主进程、两个出口", "Qt 6.8 WebEngine 渲染页面；录音仍走 qwen_capture → qwen_asr 4.0 → 云端")]
    # 顶层：Agent 侧
    p.append(box(40, 96, 250, 120, "Agent（我）", ["以阻塞方式调用 askctl", "拿回 answer.json 继续执行"]))
    p.append(box(40, 250, 250, 150, "askctl（CLI）", ["组 ask 请求 JSON", "连 /run/askd.sock（0600）", "等待或超时（默认 90 s）", "退出码 0/2/3"]))
    p.append(arrow(165, 216, 165, 248, "spawn"))

    # 宿主
    p.append(box(360, 96, 420, 470, "askd（常驻宿主，Qt 6.8）", [], stroke=ACC2))
    p.append(box(382, 140, 376, 96, "主线程：QApplication", ["Unix socket server（去重、排队）", "窗口管理 / 置顶 / 焦点夺取"], stroke="#3a4152", ts=13.5))
    p.append(box(382, 250, 376, 118, "QWebEngineView（页面）", ["Chromium 渲染进程（sandbox）", "页面通过 QWebChannel 与宿主通信"], stroke="#3a4152", ts=13.5))
    p.append(box(382, 382, 376, 72, "QWebChannel 桥：qtbridge", ["ask(payload) / submit(answer) / log(line)"], stroke="#3a4152", ts=13.5))
    p.append(box(382, 468, 376, 72, "Recorder：拉起 /tmp/talk_rec", ["按钮按下启动，二次按下结束"], stroke="#3a4152", ts=13.5))

    # 右侧：页面资源与录音栈
    p.append(box(840, 96, 470, 150, "页面资源（本地，不联网）", ["qrc:// 嵌入模板 + blocks 组装", "CSP: default-src 'none'; style/script 仅本地", "禁远程字体、禁 CDN、禁 eval"], stroke="#3a4152"))
    p.append(box(840, 276, 470, 130, "talk_rec（子进程）", ["qwen_capture：开麦、ring、soxr", "bind 到 qwen_asr 句柄直接喂帧", "停止由 stop 文件控制，20 s 兜底"], stroke="#3a4152"))
    p.append(box(840, 436, 470, 110, "qwen_asr 4.0 + 云端", ["7 符号 C ABI / .so.4", "qwen-audio-3.1-asr-flash", "快照 5 态 → 页面回填文本"], stroke="#3a4152"))
    p.append(arrow(760, 308, 838, 308, "拉起"))
    p.append(arrow(1310, 405, 1310, 435, ""))

    # 交互箭头
    p.append(arrow(292, 322, 358, 322, "ask/answer"))
    p.append(arrow(760, 300, 838, 200, "setHtml", dash=True))
    p.append(arrow(840, 200, 762, 240, "submit", dash=True, color=ACC2))
    p.append(box(40, 470, 250, 116, "answer.json", ["{id, choice, custom, via, ts}", "失败/取消也落一份", "全部留档 ask.jsonl"], stroke="#3a4152"))
    p.append(arrow(165, 468, 165, 400, "写回", color=ACC2))
    p.append('<text x="26" y="640" fill="#9aa0ab" font-size="12">要点：页面只负责“长什么样”，回传只有一种形状；录音不在这里实现，复用 4.0 两个库。</text>')
    p.append("</svg>")
    open(os.path.join(OUT, "gateway-arch.svg"), "w", encoding="utf-8").write("\n".join(p))

# ---------------- 2. 状态机 ----------------
def states():
    w, h = 1320, 620
    p = [head(w, h, "ask 任务状态机（页面态 + 任务态合一）", "任何一条路径都必须产出唯一答案：显式提交、默认回落、取消、失败")]
    nodes = {
        "pending":  (60, 120, 190, 74, "pending", ["已送达，未渲染完"], WARN),
        "delivered":(330, 110, 210, 88, "awaiting", ["页面可见、可操作", "倒计时开始"], ACC),
        "answering":(620, 110, 210, 96, "answering", ["录音中 / 已改文本", "可多次往返"], ACC),
        "submitted":(920, 96, 220, 92, "submitted", ["answer.json 已落盘", "askctl 返回 0"], ACC2),
        "closed":   (920, 330, 220, 78, "closed", ["窗口销毁、留档"], "#3a4152"),
        "aborted":  (620, 340, 210, 80, "aborted", ["用户取消 / 关窗", "退出码 2"], RED),
        "failed":   (330, 340, 210, 80, "failed", ["宿主崩溃 / 无 WebEngine", "降级 tkinter 重试"], RED),
    }
    for x, y, ww, hh, t, ls, c in nodes.values():
        p.append(box(x, y, ww, hh, t, ls, stroke=c, ts=14))
    p.append(arrow(250, 157, 328, 155, "渲染完成"))
    p.append(arrow(540, 155, 618, 155, "开始说话/编辑"))
    p.append(arrow(830, 155, 918, 145, "提交"))
    p.append(arrow(830, 190, 918, 370, "取消", color=RED))
    p.append(arrow(330, 290, 430, 338, "页面加载失败", dash=True, color=RED))
    p.append(arrow(1030, 190, 1030, 328, "1.5 s 回执后"))
    p.append(arrow(620, 300, 330, 300, "重试一次（tkinter）", dash=True, color=WARN))
    p.append(box(60, 470, 560, 96, "自动回落（超时）", ["设了 default：超时即按 default 提交，via=auto", "没设 default：超时→aborted(rc=3)，不替用户决定"], stroke=WARN, ts=13.5))
    p.append(box(680, 470, 560, 96, "强制提醒（gate=ack）", ["必须勾选已读 + 按住 1.2 s 才能点确认", "ack 时间写入 answer，可审计"], stroke=WARN, ts=13.5))
    p.append("</svg>")
    open(os.path.join(OUT, "gateway-states.svg"), "w", encoding="utf-8").write("\n".join(p))

# ---------------- 3. 时序 ----------------
def seq():
    w, h = 1360, 700
    p = [head(w, h, "一次问答的时序", "从 askctl 投递到答案回传；录音段与云端段并行于页面操作之外")]
    lanes = [("Agent", 90), ("askctl", 330), ("askd", 600), ("Page (WebEngine)", 880), ("talk_rec / ASR", 1160)]
    for name, x in lanes:
        p.append(f'<text x="{x}" y="96" fill="{FG}" font-size="13.5" text-anchor="middle" font-weight="600">{esc(name)}</text>')
        p.append(f'<line x1="{x}" y1="112" x2="{x}" y2="640" stroke="#2c323d" stroke-width="1.2" stroke-dasharray="4 6"/>')
    def msg(y, a, b, label, dash=False, color=ACC):
        xa = dict(lanes)[a]; xb = dict(lanes)[b]
        p.append(f'<line x1="{xa}" y1="{y}" x2="{xb}" y2="{y}" stroke="{color}" stroke-width="1.6" '
                 f'{"stroke-dasharray=\'6 5\'" if dash else ""} marker-end="url(#ah)"/>')
        p.append(f'<text x="{(xa+xb)/2}" y="{y-7}" fill="{MUTED}" font-size="11.5" text-anchor="middle">{esc(label)}</text>')
    msg(140, "Agent", "askctl", "askctl \"问题\" 90")
    msg(178, "askctl", "askd", "connect sock + ask.json")
    msg(216, "askd", "Page (WebEngine)", "setHtml(blocks→HTML)")
    msg(254, "Page (WebEngine)", "askd", "ready（渲染完成）", dash=True, color=ACC2)
    msg(292, "askd", "askctl", "delivered（可开始倒计时）", dash=True, color=ACC2)
    msg(340, "Page (WebEngine)", "askd", "record_start → spawn talk_rec")
    msg(378, "askd", "talk_rec / ASR", "begin(capture) / start(asr)")
    msg(416, "talk_rec / ASR", "askd", "快照文本（streaming）", dash=True, color=ACC2)
    msg(454, "askd", "Page (WebEngine)", "fillText(识别结果)", dash=True, color=ACC2)
    msg(500, "Page (WebEngine)", "askd", "submit({choice, custom})")
    msg(538, "askd", "askctl", "answer.json + rc=0", color=ACC2)
    msg(576, "askctl", "Agent", "stdout ANSWER: …", color=ACC2)
    msg(614, "askd", "Page (WebEngine)", "1.5 s 回执 → close")
    p.append('<text x="26" y="672" fill="#9aa0ab" font-size="12">超时路径：askd 在 timeout 到点时按 default 生成 answer（via=auto）；无 default 则 rc=3。</text>')
    p.append("</svg>")
    open(os.path.join(OUT, "gateway-seq.svg"), "w", encoding="utf-8").write("\n".join(p))

# ---------------- 4. 决策树 ----------------
def tree():
    w, h = 1320, 640
    p = [head(w, h, "决策树：浅树 + 逐步向导 + 每步可退", "深度 ≤3、每层 ≤5 个选项、叶子 ≤8；每个节点都有 default，可“剩余按默认走完”")]
    p.append(box(60, 110, 300, 96, "根：上行帧长", ["100 / 128 / 160 / 192", "default 128，推荐 128"], ACC))
    ys = [110, 240, 370]
    for i, (t, l) in enumerate([("128 ms → 残尾", "保留 / 丢弃"), ("100 ms → 残尾", "保留 / 丢弃"), ("192 ms → 残尾", "保留 / 丢弃")]):
        p.append(box(470, ys[i], 280, 80, t, [l], "#3a4152", ts=13))
        p.append(arrow(360, 158, 468, ys[i] + 40, ""))
    leaves = ["frame128_keep", "frame128_drop", "frame100_keep", "frame100_drop", "frame192_keep", "frame192_drop"]
    for i, name in enumerate(leaves):
        y = 92 + i * 88
        p.append(box(870, y, 250, 62, name, ["consequence + action"], ACC2, ts=12.5, ls=11))
        src = 470 + 280
        sy = ys[i // 2] + 40
        p.append(arrow(src, sy, 868, y + 31, "", dash=True, color="#3a4152"))
    p.append(box(60, 300, 300, 150, "约束（加载时校验）", ["禁环（严格 DAG）", "叶子必须有 consequence", "无 default 的节点拒绝渲染", "路径 >3 步：拆成两次 ask"], WARN, ts=13.5))
    p.append('<text x="60" y="540" fill="#9aa0ab" font-size="12">回传是整条路径：{"path":["frame_ms:128","tail:keep"],"leaf":"frame128_keep"}，既知道结论也知道怎么走到。</text>')
    p.append("</svg>")
    open(os.path.join(OUT, "gateway-tree.svg"), "w", encoding="utf-8").write("\n".join(p))

# ---------------- 5. 移动接管 ----------------
def mobile():
    w, h = 1320, 560
    p = [head(w, h, "手机接管：不做 App，两条腿走路", "飞书卡片打简单题；扫码网页打复杂题，与桌面共用同一套 HTML")]
    p.append(box(60, 110, 300, 120, "askd（本机）", ["pending[] 队列", "一次性 token（10 min）", "双端抢占锁"]))
    p.append(box(60, 290, 300, 110, "桌面窗口", ["浏览器/WebEngine", "显示“已在手机作答”"], "#3a4152"))
    p.append(box(470, 96, 340, 120, "飞书卡片", ["标题 + 要点 + 2–4 按钮", "点按钮 → webhook → askd", "适合 L1–L2 简单选择"], ACC2))
    p.append(box(470, 250, 340, 130, "局域网网页（扫码）", ["同一套 blocks → HTML", "表格 / diff / 滑杆 / 向导", "token 绑定 ask id"], ACC))
    p.append(box(470, 414, 340, 90, "手机浏览器", ["点选 / 打字；语音留在桌面"], "#3a4152"))
    p.append(box(880, 150, 380, 150, "安全与一致性", ["只监听内网，不映射公网", "提交即失效 token", "先提交者生效，另一端自动关闭", "敏感题只走飞书（加密信道）"], WARN))
    p.append(arrow(360, 170, 468, 160, "push"))
    p.append(arrow(360, 330, 468, 300, "渲染"))
    p.append(arrow(810, 315, 878, 240, "提交", color=ACC2))
    p.append('<text x="60" y="470" fill="#9aa0ab" font-size="12">第一阶段只做飞书卡片；扫码网页等“卡片表达不了”的真实抱怨出现再上。</text>')
    p.append("</svg>")
    open(os.path.join(OUT, "gateway-mobile.svg"), "w", encoding="utf-8").write("\n".join(p))

os.makedirs(OUT, exist_ok=True)
arch(); states(); seq(); tree(); mobile()
print("ok:", [f for f in os.listdir(OUT) if f.startswith("gateway")])

