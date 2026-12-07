# BambuMonitor

Touch monitor and controller for a Bambu Lab **P1S**, running on a **Guition JC8048W550C**
(ESP32-S3, 16 MB flash, 8 MB PSRAM, 5" 800x480 IPS, GT911 capacitive touch).
Inspired by XTouch and Panda Touch. It talks to the printer over the LAN only (no cloud).

## In action
![BambuMonitor mounted on a Bambu Lab P1S](docs/photos/p1s-mounted.jpg)

BambuMonitor mounted on the front of a P1S, showing the Home page with a 3DBenchy job loaded.

## Screenshots
| Home | Camera |
|---|---|
| ![Home](docs/screenshots/home.png) | ![Camera](docs/screenshots/camera.png) |
| **Control** | **Filament** |
| ![Control](docs/screenshots/control.png) | ![Filament](docs/screenshots/filament.png) |
| **Files** | **Settings** |
| ![Files](docs/screenshots/files.png) | ![Settings](docs/screenshots/settings.png) |

Screenshots come straight from the device: `http://<device-ip>/screenshot.bmp?page=home` (pages: home, camera,
control, filament, files, settings; same login as the settings page) returns what is on the display as a BMP.
`http://<device-ip>/log` (same login) shows the device's recent log, so problems can be checked without a USB
cable.

## Features
- **Home**: 3D side view of the G-code being printed (layers done in filament colour, current layer highlighted,
  the rest as an outline), job name, progress, layer, time remaining and finish time,
  nozzle/bed temperatures, part fan and speed, light, pause/resume and stop (both ask first).
  The preview downloads the job's G-code from the printer's SD card over FTPS (port 990, same access code).
  For big files the preview leaves out inner walls and infill, which the outer wall hides anyway.
- **Camera**: live chamber camera (tap for full screen). It only streams while this tab is open.
- **Control**: nozzle and bed targets (±5, Off, PLA/PETG/ABS/Cool presets), part/aux/chamber fan sliders,
  chamber light, speed profile (Silent/Standard/Sport/Ludicrous), XY/Z jog (1/10/50 mm), home, extrude/retract.
  Motion is locked while printing.
- **Filament**: AMS units and external spool with colour, type, brand and remaining %, the loaded slot marked,
  **Load / Unload** (heats to the filament's temperature, asks first), AMS **Retry**, change progress.
  When the printer asks whether filament came out of the nozzle, answer with **Done** or **Retry**; after Done
  the nozzle is switched off (unless a print is running).
- **Files**: print a `.3mf` or `.gcode` file that is already on the printer's SD card. Lists `/`, `/cache` and
  `/model` (newest first), with plate selection (picked from `..._plate_N` file names) and AMS on/off.
  Bed leveling and timelapse come from the Settings tab.
- **Settings**: connection info, brightness, camera on/off, bed leveling and timelapse for SD card prints,
  refresh status, restart, factory reset, HMS error codes.
- Follows the printer automatically if its IP changes (SSDP discovery on UDP 2021).

## Setup
On first boot the firmware takes its settings from, in this order:
1. Settings saved on the device (NVS).
2. The SD card: `/bambumon.json`, or a `config.json` / `printer.json` with the same fields.
   Example `/bambumon.json`:
   ```json
   { "ssid": "MyWifi", "pwd": "secret", "ip": "192.168.1.50", "accessCode": "12345678" }
   ```
3. A web page. Without WiFi settings it opens the access point **BambuMonitor-Setup**; go to http://192.168.4.1.
   Once it's on your WiFi, the same page is at `http://<device-ip>/` (shown on the Settings tab).

Only the printer's IP address and LAN access code are needed. The serial number is read from the printer
(its SSDP announcement, or the name in its TLS certificate) and saved. The time zone is a UTC offset
(UTC-12 to UTC+14) plus an optional daylight saving rule (Europe or North America).

**Factory reset** (Settings tab, or the button at the bottom of the web page) erases all saved settings and
restarts into the **BambuMonitor-Setup** access point. On that first boot the SD card is not read, so a
config file on the card is only imported again after a later restart.

The printer must have **LAN mode / LAN access code** available (printer screen: Settings > Network).
The live view uses the P1S camera stream (TLS on port 6000). It may refuse a connection while Bambu Studio
or another client is already viewing the camera.

## Build and flash
```
set PYTHONIOENCODING=utf-8
pio run -t upload --upload-port COM8
pio device monitor -p COM8
```
(`PYTHONIOENCODING` keeps esptool's progress output from hanging the upload on a Windows console.)

## Over-the-air (OTA) updates
After one USB flash of a build with OTA support, updates can go over WiFi. The default password is
`bambumon`; change it on the settings page (the "Update password" field).

- **From PlatformIO:** `pio run -e ota -t upload`. It uploads to `bambumonitor.local`; add
  `--upload-port <ip>` if mDNS doesn't resolve. If you change the password, also change `--auth=` in
  `platformio.ini`.
- **From a browser:** open `http://<device-ip>/update` (user `admin`), choose
  `.pio/build/jc8048w550/firmware.bin` and press Upload.

The screen shows a progress bar during the update, and the camera pauses. The new firmware goes into the
second app slot and is checked before the device restarts into it. If the upload fails, the device keeps
running the current firmware. The settings page (`http://<device-ip>/`) uses the same login, except in
first-time setup mode.

## Versioning
Releases follow semantic versioning. The version is `FW_VERSION` in `include/version.h`; it is shown on the
Settings tab, on the web setup page and in the boot log. Changes are listed in `CHANGELOG.md`, and each
release is a git tag `vX.Y.Z` with the built firmware attached to the GitHub release.
