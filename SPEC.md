# FCBL specification (release 1.0.0, protocol 2)

FCBL is the bootloader of the STM32G031G8 boards used by the OK2MTW projects
(Matek CRSF-PWM-6 board). It is the single source for:

- [CRSF-PWM Stabilizer](https://github.com/OK2MTW/CRSF-PWM-Stabilizer) (firmware `mstab`),
- FC IO module of the FlightControler project (firmware `fcio`).

This document describes the bootloader itself, its two update protocols and
the contract between the bootloader and an application. The source is
[`src/bl.c`](src/bl.c); if the two differ, the code is right and this file
must be fixed.

## 1. Hardware

| Item | Value |
| --- | --- |
| MCU | STM32G031G8 (Cortex-M0+, 64 kB flash in 2 kB pages, 8 kB RAM) |
| Clock in the bootloader | HSI16 after reset, no PLL (16 MHz) |
| UART1 | PB6 Tx1 / PB7 Rx1, AF0, pull-up on RX |
| UART2 | PA2 Tx2 / PA3 Rx2, AF1, pull-up on RX |
| LED | PC14 output (Matek board: active low) |
| Outputs | never touched: all other pins stay inputs (no servo or ESC pulses) |

## 2. Flash layout

| Address | Size | Content |
| --- | --- | --- |
| `0x08000000` | ≤ 10 kB (now ≈ 3.3 kB) | bootloader; vectors, then the **info block** at `0x08000040` |
| `0x08002800` | 2 kB | **request page**: byte 0 = 1 (cable) or 2 (radio); layout compatible with the original Matek bootloader page |
| `0x08003000` | 50 kB | application (`0x08003000–0x0800F7FF`) |
| `0x0800F800` | 2 kB | application settings (recommended; never erased by a radio update) |

Info block (8 B at `0x08000040`): `"FCBL"`, version (1 B), 3 B zero. FCBL v1
has code at this address, so an application reads the version as 0 there.

## 3. Start-up

| Byte 0 of the request page | Valid application | Behaviour |
| --- | --- | --- |
| other | yes | listens **300 ms** on both UARTs (115200), then starts the application |
| other | no | stays in the bootloader, cable mode |
| 1 | – | cable mode until `GO` |
| 2 | – | **radio mode** until a successful `END`; with a valid application back to it after **60 s** without a valid frame (only before `START`) |

- "Valid application" = stack pointer in RAM (`0x20000000 < SP ≤ 0x20002000`)
  and an odd reset vector inside the application area.
- A valid cable frame during the 300 ms window keeps the bootloader running
  (cable mode).
- LED: toggles every 50 ms in the window, 100 ms in cable mode, 250 ms in
  radio mode.
- The request byte is cleared by `GO` or a successful `END`. Clearing erases
  the request page and writes back its **first 64 B** (byte 0 = 0); the rest of
  the page is lost.

Before jumping to the application the bootloader waits for both UARTs to
finish sending, stops SysTick, resets USART1, USART2 and GPIOA–F, disables all
peripheral clocks, sets `VTOR = 0x08003000`, loads SP from the application and
jumps to its reset vector. Interrupts are never enabled in the bootloader.

## 4. Protocol v1 – cable

UART1 and UART2, **115200 8N1** (in radio mode only UART2). The bootloader
answers on the port the frame came from.

```text
host → BL:  A5  cmd     lenL lenH  payload…  crcL crcH
BL → host:  5A  status  lenL lenH  payload…  crcL crcH
```

CRC16-CCITT (poly 0x1021, init 0xFFFF) over cmd/status, length and payload.
Numbers little endian. Max. payload 264 B. A frame must not pause longer than
100 ms between bytes.

| cmd | Name | Payload | Reply payload |
| --- | --- | --- | --- |
| 0x01 | HELLO | – | `"FCBL"`, version (2), application address (4), flash end (4), page size (2), IDCODE (4), request byte (1), application valid (1) |
| 0x02 | ERASE | address (4), page count (2) | – ; only whole pages from `0x08003000` |
| 0x03 | WRITE | address (4), data (multiple of 8, ≤ 256) | – ; only from `0x08003000`, 8-byte aligned |
| 0x04 | CRC32 | address (4), length (4) | CRC32 (4), as zlib, of any flash range |
| 0x05 | READ | address (4), length (2, ≤ 256) | data |
| 0x06 | GO | – | OK, then clears the request byte and starts the application |

Status: 0 OK, 2 unknown command, 3 bad address, 4 flash error, 5 bad length,
6 no valid application.

Typical host sequence (`iobl.py flash`): HELLO (repeated until the window
catches it, or after the application command 0x01), ERASE of the image pages
only, WRITE in 256 B pieces, CRC32 compare, GO. The settings page survives as
long as the image is shorter than 50 kB.

## 5. Protocol v2 – radio (CRSF)

Radio mode is entered only through the request byte 2 (set by the
application). UART1 then runs **CRSF at 420 000 Bd** (16 MHz / 38, +0.3 %),
so an ELRS receiver or another CRSF host (ESP) stays connected. The same
frames are also accepted on UART2 at 115200 (tests from a PC); v1 keeps
working on UART2.

Frames are CRSF 0x32 Command frames with the extended header:

```text
host → BL:  sync len 32 | C8 EA A5 sub data…  crcBA | crcD5
BL → host:  C8   len 32 | EA C8 A5 sub|0x80 data…  crcBA | crcD5
```

- sync: 0xC8, 0xEE, 0xEA or 0xEC; destination 0xC8 or 0x00 (broadcast).
- crcBA: CRC8 poly 0xBA over the type (0x32) up to the last data byte
  (EdgeTX `crossfireTelemetryPush` adds it itself).
- crcD5: normal CRSF CRC8 poly 0xD5 over type up to crcBA.
- Numbers **big endian**.

| sub | Name | Data | Reply |
| --- | --- | --- | --- |
| 0x10 | PING | – | 0x90: state 1 (bootloader), version (1), max. size (4) = 51 200, next offset (4), started (1) |
| 0x11 | START | size (4), CRC32 (4) | 0x91: status, next (4). Size: multiple of 8, ≥ 64, ≤ 51 200 (the image padded with 0xFF; the CRC32 is over the padded image). Erases only the pages of the image |
| 0x12 | DATA | offset (4), data (multiple of 8, ≤ 48) | 0x92: status, next expected offset (4) |
| 0x13 | END | – | 0x93: status; on success the bootloader starts the new application ~30 ms after the reply |

Status: 0 OK, 1 wrong state, 2 bad size, 3 flash error, 4 CRC mismatch,
5 unexpected offset (the host rewinds to "next": go-back-N with a window of
several pieces is allowed).

**Safety rule:** the first double word of the image (SP + reset vector) is kept
in RAM and written only after the CRC32 of the whole image matches. An
interrupted transfer never leaves a startable half image: the board stays in
the bootloader and the host simply starts again.

Measured through ELRS with `msfw.lua` (48 B pieces, window 4): about 420 B/s.

## 6. Contract for applications

An application that runs behind FCBL must:

1. Be linked at **`0x08003000`**, at most until `0x0800F7FF` (50 kB).
2. Set `VTOR = 0x08003000` and its own clock (it starts on HSI16 with the
   peripherals in reset state and interrupts enabled at the CPU level).
3. Enter the bootloader only by writing the request page: erase
   `0x08002800`, write the double word `{mode, 0xFF…}` (mode 1 = cable,
   2 = radio), then a system reset. Save its own settings first.
4. Keep its settings outside the request page – recommended `0x0800F800`,
   which neither a radio update nor a cable update of an image < 50 kB
   erases. Never store anything in the first 64 B of the request page
   expecting it to survive more than one update.
5. Read the bootloader version from the info block (`0x08000040`) before
   offering a radio update (v1 has no radio mode).
6. Refuse to enter the bootloader while a motor may run (the outputs stop in
   the bootloader).

Recommended application commands (CRSF 0x32, Command ID 0xA5, destination
0xC8; replies `dest EA, orig C8, A5, sub|0x80, data…`), used by the host
tools `iobl.py --enter`, `msfw.lua`, `fcfw.lua` and the ESP:

| sub | Meaning | Reply |
| --- | --- | --- |
| 0x01 | enter the bootloader, cable mode | – (reset) |
| 0x02 | restart | – |
| 0x03 | enter the bootloader, radio mode | 0x83: 0 OK, 1 refused (not on the ground), 2 bootloader too old |
| 0x10 | PING | 0x90: state 0 (application), FW major, minor, patch, FCBL version, then optional device bytes (FC IO: 0x49 `I`) |

The host tells the application (state 0) from the bootloader (state 1) by
the first byte of the 0x90 reply.

## 7. Versions

| Release | Protocol (`BL_VERSION`) | Changes |
| --- | --- | --- |
| – | 1 | cable protocol on both UARTs, 300 ms window, request byte 1 (FC IO 0.1–0.2; before this project, not released) |
| 1.0.0 | 2 | radio mode (request byte 2, CRSF 420 kBd, START/DATA/END), info block at `0x08000040`, first double word written last (CRSF-PWM Stabilizer 1.0.0, FC IO 0.3.0) |

The **release version** `X.Y.Z` is in the file `VERSION` and in the release
file name `fcbl-X.Y.Z.bin`. The **protocol number** is `BL_VERSION` in
`src/bl.c`; the info block, the HELLO and the PING replies report it, and
applications and hosts check it. Any change of the binary needs a new
release version, a line in this table and a new release file; the protocol
number changes only when the protocol or the application contract changes.
