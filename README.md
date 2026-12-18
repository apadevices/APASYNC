<p align="center"><img src="extras/logo.jpeg" width="600" alt="APASYNC"></p>

# APASYNC

**Lightweight, reliable link between two microcontrollers over one serial line**
![Version](https://img.shields.io/badge/version-1.0.0-blue)
![Platforms](https://img.shields.io/badge/platform-AVR%20%7C%20ESP32%20%7C%20ESP8266%20%7C%20STM32-green)

---

## Key Features

**Two kinds of messages**
- **STATE** blocks — "here is how things are now". Sent when they change, and again every 5 s as a heartbeat. A lost packet is fixed by the next one.
- **COMMANDS** — "please do this once". Sent again and again until the other side confirms. Carried out **exactly once**.

**Safe by design**
- CRC-16 on every packet — broken bytes are dropped, never used
- Contract version check — two different firmwares are detected (`MISMATCH`), their data is ignored
- Link state: `NO_LINK`, `OK`, `LOST`, `MISMATCH`
- Ignores noise on the line (for example the ESP8266 boot messages)
- Your data is written only after the whole packet passed the CRC — you never see half a packet

**Small and friendly**
- No heap, no `delay()`, no templates, no copy of your data
- 66–121 bytes of RAM, depending on settings (see [docs/API.md](docs/API.md#ram-cost))
- Max 64 bytes per packet — always fits the serial send buffer, so sending never blocks your sketch (at 115200 baud; slower baud rates need a bigger `APASYNC_PACKET_GAP_MS`)
- Works with any `Stream`: `Serial1`, `Serial2`, `SoftwareSerial`, ...

---

## Installation

**Arduino IDE**
1. Download the latest ZIP from the [Releases](https://github.com/apadevices/APASYNC/releases) page
2. Sketch → Include Library → Add .ZIP Library

**PlatformIO**
```ini
; Replace with the actual path to the folder that CONTAINS APA-SYNC_LIB
lib_extra_dirs = ..                        ; relative (sibling folder)
; lib_extra_dirs = C:/projects             ; absolute (Windows)
```

---

## What It Does

APASYNC connects two microcontrollers with one serial cable. The typical case:

- a **core MCU** (for example an Arduino Mega) does the real work and owns all settings
- a **network MCU** (for example an ESP8266 or ESP32) talks to Wi-Fi, an app or the cloud

You put your data into plain C structs. APASYNC watches them and sends them when they change. On the other side, it writes the received bytes into the same struct. You do not call "send" for state data at all.

When the network MCU wants a setting changed, it does **not** write the setting. It sends a **command**. The core MCU checks the value, accepts or refuses it, and the result shows up in its own STATE. **The core MCU stays the boss.**

Why this matters: a setting often has two writers — a local display and an app. If the app sent settings as state, a network MCU that just restarted would push its old values back over newer local ones. Commands avoid that.

---

## How It Works

### STATE vs COMMAND

| | STATE | COMMAND |
|---|---|---|
| Meaning | "here is how things are now" | "please do this once" |
| Examples | readings, alarms, current settings, Wi-Fi status | change a setting, acknowledge an alarm, set the clock |
| Who writes | only ONE side writes each block | either side may send; the receiver decides |
| When sent | on change + every heartbeat | at once, then again every 500 ms until confirmed |
| Lost packet | fixed by the next one | sent again |
| You call | nothing — change the struct | `sendCommand(id, value)` |

### Timing (defaults)

| What | Default | Constant |
|---|---|---|
| Check send blocks for a change | every 200 ms | `APASYNC_CHECK_MS` |
| Heartbeat: every block sent anyway | every 5000 ms | `APASYNC_HEARTBEAT_MS` |
| No valid packet → link `LOST` | after 15000 ms | `APASYNC_LINK_TIMEOUT_MS` |
| Waiting command sent again | every 500 ms | `APASYNC_CMD_RETRY_MS` |
| Half packet forgotten | after 5 ms without a byte (judged only while the buffer is empty) | `APASYNC_BYTE_TIMEOUT_MS` |
| Minimum gap between two packets | 10 ms | `APASYNC_PACKET_GAP_MS` |

`update()` sends **at most one packet per call**. Checking for changes only every 200 ms is also a rate limit: a value that jitters cannot flood the line.

### Packet layout (7 bytes overhead, max 64 bytes)

| Bytes | Field | Meaning |
|---|---|---|
| 1 | start | `0xA5` — where a packet begins |
| 1 | kind | bits 7-6: `00` STATE, `01` COMMAND; bits 5-0: block id (0–62) |
| 1 | len | payload length, 0–57 |
| 1 | ver | contract version given to `begin()` |
| 1 | ack | number of the last command this side carried out (free confirmation) |
| 0–57 | payload | your block (STATE) or seq + id + value (COMMAND, 6 bytes) |
| 2 | crc | CRC-16/CCITT-FALSE over kind..payload |

### Exactly-once commands

Each command gets a number (`seq`). The receiver remembers the last number it carried out and sends it back in the `ack` byte of every packet. A command that arrives twice (a resend) is ignored. When the sender sees its own number in `ack`, the command is done.

Your command handler is called even when your sketch then refuses the value. The refusal is visible in the core MCU's STATE.

### Link states

| State | Meaning | What to do |
|---|---|---|
| `APASYNC_NO_LINK` | nothing valid heard since `begin()` | check wiring, baud rate, GND |
| `APASYNC_OK` | a valid packet arrived in the last 15 s | — |
| `APASYNC_LOST` | was OK, then silence | normal while the other MCU restarts or is busy; heals by itself |
| `APASYNC_MISMATCH` | the other side uses another contract version or block size | update one of the two firmwares |

---

## Wiring

```
  Core MCU (e.g. Mega)              Network MCU (e.g. ESP8266)
  ┌──────────────┐                  ┌──────────────┐
  │   TX1 (18) ──┼──── level ──────►┼── RX         │
  │   RX1 (19) ◄─┼──── shifter ─────┼── TX         │
  │        GND ──┼──────────────────┼── GND        │
  └──────────────┘                  └──────────────┘
```

- **TX goes to RX**, and RX to TX — crossed.
- **Connect GND** of both boards. Without a common ground nothing works.
- **5 V ↔ 3.3 V:** a Mega or Uno sends 5 V signals; an ESP8266, ESP32 or STM32 takes only 3.3 V. Use a level shifter (or at least a voltage divider on the 5 V TX line).
- **ESP8266 / ESP07:** the link uses UART0 (`Serial`), which is also the programming port. **Disconnect the other MCU while you flash.** After reset, the ESP ROM prints some boot text at 74880 baud — APASYNC simply ignores it.
- **ESP8266 debug text:** `Serial1` can only send (pin GPIO2 / D4). The examples print there; connect the RX of a USB-serial adapter to GPIO2 to read it.
- Both sides must use the **same baud rate**. The examples use 115200.

---

## Quick Start

**Core MCU** — sends its state, carries out commands:

```cpp
#include <APASYNC.h>
#include "contract.h"               // the SAME file on both MCUs

LiveBlock live;                     // we write it, APASYNC sends it
NetBlock  net;                      // APASYNC writes it
ApaSync   apaLink(Serial1);         // never call it "link" or "sync"

void handleCommand(uint8_t id, int32_t value) {
    if (id == CMD_SET_TARGET && value >= TARGET_MIN10 && value <= TARGET_MAX10) {
        live.target10 = (int16_t)value;      // accepted: shows up in our STATE
    }                                        // refused: nothing changes
}

void setup() {
    Serial1.begin(115200);                   // start the port yourself
    apaLink.addSendBlock(BLOCK_LIVE, &live, sizeof(live));
    apaLink.addReceiveBlock(BLOCK_NET, &net, sizeof(net));
    apaLink.onCommand(handleCommand);
    apaLink.begin(CONTRACT_VERSION);
}

void loop() {
    apaLink.update();                        // every loop() — never use delay()
    live.temperature10 = 235;                // just change the struct: 23.5 C
}
```

**Network MCU** — receives the state, sends commands:

```cpp
void setup() {
    Serial.begin(115200);                    // ESP8266: UART0
    apaLink.addReceiveBlock(BLOCK_LIVE, &live, sizeof(live));
    apaLink.addSendBlock(BLOCK_NET, &net, sizeof(net));
    apaLink.begin(CONTRACT_VERSION);
}

void loop() {
    apaLink.update();
    if (apaLink.hasNewData(BLOCK_LIVE)) { /* show live.temperature10 in the app */ }
    if (userMovedSlider) apaLink.sendCommand(CMD_SET_TARGET, 275);   // false if one still waits
}
```

Full sketches: [`examples/01_basic`](examples/01_basic) (same sketch on two boards), [`examples/01_core_side`](examples/01_core_side) and [`examples/02_network_side`](examples/02_network_side) (a matching pair with commands).

---

## The Contract File

Both firmwares must agree on every byte. Put the blocks, the block ids, the command ids and the version into **one** header file — the contract — and include it in both projects.

```cpp
#pragma pack(push, 1)                    // no hidden padding bytes
struct LiveBlock {
    int16_t  temperature10;              // 23.5 C -> 235
    uint32_t uptimeS;
    int16_t  target10;
    uint8_t  ledOn;
};
#pragma pack(pop)
static_assert(sizeof(LiveBlock) == 9, "LiveBlock must be 9 bytes on every MCU");

const uint8_t CONTRACT_VERSION = 1;      // change it whenever a block changes
```

### Allowed types

| Allowed (same size on AVR, ESP8266, ESP32, STM32) | Not allowed |
|---|---|
| `uint8_t`, `int8_t`, `uint16_t`, `int16_t`, `uint32_t`, `int32_t` | `int`, `long`, `unsigned` (2 bytes on AVR, 4 on ESP/STM32) |
| `float` | `double` (4 bytes on AVR, 8 on ESP/STM32) |
| `bool` | `size_t`, pointers |
| `char text[N]` | `String` |
| arrays of the above | `enum` without `: uint8_t` |

- **Use scaled integers for decimals:** pH 7.24 → `724`, 23.5 °C → `235`. Smaller than `float` and exact.
- The `static_assert` turns a wrong type into a **build error**, not a strange bug on the wire.
- All supported MCUs are little-endian, so multi-byte numbers need no conversion.
- **Bump `CONTRACT_VERSION`** whenever a block or a command changes. An old firmware on the other side then shows `MISMATCH` instead of reading garbage.
- Block ids are 0–62. Send ids and receive ids are separate lists: the id of a receive block must match the **other** side's send block id.

### Sharing one file between two projects

Arduino examples cannot share files, so each example folder has its own copy of `contract.h`. In your own projects keep **one** copy:

- **PlatformIO:** put `contract.h` in a folder both projects can reach and add it to each `platformio.ini`:
  ```ini
  build_flags = -I ../shared
  ```
- **Arduino IDE:** make a tiny "library" folder in `Documents/Arduino/libraries/MyContract/` containing `contract.h`, then `#include <contract.h>` in both sketches.

---

## Common Pitfalls

| Problem | Cause | Fix |
|---|---|---|
| Build error `'ApaSync link' redeclared as different kind of symbol` (ESP32) | `link` and `sync` are system functions on ESP32 | Name the object `apaLink` (or anything else) |
| Link stays `NO_LINK` | TX/RX not crossed, no common GND, different baud rates | Check the wiring table above |
| Link shows `MISMATCH` | The two firmwares use a different `CONTRACT_VERSION` or block size | Upload the same contract to both MCUs |
| Link drops to `LOST` | Your `loop()` or the other MCU's `loop()` blocks for a long time (`delay()`, a long calibration) | Never use `delay()`. Short `LOST` periods during a long blocking job are expected and heal by themselves |
| Error count goes up, packets missing | Loose wire / no common GND, different baud rates, or `loop()` so slow that the serial receive buffer overflows (64 bytes on AVR) | Check wiring and baud; keep every `loop()` pass short, split long jobs into steps |
| Packets lost at low baud rates | One 64-byte packet takes longer on the wire than `APASYNC_PACKET_GAP_MS` | Raise the gap, see the table below |
| `hasNewData()` never true | Wrong id (receive id must match the other side's SEND id), or the content never changed | Check the contract |
| `#define APASYNC_...` in the sketch has no effect, or the build stops with `undefined reference to apasync_settings_...` | The library `.cpp` is compiled separately and never sees the sketch's `#define`. For the two size settings the build stops on purpose, because a mismatch would damage memory | Use `build_flags` (PlatformIO), see [docs/API.md](docs/API.md#configuration-constants) |

**Baud rate vs packet gap.** One full 64-byte packet needs `64 × 10 / baud` seconds on the wire. `APASYNC_PACKET_GAP_MS` must be at least that long:

| Baud | 64-byte packet | Suggested `APASYNC_PACKET_GAP_MS` |
|---|---|---|
| 115200 | 5.6 ms | 10 (default) |
| 57600 | 11.1 ms | 12 |
| 38400 | 16.7 ms | 18 |
| 19200 | 33.3 ms | 35 |
| 9600 | 66.7 ms | 70 |

---

## API Reference

See [docs/API.md](docs/API.md) for the complete method reference.

| Group | Methods |
|-------|---------|
| Setup | `ApaSync(port)`, `addSendBlock()`, `addReceiveBlock()`, `onCommand()`, `begin()` |
| Running | `update()`, `hasNewData()` |
| Commands | `sendCommand()`, `isCommandPending()`, `lastCommandFailed()` |
| Diagnostics | `getLinkState()`, `getErrorCount()` |

---

## Platform Verification

Measured with `examples/01_basic`.

| Platform | RAM used | Flash used |
|----------|----------|------------|
| Arduino Mega 2560 | 475 B (5.8 %) | 5 086 B (2.0 %) |
| Arduino Uno | 435 B (21.2 %) | 6 000 B (18.6 %) |
| ESP32 | 21 616 B (6.6 %) | 269 697 B (20.6 %) |
| ESP8266 (D1 mini) | 28 220 B (34.4 %) | 268 175 B (25.7 %) |
| STM32 (Nucleo F411RE) | 1 524 B (1.2 %) | 12 624 B (2.4 %) |

All five build with 0 warnings. The numbers are the whole sketch, including the Arduino core.
Hardware-tested on an Arduino Mega 2560 <-> ESP8266 (ESP07) link.

---

## License

| Use | Terms |
|-----|-------|
| Personal, private, educational, hobby | Free — use, copy, modify, distribute |
| Commercial (selling hardware, paid services, OEM, revenue-generating) | Requires separate written agreement — strictly prohibited without it |

Contact for commercial licensing: [kecup@vazac.eu](mailto:kecup@vazac.eu)

---

*APASYNC — APA Devices · [kecup@vazac.eu](mailto:kecup@vazac.eu)*
