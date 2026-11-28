# Changelog

Versions follow [semantic versioning](https://semver.org). The firmware version is set in
`include/version.h` and shown on the Settings tab, the web setup page and the boot log.

## [1.1.0] - 2026-11-28
- Setup only asks for the printer IP and access code: the serial number is read from the printer
  (SSDP announcement, or its TLS certificate) and saved. Changing the IP reads it again.
- Time zone is chosen as a UTC offset (UTC-12 ... UTC+14) plus a daylight saving rule
  (none / Europe / North America) instead of a POSIX string.
- `/screenshot.bmp?page=...` web endpoint: captures the display (optionally switching tab first).
- Settings tab fills in immediately when opened.
- Factory reset (Settings tab and web page): erases every saved setting, including the WiFi credentials,
  and restarts into the setup access point. The SD card import is skipped on that first boot.

## [1.0.0] - 2026-11-28
First release.
- Home: 3D G-code preview of the current print (downloaded from the printer's SD card over FTPS),
  progress, layers, time remaining, temperatures, fan, speed, light, pause/resume/stop.
- Camera tab: live P1S chamber camera, full-screen on tap, streams only while visible.
- Control: temperatures and presets, fans, light, speed profile, XY/Z jog, home, extrude/retract.
- Filament: AMS and external spool status, load/unload, AMS retry.
- Settings: connection info, brightness, camera switch, HMS messages, restart.
- Web setup page, SD card config import, SSDP printer discovery, OTA updates.
- Double-buffered display, TLS memory in PSRAM.
- Default brightness 100%.
