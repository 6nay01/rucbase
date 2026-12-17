#!/usr/bin/env python3
"""Convert ASCII punctuation to full-width Chinese punctuation inside the
slide sources.

The pptx skill's pre-compile lint forbids CJK punctuation characters in JS
source, so the converted characters are emitted as \\uXXXX escapes. Only string
literals that contain CJK text are touched; code samples and ASCII-only text
are left untouched.
"""
import pathlib
import re
import sys

CJK = re.compile(r'[\u3000-\u303f\u4e00-\u9fff\uff00-\uffef]')
LITERAL = re.compile(r"'((?:[^'\\\n]|\\.)*)'|\"((?:[^\"\\\n]|\\.)*)\"")

FULL = {',': '\\uff0c', ';': '\\uff1b', ':': '\\uff1a'}
OPEN_P = '\\uff08'
CLOSE_P = '\\uff09'
LQ = '\\u201c'
RQ = '\\u201d'


def is_cjk(ch):
    return bool(ch) and bool(CJK.match(ch))


def next_nonspace(s, i):
    j = i
    while j < len(s) and s[j] == ' ':
        j += 1
    return j


def convert(content):
    """Return the converted literal body."""
    if not CJK.search(content):
        return None

    out = []
    i = 0
    n = len(content)
    while i < n:
        ch = content[i]
        if ch in (',', ';', ':'):
            prev = content[i - 1] if i > 0 else ''
            nxt_i = next_nonspace(content, i + 1)
            nxt = content[nxt_i] if nxt_i < n else ''
            if is_cjk(prev) or (nxt and is_cjk(nxt) and prev and prev != ' '):
                out.append(FULL[ch])
                i += 1
                continue
        if ch == '(':
            close = content.find(')', i + 1)
            if close != -1 and CJK.search(content[i + 1:close]):
                out.append(OPEN_P)
                i += 1
                continue
        if ch == ')':
            open_idx = content.rfind('(', 0, i)
            if open_idx != -1 and CJK.search(content[open_idx + 1:i]):
                out.append(CLOSE_P)
                i += 1
                continue
        out.append(ch)
        i += 1

    res = ''.join(out)

    # Paired ASCII double quotes around Chinese -> typographic quotes.
    if res.count('"') >= 2 and res.count('"') % 2 == 0:
        parts = res.split('"')
        rebuilt = parts[0]
        for idx, seg in enumerate(parts[1:]):
            rebuilt += (LQ if idx % 2 == 0 else RQ) + seg
        res = rebuilt
    return res


def process(path):
    src = path.read_text(encoding='utf-8')
    changed = 0

    def repl(m):
        nonlocal changed
        body = m.group(1) if m.group(1) is not None else m.group(2)
        new = convert(body)
        if new is None or new == body:
            return m.group(0)
        changed += 1
        quote = "'" if m.group(1) is not None else '"'
        return f'{quote}{new}{quote}'

    out = LITERAL.sub(repl, src)
    if out != src:
        path.write_text(out, encoding='utf-8')
    return changed


def main():
    total = 0
    for f in sorted(pathlib.Path(sys.argv[1]).glob('slide-*.js')):
        c = process(f)
        if c:
            print(f'{f.name}: {c} literals converted')
            total += c
    print(f'total literals converted: {total}')


if __name__ == '__main__':
    main()
