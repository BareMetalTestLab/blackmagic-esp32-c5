# Architecture: who talks to whom over which channels

The board is a wireless Black Magic Probe: one ESP32-C5 drives one debug
target through four doors — gdb (RSP over Wi-Fi or USB), the web flasher,
raw byte tunnels (RTT, serial), and — optionally — the bmcloud server,
which extends the same target to users and CI on the internet.

All diagrams are Mermaid; they render on GitHub and in VS Code (the
Markdown Preview Mermaid plugin). The cloud's own specification — the
server, its API and the relay details — lives in the bmcloud repo
(`bmcloud/ARCHITECTURE.md`). Day-to-day usage (gdb, the web UI, the HTTP
API) is in the README.

Color code for all diagrams: **blue 🔵 — WS/WSS**, **green 🟢 — HTTP(S)**,
**orange 🟠 — raw TCP byte tunnels**, gray — physical wires, USB and
local hops.

## 1. The big picture

```mermaid
flowchart LR
    gdb["gdb<br/>(arm-none-eabi-gdb)"]
    term["Terminal client<br/>(telnet, nc, socat)"]
    browser["Browser<br/>(web flasher UI)"]
    ci["User / CI<br/>(browser, curl)"]
    server["bmcloud server<br/>REST + web UI + stream relay"]

    subgraph probe["ESP32-C5 — the wireless debug adapter"]
        bmp["blackmagic core<br/>+ transports"]
    end

    ttl["USB-TTL adapter<br/>(external)"]
    target["Target — the DUT<br/>(Cortex-M over SWD/JTAG)"]
    dbghost["Debugging host<br/>(OpenOCD, Attach (builtin JTAG))"]

    gdb -- "RSP: TCP :2345" --> bmp
    gdb -- "RSP: USB-Serial-JTAG" --> bmp
    term -- "raw TCP :2346 RTT<br/>raw TCP :2347 serial" --> bmp
    browser -- "HTTP :80" --> bmp
    ci -- "HTTPS: pages, REST" --> server
    ci -- "WS: live stream data" --> server
    server -- "one outbound WSS:<br/>/device/ws + device token" --> bmp
    bmp -- "SWD/JTAG wires<br/>(GPIOs from NVS)" --> target
    bmp -- "LP UART" --> target
    bmp -- "UART1" --> ttl
    bmp -. "console: SEGGER RTT ch0<br/>(read over the board's own USB-JTAG)" .-> dbghost

    linkStyle 0,2 stroke:#ea580c,stroke-width:2px
    linkStyle 3,4 stroke:#16a34a,stroke-width:2px
    linkStyle 5,6 stroke:#2563eb,stroke-width:2.5px
```

Properties worth knowing before touching anything:

- **No auth on the LAN doors.** TCP 80/2345/2346/2347 and USB accept
  whoever connects — a lab device on a trusted network. The only
  credential in the firmware is the bmcloud device token.
- **One target, one owner at a time.** A gdb session, a web/cloud flash
  and the cloud RTT stream exclude each other: every `probe_target_*`
  operation runs under the mutex in `main/probe.c`, and a flasher first
  makes the gdb server let go (injected `$qRcmd,reset` + wait).
- **Logs are not on the UART.** stdio is wrapped onto SEGGER RTT channel
  0; only an attached debugger reads them. UART0 belongs to the serial
  bridge.

## 2. The byte bridges

Every bridge file is named `transport-peripheral.c` — each adds one
transport to one bus.

**gdb** — one byte pipe; the pump is its only reader.

```mermaid
flowchart LR
    t1["TCP :2345<br/>network-gdb.c"]
    t2["USB-Serial-JTAG<br/>usb_serial-gdb.c"]
    glue["gdb-glue<br/>rx stream"]
    pump["gdb pump<br/>probe_gdb_task → gdb_main"]
    tgt["Target"]

    t1 <--> glue
    t2 <--> glue
    glue <--> pump
    pump <-- "SWD/JTAG" --> tgt

    linkStyle 0 stroke:#ea580c,stroke-width:2px
```

Replies go to the TCP client when connected, else to USB.

**rtt** — a fan-out bus, live only while RTT is enabled.

```mermaid
flowchart LR
    r1["TCP :2346<br/>network-rtt.c"]
    r2["UART1<br/>uart1-rtt.c"]
    r3["cloud rtt0<br/>network-bmcloud-ws.c"]
    rbus["rtt_if<br/>subscribers ×4"]
    rttc["blackmagic rtt.c"]
    rtgt["Target RTT block"]

    r1 <--> rbus
    r2 <--> rbus
    r3 <--> rbus
    rbus <--> rttc
    rttc <-- "SWD" --> rtgt

    linkStyle 0 stroke:#ea580c,stroke-width:2px
    linkStyle 2 stroke:#2563eb,stroke-width:2.5px
```

Each subscriber receives bytes only while its `connected_callback()` is
true; downlink writes are serialized so one transport's bytes stay
contiguous. `rtt.c` polls the target block from inside the pump task —
the bus is live only while RTT is enabled (`monitor rtt enable` or the
cloud `rtt0` stream).

**serial** — one target line; UART0 mirrors it.

```mermaid
flowchart LR
    s1["TCP :2347<br/>network-lp_uart.c"]
    s2["UART0<br/>uart0-lp_uart.c"]
    s3["cloud uart0<br/>network-bmcloud-ws.c"]
    sbus["lp_uart<br/>subscribers ×4"]
    lpu["LP UART"]
    sgt["Target serial line"]

    s1 <--> sbus
    s2 <--> sbus
    s3 <--> sbus
    sbus <--> lpu
    lpu <--> sgt

    linkStyle 0 stroke:#ea580c,stroke-width:2px
    linkStyle 2 stroke:#2563eb,stroke-width:2.5px
```

UART0 is just a second subscriber on the same bus — that is the whole
mirror. The console is not on these buses: `_write_r` → SEGGER RTT ch0,
plus the cloud `self` stream when open.

## 3. The cloud link (bmcloud)

The server is the only meeting point: the browser and CI talk REST/WS to
it, the probe dials out with a single WSS connection (works behind any
NAT), and the server relays between them. The probe is just "a device"
there: an owner registers it, gets a token once, and the token is baked
into NVS via the Cloud Settings tab.

```mermaid
flowchart LR
    user["User / CI<br/>(browser, curl)"]
    server["bmcloud server<br/>REST + web UI + stream relay"]
    dut["Target — the DUT"]

    subgraph probe["The probe — one outbound WSS: /device/ws, Bearer device token"]
        loop["job loop<br/>(network-bmcloud.c)<br/>pop job → flash DUT or<br/>self-update → report"]
        per["peripheral streams<br/>(network-bmcloud-ws.c)<br/>self · rtt0 · uart0"]
    end

    user -- "🟢 HTTPS: pages, REST<br/>🔵 WS: live stream data" --> server
    server -- "🔵 Job push, then the firmware<br/>as a chunked transfer" --> loop
    loop -- "🔵 JobReport · TransferAck" --> server
    server -- "🔵 StreamOpen / StreamData / StreamClose" --> per
    per -- "🔵 StreamData uplink" --> server
    loop -- "SWD/JTAG: erase → write →<br/>verify sha256 → reset" --> dut
    per -- "rtt0: RTT over SWD<br/>uart0: target serial line<br/>self: the log mirror" --> dut

    linkStyle 1,2,3,4 stroke:#2563eb,stroke-width:2.5px
    linkStyle 0 stroke:#16a34a,stroke-width:2px
```

How it runs:

- **Connect.** Once Wi-Fi is up, the probe dials the server with the
  device token, sends `Capabilities` — firmware version plus the
  peripheral list `[self, rtt0, uart0]` — and reconnects on its own
  (10 s). Liveness rides WS ping/pong. Host/token changes from the web
  UI restart the socket within one job-loop iteration.
- **Flash jobs.** A `Job` push is immediately followed by its firmware as
  a chunked transfer on the same socket (8 KB chunks, cumulative acks
  pace the server's send window, sha256 + size verified against a flash
  read-back before the target is released). The probe claims the job
  with a `FLASHING` report — re-sent with progress, it also refreshes
  the server-side watchdog — and finishes it with `DONE` / `FAILED`.
  Delivery is at-least-once: the server replays pending jobs on
  reconnect, the probe dedupes by `job_id` and re-reports the old
  outcome.
- **Self-update.** A job flagged `self_update` never touches the DUT: its
  firmware streams into the stand's own spare OTA slot, sha256 verified
  on the way in, then `DONE` is reported and the stand reboots into the
  new image. A/B slots with rollback (`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE`):
  the new image confirms itself at the end of init in `main.c` — until a
  real self-check exists, booting through every subsystem is the health
  bar; a crash earlier reboots and rolls back to the previous slot. The
  same staging works without the cloud: the web UI's Stand Update tab
  streams an image to `POST /ota` under the same rules. The flash →
  reboot → replay loop is broken server-side: the device announces its
  running version in `Capabilities` on every connect, so a device that
  already runs the pushed release is not re-pushed.
- **Streams.** `rtt0` attaches the running target and rides the RTT bus —
  a long-lived session: flashing is blocked while it is open, and it is
  refused while a gdb session holds the target. `uart0` rides the target
  serial line. `self` mirrors the console, uplink-only.
- **Reconnect.** A dropped socket fails the in-flight transfer, drops
  every stream and releases the target; the server replays pending jobs
  and re-opens live streams on reconnect.
- The server side — REST endpoints, leases, the cursor buffer, the
  relay, deployment — is specified in the bmcloud repo
  (`ARCHITECTURE.md`, `static/api.html`); the wire format lives in
  `bmcloud-proto` (protobuf, nanopb on this side).

## 4. Repository map

```mermaid
flowchart TB
    main["main/ — the application<br/>probe.c · network-*.c · selfupdate.c · console.c · nvs-config.c"]
    plat["components/esp32-platform<br/>gdb-glue (rx stream + tx buffer) · platform.c · rtt_if"]
    bm["components/blackmagic (submodule)<br/>gdb_main · target drivers · rtt.c"]
    chan["components/bmcloud-channel<br/>protobuf encode/decode, zero-copy payload spans"]
    pb["components/bmcloud-pb<br/>nanopb bindings generated from bmcloud-proto"]
    seg["components/segger-rtt<br/>wrapper over third_party/rtt (submodule) — the probe's console"]
    fe["frontend/ — vanilla JS web UI<br/>build.js inlines + minifies into dist/network-http-page.h"]

    main --> plat --> bm
    main --> chan --> pb
    main --> seg
    main --> fe
```

Submodules (`components/blackmagic`, `components/mlib`,
`components/bmcloud-proto`, `third_party/nanopb`, `third_party/rtt`,
`third_party/openocd-esp32`) are never edited in place.
