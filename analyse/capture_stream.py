# -*- coding: utf-8 -*-
"""capture_stream.py — Roh-Capture des /stream.wav (HTTP chunked) auf Datei.

Aufruf: python capture_stream.py <url> <secs> <outfile>
Waehlt bewusst Raw-Socket (kein requests), damit die exakten Chunk-Groessen
des Servers sichtbar bleiben.
"""
import socket, sys, time, urllib.parse

url = sys.argv[1] if len(sys.argv) > 1 else "http://airplay-usb.local:8080/stream.wav"
secs = float(sys.argv[2]) if len(sys.argv) > 2 else 12.0
out = sys.argv[3] if len(sys.argv) > 3 else "live_capture.pcm"

u = urllib.parse.urlsplit(url)
host = u.hostname
port = u.port or 80
path = u.path or "/"
auth = ""
if u.username:
    import base64
    tok = base64.b64encode(f"{u.username}:{u.password or ''}".encode()).decode()
    auth = "Authorization: Basic " + tok

s = socket.create_connection((host, port), timeout=10)
s.settimeout(10)
req = f"GET {path} HTTP/1.1\r\nHost: {host}:{port}\r\nUser-Agent: capture_stream/1.0\r\n{auth}\r\nConnection: close\r\n\r\n"
s.sendall(req.encode())

buf = bytearray()
t0 = time.time()
while time.time() - t0 < secs:
    try:
        d = s.recv(65536)
    except socket.timeout:
        break
    if not d:
        break
    buf += d

s.close()
open(out, "wb").write(bytes(buf))
print(f"capture {len(buf)} bytes in {time.time()-t0:.1f}s -> {out}")