# UzeGBP — Game Boy (DMG) APU VGM Player for Uzebox

A lightweight **Game Boy (DMG) APU** player for **Uzebox**, capable of streaming **.VGM** from **SPI RAM** while mixing audio in real time. The SD card is used only to **prefetch/fill SPI RAM**, not for direct playback.

> **Status:** Working VGM player. **VGZ (gzip) is not yet implemented** (planned).

---

## Features

- DMG APU emulation: **2× pulse** (Ch1 w/ sweep, Ch2), **wave** (Ch3, 32×4-bit), **noise** (LFSR 15/7-bit).
- Real-time **VGM** parser (DMG command set → Uzebox mixer).
- **SPI-RAM streaming path**: background sector prefetch from SD → ring/linear buffer in SPI RAM → zero-seek playback.
- Optional **shadow for Ch3 waveform** updates to avoid mid-sample artifacts.
- File browser UI, pause/play/FF, on-screen timer, skin color cycling.

## Requirements

- **Uzebox** with **≥128 KiB SPI RAM** (works with larger parts up to 8 MB).
- SD card (FAT) for file loading (**Petit FatFs**).
- **AVR-GCC** toolchain compatible with Uzebox builds.

## Building

Use unmodified upstream Uzebox commit `0d8af44` or newer for `NO_CHANNELS` support. Place the source at `uzebox/demos/UzeGBP` and build with the standard AVR toolchain:

```sh
make -C default
```

The Makefile uses the kernel at `../../../kernel` and `gconvert`/`packrom` under `../../../bin`. `NO_CHANNELS=1` omits unused stock synth state while retaining the PCM playback buffer; no kernel patches are required.

## Usage

Copy only **`UZEGBP.UZE`** to the SD-card root and launch it. The bundled track starts automatically. No separate runtime music or data file is required.

`vgm/SPIROU5.VGM` is the default build input, embedded through packrom's `dependency=` support. Override it with `make -C default BUNDLED_VGM=/path/to/song.vgm`.

The file browser can select additional optional uncompressed VGM files. Controls include pause/play/FF, volume and skin; the timer shows **MM:SS:ff**.

## Technical Notes

- **Mixer rate:** `262 * 60 = 15720 Hz` (Uzebox line rate).
- **DMG base clock:** `4,194,304 Hz`; channel tick sources derived per hardware.
- **VGM timing:** 44.1 kHz waits are converted to 15.72 kHz samples with fractional carry to preserve long-term sync.
- **Frame sequencer (DMG):** **512 Hz**, 8-step
  - Length: **256 Hz**
  - Sweep (Ch1): **128 Hz**
  - Envelope: **64 Hz**
- **Pulse (Ch1/Ch2):** 12.5/25/50/75% duty; Ch1 implements hardware sweep; both support length & envelope.
- **Wave (Ch3):** 32×4-bit RAM with 4-level output scaling; safe mid-sample write behavior; optional banked/shadow update.
- **Noise (Ch4):** Programmable LFSR (clock shift/divisor) with short-mode (7-bit); length & envelope supported.
- **Stereo/panning:** **NR50/NR51** respected and mixed down for Uzebox output.
- **I/O path:** SD → sector prefetch → **SPI RAM ring/linear buffer** → parser/decoder → mixer. Playback never seeks SD during active mixing.

## Roadmap

- **VGZ** (gzip) decompression.
- Optional **GBS** playback mode.
- Playlist support and additional UI polish.

## Credits

- Initial inspiration: **gbsplay** by **mmitch** — https://github.com/mmitch/gbsplay
- Uzebox, Petit FatFs, and community resources for platform support.

## License

This repository is licensed under **GPL-3.0**.
If you copy code from third-party repositories, also comply with their licenses.


## Shared metadata and title display

The identical headers in [`player_common/`](player_common/README.md) are shared with UzePSG, UzeVBP, UzeGBP, UzeWSP and UzePOKEY. VGM files use the same bounds-checked GD3 reader; metadata-free files fall back to their selected filename. Titles use an 18-column field, a 120-frame initial hold, one step per eight frames, and a three-space wrap gap. The common code allocates no persistent text buffer; each player retains its own storage and audio path.

## Shared networking

Open the SD browser and press **R** to browse the player’s UNFS music mount.
Use UNTool to configure the saved Wi-Fi/account/TLS connection. Search includes
filenames, embedded GD3 metadata and curated server descriptions; for example,
`author:alice` or `game:demo`. Transfers pause audio and validate packet and file
checksums. Cancelling a partial download reloads the bundled fallback.

`make -C default PLAYER_NETWORK=0` omits networking and its UART buffers.
The default uses 115200 baud temporarily; `PLAYER_NETWORK_BAUD=9600` keeps the
saved baud. Build flags, the PCM backend, GD3 decoding, title scrolling and the
network browser are maintained together in [player_common](player_common/README.md).
Every repository includes its own copy and builds with the unmodified upstream
kernel. Deploy only the padded `.uze`; packrom appends its bundled data using
`dependency=`. No separate runtime data file is required.

## Keyboard, mouse and joypad input

Port 1 accepts a joypad or SNES/Hyperkin mouse. Port 2 accepts an Uzebox keyboard
interface, or a second joypad/mouse. Mouse buttons and movement work on either
port; a mouse on port 1 can be used with the keyboard on port 2.

- **Arrows:** move the pointer; **Enter/Space:** activate the pointed control.
- **O:** open the bundled/SD browser; **Escape:** close the browser or cancel.
- **N:** open Network from the SD browser. In Network, **S** opens search
  and **Page Up/Page Down** change pages. Type the query directly; **Enter**
  accepts, **Backspace/Delete** erases, and **Escape** restores the old query.
- Shift and Caps Lock work for text, including punctuation such as `author:`.

Keyboard polling runs once per VSync and cannot relatch the controller bus
between a mouse's standard and extended words. Mouse events use separate UI
bits so a click cannot also become joypad X/A. The input implementation and
decoder are shared in `player_common/player_input.*` and `player_keyboard.*`.
Only the single padded `.uze` is needed on the SD card.
