# -*- coding: utf-8 -*-
"""period_check.py — Prüft, ob das Signal exotische Perioden/Repetitionen enthält."""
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
    if sizes and sizes[0] == 44:
        sizes = sizes[1:]
    pcm = payload[44:]
    pcm = pcm[: len(pcm) - (len(pcm) % 4)]
    x = np.frombuffer(pcm, dtype="<i2")
    return x.reshape(-1, 2), sizes

def main():
    x, sizes = dechunk(sys.argv[1])
    L, R = x[:, 0], x[:, 1]
    n = len(L)
    print("frames:", n)

    # Exakte Selbstähnlichkeit bei verschiedenen Lags (L-Kanal)
    print("\n== exakte Übereinstimmung x[i]==x[i+lag] (L) ==")
    for lag in (352, 176, 704, 1408, 1024, 2048, 4096, 8820, 352*2, 352*3, 4410, 4416):
        if lag >= n: continue
        eq = (L[:n-lag] == L[lag:]).mean()
        print(f"  lag {lag:6d}: exact={eq:.4f}")

    # Wie oft wiederholt sich genau EIN PERIENDENABSCHNITT?
    # Nimm Periode=352 und vergleiche alle Chunks gegeneinander (L)
    CH = 352
    m = (n // CH)
    blocks = L[:m*CH].reshape(m, CH)
    ref = blocks[100]
    same = (blocks == ref).all(axis=1)
    print(f"\n== identische 352-Fenster bezogen auf blocks[100]: {same.sum()}/{m}")
    idx = np.flatnonzero(same)
    if len(idx):
        print("   identical block indices:", idx[:20], "..." if len(idx) > 20 else "")

    # Mittelwert über alle Blöcke -> "Periodesurrogate" und Abweichung
    mean_block = blocks.mean(axis=0)
    dev = np.abs(blocks - mean_block).mean(axis=1)
    print(f"\nMittlere Abweichung vom Blockmittel: mean={dev.mean():.0f} median={np.median(dev):.0f} max={dev.max():.0f}")
    worst = np.argsort(dev)[::-1][:10]
    print("   schlimmste Blöcke:", [(int(i), round(float(dev[i]))) for i in worst])

    # Wellenform eines mittleren Blocks exportieren (für Sichtprüfung)
    b = blocks[int(np.argmin(dev))]
    print("\n== Periode (schleppenärmer Block), erste 64 Samples L ==")
    print(np.array2string(b[:64].astype(int), max_line_width=200))
    print("== letzte 32 Samples dieser Periode ==")
    print(np.array2string(b[-32:].astype(int), max_line_width=200))

    # Hat JEDE Periode einen Sprung an derselben Stelle? -> Sprung pro Blockindex
    step_at = collections.Counter()
    for i in range(m-1):
        d = blocks[i+1, 0] - blocks[i, CH-1]
        # Grober Test: ist der Übergang i->i+1 (also Zeilenende->Zeilenanfang) besonders?
    # Besser: mittlere Spitzenspalten pro intra-Block-Position
    intra = np.abs(np.diff(blocks.astype(np.float64), axis=1)).mean(axis=0)
    top = np.argsort(intra)[::-1][:10]
    print("\n== intra-Block-Sprünge (mittele |d| je Position im 352-Block) Top10 ==")
    print([(int(i), round(float(intra[i]),1)) for i in sorted(top)])

    # Und der Übergang Zeilenende->Zeilenanfang im Vergleich:
    trans = np.abs(blocks[1:,0].astype(np.float64) - blocks[:-1,CH-1].astype(np.float64))
    print(f"Transition Ende->Anfang: mean={trans.mean():.1f} p99={np.percentile(trans,99):.1f} max={trans.max():.1f}")
    print(f"  vs. intra-Block-Mittel: {intra.mean():.1f}")

if __name__ == "__main__":
    main()