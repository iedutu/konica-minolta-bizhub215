# bizhub215-app

A macOS printer and scanner driver for the **KONICA MINOLTA bizhub 215** copier, connected by USB.

It follows Apple's current approach: no PPD, no CUPS filter, no kernel extension and no administrator rights. A small background app owns the copier's USB connection and presents it to macOS as two driverless devices:

- an **AirPrint / IPP Everywhere printer**, so any app prints through macOS's built-in printing;
- an **AirScan (eSCL) scanner**, so Image Capture, Preview and any app that uses Apple's scanning framework can scan from the glass and the document feeder, one- or two-sided.

Both are visible only on this Mac. They listen on loopback only, and their Bonjour announcements stay on this Mac.

> Unofficial; not affiliated with or endorsed by KONICA MINOLTA. KONICA MINOLTA, bizhub and the KONICA MINOLTA logo (used for the app and printer icons) are trademarks of KONICA MINOLTA, INC.

## Features

| | |
|---|---|
| Printing | 600 dpi monochrome, multiple copies |
| Two-sided printing | long edge and short edge (the copier's duplex unit) |
| Paper sizes | A3, A4, A5, A6, B4, B5, Letter, Legal, Ledger, Executive, Invoice (Statement), #10 envelope |
| Paper sources | Auto, Tray 1, Tray 2, Bypass |
| Paper types | Plain, Recycled, Heavy, Card, Transparency, Envelope |
| Scanning | 150 / 300 / 600 dpi; colour, greyscale, black & white; JPEG, PNG, PDF |
| Scan sources | glass (up to A3 / 297 × 431.8 mm), document feeder, two-sided document feeder |
| Integration | starts at login (System Settings › General › Login Items), menu-bar icon, printer icon |

## Requirements

- macOS 27 or later, Apple silicon (arm64).
- Xcode Command Line Tools: `xcode-select --install`.
- Homebrew with `openssl@3` and `pkgconf`: `brew install openssl@3 pkgconf`. The build links OpenSSL statically, so the installed app doesn't depend on Homebrew.
- Internet access for the first build. PAPPL 1.4.12 is downloaded and checked against a pinned SHA-256.

## Install

```sh
make            # builds build/bizhub215.app (fetches and builds PAPPL the first time)
make install    # installs to ~/Applications and starts it
```

`make install`:

1. copies `bizhub215.app` to `~/Applications`;
2. registers it as a login item with `SMAppService`, which starts it now and at every login;
3. adds the print queue **bizhub_215** (`ipp://localhost:8215/ipp/print`, IPP Everywhere).

If macOS asks, allow "bizhub 215" in **System Settings › General › Login Items**, then run `make install` again.

The scanner needs no setup. Open **Image Capture** or **Preview › File › Import from Scanner** and choose **KONICA MINOLTA bizhub 215**.

### Update

Run `make install` again after pulling changes. The script unregisters the running copy, waits for macOS to release it, replaces the app and registers the new build. macOS ties a login item to the exact signature of the build that registered it, and these local builds are signed ad hoc, so that pause is needed.

### Uninstall

```sh
make uninstall                          # removes the queue, login item and app
sh scripts/uninstall.sh --purge         # …and the saved settings and spool
```

## Using it

- **Print** from any app to "KONICA MINOLTA bizhub 215". Choose two-sided, paper source and paper type in the print dialog.
- **Scan from the glass:** place the original face down in the top-left corner. The scan shows the glass as the copier sees it. Use Image Capture's *Rotation Angle* to rotate the result.
- **Scan from the feeder:** the bizhub 215 feeder takes A4 sheets **long edge first**, face up, text readable as the sheet lies. The driver scans such portrait pages sideways and rotates them upright. This applies to sizes up to 297 mm long, on both sides of a two-sided scan. Longer originals such as A3 or Legal go through short edge first and are not rotated.
- **Scan both sides:** in Image Capture choose Scan Mode **Document Feeder**, click **Show Details** and tick **Duplex**. If the checkbox is missing after an update, quit Image Capture (⌘Q) and reopen it, since it caches the scanner's capabilities.
- **Status and settings:** click the menu-bar icon, or open <http://localhost:8215/>.

## How it works

```
 apps ─► macOS printing (AirPrint) ──IPP──►  ┌────────────────────────┐  USB if 1: GDI/JBIG print
                                             │  bizhub215.app         │
 Image Capture / Preview ─────eSCL───────►  │  (PAPPL + eSCL server) │  USB if 0: scanner
                                             └────────────────────────┘
```

- **`src/main.c`:** creates the PAPPL system on `localhost:8215`, the print queue bound to the copier's serial number, and the eSCL server on `localhost:8216`.
- **`src/driver.c`:** the printer driver. PAPPL renders PDF and other documents to 600 dpi raster and dithers to 1 bit. The driver compresses each page with JBIG (jbigkit) and wraps it in the copier's PJL/GDI job format. Back sides of two-sided jobs are rotated 180°. Copier status comes from USB port status.
- **`src/escl.c`:** the eSCL (AirScan) server: capabilities, status, scan jobs, page delivery, and a local-only `_uscan._tcp` Bonjour announcement.
- **`src/scanner.c`:** the copier's scanner protocol, the "magicolor 03" command family on USB interface 0. It covers status, scan parameters, page geometry and block reads, and waits for the carriage to return after each page.
- **`src/usbio.m`:** USB access through Apple's `IOUSBHost` framework. No kext, dext or libusb.
- **`src/imageout.m`:** JPEG, PNG, TIFF and PDF encoding with ImageIO / CoreGraphics.
- **`src/login.m`:** login item registration (`SMAppService`).

### Files and logs

| | |
|---|---|
| App | `~/Applications/bizhub215.app` |
| Log | `~/Library/Logs/bizhub215.log` |
| Settings, spool | `~/Library/Application Support/bizhub215/` |
| Login item | `local.bizhub215.app` (`launchctl print gui/$(id -u)/local.bizhub215.app`) |
| Ports | 8215 (IPP + web interface), 8216 (eSCL), loopback only |

## Troubleshooting

- **Nothing prints or scans:** check the service with `~/Applications/bizhub215.app/Contents/MacOS/bizhub215-app login-status` and read the log. `make install` restarts it.
- **The service doesn't start after a rebuild** ("Launch Constraint Violation" in Console): run `make install` again, which unregisters and re-registers the login item.
- **Image Capture shows the scanner but a scan never finishes:** look for `[Scanner]` lines in the log. Every request from a scanning app is logged with its path.
- **Crash reports** are in `~/Library/Logs/DiagnosticReports/bizhub215-app-*.ips`.

## Developer tools

```sh
make test    # USB descriptor dump and a 150 dpi greyscale glass scan (copier connected)
build/scantest 300 color adf out.pnm    # dpi gray|color|lineart platen|adf
```

Things not to send the scanner: command `03 0a` (abort) and `03 11 01`. The latter wedges the scanner until the copier is power-cycled.

## Network (Ethernet): not supported yet

The copier's built-in 10/100 network card offers raw printing (port 9100), LPD, IPP 1.0 and a scanner port (4567). In testing, the network card stopped responding entirely after connections to the scanner port, and only a power cycle brought it back. Network support is on hold, and USB is the supported connection.

## Licence

GPL-3.0-or-later (see `LICENSE`). It includes jbigkit (GPL-2.0-or-later, `vendor/jbigkit`) and links PAPPL (Apache-2.0).
