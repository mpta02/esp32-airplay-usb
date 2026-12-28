---
name: alpha-release
description: >-
  Versionierungs- und Release-Flow für dieses Projekt: Jeder auf dem ESP-Gerät
  laufende Stand wird als Git-Tag auf GitHub festgehalten (Alpha-Test mit
  rekonstruierbaren Ständen). Immer lesen, bevor etwas auf das Gerät geladen
  oder nach GitHub synchronisiert wird.
---

# Alpha-Release — Wege & Sitten (Projekt ESP32-AirPlay-USB)

## Quelle der Wahrheit
- `airplay-usb/VERSION` (z. B. `0.1.0-alpha.3`) — einziger Ort der Versionsnummer.
- Jeder Flash-Stand = ein GitHub-Tag `v<VERSION>` (leichtgewichtiges Ref auf
  den Remote-HEAD). Rekonstruktion: GitHub → Tags → auf den Tag wechseln →
  Quellcode dortiger Stand ist exakt der geflashte Stand.
- Das Gerät meldet seine Version im Boot-Log (`Firmware v<VERSION>` via
  generiertem `components/usb_audio_auto/speaker/fw_version.h`) — so ist
  Gerät ↔ Tag identifizierbar.

## Der eine Befehl (nie manuell einzeln tippen)
```
python scripts/alpha_release.py "Commit-Message"          # aus Workspace-Root
python scripts/alpha_release.py --bump minor "..."        # Minor hochzählen
python scripts/alpha_release.py --no-flash "..."          # nur taggen
```
Was das Skript macht (Reihenfolge ist critical):
1. `VERSION` bumpen (alpha.N → N+1)
2. `fw_version.h` neu generieren
3. `esphome compile` + `upload --device COM4` (aus `airplay-usb/`)
4. lokaler Git-Commit in `airplay-usb/` (Identität: Maximilian Kampert
   <maximilian@localhost>, wird vom Skript gesetzt)
5. alle Dateien dieses Commits byte-exakt nach GitHub (`gh_sync.put_file`,
   SHA-verifiziert; Löschungen per `delete_file`) — NIE git-CLI-Push!
6. Tag `v<VERSION>` per API auf den Remote-HEAD setzen + verifizieren

## Regeln
- Projektregel: IMMER nach GitHub syncen (hier automatisch über das Skript).
- Secrets (WLAN-Passwort) bleiben in `secrets.yaml` (steht in `.gitignore`,
  wird nie committen/gepusht); `airplay-usb.yaml` nutzt `!secret`.
- Lokale Git-Historie und Remote-Historie sind bewusst getrennt: Remote
  erhält Datei-Commits der Contents-API; der Tag zeigt auf den Remote-HEAD.
- Vor jedem Release: `git -C airplay-usb status --short` checken (fremde
  Änderungen nie zurücksetzen).

## Verifikations-Kurzcheck nach einem Release
- Boot-Log (COM4): `Firmware v<VERSION>` + `UAC1 addr=1 ... 48000 Hz`
- `curl http://192.168.222.120:8080/debug.json` erreichbar
- GitHub: Tag existiert (Skript meldet SHA + URL)