# Ethernet

`transport_eth.c` runs the TCP control channel and the UDP sample channel,
`net_config.c` the addressing (DHCP, fallback, static) and mDNS, `web_ui.c`
the web interface. Ethernet is always active, independent of the host link
setting: the web interface is reachable with both settings. The TCP control
channel and the UDP sample channel are only started when the host link is
set to Ethernet ([config.md](../../config/_doc/config.md#host-link)). Message formats: [protocol.md](../../../../common/_doc/protocol.md).

## Addressing

| Setting | Behaviour |
|---|---|
| DHCP on (default) | DHCPv4 client. If no lease is obtained within 30 s, the fallback address **192.168.2.10/24** is added. DHCP keeps running; when a lease is obtained later, the fallback address is removed. |
| DHCP off | Static address, netmask, gateway (optional) and DNS server (optional) from the configuration. |

In DHCP mode the DNS server is taken from the DHCP lease; the configured DNS
server is used only in static mode.

The MAC address is derived from the MCU unique ID (locally administered
address), so it is stable across reboots and DHCP reservations work.

## Host name

The device answers mDNS queries for **`phenix-1255.local`**. Only one device
with this name should be on a network segment.

## Ports

| Port | Protocol | Use |
|---|---|---|
| 80 | TCP | Web interface |
| 1255 (configurable) | TCP | Control channel |
| 1256 (configurable) | UDP | Sample channel |
| 5353 | UDP | mDNS |

## Status LEDs

| LED | State | Meaning |
|---|---|---|
| LED1 yellow | slow blink | Waiting for a DHCP lease |
| LED1 yellow | on | Fallback address 192.168.2.10 in use |
| LED1 yellow | off | Address configured (DHCP lease or static) |
| LED1 yellow | short flash | Late TX packet or RX samples dropped |
| LED0 green | slow blink | Ready, no host session |
| LED0 green | on | Host session active |

## Web interface

`http://phenix-1255.local/` (or the device IP address) shows the device status
and a form for the host link and the network settings. There is no authentication; the device
is intended for a trusted local network.

Settings are only accepted from the device's own page, so that a page of
another site opened in a browser on the same network cannot change them:
`POST /config` needs a `Host` header with the device IP address or
`phenix-1255.local` (optionally with `:80`), and an `Origin` or `Referer`
header, if present, must name one of these as well. Other host names, also
one that resolves to the device (DNS rebinding), get `403 Forbidden`; the
page can still be viewed under them. Clients without `Origin` and `Referer`
(e.g. `curl`) are accepted. Requests whose head and body exceed 2048 bytes
get `400 Bad Request`.

| Path | Method | Content |
|---|---|---|
| `/` | GET | Status and configuration form |
| `/config` | POST | Save the settings (`application/x-www-form-urlencoded`) |
| `/status.json` | GET | Status as JSON |
| `/update` | GET | Firmware update page |
| `/update?crc=<hex>` | POST | Firmware image as body (`application/octet-stream`) |
| `/update/status` | GET | State of a firmware update as JSON |

Saving validates all fields (host link, address, netmask, gateway in the
local subnet, ports 1..65535, control port not 80). Invalid input is rejected and nothing is
stored. Valid input switches TX off (PA off), closes the host session and
stops the stream before it is written, because flash writes are refused
while a stream runs ([config.md](../../config/_doc/config.md#flash-writes-and-streaming));
the device then reboots with the new settings.

Form fields of `/config`: `link` (`usb`/`ethernet`), `dhcp` (`on`/`off`),
`ip`, `netmask`, `gateway`, `dns` (empty = none), `ctrl_port`,
`sample_port`. Fields that are left out keep their stored value.

`/status.json` reports the host link in use as `host_link` and the stored
one, which applies after the next reboot, as `host_link_saved` (`usb` or
`ethernet`). `rx_gain_mode` and `tx_gain_mode` (`host` or `manual`) and
`lna`, `pga`, `dac`, `mixer` (dB) report the gain source and the gains; the
status table shows the same. Gains are not changed in the web interface
([radio.md](../../radio/_doc/radio.md#gain-source)).

The web interface is active with both host link settings.

### Firmware update

The status table links to `/update`. On this page a `zephyr.signed.bin` is
dropped onto the marked area or chosen with the file dialog. The page checks
the MCUboot magic, computes the CRC-32 and sends the file with
`POST /update?crc=<hex>`; the device writes the body to the update slot as it
arrives, without buffering the file. The response is the update state as
JSON (state `confirm` and the version of the image) or an error text:

| Status | Reason |
|---|---|
| 400 | Not an MCUboot image, incomplete, checksum mismatch, missing `crc` |
| 403 | Request from another site (same check as for `/config`) |
| 409 | A stream runs or another update is in progress |
| 413 | Larger than the update slot |

The page then polls `/update/status` and asks to confirm the update on the
front panel. After the reboot it polls `/status.json` until the device is
back and shows the new version; that request also confirms the new
firmware ([update.md](../../update/_doc/update.md#sequence)). Like the
settings, an upload is accepted only from the device's own page (or a
client without `Origin` and `Referer`, e.g.
`curl --data-binary @zephyr.signed.bin "http://phenix-1255.local/update?crc=<hex>"`).

`/update/status` contains `state` (`idle`, `receiving`, `confirm`,
`installing`, `rejected`, `failed`), `version`, `size`, `received`, `result`,
`confirmed` and `max_size`. `/status.json` reports the running image as
`firmware_image` (MCUboot image version) and `firmware_confirmed` (`false`
for a test image).

Every request to the web interface confirms a running test image.

On macOS, name resolution of `phenix-1255.local` in browsers and `curl` may
take a few seconds: the system also asks for an IPv6 address, which the
IPv4-only device does not answer. Using the IP address avoids the delay.

## Configuration on the console

The network configuration and the host link can also be changed on the
MCU-Link console; they take effect after a reboot. Saving is refused while
a stream runs ([config.md](../../config/_doc/config.md#flash-writes-and-streaming)):

```
phenix config show
phenix config set link ethernet
phenix config set dhcp off
phenix config set ip 192.168.2.10
phenix config set netmask 255.255.255.0
phenix config set gateway 192.168.2.1
phenix config set dns 192.168.2.1
phenix config set ctrl_port 1255
phenix config set sample_port 1256
kernel reboot cold
```

Holding SW2 during boot restores the factory defaults.

## Configuration on the front panel

The *Network* menu of the front panel display sets DHCP or a static
address, netmask, gateway and DNS server with the buttons; the ports are
not editable there. The host link is switched with the *Host link* entry of
the main menu. *Save+reboot* applies the same validation as the
web interface and reboots. See [display.md](../../display/_doc/display.md#menu).

## Test client

[phx_client.md](../../../../tools/_doc/phx_client.md) describes a Python
client that exercises the protocol over Ethernet without the SoapySDR module.
