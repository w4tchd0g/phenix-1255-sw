# Firmware

Zephyr application for the FRDM-MCXN947, target
`frdm_mcxn947/mcxn947/cpu0`. Building and flashing:
[building.md](../../_doc/building.md#firmware). System overview:
[architecture.md](../../_doc/architecture.md).

## Structure

```
firmware/
├── _doc/           this document
├── boards/         devicetree overlay: pins, SAI1, LPSPI1, LPI2C3; phenix_flash.dtsi: flash partitions
├── dts/bindings/   binding for the SX1255 node (semtech,sx1255)
├── sysbuild.conf   MCUboot as bootloader (swap using offset, hash only)
├── sysbuild/       MCUboot devicetree overlay (same flash partitions)
├── prj.conf        Kconfig: network, USB, settings, shell, firmware update, thread priorities
├── CMakeLists.txt  sources, SRAMX relocation, MCUX SAI/eDMA drivers
├── VERSION         firmware version
└── src/
    ├── main.c      start-up sequence, selection of the host link
    └── <module>/   one folder per module, each with its own _doc
```

| Module | Files | Purpose | Documentation |
|---|---|---|---|
| `board/` | `board_io.c`, `hw_id.c`, `watchdog.c` | Hardware variant (HW_ID jumpers), status LEDs, PA enable, factory reset button, hardware watchdog | [board.md](../src/board/_doc/board.md) |
| `config/` | `config_store.c` | Persistent network, host link and display settings (NVS) | [config.md](../src/config/_doc/config.md) |
| `radio/` | `sx1255.c`, `sx1255_regs.h`, `gain_ctrl.c` | SX1255 over SPI: frequencies, gains, sample rate, modes; gain source host or manual | [radio.md](../src/radio/_doc/radio.md) |
| `stream/` | `stream.c`, `sample_io.c` | SAI1 and eDMA, sample counter, RX pump, TX ingest | [stream.md](../src/stream/_doc/stream.md) |
| `control/` | `control.c` | Host session and control commands, independent of the transport | [control.md](../src/control/_doc/control.md) |
| `ethernet/` | `transport_eth.c`, `net_config.c`, `web_ui.c` | TCP/UDP transport, addressing, mDNS, web interface | [ethernet.md](../src/ethernet/_doc/ethernet.md) |
| `usb/` | `transport_usb.c` | HS USB vendor function with bulk endpoints | [usb.md](../src/usb/_doc/usb.md) |
| `display/` | `display_ui.c`, `display_fb.c`, `splash_logo.c` | Front panel: OLED start screen, status pages, menu, buttons | [display.md](../src/display/_doc/display.md) |
| `shell/` | `shell_commands.c` | Console commands for diagnostics | [shell.md](../src/shell/_doc/shell.md) |
| `update/` | `fw_update.c` | Firmware update into MCUboot slot 1, confirmation on the front panel, confirmation of a test image | [update.md](../src/update/_doc/update.md) |

Headers are included with their module folder (`#include "stream/stream.h"`);
`firmware/src` and `common/include` are the include directories. The wire
protocol shared with the host is in
[`common/include/phenix1255/protocol.h`](../../common/include/phenix1255/protocol.h).

## Start-up

0. MCUboot starts from offset 0, installs a confirmed update or reverts an
   unconfirmed test image if one is pending, checks the SHA-256 hash of
   slot 0 and jumps to the application
   ([update.md](../src/update/_doc/update.md)). PA_EN is not driven during
   this time (high impedance, PA off by the gate pull-up).
1. `EARLY` init level: PA_EN is driven inactive before clock setup and before
   any driver ([board.md](../src/board/_doc/board.md#pa-enable)).
2. `main()`: hardware variant from the HW_ID jumpers. On unsupported
   hardware the start-up stops here; only the console runs, the front panel
   shows an error screen and the red LED of the FRDM-MCXN947 blinks
   ([board.md](../src/board/_doc/board.md#hardware-variant)).
3. Board I/O, watchdog (LED2 blinks slowly after a watchdog reset),
   firmware image state (releases the flash caches that MCUboot left
   cleared), factory reset check (SW2), settings, SX1255 (433.92 MHz,
   600 kHz, manual gains if selected), stream, control and RX pump.
4. Ethernet is always configured and the web interface and the front panel
   are started, independent of the host link.
5. Depending on the stored host link (default HS USB,
   [config.md](../src/config/_doc/config.md#host-link)), the Ethernet or the
   USB transport is started.
   The green LED then blinks slowly (ready, no host).

An initialization error in steps 3 to 5 lights LED2 (red); the firmware
keeps running so that the console and the web interface stay available.

## Threads and interrupts

| Context | Priority | Work |
|---|---|---|
| eDMA RX/TX interrupts | DT priority | Count ring halves, refill the TX ring from the TX buffer (block index from the RX counter) |
| SAI interrupt | 2 | FIFO errors (stream fault, PA off), frame sync error counters |
| LPI2C3, GPIO port 0/1/2/4 interrupts | 3 | Display bus and button edges |
| USB device stack thread | cooperative 8 | USB events, TX packet ingest on USB |
| ENET-QOS RX work queue | cooperative 1 | Ethernet frame reception (descriptor handling) |
| UDP sample thread | preemptive 3 | TX packet ingest on Ethernet |
| RX pump | preemptive 4 | Packs RX samples every 0.5 ms and sends them |
| Network RX thread (`rx_q[0]`) | preemptive 5 | IP/UDP/TCP processing of received frames |
| Control threads (TCP, USB) | preemptive 6 | Control commands of the session |
| Web interface | preemptive 8 | HTTP server |
| Front panel | preemptive 9 | Display refresh every 250 ms, menu |
| Watchdog feeder | preemptive 10 | Feeds the watchdog while the system is responsive |
| System work queue | | Link timeout, stream faults, DHCP fallback, USB link loss, button debounce |

The RX ring holds 5.6 ms at 600 kS/s, so nothing above the RX pump may run
that long. The network RX thread is therefore preemptive and below the
pump (`CONFIG_NET_TC_THREAD_PREEMPTIVE`): as the default cooperative thread
it processed a burst of incoming TX packets (a host catching up after a
stall) in one go and starved the pump for 5 to 7 ms, which lost about 3000
RX samples at every stream start and a few times per minute in full duplex
over Ethernet.

## PA safety

PA_EN is driven off as early as possible during boot and is switched on only
by `STREAM_TX`. It is switched off immediately on `STREAM_TX` off, stream
stop, SAI FIFO errors, session end (TCP close, USB reset, deconfiguration,
suspend or VBUS loss, link timeout of 1 s) and before the web interface or
the front panel menu save settings or reboot and before an accepted firmware
update reboots (`control_shutdown()`, `control_reboot()`). A firmware update
runs only while no stream runs. Switching TX on and stopping the stream share a lock,
so a stream fault during `STREAM_TX` cannot leave the PA on. The watchdog resets
the MCU if the system hangs; the reset ends any transmission and the early
boot code drives PA_EN off again. While the MCU is in reset, PA_EN is high
impedance and the pull-up on the PA gate of phenix-1255-hw keeps the PA off
(see [board.md](../src/board/_doc/board.md#pa-enable)); the same holds while
MCUboot runs, which does not configure the pin.

Every new error or link-loss path must switch the PA off immediately.

## Memory

### RAM

The second core is not used, so SRAM A..H (416 KB at 0x20000000) belongs to
the application core. It holds all buffers that DMA engines access (SAI
rings and TX buffer, Ethernet and USB buffers) and the network stack.
Buffers and thread stacks that only the CPU accesses (sample packet
assembly, web interface, console diagnostics, Ethernet transport, front
panel display) are placed in SRAMX (96 KB at 0x04000000) with Zephyr code
relocation, see `firmware/CMakeLists.txt`. Files listed there must not
contain DMA buffers.

The relocation script finds the object file by its file name and the name of
its parent folder and can pick a Zephyr object with the same names instead.
File names in the relocation list must therefore not exist in Zephyr; check
the memory report after every change (RAM about 94 %, SRAMX about 47 %).

### Flash

The internal flash (2 MB, 8 KB sectors) is split into
(`boards/phenix_flash.dtsi`, shared by the application and MCUboot):

| Partition | Offset | Size | Content |
|---|---|---|---|
| mcuboot | 0x000000 | 64 KB | Bootloader (about 47 KB) |
| image-0 (slot 0) | 0x010000 | 960 KB | Running application (about 370 KB) |
| image-1 (slot 1) | 0x100000 | 960 KB | Received update, or the previous image after an update |
| settings (NVS) | 0x1F0000 | 64 KB | Settings |

Firmware without MCUboot used the same settings offset, so a board keeps
its settings when MCUboot is installed with the debugger. The settings and the flash cache
handling are described in [config.md](../src/config/_doc/config.md), the
image slots in [update.md](../src/update/_doc/update.md).
