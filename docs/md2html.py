#!/usr/bin/env python3
"""把 docs/index模块函数总结.md 转换为同内容的自包含 HTML。

用法: python3 docs/md2html.py <input.md> <output.html>
"""
import html
import re
import sys
from pathlib import Path

from markdown_it import MarkdownIt

CSS = """
:root {
  --bg: #ffffff;
  --bg-soft: #f6f8fa;
  --border: #d0d7de;
  --text: #1f2328;
  --text-soft: #59636e;
  --accent: #0969da;
  --todo: #bc4c00;
  --todo-bg: #fff1e5;
  --fw: #8250df;
  --code-bg: #f6f8fa;
  --shadow: 0 1px 3px rgba(0,0,0,.06);
}
@media (prefers-color-scheme: dark) {
  :root {
    --bg: #0d1117;
    --bg-soft: #161b22;
    --border: #30363d;
    --text: #e6edf3;
    --text-soft: #9198a1;
    --accent: #58a6ff;
    --todo: #ffa657;
    --todo-bg: #2b1d10;
    --fw: #d2a8ff;
    --code-bg: #161b22;
    --shadow: 0 1px 3px rgba(0,0,0,.4);
  }
}
* { box-sizing: border-box; }
html { scroll-behavior: smooth; scroll-padding-top: 1.5rem; }
body {
  margin: 0;
  background: var(--bg);
  color: var(--text);
  font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", "Noto Sans CJK SC",
               "Source Han Sans SC", "PingFang SC", "Microsoft YaHei", Helvetica, Arial, sans-serif;
  font-size: 15px;
  line-height: 1.75;
}
.layout { display: flex; max-width: 1440px; margin: 0 auto; gap: 2rem; padding: 0 1.5rem; }

/* ---- 目录侧栏 ---- */
.toc {
  position: sticky; top: 0; align-self: flex-start;
  width: 270px; flex: 0 0 270px;
  max-height: 100vh; overflow-y: auto;
  padding: 1.75rem 0 2rem;
  border-right: 1px solid var(--border);
}
.toc h2 {
  font-size: .78rem; text-transform: uppercase; letter-spacing: .08em;
  color: var(--text-soft); margin: 0 0 .6rem; font-weight: 600;
}
.toc ol { list-style: none; margin: 0; padding: 0; counter-reset: toc; }
.toc ol li { counter-increment: toc; }
.toc ol ol { counter-reset: toc2; margin-left: .9rem; border-left: 1px solid var(--border); padding-left: .6rem; }
.toc ol ol li { counter-increment: toc2; }
.toc a {
  display: block; padding: .22rem 0; color: var(--text-soft);
  text-decoration: none; font-size: .86rem; line-height: 1.5;
}
.toc a:hover { color: var(--accent); }
.toc a.lv2 { font-weight: 600; color: var(--text); }
.toc a.lv3 { padding-left: .9rem; font-size: .82rem; }
.toc a.lv4 { padding-left: 1.8rem; font-size: .8rem; }

/* ---- 正文 ---- */
main { flex: 1 1 auto; min-width: 0; padding: 2rem 0 5rem; }
h1, h2, h3, h4 { line-height: 1.35; scroll-margin-top: 1.5rem; }
h1 {
  font-size: 1.9rem; margin: 0 0 1.2rem;
  padding-bottom: .55rem; border-bottom: 1px solid var(--border);
}
h2 {
  font-size: 1.45rem; margin: 2.6rem 0 1rem;
  padding-bottom: .4rem; border-bottom: 1px solid var(--border);
}
h3 { font-size: 1.13rem; margin: 1.9rem 0 .75rem; }
h4 { font-size: 1rem; margin: 1.4rem 0 .6rem; }
p { margin: .7rem 0; }
a { color: var(--accent); }
strong { font-weight: 650; }

/* ---- 代码 ---- */
code {
  background: var(--code-bg); border: 1px solid var(--border); border-radius: 5px;
  padding: .1em .38em; font-size: .86em;
  font-family: ui-monospace, SFMono-Regular, "SF Mono", Menlo, Consolas,
               "Liberation Mono", "Noto Sans Mono CJK SC", monospace;
  white-space: nowrap;
}
pre {
  background: var(--code-bg); border: 1px solid var(--border); border-radius: 8px;
  padding: 1rem 1.1rem; overflow-x: auto; box-shadow: var(--shadow); line-height: 1.5;
}
pre code {
  background: none; border: none; padding: 0; white-space: pre; font-size: .84rem;
}

/* ---- 表格 ---- */
table {
  border-collapse: separate; border-spacing: 0; width: 100%; margin: 1rem 0;
  font-size: .88rem; border: 1px solid var(--border); border-radius: 8px; overflow: hidden;
}
thead th {
  background: var(--bg-soft); text-align: left; font-weight: 600;
  padding: .55rem .75rem; border-bottom: 1px solid var(--border); white-space: nowrap;
}
tbody td { padding: .5rem .75rem; border-bottom: 1px solid var(--border); vertical-align: top; }
tbody tr:last-child td { border-bottom: none; }
tbody tr:nth-child(even) { background: color-mix(in srgb, var(--bg-soft) 45%, transparent); }
td code { white-space: normal; word-break: break-word; }

/* ---- 引用块 ---- */
blockquote {
  margin: 1rem 0; padding: .7rem 1rem; color: var(--text-soft);
  background: var(--bg-soft); border-left: 4px solid var(--accent);
  border-radius: 0 6px 6px 0;
}
blockquote p { margin: .35rem 0; }

/* ---- 徽章 ---- */
.badge {
  display: inline-block; padding: .05em .5em; border-radius: 999px;
  font-size: .78em; font-weight: 600; border: 1px solid transparent; white-space: nowrap;
}
.badge.todo { color: var(--todo); background: var(--todo-bg); border-color: currentColor; }
.badge.fw { color: var(--fw); background: color-mix(in srgb, var(--fw) 14%, transparent); border-color: currentColor; }

ul, ol { padding-left: 1.6rem; }
li { margin: .3rem 0; }
hr { border: none; border-top: 1px solid var(--border); margin: 2.2rem 0; }

@media (max-width: 1000px) {
  .layout { flex-direction: column; gap: 0; }
  .toc { position: static; width: auto; flex: none; max-height: none;
         border-right: none; border-bottom: 1px solid var(--border); padding: 1.25rem 0; }
  main { padding-top: 1rem; }
}
@media print {
  .toc { display: none; }
  body { font-size: 11pt; }
  h2, h3 { break-after: avoid; }
  table, pre, blockquote { break-inside: avoid; }
}
"""

HEADER = """<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>{title}</title>
<style>{css}</style>
</head>
<body>
<div class="layout">
<nav class="toc" aria-label="目录">
<h2>目录</h2>
{toc}
</nav>
<main>
{body}
</main>
</div>
</body>
</html>
"""


def slug(text, used):
    """生成稳定且唯一的锚点 id。"""
    s = re.sub(r"<[^>]+>", "", text).strip().lower()
    s = re.sub(r"[^\w一-鿿]+", "-", s).strip("-")
    if not s:
        s = "sec"
    base, i = s, 2
    while s in used:
        s = f"{base}-{i}"
        i += 1
    used.add(s)
    return s


def build_toc(tokens, md):
    """从 token 流提取 h1~h4 生成目录。"""
    items = []
    used = set()
    for i, tok in enumerate(tokens):
        if tok.type != "heading_open":
            continue
        level = int(tok.tag[1])
        # heading_open 的下一个 token 才是对应的 inline token；
        # tok.map[0] 是行号，不能当作 token 下标使用。
        inline = tokens[i + 1]
        label_html = md.renderInline(inline.content)
        plain = re.sub(r"<[^>]+>", "", label_html).strip()
        anchor = slug(plain, used)
        # id 必须挂在 heading_open 上，挂在 inline 上时含子元素的标题会丢失锚点
        tok.attrSet("id", anchor)
        items.append((level, label_html, anchor))

    # 按标题层级输出嵌套 <ol>，每个 <li> 都必须显式闭合
    out = []
    stack = []  # 当前已打开的层级
    for level, label_html, anchor in items:
        while stack and stack[-1] >= level:
            out.append("</li></ol>")
            stack.pop()
        if not stack or stack[-1] < level:
            out.append("<ol>")
            stack.append(level)
        cls = f"lv{level}" if level <= 3 else "lv4"
        out.append(f'<li><a class="{cls}" href="#{anchor}">{label_html}</a>')
    while stack:
        out.append("</li></ol>")
        stack.pop()
    return "".join(out)


def badge_repl(text):
    text = re.sub(r"<strong>\[Todo\]</strong>",
                  '<span class="badge todo">[Todo]</span>', text)
    text = re.sub(r"<strong>\[框架\]</strong>",
                  '<span class="badge fw">[框架]</span>', text)
    return text


def main():
    src = Path(sys.argv[1])
    dst = Path(sys.argv[2])
    md_text = src.read_text(encoding="utf-8")

    md = MarkdownIt("commonmark").enable(["table", "strikethrough", "linkify"])
    tokens = md.parse(md_text)
    toc = build_toc(tokens, md)
    body = md.renderer.render(tokens, md.options, {})
    body = badge_repl(body)

    title = re.search(r"^#\s+(.*)$", md_text, re.M)
    title = title.group(1) if title else src.stem

    dst.write_text(
        HEADER.format(title=html.escape(title), css=CSS, toc=toc, body=body),
        encoding="utf-8",
    )
    print(f"wrote {dst} ({dst.stat().st_size} bytes)")


if __name__ == "__main__":
    main()
