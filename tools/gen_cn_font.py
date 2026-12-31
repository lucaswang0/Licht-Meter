"""生成 include/cn_font.h：扫描 src/main.cpp 字符串里的汉字，烧成 12/16 px 点阵。

改了界面文案后重新运行本脚本即可（需要 Pillow 和系统里的微软雅黑）：
    python tools/gen_cn_font.py
"""
import os
import re

from PIL import Image, ImageDraw, ImageFont

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = os.path.join(ROOT, "src", "main.cpp")
OUT = os.path.join(ROOT, "include", "cn_font.h")
FONT = r"C:\Windows\Fonts\msyh.ttc"


def collect_chars(path):
    text = open(path, encoding="utf-8").read()
    chars = set()
    for m in re.finditer(r'"((?:[^"\\]|\\.)*)"', text):
        for ch in m.group(1):
            if ord(ch) > 0x7F:
                chars.add(ch)
    return sorted(chars)


def bitmap(ch, size):
    font = ImageFont.truetype(FONT, size)
    img = Image.new("L", (size, size), 0)
    draw = ImageDraw.Draw(img)
    bbox = draw.textbbox((0, 0), ch, font=font)
    x = (size - (bbox[2] - bbox[0])) // 2 - bbox[0]
    y = (size - (bbox[3] - bbox[1])) // 2 - bbox[1]
    draw.text((x, y), ch, font=font, fill=255)
    px = img.load()
    out = bytearray()
    for row in range(size):
        for col in range(0, size, 8):
            byte = 0
            for k in range(8):
                if col + k < size and px[col + k, row] >= 90:
                    byte |= 0x80 >> k
            out.append(byte)
    return bytes(out)


def main():
    chars = collect_chars(SRC)
    lines = [
        "// \u7531 tools/gen_cn_font.py \u6839\u636e src/main.cpp \u4e2d\u7684\u5b57\u7b26\u4e32\u81ea\u52a8\u751f\u6210\uff0c\u8bf7\u52ff\u624b\u6539\u3002",
        "#pragma once",
        "#include <stdint.h>",
        "",
        "struct CnGlyph {",
        "  uint16_t cp;",
        "  const uint8_t* bits;",
        "};",
        "",
        "struct CnFont {",
        "  const CnGlyph* glyphs;",
        "  uint16_t count;",
        "  uint8_t w;",
        "  uint8_t h;",
        "  uint8_t spacing;",
        "};",
        "",
    ]
    for size, name in ((12, "CN12"), (16, "CN16")):
        lines.append("// %d px \u5b57\u5f62\uff0c%d \u4e2a" % (size, len(chars)))
        entries = []
        for i, ch in enumerate(chars):
            data = bitmap(ch, size)
            ident = "%s_B%d" % (name, i)
            lines.append("static const uint8_t %s[%d] = {" % (ident, len(data)))
            lines.append("  " + ", ".join("0x%02X" % v for v in data))
            lines.append("};")
            entries.append("  { 0x%04X, %s }," % (ord(ch), ident))
        lines.append("static const CnGlyph %s_GLYPHS[] = {" % name)
        lines.extend(entries)
        lines.append("};")
        lines.append("static const CnFont %s = { %s_GLYPHS, %d, %d, %d, 1 };"
                     % (name, name, len(chars), size, size))
        lines.append("")

    with open(OUT, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines))
    print("%d glyphs -> %s" % (len(chars), OUT))


if __name__ == "__main__":
    main()
