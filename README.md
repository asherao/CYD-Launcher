# CYD-Launcher

An SD-card app launcher for the **ESP32-2432S028R "Cheap Yellow Display"**
(2.8″ resistive touch, dual USB). Flash it once and it stays on the device
permanently: power on and you get a simple menu of the apps stored
on the SD card. Hold an app's name to launch it; restart the device and
you're back in the launcher.

Apps are ordinary Arduino sketches compiled to `.bin` files. You upload
them over your home WiFi from a browser — no need to pull the SD card.

- Dark UI, **text only — no icons**; any of the four screen rotations
  (portrait 240 × 320 by default), chosen in Options
- Paged menu, **no scrolling**: 6 rows per page in portrait (4 in
  landscape), Prev / Next + page dots
- **Firm tap to launch** — launching takes a press-and-hold on an app's
  name (3 seconds by default), so an accidental touch never fires an app
  off. The hold time is a setting (Options on the device, or the web
  page): Tap, 0.5 s, 1 s, 2 s, 3 s, or 5 s — **Tap means no hold at all**,
  apps launch with a normal touch

## How it works

Each app lives in its own folder on the SD card as `app.bin`. On launch,
the launcher sanity-checks the binary (exists, non-empty, fits the OTA
partition, first byte `0xE9`), copies it into the next OTA partition with
the Arduino `Update` library, and reboots into it.

### Coming back to the launcher

A launched app returns to the launcher on restart **only if it includes
the return snippet** at the top of its `setup()`:

```cpp
// 1) With the other #include lines at the top of the sketch:
#include <esp_ota_ops.h>   // ESP32 OTA partition API (built into the core)

// 2) As the VERY FIRST thing inside setup(), before anything else:
  const esp_partition_t *run  = esp_ota_get_running_partition();        // the slot THIS app is running from
  const esp_partition_t *prev = esp_ota_get_next_update_partition(run); // the other slot -- where the Launcher lives
  if (prev) {
    uint8_t magic = 0;
    esp_partition_read(prev, 0, &magic, 1);   // read the first byte of the image in the other slot
    if (magic == 0xE9)                        // 0xE9 = a real ESP32 app image is there (the Launcher)
      esp_ota_set_boot_partition(prev);       // boot the Launcher on the next reset / power cycle
  }
```

This boot keeps running the app completely normally — the snippet only
chooses what the *next* boot starts. The `0xE9` check makes it a no-op
when the other slot is empty (e.g. the app was flashed by USB on its
own), so it's safe to leave in permanently.

The launcher also serves this snippet from its own web page (`/snippet`
and `/snippet.txt`) so you can copy it from the device itself.

> **Why not OTA rollback?** The original design relied on the ESP32
> bootloader's rollback (launch as pending-verify, never mark valid).
> On the reference board's Arduino core 2.0.17 bootloader, rollback did
> **not** engage — a launched app simply booted again after a restart.
> The snippet is the mechanism that actually works. Two rules that
> follow from it:
>
> - **Never use an app's own OTA updater while it runs under the
>   launcher** — it would overwrite the launcher's slot.
> - If an app without the snippet gets stuck, recovery is one USB
>   reflash of the launcher. SD contents and settings are untouched.

## Features

- **`.bin` sanity check before launch** — invalid files are rejected with
  the reason on screen; nothing is flashed. The same check runs on web
  uploads, and the web page has a **Check all bins** action that re-tests
  every app on the card. Since 1.15 the check also runs at scan time:
  a bin that can never launch is marked `! bad bin` in the menu right
  away. Web uploads only accept the Arduino IDE's exported binary —
  the file must be named `<Sketch>.ino.bin`; bootloader, partitions
  and merged bins are rejected before the transfer starts.
- **Failed-launch flag** — an app that comes back to the launcher
  *quickly* (within about 2 minutes of launching) 3 times in a row is
  marked `! failed` in the menu: it is bouncing, not running. An app
  that stays away longer has genuinely run, which clears the count —
  and a long run also clears an existing flag. Replacing the app clears
  the flag too.
- **Web management UI** at `http://cyd-launcher.local` (mDNS; the device
  name — and therefore the address — can be changed on the web page):
  upload, replace, delete, rename, reorder, and download/backup apps,
  plus SD-card info. Destructive actions use server-side confirm pages.
  **The Launcher itself cannot be updated over the web** — updating it
  is done physically, over USB, on purpose.
- **Upload PIN & web security** — a random 4-digit PIN is generated at
  each boot and shown in small text at the top of the device's front
  page (and big on its Upload screen). Every web POST requires it.
  Entering it once in the web page's top banner lands on a **Connected**
  page and gives the browser a **random session token** (never the PIN
  itself) that expires after **30 minutes**; the PIN is never written
  into a page. Since 1.15, entering the PIN returns to the main page
  with the accepted / incorrect result shown there inline. **Five wrong PIN guesses lock the web entirely** — the
  CYD's front page shows `PIN LOCKED`, and only a power reset clears
  the lock.
- **QR code** on the device's Upload screen links to the web UI —
  generated at draw time from the current device name, so it stays
  correct after a rename.
- **WiFi** — joins your home WiFi only (never starts its own AP). Scan,
  pick a network, type the password on the on-screen keyboard. Up to 6
  networks saved, each saved only after a successful join.
- **Settings live on the SD card** (since 1.15) — the launcher's own
  settings (brightness, sort, hold time, rotation, device name, saved
  networks, per-app bookkeeping) are kept in
  `/CYD-Launcher/settings.txt` and restored from there at boot; NVS is
  the runtime store and the fallback when no card is present. Touch
  calibration is the exception: it stays in NVS, because it is needed
  before the card is mounted.
- **Wi-Fi Repair** (Options, since 1.15) — erases *only* the NVS
  partition and restarts: the cure for the stale Wi-Fi data that can
  make WiFi/hotspot start fail in every app, without erasing the
  launcher or the SD card. Because settings live on SD, the repair
  costs almost nothing.
- **Launch log** — boots, launches, return verdicts and uploads are
  appended to `/CYD-Launcher/log.txt` on the card, readable from the
  web page (Launch log), so a bouncing app leaves a paper trail.
- **Options screen** — brightness, WiFi setup, touch calibration, SD
  rescan, menu sort (**Name** — `order.txt` then alphabetical — or
  **Recent**, most recently launched first), the hold-to-launch time,
  Wi-Fi Repair, and the device name (renamable right on the device
  since 1.15, using the on-screen keyboard).
- **Front-page extras** — the last-launched app is marked `last`, and the
  first empty menu slot shows the app count and free SD space.
- **Touch calibration** — on first boot, from Options, or by holding the
  BOOT button while the splash screen is showing (see the warning below).
  Bit-bang XPT2046 driver, median-of-5 reads, 4-corner affine fit, stored
  in NVS.
- **No SD card** screen with Retry instead of an empty menu.
- The screen **never sleeps**, and the Launching screen redraws only the
  pixels that change (no full-screen flashing during the copy).

## Hardware & build requirements

- ESP32-2432S028R (2.8″, resistive touch, dual USB)
- A FAT32 SD card in the CYD's slot (VSPI, CS = GPIO 5)
- Arduino IDE with:
  - Board: **ESP32 Dev Module**
  - Partition Scheme: **Minimal SPIFFS (1.9MB APP with OTA)** — required;
    the launcher and every app must be built with it
  - ESP32 core **2.0.17**
  - TFT_eSPI configured with the included
    `setups/User_Setup_CYD_28R_DualUSB.h` (copy it over
    `libraries/TFT_eSPI/User_Setup.h`)

## First flash

1. Open `CYD-Launcher/CYD-Launcher.ino`, set the board and partition
   scheme above, and Upload.
2. On first boot, touch calibration runs — tap the 4 corner markers.
3. Insert any FAT32 SD card — the launcher creates `/CYD-Launcher/` if
   it's missing.

## SD card layout

```
/CYD-Launcher/
  order.txt            <- optional, one folder name per line (Name sort)
  MusicBox/
    app.bin
    meta.txt           <- optional: name= / version= lines
  Chat/
    app.bin
```

The display name defaults to the folder name when `meta.txt` (or its
`name=` line) is missing. The web upload page writes `meta.txt` for you.

## Adding an app

1. In the app's sketch — with the return snippet pasted into `setup()` —
   choose **Sketch → Export Compiled Binary** (Minimal SPIFFS scheme,
   ≤ ~1.9 MB).
2. On the CYD: **Options → WiFi Setup** to join your network if you
   haven't, then tap **+ Upload App**.
3. On a PC/phone on the same WiFi, open `http://cyd-launcher.local`,
   enter the PIN from the CYD's front page in the top banner, tap
   **Set PIN** (you'll see the Connected page), then upload the `.bin` —
   the Binary field is first in the form.
4. The new app appears in the menu. Launch it with a press-and-hold on
   its name (or a plain tap, if the hold time is set to Tap).

## BOOT-button calibration — warning

GPIO0 (BOOT) is a strapping pin: holding it at the exact power-on instant
puts the ESP32 into download mode. So the launcher never samples it at
reset. Instead: power on without touching BOOT, and when the splash
screen appears, hold BOOT for ~1.5 s to start calibration.

## Changelog

- **1.15** — The queued round: uploads, settings and repairs. Web
  uploads now require the IDE's exported `<Sketch>.ino.bin` filename
  (checked in the form and again on the device). Entering the web PIN
  returns to the main page with the result inline instead of landing
  on a separate Connected page. Settings are SD-first: they live in
  `/CYD-Launcher/settings.txt` (NVS remains the runtime store and
  the no-card fallback; calibration stays in NVS). New Options item
  **Wi-Fi Repair** erases only the NVS partition and restarts — the
  fix for stale Wi-Fi data — and with SD settings it costs almost
  nothing. The Upload screen QR is generated from the current device
  name, so it survives renames. Bins that can never launch are marked
  `! bad bin` at scan time. A launch log (`/CYD-Launcher/log.txt`,
  viewable on the web page) records boots, launches and return
  verdicts. The device can be renamed on the device itself. Also
  fixed: a leftover flag clear from before 1.12 silently defeated
  the failed-launch verdict — quick returns are counted again.
- **1.14** — Rotation, LED control, a proper Update page, upload abort,
  and cross-boot. The launcher can now run in any of the four screen
  rotations (Options → Rotation): pick one and the screen redraws in
  the new orientation — tap "Keep this rotation" within 15 seconds or
  it reverts on its own. Touch calibration is stored per rotation (an
  orientation used for the first time asks for its own calibration;
  your existing portrait calibration carries over). The on-board RGB
  LED is now held off — it previously glowed unmanaged — with an
  opt-in Options setting to flash it slowly during web uploads. On
  the web side, each app's Replace link is now an Update page where
  the name, version and .bin can all be changed in one visit (the old
  Rename / set version card is gone). The Uploading screen gains an
  Abort button: tap it on the CYD and the rest of the transfer is
  discarded — nothing is installed. Finally, bootnext: if
  `/CYD-Launcher/bootnext.txt` names an app folder, the launcher
  boots straight into that app instead of showing the menu (the file
  is deleted once read; anything missing or unknown falls through to
  the menu as normal). Companion apps use this to hand over to each
  other in one tap.
- **1.13** — Upload honesty: the PIN is now checked when an upload
  *starts*, not after it finishes. The web form stops you before any
  transfer if there's no typed PIN and no live session, and the CYD
  no longer shows its Uploading screen for a transfer that is already
  known to be PIN-rejected — previously a replace with an expired
  session ran the full transfer, looked successful, and silently kept
  the old app. Also: the CYD's Uploading screen now shows a real
  percentage and a filling bar (the form sends the file size ahead of
  the file); without a size it falls back to the KB counter.
- **1.12** — Failed-flag fix: launches no longer count against an app
  just for being launched. The verdict is made at the next boot from
  how long the app was actually away — only returns within about
  2 minutes count, 3 quick returns in a row mark the app `! failed`,
  and a long run clears the count and any stale flag. Also: leaving
  the Version field blank on the web Replace form now clears the
  app's version (no version line is written to its meta.txt).
- **1.11** — Web security hardening: wrong-PIN lockout (5 guesses, only
  a power reset clears it, shown on the CYD as `PIN LOCKED`); the
  browser cookie now holds a random 30-minute session token instead of
  the PIN; the PIN is no longer pre-filled into web pages (a green
  "Connected" marker shows the session state instead); web self-update
  of the Launcher was **removed** — Launcher updates are USB-only; and
  the Uploading screen redraws differentially like the Launching screen
  (no more flashing during transfers).
- **1.10** — Hold-to-launch time is now a setting on both the CYD
  (Options) and the web page: Tap (no hold), 0.5 s, 1 s, 2 s, 3 s, or
  5 s; saved in NVS, default 3 s.
- **1.9** — Web PIN success page says "Connected"; firm tap is now a
  5-second hold; Launching screen redraws differentially (no flashing).
- **1.8** — Firm tap to launch introduced (press-and-hold with a
  progress bar).
- **1.7** — One-tap "< Top" back to the front page from every screen;
  WiFi Setup moved into Options; sort by Name/Recent; "last" marker;
  web Check-all-bins; device rename.
- **1.6** — PIN shown in small text on the front page; PIN is per-boot.
- **1.5** — Return snippet gains explanatory comments; live on-device
  upload display fixed.
- **1.4** — Screen sleep removed; single-tap sampling fix; "Options"
  rename.
- **1.3** — Return snippet served from the web page.
- **1.2** — Async WiFi scan with a searching screen; binary-first upload
  forms (staged uploads).
- **1.1** — On-device test fixes: keyboard rebuilt on one grid, overlap
  audit, web UI restyle with banner PIN, upload progress.
- **1.0** — First build: menu, WiFi, web uploads, and the 15 specced
  features.

## Disclaimer — AI-assisted project

This project was designed and written with the help of an AI assistant
(Muse by Meta), working from the author's specifications and on-device
test reports. The author directed the features, tested builds on real
hardware, and made the final calls; the code itself is AI-generated.

That has practical consequences if you use it:

- The sketch is checked with a syntax/link stub harness, not a full
  verification suite. Review the code before trusting it, and expect
  that a first compile or flash may need small fixes.
- Behaviour described here reflects the author's hardware (one
  ESP32-2432S028R) and Arduino core 2.0.17. Your panel, core version,
  or SD card may behave differently — the rollback note above is one
  example of a board-specific surprise.
- No warranty of any kind: flash at your own risk. A bad flash of this
  launcher is recoverable over USB, but anything you connect to your
  ESP32 is your responsibility.
