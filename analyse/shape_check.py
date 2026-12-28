# -*- coding: utf-8 -*-
"""shape_check.py — Form der periodischen Wellenform anzeigen."""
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
        if body[pos:pos + 2] == b"\r\n": pos += 2
        sizes.append(size)
    payload = bytes(out)
    if sizes and sizes[0] == 44: sizes = sizes[1:]
    pcm = payload[44:]
    pcm = pcm[:len(pcm) - (len(pcm) % 4)]
    return np.frombuffer(pcm, dtype="<i2").reshape(-1, 2), sizes

x, sizes = dechunk(sys.argv[1])
L = x[:, 0].astype(np.int64); R = x[:, 1].astype(np.int64)
n = len(L); CH = 352

print("eq lag352 R:", round(float((R[:n-CH] == R[CH:]).mean()), 4),
      " L==R:", round(float((L == R).mean()), 5))

m = n // CH
blocks = L[:m*CH].reshape(m, CH).astype(np.float64)
meanblock = blocks.mean(axis=0)
mx = float(np.abs(meanblock).max())
print("Mittlere Periode (352 Samples, L) — ASCII, mx=%.0f:" % mx)
rows = 12
for r in range(rows, -rows - 1, -1):
    y = r / rows * mx
    line = "".join("#" if meanblock[j] >= y else " " for j in range(CH))
    if r == rows or r == 0 or r == -rows or r % 3 == 0:
        print(f"{int(y):6d} |{line}")

# R-Mittelperiode als ASCII
blocksR = R[:m*CH].reshape(m, CH).astype(np.float64)
meanR = blocksR.mean(axis=0)
mxR = float(np.abs(meanR).max())
print("\nMittlere Periode (R), mx=%.0f:" % mxR)
for r in range(rows, -rows - 1, -1):
    y = r / rows * mxR
    line = "".join("#" if meanR[j] >= y else " " for j in range(CH))
    if r == rows or r == 0 or r == -rows or r % 3 == 0:
        print(f"{int(y):6d} |{line}")