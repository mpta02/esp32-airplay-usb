# ESP32-S3 = AirPlay-Empfänger mit USB-Soundkarte als audio output

Der ESP32-S3 betreibt seinen USB-OTG-Port im **Host-Modus** und speist damit eine
Standard-USB-Soundkarte (UAC 1.0, z. B. CM108-Dongles). AirPlay kommt per WLAN
rein, wird entschlüsselt/decodiert (ALAC, 44.1 kHz) und über den USB-Host auf
die Soundkarte geleitet.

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
esphome compile airplay-usb.yaml
esphome upload airplay-usb.yaml          # erster Flash ueber USB
esphome dashboard airplay-usb.yaml        # danach alles per OTA/Web-UI
```

Das Gerät taucht im Control Center des iPhones als AirPlay-Lautsprecher auf.

## Hinweis zu Formaten

- AirPlay/RAOP liefert fest **44.1 kHz / 16-bit / Stereo**.
- Default-Konfiguration: `sample_rate: 44100` -> bit-exakter Pfad ohne Resampling.
- Falls die alte Karte nur 48 kHz aushandelt: auf `48000` setzen, dann übernimmt
  der native Resampler der speaker_pipeline.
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
