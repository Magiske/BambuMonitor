# Changelog

Versions follow [semantic versioning](https://semver.org). The firmware version is set in
`include/version.h` and shown on the Settings tab, the web setup page and the boot log.

## [1.3.3] - 2026-12-13
- Fix: the Home preview showed plate 1 while another plate of the same project was printing. The printer
  reports only the project file, not the plate, so the preview now uses the most recently extracted
  `/cache/<job>_plate_N.gcode`.
- Printing another plate of the same project loads its preview. Before, the preview only changed when the
  file or job name did. While a print is preparing, the preview waits for the printer's layer count so the
  file is downloaded once.
- Mid-size detailed files leave out the hidden inner parts from the start instead of on a second download.

## [1.3.2] - 2026-12-07
- Fix: the Home preview said "Preview: no reply from printer" for big print files (12 MB here). The toolpath
  didn't fit in memory, so the download was cut short to retry with more simplification, and the printer
  then closed the FTP connection the retry needed.
- Big files now leave out inner walls, infill and gap fill, which the outer wall hides in the side view.
  That is about two thirds of the toolpath, so these files load in one download at full detail and render
  faster. Smaller files still show everything.
- Retries reconnect to the printer, and preview errors now say which step failed and why.
- New `/log` page on the device (same login as the settings page): the recent log, readable without USB.

## [1.3.1] - 2026-12-03
- Fix: loading from the external spool stopped with error 0x07FF8007 and a hot nozzle. That code is the
  printer asking whether filament came out of the nozzle. The Filament tab now shows the question with
  **Done** and **Retry**.
- After Done the nozzle is switched off once the load has ended (not during a print; cancelled by setting a
  temperature, Retry, another load/unload or starting a print).
- Fix: "already loaded" when loading the external spool again after an unload. The printer can keep reporting
  the spool as selected, so the extruder's filament sensor is checked too, and Load only asks to confirm.
- Fix: choosing a `..._plate_N.gcode.3mf` file on the Files tab now selects plate N. This was announced for
  1.3.0 but was missing from it: 1.3.0 always starts on plate 1.
- `/status` also reports `tray_tar` and `ext_switch` (extruder filament sensor).

## [1.3.0] - 2026-12-01
- **Print from the SD card**: new Files tab lists the `.3mf` and `.gcode` files on the printer's SD card
  (`/`, `/cache`, `/model`), newest first with sizes, 6 per page. Pick a file, the plate
  and whether to use the AMS, then Print (asks first; refused while printing).
- Bed leveling and timelapse for those prints are switches on the Settings tab and on the web setup page,
  saved with the other settings.
- Settings tab: Refresh, Restart and Factory reset now share one row.
- `/status` reports the SD listing state.
## [1.2.0] - 2026-11-28
- Shaded G-code preview: walls are lit by how they face a light from the front left, a depth buffer hides
  the far side, and surfaces further back and lower down are slightly darker. The not-yet-printed part is
  shaded grey, printed layers use the shaded filament colour, the current layer a light tint of it.

## [1.1.1] - 2026-11-28
- Fix: G-code preview always failed with "no G-code inside <job>.gcode.3mf". The printer's FTP server
  does not support REST (resume at offset), which reading the .3mf's zip directory relied on. The preview
  now reads the plain G-code the printer extracts to `/cache/<job>_plate_<N>.gcode` for every job.
- Fix: a preview loaded right at print start could show only the bottom of the model, because the printer was
  still writing that file. The layer count in the file header is now checked, and the file is read again
  until it is complete.
- Preview is now drawn from a low side angle (15 degrees) instead of from above (35 degrees).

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
