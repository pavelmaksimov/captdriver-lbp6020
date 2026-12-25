# captdriver-lbp6020

Native 64-bit (`x86_64` / `aarch64`) open-source CUPS driver (`rastertocapt` + PPD) for **Canon i-SENSYS LBP6020 / LBP6020B** (`USB ID 04a9:2771`, `CAPT 3.0`) on modern Linux — **no 32-bit `:i386` runtime libraries and no proprietary `ccpd` daemon**.

[Русская версия](README.ru.md)

## Why This Exists

Canon's official Linux CAPT driver from the early 2010s relies on closed-source 32-bit binaries and the `ccpd` background daemon, which routinely break on modern 64-bit distributions (Ubuntu 24.04/26.04, Debian 13, Fedora, Arch). Existing open-source `captdriver` branches targeted older CAPT 2.0 (`LBP2900` / `LBP3000`) or `1-bpp` CAPT 3.0 models and failed on `Canon LBP6020` (`DevID 0x09BD`) with diagonal staircase-shifted text, sleep-mode hangs, or mid-page timeouts.

This repository fixes all five hardware-specific `CAPT 3.0` requirements of the `LBP6020` / `LBP6020B` controller:

1. **True `2-bpp` raster at `600x600 DPI` (`LineSize = 1184` bytes):** At `600x600 DPI` (`ResFlag = 0x11`), the `LBP6020` video ASIC decodes **2 bits per pixel** (`4736` px = `1184` bytes/line, 4-byte DMA aligned, `68`-byte `0xD0A0` header with `D0A0[16] = 0x02`, `SuperSmooth = 0x00`, `D0A0[54] = 0x40`). Feeding `1-bpp` (`592` bytes/line) packs two scanlines into one and produces diagonal staircase skew. (`1-bpp` `592` bytes/line is also supported in `600x400 DPI` draft mode.)
2. **Sleep-mode wakeup ordering (`Eng & 0x8000`):** In energy-saving mode (`GetExtendedStatus` `0xA0A8` -> `Eng = 0x8000`), `LBP6020` firmware ignores `SetPowerDown(1, 0)` (`0xE0BA`) unless the host **reserves the unit first** via `ReserveUnit` (`0xA2A0`) and waits for `PRINTER_FREE | UNIT_FREE` (`0x0041`) to clear.
3. **CAPT 3.0 online-bit semantics & USB bulk-OUT safety guard:** Online readiness is determined strictly by `!OFFLINE` (`0x10`) and `!NOTREADY` (`0x02`) without resetting multi-page counters on bit `0x20`. If hardware refuses `GoOnline` (open cover, missing cartridge, paper jam), the filter releases the unit (`0xE0A9`) and exits immediately without pouring video packets into a stalled USB bulk-OUT FIFO.
4. **`65 KB` Hi-SCoA band grouping across the 15-slot `BufLevel` queue:** Every `0xC0A0` (`IC_VIDEO_DATA`) packet consumes **1 of 15 hardware `BufLevel` slots** regardless of byte size. Sending one 70-line band per packet exhausts all 15 slots at 15% of an A4 page before `StartPrint` (`0xE0A7`) can drain them. Packing whole 70-line Hi-SCoA bands into `<= 65,280`-byte blocks (`Blk = 0xFFF0`) fits an A4 `2-bpp` page in 3–7 slots, with local slot tracking and automatic mid-stream `StartPrint` for ultra-dense graphics.
5. **Closing `CAPTJob#` slots (`JobFlag = 3`) & `ReserveUnit = 0x85` recovery:** On `CAPT 3.0`, `ReleaseUnit` (`0xE0A9`) only drops the port reservation while `SetJobInfo2` (`0xE1A1`) with `JobFlag = 6` (`SENDCOMPLETE`) keeps the firmware `CAPTJob#` slot open, exhausting the 7-slot table on the 8th consecutive job (`ReserveUnit` reply `0x85`). The filter now closes jobs with `JobFlag = 3` (`COMPLETE`) or `4` (`ABORT`), sends per-job page counts with full `tm_year + 1900` / `tm_mon + 1` timestamps, confirms `!CMD_BUSY` and `PRINTER_FREE` after `ReleaseUnit`, reaps stale open `CAPTJob#` entries with `JobFlag = 5` (`CLEANUP`), and aborts cleanly (exit `1`) without sending page data if `ReserveUnit` still fails.

## Supported Printers

| Model | USB ID | Protocol | Status |
| --- | --- | --- | --- |
| **Canon i-SENSYS LBP6020 / LBP6020B** | `04a9:2771` | CAPT 3.0 (`DevID 0x09BD`) | Verified on physical hardware (Ubuntu 26.04 `x86_64`, CUPS 2.4) |
| Canon LBP6000 / LBP6018 | `04a9:271a` | CAPT 3.0 (`DevID 0x09BC`) | Included (`ppd/CanonLBP-6000.ppd`) |
| Canon LBP3010 / LBP3018 / LBP3050 | `04a9:26da` | CAPT 3.0 (`DevID 0x09BA`) | Included (`ppd/CanonLBP-3010-3018-3050.ppd`) |
| Canon LBP2900 / LBP3000 | `04a9:2676` / `266a` | CAPT 2.0 | Included (`ppd/CanonLBP-2900-3000.ppd`) |

## Quick Install

### 1. Build & Run Offline Protocol Self-Test

Dependencies: `gcc`, `libcups2` (`libcups2-dev` on Debian/Ubuntu or `cups-devel` on Fedora; fallback CUPS headers are bundled in `include/cups/`).

```bash
git clone https://github.com/pavelmaksimov/captdriver-lbp6020.git
cd captdriver-lbp6020
./build.sh
python3 tests/test_capt3_protocol.py
```

### 2. Disable Legacy `ccpd` (if previously installed)

If you ever installed Canon's proprietary driver, stop and mask `ccpd` so it does not hijack the USB interface from CUPS:

```bash
sudo systemctl disable --now ccpd.service 2>/dev/null || true
sudo systemctl mask ccpd.service 2>/dev/null || true
```

### 3. Install CUPS Filter & Register Queue

```bash
sudo install -o root -g root -m 0755 rastertocapt /usr/lib/cups/filter/rastertocapt
sudo install -o root -g root -m 0644 ppd/CanonLBP-6020.ppd /usr/share/cups/model/CanonLBP-6020.ppd

# Find your printer's exact usb://Canon/LBP6020?serial=... URI:
lpinfo -v | grep -i LBP6020

# Register the CUPS queue (replace <URI> with the usb:// URI from lpinfo -v):
sudo lpadmin -p LBP6020 -E -v "<URI>" -m CanonLBP-6020.ppd
```

Print a document at `1:1` scale:

```bash
lp -d LBP6020 document.pdf
lpstat -p LBP6020 -o
```

## Fine Margin Calibration (Optional)

Hardware non-printable margins on `Canon LBP6020` are `118 px` (`5.0 mm` at `600 DPI`) on all four edges of A4 (`Paper = 4960x7014 px`, `Printable = 4724x6778 px`). If your paper tray guides introduce a slight mechanical shift, nudge margins per job without editing the PPD (`24` pixels ≈ `1.0 mm` at `600 DPI`):

```bash
lp -d LBP6020 -o captOffsetX=0 -o captOffsetY=0 document.pdf
```

You can also generate a ruler-free A4 `1:1` margin, fold-symmetry, and bank-card (`85.60 x 53.98 mm`) calibration sheet via `tools/generate_margin_gauge.py`.

## Bootstrap With Your Coding Agent

Paste this prompt into Claude Code, Cursor, or Google Antigravity on your Linux machine:

```text
Clone and install https://github.com/pavelmaksimov/captdriver-lbp6020 for my USB Canon LBP6020 printer:
1. Run ./build.sh and python3 tests/test_capt3_protocol.py.
2. Mask ccpd.service if present, install rastertocapt into /usr/lib/cups/filter/ and ppd/CanonLBP-6020.ppd into /usr/share/cups/model/.
3. Detect the usb://Canon/LBP6020 URI via lpinfo -v, configure the LBP6020 queue with lpadmin, and print a 1-page A4 test sheet.
```

## Troubleshooting

- **Inspect handshake & page milestones:** `rastertocapt` logs concise `CAPT:` milestones at CUPS's default `LogLevel warn`:
  ```bash
  grep 'CAPT:' /var/log/cups/error_log | tail -n 30
  ```
- **Printer unresponsive after a previous crashed driver:** If an older driver poured raw video data into the printer while asleep, software `usbreset` will not clear the internal CAPT RAM — flip the physical power switch on the printer OFF for 3–5 seconds and back ON once.

## License

Licensed under the **GNU General Public License v3.0** — see [LICENSE](LICENSE) and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md). Based on [`agalakhov/captdriver`](https://github.com/agalakhov/captdriver) and community CAPT 3.0 research.
