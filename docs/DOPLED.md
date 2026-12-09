# DOP (Data Over Power) LED support

This fork of WLED adds an LED output type for slow 2-wire **data over power** (DOP) LED strings,
sold as *Hello Fairy*, *Dazzle Bright* and *Surplife* (and others with cloudy white 5 mm conical LEDs).
These are **not** the same LEDs used in Twinkly products.

The protocol details here come from the [DOPLED Arduino library](https://github.com/jratke587/DOPLED)
by John Ratke (MIT license). This fork does not use that library. It reimplements the same
waveform with free RMT channels, falling back to a hardware timer interrupt, so that it fits into
WLED's bus architecture.

---

## 1. Hardware

The strings have only two wires. Supply and data share the same pair: the controller sends data by
briefly switching the LED supply off. To drive them from WLED:

* Remove the original controller (or modify it as described in the DOPLED README).
* Drive the string's negative wire through a **low-side N-channel MOSFET**. Connect the gate to an
  ESP32 GPIO (with the usual gate resistor and pull-down) and connect the grounds together.
* The striped wire is positive. Strings typically run at 24–29 V.

GPIO **HIGH** = MOSFET on = LEDs powered. GPIO **LOW** = supply interrupted.

```
 +24..29V ──────────────────────────── striped wire (+)
                                       [ LED string ]
                         ┌──────────── plain wire (−)
                         │
 ESP32 GPIO ──[R]──┬── G │ D
                   │   N-MOSFET
                 [10k] S │
                   │     │
 GND ──────────────┴─────┴──────────── PSU GND
```

---

## 2. Protocol

### 2.1 Waveform

All timings are multiples of one **timebase** *T*. The DOPLED library defaults to *T* = 70 µs, and
typical working values are 70–120 µs. The line idles **HIGH**, which keeps the LEDs powered and on.

| Element              | Waveform                 | Ticks |
|----------------------|--------------------------|-------|
| Packet start         | LOW                      | 1 T   |
| `0` bit              | HIGH 1 T, then LOW 1 T   | 2 T   |
| `1` bit              | HIGH 3 T, then LOW 1 T   | 4 T   |
| Packet end / gap     | HIGH (minimum)           | 7 T   |

Bytes are sent **MSB first**. After the trailing 7 T gap the line stays HIGH until the next packet.

```
idle  start  bit '1'        bit '0'    ...   end gap (>= 7T)          idle
‾‾‾‾‾‾|_|‾‾‾‾‾‾‾‾‾|_|‾‾‾|_| ...           ‾‾‾‾‾‾‾‾‾‾‾‾‾‾‾‾‾‾‾‾‾‾‾‾‾‾‾‾‾‾‾‾
       1T   3T    1T  1T 1T
```

A packet of *n* bytes containing *k* one-bits takes `1 + 8n·2 + 2k + 7` ticks. A 6 byte command
therefore takes between 104 T (7.3 ms) and 200 T (14 ms) at 70 µs. That is roughly **70–135
commands per second** per output, which is why WLED's normal "send every pixel every frame"
approach cannot work.

### 2.2 Commands

The first byte is the command. Its upper 5 bits select the command and its lower 3 bits are flags of
unknown purpose (always 0 here). Color bytes are sent R, G, B in the DOPLED library. WLED's
*Color Order* setting can reorder them, and the default for this type is RGB.

| Command    | Byte 0 | Bytes                                    | Effect |
|------------|--------|------------------------------------------|--------|
| SET        | `0x30` | `cmd, mask, address, c0, c1, c2` (6)     | Every LED whose `(own_address & mask) == (address & mask)` takes the color |
| FILL       | `0x18` | `cmd, c0, c1, c2` (4)                    | All LEDs take the color. **Also resets the random groups** |
| RAND FILL  | `0x48` | `cmd, (mask<<4)\|group, c0, c1, c2` (5)  | Every LED whose self-chosen 4 bit random group matches `group` under `mask` takes the color |

Notes:

* LED addresses are 8 bits wide (0–255). Many strings reuse addresses:
  * Hello Fairy 200: 25 addresses repeating (`0,1,…,24,0,1,…`).
  * Dazzle Bright 500: 125 addresses in adjacent groups of 4 (`0,0,0,0,1,1,1,1,…`).
* `mask = 0xFF` addresses a single address. Clearing the low bits of the mask selects aligned
  contiguous blocks, for example `0xF8` selects addresses 0–7. Keeping only low bits selects stripes,
  for example `0x03` selects every 4th address.
* Each LED picks its random group when it receives the first RAND FILL after a FILL. Every later
  RAND FILL with the same mask and group addresses the same LEDs.

### 2.3 Brightness side effect

The LEDs lose power during every LOW tick of a packet. Sending data therefore acts like PWM dimming
of the whole string:

| Situation                                  | Supply duty cycle |
|--------------------------------------------|-------------------|
| Idle (no data)                             | 100 %             |
| Streaming 6 byte packets, all `0` bits     | ~53 %             |
| Streaming 6 byte packets, all `1` bits     | ~75.5 %           |

Without countermeasures, brightness jumps between "animating" and "static", and while animating it
also depends on the data being sent. Section 3.4 describes how the fork handles this.

---

## 3. Implementation in this fork

### 3.1 Output driver (`wled00/dop_driver.*`)

Each DOP output gets one of two hardware back ends when it is created:

* **RMT (preferred).** An output uses a free RMT TX channel if one is left. Digital LED outputs take
  RMT channels from 0 upwards, and DOP outputs take channels from the top down, so they never compete
  for the same channel. A packet is encoded into RMT items at 1 µs resolution and copied into the
  channel memory as a whole. The waveform is therefore timed by hardware and **cannot be distorted
  by WiFi or other interrupt load**. When a packet ends, the TX-end interrupt starts the next queued
  packet right away, so there is no extra gap between packets. Between packets the RMT idles HIGH
  (supply on). If that interrupt is delayed, for example during a flash write, the line just stays
  HIGH a little longer, which is harmless. The legacy IDF 4.x RMT driver is used because NeoPixelBus
  uses it too; the two IDF RMT drivers cannot be mixed. RMT output is therefore only available with
  arduino-esp32 v2.x (WLED 16).
  A packet needs up to 51 RMT items. The ESP32 and ESP32-S2 have 64 items per channel. The ESP32-S3
  and ESP32-C3 have 48, so a DOP output there uses the memory of two channels. On the ESP32-C3, with
  only 2 TX channels, at most one DOP output can use RMT.
* **Timer interrupt (fallback).** Outputs without an RMT channel are bit-banged by **one shared
  hardware timer interrupt**, which fires once per timebase tick. It uses direct GPIO register
  writes through `gpio_ll_set_level`. The ISR lives in IRAM and is registered with
  `ESP_INTR_FLAG_IRAM`, so the waveform keeps running during flash writes. Its timing depends on
  interrupt latency: heavy WiFi traffic can stretch individual ticks. The LEDs then see longer
  power-off pulses (flicker) or misread a packet, which *Continuous* refresh repairs. The timer stops
  when no fallback output has data to send.
* Each output has a **double buffer**. One packet is transmitted while a FreeRTOS task (`DOPLED`,
  priority 2) builds the next.
* With arduino-esp32 v2.x (WLED 16 default) the driver uses the last hardware timer, because the DMX
  driver uses timer 0. With v3.x it uses the core's automatic timer allocation.
* All DOP outputs share a single timebase, configured globally (see below).
* Up to `WLED_MAX_DOP_CHANNELS` outputs are allowed: 8 on ESP32/ESP32-S3 and 4 on ESP32-S2/ESP32-C3.
  This limits CPU load and can be overridden at compile time.

### 3.2 WLED integration (`BusDOP` in `wled00/bus_manager.*`)

`BusDOP` is a new bus class (LED type `96`, "DOP RGB (Hello Fairy/Dazzle Bright)").

1. `setPixelColor()` stores the raw colors.
2. `show()` applies brightness, publishes a "wanted" color per **unit** under a mutex, and wakes the
   driver task. It never blocks on the slow line.
3. When the line can accept another packet, the driver task calls `BusDOP::nextPacket()`, which:
   * after power-up (or when the LED state is unknown) sends a **FILL** twice to get a known
     baseline (this also resets random groups). It is repeated in case some LEDs miss the first one;
   * otherwise takes the next unit (round robin) whose LEDs do not show the wanted color yet. It then
     finds the **address mask that updates as many units with the same color as possible in one
     command**. Candidates are aligned blocks (mask clears low bits) and stripes (mask keeps low
     bits), and mask `0` covers the whole string. A solid color change is a single packet, and a
     two-color pattern takes just a few;
   * in *Continuous* mode, if nothing changed, re-sends the current state round robin.

So WLED effects run at their normal frame rate internally, and the string converges to the latest
frame as fast as the protocol allows. Intermediate frames are skipped.

### 3.3 Addressing modes

The **Length** of a DOP output is the number of WLED pixels. What a pixel means depends on the
addressing mode:

| Mode            | WLED pixel *n* drives                                                  | Max length | Use for |
|-----------------|------------------------------------------------------------------------|-----------:|---------|
| Individual      | LED address *n*                                                        | 256 | Full addressability. Set Length = number of distinct addresses in the string (25 for Hello Fairy 200, 125 for Dazzle Bright 500) |
| Groups          | Addresses *n·G* … *n·G+G−1* (G = group size 2…128)                     | 256 / G | Fewer, larger contiguous segments: faster updates, smoother effects |
| Interleaved     | Every address where `address mod N == n`, N = Length rounded up to a power of 2 | 256 | Repeating patterns along the whole string (chases, alternating colors) |
| Random groups   | Random group *n* (LEDs choose their group themselves)                  | 16 | Twinkle and confetti-like effects that cover the whole string with very few packets |

In *Interleaved* and *Random groups* modes, if Length is not a power of two, the extra groups repeat
pixel `n mod Length` (with Length 3, group 3 shows pixel 0's color).

In *Individual* and *Groups* modes, addresses beyond the configured Length are assumed not to exist,
and wide-mask commands may change them. Always set Length to cover the whole string.

### 3.4 Refresh modes (brightness behaviour)

| Mode           | Behaviour |
|----------------|-----------|
| **On change** (default) | Packets are only sent while something changes. Static scenes have **full, steady brightness**. During animations the string dims by roughly 25–45 % (see 2.3) and returns to full brightness when the animation stops. Packets are not padded, which gives maximum update speed |
| **Continuous** | The output **never stops transmitting**. When nothing changes it re-sends the current state, which also repairs LEDs that missed a packet. Every packet is padded with extra on-time so that its on/off ratio is exactly 25:8 (≈ 75.8 % duty) whatever its content. Brightness is **constant but about 24 % lower**, and updates are ~25 % slower because of the padding |

### 3.5 On/off and power

* When WLED is switched off (after the usual 600 ms delay), each DOP output holds its line
  **LOW**, which removes power from the string. DOP LEDs draw the same current showing black as
  showing white, so this saves real power.
* Every power-up is a **clean reset**. The driver switches the supply on only after it has been off
  for at least 500 ms. It then waits 200 ms for the LEDs to start and sends two FILL commands,
  followed by the current frame. The LEDs run from the data line through their own supply
  capacitors, so a power interruption of only a few milliseconds can leave them half reset, after
  which some of them no longer respond. Such short interruptions used to happen at boot (WLED creates
  the output switched on, forces it off and then on again) and whenever LED settings were saved.
  Now they are stretched into a full reset.
* Saving LED settings re-creates the outputs. The strings go dark for about 0.7 s and are then
  re-synchronized.
* The firmware cannot tell when the LED supply is interrupted on its own, for example when the LED
  power supply is unplugged while the controller keeps running. To re-synchronize the string
  afterwards, switch WLED off, wait about a second until the line is switched off (the usual 600 ms
  delay), and switch it on again. This power-cycles the string and sends a fresh FILL. *Continuous*
  refresh also repairs the colors of LEDs that still respond.

### 3.6 Configuration

*Settings → LED Preferences → LED outputs → type "DOP RGB (Hello Fairy/Dazzle Bright)"*:

* **GPIO**: the MOSFET gate pin.
* **Length**: see 3.3.
* **Color Order**: defaults to RGB.
* **Reversed**: reverses the pixel order.
* **Addressing**: Individual / Groups / Interleaved / Random groups.
* **Group size** (Groups only): 2–128.
* **Refresh**: On change / Continuous.
* **DOP LED timebase** (global, shown when a DOP output exists): 30–250 µs, default 70.

In `cfg.json`, the per-output options are packed into the output's `freq` field:
`bits 0-1` address mode, `bits 2-4` log2(group size), `bits 5-6` refresh mode. The timebase is
stored in `hw.led.dopus`.

---

## 4. WLED feature support in this fork

### Supported

* All existing WLED LED types: digital (RMT/I2S), 2-pin SPI, PWM, On/Off, network (DDP/Art-Net),
  and HUB75 where enabled. DOP outputs can be **mixed** with any of them. They only use RMT
  channels that digital outputs leave free, and otherwise fall back to the timer interrupt (see 3.1).
* **Multiple DOP outputs**: up to 8 (ESP32, ESP32-S3) or 4 (ESP32-S2, ESP32-C3), each with its own
  addressing and refresh mode.
* Every ESP32 variant WLED 16 supports: ESP32, ESP32-S2, ESP32-S3, ESP32-C3. The driver also
  compiles against arduino-esp32 v3.x timer APIs for WLED's IDF 5 work.
* All effects, palettes, segments, transitions, presets, playlists, sync (UDP, E1.31, Art-Net, DDP
  input), JSON/HTTP API, MQTT, Home Assistant, buttons, IR, usermods. The string simply shows each
  frame as fast as the protocol allows.
* Brightness, color order, gamma, white-balance (CCT from RGB correction), reversed outputs.
* On/off switching (cuts LED power, see 3.5), relay output, nightlight, timers.
* 2D matrix setup and ledmaps operate on WLED pixels as usual. They only make sense in
  *Individual* mode with a physical arrangement that matches.

### Limited

* **Frame rate**: each output manages about 70–135 commands per second. Effects that change every
  pixel every frame (fast rainbows, noise) look slow or "smeary" in *Individual* mode. Use *Groups*,
  *Interleaved* or *Random groups* with fewer pixels for smoother animation. Solid colors and
  two-color patterns update almost instantly thanks to mask coalescing.
* **Realtime streaming** (E1.31/Art-Net/DDP/UDP realtime input) works, but only at the rate above.
* **Brightness while animating** (On change mode) or overall brightness (Continuous mode) is
  reduced by the protocol itself (see 3.4).
* **Status LED / "Skip first LEDs"**: not available for DOP outputs.

### Not supported

* **ESP8266**: no DOP outputs. Its hardware timer is used by the PWM waveform generator. All other
  WLED features remain available on ESP8266 builds.
* **Automatic brightness limiter (ABL)** and current estimation for DOP outputs. The string's
  current does not depend on the displayed color.
* **White channel / CCT** for DOP outputs (the LEDs are RGB only).
* **Per-output timebase**: one timebase is shared by all DOP outputs.
* **Read-back** of LED state: the protocol is transmit only. If the LEDs miss a packet (for
  example because of supply noise), *Continuous* mode repairs it on the next refresh pass. *On
  change* mode repairs it the next time that unit changes.
* The 3 command flag bits (purpose unknown) are always 0.

---

## 5. Credits

* Protocol reverse engineering and reference implementation:
  [DOPLED](https://github.com/jratke587/DOPLED) by John Ratke (MIT).
* WLED: <https://github.com/wled/WLED> (EUPL-1.2).
