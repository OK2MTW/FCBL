# FCBL – bootloader for STM32G031 boards

Current release: **1.0.0** (protocol 2) – [releases](https://github.com/OK2MTW/FCBL/releases)

A small bootloader (≈ 3.3 kB) for the STM32G031G8 on the **Matek CRSF-PWM-6**
board. It updates the firmware over a UART cable or **over CRSF** – from the
transmitter through an ELRS link, or from another CRSF host such as an ESP32.
It never drives the outputs and never erases itself, and an interrupted
update never starts a half-written firmware.

This is the **single source** of the bootloader for:

| Project | Firmware | Uses |
| --- | --- | --- |
| [CRSF-PWM Stabilizer](https://github.com/OK2MTW/CRSF-PWM-Stabilizer) | `mstab` | `bootloader/fcbl-1.0.0.bin` |
| FC IO module (FlightControler I/O) | `fcio` | `bootloader/fcbl-1.0.0.bin` |

The projects contain **only the released binary**, never the source. The
bootloader is compiled here, and only when it changes.

## Contents

| Path | Content |
| --- | --- |
| [`SPEC.md`](SPEC.md) | full specification: flash layout, start-up, cable protocol v1, radio protocol v2, contract for applications, versions |
| `VERSION` | release version (`X.Y.Z`) |
| `src/bl.c`, `src/bl.ld` | source (C, no libraries, registers only) and linker script |
| `release/fcbl-X.Y.Z.bin` | released binaries (in git), `release/SHA256SUMS.txt` |
| `tools/build.py` | build; `--release` writes `release/fcbl-X.Y.Z.bin` |
| `tools/deploy.py` | copies the latest release into the projects (`<project>/bootloader/`) |

## Versions

Two numbers, see [`SPEC.md`](SPEC.md) § 7:

- **Release version** `X.Y.Z` (file `VERSION`, file name, GitHub release
  tag `vX.Y.Z`): patch = fix without protocol change, minor = compatible
  extension, major = incompatible change.
- **Protocol number** (`BL_VERSION` in `src/bl.c`, 1 byte): what the binary
  reports in its info block, HELLO and PING replies. Applications and hosts
  check this number. Release 1.0.0 has protocol **2**.

## Flashing the bootloader into a board

> **Warning – this cannot be undone.** The Matek CRSF-PWM-6 leaves the
> factory with its firmware read-protected (RDP level 1). Removing the
> protection is the only way in, and the chip then **erases its whole flash:
> the original Matek bootloader and firmware are gone for good**. They cannot
> be read out beforehand (that is what the protection is for) and Matek does
> not offer the bootloader for download. The manufacturer warranty very likely
> ends.
>
> The Matek *firmware* (the `crsf_pwm_vX.Y.Z.bin` files from Matek's web) can
> later be loaded again through FCBL – it runs at `0x08003000` like any other
> application. But at its first start it **switches the read protection on
> again** (RDP level 1). FCBL keeps working, yet the board is locked once more:
> SWD cannot read the flash, and any later SWD flashing (for example a new
> bootloader) means another full erase. The original Matek bootloader never
> comes back.

Usually you do not flash FCBL alone: each project publishes a
`<fw>-X.Y.Z-stlink.bin` image (FCBL + firmware in one file), which is written
the same way. FCBL alone is useful for a board that gets its firmware later
over the cable.

### You need

- ST-Link V2 (original or clone) and four thin wires,
- [STM32CubeProgrammer](https://www.st.com/en/development-tools/stm32cubeprog.html)
  (free from STMicroelectronics, contains the command-line tool
  `STM32_Programmer_CLI`),
- `fcbl-1.0.0.bin` from the [releases](https://github.com/OK2MTW/FCBL/releases)
  (or the project's `-stlink` image),
- a soldering iron with a fine tip (the pads are small).

### 1. Connect

| ST-Link | Pad on the back side of the CRSF-PWM-6 |
| --- | --- |
| SWCLK | **C** |
| GND | **G** |
| SWDIO | **D** |
| 3.3V | **3** |

**Bt** and **Rst** stay unconnected. Disconnect everything else (receiver,
servos, ESC, battery): the ST-Link powers the board with 3.3 V. A picture of
the pads is in the
[Stabilizer wiki](https://github.com/OK2MTW/CRSF-PWM-Stabilizer/wiki/First-Flashing-with-ST-Link).

### 2. Remove the read protection (erases everything)

```text
STM32_Programmer_CLI -c port=SWD freq=950 -ob RDP=0xAA
```

`RDP=0xAA` is level 0 (no protection); the chip erases the whole flash while
changing the option byte. A lower `freq` (for example 480) helps with long
wires or a poor clone. Skip this step on a board that is already unlocked.

### 3. Write the bootloader

```text
STM32_Programmer_CLI -c port=SWD freq=950 -w fcbl-1.0.0.bin 0x08000000 -v
```

(or the `-stlink` image of a project, also at `0x08000000`). On an unlocked
board this rewrites only the first two flash pages; an application and its
settings stay.

The graphical STM32CubeProgrammer works too: *Connect* (SWD), *OB → Read Out
Protection → AA → Apply*, then *Erasing & Programming*, the file, start
address `0x08000000`, *Verify programming*.

### 4. Power-cycle

Disconnect the ST-Link and power the board again. After a full erase the
STM32G0 remembers "flash is empty" until the next power-on reset, and a soft
reset would start ST's ROM loader instead of FCBL. Without a power-cycle the
flag can be cleared through the ST-Link:

```text
STM32_Programmer_CLI -c port=SWD mode=HOTPLUG -w32 0x40022000 0x00040602 -rst
```

### 5. Check

- FCBL alone (no application): the LED **blinks fast** – the bootloader waits
  in cable mode. Load the firmware over a USB-UART cable on Tx2/Rx2/G (or
  Tx1/Rx1) at 115 200 Bd with the project's `tools/iobl.py`.
- `-stlink` image: the firmware starts; see the project's documentation.

| Problem | What to try |
| --- | --- |
| `No STM32 target found` | check C/D/G/3, swap C and D, lower `freq`, make sure nothing else powers the board |
| `-ob RDP=0xAA` fails | power-cycle the board, lower `freq`, try again |
| nothing happens after power-up | step 4; the update images `<fw>-X.Y.Z.bin` belong to `0x08003000` and contain no bootloader |

## Build and release

Needs Python 3.8+ and the GNU Arm Embedded toolchain (`arm-none-eabi-gcc`;
on Windows the xPack GCC from the Arduino STM32 core is found automatically).

```text
python tools/build.py                 # build/fcbl.bin
python tools/build.py --release       # release/fcbl-X.Y.Z.bin + SHA256SUMS.txt
python tools/deploy.py C:/Dev/CRSF-PWM-Stabilizer C:/Dev/MyFlightControler/iomodule
```

Rules:

1. Every change of the binary gets a new `VERSION` (and a new `BL_VERSION`
   when the protocol changes) and a line in `SPEC.md` § 7. `--release`
   refuses to overwrite a released version with a different binary.
2. A release is tagged `vX.Y.Z` on GitHub with the binary and `SHA256SUMS.txt`.
3. After a release, deploy it to the projects and rebuild their `-stlink`
   images. The projects never build the bootloader themselves.
4. FCBL cannot update itself; a new bootloader goes in with an ST-Link.

## License

Code: [PolyForm Noncommercial 1.0.0](LICENSE.md). Documentation:
[CC BY-NC-SA 4.0](LICENSE-docs.txt). See [NOTICE.md](NOTICE.md).
