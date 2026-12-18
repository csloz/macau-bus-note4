#!/usr/bin/env python3
"""Generate LVGL 9 fmt_txt fonts (bpp=1) for the NOTE4 bus board.

Sources (no external tools, no BDF needed):
  * components/hearth_gfx/font/zectrix_ascii_font_8x16.h — proportional
    8x16 ASCII (TRMNL16-derived), uint16 rows, bit 15 = column 0, plus a
    per-glyph width table. Emitted as font_asc16 (1x), font_asc32 (2x),
    font_asc48 (3x) — each source pixel becomes a scale x scale block.
  * main/u8g2_font_macau.c — the u8g2 fntpgm blob of the WenQuanYi 12 px
    subset (decimal bytes). Glyphs carry W/H/XOFF/YOFF/DX headers + RLE run
    pairs, decoded exactly like main/u8g2_font.cc does at runtime. Emitted
    as font_cjk12 (ASCII + the CJK subset used by stop names).

Output: main/font_asc{16,32,48}.c, main/font_cjk12.c, main/lvgl_fonts.h.

Format mirrors lv_font_conv: glyph_bitmap blob (MSB-first rows, ceil(w/8)
stride), glyph_dsc[] with dummy entry 0, cmaps (FORMAT0_TINY for contiguous
ASCII, SPARSE_TINY for the CJK set), bpp=1.

Baseline contract: base_line = 0 for every font, so LVGL's placement
(box_top = line_top + (line_height - base_line) - box_h - ofs_y) reduces to
line_top + line_height - box_h - ofs_y. ASCII glyphs use full-line boxes
(box_h == line_height, ofs_y == 0) -> box_top == line_top. font_cjk12 keeps
the canvas row geometry: ofs_y = 12 - h - y_off puts each glyph top at its
source y_off, pixel-identical to today's canvas rows.

Validation (built in): round-trips every generated glyph bitmap against the
source grid and checks stop-name codepoint coverage. Exit 1 on any failure.
Run: python3 tools/gen_lvgl_font.py
"""

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

# --------------------------------------------------------------------------
# Bit reader (LSB-first within byte, like u8g2's BitReader)
# --------------------------------------------------------------------------


class BitReader:
    def __init__(self, data, pos):
        self.d = data
        self.p = pos
        self.bit = 0

    def u(self, n):
        v = self.d[self.p] >> self.bit
        bp = self.bit + n
        if bp >= 8:
            self.p += 1
            v |= self.d[self.p] << (8 - self.bit)
            bp -= 8
        self.bit = bp
        return v & ((1 << n) - 1)

    def s(self, n):
        return self.u(n) - (1 << (n - 1))


# --------------------------------------------------------------------------
# Source 1: ASCII 8x16 header
# --------------------------------------------------------------------------


def parse_ascii_header():
    text = (ROOT / "components/hearth_gfx/font/zectrix_ascii_font_8x16.h").read_text()
    m = re.search(r"kZectrixAsciiFont8x16\[95\]\[16\]\s*=\s*\{(.*?)\};", text, re.S)
    rows = []
    for line in m.group(1).splitlines():
        line = line.split("//")[0]
        vals = re.findall(r"0x[0-9a-fA-F]{1,4}", line)
        if len(vals) == 16:
            rows.append([int(v, 16) for v in vals])
    assert len(rows) == 95 and all(len(r) == 16 for r in rows), "ascii rows"
    m = re.search(r"kZectrixAsciiFontWidths\[95\]\s*=\s*\{(.*?)\};", text, re.S)
    widths = [int(v) for v in re.findall(r"\d+", m.group(1))]
    assert len(widths) == 95, "ascii widths"
    return rows, widths


def ascii_glyph(rows, widths, i, scale):
    """Source glyph i -> (w, h, packed bytes, adv)."""
    gw = widths[i]
    w = gw * scale
    h = 16 * scale
    stride = (w + 7) // 8
    data = bytearray(h * stride)
    for row in range(16):
        for col in range(gw):
            if rows[i][row] & (1 << (15 - col)):
                for dy in range(scale):
                    for dx in range(scale):
                        x = col * scale + dx
                        y = row * scale + dy
                        data[y * stride + (x >> 3)] |= 1 << (7 - (x & 7))
    return w, h, bytes(data), gw * scale


# --------------------------------------------------------------------------
# Source 3: TTF via Pillow — modern sans-serif UI fonts
# --------------------------------------------------------------------------

TTF_CANDIDATES = [
    # (path, weight-axis value, or None for static fonts)
    ("/mnt/c/Windows/Fonts/NotoSansSC-VF.ttf", 400),
    ("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", None),
]
UI_SIZES = [("font_ui12", 12), ("font_ui16", 16), ("font_ui24", 24),
            ("font_ui48", 48), ("font_ui88", 88)]
# Large fonts get 4bpp antialiased glyphs (16 coverage levels, MSB-first,
# ceil(w*4/8) bytes/row) so the card's gray4 mode can render smooth edges;
# small fonts stay 1bpp (they look best binary at that size).
UI_BPP = {"font_ui48": 4, "font_ui88": 4}
# Symbols used by the redesigned settings UI: · • › ← ▼ (dropdown caret).
# Symbols the source renders as .notdef are dropped automatically.
UI_SYMBOLS = [0x00B7, 0x2022, 0x203A, 0x2190, 0x25BC]


def load_ui_font(size):
    from PIL import ImageFont
    for path, weight in TTF_CANDIDATES:
        if not Path(path).exists():
            continue
        f = ImageFont.truetype(path, size)
        if weight is not None:
            try:
                f.set_variation_by_axes([weight])  # VF default may be Thin!
            except Exception:
                pass  # static instance close enough
        return f, Path(path).name
    raise SystemExit("gen_lvgl_font: no TTF source found for UI fonts")


def _ink_bbox(img):
    raw = img.tobytes()
    w, h = img.size
    pts = [(x, y) for y in range(h) for x in range(w) if raw[y * w + x] == 0]
    if not pts:
        return None
    xs = [p[0] for p in pts]
    ys = [p[1] for p in pts]
    return min(xs), min(ys), max(xs), max(ys)


def ttf_glyph(font, cp, lh, bpp=1):
    """Render one codepoint in the full-line-box convention: the box
    spans the whole line (box_h == lh, ofs_y == 0) so LVGL places box_top at
    the line top; horizontally cropped to the ink with ofs_x = left bearing.
    Baseline-anchored rendering keeps baselines consistent across glyphs.
    bpp=1: binary ink (threshold 128). bpp=4: antialiased — glyph value is
    the ink coverage 0..15 (PIL renders grayscale), MSB-first 4-bit slots,
    stride = ceil(w*4/8). Returns (w, h, x_off, ofs_y, adv, data);
    empty glyph -> (0, 0, 0, 0, adv)."""
    from PIL import Image, ImageDraw
    ch = chr(cp)
    asc, _desc = font.getmetrics()
    adv = max(1, int(round(font.getlength(ch))))
    pad = 4
    img = Image.new("L", (adv + 2 * pad, lh + 2 * pad), 255)
    d = ImageDraw.Draw(img)
    d.text((pad, asc + pad), ch, font=font, fill=0, anchor="ls")
    if bpp == 1:
        img = img.point(lambda p: 0 if p < 128 else 255)
        bbox = _ink_bbox(img)
    else:
        # AA box spans every pixel with any ink (px < 255) so the halo is
        # not clipped; values come from the un-thresholded image.
        bbox = _ink_bbox(img.point(lambda p: 0 if p < 255 else 255))
    if bbox is None:
        return (0, 0, 0, 0, adv, b"")
    l, _t, r, _b = bbox
    x0 = l
    x1 = r + 1
    w = x1 - x0
    stride = (w + 7) // 8 if bpp == 1 else (w * bpp + 7) // 8
    data = bytearray(stride * lh)
    raw = img.tobytes()
    W = img.size[0]
    for yy in range(lh):
        cy = pad + yy  # line top sits at canvas y=pad (baseline at asc+pad)
        if cy >= img.size[1]:
            break
        row = yy * stride
        for xx in range(x0, x1):
            px = raw[cy * W + xx]
            if bpp == 1:
                if px == 0:
                    data[row + ((xx - x0) >> 3)] |= 1 << (7 - ((xx - x0) & 7))
            else:
                v = (255 - px) >> (8 - bpp)  # coverage 0..2^bpp-1
                if v:
                    bitpos = (xx - x0) * bpp
                    data[row + (bitpos >> 3)] |= v << (bpp - (bitpos & 7))
    return (w, lh, l - pad, 0, adv, bytes(data))


def ttf_metrics(font, lh):
    """(cap_height, x_height) measured from rendered H / x."""
    asc, _desc = font.getmetrics()
    from PIL import Image, ImageDraw

    def ink_top(ch):
        img = Image.new("L", (64, lh + 8), 255)
        d = ImageDraw.Draw(img)
        d.text((8, asc + 4), ch, font=font, fill=0, anchor="ls")
        img = img.point(lambda p: 0 if p < 128 else 255)
        bb = _ink_bbox(img)
        if bb is None:
            return None
        return bb[1] - 4

    cap_t = ink_top("H")
    x_t = ink_top("x")
    cap = asc - cap_t if cap_t is not None else (asc * 3) // 4
    xh = asc - x_t if x_t is not None else asc // 2
    return cap, xh


# --------------------------------------------------------------------------
# Source 2: u8g2 fntpgm blob (decimal bytes)
# --------------------------------------------------------------------------


def parse_u8g2_blob():
    src = (ROOT / "main/u8g2_font_macau.c").read_text()
    body = re.search(r"u8g2_font_wqy12_t_macau\[[0-9]+\]\s*=\s*\{(.*?)\};",
                     src, re.S).group(1)
    blob = bytes(int(v) for v in re.findall(r"\d+", body))
    assert len(blob) > 10000, "blob too small"

    # GlyphPos emulation, validated against main/u8g2_font.cc:
    #  * code <= 255: single-byte section at 23, (code u8, jump u8), jump 0 ends
    #  * else: block table at 23 + BE16(blob[21..22]); sizes accumulate —
    #    block k's entries start at uni + sum(sizes[0..k]); entries are
    #    (code BE16, jump u8), code 0 ends the block.
    n_blocks = 0
    uni = 23 + ((blob[21] << 8) | blob[22])
    sizes, maxes = [], []
    t = uni
    while t + 3 < len(blob):
        size = (blob[t] << 8) | blob[t + 1]
        mx = (blob[t + 2] << 8) | blob[t + 3]
        # Table entries are plausible until sizes stop being sane; block data
        # regions follow the table, so detect the end by max-code ordering
        # (blocks are ascending) and size sanity.
        if maxes and mx <= maxes[-1]:
            break
        if size == 0 or size > len(blob):
            break
        sizes.append(size)
        maxes.append(mx)
        n_blocks += 1
        t += 4
        if n_blocks >= 16:  # safety
            break

    def glyph_data_pos(code):
        if code <= 255:
            pos = 23
            while pos + 1 < len(blob):
                jump = blob[pos + 1]
                if jump == 0:
                    return None
                if blob[pos] == code:
                    return pos + 2
                pos += jump
            return None
        font_pos = uni
        for k in range(len(sizes)):
            font_pos += sizes[k]
            if not (maxes[k] < code):
                break
        while font_pos + 2 < len(blob):
            e = (blob[font_pos] << 8) | blob[font_pos + 1]
            jump = blob[font_pos + 2]
            if e == 0:
                return None
            if e == code:
                return font_pos + 3
            font_pos += jump
        return None

    def enumerate_codes():
        codes = set()
        pos = 23
        while pos + 1 < len(blob):
            jump = blob[pos + 1]
            if jump == 0:
                break
            codes.add(blob[pos])
            pos += jump
        font_pos = uni
        for k in range(len(sizes)):
            font_pos += sizes[k]
            while font_pos + 2 < len(blob):
                e = (blob[font_pos] << 8) | blob[font_pos + 1]
                jump = blob[font_pos + 2]
                if e == 0:
                    break
                codes.add(e)
                font_pos += jump
        return codes

    def decode_glyph(code):
        pos = glyph_data_pos(code)
        if pos is None:
            return None
        br = BitReader(blob, pos)
        w = br.u(blob[4])
        h = br.u(blob[5])
        x_off = br.s(blob[6])
        y_off = br.s(blob[7])
        dx = br.s(blob[8])
        if w == 0:
            return (0, h, x_off, y_off, dx, b"")
        grid = [[0] * w for _ in range(h)]
        lx = ly = 0

        def run(cnt, fg):
            nonlocal lx, ly
            while True:
                rem = w - lx
                cur = cnt if cnt < rem else rem
                if fg and cur > 0:
                    for i in range(cur):
                        if ly < h:
                            grid[ly][lx + i] = 1
                if cnt < rem:
                    break
                cnt -= rem
                lx = 0
                ly += 1
            lx += cnt

        # DrawGlyph RLE: read (a=bg run, b=fg run); do { Run(a); Run(b); }
        # while cont bit set (repeats the SAME pair); outer loop reads the
        # next pair; stop once ly >= h.
        while True:
            a = br.u(blob[2])
            b = br.u(blob[3])
            while True:
                run(a, False)
                run(b, True)
                if br.u(1) == 0:
                    break
            if ly >= h:
                break
        stride = (w + 7) // 8
        data = bytearray(stride * h)
        for y in range(h):
            for x in range(w):
                if grid[y][x]:
                    data[y * stride + (x >> 3)] |= 1 << (7 - (x & 7))
        return (w, h, x_off, y_off, dx, bytes(data))

    out = {}
    for code in sorted(enumerate_codes()):
        g = decode_glyph(code)
        if g is not None:
            out[code] = g
    return out, len(sizes), sizes, maxes


# --------------------------------------------------------------------------
# LVGL font emission
# --------------------------------------------------------------------------

FONT_HDR = """// Generated by tools/gen_lvgl_font.py — do not edit.
#include "lvgl.h"

"""

FONT_FTR = """
static const lv_font_fmt_txt_dsc_t font_dsc = {{
    .glyph_bitmap = glyph_bitmap,
    .glyph_dsc = glyph_dsc,
    .cmaps = cmaps,
    .kern_dsc = NULL,
    .kern_scale = 16,
    .cmap_num = {cmap_num},
    .bpp = {bpp},
    .kern_classes = 0,
    .bitmap_format = LV_FONT_FMT_TXT_PLAIN,
    /* stride=1: each glyph row padded to a byte boundary (matches the
     * ceil(box_w*bpp/8) bytes/row packing below). stride=0 would make
     * LVGL read rows as bit-packed with no padding -> sheared glyphs. */
    .stride = 1,
}};

const lv_font_t {name} = {{
    .dsc = &font_dsc,
    .get_glyph_dsc = lv_font_get_glyph_dsc_fmt_txt,
    .get_glyph_bitmap = lv_font_get_bitmap_fmt_txt,
    .line_height = {line_height},
    .base_line = {base_line},
    .cap_height = {cap_height},
    .x_height = {x_height},
    .subpx = LV_FONT_SUBPX_NONE,
    .static_bitmap = 1,
    .underline_position = -1,
    .underline_thickness = 1,
}};
"""


def emit_c(path, name, glyphs, cmaps_text, extra_text, line_height, base_line,
           cap_height, x_height, bpp=1):
    """glyphs: (cp, w, h, x_off, ofs_y, adv, data) sorted by cp."""
    n_cmaps = sum(1 for line in cmaps_text if ".range_start" in line)
    blob = bytearray()
    dscs = ["    {0}, /* dummy: glyph id 0 means \"not found\" */"]
    for cp, w, h, x_off, ofs_y, adv, data in glyphs:
        dscs.append(
            "    {"
            + f".bitmap_index = {len(blob)}, .adv_w = {adv * 16}, "
            + f".box_w = {w}, .box_h = {h}, .ofs_x = {x_off}, .ofs_y = {ofs_y}"
            + "},")
        blob += data
    out = [FONT_HDR]
    if extra_text:
        out.append(extra_text)
    out.append("static const uint8_t glyph_bitmap[] = {\n")
    for i in range(0, len(blob), 16):
        out.append("    " + ", ".join(f"0x{b:02x}" for b in blob[i:i + 16]) + ",\n")
    out.append("};\n\n")
    out.append("static const lv_font_fmt_txt_glyph_dsc_t glyph_dsc[] = {\n")
    out.extend(line + "\n" for line in dscs)
    out.append("};\n\n")
    out.append("static const lv_font_fmt_txt_cmap_t cmaps[] = {\n")
    out.extend(cmaps_text)
    out.append("};\n")
    out.append(FONT_FTR.format(
        cmap_num=n_cmaps, name=name, line_height=line_height,
        base_line=base_line, cap_height=cap_height, x_height=x_height,
        bpp=bpp))
    path.write_text("".join(out))
    return len(blob), len(glyphs)


def main():
    rows, widths = parse_ascii_header()

    # --- ASCII fonts (1x/2x/3x), contiguous 0x20..0x7E -------------------
    # base_line = 0: glyph boxes span the full line (box_h == line_height,
    # ofs_y == 0), and LVGL places box_top at pos->y + (line_height -
    # base_line) - box_h - ofs_y == pos->y, so glyph art lands exactly where
    # the layout expects (label_top + ink offset within the box).
    fails = 0
    for name, scale, lh, bl, cap, xh in [("font_asc16", 1, 16, 0, 11, 7),
                                         ("font_asc32", 2, 32, 0, 22, 14),
                                         ("font_asc48", 3, 48, 0, 33, 21)]:
        glyphs = []
        for i in range(95):
            w, h, data, adv = ascii_glyph(rows, widths, i, scale)
            glyphs.append((0x20 + i, w, h, 0, 0, adv, data))
        cmaps = [
            "    {",
            "        .range_start = 0x20, .range_length = 95,",
            "        .glyph_id_start = 1, .unicode_list = NULL,",
            "        .glyph_id_ofs_list = NULL, .list_length = 0,",
            "        .type = LV_FONT_FMT_TXT_CMAP_FORMAT0_TINY",
            "    },",
        ]
        n, ng = emit_c(ROOT / "main" / f"{name}.c", name, glyphs, cmaps, "",
                       lh, bl, cap, xh)
        print(f"{name}: {ng} glyphs, {n} bitmap bytes")

    # --- CJK font from the u8g2 blob --------------------------------------
    u8g2, n_blocks, sizes, maxes = parse_u8g2_blob()
    print(f"u8g2 blob: {n_blocks} blocks, sizes {sizes}, "
          f"maxes {[hex(m) for m in maxes]}")
    print(f"  {len(u8g2)} codepoints (min 0x{min(u8g2):04X}, max 0x{max(u8g2):04X})")

    LH, BL = 12, 0  # 12 px glyph boxes fill the line exactly (bl=0 contract)
    glyphs = []
    for cp in sorted(u8g2):
        w, h, x_off, y_off, dx, data = u8g2[cp]
        ofs_y = LH - BL - h - y_off
        assert -128 <= ofs_y <= 127, f"ofs_y out of range U+{cp:04X}: {ofs_y}"
        assert w <= 255 and h <= 255, f"glyph too big U+{cp:04X}"
        assert 0 <= dx <= 255, f"bad advance U+{cp:04X}: {dx}"
        glyphs.append((cp, w, h, x_off, ofs_y, dx, data))

    cps = [g[0] for g in glyphs]
    rel = [cp - cps[0] for cp in cps]
    uni_lines = []
    for i in range(0, len(rel), 12):
        uni_lines.append("    " + ", ".join(str(r) for r in rel[i:i + 12]) + ",")
    extra = ("static const uint16_t cjk_unicode_list[] = {\n"
             + "\n".join(uni_lines) + "\n};\n\n")
    cmaps = [
        "    {",
        f"        .range_start = 0x{cps[0]:04X}, .range_length = {cps[-1] - cps[0] + 1},",
        "        .glyph_id_start = 1, .unicode_list = cjk_unicode_list,",
        "        .glyph_id_ofs_list = NULL,",
        f"        .list_length = {len(rel)}, .type = LV_FONT_FMT_TXT_CMAP_SPARSE_TINY",
        "    },",
    ]
    n, ng = emit_c(ROOT / "main/font_cjk12.c", "font_cjk12", glyphs, cmaps,
                   extra, LH, BL, 10, 7)
    print(f"font_cjk12: {ng} glyphs, {n} bitmap bytes")
    cjk_glyphs = list(glyphs)  # snapshot: `glyphs` is reused by the UI loop

    # --- modern sans-serif UI fonts (TTF source) --------------------------
    # Full-line-box contract (base_line = 0, box_h == line_height, ofs_y = 0):
    # same placement math as the ASCII pixel fonts, so the manual alignment
    # in bus_ui.cc keeps working. Baseline-anchored rendering keeps baselines
    # consistent across glyphs within a line.
    ui_glyph_sets = {}
    for name, size in UI_SIZES:
        font, ttf_name = load_ui_font(size)
        asc, desc = font.getmetrics()
        lh = asc + desc + 2
        bpp = UI_BPP.get(name, 1)
        notdef = ttf_glyph(font, 0xFFFF, lh, bpp)
        glyphs = []
        syms = []
        for cp in list(range(0x20, 0x7F)) + UI_SYMBOLS:
            g = ttf_glyph(font, cp, lh, bpp)
            if cp >= 0x7F:
                # Drop symbols the source renders as .notdef.
                if g == notdef or (g[0] == 0 and notdef[0] == 0):
                    print(f"  {name}: U+{cp:04X} notdef in {ttf_name}, skipped")
                    continue
                syms.append(cp)
            assert g[0] <= 255 and g[1] <= 255, f"{name} glyph too big U+{cp:04X}"
            assert -128 <= g[2] <= 127, f"{name} ofs_x range U+{cp:04X}: {g[2]}"
            glyphs.append((cp,) + g)
        ui_glyph_sets[name] = (glyphs, lh)
        cmaps = [
            "    {",
            "        .range_start = 0x20, .range_length = 95,",
            "        .glyph_id_start = 1, .unicode_list = NULL,",
            "        .glyph_id_ofs_list = NULL, .list_length = 0,",
            "        .type = LV_FONT_FMT_TXT_CMAP_FORMAT0_TINY",
            "    },",
        ]
        extra = ""
        if syms:
            rel = [cp - syms[0] for cp in syms]
            uni_lines = []
            for i in range(0, len(rel), 12):
                uni_lines.append("    " + ", ".join(str(r) for r in rel[i:i + 12]) + ",")
            extra = ("static const uint16_t sym_unicode_list[] = {\n"
                     + "\n".join(uni_lines) + "\n};\n\n")
            cmaps += [
                "    {",
                f"        .range_start = 0x{syms[0]:04X}, .range_length = {syms[-1] - syms[0] + 1},",
                f"        .glyph_id_start = {96}, .unicode_list = sym_unicode_list,",
                "        .glyph_id_ofs_list = NULL,",
                f"        .list_length = {len(rel)}, .type = LV_FONT_FMT_TXT_CMAP_SPARSE_TINY",
                "    },",
            ]
        cap, xh = ttf_metrics(font, lh)
        n, ng = emit_c(ROOT / "main" / f"{name}.c", name, glyphs, cmaps, extra,
                       lh, 0, cap, xh, bpp)
        print(f"{name}: {ng} glyphs ({size}px {ttf_name}, lh={lh}, bpp={bpp}), "
              f"{n} bitmap bytes, cap={cap} xh={xh}, "
              f"syms={[hex(s) for s in syms]}")

    # --- shared header ----------------------------------------------------
    (ROOT / "main/lvgl_fonts.h").write_text(
        "// Generated by tools/gen_lvgl_font.py — do not edit.\n"
        "#pragma once\n\n"
        '#include "lvgl.h"\n\n'
        "// Proportional 8x16 ASCII (TRMNL16-derived), 1x/2x/3x scales.\n"
        "// Full-line boxes (base_line 0): box_top == line_top.\n"
        "extern const lv_font_t font_asc16;\n"
        "extern const lv_font_t font_asc32;\n"
        "extern const lv_font_t font_asc48;\n"
        "// WenQuanYi 12 px subset: ASCII + the CJK codepoints used by stop\n"
        "// names. line_height 12 / base_line 0 (u8g2 y_off folded into ofs_y).\n"
        "extern const lv_font_t font_cjk12;\n"
        "// Modern sans-serif UI fonts (TTF source, weight 400): printable\n"
        "// ASCII + middle dot, bullet, guillemet, left arrow, down triangle.\n"
        "// Full-line-box contract like the ASCII fonts. ui48/ui88 are 4bpp\n"
        "// antialiased (16 coverage levels) for smooth edges in gray mode;\n"
        "// ui12/16/24 stay 1bpp.\n"
        "extern const lv_font_t font_ui12;\n"
        "extern const lv_font_t font_ui16;\n"
        "extern const lv_font_t font_ui24;\n"
        "extern const lv_font_t font_ui48;\n"
        "extern const lv_font_t font_ui88;\n")

    # --- validation -------------------------------------------------------
    # 1. ASCII round-trip: unpack generated bitmaps, compare to source bits.
    for name, scale, lh, bl, cap, xh in [("font_asc16", 1, 16, 3, 11, 7),
                                         ("font_asc32", 2, 32, 6, 22, 14),
                                         ("font_asc48", 3, 48, 9, 33, 21)]:
        gen = (ROOT / "main" / f"{name}.c").read_text()
        gblob = bytes(int(v, 16) for v in re.findall(
            r"0x([0-9a-f]{2})",
            re.search(r"glyph_bitmap\[\] = \{(.*?)\};", gen, re.S).group(1)))
        gdsc = re.findall(r"\.bitmap_index = (\d+), \.adv_w = (\d+), "
                          r"\.box_w = (\d+), \.box_h = (\d+)", gen)
        assert len(gdsc) == 95  # dummy entry has no .bitmap_index, regex skips it
        for i, (bidx, advw, bw, bh) in enumerate(gdsc):
            bidx, advw, bw, bh = int(bidx), int(advw), int(bw), int(bh)
            if advw != widths[i] * scale * 16 or bh != 16 * scale or bw != widths[i] * scale:
                print(f"FAIL {name}[{i}] metrics"); fails += 1; continue
            stride = (bw + 7) // 8
            for row in range(16):
                for col in range(widths[i]):
                    src = (rows[i][row] >> (15 - col)) & 1
                    for dy in range(scale):
                        for dx in range(scale):
                            x, y = (col * scale + dx), (row * scale + dy)
                            bit = (gblob[bidx + y * stride + (x >> 3)]
                                   >> (7 - (x & 7))) & 1
                            if bit != src:
                                print(f"FAIL {name}[{i}] pixel ({x},{y})")
                                fails += 1
    print("ascii round-trip:", "OK" if fails == 0 else f"{fails} FAILURES")

    # 2. CJK round-trip: generated bitmaps must equal freshly decoded grids.
    gen = (ROOT / "main/font_cjk12.c").read_text()
    gblob = bytes(int(v, 16) for v in re.findall(
        r"0x([0-9a-f]{2})",
        re.search(r"glyph_bitmap\[\] = \{(.*?)\};", gen, re.S).group(1)))
    gdsc = re.findall(r"\.bitmap_index = (\d+), \.adv_w = (\d+), "
                      r"\.box_w = (\d+), \.box_h = (\d+), \.ofs_x = (-?\d+), "
                      r"\.ofs_y = (-?\d+)", gen)
    assert len(gdsc) == len(cjk_glyphs)
    cjk_fails = 0
    for i, (bidx, advw, bw, bh, ofsx, ofsy) in enumerate(gdsc):
        cp = cps[i]
        w, h, x_off, y_off, dx, data = u8g2[cp]
        if int(advw) != dx * 16 or int(bw) != w or int(bh) != h:
            print(f"FAIL cjk U+{cp:04X} metrics"); cjk_fails += 1; continue
        if gblob[int(bidx):int(bidx) + len(data)] != data:
            print(f"FAIL cjk U+{cp:04X} bitmap"); cjk_fails += 1
    print("cjk round-trip:", "OK" if cjk_fails == 0 else f"{cjk_fails} FAILURES")
    fails += cjk_fails

    # 2b. UI font round-trip: generated bitmaps == freshly rendered glyphs,
    #     and every printable ASCII codepoint is present.
    ui_fails = 0
    for name, _size in UI_SIZES:
        gen = (ROOT / "main" / f"{name}.c").read_text()
        m = re.search(r"glyph_bitmap\[\] = \{(.*?)\};", gen, re.S)
        assert m, f"{name}: glyph_bitmap not found"
        gblob = bytes(int(v, 16) for v in re.findall(
            r"0x([0-9a-f]{2})", m.group(1)))
        gdsc = re.findall(r"\.bitmap_index = (\d+), \.adv_w = (\d+), "
                          r"\.box_w = (\d+), \.box_h = (\d+), \.ofs_x = (-?\d+), "
                          r"\.ofs_y = (-?\d+)", gen)
        glyphs, _lh = ui_glyph_sets[name]
        assert len(gdsc) == len(glyphs), f"{name} glyph count mismatch"
        for i, (bidx, advw, bw, bh, ofsx, ofsy) in enumerate(gdsc):
            cp, w, h, x_off, ofs_y, adv, data = glyphs[i]
            if (int(advw) != adv * 16 or int(bw) != w or int(bh) != h
                    or int(ofsx) != x_off or int(ofsy) != ofs_y):
                print(f"FAIL {name} U+{cp:04X} metrics")
                ui_fails += 1
                continue
            if gblob[int(bidx):int(bidx) + len(data)] != data:
                print(f"FAIL {name} U+{cp:04X} bitmap")
                ui_fails += 1
        have = {g[0] for g in glyphs}
        miss = [c for c in range(0x20, 0x7F) if c not in have]
        if miss:
            print(f"FAIL {name} missing ASCII: {miss}")
            ui_fails += len(miss)
    print("ui round-trip:", "OK" if ui_fails == 0 else f"{ui_fails} FAILURES")
    fails += ui_fails

    # 3. Coverage: every codepoint in the stop database must be in font_cjk12.
    stops = (ROOT / "main/bus_stops_data.h").read_text(errors="replace")
    need = set()
    for line in stops.splitlines():
        for s in re.findall(r'"((?:[^"\\]|\\.)*)"', line):
            for ch in s:
                if ord(ch) > 0x7F:
                    need.add(ord(ch))
    missing = sorted(need - set(u8g2))
    if missing:
        print("COVERAGE MISSING:",
              " ".join(f"U+{c:04X}({chr(c)})" for c in missing))
        fails += len(missing)
    else:
        print(f"coverage: all {len(need)} non-ASCII codepoints in stop data present")

    # 4. Eyeball samples.
    def art(cp, ch):
        w, h, x_off, y_off, dx, data = u8g2[cp]
        stride = (w + 7) // 8
        print(f"  U+{cp:04X} {ch}:")
        for y in range(h):
            line = ""
            for x in range(w):
                line += "#" if (data[y * stride + (x >> 3)] >> (7 - (x & 7))) & 1 else "."
            print("    " + line)
    for cp, ch in [(0x5927, "大"), (0x5C71, "山")]:
        if cp in u8g2:
            art(cp, ch)

    print("RESULT:", "ALL CHECKS PASSED" if fails == 0 else f"{fails} FAILURES")
    sys.exit(1 if fails else 0)


if __name__ == "__main__":
    main()