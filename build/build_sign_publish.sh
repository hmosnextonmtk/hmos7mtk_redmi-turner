#!/usr/bin/env bash
set -euo pipefail
cd /root/kpad_work/kpad-port
PY=python3
IMG=out/system-apps.img
$PY tools/avb_sign.py sign_stream $IMG out/a.img keys/key.pem keys/avbpubkey.bin 4096 > /tmp/stageB_sign1.log 2>&1
echo "SIGN1_DONE $(stat -c%s out/a.img)"
VERITY_ORDER=bottom $PY tools/avb_sign.py sign_stream $IMG out/ab.img keys/key.pem keys/avbpubkey.bin 4096 > /tmp/stageB_sign2.log 2>&1
echo "SIGN2_DONE $(stat -c%s out/ab.img)"
$PY - <<'PY'
import hashlib, pathlib, shutil
fs = pathlib.Path('/root/kpad_work/kpad-port/out/system-apps.img').stat().st_size
base = pathlib.Path('/storage/emulated/0/Download/KPADhmos7/dsu-l0/harmony')
base.mkdir(parents=True, exist_ok=True)
h = hashlib.sha256()
with open('/root/kpad_work/kpad-port/out/a.img','rb') as src, open(base/'system.img','wb') as dst:
    while True:
        c = src.read(8 << 20)
        if not c:
            break
        h.update(c); dst.write(c)
with open('/root/kpad_work/kpad-port/out/ab.img','rb') as src:
    src.seek(fs)
    with open(base/'tail_tree_bottom.bin','wb') as dst:
        shutil.copyfileobj(src, dst, 8 << 20)
print('PUBLISHED', (base/'system.img').stat().st_size, h.hexdigest())
PY
rm -f out/a.img out/ab.img
echo "STAGE_B_DONE"
