# Front panel display

`display_ui.c` (pages, menu, input) and `display_fb.c` (frame buffer, font,
bitmaps) run the front panel; `splash_logo.c` holds the logo of the start
screen. A 0.96" 128x64 OLED (SSD1306, I2C) shows the device
state on six status pages and offers a settings menu. It is operated with
three buttons, Left, OK and Right; display and buttons are part of
phenix-1255-hw and can be wired to a µCell or compatible board setup as well.
The firmware runs unchanged without a display.

## Hardware

| Signal | MCU pin (FRDM header pin) | Function | Notes |
|---|---|---|---|
| OLED SDA | P1_0 (J2-17) | LPI2C3 SDA (FC3_P0) | mikroBUS I2C pins, 400 kHz |
| OLED SCL | P1_1 (J2-15) | LPI2C3 SCL (FC3_P1) | Pull-ups on the display module |
| BTN0 Left | P2_0 (J3-1) | GPIO input, internal pull-down, active high | `gpio-keys`, `INPUT_KEY_LEFT` |
| BTN1 OK | P1_22 (J3-3) | GPIO input, internal pull-down, active high | `gpio-keys`, `INPUT_KEY_ENTER` |
| BTN2 Right | P4_12 (J4-1) | GPIO input, internal pull-down, active high | `gpio-keys`, `INPUT_KEY_RIGHT` |

**I2C address:** display modules print the address in 8-bit form, `0x78`
(`0x79` read) or `0x7A` (`0x7B` read), selected by a resistor on the back.
The 7-bit address used in the devicetree is `0x3C` or `0x3D`. The module in
use answers at `0x3C`; change `reg` and the node name in
[`frdm_mcxn947_mcxn947_cpu0.overlay`](../../../boards/frdm_mcxn947_mcxn947_cpu0.overlay)
for a module set to `0x3D`.

**Colour zones:** the two-colour panels have fixed colours in the glass:
pixel rows 0..15 (text rows 0 and 1) are yellow, rows 16..63 (text rows 2..7)
are blue, with a narrow visible gap between them. The firmware puts the
header into the yellow zone. `phenix display test` shows a pattern that
marks both zones.

**Buttons:** the buttons switch the pins to +3V3; the internal pull-downs
keep them low while released. `gpio-keys` debounces them (30 ms). P4_12 is
also the OPAMP0 input on the FRDM-MCXN947; `opamp0` is disabled in the
overlay so that the pin stays a GPIO.

## Screen layout

![Front panel: start screen, status pages and menu while a stream runs](../../../../_doc/images/front_panel.gif)

The animation is recorded from the device with
[display_gif.py](../../../../tools/_doc/display_gif.md).

```
 +--------------------------+
 | PHENIX-1255        [ETH] |  yellow: host link, highlighted while a host session is open
 | STATUS 1/6 [ERR][RX][TX] |  yellow: page or menu title, active stream, error
 +--------------------------+
 | RX 438.250000 MHz        |
 | TX 430.650000 MHz        |  blue: six lines of content
 | ...                      |
 +--------------------------+
```

`ERR` is shown while the red error LED is on or blinking (stream fault,
watchdog reset, initialization error) or the SX1255 is not ready. `RX` is
shown while the sample stream runs, `TX` while TX is enabled.

### Start screen

For the first 3 s after boot the display shows the project logo: the
"Phenix-1255" lettering in the yellow zone, the phoenix (44x48 pixels) in
the blue zone and next to it the firmware version. The start-up of the
firmware does not wait for it; the status pages follow afterwards.

```
 +--------------------------+
 |       Phenix-1255        |  yellow: logo lettering
 +--------------------------+
 | (phoenix)  SX1255 SDR    |
 |            FW 0.1.0-dev  |  blue: logo and firmware version
 |            Starting ...  |
 +--------------------------+
```

*About* in the menu shows the same screen with the hardware variant instead
of the start-up note. Any input returns to the menu.

The logo bitmaps in `splash_logo.c` are generated from
`_doc/images/phenix-1255_logo_transparent.png` with
[logo_to_c.py](../../../../tools/_doc/logo_to_c.md); the file is not edited
by hand.

### Status pages

| Page | Content |
|---|---|
| STATUS | RX and TX frequency (exact synthesizer value), sample rate, PLL lock, host session, late TX packets and dropped RX samples |
| NETWORK | Current IP address and its source, MAC address, control and sample port, host link in use (`Link USB, reboot: ETH` while a changed link waits for the reboot) |
| RF | Gain source (`host`/`man`) and gains of RX (LNA, PGA) and TX (DAC, MIX) in dB, RX input, TX driver, PA, SX1255 state |
| STREAM | Sample counter, RX/TX packet counters, late/early TX packets, SAI FIFO and frame sync errors |
| SYSTEM | Firmware version (`test` while the running image is not confirmed after an update), Zephyr version, uptime, last reset cause, serial number |
| HARDWARE | Hardware variant and HW_ID jumpers ([board.md](../../board/_doc/board.md#hardware-variant)) |

On unsupported hardware the front panel shows only a static HARDWARE ERROR
screen ([board.md](../../board/_doc/board.md#hardware-variant)).

The pages change every 5 s ("Auto pages"). A manual page change pauses the
automatic change for 60 s.

## Operation

| Button | Status pages | Menu | While editing a value | Confirmation |
|---|---|---|---|---|
| Right | Next page | Next entry | Increase | Choose *Yes* |
| Left | Previous page | Previous entry | Decrease | Choose *No* |
| OK, short press | Open the menu | Select or edit the entry | Confirm (next octet for addresses) | Execute the choice |
| OK, long press (>= 0.8 s) | First page | Back | Stop editing | Cancel |

- The long press acts as soon as 0.8 s are reached, while OK is still held;
  releasing it afterwards does nothing.
- Left and Right repeat while held: after 0.5 s every 100 ms. After 2 s an
  address octet steps by 10.
- In a confirmation, Left and Right choose the answer on their side instead
  of toggling it, so a held button cannot end on *Yes*. *No* is preselected.
- The menu closes after 60 s without input.

### Menu

```
MENU
 ├─ RF gain
 │   ├─ RX gain      Host (default) / Manual
 │   ├─ LNA, PGA     0..48 dB in 6 dB, 0..30 dB in 2 dB steps (Manual only)
 │   ├─ TX gain      Host (default) / Manual
 │   └─ DAC, Mixer   0..9 dB in 3 dB, 0..30 dB in 2 dB steps (Manual only)
 ├─ Display
 │   ├─ Brightness   1..10 (default 8)
 │   ├─ Dim after    never, 1, 2, 5 (default), 10, 30, 60 min
 │   └─ Auto pages   on (default) / off
 ├─ Network
 │   ├─ Mode         DHCP / static
 │   ├─ IP, Mask, GW, DNS   static configuration (prefix length for the mask)
 │   └─ Save+reboot  validates, asks for confirmation, saves and reboots
 ├─ Host link        USB (default) / ETH: asks for confirmation, saves and reboots
 ├─ About            logo, firmware version, hardware variant
 ├─ Reboot           asks for confirmation
 └─ Factory reset    asks twice, erases all settings and reboots
```

- *RX gain* and *TX gain* switch the gain source with OK; switching to
  Manual takes over the gains in use. Gains are editable only in Manual and
  take effect at once, also while a stream runs; in Host mode OK on a gain
  shows a hint. What the four elements do:
  [radio.md](../../radio/_doc/radio.md#gains); saving and the behaviour
  towards the host: [radio.md](../../radio/_doc/radio.md#gain-source).
- Display settings take effect at once and are saved when leaving the
  Display menu (or when the menu times out). While a stream runs, saving is
  deferred until it stops, because flash writes lock interrupts and would
  interrupt the sample path. *Reboot*, *Save+reboot* and *Host link* end the
  host session and stop the stream first, then save.
- Network changes are kept in the menu until *Save+reboot*; leaving the
  menu discards them. The same validation as on the web interface and the
  console applies; a rejected configuration shows the reason.
- *Host link* shows the stored link and offers to switch to the other one.
  The link is changed only with a reboot, because the transports are
  started at boot ([config.md](../../config/_doc/config.md#host-link)).
- Reboot, factory reset and the host link change switch the PA off and close
  the host session first, like a reboot from the web interface. The confirmation shows a
  warning while a host session is open.

### Firmware update

When a firmware update starts, the display switches to the UPDATE screen
from any page or menu ([update.md](../../update/_doc/update.md)):

| State | Screen |
|---|---|
| receiving | `Receiving firmware`, received and total KB, percent |
| confirm | `Install firmware` with the new version, its size and the running version; *No* / *Yes* |
| installing | `Installing`, version, `Rebooting ...` |
| rejected, failed | Result for 5 s (`Rejected`, `Not confirmed in time`, `Update failed` with the error), then the status pages |

The question follows the rules of the other confirmations: *No* is
preselected, Left chooses *No*, Right *Yes*, OK executes the choice, a long
press of OK declines. It is not closed by the menu timeout; the update module
discards the update after 120 s without an answer.

### Dimming

OLEDs age with the time a pixel is lit, and static content burns in. After
the configured time without operator input the display is dimmed to the
lowest contrast. It returns to full brightness on any input (the first input
only wakes the display), when a host session opens or closes, when TX is
switched and when an error is signalled.

## Implementation

- `display_ui.c` runs in its own thread at preemptive priority 9, below the
  web interface and above the watchdog feeder. It redraws every 250 ms and
  sends a frame only when its content changed; a full frame takes about
  23 ms on the bus.
- `display_fb.c` holds the frame buffer in the SSD1306 page layout, a
  5x7 font and the bitmap drawing used by the start screen. Frame buffers and the thread stack are in SRAMX (CPU only, the
  LPI2C driver does not use DMA).
- The LPI2C3 and GPIO port 0/1 interrupts run at priority 3, below the eDMA
  (0) and SAI (2) interrupts, so the front panel cannot delay the sample
  path.
- The LPI2C controller needs a bus idle timeout (`bus-idle-timeout`, 10 us):
  without it the bus busy flag stays set after boot and the NXP HAL rejects
  every transfer, so the display stays dark and an I2C scan finds nothing.
- Input callbacks run synchronously in the context of the reporting driver
  (`CONFIG_INPUT_MODE_SYNCHRONOUS`) and only queue the event. Auto repeat
  and the long press use kernel timers, whose handlers also only queue
  events.
- Settings are stored as `phenix/display` in the settings partition, see
  [config.md](../../config/_doc/config.md).

## Console commands

| Command | Purpose |
|---|---|
| `phenix display` | Display state and settings |
| `phenix display key <left\|right\|ok\|back>` | Simulate a button (`ok` short, `back` long press of OK; without repeat) |
| `phenix display test [s]` | Colour zone test pattern (default 10 s) |
| `phenix display dump` | Print the content last sent to the display |
