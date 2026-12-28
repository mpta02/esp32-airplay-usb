import sys, collections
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
    # Das allererste Chunk ist der 44-Byte-WAV-Header, kein Audio:
    if sizes and sizes[0] == 44:
        sizes = sizes[1:]
    pcm = payload[44:]
    pcm = pcm[: len(pcm) - (len(pcm) % 4)]
    x = np.frombuffer(pcm, dtype="<i2")
    return x, sizes

def main():
    path = sys.argv[1] if len(sys.argv) > 1 else r"C:\Users\Admin\Downloads\AI2\capture.pcm"
    x, sizes = dechunk(path)
    c = collections.Counter(sizes)
    CH = 1408  # Bytes/Chunk -> 352 Frames
    FR = CH // 4
    print(f"chunks={len(sizes)} sizes={c.most_common(3)}  frames/chunk={FR}")
    x = x.reshape(-1, 2).astype(np.float64)
    L, R = x[:, 0], x[:, 1]
    n = len(L)
    print(f"frames={n}  dur={n/FS:.2f}s")

    # Chunk-Grenzen im Frame-Index (kumulativ)
    bnds = []
    f = 0
    for s in sizes:
        f += s // 4
        bnds.append(f)
    print("chunk frame boundaries (first 10):", bnds[:10], "last:", bnds[-1])

    # Sprünge finden und gegen Chunk-Grenzen mappen
    dL = np.abs(np.diff(L))
    thr = np.percentile(dL, 99.95)
    jumps = np.flatnonzero(dL > max(thr, 1500))
    print(f"jumps>{max(thr,1500):.0f}: {len(jumps)}")
    at_bnd = sum(1 for j in jumps if any(abs(j - b) <= 1 for b in bnds))
    print(f"jumps at chunk boundary (+-1 frame): {at_bnd}/{len(jumps)}")

    # Sprunggrößen an Grenzen: Richtung, Betrag
    print("\n== Sprungstruktur an Grenzen (L|R, vorher->nachher) ==")
    shown = 0
    for j in jumps:
        if any(abs(j - b) <= 1 for b in bnds):
            print(f"  t={j/FS:7.3f}s  L {L[j-1]:8.0f}->{L[j]:8.0f}  R {R[j-1]:8.0f}->{R[j]:8.0f}")
            shown += 1
            if shown >= 15:
                break

    # Systematisch: Offset zwischen Chunk-Ende und Chunk-Anfang?
    # Für jeden Chunk: Mittelwert der ersten 4 vs letzten 4 Frames (L)
    print("\n== Mittelwerte pro Chunk (erste/letzte 4 Frames, L) — nur erste 12 ==")
    pos_f = 0
    for i, s in enumerate(sizes[:12]):
        fr = s // 4
        first = L[pos_f:pos_f+4].mean()
        last = L[pos_f+fr-4:pos_f+fr].mean()
        print(f"  chunk{i}: first4={first:9.1f} last4={last:9.1f} step={first-last:9.1f}")
        pos_f += fr

    # Ist der Sprung ein wiederkehrender LEVEL-OFFSET (z.B. DC-Sprung)?
    # Prüfe: Differenz L[b]-L[b-1] für alle Grenzen; Verteilung
    steps = []
    pos_f = 0
    for s in sizes:
        fr = s // 4
        if fr > 8 and pos_f >= 1 and pos_f < len(L):
            steps.append(L[pos_f] - L[pos_f - 1])
        pos_f += fr
    steps = np.array(steps)
    print(f"\nboundary steps L: n={len(steps)} mean={steps.mean():.1f} std={steps.std():.1f} min={steps.min():.0f} max={steps.max():.0f}")
    print("step histogram:", collections.Counter(np.round(steps/100).astype(int).tolist()).most_common(8))

    # Wie oft genau 352-Frames Abstand?
    gaps = np.diff(jumps)
    print("gap histogram jumps:", collections.Counter(gaps.tolist()).most_common(6))

    # Spektrum des Sprung-Musters: bei 125.3 Hz und Obertönen?
    # Nimm die Sprungserie (nur Grenzen) und FFT
    if len(steps) > 16:
        sp = np.abs(np.fft.rfft(steps * np.hanning(len(steps))))
        fr2 = np.fft.rfftfreq(len(steps), 1/FS)
        top = np.argsort(sp)[::-1][:10]
        print("FFT der Boundary-Steps (Hz):", sorted(round(float(fr2[i]),1) for i in top))

if __name__ == "__main__":
    main()