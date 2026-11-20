#!/bin/sh
# Development: fetch the settings window as the board last drew it into a PNG.
#   sh tools/uishot.sh out.png
# The program must have been started with PAL_UI_DUMP=/tmp/ui.raw (sh tools/push.sh PAL_UI_DUMP=/tmp/ui.raw ...).
# That dump writes 8 MB per frame, so the window is slow while it is on: not for timing anything.
SSH="ssh -p 2222 -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR root@192.168.98.1"
RAW="${TEMP:-/tmp}/98pi_zero2w_ui.raw"
$SSH 'cat /tmp/ui.raw' > "$RAW"
python - "$RAW" "$1" <<'PY'
import sys
from PIL import Image
d = open(sys.argv[1], 'rb').read()
w, h = 1920, 1080
if len(d) != w * h * 4:
    print('unexpected size', len(d)); sys.exit(1)
Image.frombuffer('RGBA', (w, h), d, 'raw', 'BGRA', 0, 1).convert('RGB').save(sys.argv[2])
print('saved', sys.argv[2])
PY
