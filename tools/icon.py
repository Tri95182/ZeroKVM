"""Draw packaging/zerokvm.png."""
import os
from PIL import Image, ImageDraw
S = 4
im = Image.new("RGBA", (256 * S, 256 * S))
d = ImageDraw.Draw(im)
def box(x, y, w, h, r, c): d.rounded_rectangle([x * S, y * S, (x + w) * S, (y + h) * S], r * S, fill=c)
box(8, 8, 240, 240, 48, "#0e1826")
box(44, 48, 168, 104, 12, "#5ac8fa")
box(54, 58, 148, 84, 5, "#13283d")
d.polygon([(110 * S, 78 * S), (110 * S, 122 * S), (120 * S, 112 * S), (128 * S, 130 * S), (136 * S, 126 * S),
           (128 * S, 109 * S), (142 * S, 108 * S)], fill="#ffffff")
for r in range(2):
    for k in range(7 - r): box(46 + r * 12 + k * 24, 166 + r * 22, 18, 16, 4, "#e8eef5" if (r, k) != (1, 3) else "#5ade78")
im.resize((256, 256), Image.LANCZOS).save(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "packaging", "zerokvm.png"))
