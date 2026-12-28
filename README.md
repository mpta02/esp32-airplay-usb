# ESP32-S3 = AirPlay-Empfänger — zwei Ausgabe-Varianten, eine davon DUAL

AirPlay kommt per WLAN rein und wird entschlüsselt/decodiert (ALAC, 44.1 kHz).
Es gibt **zwei koexistierende Ausgabe-Varianten** (eigene YAML je Variante):

| Variante | YAML | Ausgabe |
|---|---|---|
| **USB (Dual)** | `airplay-usb.yaml` | **beides gleichzeitig:** externe USB-Soundkarte (UAC 1.0 oder 2.0 mit Full-Speed-Wiedergabe) an OTG-Port **und** HTTP-Stream-Gateway im LAN (Fan-out, siehe unten) |
| **Gateway** | `airplay-gateway.yaml` | nur HTTP-Audio-Stream im LAN (Icecast/Internetradio-artig) |

➜ **Dual-Ausgabe in einer Firmware:** Die USB-Variante hat einen eigenen
Fan-out-Speaker (`components/fan_out`), der jeden Chunk **gleichzeitig** an
beide Ausgänge schreibt. Der HTTP-Stream bleibt bei 44,1 kHz, 16 Bit, Stereo.
Der USB-Speaker handelt das USB-Wiedergabeformat aus und passt seinen Zweig bei
Bedarf daran an.

Beide nutzen dieselbe lokale AirPlay-Component in `components/airplay` und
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
| `/stats.json` | JSON-Zähler in **zwei Ebenen**: `stream_active`/`stream_total` (echte Audio-Stream-Verbindungen) + `clients_active`/`clients_total` (alle TCP-Verbindungen inkl. Status-Polls), dazu langsam/Bytes |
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
| `max_clients` | 6 | gleichzeitige Lausche (Browser-Bursts haben Puffer; siehe Leck-Fix) |
| `buffer_size` | 65536 | Ringpuffer (wird auf Zweierpotenz, min. 64 KiB, aufgerundet) |
| `stream_password` | — | optional Basic-Auth (Username egal) |

Bauliche Hinweise: Der Ringpuffer bremst den Producer mit Backpressure (Timeout),
langsame Clients (mehr als eine Ringkapazität zurück) werden vom Server getrennt,
statt die AirPlay-Pipeline zu blockieren. Ohne aktive Clients wird verworfen
(discard), damit der AirPlay-Empfang nie steht. Algorithmus wurde per
Einzelfaden-Simulation verifiziert (T1–T4: discard, bit-exakter Fan-out,
Trennung langsamer Clients, Multi-Client-Konsistenz).

**Client-Slot-Leck (behoben 2026-12-28):** Ein Stream-Client-Task, dessen
Peer stumm verschwindet (Tab geschlossen, Sleep, WLAN weg) und zu dem gerade
keine Audio läuft, hing bisher ewig in seiner `vTaskDelay`-Warteschleife —
er las den Socket nie und merkte nicht, dass der Peer fort ist. Jeder
derartige Zombie belegte dauerhaft einen von `max_clients` Slots; nach
`max_clients` Reloads wies der Server alles ab („nichts mehr erreichbar"),
während der AirPlay-Empfang lief. Fix (drei Bausteine):
1. **FIN/RST-Probe:** Im Idle-Zweig der Streaming-Schleife alle 2 ms ein
   `recv(MSG_DONTWAIT)` — FIN (0) bzw. RST (-1) gibt den Slot sofort frei.
2. **TCP-Keepalive** (idle 10 s, intvl 5 s, cnt 3) für stumme Peers.
3. **Robuster accept-Loop:** Fehler (z.B. EMFILE) beenden den Server nicht
   mehr dauerhaft, sondern 1-s-Backoff + Weiterversuch.
Verifiziert durch controlled Experiments: Reload-Serien, Idle-Verbindungen
und hart geschlossene Stream-Verbindungen geben ihre Slots wieder frei.

### Status-/Debug-Unterseite `/debug` (Web-UI)

Die Player-Seite hat einen Link „Status & Debug →" zu `http://airplay-usb.local:8080/debug`:
eine dunkle Statusseite mit Auto-Refresh (2 s, abschaltbar), die zwei Endpunkte
auswertet und alles als Tabellen rendert:

| Pfad | Inhalt |
|---|---|
| `/debug` | HTML-Statusseite (holt `/debug.json` + `/stats.json`, rendert verschachtelte JSON-Objekte als Tabellen) |
| `/debug.json` | Roh-JSON des konfigurierten `status_provider` (ohne Provider: 501) |

Der Inhalt kommt aus dem optionalen YAML-Key `status_provider: !lambda` am
`http_audio_stream`-Speaker. Das Lambda liefert ein JSON-Fragment; die Seite
rendert beliebige Verschachtelung automatisch. Die Dual-Variante meldet:

- `system`: uptime_s, heap_free, heap_min_free, wifi_verbunden, wifi_rssi
- `ausgaenge`: usb_karte, usb_laufen, usb_geplayed_out, web_stream_zuschauer (= echte Stream-Zuschauer), web_stream_gesamt (= Stream gesamt), http_verbindungen_aktiv (= alle TCP-Verbindungen ohne Stream), http_verbindungen_gesamt
- `quelle`: airplay_aktiv

**Wichtige Constraint:** Das Provider-Lambda läuft auf dem HTTP-Client-Task →
nur threadsichere Accessor (Atomics, ESP-IDF-C-APIs), keine Entity-State-Stringe.
ESP-IDF wird mit `-fno-exceptions` gebaut: das Lambda darf nie werfen.

**Compile-Fallen (aus Prob und Blut gelernt):** ESP-IDF-Header (`esp_system.h`,
`esp_wifi.h`) müssen über den Komponenten-C++-Header (`speaker/
http_audio_stream.h`) eingebunden werden — das generierte `esphome.h` bindet
den Header ein, `main.cpp` bindet `esphome.h` ein, damit stehen die Header
auch den YAML-Lambdas zur Verfügung. Ein `#include` direkt in einer YAML-Lambda
bleibt im Funktionskörper und ist dort für `extern "C"`-Header illegal; ein
Modul-Attribut `includes` in der Component-Python-Datei wird von ESPHome
nicht automatisch eingesammelt. Außerdem: Ab ESP-IDF 6 heißt der AP-Info-Typ
`wifi_ap_record_t` (nicht mehr `esp_wifi_ap_info_t`).

### Dual-Ausgabe: die Fan-out-Component (`components/fan_out`)

Die USB-Variante spielt den Stream **gleichzeitig an beide Ausgänge**. Dahinter
steht eine eigene, lokale Speaker-Component, weil ESPHome von Haus aus keinen
Multi-Output-Speaker mitbringt:

- **Warum nicht zwei `media_player`?** `media_source::MediaSource` (die
  AirPlay-Quelle) hat genau **einen** `listener_`. Zwei `speaker_source`-
  media_player, die sich dieselbe Quelle teilen, überschreiben sich
  gegenseitig (`set_listener` ist ein Einzel-Pointer). Deshalb: **ein**
  media_player auf den Fan-out; der Fan-out ist selbst ein `speaker::Speaker`
  und verteilt an die Kinder.
- **Was der Fan-out durchreicht:** `play()` (Rückgabe = **Maximum** dessen, was
  die Kinder angenommen haben — FIX 2026-12-28: war anfänglich Minimum; dann genügt
  EIN totes Kind (z. B. fehlende USB-Karte) und die ganze Quelle stockt auf „Stille",
  obwohl der andere Ausgang lief. Mit Maximum zählt `consumed` exakt mit der
  Realtime-Rate, solange IRGENDEIN Kind annimmt),
  `start/stop/finish/drain`, `set_pause_state`, Volume/Mute, `has_buffered_data()`
  (any) — und das **Stream-Format lazy in `play()`** (die Basis-Setter
  `set_audio_stream_info` ist non-virtuell; der media_player setzt das Format
  nur auf den Fan-out, der es dann an die Kinder weiterreicht).
- **Frames/Counter:** Jedes Kind meldet verbrauchte Frames über seinen
  Output-Callback; der Fan-out leitet alles weiter. Der media_player zählt
  `pending_frames` CAS-gesichert (Underflow-clamp) — doppelte Frames durch
  zwei Kinder sind daher harmlos (höchstens etwas zu früh gemeldter Fortschritt).
- **YAML-Reihenfolge ist verbindlich:** Kinder (`usb_spk`, `http_spk`) **vor**
  dem `fan_out`-Eintrag in der `speaker:`-Liste (Codegen löst Referenzen per
  `cg.get_variable` in Listenreihenfolge auf).
- **Verhalten ohne USB-Karte:** Das USB-Kind blockiert in `play()` höchstens
  sein Timeout-Budget pro Chunk; mit der Maximum-Semantik läuft die HTTP-Ausgabe
  unbeeinflusst weiter (die Quelle sieht die Bytes des lebenden Kindes).

**Warum kein Bluetooth/A2DP?** Der ESP32-S3 hat **kein Bluetooth Classic** —
A2DP als *Source* ist auf diesem Chip prinzipbedingt unmöglich. HTTP-Stream ist
die universalste LAN-Option (jedes IP-fähige Gerät). Wer echtes A2DP als Ausgabe
braucht, müsste auf einen klassischen ESP32 (ohne S3-Suffix) ausweichen.

## Hardware

| Teil | Anmerkung |
|---|---|
| ESP32-S3-Devboard mit PSRAM | OTG an GPIO19 (D−) / GPIO20 (D+); USB-C-Port des Devkits = OTG-Port |
| Standard-USB-Soundkarte | UAC 1.0 oder 2.0 mit PCM-Wiedergabe im Full-Speed-Modus, beispielsweise ein CM108-Dongle oder ein Mischpult mit passendem USB-Modus |
| Optional: aktives USB-Hub | nur falls das Devboard der Soundkarte nicht genug VBUS (5 V) liefert |
| Netzteil | das Board braucht eigenen Netzteil-Anschluss; USB-Dongs aus dem Bus funktionieren meist mit < 100 mA |

Beim YD-ESP32-S3 führt die rückseitige Brücke `USB-OTG` die 5-V-Schiene auf
VBUS der nativen Buchse `USB`. `IN-OUT` gehört zum 5-V-Pin der Stiftleiste.
Bei einem abweichenden Board die Belegung vor dem Löten prüfen. Das Board
über `COM` speisen und am nativen Port VBUS gegen GND messen. Die CC-Pins der
YD-Buchse haben feste Pulldowns. Für den Host-Test eignet sich ein passiver
USB-C-auf-USB-A-OTG-Adapter mit Datenleitungen. Ein USB-Mischpult kommt an
`USB`, der Flash- und Loganschluss bleibt `COM`. Bei gebrücktem VBUS darf am
nativen Port keine zweite Stromquelle angeschlossen werden.
[Herstellerschaltplan](https://github.com/vcc-gnd/YD-ESP32-S3/blob/main/5-public-YD-ESP32-S3-Hardware%20info/YD-ESP32-S3-SCH-V1.4.pdf)

## Flashen

Für den USB-Build ESPHome 2026.12.2 oder neuer verwenden. Für einen
reproduzierbaren Test wurde ESPHome 2026.12.2 verwendet. Die Zugangsdaten
stehen in der lokalen, von Git ignorierten `secrets.yaml`.

```bash
# secrets.yaml: wifi_ssid / wifi_password eintragen
esphome compile airplay-usb.yaml          # USB-Variante
esphome compile airplay-gateway.yaml      # Gateway-Variante
esphome upload airplay-usb.yaml --device COM4   # COM-Port bei Bedarf anpassen
esphome dashboard <yaml>                   # danach alles per OTA/Web-UI
```

Das Gerät taucht im Control Center des iPhones als AirPlay-Lautsprecher auf.

## USB-Audioformate

- Der AirPlay-Eingang und der WAV-Stream arbeiten mit 44,1 kHz, 16 Bit und Stereo.
- USB wählt ein vom Gerät angebotenes PCM-Format. Stereo hat Vorrang, danach
  folgen Mehrkanalmodi mit L/R auf dem ersten Paar und Monomodi mit L/R-Mix.
  Bei Stereo ist 44,1 kHz bevorzugt, gefolgt von 48 kHz. Die Firmware resampelt
  bei Bedarf und packt PCM in die vom Gerät gemeldeten Sample-Slots.
- Der ESP32-S3 arbeitet mit USB Full Speed. Ein Gerät braucht einen passenden
  PCM-Wiedergabemodus mit einem isochronen OUT-Endpunkt, der in das 600-Byte-FIFO
  passt. High-Speed-pflichtige Geräte und proprietäre Treiber bleiben außerhalb
  dieses Setups. Ein Mischpult mit wählbarem USB-Modus lässt sich meist in seinem
  Class-Compliant-Modus und mit 44,1 oder 48 kHz betreiben. Der UAC1-Treiber
  wertet keinen separaten Feedback-Endpunkt aus. Der UAC2-Treiber unterstützt
  explizites Feedback, aber kein implizites Feedback über einen Capture-Stream.
- Diagnose-Sensoren wie `decode_errors`, `output_drops` und `late_frames`
  zeigen Störungen in der AirPlay-Pipeline an.

## Endpunkte

| Endpunkt | Variante | Anbindung | Hinweise |
|---|---|---|---|
| PC/Laptop (Klinke **oder USB-Dock/Hub**) | Gateway | Browser → `http://airplay-gateway.local:8080/` oder VLC → Netzwerk-Stream | Siehe Dock-Abschnitt unten |
| Smartphone/Tablet per USB-C-/Lightning-DAC | Gateway | Browser oder VLC-App am Gerät | DACs sind Standard-UAC, bus-powered meist ausreichend |
| TV-Box/Streamer (Android, Kodi, VLC, Radio-App) | Gateway | URL-Eingabedialog des Players | jeder HTTP-fähige Player tut es |
| Externe USB-Soundkarte direkt am ESP32 | USB | Karte → ESP32-OTG-Port (COM-Port bleibt frei für Flashen) | ESP32 ist USB-Host für passende UAC1- und UAC2-Wiedergabegeräte |

### USB-Docks/Hubs (Audio + HDMI + Netzwerk in einem) — was zu beachten ist

- **Nur der Audio-Anteil wird genutzt.** Ein Dock, der USB-Audio, HDMI und
  Ethernet kombiniert, wird vom Client-Betriebssystem als Standard-UAC-Audio
  erkannt (WASAPI/CoreAudio/PulseAudio) — HDMI und LAN bleiben ungenutzt, es
  braucht keine Treiber und nichts zu konfigurieren. Der Audio-Ausgang des Docks
  ist damit einer der universellsten Endpunkte überhaupt.
- **Samplerate:** Der Gateway-Client passt die Rate bei Bedarf an sein lokales
  Gerät an. In der USB-Variante handelt der ESP32 die Rate beim Anstecken aus.
- **Versorgung (nur USB-Variante mit Hub):** hängt die Soundkarte hinter einem
  passiven Hub am ESP32, kann die VBUS-Versorgung knapp werden → aktives Hub
  bevorzugen. Der Hub selbst wird vom USB-Host des ESP32 nur als Verteiler
  gesehen; gebunden wird ausschliesslich die Audio-Class-Interface.
- **Komposite Geräte an der USB-Variante:** Wenn Dock *und* Soundkarte dasselbe
 composite USB-Gerät sind (Audio+Video+NIC in einem Chip), kann der ESP32-UAC-
  Host unter Umständen nur einen Teil des Komposit-Descriptors binden. Die
  safe Kombination ist dann: **Gateway-Variante** auf dem ESP32, Dock als
  Client-Gerät — das ist ohnehin der universellste Pfad.
- **Gleichzeitige Endpunkte:** Der Gateway-Fanned bit-exakt an alle Clients
  (per Simulation verifiziert); langsame Clients werden getrennt statt die
  AirPlay-Pipeline zu blockieren.

## Sichtbarkeit: Quelle (AirPlay) und Senke (USB-Soundkarte)

Beide Seiten der Strecke sind als ESPHome-Entitäten sichtbar — live, ohne
Serial-Kabel, über die native API (Port 6053; Dashboard, Home Assistant oder
die Skripte unten):

**Quelle (Eingang):** Die AirPlay-Component exposent bereits
`AirPlay Active` (binär: streamt gerade?), `AirPlay Client` (Gerätename des
Senders), `AirPlay Title/Artist/Album` (MetaDATA) sowie die Diagnose-Zähler
`Decode Errors`, `Output Drops`, `Concealed Packets`, `Late Frames`.

**Senke (Ausgang, USB-Variante):** Template-Sensoren lesen direkt
die öffentlichen State-Accessor der Komponenten:

| Entity | Quelle im Code | Bedeutung |
|---|---|---|
| `USB-Soundkarte verbunden` (binär) | `AutoUSBSpeaker::is_speaker_available()` | true, sobald ein PCM-Wiedergabemodus geöffnet ist, auch im Idle |
| `USB-Soundkarte Zustand` (Text) | Verbindung und Wiedergabe | wartet auf Karte, prüft USB-Audioformat, kein passender Modus, verbunden oder Host-Fehler |
| `Web-Stream Zuschauer` (Text, nur Dual) | `HttpAudioStreamSpeaker::get_active_clients()/get_total_clients()` | `N aktiv / M gesamt` — wer horcht gerade |

Beim Abziehen wird der USB-Status zurückgesetzt. Eine erneut oder neu
angesteckte Karte wird ohne Neustart geprüft. Der HTTP-Stream läuft auch
während des Aushandelns und bei fehlender Karte.

Nach dem Flashen im Log nach `USB audio playback host` und beim Anstecken nach
`UAC1` oder `UAC2` mit Rate, Kanalzahl und Slotbreite suchen. Der
USB-Verbindungsstatus steht zusätzlich in `/debug.json` unter
`ausgaenge.usb_status`. Den Hardwaretest mit einem 44,1-kHz-Dongle, einem
48-kHz-Gerät und dem Mischpult durchführen. Während eines AirPlay-Streams die
Karte einmal abziehen und wieder anstecken und Ton auf beiden Ausgängen prüfen.

### Monitoring-Skripte (AI2-Arbeitsverzeichnis, `scripts/`)

| Skript | Zweck |
|---|---|
| `api_monitor.py [host] [--seconds N]` | listet alle Entitäten + zeigt Zustandsänderungen live (Hot-Plug-Test: Karte stecken/ziehen) |
| `api_list_entities.py [host]` | einmaliger Entitäten-Dump (Schnellcheck nach Flash) |
| `api_logs.py [host] [--seconds N]` | Log-Mitschnitt **über das Netzwerk** — umgeht ein stilles COM4 komplett |
| `api_bootlog.py [host] [comport]` | löst per DTR/RTS-Hardtreset (CH343) einen Neustart aus und schreibt das Boot-Log |
| `smoke_test.py [host]` | Smoke-Test der Fan-out-Weitergabe: Volume/Mute/Play/Pause/Stop über die API |
| `check_usb.ps1` / `check_gateway.ps1` | mDNS-/Ping-/Endpoint-Livecheck je Variante |

**Merkwürdigkeit „COM4 still“ (gelöst für die Praxis):** Flashen über COM4
(CH343) funktioniert, aber ein Serial-Reader bekommt 0 Bytes — vermutlich
Wiring/TX des Devkits. Für jede Ferndiagnose genügt der API-Weg:
`api_logs.py` abonniert `SubscribeLogsRequest` — **wichtig:** ohne
`log_level`-Argument bleibt die Subscription auf `LOG_LEVEL_NONE`, und das
Gerät filtert dann alles heraus (das ist die einzige Ursache für „0 Zeilen“).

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
- https://components.espressif.com/components/espressif/usb_host_uac (UAC 1.0)
- https://components.espressif.com/components/averyy/usb_host_uac2 (UAC 2.0)
