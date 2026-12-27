# ESP32-S3 = AirPlay-Empfänger — zwei Ausgabe-Varianten

AirPlay kommt per WLAN rein und wird entschlüsselt/decodiert (ALAC, 44.1 kHz).
Es gibt **zwei koexistierende Ausgabe-Varianten** (eigene YAML je Variante):

| Variante | YAML | Ausgabe |
|---|---|---|
| **USB** | `airplay-usb.yaml` | externer USB-Soundkarte (UAC 1.0, z. B. CM108-Dongle) an OTG-Port |
| **Gateway** | `airplay-gateway.yaml` | HTTP-Audio-Stream im LAN (Icecast/Internetradio-artig) |

Beide nutzen dieselbe AirPlay-Component (`inventor7777/ESPHome-AirPlay`) und
dasselbe Board (ESP32-S3 mit PSRAM, `framework: esp-idf`).

## Variante Gateway: HTTP-Audio-Stream

Statt einer physischen Soundkarte gibt der ESP32 den empfangenen Stream als
**HTTP-Audio-Stream** (WAV/PCM16, Chunked-Transfer) im LAN heraus. Jedes Gerät,
das eine URL öffnen kann, verbindet sich damit:

```
http://<IP-des-ESP32>:8080/stream.wav
```

Clients: VLC (Medien → Netzwerk-Stream), Browser, Smartphone-Apps, Radio-Apps,
Snapcast/LMS als weitere Sendekette denkbar. Der ESP32 agiert hier **nicht als
Steuerungs-Server**, sondern nur als simpler Stream-Endpunkt.

### Mini-Web-UI (eingebaut, keine Flash-Partition nötig)

Ruft man `http://airplay-gateway.local:8080/` im Browser auf, liefert der
selbe Server eine kleine Player-Seite (als Raw-String im Komponenten-Quelltext,
deshalb kein separates FS-Image):

| Pfad | Inhalt |
|---|---|
| `/`, `/index.html` | HTML-Player: Play/Stop, Pegel-Oszilloskop, Live-Statistik |
| `/stats.json` | JSON-Zähler (Clients aktiv/gesamt/langsam, Bytes gesendet/verworfen) |
| `<mount>` (Default `/stream.wav`) | der eigentliche Audio-Stream (unverändert) |

Der Player dekodiert den Int16-PCM-Stream per `fetch()` + Web Audio
(ScriptProcessorNode). Das funktioniert in Chrome/Edge/Firefox zuverlässig;
iOS Safari kann Streaming-`fetch` je nach Version zickig sein — dort notfalls
`/stream.wav` direkt in VLC/Sdatei-Apps öffnen. Die Seite selbst ist offen
(LAN-Privatbetrieb); wenn `stream_password` gesetzt ist, fragt der Player beim
Play-Klick nach dem Passwort und hängt es als Basic-Auth-AnHeader an den
Stream-Fetch.

Konfiguration (in `airplay-gateway.yaml`):

| Option | Default | Bedeutung |
|---|---|---|
| `sample_rate` | 44100 | muss zum AirPlay-Stream passen (44,1 kHz, kein Resampling → bit-exakt) |
| `bits_per_sample` | 16bit | PCM |
| `num_channels` | 2 | Stereo |
| `port` | 8080 | HTTP-Port |
| `mount` | /stream.wav | Stream-Pfad; `/` und `/stats.json` sind Fest-entrypoints, alles andere → 404 |
| `max_clients` | 4 | gleichzeitige Lausche |
| `buffer_size` | 65536 | Ringpuffer (wird auf Zweierpotenz, min. 64 KiB, aufgerundet) |
| `stream_password` | — | optional Basic-Auth (Username egal) |

Bauliche Hinweise: Der Ringpuffer bremst den Producer mit Backpressure (Timeout),
langsame Clients (mehr als eine Ringkapazität zurück) werden vom Server getrennt,
statt die AirPlay-Pipeline zu blockieren. Ohne aktive Clients wird verworfen
(discard), damit der AirPlay-Empfang nie steht. Algorithmus wurde per
Einzelfaden-Simulation verifiziert (T1–T4: discard, bit-exakter Fan-out,
Trennung langsamer Clients, Multi-Client-Konsistenz).

**Warum kein Bluetooth/A2DP?** Der ESP32-S3 hat **kein Bluetooth Classic** —
A2DP als *Source* ist auf diesem Chip prinzipbedingt unmöglich. HTTP-Stream ist
die universalste LAN-Option (jedes IP-fähige Gerät). Wer echtes A2DP als Ausgabe
braucht, müsste auf einen klassischen ESP32 (ohne S3-Suffix) ausweichen.

## Hardware

| Teil | Anmerkung |
|---|---|
| ESP32-S3-Devboard mit PSRAM | OTG an GPIO19 (D−) / GPIO20 (D+); USB-C-Port des Devkits = OTG-Port |
| Standard-USB-Soundkarte | beliebiger UAC-1.0-Dong (CM108/SSS), Line-out -> Amp/Aktivlautsprecher |
| Optional: aktives USB-Hub | nur falls das Devboard der Soundkarte nicht genug VBUS (5 V) liefert |
| Netzteil | das Board braucht eigenen Netzteil-Anschluss; USB-Dongs aus dem Bus funktionieren meist mit < 100 mA |

## Flashen

```bash
# secrets.yaml: wifi_ssid / wifi_password eintragen
esphome compile airplay-usb.yaml          # USB-Variante
esphome compile airplay-gateway.yaml      # Gateway-Variante
esphome upload <yaml>                      # erster Flash ueber USB (COM-Port)
esphome dashboard <yaml>                   # danach alles per OTA/Web-UI
```

Das Gerät taucht im Control Center des iPhones als AirPlay-Lautsprecher auf.

## Hinweis zu Formaten

- AirPlay/RAOP liefert fest **44.1 kHz / 16-bit / Stereo**.
- Default-Konfiguration: `sample_rate: 44100` -> bit-exakter Pfad ohne Resampling.
- Falls die alte USB-Karte nur 48 kHz aushandelt (USB-Variante): auf `48000`
  setzen, dann übernimmt der native Resampler der speaker_pipeline.
- Die Gateway-Variante hat diesen Punkt nicht: Sie erfindet das Format selbst
  (WAV-Header wird aus der Speaker-Konfiguration erzeugt).
- Diagnose-Sensoren (`decode_errors`, `output_drops`, `late_frames`) zeigen, ob
  das Setup stabil laeuft: alle sollten bei 0 bleiben.

## Bauen unter Windows

`esphome compile` darf **nicht aus Git Bash/MSYS** gestartet werden — der ESP-IDF-Installer
bricht dann mit "MSys/Mingw is not supported" ab. Über PowerShell bauen:

```powershell
$env:MSYSTEM=""
esphome compile airplay-usb.yaml
```

Die fertigen Artefakte liegen in `.esphome/build/airplay-usb/build/`:
`airplay-usb.bin` (App, ~870 KB), `firmware.factory.bin`, `firmware.ota.bin`,
`firmware.elf` (mit Symbolen). Die Partitionstabelle nutzt OTA-Dual-App
(app0/app1 je 1.75 MB) + NVS.

## Quellen

- https://github.com/inventor7777/ESPHome-AirPlay (AirPlay-Component, GPL-3.0)
- https://github.com/esphome/esphome/pull/11728 (`usb_audio`, gemergt 10/2026)
- https://components.espressif.com/components/espressif/usb_host_uac (UAC-Host-Treiber)
