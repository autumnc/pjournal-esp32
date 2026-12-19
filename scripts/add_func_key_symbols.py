#!/usr/bin/env python3
"""
One-off: render function-key commit symbols ⌥(U+2325) ⊞(U+229E) ␣(U+2423)
⭾(U+2B7E) ⇧(U+21E7) at 28/22/18px and print C arrays + table entries.

The emitted bitmaps were hand-pasted into main/symbol_glyphs.h at
g_symbolGlyphs_28[54..58], g_symbolGlyphs_22[67..71], g_symbolGlyphs_16[15..19].
Re-run only to regenerate drafts for manual editing (same note as
add_md_symbols.py: do NOT fold into extract_symbols.py, it clobbers icons).
"""
from PIL import Image, ImageDraw, ImageFont

FONT = "/usr/share/fonts/Adwaita/AdwaitaMono-Bold.ttf"
GLYPHS = [
    (0x2325, "ALT", "⌥"),
    (0x229E, "WIN", "⊞"),
    (0x2423, "SPACE", "␣"),
    (0x2B7E, "TAB", "⭾"),
    (0x21E7, "SHIFT", "⇧"),
]
SIZES = [(28, "28"), (22, "22"), (18, "16")]  # (render px, table suffix)


def render(cp, size):
    font = ImageFont.truetype(FONT, size)
    ch = chr(cp)
    l, t, r, b = font.getbbox(ch, anchor="ls")
    w, h = r - l, b - t
    pad = 4
    img = Image.new("1", (w + pad * 2, h + pad * 2), 0)
    d = ImageDraw.Draw(img)
    d.fontmode = "1"
    d.text((pad - l, pad - t), ch, font=font, fill=1, anchor="ls")
    xs, ys = [], []
    for y in range(img.height):
        for x in range(img.width):
            if img.getpixel((x, y)):
                xs.append(x)
                ys.append(y)
    minx, maxx, miny, maxy = min(xs), max(xs), min(ys), max(ys)
    w2, h2 = maxx - minx + 1, maxy - miny + 1
    rb = (w2 + 7) // 8
    bits = []
    for y in range(miny, maxy + 1):
        for bx in range(rb):
            val = 0
            for bit in range(8):
                x = minx + bx * 8 + bit
                if x <= maxx and img.getpixel((x, y)):
                    val |= 1 << (7 - bit)
            bits.append(val)
    return w2, h2, l + minx - pad, -(t + (miny - pad)), round(font.getlength(ch)), bytes(bits)


def main():
    data = {}
    for size, sfx in SIZES:
        for cp, name, ch in GLYPHS:
            data[(sfx, name)] = render(cp, size)
    for size, sfx in SIZES:
        print(f"// --- 功能键符号 {size}pt (AdwaitaMono-Bold 渲染) ---")
        for cp, name, ch in GLYPHS:
            w, h, xo, yo, adv, bits = data[(sfx, name)]
            print(f"static const uint8_t SYM_FUNC_{name}_{sfx}_BITS[] = {{")
            line = "   "
            for i, bb in enumerate(bits):
                line += f" 0x{bb:02X},"
                if (i + 1) % 12 == 0:
                    print(line)
                    line = "   "
            if line.strip():
                print(line)
            print("};")
            print(f"// U+{cp:04X} {ch}: {w}x{h} xo={xo} yo={yo} adv={adv}")
        print()
    print("// table entries:")
    for sfx in ("28", "22", "16"):
        for cp, name, ch in GLYPHS:
            w, h, xo, yo, adv, bits = data[(sfx, name)]
            print(f"    {{ {w}, {h}, {xo}, {yo}, {adv}, SYM_FUNC_{name}_{sfx}_BITS }},  // U+{cp:04X} {ch}")


if __name__ == "__main__":
    main()
