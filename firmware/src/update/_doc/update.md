# Firmware update

`fw_update.c` updates the firmware without a debugger. A new image is
received over the control channel (HS USB or Ethernet, tool
[`phx_update.py`](../../../../tools/_doc/phx_update.md)) or the web
interface, written to MCUboot slot 1 and installed by MCUboot at the next
boot after it has been confirmed on the front panel.

## Image and slots

The build produces the application as MCUboot image
`build/firmware/firmware/zephyr/zephyr.signed.bin`
([building.md](../../../../_doc/building.md#build)): a 32-byte header with
magic `0x96f3b83d` and version (from `firmware/VERSION`), the application
and a SHA-256 hash. The image is not signed. Anyone who reaches the device
could upload an image, so the installation needs a confirmation on the
device itself instead.

| Slot | Offset | Size | Content |
|---|---|---|---|
| 0 | 0x010000 | 960 KB | Running image |
| 1 | 0x100000 | 960 KB | Received update; the previous image after an update |

MCUboot works in the mode *swap using offset*: the update is stored one
sector (8 KB) into slot 1, and MCUboot swaps the two images sector by
sector. The largest image is 944 KB (slot minus one sector for the offset
and one for the MCUboot trailer, `max_size` in the status); the application
needs about 370 KB.

## Sequence

1. **Transfer** (`fw_update_begin()`, `fw_update_write()`): size and CRC-32
   are announced first. The chunks follow in order and are written to
   slot 1 through Zephyr's `flash_img`; the slot is erased sector by sector
   as the data arrives. The first chunk must contain the image header,
   otherwise the transfer fails right away (for example when
   `zephyr.bin` is sent instead of `zephyr.signed.bin`).
2. **Check** (`fw_update_finish()`): CRC-32 of the received data, then of
   the image read back from the flash, then the image header (version).
3. **Confirmation**: the front panel shows the question; the state is
   `confirm`. Without an answer within 120 s the update is discarded
   (`rejected`, `ETIMEDOUT`).
4. **Installation** (`fw_update_accept()`): slot 1 is marked for a test boot
   (`boot_request_upgrade(BOOT_UPGRADE_TEST)`), the state is `installing`,
   and about 1.5 s later the device reboots with `control_reboot()`. MCUboot
   checks the hash of the new image and swaps the slots.
5. **Test image**: the new firmware starts as a test image. It is confirmed
   (`boot_write_img_confirmed()`) as soon as it has shown that it can
   receive the next update: at the first `HELLO` of a host, at the first
   request to the web interface or with `phenix fw confirm`. A reset before
   that, by power loss or by the watchdog when the new firmware hangs, makes
   MCUboot swap the slots back and start the previous firmware.

A failed or rejected update leaves the running firmware and its state
unchanged; slot 1 is overwritten by the next transfer.

Measured on the FRDM-MCXN947 with an image of 375 KB: transfer and check
about 4 s over HS USB and 3.5 s over the web interface; reboot, swap, start
of the new firmware and reconnection of `phx_update.py` together less than
15 s.

## Sources

| Source | Interface |
|---|---|
| Host | Control commands `FW_BEGIN`, `FW_DATA`, `FW_END`, `FW_STATUS`, `FW_ABORT` ([protocol.md](../../../../common/_doc/protocol.md#firmware-update)), on both host links |
| Web | `POST /update?crc=<hex>` with the file as body, page `/update` ([ethernet.md](../../ethernet/_doc/ethernet.md#firmware-update)) |

Only one transfer runs at a time (`EBUSY` for the other source), and only
the source that started it may write to or abort it. The end of the host
session or of the web connection aborts its transfer; a confirmation that
is already shown stays.

## Confirmation on the device

The front panel switches to the update screen when a transfer starts
([display.md](../../display/_doc/display.md#firmware-update)). The question
shows the new and the running version and starts on **No**: Left selects
No, Right selects Yes, OK answers, Back declines.

The yellow LED (LED1) blinks fast while the question waits for an answer,
so that an update started from the web interface is noticed at the device
also when the display is dimmed or missing. It lights steadily while the
image is received and while the device reboots to install it, and returns to
its network state when the update ends
([board.md](../../board/_doc/board.md#status-leds)).

On boards without a display the console answers the question with
`phenix fw accept` or `phenix fw reject`
([shell.md](../../shell/_doc/shell.md#phenix)). The console needs physical
access to the board, like the front panel.

## Constraints

- **No stream**: flash program and erase lock interrupts, which a running
  stream does not tolerate
  ([config.md](../../config/_doc/config.md#flash-writes-and-streaming)).
  `fw_update_begin()` returns `EBUSY` while a stream runs, and every flash
  write holds the stream stopped (`stream_idle_lock()`). A stream started
  during the transfer makes the next write fail. If a stream runs when the
  update is accepted, the session ends and the stream stops first. The PA is
  therefore off during every flash write.
- **Flash caches**: every flash write is followed by
  `config_store_release_flash_caches()`, and `fw_update_init()` calls it at
  start-up because MCUboot leaves the caches cleared after it has written
  the flash ([config.md](../../config/_doc/config.md#flash-caches)).
- **Watchdog**: flash programming keeps the CPU busy. The writer sleeps for
  1 ms after every 8 KB and the CRC check after every 64 KB, so that the
  watchdog feeder runs also when the data arrives faster than it can be
  written (web upload over TCP).
- **CRC**: the software CRC-32 is used (`CONFIG_CRC_HW_HANDLER=n`); the
  hardware CRC handler returned a different value than `zlib.crc32` for a
  CRC computed over several chunks.
- **Memory**: the image writer and its 512-byte block buffer are in SRAMX
  (only the CPU accesses them); SRAM A..H is not used.

## Recovery

A board that does not start any more (MCUboot erased, or both images
unusable) is flashed with the debug probe
([building.md](../../../../_doc/building.md#flash)). `west flash` writes
MCUboot and the application; the settings partition is kept.

## Console

`phenix fw` shows the running firmware, its MCUboot image version, whether
it is confirmed, and the state of an update; see
[shell.md](../../shell/_doc/shell.md#phenix).
