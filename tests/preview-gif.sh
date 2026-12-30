#!/usr/bin/env bash
# Turns the frames that CI's `preview` job printed into res/preview.gif (needs python3 and ffmpeg).
#   tests/preview-gif.sh <preview job log>
# Get the log with: gh api repos/<owner>/<repo>/actions/jobs/<job id>/logs > preview.log
set -euo pipefail
cd "$(dirname "$0")/.."
log="$1"
work="$(mktemp -d)"
python3 -I - "$log" "$work" <<'PY'
import re, sys, base64
log, out = sys.argv[1], sys.argv[2]
cur, buf, n = None, [], 0
for line in open(log, encoding='utf-8', errors='replace'):
    t = re.sub(r'^\d{4}-\d\d-\d\dT[\d:.]+Z ', '', line.replace('\ufeff', '').rstrip('\r\n'))
    m = re.match(r'PREVIEW-FRAME-(\d+)-(BEGIN|END)', t)
    if m:
        if m.group(2) == 'BEGIN':
            cur, buf = int(m.group(1)), []
        else:
            data = base64.b64decode(re.sub(r'[^A-Za-z0-9+/=]', '', ''.join(buf)))
            open(f'{out}/{cur:03d}.jpg', 'wb').write(data)
            n, cur = n + 1, None
        continue
    if cur is not None:
        buf.append(t.strip())
print(f'{n} frames')
PY
# the top-left 800x450 of the 960x540 scene: the panel at its real size, the crosshair and the hills
ffmpeg -loglevel error -y -framerate 10 -i "$work/%03d.jpg" \
  -vf "crop=800:450:0:0,split[a][b];[a]palettegen=max_colors=256:stats_mode=full:reserve_transparent=0[p];[b][p]paletteuse=dither=bayer:bayer_scale=4:diff_mode=rectangle" \
  -loop 0 res/preview.gif
rm -rf -- "${work:?}"
ls -la res/preview.gif
