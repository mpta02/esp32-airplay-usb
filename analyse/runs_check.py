# -*- coding: utf-8 -*-
"""runs_check.py — Run-Längen identischer 352-Sample-Blöcke über die Zeit."""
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
m = n // CH
blocksL = L[:m*CH].reshape(m, CH)
blocksR = R[:m*CH].reshape(m, CH)

def runs(blocks):
    same = (blocks[1:] == blocks[:-1]).all(axis=1)
    out = []
    c = 1
    for s in same:
        if s: c += 1
        else:
            out.append(c); c = 1
    out.append(c)
    return out

rl = runs(blocksL)
import collections
print("L: run-längen identicaler Blöcke — Verteilung:", collections.Counter(rl).most_common(15))
print("L: Anzahl Runs:", len(rl), " Gesamtblöcke:", m)

rr = runs(blocksR)
print("R: run-längen — Verteilung:", collections.Counter(rr).most_common(15))

# LR-Beziehung: sind die Blöcke von L und R zueinander periodisch/related?
print("\nL[k]==R[k] Anteil:", round(float((blocksL == blocksR).mean()), 5))
print("L[k]==R[k+1] Anteil:", round(float((blocksL[:m-1] == blocksR[1:]).mean()), 5))

# Run-Anfangszeiten (erste 40) — zeitliches Muster?
same = (blocksL[1:] == blocksL[:-1]).all(axis=1)
change_idx = np.flatnonzero(~same)
print("\nBlockwechsel an Block-Indizes (erste 60):", change_idx[:60].tolist())
gaps = np.diff(change_idx)
print("Abstände zwischen Blockwechseln:", collections.Counter(gaps.tolist()).most_common(12))

# Was passiert GANZ am Anfang? Erste 20 Blöcke identisch?
print("\nerste 20 Blöcke identisch?", [bool((blocksL[i]==blocksL[0]).all()) for i in range(20)])