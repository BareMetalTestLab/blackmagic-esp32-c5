# AGENTS.md

Black Magic Probe firmware for ESP32-C5 (and other ESP32-Cx). The board is a
wireless debug adapter: gdb-over-Wi-Fi (RSP on port 2345), web flasher (port 80),
RTT/serial tunnels (2346/2347), and an optional bmcloud websocket link for
remote jobs, flashing and RTT/log streaming.

The big picture — who talks to whom over which channels — the byte
bridges and the cloud link overview live in
[ARCHITECTURE.md](ARCHITECTURE.md). Read it before any task that touches
transports, target ownership or the bmcloud channel.

## Layout

- `main/` — application: `probe.c` (target ownership + gdb pump task),
  `network*.c` (Wi-Fi, httpd, gdb socket, RTT/serial tunnels, bmcloud),
  `frontend/` (vanilla JS web UI, bundled by `frontend/build.js`).
- `components/esp32-platform/` — platform glue for blackmagic (gdb-glue,
  platform, rtt_if, nvs-config).
- `components/blackmagic/` — **submodule** (codeberg upstream). Never edit in
  place; same for `components/mlib`, `components/bmcloud-proto`,
  `third_party/nanopb`, `third_party/rtt`, `third_party/openocd-esp32`.
- `components/bmcloud-channel/`, `bmcloud-pb/` — cloud transport and generated
  nanopb bindings.
- `test/` — hardware tests over bmcloud: `selfupdate.sh` (self-flash the
  freshly built firmware into the stand, wait for the reboot, read the log
  stream; the `bmc.sh` verb library is fetched from the cloud itself,
  `test/bmc.sh` is git-ignored).

## Wiring

A transport per peripheral, several may run at once:

| Peripheral | Wired as | TCP |
| --- | --- | --- |
| gdb | USB-Serial-JTAG | 2345 |
| rtt | UART1 TX=10 RX=9, external USB-TTL | 2346 |
| lp_uart | target line TX=5 RX=4; always mirrored to/from UART0 | 2347 |

Firmware logs go to SEGGER RTT channel 0, not the UART: the `_write_r` wrap in
`main/console.c` feeds `components/segger-rtt/` (wrapper over the
`third_party/rtt` submodule) and drops the output when no probe is attached.
Logs are visible only through an attached debugger (the "Attach (builtin
JTAG)" cortex-debug/OpenOCD launch.json config reads RTT over the board's own
USB-JTAG; `idf.py monitor` shows nothing). That OpenOCD is the fork in
`third_party/openocd-esp32` — upstream registers the rtt commands for ARM
targets only; one-time build steps in the launch.json comment.

Fixed GPIOs: MD=7 (high = network failed), IDLE=8 (low while the gdb pump
works). SWD/JTAG pins live in NVS and are set at runtime from the web UI.
Feature flags in root `CMakeLists.txt`: `ENABLE_USB_GDB` (on), `ENABLE_RTT`
(on). UART0 belongs to the bridge — stdio output goes to the wrap above,
never to the pin.

## Build

ESP-IDF v6. Build through the VS Code ESP-IDF extension or `idf.py` with the
IDF environment exported first — a raw shell without `export.sh` fails with
"Toolchain directory does not exist".

`ENABLE_BMCLOUD` (root `CMakeLists.txt`, plain CMake variable) removes bmcloud
from the firmware entirely: source list and component requirements in
`main/CMakeLists.txt`, the cloud console tap inside the `_write_r` wrap, the
frontend cloud tab (`BMCLOUD:BEGIN/END` markers stripped by `frontend/build.js`),
and nanopb/proto generation (excluded via the component-requirements closure).
The `-Wl,--wrap=_write_r` flag itself stays on in cloud-free builds — the RTT
console depends on it.

ESP-IDF v6 gotcha: component requirements are discovered in an early-expansion
pass where `CONFIG_*` and plain variables are **not** visible — only build
properties set via `idf_build_set_property()`. That is why `ENABLE_BMCLOUD`
travels as a build property, not Kconfig.

## Architecture notes

- The gdb pump task (`probe_gdb_task` in `main/probe.c`) owns the blackmagic
  main loop; external input reaches it as bytes injected into the rx stream
  buffer by `gdb_glue_receive()` (`components/esp32-platform/gdb-glue.c`).
- The gdb server, web flasher and cloud jobs share one target: every
  `probe_target_*` operation runs under the mutex in `main/probe.c`. The cloud
  RTT stream is a long-lived session (`s_stream`); flashing begin fails fast
  with `ProbeErrBusy` while it is open.
- rtt.c reports failures through `gdb_out()` only — invisible without a gdb
  console attached.
- If a change alters behavior described in [ARCHITECTURE.md](ARCHITECTURE.md),
  update the document in the same change. Docs are the contract, not decoration.

### Comments

- Comments and identifiers in **English**; `.clang-format` (LLVM style) is
  authoritative.
- Comments are **laconic**: one short line where one is needed, none where the
  code speaks for itself. Explain *why* (intent, protocol refs, non-obvious
  constraints), never narrate *what* the next statement does. No multi-paragraph
  essays — if a comment needs several lines, the function probably needs a
  simpler shape or a doc block in the header.
- A comment exists only to protect code: without it a future reader could
  delete a "redundant" guard or misuse a units-sensitive API. If the code
  is self-evident — no comment, however interesting the history.
- Never narrate your own change in comments ("guard against X", "used to
  be Y"): the commit message owns that. If a guard needs a story to look
  sane, reshape the code instead.
