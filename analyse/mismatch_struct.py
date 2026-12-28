# -*- coding: utf-8 -*-
"""mismatch_struct.py — Struktur der 6.5%-Abweichungen bei Lag 352."""
import sys
import numpy as np

def dechunk(path):
    raw = open(path, "rb").read()
    h = raw.find(b"\r\n\r\n")
    body = raw[h + 4:]
    out = bytearray(); pos = 0; sizes = []
    while pos < len(body):
        e = body.find(b"\r\n", pos)
        if e < 0: break
        try: size = int(body[pos:e], 16)
        except ValueError: break
        if size == 0: break
        pos = e + 2
        out += body[pos:pos + size]; pos += size
        if body[pos:pos+2] == b"\r\n": pos += 2
        sizes.append(size)
    payload = bytes(out)
    if sizes and sizes[0] == 44: sizes = sizes[1:]
    pcm = payload[44:]
    pcm = pcm[:len(pcm)-(len(pcm)%4)]
    return np.frombuffer(pcm, dtype="<i2").reshape(-1, 2), sizes

x, sizes = dechunk(sys.argv[1])
L = x[:, 0].astype(np.int64); R = x[:, 1].astype(np.int64)
n = len(L); CH = 352

print("adjacent equality L[i]==L[i+1]:", round(float((L[:n-1]==L[1:]).mean()), 5))
print("adjacent equality R:", round(float((R[:n-1]==R[1:]).mean()), 5))
d1 = np.abs(np.diff(L))
print("diff distribution |dL|: mean=%.0f median=%.0f p90=%.0f p99=%.0f max=%.0f" %
      (d1.mean(), np.median(d1), np.percentile(d1, 90), np.percentile(d1, 99), d1.max()))

# Mismatches lag 352: Position im Block + Größenverteilung
mm = (L[:n-CH] != L[CH:])
print("mismatch fraction:", round(float(mm.mean()), 4))
# pro Position innerhalb der 352-Periode:
nn = (len(mm)//CH)*CH
mrows = mm[:nn].reshape(-1, CH)
per_pos = mrows.mean(axis=0)
hot = np.argsort(per_pos)[::-1][:20]
print("hot positions within period (idx, mismatch-rate):", [(int(i), round(float(per_pos[i]),3)) for i in sorted(hot)])
# Verteilung über Blöcke:
per_block = mrows.mean(axis=1)
print("per-block mismatch rate: min=%.3f median=%.3f max=%.3f" % (per_block.min(), np.median(per_block), per_block.max()))
worst = np.argsort(per_block)[::-1][:10]
print("worst blocks:", [(int(i), round(float(per_block[i]),3)) for i in worst])

# Some mismatch values in context
cnt = 0
for i in np.flatnonzero(mm[:200000]):
    print("  mismatch at i=%d: L=%d vs L[i+352]=%d  ctx before: %s" %
          (i, L[i], L[i+CH], L[i-4:i+5].tolist()))
    cnt += 1
    if cnt >= 10: break