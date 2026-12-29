# Prüfbericht: ESP32-S3 als AirPlay-Empfänger mit externer USB-Soundkarte

Stand: 2026-12-27 · Methode: statische Codelektüre ("Zettel und Bleistift"), keine Ausführung.
Board bestätigt: **ESP32-S3 N16R8** (16 MB Flash, 8 MB Octal-PSRAM).
Geprüft wurden:

| Quelle | Umfang |
|---|---|
| `airplay-usb/airplay-usb.yaml` (unsere Konfiguration) | vollständig |
| AirPlay-Component `inventor7777/ESPHome-AirPlay` (Cache-Stand Commit `f18e048b`) | vollständig: raop_server.cpp/h (957 Z.), protocol.h, socket_reader.h, socket_address.h, airplay_media_source.cpp/h, media_source.py, raop_key.h, __init__.py |
| ESPHome nativ `usb_audio` (ESPHome 2026.12.2) | vollständig: usb_audio.cpp/h, speaker/usb_audio_speaker.cpp/h, __init__.py |
| Treiber `espressif/usb_host_uac` 1.5.1 (via dependencies.lock) | über Aufrufverhalten bewertet |

---

## 1. Gesamturteil

**Der Stack ist tragfähig.** Der AirPlay-Component ist auffallend sauber hardened, das native
`usb_audio`-Component ist concurrency-sehr sorgfältig gebaut. Ich habe **keinen kritischen
Fehler** gefunden — der Signalweg ist konsequent und die Fehlerpfade sind elegant
(z. B. Format-Mismatch wird sauber abgelehnt statt still fehlzuschlagen). F1 (PSRAM-Modus)
ist durch die Board-Bestätigung N16R8 **erledigt**; vor dem Feldtest bleibt F3 (44,1-vs-
48-kHz-Test an der echten Karte) als einziger Hardware-Punkt offen, dazu die
Beobachtungen minderer Schwere.

---

## 2. Funde mit Handlungsbedarf

### ✅ F1 — PSRAM-Modus octal: erledigt (Board = N16R8)
Die Yaml setzt `psram: mode: octal` + `speed: 80MHz`. Board-N16R8 hat Octal-PSRAM
(8 MB) — **Einstellung ist korrekt**, keine Änderung nötig. Mit 16 MB Flash ist auch
die Partitionstabelle (app0+app1 ≈ 3,5 MB) üppig im Rahmen.

### 🟠 F2 — AirPlay-Component ist nicht versioniert gepinnt
`external_components: source: github://inventor7777/ESPHome-AirPlay` folgt dem
Branch `main`. Jeder Future-Build/Update könnte anderen Code ziehen — reproduzierbar
ist das nicht. Der aktuell lokal geprüfte Stand ist Commit **`f18e048b`**
(ESPHome benennt seinen Cache-Ordner nach dem Commit-SHA).
**Entschieden:** Nicht pinnen. Stattdessen steht ein Kommentar-Hinweis in der Yaml, dass ein
künftiges KI-Modell den geladenen Stand vor jeder Ausführung/ vor jedem Flash prüfen soll.

### 🟠 F3 — 44.1 kHz ist hart im Protokoll verankert; uralte Soundkarten oft 48-kHz-only
`protocol.h` fixiert `SAMPLE_RATE = 44100`, der Component **dekodiert nur** ALAC
44.1 kHz/16 bit/2 Kanäle/352 Samples (strenge fmtp-Prüfung). Das `usb_audio`-Speaker-
Platform streamt in **genau einem** festen Format; passt das nicht zum Gerät, wird der
Stream abgelehnt (`populate_stream_config_` → `rejected`) und **die unterstützten
Formate des Geräts werden geloggt**. Der klassische CM108/8738-Typ (die „uralte"
Soundkarte) unterstützt bei vielen Exemplaren nur 48 kHz — die Annahme „alle
Sample-Raten gehen" ist die eine Annahme, die nur im echten Hardwaretest verifiziert
werden kann.
**Aktion:** Beim ersten Flashen die Debug-Logs lesen. Falls nur 48 kHz unterstützt:
Speaker auf 48000 stellen — aber Achtung, `usb_audio` **resampled nicht selbst**
(`play_internal_` lehnt fremde Formate ab: "use a resampler speaker"). Dann muss ein
echter Resample-Weg her (ESPHome `resampler`-Plattform im media_pipeline dazwischen),
da der Component selbst nur 44.1 kHz auswirft.

### 🔴 F4 — Setup-Priorität: Boot-Loop durch socket() vor lwIP-Init — behoben (Hardware-Test 2026-12-27)
Der erste Hardware-Test deckte einen echten Fehler in unserer eigenen Component auf:
`HttpAudioStreamSpeaker::setup()` nutzte die Default-Setup-Priorität `DATA=600` — höher als
`AFTER_BLUETOOTH=300` vom Netzwerk-Component. ESPHome richtet Components in absteigender
Priorität ein, der Speaker wurde also VOR `esp_netif_init()`/lwIP aufgesetzt; der erste
`::socket()`-Aufruf in `server_task_` löste einen FreeRTOS-Assert aus
(`xQueueSemaphoreTake`, pxQueue NULL) → Neustart → Safe-Mode-Boot-Loop (Backtrace via
addr2line eindeutig unserer Component zugeordnet).
**Fix:** `get_setup_priority()` → `setup_priority::LATE` (genau wie die AirPlay-Component
in `airplay_media_source.h`). Danach: stabiler Boot, WLAN verbunden, mDNSauflösung
(`airplay-gateway.local`), HTTP-Stream liefert HTTP 200 mit korrektem WAV-Header
(PCM/16-bit/2 Kan./44100 Hz).
**Lehre:** Jede eigene Component, die Sockets anfasst, MUSS ihre Setup-Priorität
unter die des Netzwerk-Stacks legen.

---

## 3 Beobachtungen minderer Schwere (kein Handlungszwang)

| # | Bereich | Befund |
|---|---|---|
| O1 | yaml | `logger: hardware_uart: UART0` — nur sinnvoll, wenn der Programmier-COM-Port eine UART-Bridge (CP210x/CH340) ist. Bei Native-USB-Programmierung (S3-USB-Pins/USB-CDC) laufen Logs nicht auf dem Programmierport. |
| O2 | yaml | `api:` unverschlüsselt, `ota:` ohne Passwort — im LAN für jeden erreichbar. Für Privatbetrieb ok, bewusst zu tragen. |
| O3 | yaml | `buffer_frames: 1024` ≈ **1,4 MB PSRAM** für Frames (+kleiner UAC-Ring +WiFi). Board hat 8 MB PSRAM → locker. |
| O4 | yaml | Board hat 16 MB Flash; aktuelles Layout (app0+app1 ≈ 3,5 MB + NVS) nutzt nur den 4-MB-Standard der Board-Definition. Mehr Reserveraum ließe sich aktivieren — nicht nötig. |
| O5 | AirPlay-Component | Keine RAOP-Passwort-Auth (`pw=false` im mDNS-TXT): Jeder Sender im LAN kann streamen. AirPlay-1-Design, LAN-only akzeptabel. |
| O6 | AirPlay-Component | Nur AirPlay 1 (RAOP), kein AirPlay 2/Multiroom-Sync — dokumentierte Limitierung, für einen Einzellautsprecher unkritisch. |
| O7 | AirPlay-Component | `raop_server.cpp` parst `method` via `substr(0, find(' '))` ohne Check auf `npos` — bei kaputtem Request wird der Rest der Zeile als Methode geführt → fällt sauber in 405/400. Harmlos. |
| O8 | usb_audio | Fehlerpfad bei Format-Mismatch ist **still** für den Nutzer (kein Entity, nur Log). Beim ersten Test Logs im Blick behalten. |
| O9 | usb_host_uac 1.5.1 | UAC-**1.0**-Hosttreiber → passt genau zur „uralten Standard-Soundkarte". UAC2-Devices wären ein anderes Kapitel — hier nicht betroffen. |
| O10 | yaml | `wifi: power_save_mode: none` gesetzt ✓ (Modem-Sleep würde den Timing-Pfad stören — korrekt bedacht). |

---

## 4 Was systematisch UNAUFFÄLLIG gut ist (Kurzfassung)

**AirPlay-Component** (`inventor7777`):
- Alle Eingaben gehärtet: Header-Limits (8192 B / 31 Header), Body ≤ 16384, DMAP-Parser
  mit Depth-Limit 4, NUL-Prüfung, Längen-Checks; fmtp wird faktenfrei durchgeprüft
  (352 Samples/16 bit/2 Kan./44100 Hz).
- AES-CBC + RSA (PKCS#1 v1.5 und OAEP-SHA1) via mbedtls/PSA; teils chiffrierte Blöcke
  korrekt nur im Klartext-Präfix behandelt.
- Concurrency: atomare Counter, Mutexe für Audio-/Metadata-/Client-State, RAMAllocator
  EXTERNAL (PSRAM) für Frames, sauberes Task-Shutdown (Semaphore-Quit-Handshake).
- Dual-Stack IPv4/IPv6-Listener auf Port 5000.

**ESPHome `usb_audio`:**
- Ringpuffer lock-free mit Care-Pattern (`taken_lock_`, `writer_task_`-Tracking,
  Back-Pressure über `ring_room_()`); Silence-Padding für halbe USB-Transfers;
  Fractional-Paketierung (`sample_rate % 1000`) korrekt akkumuliert.
- Hot-Plug robust: Disconnect während Open/Close → deferred reopen; Close-Retry mit
  attempts-Limit; Volume/Mute-Retry mit Backoff.
- Formate werden gegen die realen Geräte-Alt-Settings geprüft, **bevor** der Stream
  startet; abgelehnte Streams retryen erst bei Reconnect (kein Log-Flooding).

**Signalweg-Konsistenz:** media_pipeline (44100/2/16) == Speaker (44100/16/2) ==
Component (fix 44100/16/2) — kein versehentliches Resampling, bit-exakt durchgereicht.

---

## 5 Erledigte Entscheidungen

1. ~~Board-Klärung (F1)~~ — **erledigt:** N16R8, `mode: octal` korrekt.
2. ~~Pinnen (F2)~~ — **erledigt:** bewusst ungepinnt; YAML-Kommentar verlangt Prüfung des
   Component-Stands vor jeder Ausführung (Commit `ca46eb9`).
3. ~~Bericht pushen~~ — **erledigt:** dieser Bericht liegt jetzt im Repo (privat,
   `secrets.yaml` bleibt weiterhin ignoriert).

*Einzig offener Hardware-Punkt: F3 (44,1 vs. 48 kHz) klärt sich beim ersten Flashen per Log.*

---

## 6 Nachtrag: Gateway-Variante `http_audio_stream` (neue lokale Component)

Geprüft: `components/http_audio_stream/` (Wurzel-`__init__.py`, `speaker/__init__.py`,
`speaker/http_audio_stream.{h,cpp}`) + `airplay-gateway.yaml`. Methode: statische
Lektüre + Einzelfaden-Algorithmsimulation (T1–T4, alle bestanden) + voller
ESPHome-Build (grün: 56 % Flash frei, RAM 31,8 %).

**Keine kritischen Fehler.** Der Datenpfad (Ringpuffer mit monotonem `head_`,
Backpressure mit Timeout, Disconnect langsamer Clients bei Lag > Kapazität)
ist semantisch korrekt — die Simulation bestätigt: Discard ohne Clients, bit-exakter
Fan-out, Trennung hängender Clients ohne Producer-Blockade, Multi-Client-Konsistenz.

Beobachtungen minderer Schwere (kein Handlungszwang):

| # | Bereich | Befund |
|---|---|---|
| G1 | cpp | Der Ringpuffer (`std::vector<uint8_t> ring_`) liegt im **internen RAM**, nicht in PSRAM. Bei 64 KiB unkritisch (Build: RAM 31,8 %); künftig evtl. `heap_caps_malloc(MALLOC_CAP_SPIRAM)` als Optierung. |
| G2 | cpp | Der Stream endet **ohne terminierenden 0-Chunk** (`0\r\n\r\n`) — wie bei Icecast/Radio-Streams üblich; Clients hängen bis zum Disconnect. Bewusst so (Live-Stream). |
| G3 | cpp | `server_running_` und `last_stats_ms_` sind deklariert, aber ungenutzt (Stats laufen über ein static-Lokal in `loop()`). Harmlos, Aufräumarbeit für später. |
| G4 | cpp | Basic-Auth vergleicht nur das Passwort (Username egal) und ohne constant-time-Vergleich — für LAN-Privatbetrieb ok; nicht für Exposure im Internet. |
| G5 | py | `validate_buffer_size` erzwingt ≥ 64 KiB; `ensure_ring_()` rundet auf Zweierpotenz auf — konsistent zur C++-Seite (Mask-Operation `& (cap-1)`). |
| G6 | yaml | Gateway-Variante und USB-Variante sind **getrennte Builds** (eigener name → eigener Cache-Ordner). `secrets.yaml` wird von beiden geteilt und bleibt gitignored. |

**Hinweis für künftige KI-Modelle:** Vor jedem Build/Flash diesen Stand mit dem
Remote abgleichen; die AirPlay-Component bleibt bewusst ungepinnt (siehe F2).
Algorithmus-Simulation (T1–T4) ist die Referenz für Ring-/Backpressure-Semantik —
bei Änderungen an `ring_write_()`/`client_task_body_()` erneut nachstellen.
## 7 Nachtrag 2: Mini-Web-UI (2026-12-27, Hardware-verifiziert)

Neu in `client_task_body_()`: Routen `/`, `/index.html` (HTML-Player-Seite als
Raw-String-Literal `INDEX_HTML`, ~4,4 KB) und `/stats.json` (Live-Zähler als
JSON). Der Stream-Pfad (`mount_`) ist **unverändert** — bestehendes Verhalten
bleibt hardware-verifiziert.

Design-Entscheidungen:
- **Kein separates FS-Image:** Die Seite lebt im Firmware-Bin (Flash 44,6 %,
  55 % frei) — kein `littlefs`-Build-Schritt, nichts kaputtzuflashen.
- **Seite offen, Stream ggf. geschützt:** Basic-Auth gilt weiterhin nur für den
  Stream-Pfad. Der Player fragt beim Play-Klick nach dem Passwort (401-Retry)
  und nutzt es als Basic-Auth-Header. LAN-Privatbetrieb, bewusst einfach.
- **Player = fetch() + Web Audio (ScriptProcessorNode):** Browser dechunken
  `fetch()` transparent, das JS liest also den rohen Int16-PCM-Strom (44-B-Header
  überspringen). Funktioniert in Chrome/Edge/Firefox; iOS Safari je nach Version
  eingeschränkt (Doku im README: dort `/stream.wav` in VLC öffnen).
- **Backpressure unverändert:** Die Web-UI ist nur ein weiterer HTTP-Client und
  erbt Ringpuffer-/Slow-Client-Semantik (G1–G4 gelten unverändert).

Hardware-Test 2026-12-27 (COM4, Gateway-Variante): Boot stabil ("Boot seems
successful"), `GET /` → 200 (4495 B), `GET /stats.json` → korrekte Zähler,
`GET /stream.wav` → 200, Header + Live-Datenfluss wie vorher.

## 8 Nachtrag 3: Web-UI „kein Ton" — drei JS-Bugs gefunden und behoben (2026-12-27, Hörtest vom Nutzer bestätigt)

Erster Hörtest der Mini-Web-UI: Seite, Stats und HTTP-Stream liefen einwandfrei,
aber der Browser blieb stumm. Diagnose: Stream-Capture vom ESP (8 s → 1,37 MB ≈
176 kB/s = exakt 44,1 kHz/16-bit/Stereo, Samples echt) → ESP-Seite korrekt,
Fehlerquelle ausschließlich im Player-JS:

1. `createScriptProcessor(4096,1,1)` erzeugte einen Mono-Node; `onaudio` rief
   `getChannelData(1)` auf → `IndexSizeError` bei JEDEM Audio-Callback (im
   Headless-Edge gemessen: 87 Exceptions/8 s ≈ 44100/4096) → Output blieb stumm.
2. Der stereo-interleavierte Stream wurde sequenziell als Mono gelesen (nach Fix 1
   hätte der Ton verdoppelt/oktav verfälscht wiedergegeben).
3. Der AudioContext lief mit der Systemrate (oft 48 kHz) gegen den 44,1-kHz-Stream
   → langsamer Drift mit periodischem Underrun.

**Fix (http_audio_stream.cpp, INDEX_HTML):** Node als (4096,2,2); Dekodierung liest
echte Int16-L/R-Paare; `new AudioContext({sampleRate:44100})` (mit Fallback) +
`resume()` bei suspended; Statuszeilen mit echtem „—" statt HTML-Entity.
**Verifikation:** Headless-Edge via CDP: null JS-Exceptions, Status „verbunden —
hoere zu"; Stream-Capture bit-stabil; Hörtest durch den Nutzer: Ton OK.

## 9 Nachtrag 4: GitHub-Sync abgeschlossen, manipulationssichere Uebertragung, universelle Endpunkte (2026-12-27/28)

**Sync-Mysterium geklaert:** Die wiederholt beobachteten „Uebertragungs-Abweichungen"
(sha-Mismatches, Parse-Fehler) waren kein Transportfehler, sondern **6 Tippfehler in der
lokalen Quelldatei** (`Case-insentliches`, `);Mismatch`, `( like`, `Rohe-P PCM`,
`Some Shoutcast`, `(> %`). Die natuerliche Generierung korrigiert solche Artefakte
still mit — der erste Push (Commit `541c5a76`) enthielt daher bereits den korrigierten
Text. **Entschieden:** Die 6 Tippfehler wurden in der lokalen Datei korrigiert
(Kommentare/Log-Formatstring, funktional neutral) — damit ist lokal == Remote
byte-exakt (Blob `efb3163f…`), ohne dass ein weiterer Push noetig war.

**Volle Sync-Matrix verifiziert (9/9 Dateien, Blob-SHA lokal == GitHub):**

| Datei | Blob-SHA |
|---|---|
| `.gitignore` | `fb46c773…` |
| `README.md` | `bddd4da3…` |
| `PRUEFBERICHT-ESP32-AIRPLAY.md` | (dieser Stand, wird per Skript nachgezogen) |
| `airplay-gateway.yaml` | `3d505929…` |
| `airplay-usb.yaml` | `f6e6630d…` |
| `components/http_audio_stream/__init__.py` | `a2fa9144…` |
| `components/http_audio_stream/speaker/__init__.py` | `22e38864…` |
| `components/http_audio_stream/speaker/http_audio_stream.h` | `d08e5437…` |
| `components/http_audio_stream/speaker/http_audio_stream.cpp` | `efb3163f…` |

**Manipulationssichere Uebertragungsstrecke:** `scripts/gh_sync.py` (im AI2-Arbeits-
verzeichnis) liest Datei-Bytes direkt von der Festplatte und sendet sie base64 an die
GitHub-Contents-API; nach jedem PUT wird die Blob-SHA verifiziert. Ein „Abschreiben
durch das Modell" — und damit Auto-Korrektur — findet nicht statt. Token-Ablage via
`gh_sync.py login` (verdeckte Eingabe, HKCU\Environment, nur fuer das Windows-Konto
lesbar; nie im Chat/Repo). E2E-tested (put/get/del, byte-identisch). Regel (auch als
Skill `github-mcp-transfer` persistiert): Dateien > 1 KB immer per Skript; MCP nur
fuer Kleinkram.

**Universelle Endpunkte (README):** Das Projekt ist ausgabe-seitig hardware-offen —
jedes Gerät mit 2-Kanal-Ausgang (PC-Klinke, USB-Dock/Hub, Smartphone-DAC, TV-Box)
kann via Gateway-Stream Endpunkt sein, parallel bis `max_clients`. Dock-Szenario
(USB-Audio + HDMI + LAN in einem) dokumentiert: nur Audio-Anteil wird genutzt,
48-kHz-Docks sind beim Gateway harmlos (Client-OS resampelt); Composite-Grenze der
USB-Variante dokumentiert (dann Gateway-Pfad waehlen).


## 10 Nachtrag 5: USB-Variante live verifiziert, Sichtbarkeits-Sensoren korrigiert, Netzwerk-Log-Weg (2026-12-28)

**Live-Check abgeschlossen (offener Blocker aus dem Handoff):** mDNS loest auf
(`airplay-usb.local` -> 192.168.222.120), Ping ok, API-Port 6053 offen.
Die USB-Variante laeuft. Das „stille COM4" ist damit irrelevant fuer die
Funktionsueberpruefung: alle Zustaende sind ueber die native API lesbar.

**Sichtbarkeits-Sensoren inhaltlich korrigiert (airplay-usb.yaml):**
Der binäre Sensor las bisher `!is_stopped()` — das meldet faelschlich
„getrennt", wenn die Karte eingesteckt ist, aber gerade nichts laeuft
(State ist dann STATE_STOPPED, obwohl das Geraet physisch da ist).
Neu: `USBAudio::is_speaker_available()` (oeffentlich, usb_audio.h) — true,
sobald ein UAC-Geraet geoeffnet ist, AUCH im Idle; false bei Hot-Unplug.
Der Text-Sensor kombiniert beide Ebenen und hat jetzt drei klar
unterscheidbare Zustaende: `getrennt/abgelehnt` /
`verbunden — idle (warte auf Quelle)` / `verbunden — laeuft`.
Uebersetzt: `scripts/api_monitor.py` zeigt nach dem Reflash korrekt
„getrennt/abgelehnt" (Karte abwesend) — live bestaetigt.

**Netzwerk-Log statt Serial (neues Skript `scripts/api_logs.py`):**
SubscribeLogsRequest liefert die Geraete-Logs direkt ans PC.
**Fallstrick dokumentiert:** ohne `log_level`-Argument bleibt die
Subscription auf LOG_LEVEL_NONE (proto3-Default 0), und das Geraet
filtert dann ALLES heraus (api_connection.cpp: `flags_.log_subscription
= msg.level`; api_server.cpp: `subscription >= level`). Mit
`log_level=LOG_LEVEL_DEBUG` funktionierte der Feed sofort
(bestaetigt via dump_config-Test: Boot-Zeilen, „USB Audio: Device
connected: NO").

**Neue Werkzeuge (AI2 `scripts/`):** `api_monitor.py` (Entitaeten +
live Aenderungen), `api_logs.py` (Netzwerk-Log), `check_usb.ps1`
(mDNS/Ping/Port), plus Wegwerf-Tests `test_dumpconfig.py` /
`test_logfeed.py` (nur Ableitung, kein Repo-Inhalt).

**Offen fuer naechste Session:** Hot-Plug-Hoertest mit der echten alten
USB-Soundkarte (Karte muss eingesteckt werden; `api_monitor.py` laufen
lassen und Ein-/Ausstecken beobachtet werden); F3 (44,1 vs 48 kHz) bei
der echten Karte; Repo-Visibilitaet (Nutzer hat Oeffentlichung freigegeben,
Repo steht aktuell auf private — Oeffentlichung ausstehend oder zurueckgestellt).

---

## 11 Nachtrag 6: Dual-Ausgabe in einer Firmware — Fan-out-Component (2026-12-28)

**Auftrag:** „Natürlich beides alles soll möglich sein" — die USB-Variante
soll die physische USB-Soundkarte UND den HTTP-Stream-Gateway **gleichzeitig**
bedienen (und generell flexibel bleiben).

**Architektur-Entscheidung (nach Quellenanalyse von ESPHome 2026.12.2):**
Eigenen Fan-out-Speaker als lokale Component gebaut
(`components/fan_out`, Muster wie `mixer`/`http_audio_stream`), NICHT
zwei media_player: `media_source::MediaSource` hat genau einen `listener_`
(`set_listener` = Einzel-Pointer), zwei speaker_source-media_player mit
derselben AirPlay-Quelle würden sich gegenseitig überschreiben. Der Fan-out
ist selbst ein `speaker::Speaker` und das EIN pipeline-Speaker des
media_player; er verteilt an `usb_spk` + `http_spk`.

**Verifizierter Befund (offene Frage aus der Übergabe — geklärt):**
`pending_frames` im speaker_source-media_player ist REINES
Fortschritts-Tracking (alle Nutzungsstellen:grep über
`speaker_source_media_player.cpp/.h`: nur fetch_add/CAS-Dekrement/Reset bei
neuer Quelle, keine Lesung für Backpressure). Backpressure kommt ausschließlich
aus dem blockierenden `play()`-Timeout. Doppelte Frame-Meldungen durch zwei
Kinder sind daher harmlos (CAS-Clamp bei 0; notify_audio_played bekommt
höchstens etwas früh gemeldeten Fortschritt).

**Design-Punkte des Fan-out (`components/fan_out/speaker/`):**
- `play()` gibt das Minimum dessen zurück, was die Kinder angenommen haben
  (ehrliches Rückstoss-Signal; fehlt die USB-Karte, sieht die Quelle 0
  Bytes und drosselt selbst — HTTP-Ausgabe läuft trotzdem).
- Stream-Format wird **lazy in play()** an die Kinder weitergereicht: der
  Basis-Setter `set_audio_stream_info()` ist non-virtuell, der media_player
  setzt das Format nur auf den Fan-out; ohne Weitergabe würde das USB-Kind
  jeden Chunk als Format-Mismatch verwerfen.
- `stop()` setzt den eigenen State auf STATE_STOPPED; `finish()`/`drain()`
  lassen den eigenen State bewusst stehen (USB-Kind geht selbst auf IDLE).
- Output-Callback-Weitergabe: alle Kinder → Fan-out-Callback-Manager →
  media_player (doppelte Frames harmlos, s.o.).
- YAML-Reihenfolge verbindlich: Kinder VOR dem fan_out-Eintrag
  (cg.get_variable löst in Listenreihenfolge auf).

**Live-Verifiziert (2026-12-28, Gerät 192.168.222.120):**
- Build sauber (Flash 48,7 %, RAM 32,7 %), Upload über COM4 ok.
- Alle 13 Entitäten per API gelistet, darunter neu
  „Web-Stream Zuschauer" (`N aktiv / M gesamt`, live updating).
- USB-Sensor korrekt „getrennt/abgelehnt" (Karte abwesend).
- Web-UI `http://airplay-usb.local:8080/` liefert 200 + Player-Seite;
  `/stats.json` zählt Clients (beobachtet: jeder TCP-Probe zählt als
  Client — „M gesamt" wächst durch LAN-Scanning, das ist gewolltes
  Zählverhalten des HTTP-Speakers, kein Fehler).
- Smoke-Test `scripts/smoke_test.py`: Volume 0.8/0.2/1.0, Mute/Unmute,
  Play/Pause/Stop über die native API — alles ohne Fehler durchgereicht
  (Fan-out → beide Kinder), Gerät blieb stabil, Sensoren-Updates live.

**Noch offen (Hörtest mit echtem Signal — Nutzer-Seite):**
iPhone-AirPlay → gleichzeitig (a) USB-KarteTon und (b) Web-Stream-Ton;
Hot-Plug der Karte während des Streams; Zähler bleiben bei 0.

---

## 12 Nachtrag 7: Status-/Debug-Unterseite `/debug` im Web-UI (2026-12-28)

**Feature:** Der `/debug`-Endpunkt am `http_audio_stream`-Speaker (Port 8080):
eine dunkle HTML-Statusseite mit Auto-Refresh (2 s, abschaltbar), die
`/debug.json` (neu; Inhalt = `status_provider`-Lambda aus der YAML) und
`/stats.json` (bestehend) holt und beliebig verschachtelte JSON-Objekte als
Tabellen rendert. Link „Status & Debug →" von der Player-Seite aus.

**Neuer optionaler YAML-Key:** `status_provider: !lambda` am Speaker →
C++ `std::function<std::string()>` (`cv.returning_lambda`, Typ `cg.std_string`).
Ohne Provider: `/debug.json` liefert 501 mit JSON-Fehlerbody. Die Dual-Variante
liefert: `system` (uptime_s, heap_free, heap_min_free, wifi_verbunden,
wifi_rssi), `ausgaenge` (usb_karte, usb_laufen, usb_geplayed_out,
web_stream_zuschauer, web_stream_gesamt), `quelle` (airplay_aktiv).

**Drei Compile-Fehler, drei Erkenntnisse (alle im Code kommentiert):**
1. `#include`-Zeilen in einer YAML-Lambda bleiben im Funktionskörper → für
   `extern "C"`-Header (ESP-IDF) illegal. Fix: Header in den Komponenten-
   C++-Header `speaker/http_audio_stream.h` legen — das generierte
   `esphome.h` bindet ihn ein, `main.cpp` bindet `esphome.h` ein.
2. Ein Modul-Attribut `includes` in der Component-Python-Datei wird von
   ESPHome **nicht** automatisch eingesammelt (im Build verifiziert: landete
   nirgends). Erkenntnis dokumentiert, Attribut wieder entfernt.
3. Ab ESP-IDF 6 heißt der Typ `wifi_ap_record_t` (nicht mehr
   `esp_wifi_ap_info_t`); `esp_wifi_sta_get_ap_info()` nimmt ihn jetzt.
   Zudem: ESP-IDF baut mit `-fno-exceptions` → kein try/catch im Server-Code;
   das Provider-Lambda darf nie werfen (Constraint dokumentiert).

**Live-Verifiziert (2026-12-28, Gerät 192.168.222.120):**
- Build sauber (Flash 48,9 %, RAM 32,7 %, 0 Fehler), Upload über COM4 ok.
- `/debug.json` liefert korrektes Provider-JSON (wifi_verbunden=true,
  rssi=-34, heap_free ~7 MB, usb_karte=false, airplay_aktiv=true).
- `/debug` liefert 200 (HTML ~2,5 kB), Index-Seite zeigt den Link.
- Smoke-Test weiterhin grün (Volume/Mute/Play/Pause/Stop, AirPlay-Decoder
  errors=0, Gerät stabil).

---

## 13 Nachtrag 8: Client-Slot-Leck — „nach einigen Reloads geht nichts mehr" (2026-12-28)

**Symptom (Nutzer):** Mehrfaches Neuladen der Web-Seite → Client-Zähler
steigt, irgendwann ist das Webinterface nicht mehr erreichbar, während der
AirPlay-Empfang („der Stream") weiterläuft. Vorher: „Ton digital defekt".

**Diagnose (empirisch, nicht geraten):** Live-Logs zeigten `Clients: 4` =
genau `max_clients`, jede neue Verbindung wurde mit „Max. Clients erreicht"
abgewiesen, `bytes_sent` eingefroren. Controlled Experiments (Hartreset →
Baseline → Reload-Serie → Idle-Verbindungen → hart geschlossene
Stream-Verbindung) isolationierten den Lekker:

**Ursache:** Ein Stream-Client-Task, dessen Peer stummverschwindet
(Tab geschlossen, Laptop-Sleep, WLAN-Weg) und zu dem gerade KEINE Audio
läuft, hing ewig in seiner `vTaskDelay(2ms)`-Warteschleife: Er rief nie
`recv`/`send` auf und konnte daher nicht merken, dass der Peer fort ist.
Jeder solcher Zombie belegte dauerhaft einen Slot. Nach `max_clients`
stellen wurde alles abgewiesen — HTTP-Server tot, AirPlay-Empfang lief
weiter (eigener Socket-Pfad). Die „digital defekten" Töne waren Beipack des
überlasteten/inkonsistenten Serverzustands.

**Fix (drei Bausteine, `http_audio_stream.cpp`):**
1. FIN/RST-Probe: `recv(MSG_DONTWAIT)` im Idle-Zweig der Streaming-Schleife
   → FIN (0) / RST (-1) gibt den Slot sofort frei.
2. TCP-Keepalive (idle 10 s / intvl 5 s / cnt 3) für stumme Peers.
3. Robuster accept-Loop: Fehler (z.B. EMFILE) töten den Server nicht mehr
   dauerhaft (1-s-Backoff + Weiterversuch statt Break + Task-Ende).
Zusätzlich `max_clients` 4→6 (Puffer für Browser-Bursts/Preconnect).

**Verifiziert (controlled Experiments nach dem Flash):** Reload-Serien
(6×) → Zähler bleibt auf Basiswert; 4 Idle-Verbindungen → werden nach
RCVTIMEO freigegeben; hart geschlossene Stream-Verbindung (FIN) → Slot
sofort frei; 60-s-Monitor ohne Eingriff → `active` stabil bei 1–2, während
`total` weiterstieg (fremde Verbindungen kamen und gingen — alles wurde
freigegeben). Vorher: monoton steigend bis max, dann tot.

---

## 14 Nachtrag 9: „Stille Ausgabe" — zwei aufeinanderfolgende Bugs; airplay-Component jetzt VENDORT (2026-12-28)

**Symptom (Nutzer):** Vom iPad gestreamt, aber auf dem Handy kein Ton; Web-Player
still. Diagnose lag vollständig im counters-Protokoll: `consumed` wuchs exakt
mit der Realtime-Rate (~176 kB/s), aber `bytes_sent=0` und `bytes_discarded`
friert ein → `write_pcm()` wurde nie mit Output aufgerufen.

**Bug 1 (behoben, live verifiziert): Fan-out Minimum-Semantik.**
`fan_out_speaker.cpp::play()` gab das **Minimum** dessen zurück, was die Kinder
angenommen haben. Ein einzelnes totes Kind (fehlende/nicht erkannte USB-Karte)
reichte, damit die Quelle „Stille" meldet, obwohl der andere Ausgang lief.
Fix: **Maximum** — `consumed` zählt ab dann exakt realtime, `errors=0`,
`late=0`, `output_drops=0`. README-Fan-out-Abschnitt aktualisiert.

**Bug 2 (Fix 2026-12-28): `output_enabled_` kann dauerhaft auf false hängen.**
`write_pcm()` (airplay_media_source.cpp) hat den Shortcut
`if (!output_enabled_) return length;` — liefert nur die Länge ohne Output.
Zwei Lücken in der State-Maschine `AirplayMediaSource::loop()`:
1. **Generation-Zweig** (Reconnect/Track-Wechsel, `generation` bump): setzte den
   State auf PLAYING, ohne `output_enabled_=true` zu machen.
2. **Sender-Resume:** `sender_paused_`-Zweig schaltet output aus (PAUSED); wenn der
   Sender resumept (sender_paused_→false, Generation unverändert), reaktiviert
   KEIN Zweig den Output wieder. Ergebnis: Stille bei fließendem RTP.
Fix in `components/airplay/airplay_media_source.cpp`: Beide Zweige setzen jetzt
`output_enabled_.store(!output_flushing_.load())` mit `set_state_(PLAYING)`;
zusätzlich neuer `else if (get_state() != PLAYING)`-Zweig für Sender-Resume.

**Architektur-Entscheidung: Vendoring der airplay-Component.** Der Component kam
bisher ungepinnt von `github://inventor7777/ESPHome-AirPlay` (Branch main) —
ein Fix nur im Build-Artefakt `.esphome/external_components/f18e048b/` wäre
beim nächsten Re-Download verloren gewesen. Ab jetzt: `components/airplay/`
ist ein **vendorter Snapshot** (upstand f18e048b + alle lokalen Fixes) und wird
über `- source: components` geladen. Das Projekt ist damit vollständig
selbst-contained („ein einziges Programm"). Upstream-Neuerungen sollen
bewusst integriert und hier vermerkt werden.

**Offenes Rätsel „Entity-state=1" — ongelöst gemeldet:** aioesphomeapi
definiert IDLE=1, PLAYING=2. Im Idle-Zustand ist state=1 also korrekt;
während echtes Audio fließt muss state=2 stehen — beim nächsten echten
Nutzertest gegenprüfen.

### Shell-Befehle-Spickzettel (dieses Projekt)
- **Build:** `cd airplay-usb && "C:\Users\Admin\AppData\Local\Programs\Python\Python312\Scripts\esphome.exe" compile airplay-usb.yaml`
- **Flash:** `... esphome.exe upload airplay-usb.yaml --device COM4` — NICHT `--port` („unrecognized arguments")
- **Live-Logs (ohne Reset):** `.venv/Scripts/python.exe tmp/log_watch.py [sek] [filter]`
- **Boot-Capture via COM4:** `.venv/Scripts/python.exe tmp/serial_boot.py COM4 45` → `tmp/boot_capture.txt`
- **Entities+Stats+Logs:** `.venv/Scripts/python.exe tmp/diag_full.py` (nutze das, NICHT das kaputte `tmp/state_probe.py`)
- **Stream-Solldaten:** `curl -s -m 12 -o tmp/hold.pcm http://192.168.222.120:8080/stream.wav` — liefert nur dann >1 MB, wenn gerade eine echte Quelle streamt (44 Bytes = nur WAV-Header, keine Quelle aktiv)
- **Stats/Debug:** `curl -s http://192.168.222.120:8080/stats.json` / `/debug.json`

**Prinzip (Nutzer-Wunsch, gilt weiter):** Kein synthetischer Testsender —
für jeden Audio-Nachweis wird das echte iPad/iPhone des Nutzers angefragt.

---

## 15 Nachtrag 10: Regression „iPad fliegt sofort raus" — eigener Fix vom gleichen Tag, korrigiert in Nachtrag 10 (2026-12-28)

**Symptom nach dem Nachtrag-9-Flash:** Das iPad verlor sofort wieder die Verbindung zum
Empfänger (Nutzerbericht). Diagnose vollständig autonom über API-Log-Mitschnitt
(`tmp/log_watch.py` als Hintergrundprozess → Datei), Netzwerk-Scan und Code-Analyse.

**Beweiskette (Live-Capture 08:48):**
```
RTSP RECORD → "State changed to PLAYING" → "Stream gestoppt" ×2
→ "Pipeline 0: Failed to play URI: airplay://current"
→ "State changed to IDLE" → RTSP FLUSH → "Sender disconnected" → Reconnect-Loop
```

**Ursache (Regression im eigenen Nachtrag-9-Fix):** Der dort ergänzte Zweig
`else if (get_state() != PLAYING) → set_state_(PLAYING)` in `AirplayMediaSource::loop()`
lief in der NEXTEN Main-Loop-Iteration — **vor** der Abarbeitung des `defer()`ten
`request_play_uri_` aus dem Generation-Zweig. Die Quelle sprang damit „schwarz" auf
PLAYING, bevor der Orchestrator (`speaker_source_media_player.cpp`) wusste, dass er
selbst aktiv sein müsste. Der Orchestrator (`try_execute_play_uri_`) sah einen aktiven
non-IDLE-Source → `handle_command(STOP)` → `abort_session()` + `stream_ended()` →
`session_active_=false` → Retry scheiterte („Failed to play URI") → RTSP-Verbindung
endete → iPad raus. Ohne den Zweig (Upstream-Verhalten) bleibt die State-Maschine
konsistent: IDLE → defer()tes play_uri → PLAYING.

**Fix:** Zweig entfernt; stattdessen Warnkommentar im Code (verortet in
`components/airplay/airplay_media_source.cpp`): State-Übergänge IDLE→PLAYING
gehören ausschließlich in `play_uri()`/`handle_command()`, nie nachträglich in `loop()`.
Der Zusatz `output_enabled_.store(...)` im Generation-Zweig (else-Pfad) bleibt stehen —
der ist verhaltensneutral für den Orchestrator (Upstream setzte dort ebenfalls PLAYING).

**Noch offen / zu verifizieren:**
1. ~~Nutzerwittest iPad nach diesem Fix~~ ✅ **VERIFIZIERT 2026-12-28:** Nutzer bestätigt
   „iPad als AirPlay streamen, Handy drauf verbinden, Browser-Abspielung funktioniert
   wieder“. Zählerbeleg: `bytes_sent` wuchs bis 24,8 MB, `consumed` exakt mit Realtime-Rate
   (~176 kB/s), `errors=0`, `late`/`output_drops` eingefroren. Pause/Resume-Verhalten
   (Punkt 2) noch nicht explizit getestet.
2. `sender_paused_` hat keinen Resume-Pfad (nur `stream_paused()` setzt true; cleared nur
   `stream_started()` bei neuem RECORD). Falls der iPad-Resume KEIN neues RECORD sendet,
   bleibt der Output nach erstem Pause dauerhaft aus → dann Eingriff: Server-seitig in
   `receive_audio_` bei eintreffenden Audio-Paketen während `remote_paused_` →
   `source_->stream_resumed()` (neu: atomic false) + Transitionserkennung im Source-loop().
   Erst mit Evidenz bauen, nicht präventiv.
3. Netzwerk-Scan fand 192.168.222.87 mit offenem RAOP:5000 (`Server: AirTunes/220.68`
   = echtes Apple-Gerät, z. B. Apple TV/HomePod im Netzwerk) — vermutlich harmlos,
   aber falls iPad-Verbindungen sich werden „verflüchtigen", dort nachsehen.



## 16 Nachtrag 11: „Nach iPad Pause→Play kein Ton mehr" — ESPHome-Orchestrator-Deadlock (Fan-out-Vertragsbruch), behoben & verifiziert (2026-12-28)

**Symptom (Nutzer, exakte Reproduktion):** iPad startet Wiedergabe → Handy-Browser
connectet + Play → Ton läuft → **iPad Pause → iPad Play → am Handy Browser nie wieder Ton**
(bis Board-Neustart). RTP-Zähler (`consumed`) liefen dabei weiter — nur der Audio-Pfad
blieb stumm.

**Root cause — kein AirPlay-Protokoll-Bug, sondern ein Deadlock im ESPHome-Orchestrator:**

1. iPad „Pause" sendet ein **RTSP TEARDOWN** (kompletter Session-Teardown — NICHT das
   PAUSE-Verfahren; ein PAUSE-Request wurde am Wire nie beobachtet).
2. TEARDOWN → Quelle IDLE → Orchestrator `handle_media_state_changed_(IDLE)` ruft
   `ps.speaker->drain()` → `FanOutSpeaker::drain()` reichte nur an die Kinder weiter;
   der **eigene `state_` blieb `STATE_RUNNING`**. Basis-Vertrag in `speaker.h`:
   `drain()` = `finish()` = `stop()` → STOPPED. Unser `stop()` hielt sich daran,
   `drain()` nicht — dieser Vertragsbruch war die Ursache.
3. Neue Session (iPad Play = frische RTSP-Session): PLAY_URI landet in der
   Orchestrator-Queue → `try_execute_play_uri_` wartet auf
   `speaker_played_out()` == `is_stopped() || is_played_out()`
   (State IDLE ohne ungespieltes Audio). Bei eigenem State RUNNING ist **beides
   dauerhaft falsch** → `return false` → Kommando bleibt für immer in der Queue-Spitze,
   stiller Retry-Loop. `play_uri()` wurde nie aufgerufen → keine Wiedergabe.
4. Session 1 nach Boot funktionierte nur, weil der Fan-out initial `STATE_STOPPED` ist.
5. Zusätzlich beobachtet: HTTP-`bytes_sent` friert exakt bei 1 233 408 B ein, während
   RTP `consumed` weiterzählt — die write_pcm-Falsch-Erfolgs-Pfade des Deadlocks.

**Beweiskette (DIAG-Logs, `tmp/pause_test2.log` vs. `tmp/pause_test3.log`):**

```
VORHER (Deadlock): Session 2: "DIAG loop: Generation 1->2" ABER nie wieder
                   "DIAG play_uri" / "State changed to PLAYING". bytes_sent eingefroren.
NACH DEM FIX:      Session 1: Generation 0->1 → play_uri OK → PLAYING
                   TEARDOWN → "Stream gestoppt" → IDLE
                   Session 2: Generation 1->2 → play_uri OK → State changed to PLAYING
```

Nutzer-Bestätigung: **„Ton kehrt wieder."**

**Fix (eine Zeile + Detailkommentar):** `components/fan_out/speaker/fan_out_speaker.cpp`
— `FanOutSpeaker::drain()` setzt jetzt `state_ = STATE_STOPPED` (exakt Basis-Semantik,
spiegelt `stop()` oben in derselben Datei). Verifiziert, dass alle Rückweg-Pfade halten:
`FanOut::play()` öffnet STOPPED→RUNNING bei angenommenen Daten; `USBAudioSpeaker::
play_internal_` startet sich selbst (`is_running()` zählt auch IDLE); der
Formatwechsel-Pfad im Orchestrator (`handle_media_output_`, `is_stopped()`-Zweig) ist
mit STOPPED korrekt.

**Erkenntnisse für künftige KI-Modelle / Wartung:**
- **Invariante:** Jeder State-Übergang des Fan-outs muss die Basis-Semantik aus
  `speaker.h` halten (`drain()==stop()==STOPPED`; `finish()` bleibt bewusst RUNNING/IDLE-
  sichtbar für `is_running()`). Vor Änderungen an `state_` IMMER gegen
  `speaker_source_media_player.cpp::try_execute_play_uri_` (Gate `speaker_played_out()`)
  prüfen — das ist der Deadlock-Ort.
- **Apple-Protokoll-Faktum:** iPad-„Pause" = TEARDOWN, nicht PAUSE. Der eingebaute
  Resume-Trigger (`stream_resumed()` / Edge-Erkennung in `airplay_media_source`) bleibt
  trotzdem drin: er ist korrekt für Sender, die echtes PAUSE senden, und die DIAG-Logs
  bleiben auf INFO (haben sich als unverzichtbar erwiesen; Dekrativierung erst nach
  extended testing mit dem Nutzer).
- Diagnose-Rezept für „nichts mehr Ton, aber Zähler laufen": Stats-Zähler gegen
  Serial-DIAG-Kette spiegeln; fehlt `play_uri OK` nach einer Generation-Steigerung,
  ist es der Orchestrator-Queue-Gate, nicht das Audio-Backend.


## 17 Nachtrag 12: „Zuschauer zeigt immer sofort 1" — Selbst-Zählung der Status-Polls; jetzt zwei Zaehler-Ebenen (2026-12-28)

**Beobachtung Nutzer:** Der Zuschauer-Zähler zeigt dauerhaft sofort 1 — ohne dass
irgendwo Stream läuft. Frage: Darstellungsfehler, fremder Listener, oder das eigene
Browserfenster?

**Klärun (kein Leck, kein fremder Listener):** Die Player-Seite pollt `/stats.json`
alle 2 s (`setInterval(loadStats,2000)`; die /debug-Seite pollt beide Endpunkte).
Die Accept-Schleife erhöht `clients_active_` bei JEDER TCP-Verbindung, BEVOR die
Antwort erzeugt wird — jeder Status-Poll zählt damit **seine eigene Verbindung**.
„1" ist also die eigene Seiten-Abfrage, die sich selbst mitzählt; `clients_total`
steigt pro Poll (live beobachtet: 60→62 in Sekunden). Belegt durch: keine eigenen
Prozesse des Agenten (tasklist), Poll-Rhythmus exakt 2 s, Counter stabil bei 1.

**Änderung (Semantik, Nutzer-Wunsch: „man soll beides erkennen — HTTP- und
Stream-Verbindungen"):**
- Neu in `HttpAudioStreamSpeaker`: `stream_active_`/`stream_total_` — zählen nur
  ECHTE Audio-Verbindungen am Mount-Pfad, 1:1 zu `register_client_()`/
  `unregister_client_()` in `client_task_body_` (alle frühen Abbruchpfade liegen
  vor dem Increment; kein Leak-Pfad).
- `clients_active_`/`clients_total_` bleiben „alle akzeptierten TCP-Verbindungen".
  „HTTP allein" = `clients_active - stream_active`.
- `/stats.json`: neue Felder `stream_active`, `stream_total`.
- Player-Seite (INDEX_HTML): zeigt jetzt „Stream-Zuschauer: X aktiv / Y gesamt |
  HTTP-Verbindungen: ... aktiv / ... gesamt | ...".
- `debug.json` (status_provider in airplay-usb.yaml): `web_stream_zuschauer`/
  `web_stream_gesamt` meinen jetzt ECHTE Stream-Verbindungen (vorher: alle TCP —
  daher die verwirrende „immer 1"); neu `http_verbindungen_aktiv`/`_gesamt`.
  Buffer 640→768 B. README aktualisiert.

**Verifikation (eigenständig per curl, ohne synthetischen Sender):** Idle:
`stream_active:0`. Während einer 5-s-`/stream.wav`-Verbindung: `stream_active:1`,
`clients_active:2`. Danach: `stream_active:0` (Zähler sauber zurück, Total bleibt
kumulativ). Build+Flash OK, Boot sauber.

## 18 Nachtrag 13: Integration des Fremd-Commits 594f48f (`usb_audio_auto`) — Build, Flash, Verifikation, Review (2026-12-28)

**Ausgangslage:** Nutzer wies auf einen Commit `594f48f` („Negotiate USB audio
playback formats on ESP32-S3") einer **fremden KI** im Repo hin. Alle 7 geänderten/
neuen Dateien wurden byte-exakt per `gh_sync.py get` lokal geholt (SHA-verifiziert):
neue lokale Component `components/usb_audio_auto/` (ersetzt das alte `usb_audio`-
Plattform-Verzeichnis im YAML), neues `tests/usb_pcm_test.cpp`, aktualisierter
`airplay-usb.yaml` (min_version 2026.12.2, neue sdkconfig-Optionen,
`usb_host: enable_hubs: true`, `usb_status` in debug.json) und `README.md`.
Die eigenen Nachtrag-12-Änderungen (stream_active/HTTP-Zähler) sind im Remote-YAML
erhalten — die fremde KI baute auf dem damaligen Stand auf.

**Build:** ESPHome 2026.12.2 exakt wie vom Commit verlangt (kein Upgrade nötig).
`esphome compile` erfolgreich in 125 s; neue IDF-Components `espressif/usb_host_uac
1.5.1` + `averyy/usb_host_uac2 0.2.0` aufgelöst. Flash 51,2 %, RAM 33,9 %,
keine Fehler (nur eine harmlose `%lu`-Formatwarnung in einer Log-Zeile).

**Unit-Test `tests/usb_pcm_test.cpp`: ÜBERSPRUNGEN — kein Host-Compiler vorhanden.**
Systematisch gesucht: kein g++/cl/clang++ im PATH, kein MinGW, kein LLVM im IDF-Cache
(nur xtensa-esp-elf-15.2.0 = falsches Target, und idf_clang_tidy.exe = reiner
Lint-Wrapper). Der Test ist damit **nicht ausgeführt**, sondern nur quelltextgeprüft
(die asserted Funktionen fits/rank/supports_rate/pack_pcm in usb_pcm.h manuell
nachvollzogen: assertions konsistent zur Header-Logik). **Hinweis für künftige
Modelle:** Sobald ein Host-Compiler (z. B. mingw-w64 g++ oder MSVC cl) verfügbar
ist, diesen Test bauen und ausführen:
`g++ -std=c++17 -I components/usb_audio_auto/speaker tests/usb_pcm_test.cpp -o
tmp/usb_pcm_test.exe && tmp/usb_pcm_test.exe`.

**Flash + Verifikation (eigenständig):** Upload nach COM4, Hash verifiziert,
Board startet. Boot-Log (COM4-Mitschnitt via `tmp/serial_boot.py`): **`USB audio
playback host: UAC1=ESP_OK UAC2=ESP_OK`** — beide Host-Stacks initialisiert, keine
Panics/Aborts; WLAN verbunden (.120, RSSI -48), AirPlay-Empfänger lauscht auf 5000,
HTTP-Stream lauscht auf 8080, Fan-Out mit 2 Ausgängen aktiv. `debug.json` liefert
jetzt das neue Feld `usb_status` (aktuell `"waiting"` — korrekt, solange keine
USB-Soundkarte am OTG-Port steckt); `stats.json` behält alle Nachtrag-12-Zähler.
Ablehnung eines Fehlalarms: Ein API-Log-Eintrag nannte 192.168.222.186 — das ist
ein fremdes Gerät im LAN (ARP-MAC-Abgleich: Board = 14-c1-9f-cd-9b-e8 = .120).

**Review als „unbeteiligter Dritter" über `usb_audio_auto.cpp` (460 Zeilen) — Befunde:**
1. *Format-Gating in `play()`: nur 16 Bit/2 Kan./44,1 kHz, sonst return 0 — unkritisch.*
   `set_stream_limits` erzwingt genau dieses Eingabeformat frameworkweit; Geräte mit
   anderer Rate (z. B. 48-kHz-Mischpult) werden per `esp_audio_libs::resampler`
   (SINC) auf die Geräterate konvertiert. Fan-out nutzt `accepted_max`, kein
   Datenverlust durch das stille Zurückgeben.
2. *Format-Negotiation:* UAC1-Deskriptoren werden über `add_candidate`/`add_range`
   dedupliziert und nach `format_rank` sortiert (44,1 kHz Stereo zuerst); UAC2 nutzt
   die aktive Stream-Info statt der Sollwerte — sauber, bevorzugt natives 44,1 kHz.
3. *Hot-Plug:* DISCONNECTED/STREAM_ERROR → `signal_lost_()` → Worker schließt und
   reopennt beim nächsten Attach; `rejected_address_` blockiert inkompable Geräte,
   bis sie vom Bus verschwinden. Entspricht den Anforderungen (Hot-Plug/Unplug).
4. *Nachtrag-11-Invariante gewahrt:* `stop()`→`clear_input_()` setzt `state_` auf
   STATE_STOPPED; `loop()` geht auf IDLE, wenn nichts Unaufgeführtes mehr da ist —
   die Fan-out-Drain-Gates funktionieren unverändert weiter.
5. *Minderbefund (bewusst NICHT geändert, um Fremd-Code ohne Not nicht zu churnen):
   tote Zeile* in `connect_()`: `if (this->lost_) this->available_ = false;` steht
   in einem `!this->lost_`-gesicherten Zweig und kann nie ausführen (harmlos).
   `negotiating_`/`available_` sind plain `bool` über Task-Grenzen (formaler Daten-
   race, auf esp32s3 word-granular praktisch harmlos, betrifft nur die Statusanzeige).
6. *YAML-Vereinfachung* `airplay_active->state;` (ohne Null-Check) — unkritisch,
   `airplay_active` ist per `generate_id` zur Build-Zeit garantiert non-null.

**Noch offen — physische Tests (erfragen statt synthetisch erzeugen, Nutzer-Regel):**
44,1-kHz-Dongle, 48-kHz-Gerät (Mischpult), Hot-Plug während laufendem Stream.

---

## Nachtrag 12 (28.12.2026): Mischpult als USB-Ziel auf ESP32-S3 — HARWARE-SPERRE, final verifiziert

**Anlass:** Nutzer hat die VBUS-Brücke eingelötet → Enumeration funktioniert jetzt stabil
(DIAG: `1 Gerät(e): 1`, addr=1). Damit war die Diagnosekette abschließbar.

### Diagnose-Kette (mehrstufig verifiziert)
1. **Enumeration OK.** Nach Brücke enumeriert der S3-Host das Mischpult zuverlässig.
   Vorher (VBUS tot) erst recht nicht — auch nicht bei self-powered Gerät: der
   ESP-Host erwartet gültigen VBUS-Status am ID-Port.
2. **espressif-UAC1-Treiber verweigert korrekt:** `ESP_ERR_NOT_SUPPORTED` in
   `_uac_host_device_add` (uac_host.c:2223), weil `bcdADC != 0x0100` — das
   Mischpult ist UAC 2.0. Harmloser Sackgassen-Pfad, das Gerät wird trotzdem enumeriert.
3. **Interface-Klassifikation ist korrekt** (beide Treiber stimme überein):
   UAC1: iface1=TX(event1), iface2=RX(event0); UAC2: iface1=TX(event0), iface2=RX(event1).
   Interface 1 (ep_addr 0x01, OUT) = Playback. Deskriptor-Dump bestätigt:
   `as_iface[0]: iface_num=1 ep_addr=0x01 max_pkt=1024` — genau ein Streaming-Alt
   pro Richtung, **kein kleineres MPS vorhanden**.
4. **Die eigentliche Wall:** `HCD DWC: EP MPS (1024) exceeds supported limit (596)`
   → `Claiming interface error: ESP_ERR_NOT_SUPPORTED` → `no usable PCM playback mode`.

### Root Cause: ESP32-S3 USB-FIFO ist zu klein für MPS 1024
- Der S3 hat **insgesamt 256 Lines (1024 Byte) USB-FIFO-RAM für alle Endpunkte**;
  nach Controller-Overhead sind ~200 Lines (800 Byte) nutzbar.
- Der DWC-Host lässt nur ISO-EP-MPS ≤ PTX-FIFO-Größe zu. Maximal einstellbar:
  `BIAS_PERIODIC_OUT` → PTX = 149–150 Lines = **596–600 Byte**.
  (Das alteLimit 600 kam daher, dass unsere eigene Komponente
  `components/usb_audio_auto/speaker/__init__.py:24` `request_periodic_fifo(out_bytes=600)`
  aufruft; mit BIAS_PERIODIC_OUT deckt der C-Pfad 596 ab, Python-Anfrage wird als
  „passt schon" akzeptiert.)
- Ein volles FS-ISO-Paket hat bis zu 1023/1024 Byte — **passt physikalisch nicht**
  in das PTX-FIFO. Espressif bestätigt das offiziell (esp-idf Issue #17707, 10/2025):
  *"on the S3, you cannot fit a full Isochronous Full-Speed packet (which can be up to
  1023 bytes). You must always select an alternate interface whose endpoint MPS fits
  within the buffer size."* — Das Mischpult bietet aber nur EIN Streaming-Alt
  (MPS 1024), es gibt keine Auswahl.
- Zwei unabhängige Leser bestätigen MPS=1024: unser Parser (averyy uac2_desc.c) und
  der ESP-IDF-HCD-Check.

### Durchgeführte Änderungen (alle nötig, um bis zur Hardware-Wall zu kommen)
| Datei | Änderung |
|---|---|
| `speaker/usb_pcm.h` | NEU: `DEVICE_EP_MAX_PACKET_BYTES = 1024` (Filter für gemeldete MPS gelockert) |
| `speaker/usb_audio_auto.cpp` | DIAG-Dumps: as_iface-Tabelle, „verworfen"-Log, Kandidaten-Log, fits()=false-Log |
| `airplay-usb.yaml` | `CONFIG_USB_HOST_HW_BUFFER_BIAS_PERIODIC_OUT: "y"` → PTX-Max 596–600 B + Hardware-Grenz-Kommentar |

### Konsequenzen / Optionen
1. **Alte USB-Soundkarte (Originalkonzept):** typische USB-Audio-1.0-FS-Karten haben
   MPS ≤ 596 (meist 192–256) → wird enumerieren und Tonausgabe funktionieren.
   **Steht aus** (physischer Test angefordert).
2. **ESP32-P4** (4 KB USB-FIFO): MPS 1024 würde dort passen — andere Hardware.
3. **HTTP-Stream (Browser-Player)** funktioniert unabhängig davon bereits.
4. Kein Software-Fix möglich: Die FIFO-Größe ist chipfest; eine Umgehung des HCD-Checks
   würde nur unvorhersehbare Datenkorruption erzeugen (Espressif-Doku).

## Statusfeststellung (vom Nutzer bestätigt, 2026-12-28)
- **Aktive Topologie: nur die alte Standard-USB-Soundkarte** (Senke). Das
  Mischpult war/ist **nicht kompatibel** zum ESP-OTG-Host (UAC-FIFO-Grenze,
  siehe oben) und wird nicht mehr als Senke verwendet. Der Knack-Testlauf
  läuft damit ausschließlich über die alte Karte.
- Konsequenz für die Knacken-Analyse: Die beobachteten Klicks/LED-Blinker
  stammen von der alten Karte (Underrun-Verhalten, kleine FIFO/MPS).

## Live-Messung v0.1.0-alpha.2 (64-KiB-Treiberpuffer), 2026-12-28
60-s-Fenster, 12×5 s, aktive AirPlay-Übertragung vom iPad:
- Eingang stabil ~44,08–44,62 kFrames/s (=44,1 kHz ✓), device-eigene Schätzung 43,6–44,1 kHz
- Ausgang ~48,3–48,7 kFrames/s (Karte 48 kHz), Ratio-Messung 1,088–1,102 (Soll 1,0884) ✓
- **play_dropped=0, xfer_error=0, tx_done(Underrun)=0, write_fails=0, timeouts=0, signal_lost=0, silence_fill=0**
  über 60 s → ESP-Pipeline lief absolut sauber; ring_high_water stieg nur noch in 2 von 12 Fenstern leicht an.
- Schlussfolgerung: Solange hier geknarzt wird, liegt es UNHALB der eigenen Zähler, d. h. auf
  USB-Bus-/Karten-Ebene (URB-Scheduling-Jitter oder Underrun im internen FIFO der alten Karte —
  deren LED-Blinken ist der sichtbare Beweis). Diese Ebene kann debug.json nicht sehen.

## FIX-Runde: Tonhöhen-Wackel (v0.1.0-alpha.3, 2026-12-29)
- Nutzer hörte: Knacken weg (Bestätigung „A"), aber **Tonhöhe wackelt**.
- Ursache gefunden: adaptive „Takt-Regelung" in stream_() setzte alle 2 s
  `resampler_->set_ratio(Kartenrate/gemessene Quelle)` — das ist eine
  versteckte **variable Abspielrate** (±0,6 %, gemessen 1,0884..1,1020)
  und widersprach der ständigen Nutzer-Vorgabe „fixe SRC / keine variable
  Abspielrate". → **STANDING RULE: Fixe Sample Rate Conversion nach
  Sollvorgabe (ratio = Kartenrate/44100, einmalig in
  configure_resampler_()). Nie wieder adaptiv nachregeln.**
- Fix: set_ratio-Aufruf entfernt; Quellenraten-Messung bleibt als reine
  Diagnostik (debug.json source_rate/ratio). Boot-Log verifiziert:
  „Resampler fix konfiguriert: 44100 Hz -> 48000 Hz (ratio=1.088435)",
  verhaeltnis stabil 1,088435.
- Zu beobachtenden Neben-effect: Bei fixer Ratio pendelt die Puffer-Füllstand-
  Differenz zwischen Quellen-Uhr und Karten-Uhr nicht mehr weg. Falls die
  Quelle real z. B. -0,5 % unter 44,1 kHz läuft, leert der 64-KB-Puffer langsam
  → periodische Underruns (tx_done-Zähler) wären dann der Beleg. Dann muss mit
  Nutzer gesprochen werden (Optionen: Puffer Vergrößern ist kein Dauerfix bei
  echtem Taktfehler; Sample-Insert nur bei Stille; Quelle prüfen).

## FIX-Runde: Lastproblem Browser-Zugriff unter USB-Wiedergabe (v0.1.0-alpha.4, 2026-12-29)
- Nutzerbefund: Browser-Zugriff während laufender USB-Wiedergabe -> „keine gute
  Verbindung"; unter Last bootet das Gerät von selbst neu (Nutzer bestätigt B).
- Live-Messung (tmp/synced_test.py, zwei Phasen): Supply-Defizit 25–37 % unter
  Viewer-Last (Phase A: 32,9k statt 44,1k frames/s; Phase B: 27,8k), während der
  Browser einwandfrei empfängt.
- Ursache 1 — Mutex-Contention: `AutoUSBSpeaker::play()` holte `input_lock_`
  NON-BLOCKING (`xSemaphoreTake(..., 0)`). Hält der Priority-6-Worker
  (`usb_audio_play`) das Mutex, verschwand der Frame still (`return 0`, OHNE
  Zähler!). Fan-out nutzt `accepted_max` -> HTTP-Kind nimmt an -> Quelle sieht
  „ok", während die USB-Karte Frames verliert.
  FIX: bounded Wait in `play()` >= 50 ms (Original-Ticks hochgeliftet, nie
  gesenkt) — Frames werden jetzt korrekt verzögert statt verworfen.
- Ursache 2 — UDP-Empfangspuffer: Default-SO_RCVBUF der RAOP-UDP-Sockets zu
  klein für AirPlay-Bursts unter Last. FIX: 256 kB (≈1,5 s Audio bei
  44,1k/16/Stereo) auf allen UDP-Sockets (`raop_server.cpp`).
- Diagnose: `debug.json` enthält jetzt `reset_reason` (`esp_reset_reason()`).
  WICHTIG — Mapping wurde initially falsch notiert und gegen das installierte
  ESP-IDF-Header verifiziert/korrigiert (Enum beginnt bei 0!):
  0=UNKNOWN, 1=POWERON, 2=EXT, 3=SW, 4=PANIC, 5=INT_WDT, 6=TASK_WDT, 7=WDT,
  8=DEEPSLEEP, 9=BROWNOUT, 10=SDIO, 11=USB, 12=JTAG, 13=EFUSE,
  14=PWR_GLITCH, 15=CPU_LOCKUP.
  (Vorherige YAML-Kommentar-Angabe „4=BROWNOUT,5=SOFT,6=WDT" war falsch.)
- Status: auf Gerät geflasht (COM4), Boot stabil (Uptime wächst, reset_reason=1
  =POWERON nach Hard-Reset per RTS wie erwartet), USB-Karte erkannt,
  play_dropped=0, Heap stabil ~8,3 MB (PSRAM), RSSI -40 dBm.
  Lasttest (iPad -> ESP + Browser-Zuschauer) steht noch aus — Nutzer-Testsignal
  angefragt.
