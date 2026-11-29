# Firmware update tool

[`tools/phx_update.py`](../phx_update.py) installs a firmware image over the
control channel ([protocol.md](../../common/_doc/protocol.md#firmware-update))
without a debugger. The device must already run firmware with MCUboot
([building.md](../../_doc/building.md#flash)).

```sh
tools/phx_update.py build/firmware/firmware/zephyr/zephyr.signed.bin                # HS USB
tools/phx_update.py --host phenix-1255.local build/firmware/firmware/zephyr/zephyr.signed.bin
tools/phx_update.py --status                                                         # state only
```

| Option | Meaning |
|---|---|
| `image` | `zephyr.signed.bin` of a firmware build |
| `--host` | Ethernet: IP address or `phenix-1255.local`; without it HS USB is used |
| `--port` | Ethernet control port (default 1255) |
| `--serial` | HS USB: serial number when several devices are connected |
| `--status` | Show the running firmware, whether it is confirmed, and the update state |

The device must use the matching host link
([config.md](../../firmware/src/config/_doc/config.md#host-link)), no other
host may have a session, and no stream may run.

Sequence:

1. Checks the MCUboot header of the file and prints its version.
2. Opens a session (`HELLO`), transfers the file in 252-byte chunks and
   waits for the check of the image on the device.
3. Asks to confirm the update on the front panel (Right for *Yes*, then OK)
   and waits up to 130 s. The tool cannot answer the question itself.
4. Waits for the reboot and the installation by MCUboot, connects again and
   prints the running version. This connection confirms the new firmware,
   so that the next reset does not revert it
   ([update.md](../../firmware/src/update/_doc/update.md#sequence)).

The tool exits with an error message if the device rejects the update, it
is not confirmed in time, or a step fails. Ctrl-C during the transfer
aborts it on the device. `--status` also opens a session and therefore
confirms a running test image.

## Requirements

Ethernet needs Python 3 and the standard library only. HS USB needs pyusb
with libusb:

```sh
sudo apt install python3-usb               # Debian/Ubuntu
brew install libusb && pip install pyusb   # macOS
```

On Linux the udev rule of the SoapySDR module grants access to the device
([soapy.md](../../soapy/_doc/soapy.md#linux)).
