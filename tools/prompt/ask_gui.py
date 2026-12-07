#!/usr/bin/env python3
"""ask_gui.py —— 弹窗问人：播一句、点按钮说话（走我们自己的 ASR 4.0）、或直接打字、提交后返回。

调用方（Agent）阻塞等它退出，从 --out 指定的文件读到答案后继续干活。

  ask_gui.py --question "要 A 还是 B？" --out /tmp/ans.json --timeout 120

退出码：0 已提交；2 用户取消；3 超时。
"""
import argparse
import json
import os
import subprocess
import sys
import tempfile
import threading
import time
import tkinter as tk
from tkinter import font as tkfont
from tkinter import scrolledtext

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def load_key():
    k = os.environ.get("QWEN_ASR_API_KEY")
    if k:
        return k
    try:
        with open(os.path.join(ROOT, "demo", "run.sh"), encoding="utf-8") as f:
            for line in f:
                if "QWEN_ASR_API_KEY=" in line:
                    return line.split('QWEN_ASR_API_KEY="')[1].split('"')[0]
    except Exception:
        pass
    return ""


def play_cue(text=None):
    """先放预录的温柔提示音；没有素材就退回 espeak。"""
    wav = os.path.join(ROOT, "tools", "notify", "voices", "need_you.wav")
    if os.path.exists(wav):
        for p in (["pw-play", wav], ["paplay", wav]):
            try:
                subprocess.Popen(p, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                return
            except Exception:
                continue
    if text:
        try:
            subprocess.Popen(["espeak-ng", "-v", "cmn", "-s", "145", "-p", "60", text],
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        except Exception:
            pass


def parse_snaps(path):
    """从快照 JSONL 里抽出识别文本：committed_tail 去重拼接 + 末帧 composing。"""
    texts, seen = [], set()
    try:
        with open(path, encoding="utf-8") as f:
            objs = [json.loads(l) for l in f if l.strip()]
    except Exception:
        return ""
    for o in objs:
        for t in o.get("committed_tail") or []:
            s = (t.get("text") or "").strip()
            key = (t.get("seq"), s)
            if s and key not in seen:
                seen.add(key)
                texts.append(s)
    if objs:
        last = objs[-1]
        cur = ((last.get("composing") or {}).get("text") or "").strip()
        if cur and (not texts or texts[-1] != cur):
            texts.append(cur)
    return "".join(texts)


class App:
    def __init__(self, question, out_path, timeout, max_record, voice):
        self.question = question
        self.out_path = out_path
        self.max_record = max_record
        self.voice = voice
        self.proc = None
        self.stop_file = None
        self.snap = None
        self.rec_thread = None
        self.rec_start = 0
        self.done = False

        self.root = tk.Tk()
        self.root.title("豆包需要你一下")
        self.root.attributes("-topmost", True)
        self.root.configure(bg="#1e1f22")
        self.root.geometry("560x460+%d+%d" % (
            (self.root.winfo_screenwidth() - 560) // 2,
            (self.root.winfo_screenheight() - 460) // 2))
        self.root.protocol("WM_DELETE_WINDOW", lambda: self.finish("cancel"))

        f_big = tkfont.Font(family="Noto Sans CJK SC", size=11, weight="bold")
        f_mid = tkfont.Font(family="Noto Sans CJK SC", size=10)

        tk.Label(self.root, text="豆包需要你参与一下", bg="#1e1f22", fg="#e8e8ea",
                 font=tkfont.Font(family="Noto Sans CJK SC", size=14, weight="bold")).pack(pady=(14, 4))
        tk.Label(self.root, text=question, bg="#1e1f22", fg="#c9cbd1", font=f_mid,
                 wraplength=520, justify="left").pack(padx=16, pady=(0, 10))

        self.btn_talk = tk.Button(self.root, text="🎤  点一下开始说话", font=f_big, height=2,
                                  bg="#3a3d43", fg="#e8e8ea", activebackground="#4a4e55",
                                  activeforeground="#fff", relief="flat", command=self.toggle_talk)
        self.btn_talk.pack(fill="x", padx=16)
        self.lbl_status = tk.Label(self.root, text="也可以直接在下面打字", bg="#1e1f22",
                                   fg="#8b8f98", font=f_mid)
        self.lbl_status.pack(pady=(6, 6))

        self.txt = scrolledtext.ScrolledText(self.root, height=7, font=f_mid, bg="#2b2d31",
                                             fg="#e8e8ea", insertbackground="#e8e8ea",
                                             relief="flat", wrap="word")
        self.txt.pack(fill="both", expand=True, padx=16)

        row = tk.Frame(self.root, bg="#1e1f22")
        row.pack(fill="x", padx=16, pady=12)
        tk.Button(row, text="取消", font=f_mid, bg="#2b2d31", fg="#c9cbd1", relief="flat",
                  command=lambda: self.finish("cancel")).pack(side="left")
        tk.Button(row, text="提交，让豆包继续", font=f_big, bg="#2f6fed", fg="#fff", relief="flat",
                  command=lambda: self.finish("ok")).pack(side="right")

        self.root.after(300, lambda: play_cue(question))
        self.root.after(1000, self.tick)
        if timeout and timeout > 0:
            self.root.after(int(timeout * 1000), lambda: self.finish("timeout"))

    # ---- 录音
    def toggle_talk(self):
        if self.proc and self.proc.poll() is None:
            open(self.stop_file, "w").close()
            self.btn_talk.configure(text="识别中…", state="disabled", bg="#3a3d43")
            return
        self.start_record()

    def start_record(self):
        key = load_key()
        if not key:
            self.set_status("缺 QWEN_ASR_API_KEY，先打字吧")
            return
        self.stop_file = tempfile.mktemp(prefix="askme_stop_")
        self.snap = tempfile.mktemp(prefix="askme_snap_", suffix=".jsonl")
        env = dict(os.environ)
        env["QWEN_ASR_API_KEY"] = key
        env["XDG_RUNTIME_DIR"] = env.get("XDG_RUNTIME_DIR", "/run/user/1000")
        env["LD_LIBRARY_PATH"] = ":".join([
            os.path.join(ROOT, "src/qwen-capture/target/release"),
            os.path.join(ROOT, "src/qwen-asr-core/target/abi4/release"),
            env.get("LD_LIBRARY_PATH", ""),
        ]).strip(":")
        self.snap_pub = os.path.join(tempfile.gettempdir(), "askme_last.jsonl")
        self.proc = subprocess.Popen(
            ["/tmp/talk_rec", str(self.max_record), self.stop_file, self.snap_pub, "askme"],
            env=env, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        self.rec_start = time.time()
        self.btn_talk.configure(text="🔴 正在听… 再点一下结束", bg="#9b2c2c")
        self.set_status("已连接云端，开始说吧")
        self.rec_thread = threading.Thread(target=self.wait_rec, daemon=True)
        self.rec_thread.start()

    def wait_rec(self):
        rc = self.proc.wait()
        err = (self.proc.stderr.read() or b"").decode("utf-8", "ignore")[-200:]
        text = parse_snaps(self.snap_pub) if rc in (0, 1) else ""
        self.root.after(0, lambda: self.rec_done(rc, text, err))

    def rec_done(self, rc, text, err):
        self.btn_talk.configure(text="🎤  点一下开始说话", state="normal", bg="#3a3d43")
        if text:
            cur = self.txt.get("1.0", "end").strip()
            self.txt.delete("1.0", "end")
            self.txt.insert("end", (cur + "\n" + text).strip())
            self.set_status("已填入识别结果，可改；确认后点提交")
        elif rc == 3:
            self.set_status("没听到：麦克风未拾音或网络不通（可打字）")
        else:
            self.set_status("这次没识别出内容（可重试或打字）" + (" | " + err if err else ""))

    # ---- 杂项
    def set_status(self, s):
        self.lbl_status.configure(text=s)

    def tick(self):
        if self.proc and self.proc.poll() is None:
            self.set_status("正在听… %d s" % int(time.time() - self.rec_start))
        if not self.done:
            self.root.after(1000, self.tick)

    def finish(self, why):
        if self.done:
            return
        self.done = True
        if self.proc and self.proc.poll() is None:
            try:
                open(self.stop_file, "w").close()
                self.proc.wait(timeout=3)
            except Exception:
                self.proc.kill()
        answer = self.txt.get("1.0", "end").strip()
        if why == "ok":
            with open(self.out_path, "w", encoding="utf-8") as f:
                json.dump({"answer": answer, "via": "gui", "ts": time.time()}, f, ensure_ascii=False)
            self.root.destroy()
            sys.exit(0)
        self.root.destroy()
        sys.exit(3 if why == "timeout" else 2)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--question", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--timeout", type=float, default=120)
    ap.add_argument("--max-record", type=int, default=20)
    ap.add_argument("--voice", default="need_you")
    a = ap.parse_args()
    App(a.question, a.out, a.timeout, a.max_record, a.voice).root.mainloop()


if __name__ == "__main__":
    main()
