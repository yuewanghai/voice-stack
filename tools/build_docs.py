#!/usr/bin/env python3
"""md -> 单页 HTML（无外部依赖，内联样式）。

用法：
    python3 tools/build_docs.py <in.md> <out.html> "<title>" "<subtitle>" "<tag1>" "<tag2>" ...

设计：与项目既有 HTML 文档保持同一视觉语言——hero 渐变 #1f3a6e → #2563d8、
浅色正文卡、等宽代码块、斑马纹表格、右上角锚点目录。
"""
import html
import os
import re
import sys

try:
    import markdown
except ImportError:  # pragma: no cover
    print("需要 python-markdown：pip3 install --user markdown", file=sys.stderr)
    raise

CSS = """
:root{--ink:#16202e;--muted:#5b6b7f;--line:#e3e8ef;--bg:#f6f8fb;--brand:#2563d8;--brand2:#1f3a6e}
*{box-sizing:border-box}
body{margin:0;background:var(--bg);color:var(--ink);font:15px/1.75 -apple-system,"PingFang SC","Noto Sans CJK SC","Microsoft YaHei",sans-serif}
.hero{background:linear-gradient(120deg,#1f3a6e 0%,#2563d8 100%);color:#fff;padding:44px 48px 34px}
.hero h1{margin:0 0 8px;font-size:29px;letter-spacing:.5px;color:#fff}
.hero .sub{opacity:.92;font-size:14px;line-height:1.7;max-width:1000px}
.tags{margin-top:16px}
.tag{display:inline-block;background:rgba(255,255,255,.16);border:1px solid rgba(255,255,255,.32);
     border-radius:999px;padding:3px 12px;margin:0 8px 6px 0;font-size:12px;letter-spacing:.3px}
.wrap{max-width:1180px;margin:0 auto;padding:26px 24px 80px}
.card{background:#fff;border:1px solid var(--line);border-radius:14px;padding:8px 34px 34px;
      box-shadow:0 1px 2px rgba(16,24,40,.04),0 12px 30px -18px rgba(16,24,40,.18)}
h1,h2,h3,h4{line-height:1.35;color:var(--brand2)}
h1{font-size:25px;margin:34px 0 14px;padding-top:8px}
h2{font-size:21px;margin:36px 0 12px;padding-bottom:8px;border-bottom:1px solid var(--line)}
h3{font-size:17px;margin:26px 0 8px}
h4{font-size:15px;margin:20px 0 6px;color:#2b3b52}
p{margin:10px 0}
a{color:var(--brand);text-decoration:none}
a:hover{text-decoration:underline}
code{background:#eef2f8;border:1px solid #e0e7f2;border-radius:5px;padding:1px 5px;
     font:13px/1.5 "JetBrains Mono","SFMono-Regular",Consolas,monospace}
pre{background:#0f172a;color:#e6edf7;border-radius:10px;padding:16px 18px;overflow:auto;font-size:12.5px;line-height:1.65}
pre code{background:none;border:0;color:inherit;padding:0}
blockquote{margin:14px 0;padding:10px 16px;background:#f2f6fd;border-left:3px solid var(--brand);color:#33465f;border-radius:0 8px 8px 0}
blockquote p{margin:4px 0}
table{border-collapse:collapse;width:100%;margin:14px 0;font-size:13.5px}
th,td{border:1px solid var(--line);padding:8px 10px;vertical-align:top;text-align:left}
th{background:#eef3fb;color:#25364f;font-weight:600;white-space:nowrap}
tbody tr:nth-child(even){background:#fafbfe}
ul,ol{padding-left:24px;margin:10px 0}
li{margin:4px 0}
hr{border:0;border-top:1px solid var(--line);margin:26px 0}
.meta{color:var(--muted);font-size:12.5px;margin-top:14px}
figure.fig{margin:18px 0;padding:10px;background:#fbfcff;border:1px solid var(--line);border-radius:10px;overflow:auto}
figure.fig svg{max-width:100%;height:auto;display:block;margin:0 auto}
@media (max-width:720px){.hero{padding:30px 22px}.card{padding:6px 18px 24px}}
"""

TAG_COLORS = ["#2563d8", "#0f766e", "#a855f7", "#c2410c", "#0e7490"]


def render(md_text: str) -> str:
    return markdown.markdown(
        md_text,
        extensions=["tables", "fenced_code", "sane_lists", "attr_list", "toc"],
        output_format="html5",
    )


def inline_svgs(body: str, base_dir: str) -> str:
    """把 <img src="diagrams/x.svg"> 换成内联 SVG，保证单文件自包含（离线可看）。"""
    pattern = re.compile(r'<img[^>]*src="([^"]+\.svg)"[^>]*/?>')

    def repl(m):
        rel = m.group(1)
        path = os.path.join(base_dir, rel)
        if not os.path.isfile(path):
            return m.group(0)
        svg = open(path, encoding="utf-8").read()
        svg = re.sub(r"<\?xml[^>]*\?>\s*", "", svg)
        return f'<figure class="fig">{svg}</figure>'

    return pattern.sub(repl, body)


def build(src, dst, title, subtitle, tags):
    md_text = open(src, encoding="utf-8").read()
    md_text = re.sub(r"^---\s*\n.*?\n---\s*\n", "", md_text, count=1, flags=re.S)
    body = render(md_text)
    body = inline_svgs(body, os.path.dirname(os.path.abspath(src)))
    tag_html = "".join(f'<span class="tag">{html.escape(t)}</span>' for t in tags)
    page = f"""<!DOCTYPE html>
<html lang="zh-CN"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>{html.escape(title)}</title>
<style>{CSS}</style></head><body>
<header class="hero">
  <h1>{html.escape(title)}</h1>
  <div class="sub">{html.escape(subtitle)}</div>
  <div class="tags">{tag_html}</div>
</header>
<main class="wrap"><section class="card">
{body}
</section></main></body></html>
"""
    open(dst, "w", encoding="utf-8").write(page)
    print(f"{dst}  {len(page)/1024:.1f} KB")


if __name__ == "__main__":
    if len(sys.argv) < 5:
        print(__doc__)
        sys.exit(1)
    build(sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4], sys.argv[5:])
