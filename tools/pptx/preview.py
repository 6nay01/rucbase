#!/usr/bin/env python3
"""Approximate PPTX -> PNG renderer + text-overflow detector.

No LibreOffice is available in this environment, so this renders each slide
from the PPTX package directly: shapes are drawn as filled rectangles, pictures
are pasted, and text is laid out with real font metrics so that wrapping and
overflow can be inspected. Overflowing text frames are outlined in red and
reported.
"""
import json
import os
import sys

from PIL import Image, ImageDraw, ImageFont
from pptx import Presentation
from pptx.util import Emu

SCALE = 150  # px per inch
NS = {
    'a': 'http://schemas.openxmlformats.org/drawingml/2006/main',
}

CJK = '/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc'
CJK_BOLD = '/usr/share/fonts/opentype/noto/NotoSansCJK-Bold.ttc'
MONO = '/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf'
MONO_BOLD = '/usr/share/fonts/truetype/dejavu/DejaVuSansMono-Bold.ttf'
SANS = '/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf'
SANS_BOLD = '/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf'

_font_cache = {}


def get_font(name, size_px, bold):
    key = (name, size_px, bold)
    if key in _font_cache:
        return _font_cache[key]
    n = (name or '').lower()
    if 'consolas' in n or 'mono' in n or 'courier' in n:
        path = MONO_BOLD if bold else MONO
    elif 'arial' in n or 'helvetica' in n:
        path = SANS_BOLD if bold else SANS
    else:
        path = CJK_BOLD if bold else CJK
    f = ImageFont.truetype(path, size_px)
    _font_cache[key] = f
    return f


def emu_px(v):
    return int(round(Emu(v).inches * SCALE))


def rgb_of(color_obj, default=None):
    try:
        if color_obj is None:
            return default
        r, g, b = color_obj.rgb
        return (r, g, b)
    except Exception:
        return default


def shape_fill(sp):
    """Return (rgb, alpha) of a solid fill, or (None, None)."""
    try:
        spPr = sp._element.spPr
    except Exception:
        return None, None
    if spPr is None:
        return None, None
    solid = spPr.find('a:solidFill', NS)
    if solid is None:
        return None, None
    srgb = solid.find('a:srgbClr', NS)
    if srgb is None:
        return None, None
    val = srgb.get('val')
    alpha = 255
    ael = srgb.find('a:alpha', NS)
    if ael is not None:
        alpha = int(round(int(ael.get('val')) / 100000.0 * 255))
    try:
        return (int(val[0:2], 16), int(val[2:4], 16), int(val[4:6], 16)), alpha
    except Exception:
        return None, None


def shape_line(sp):
    try:
        spPr = sp._element.spPr
        ln = spPr.find('a:ln', NS)
        if ln is None:
            return None, 0
        solid = ln.find('a:solidFill', NS)
        if solid is None:
            return None, 0
        srgb = solid.find('a:srgbClr', NS)
        if srgb is None:
            return None, 0
        val = srgb.get('val')
        w = ln.get('w')
        wpx = max(1, int(round(int(w) / 12700.0 * SCALE / 72.0))) if w else 1
        return (int(val[0:2], 16), int(val[2:4], 16), int(val[4:6], 16)), wpx
    except Exception:
        return None, 0


def para_runs(p):
    out = []
    for r in p.runs:
        sz = r.font.size.pt if r.font.size else 12
        bold = bool(r.font.bold)
        color = rgb_of(r.font.color, (0, 0, 0))
        out.append({
            'text': r.text,
            'size': sz,
            'bold': bold,
            'color': color,
            'name': r.font.name or 'Microsoft YaHei',
        })
    return out


def is_bullet(p):
    try:
        pPr = p._p.find('a:pPr', NS)
        return pPr is not None and pPr.find('a:buChar', NS) is not None
    except Exception:
        return False


def align_of(p):
    pPr = p._p.find('a:pPr', NS)
    if pPr is not None and pPr.get('algn'):
        return pPr.get('algn')
    return None


def is_cjk(ch):
    """True for characters that may break a line on their own (CJK ideographs,
    kana, CJK punctuation and full-width forms)."""
    cp = ord(ch)
    return (
        0x2E80 <= cp <= 0x9FFF      # radicals, kana, CJK ideographs
        or 0xAC00 <= cp <= 0xD7AF   # hangul syllables
        or 0xF900 <= cp <= 0xFAFF   # CJK compatibility ideographs
        or 0xFE30 <= cp <= 0xFE4F   # CJK compatibility forms
        or 0xFF00 <= cp <= 0xFF60   # full-width forms
        or 0xFFE0 <= cp <= 0xFFE6
        or cp in (0x2018, 0x2019, 0x201C, 0x201D, 0x2014, 0x2026)
    )


def wrap_runs(draw, runs, max_w):
    """Greedy word/char wrap across runs. Returns list of lines; each line is a
    list of (text, run) pieces.

    CJK characters are emitted as individual break opportunities, matching how
    PowerPoint wraps Chinese text; latin runs break on spaces.
    """
    lines = []
    cur = []
    cur_w = 0
    for run in runs:
        font = get_font(run['name'], max(6, int(round(run['size'] * SCALE / 72.0))), run['bold'])
        # Split keeping spaces attached to the preceding token.
        tokens = []
        buf = ''
        for ch in run['text']:
            if ch == '\n':
                if buf:
                    tokens.append(buf)
                    buf = ''
                tokens.append('\n')
            elif ch == ' ':
                buf += ch
                tokens.append(buf)
                buf = ''
            elif is_cjk(ch):
                if buf:
                    tokens.append(buf)
                    buf = ''
                tokens.append(ch)
            else:
                buf += ch
        if buf:
            tokens.append(buf)
        for tok in tokens:
            if tok == '\n':
                lines.append(cur)
                cur = []
                cur_w = 0
                continue
            tw = draw.textlength(tok, font=font)
            if cur and cur_w + tw > max_w:
                lines.append(cur)
                cur = []
                cur_w = 0
                if tok.strip() == '':
                    continue
            cur.append((tok, run, font))
            cur_w += tw
    if cur:
        lines.append(cur)
    return lines


def render_table(sp, img, draw, x, y, w, h):
    tbl = sp.table
    nrows = len(tbl.rows)
    ncols = len(tbl.columns)
    col_w = [emu_px(c.width) for c in tbl.columns]
    row_h = emu_px(tbl.rows[0].height)
    for ri in range(nrows):
        cy = y + ri * row_h
        for ci in range(ncols):
            cell = tbl.cell(ri, ci)
            cx = x + sum(col_w[:ci])
            fill = None
            try:
                fc = cell.fill
                if fc.type is not None and fc.type == 1:
                    fill = tuple(fc.fore_color.rgb)
            except Exception:
                pass
            if fill:
                draw.rectangle([cx, cy, cx + col_w[ci], cy + row_h], fill=fill)
            draw.rectangle(
                [cx, cy, cx + col_w[ci], cy + row_h], outline=(212, 212, 212), width=1
            )
            txt = cell.text
            if not txt.strip():
                continue
            para = cell.text_frame.paragraphs[0]
            runs = para_runs(para)
            if not runs:
                continue
            al = align_of(para)
            fs = max(6, int(round(runs[0]['size'] * SCALE / 72.0)))
            font = get_font(runs[0]['name'], fs, runs[0]['bold'])
            tw = draw.textlength(txt, font=font)
            if al == 'ctr':
                tx = cx + (col_w[ci] - tw) / 2
            elif al == 'r':
                tx = cx + col_w[ci] - tw - 4
            else:
                tx = cx + 4
            draw.text((tx, cy + (row_h - fs) / 2 - 1), txt, font=font, fill=runs[0]['color'] or (0, 0, 0))


def render_chart(sp, img, draw, x, y, w, h):
    chart = sp.chart
    plot = chart.plots[0]
    cats = [str(c) for c in plot.categories]
    series = [(s.name, list(s.values)) for s in plot.series]
    if not cats or not series:
        return
    draw.rectangle([x, y, x + w, y + h], outline=(229, 229, 229), width=1)
    title = ''
    try:
        if chart.has_title:
            title = chart.chart_title.text_frame.text
    except Exception:
        pass
    if title:
        f = get_font('Microsoft YaHei', 12, True)
        draw.text((x + 6, y + 4), title, font=f, fill=(38, 70, 83))
    colors = [(42, 157, 143), (231, 111, 81), (233, 196, 106), (38, 70, 83)]
    plot_top = y + 26
    plot_bot = y + h - 26
    plot_h = max(10, plot_bot - plot_top)
    vmax = max((v or 0) for _n, vals in series for v in vals) or 1
    n = len(cats)
    grouped = len(series) > 1
    slot = w / n
    for si, (name, vals) in enumerate(series):
        for ci, v in enumerate(vals):
            if v is None:
                continue
            bh = plot_h * (v / vmax)
            if grouped:
                bw = slot * 0.72 / len(series)
                bx = x + slot * ci + slot * 0.14 + bw * si
            else:
                bw = slot * 0.52
                bx = x + slot * ci + (slot - bw) / 2
            draw.rectangle([bx, plot_bot - bh, bx + bw, plot_bot], fill=colors[si % len(colors)])
    f = get_font('Microsoft YaHei', 9, False)
    for ci, cat in enumerate(cats):
        tw = draw.textlength(cat, font=f)
        draw.text((x + slot * ci + (slot - tw) / 2, plot_bot + 4), cat, font=f, fill=(115, 115, 115))
    if len(series) > 1:
        lf = get_font('Microsoft YaHei', 9, False)
        lx = x + 8
        for si, (name, _v) in enumerate(series):
            draw.rectangle([lx, y + h - 16, lx + 9, y + h - 7], fill=colors[si % len(colors)])
            draw.text((lx + 13, y + h - 18), str(name), font=lf, fill=(115, 115, 115))
            lx += 20 + draw.textlength(str(name), font=lf)


def render_slide(slide, idx, outdir, report):
    W = emu_px(presentation.slide_width)
    H = emu_px(presentation.slide_height)
    bg = (255, 255, 255)
    try:
        bgc = slide.background.fill.fore_color.rgb
        bg = (bgc[0], bgc[1], bgc[2])
    except Exception:
        pass
    img = Image.new('RGB', (W, H), bg)
    draw = ImageDraw.Draw(img)

    for sp in slide.shapes:
        try:
            x, y = emu_px(sp.left), emu_px(sp.top)
            w, h = emu_px(sp.width), emu_px(sp.height)
        except Exception:
            continue

        if sp.shape_type == 13 or sp.__class__.__name__ == 'Picture':
            try:
                blob = sp.image.blob
                import io
                pim = Image.open(io.BytesIO(blob)).convert('RGBA')
                pim = pim.resize((max(1, w), max(1, h)))
                img.paste(pim, (x, y), pim)
            except Exception:
                draw.rectangle([x, y, x + w, y + h], outline=(200, 0, 0), width=2)
            continue

        if getattr(sp, 'has_table', False):
            try:
                render_table(sp, img, draw, x, y, w, h)
            except Exception as exc:
                report.append({'slide': idx, 'shape': 'table', 'text': f'render error {exc}'})
            continue

        if getattr(sp, 'has_chart', False):
            try:
                render_chart(sp, img, draw, x, y, w, h)
            except Exception as exc:
                report.append({'slide': idx, 'shape': 'chart', 'text': f'render error {exc}'})
            continue

        fill, alpha = shape_fill(sp)
        if fill is not None:
            overlay = Image.new('RGBA', img.size, (0, 0, 0, 0))
            od = ImageDraw.Draw(overlay)
            od.rectangle([x, y, x + w, y + h], fill=fill + (alpha,))
            img = Image.alpha_composite(img.convert('RGBA'), overlay).convert('RGB')
            draw = ImageDraw.Draw(img)

        lc, lw = shape_line(sp)
        if lc is not None and lw > 0:
            draw.rectangle([x, y, x + w, y + h], outline=lc, width=lw)

        if not sp.has_text_frame:
            continue
        tf = sp.text_frame
        text = tf.text
        if not text.strip():
            continue

        # Body inset (pptxgenjs default margin ~0.1in -> 0.05in each side)
        inset = 4
        avail_w = max(4, w - 2 * inset)

        total_h = 0
        blocks = []
        for p in tf.paragraphs:
            runs = para_runs(p)
            if not runs:
                blocks.append(([], 0, None, 8))
                total_h += 8
                continue
            max_size = max(r['size'] for r in runs)
            lh = max_size * SCALE / 72.0 * 1.28
            lines = wrap_runs(draw, runs, avail_w)
            al = align_of(p)
            blocks.append((lines, lh, al, lh))
            total_h += lh * len(lines)

        valign = (tf.vertical_anchor)
        va = str(valign) if valign is not None else 'TOP'
        if 'MIDDLE' in va:
            ty = y + (h - total_h) // 2
        elif 'BOTTOM' in va:
            ty = y + h - total_h
        else:
            ty = y + inset

        if total_h > h + 3:
            report.append({
                'slide': idx,
                'shape': sp.name,
                'text': text[:70].replace('\n', ' '),
                'box_h_in': round(h / SCALE, 3),
                'need_h_in': round(total_h / SCALE, 3),
            })
            draw.rectangle([x, y, x + w, y + h], outline=(220, 0, 0), width=3)

        for lines, lh, al, _ in blocks:
            for line in lines:
                if line:
                    lw_px = sum(draw.textlength(t, font=f) for t, _r, f in line)
                    if al == 'ctr':
                        cx = x + (w - lw_px) / 2
                    elif al == 'r':
                        cx = x + w - lw_px - inset
                    else:
                        cx = x + inset
                    base = max(f.size for _t, _r, f in line)
                    for t, r, f in line:
                        oy = ty + (base - f.size) * 0.6
                        draw.text((cx, oy), t, font=f, fill=r['color'] or (0, 0, 0))
                        cx += draw.textlength(t, font=f)
                ty += lh

    out = os.path.join(outdir, f'slide-{idx:02d}.png')
    img.save(out)
    return out


def main():
    pptx_path = sys.argv[1]
    outdir = sys.argv[2] if len(sys.argv) > 2 else 'previews'
    os.makedirs(outdir, exist_ok=True)
    global presentation
    presentation = Presentation(pptx_path)
    report = []
    for i, slide in enumerate(presentation.slides, start=1):
        render_slide(slide, i, outdir, report)
    print(f'rendered {len(presentation.slides.__iter__.__self__._sldIdLst)} slides -> {outdir}')
    if report:
        print(f'\nOVERFLOW ({len(report)}):')
        for r in report:
            print(f"  slide {r['slide']:>2}  {r['shape'][:26]:<26} box={r['box_h_in']}in need={r['need_h_in']}in  {r['text']}")
    else:
        print('\nNo text overflow detected.')
    with open(os.path.join(outdir, 'overflow.json'), 'w') as f:
        json.dump(report, f, indent=2, ensure_ascii=False)


if __name__ == '__main__':
    main()
