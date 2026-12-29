"""Put screenshots side by side, twice their size: sheet.py out.png a.png b.png ..."""
import sys
from PIL import Image
f = [Image.open(p) for p in sys.argv[2:]]
im = Image.new("RGB", (3 * 328, (len(f) + 2) // 3 * 178), "gray")
for i, s in enumerate(f): im.paste(s, (i % 3 * 328, i // 3 * 178))
im.resize((im.width * 3 // 2, im.height * 3 // 2), 0).save(sys.argv[1])
