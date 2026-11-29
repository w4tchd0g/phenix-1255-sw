#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Phenix-1255 contributors
"""Phenix-1255 firmware update over HS USB or Ethernet.

Examples:
  phx_update.py build/firmware/firmware/zephyr/zephyr.signed.bin
  phx_update.py --host phenix-1255.local build/firmware/firmware/zephyr/zephyr.signed.bin
  phx_update.py --status
  phx_update.py --host 192.168.2.10 --status

Without --host the device is reached over HS USB, which needs pyusb and
libusb (Debian/Ubuntu: apt install python3-usb, macOS: brew install libusb
and pip install pyusb). Ethernet needs only the Python standard library.

The image is installed only after it has been confirmed on the front panel
of the device (Right for Yes, then OK) or with 'phenix fw accept' on the
console. No stream may run during the update; the host session ends when
the device reboots.
"""

import argparse
import socket
import struct
import sys
import time
import zlib

PROTO_VERSION = 1
CTRL_MAGIC = 0x4350
OP_RESPONSE = 0x80
CTRL_MAX_PAYLOAD = 256

OP_HELLO = 0x01
OP_EVENT = 0x7F
OP_FW_BEGIN = 0x40
OP_FW_DATA = 0x41
OP_FW_END = 0x42
OP_FW_STATUS = 0x43
OP_FW_ABORT = 0x44

USB_VID = 0x1209
USB_PID = 0x000A
USB_EP_CTRL_OUT = 0x01
USB_EP_CTRL_IN = 0x81
USB_INTERFACE = 0

CTRL_HDR = struct.Struct("<HBBHH")
INFO = struct.Struct("<HBB32s32sIIIHHI8I")
FW_STATUS = struct.Struct("<BBHiIII32s")
FW_DATA_HDR = struct.Struct("<I")
FW_MAX_CHUNK = CTRL_MAX_PAYLOAD - FW_DATA_HDR.size

IMAGE_MAGIC = 0x96F3B83D
IMAGE_HDR = struct.Struct("<IIHHIIBBHI")

FW_STATES = ["idle", "receiving", "confirm", "installing", "rejected", "failed"]
FW_IDLE, FW_RECEIVING, FW_CONFIRM, FW_INSTALLING, FW_REJECTED, FW_FAILED = range(6)

# Status codes of the device (negative errno values of the firmware)
ERRORS = {
    -1: "not permitted", -5: "I/O error", -11: "try again", -16: "busy (stream running or "
    "update in progress)", -19: "no device", -22: "invalid argument or image", -27: "image too "
    "large", -34: "out of range", -77: "checksum mismatch", -113: "aborted", -116: "timed out",
    -134: "not supported", -140: "rejected on the device",
}

# Time for the confirmation on the device plus margin
CONFIRM_WAIT_S = 130
# Reboot, MCUboot swap and start of the new firmware
RESTART_WAIT_S = 180


class PhxError(Exception):
    pass


def error_text(status):
    return f"{ERRORS.get(status, 'error')} ({status})"


class TcpLink:
    def __init__(self, host, port):
        self.sock = socket.create_connection((socket.gethostbyname(host), port), timeout=3)
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)

    def send(self, msg):
        self.sock.sendall(msg)

    def _recv_exact(self, n, timeout):
        self.sock.settimeout(timeout)
        buf = b""
        while len(buf) < n:
            chunk = self.sock.recv(n - len(buf))
            if not chunk:
                raise ConnectionError("connection closed by the device")
            buf += chunk
        return buf

    def recv(self, timeout):
        hdr = self._recv_exact(CTRL_HDR.size, timeout)
        length = CTRL_HDR.unpack(hdr)[4]
        return hdr + (self._recv_exact(length, timeout) if length else b"")

    def close(self):
        self.sock.close()


class UsbLink:
    def __init__(self, serial=None):
        try:
            import usb.core
            import usb.util
        except ImportError:
            sys.exit("HS USB needs pyusb (apt install python3-usb, or pip install pyusb with "
                     "libusb from brew install libusb); use --host for Ethernet")
        self.usb = usb
        devs = list(usb.core.find(find_all=True, idVendor=USB_VID, idProduct=USB_PID))
        if serial:
            devs = [d for d in devs if self._serial(d) == serial]
        if not devs:
            raise ConnectionError("no Phenix-1255 found on USB")
        if len(devs) > 1:
            raise ConnectionError("several Phenix-1255 found, select one with --serial")
        self.dev = devs[0]
        try:
            if self.dev.get_active_configuration().bConfigurationValue != 1:
                self.dev.set_configuration(1)
        except usb.core.USBError:
            self.dev.set_configuration(1)
        usb.util.claim_interface(self.dev, USB_INTERFACE)
        self.mps = 512 if self.dev.speed == 3 else 64

    @staticmethod
    def _serial(dev):
        try:
            return dev.serial_number
        except (ValueError, NotImplementedError, OSError):
            return None

    def send(self, msg):
        try:
            self.dev.write(USB_EP_CTRL_OUT, msg, timeout=1000)
            if len(msg) % self.mps == 0:
                # Terminates a transfer of whole packets
                self.dev.write(USB_EP_CTRL_OUT, b"", timeout=1000)
        except self.usb.core.USBError as e:
            raise ConnectionError(f"USB send failed: {e}") from e

    def recv(self, timeout):
        try:
            return bytes(self.dev.read(USB_EP_CTRL_IN, 512, timeout=int(timeout * 1000)))
        except self.usb.core.USBTimeoutError as e:
            raise TimeoutError("no response") from e
        except self.usb.core.USBError as e:
            raise ConnectionError(f"USB receive failed: {e}") from e

    def close(self):
        try:
            self.usb.util.release_interface(self.dev, USB_INTERFACE)
            self.usb.util.dispose_resources(self.dev)
        except self.usb.core.USBError:
            pass


class Device:
    def __init__(self, link):
        self.link = link
        self.seq = 0

    def call(self, op, payload=b"", timeout=3.0):
        self.seq = (self.seq + 1) & 0xFFFF or 1
        self.link.send(CTRL_HDR.pack(CTRL_MAGIC, PROTO_VERSION, op, self.seq, len(payload))
                       + payload)
        deadline = time.monotonic() + timeout
        while True:
            left = deadline - time.monotonic()
            if left <= 0:
                raise TimeoutError(f"no response to command 0x{op:02x}")
            msg = self.link.recv(left)
            if len(msg) < CTRL_HDR.size + 4:
                continue
            magic, _, rop, rseq, _ = CTRL_HDR.unpack(msg[:CTRL_HDR.size])
            # Events and responses left over from an earlier session are skipped
            if magic != CTRL_MAGIC or rop != (op | OP_RESPONSE) or rseq != self.seq:
                continue
            status = struct.unpack("<i", msg[CTRL_HDR.size:CTRL_HDR.size + 4])[0]
            return status, msg[CTRL_HDR.size + 4:]

    def hello(self):
        status, data = self.call(OP_HELLO, struct.pack("<HH", PROTO_VERSION, 0))
        if status != 0:
            raise PhxError(f"HELLO failed: {error_text(status)}")
        f = INFO.unpack(data[:INFO.size])
        return {"fw_version": f[3].split(b"\0")[0].decode(),
                "serial": f[4].split(b"\0")[0].decode()}

    def fw_status(self):
        status, data = self.call(OP_FW_STATUS)
        if status == -134:
            raise PhxError("the device firmware has no update support; flash it once with "
                           "the debugger (see _doc/building.md)")
        if status != 0:
            raise PhxError(f"FW_STATUS failed: {error_text(status)}")
        f = FW_STATUS.unpack(data[:FW_STATUS.size])
        return {"state": f[0], "confirmed": bool(f[1]), "result": f[3], "size": f[4],
                "received": f[5], "max_size": f[6],
                "version": f[7].split(b"\0")[0].decode()}


def connect(args):
    if args.host:
        return Device(TcpLink(args.host, args.port))
    return Device(UsbLink(args.serial))


def read_image(path):
    with open(path, "rb") as f:
        data = f.read()
    if len(data) < IMAGE_HDR.size:
        sys.exit(f"{path}: too short for an MCUboot image")
    magic, _, hdr_size, _, img_size, _, major, minor, rev, build = IMAGE_HDR.unpack(
        data[:IMAGE_HDR.size])
    if magic != IMAGE_MAGIC:
        sys.exit(f"{path}: not an MCUboot image; use zephyr.signed.bin from the build")
    if hdr_size + img_size >= len(data):
        sys.exit(f"{path}: image header does not match the file size")
    return data, f"{major}.{minor}.{rev}+{build}"


def print_status(dev, info):
    st = dev.fw_status()
    print(f"running:  {info['fw_version']} "
          f"({'confirmed' if st['confirmed'] else 'test image, reverts at reset'})")
    print(f"serial:   {info['serial']}")
    print(f"update:   {FW_STATES[st['state']] if st['state'] < len(FW_STATES) else st['state']}")
    if st["state"] != FW_IDLE:
        print(f"image:    {st['version'] or '-'}, {st['received']} of {st['size']} bytes")
    if st["result"]:
        print(f"result:   {error_text(st['result'])}")
    print(f"max size: {st['max_size']} bytes")


def transfer(dev, data):
    status, _ = dev.call(OP_FW_BEGIN, struct.pack("<II", len(data), zlib.crc32(data)))
    if status != 0:
        raise PhxError(f"FW_BEGIN failed: {error_text(status)}")

    last = -1
    for offset in range(0, len(data), FW_MAX_CHUNK):
        chunk = data[offset:offset + FW_MAX_CHUNK]
        status, _ = dev.call(OP_FW_DATA, FW_DATA_HDR.pack(offset) + chunk)
        if status != 0:
            raise PhxError(f"FW_DATA at {offset} failed: {error_text(status)}")
        pct = 100 * (offset + len(chunk)) // len(data)
        if pct != last:
            last = pct
            print(f"\rUploading {pct:3d} %", end="", flush=True)
    print()

    # FW_END reads the slot back for the CRC check
    status, _ = dev.call(OP_FW_END, timeout=10.0)
    if status != 0:
        raise PhxError(f"FW_END failed: {error_text(status)}")


def wait_for_confirmation(dev):
    st = dev.fw_status()
    print(f"Firmware {st['version']} checked. Confirm it on the device: Right (Yes), then OK.")
    deadline = time.monotonic() + CONFIRM_WAIT_S
    # The polls also keep the link alive (link timeout 1 s)
    while st["state"] == FW_CONFIRM and time.monotonic() < deadline:
        time.sleep(0.25)
        st = dev.fw_status()
    return st


def wait_for_restart(args):
    print("Installing. The device reboots; MCUboot installs the image ...")
    deadline = time.monotonic() + RESTART_WAIT_S
    # Lets the device reset before the first attempt reaches the old firmware
    time.sleep(3)
    while time.monotonic() < deadline:
        try:
            dev = connect(args)
            try:
                # HELLO confirms the new firmware (otherwise it reverts at the next reset)
                info = dev.hello()
                st = dev.fw_status()
                return info, st
            finally:
                dev.link.close()
        except (OSError, ConnectionError, TimeoutError, PhxError):
            time.sleep(2)
    raise PhxError("the device did not come back; check the console")


def update(args):
    data, version = read_image(args.image)
    print(f"Image {args.image}: version {version}, {len(data)} bytes")

    dev = connect(args)
    try:
        info = dev.hello()
        st = dev.fw_status()
        print(f"Device {info['serial']}: firmware {info['fw_version']}")
        if len(data) > st["max_size"]:
            raise PhxError(f"image larger than the update slot ({st['max_size']} bytes)")
        try:
            transfer(dev, data)
        except KeyboardInterrupt:
            dev.call(OP_FW_ABORT)
            raise
        st = wait_for_confirmation(dev)
    finally:
        # The session end does not affect an accepted or pending confirmation
        dev.link.close()

    if st["state"] == FW_REJECTED:
        raise PhxError("not confirmed in time" if st["result"] == -116
                       else "rejected on the device")
    if st["state"] == FW_CONFIRM:
        raise PhxError("no answer on the device")
    if st["state"] != FW_INSTALLING:
        raise PhxError(f"update failed: {error_text(st['result'])}")

    info, st = wait_for_restart(args)
    print(f"Device running firmware {info['fw_version']} "
          f"({'confirmed' if st['confirmed'] else 'NOT confirmed'})")


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("image", nargs="?", help="zephyr.signed.bin of the firmware build")
    ap.add_argument("--host", help="Ethernet: IP address or phenix-1255.local (default: USB)")
    ap.add_argument("--port", type=int, default=1255, help="Ethernet control port")
    ap.add_argument("--serial", help="USB: serial number if several devices are connected")
    ap.add_argument("--status", action="store_true", help="show the update state only")
    args = ap.parse_args()

    if not args.status and not args.image:
        ap.error("an image file or --status is required")

    try:
        if args.status:
            dev = connect(args)
            try:
                print_status(dev, dev.hello())
            finally:
                dev.link.close()
        else:
            update(args)
    except (PhxError, ConnectionError, TimeoutError, OSError) as e:
        sys.exit(f"Error: {e}")
    except KeyboardInterrupt:
        sys.exit("Aborted")


if __name__ == "__main__":
    main()
