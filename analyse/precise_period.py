# -*- coding: utf-8 -*-
"""precise_period.py — Exakte Periode via Phasen-Slip-Tracking + WAV-Export + Spektrum-Bild."""
import sys, wave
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

path = sys.argv[1]
x, sizes = dechunk(path)
L = x[:, 0]; R = x[:, 1]
n = len(L)

# 1) WAV-Export fuer Hoerprobe
wav_path = sys.argv[2] if len(sys.argv) > 2 else "capture_analysis.wav"
with wave.open(wav_path, "wb") as w:
    w.setnchannels(2); w.setsampwidth(2); w.setframerate(44100)
    w.writeframes(x.tobytes())
print("WAV geschrieben:", wav_path)

# 2) Phasen-Slip-Tracking: wie oft wechselt der Phasenbezug bei Lag 352?
# Slips = Stellen, an denen L[i]!=L[i+352] nach einer langen Match-Run
mm = L[:n-352] != L[352:]
mm_i = np.flatnonzero(mm)
print("mismatch samples:", len(mm_i))
if len(mm_i):
    gaps = np.diff(mm_i)
    # Slips = kleine Luecken (1..100) markieren Run-Enden
    small = gaps[gaps < 200]
    print("Anzahl 'Slip-Uebergaenge' (Luecke<200):", len(small))
    if len(small):
        sgaps = np.diff(small)
        print("Abstand zwischen Slips: median=%.1f mean=%.1f" % (np.median(sgaps), sgaps.mean()))

# 3) Ein einzelnes 'hohes' Segment heraussuchen und Pruefen ob exakt periodisch
# Nimm Bereich mit meisten Mismatches -> dort ist Inhalt 'echt' (nicht-repetitiv)?
# Stattdessen: Finde laengste Run von mismatch-freien samples
best_len, best_start, cur = 0, 0, 0
for i in range(len(mm_i)):
    pass
runs = np.split(mm_i, np.flatnonzero(np.diff(mm_i) > 1) + 1)
rl = [(r[0], len(r)) for r in runs]
rl.sort(key=lambda t: -t[1])
print("laengste mismatch-freie Laeufe (start, laenge):", rl[:5])

# 4) Spektrum ueber ganze Datei (gemittelt, 8x8192-Hann)
seg = L[: (n // 8192) * 8192].reshape(-1, 8192).astype(np.float64)
sp = np.abs(np.fft.rfft(seg * np.hanning(8192), axis=1)).mean(axis=0)
fr = np.fft.rfftfreq(8192, 1 / 44100)
# Top 25 Peaks
top = np.argsort(sp)[::-1]
peaks = []
for i in top:
    if any(abs(fr[i] - p) < 8 for p in peaks): continue
    peaks.append(float(fr[i]))
    if len(peaks) >= 25: break
print("Top-Spektrum-Spitzen (Hz):", sorted(round(p, 1) for p in peaks))
# Sind es exakt Harmonische von 125.28?
base = 44100 / 352.0652
print("test BASE=%.3f Hz; multiples:" % base, [round(base * k, 1) for k in range(1, 11)])

# 5) ASCII-Spektrum grob (0-3000 Hz)
import collections
hist = collections.Counter()
for p in peaks:
    hist[int(p // 100) * 100] += 1
print("Peaks pro 100-Hz-Band:", sorted(hist.items()))