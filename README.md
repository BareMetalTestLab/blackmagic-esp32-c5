# blackmagic-esp32-c5

Black Magic Probe firmware for ESP32-C5 (and other ESP32-Cx chips). Turns the board into a wireless debug adapter: GDB connects over Wi-Fi, no OpenOCD required.

In essence this is a **hardware test stand**: paired with the [bmcloud](https://github.com/BareMetalTestLab/bmcloud) server it lets users and CI flash a device under test and read its UART/RTT logs over the internet — the stand dials the cloud itself, no inbound ports needed. Built with `-DENABLE_BMCLOUD=0`, it is just a regular standalone programmer/debugger over Wi-Fi or USB, with the cloud link, its settings tab and its code removed entirely.

How it works inside — transports, the cloud link, the repository map — is in [ARCHITECTURE.md](ARCHITECTURE.md).

## Flash the prebuilt binary

Get the full (merged) binary from [Releases](https://github.com/BareMetalTestLab/blackmagic-esp32-c5/releases) and flash it:

```bash
$ pip install --upgrade esptool
$ esptool.py --chip esp32c5 --port /dev/cu.usbmodemXXXX --baud 921600 write_flash 0x0 blackmagic-v1.0.0-esp32c5-merged.bin
```

## Building

```bash
idf.py build
idf.py flash monitor
```

`sdkconfig.defaults` is applied automatically on the first build (`sdkconfig` itself is generated and gitignored); delete it to re-apply edited defaults. The frontend build (`npm install` + bundle) is handled by CMake — no manual steps.

The partition layout is a custom A/B pair of app slots (`partitions-8mb.csv`, two 4032 KB slots) — the base for the cloud self-update; the firmware is expected to outgrow the two ~2 MB slots a 4 MB module can hold, so an 8 MB module is required. A board still carrying the old single-app layout needs a one-time `idf.py erase-flash` before the first flash with the new table.

### Building for a different chip

```bash
idf.py set-target esp32c6   # regenerates sdkconfig
idf.py build
```

## Connecting

On boot the device joins the configured Wi-Fi network and is reachable as `blackmagic.local` (mDNS / NetBIOS). If every known network fails, it falls back to a soft-AP: SSID `blackmagic`, password `blackmagic`.

| Port | Purpose |
| --- | --- |
| `80` | Web UI — flash/erase/read the target, Wi-Fi credentials, GPIO pin assignment |
| `2345` | GDB remote serial protocol |
| `2346` | Segger RTT console (optional, see [RTT](#rtt)) |
| `2347` | Target serial (optional, see [Serial](#serial)) |

All settings (Wi-Fi credentials, hostname, GPIO pins) are stored in NVS, persist across reboots and can be changed at runtime through the web UI.

### Web UI

![Flash firmware web UI](docs/main.png)
*Flash Firmware tab — flash, erase, or read the target's flash without debugging. Advanced Settings let you set the flash base address, length or end address, and choose the SWD/JTAG interface.*

![Pin configuration web UI](docs/pin_config.png)
*Pin Configuration — set GPIO numbers for SWDIO, SWCLK, TDI, TDO and TRST.*

![Network configuration web UI](docs/network_config.png)
*Network Configuration — Wi-Fi SSID, password and device hostname.*

### GDB

Over Wi-Fi:

```bash
$ arm-none-eabi-gdb firmware.elf
(gdb) target extended-remote blackmagic.local:2345
(gdb) monitor swdp_scan
(gdb) attach 1
```

Or over the built-in USB port — no Wi-Fi needed, the USB peripheral is dedicated to GDB.

Linux:

```bash
(gdb) target extended-remote /dev/ttyACM0
```

macOS (list your device with `ls /dev/cu.usbmodem*`):

```bash
(gdb) target extended-remote /dev/cu.usbmodemXXXX
```

All `monitor` commands (`swdp_scan`, `rtt enable`, …) work the same over both transports.

For debugging with VS Code, see [bm-vscode-configs](https://github.com/BareMetalTestLab/bm-vscode-configs) — a ready-to-use project template with a pre-configured `launch.json` for the [Cortex-Debug](https://marketplace.visualstudio.com/items?itemName=marus25.cortex-debug) extension.

### RTT

Enable RTT from the GDB session while the target is attached, then connect in a separate terminal:

```bash
(gdb) monitor rtt enable
(gdb) monitor rtt status   # confirm control block found
```

```bash
$ telnet blackmagic.local 2346
# or
$ nc blackmagic.local 2346
```

The same RTT bytes are also bridged over UART1 (see the pinout below) via an external USB-TTL adapter, and — with bmcloud — as the `rtt0` stream.

### Serial

Connect to the target serial console in a separate terminal:

```bash
$ telnet blackmagic.local 2347
# or
$ nc blackmagic.local 2347
```

The same line is always mirrored on UART0 (see the pinout below).

## Default pin mapping

SWD/JTAG pins are overridable at runtime through the web UI (stored in NVS); everything else is fixed by the firmware.

### SWD / JTAG (configurable)

| Signal | GPIO |
| --- | --- |
| SWDIO / TMS | 26 |
| SWCLK / TCK | 25 |
| TDI | 23 |
| TDO / TRACESWO | 24 |
| TRST | 27 |

SWD and JTAG share SWDIO/TMS and SWCLK/TCK lines (standard Black Magic Probe convention).

### Fixed peripherals

| Peripheral | GPIO | Baud | Purpose |
| --- | --- | --- | --- |
| LP UART | TX=5 RX=4 | 115200 | target serial line (TCP `2347`, cloud `uart0`) |
| UART0 | TX=11 RX=12 | 115200 | mirror of the LP UART — a second pin pair for the same line |
| UART1 | TX=10 RX=9 | 115200 | RTT bridge for an external USB-TTL adapter (TCP `2346`) |
| USB-Serial-JTAG | native USB port | — | GDB only (no Wi-Fi needed) |
| MD LED | 7 | — | high = all known Wi-Fi networks failed, soft-AP is up |
| IDLE LED | 8 | — | low while the gdb pump is processing |
