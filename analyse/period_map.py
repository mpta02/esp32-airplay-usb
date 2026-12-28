# -*- coding: utf-8 -*-
"""period_map.py — Wo und wie stark ist die 352-Sample-Periodik?"""
import sys
import numpy as np

FS = 44100

def dechunk(path):
    raw = open(path, "rb").read()
    h = raw.find(b"\r\n\r\n")
    body = raw[h + 4:]
    out = bytearray()
    pos = 0
    sizes = []
    while pos < len(body):
        e = body.find(b"\r\n", pos)
        if e < 0:
            break
        try:
            size = int(body[pos:e], 16)
        except ValueError:
            break
        if size == 0:
            break
        pos = e + 2
        out += body[pos:pos + size]
        pos += size
        if body[pos:pos + 2] == b"\r\n":
            pos += 2
        sizes.append(size)
    payload = bytes(out)
    if sizes and sizes[0] == 44:
        sizes = sizes[1:]
    pcm = payload[44:]
    pcm = pcm[: len(pcm) - (len(pcm) % 4)]
    return np.frombuffer(pcm, dtype="<i2").reshape(-1, 2), sizes

def main():
    x, sizes = dechunk(sys.argv[1])
    L = x[:, 0].astype(np.int64)
    R = x[:, 1].astype(np.int64)
    n = len(L)
    CH = 352

    print("== Exact-match-Rate lag 352 pro 0.5s-Fenster (L) ==")
    win = FS // 2
    for t0 in range(0, int(n / FS), 1):
        a = t0 * FS
        b = min(n - CH, a + win)
        if b <= a + CH:
            break
        eq = (L[a:b] == L[a + CH:b + CH]).mean()
        bar = "#" * int(eq * 50)
        print(f"  t={t0:5d}-{t0+1:5d}s  eq={eq:.4f} {bar}")

    # FFT einer Periode -> harmonische Struktur (L und R)
    print("\n== Spektrum einer einzelnen Periode (L), Nullpunktfenster ==")
    m = n // CH
    blocks = L[: m * CH].reshape(m, CH).astype(np.float64)
    b = blocks[m // 2]
    sp = np.abs(np.fft.rfft(b * np.hanning(CH)))
    fr = np.fft.rfftfreq(CH, 1 / FS)
    top = np.argsort(sp)[::-1][:12]
    print("  Peaks (Hz, rel):", sorted((round(float(fr[i]), 1), round(float(sp[i] / sp.max()), 2)) for i in top))
    print(f"  Grundperiode 44100/352 = {FS/CH:.2f} Hz")

    # Übergangs-Analyse: Sind die Transitions-Sprünge EINKLANG-Spikes?
    trans = np.abs(np.diff(blocks, axis=1))  # intra
    b2end = np.abs(blocks[:, 0] - blocks[:, -1])  # nicht direkt benachbart; besser: Ende->Anfang naechster Block
    e2a = np.abs(blocks[1:, 0] - blocks[:-1, -1])
    print(f"\nTransition Ende->Anfang: mean={e2a.mean():.0f} median={np.median(e2a):.0f}")
    intra_mean = np.abs(np.diff(blocks, axis=1)).mean()
    print(f"intra mean={intra_mean:.0f}")

    # Verteilung der e2a über Zeit: konstant oder burstig?
    print("\n== e2a-Sprünge pro Sekunde (mean) ==")
    for t0 in range(0, int(n / FS)):
        a = t0 * FS // CH
        bb = min(len(e2a), a + FS // CH)
        if bb <= a:
            break
        print(f"  t={t0:5d}s mean_e2a={e2a[a:bb].mean():8.0f}")

if __name__ == "__main__":
    main()