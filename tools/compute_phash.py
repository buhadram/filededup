import sys, json
from PIL import Image
import imagehash

out = {}
for p in sys.argv[1:]:
    try:
        with Image.open(p) as im:
            h = imagehash.phash(im)
        out[p] = str(h)
    except Exception:
        out[p] = None
print(json.dumps(out))
