# APASYNC — API Reference

**Version 1.0.0** · [GitHub](https://github.com/apadevices/APASYNC)

---

## Quick start

```cpp
#include <APASYNC.h>
#include "contract.h"                 // blocks, ids, CONTRACT_VERSION — same file on both MCUs

LiveBlock live;                       // this side writes it, APASYNC sends it
NetBlock  net;                        // APASYNC writes it when a packet arrives
ApaSync   apaLink(Serial1);           // any Stream; never name it "link" or "sync"

void handleCommand(uint8_t id, int32_t value) {
    // check the value, accept or refuse it
}

void setup() {
    Serial1.begin(115200);                                  // start the port yourself
    apaLink.addSendBlock(BLOCK_LIVE, &live, sizeof(live));
    apaLink.addReceiveBlock(BLOCK_NET, &net, sizeof(net));
    apaLink.onCommand(handleCommand);
    apaLink.begin(CONTRACT_VERSION);
}

void loop() {
    apaLink.update();                                       // every loop() — never use delay()
    if (apaLink.hasNewData(BLOCK_NET)) { /* net changed */ }
}
```

---

## Setup order

Always follow this order in `setup()`:

| Step | Call | Why |
|------|------|-----|
| 1 | `Serial1.begin(115200)` | APASYNC does not start the port — the sketch does |
| 2 | `apaLink.addSendBlock(...)` | Registers the blocks this side writes |
| 3 | `apaLink.addReceiveBlock(...)` | Registers the blocks this side receives |
| 4 | `apaLink.onCommand(handler)` | Optional — only if this side receives commands |
| 5 | `apaLink.begin(CONTRACT_VERSION)` | Starts the link; all send blocks are sent right away |

Then call `apaLink.update()` in every `loop()`.

---

## Constructor

### `ApaSync(Stream& port)`
```cpp
explicit ApaSync(Stream& port);
```
Creates the link on a serial port. `port` can be any `Stream`: `Serial`, `Serial1`, `Serial2`, a `SoftwareSerial` object, ...

The constructor does not start the port. Call `port.begin(baud)` yourself in `setup()`. Both MCUs must use the same baud rate.

```cpp
ApaSync apaLink(Serial1);
```

> **Name the object `apaLink` (or anything else), never `link` or `sync`.** Both are system functions on ESP32; the build fails with `redeclared as different kind of symbol`.

---

## Setup methods

### `addSendBlock()`
```cpp
bool addSendBlock(uint8_t id, const void* data, uint8_t size);
```
Registers a block (a variable, usually a struct) that **this side writes** and APASYNC sends. Call before `begin()`.

| Parameter | Type | Description |
|-----------|------|-------------|
| `id` | uint8_t | Block id, 0–62. The other side uses the same id in `addReceiveBlock()` |
| `data` | const void* | Address of your variable: `&live` |
| `size` | uint8_t | Its size: `sizeof(live)`, 1–57 bytes |

**Returns** `false` if the block table is full (`APASYNC_MAX_BLOCKS`), `size` is 0 or more than 57, `id` is more than 62, or `id` is already used by another send block.

You never call "send". Change the variable; APASYNC checks every `APASYNC_CHECK_MS` (200 ms) if it changed and sends it. Every send block is also sent every `APASYNC_HEARTBEAT_MS` (5 s), changed or not. APASYNC keeps no copy of your data — only a 2-byte CRC of what it sent last.

```cpp
if (!apaLink.addSendBlock(BLOCK_LIVE, &live, sizeof(live))) {
    Serial.println(F("addSendBlock failed"));
}
```

---

### `addReceiveBlock()`
```cpp
bool addReceiveBlock(uint8_t id, void* data, uint8_t size);
```
Registers a block that **this side receives**. APASYNC writes the received bytes into your variable. Call before `begin()`.

| Parameter | Type | Description |
|-----------|------|-------------|
| `id` | uint8_t | Block id, 0–62. Must match the **other** side's send block id |
| `data` | void* | Address of your variable: `&net` |
| `size` | uint8_t | Its size: `sizeof(net)`. Must not be more than `APASYNC_RX_BUFFER_SIZE` |

**Returns** `false` if the block table is full, `size` is 0 or more than `APASYNC_RX_BUFFER_SIZE`, `id` is more than 62, or `id` is already used by another receive block.

Send ids and receive ids are separate lists. Both MCUs may number their own send blocks from 0. A side may even send block 0 and receive block 0 (see `examples/01_basic`).

Your variable is written only after the whole packet passed the CRC check, and only from inside `update()`. You never see half a packet.

```cpp
apaLink.addReceiveBlock(BLOCK_NET, &net, sizeof(net));
```

---

### `onCommand()`
```cpp
void onCommand(ApaSyncCommandHandler handler);
// typedef void (*ApaSyncCommandHandler)(uint8_t id, int32_t value);
```
Sets the function that is called once for every command the other side sends. Optional. It is called from inside `update()`.

The handler is called even if your sketch then refuses the value. The command was delivered; your sketch decided not to use it. Make the result visible in your STATE so the other side can see it.

A side without a handler still confirms received commands, so the sender does not resend forever.

```cpp
void handleCommand(uint8_t id, int32_t value) {
    if (id == CMD_SET_TARGET && value >= 150 && value <= 350) {
        live.target10 = (int16_t)value;      // accepted
    }                                        // otherwise: refused, nothing changes
}

apaLink.onCommand(handleCommand);
```

---

### `begin()`
```cpp
void begin(uint8_t contractVersion);
```
Starts the link. Call once, after the `add...Block()` calls.

| Parameter | Type | Description |
|-----------|------|-------------|
| `contractVersion` | uint8_t | Your contract version. Both sides must use the same number. Change it whenever a block or command changes |

- The link state starts as `APASYNC_NO_LINK`.
- All send blocks are sent right away (one packet per `update()`).
- If this side has no send blocks, it still sends a small empty "alive" packet at every heartbeat, so the other side sees the link.

```cpp
apaLink.begin(CONTRACT_VERSION);
```

---

## Running

### `update()`
```cpp
void update();
```
Does all the work. **Call it in every `loop()`.** It never blocks. It does nothing before `begin()`.

Each `update()` call:
1. Reads all bytes that are already waiting on the port (it never waits for more)
2. Sets the link to `LOST` if no valid packet arrived for `APASYNC_LINK_TIMEOUT_MS`
3. Every `APASYNC_CHECK_MS`: checks the send blocks for a change
4. Every `APASYNC_HEARTBEAT_MS`: marks every send block to be sent
5. Every `APASYNC_CMD_RETRY_MS`: marks a waiting command to be sent again
6. Sends **at most one** packet, and only if `APASYNC_PACKET_GAP_MS` passed since the last one

Keep each `loop()` pass short, so the serial receive buffer (64 bytes on AVR) never overflows. A slow `loop()` does not lose packets by itself: a half packet is only forgotten when `update()` finds the receive buffer empty and no byte came for `APASYNC_BYTE_TIMEOUT_MS`.

---

### `hasNewData()`
```cpp
bool hasNewData(uint8_t id);
```
**Returns** `true` once after receive block `id` got new content. The call clears the flag, so the next call returns `false` until the content changes again.

"New" means different from what the variable held before. A heartbeat with the same content does not count. The first packet also does not count if it holds exactly what your variable already held when you called `addReceiveBlock()` (for example all zeros).

Returns `false` for an id that is not a receive block.

```cpp
if (apaLink.hasNewData(BLOCK_NET)) {
    Serial.println(net.wifiOk ? F("Wi-Fi OK") : F("Wi-Fi down"));
}
```

---

## Commands

### `sendCommand()`
```cpp
bool sendCommand(uint8_t id, int32_t value);
```
Asks the other side to do something **once**.

| Parameter | Type | Description |
|-----------|------|-------------|
| `id` | uint8_t | Your command id (from the contract file) |
| `value` | int32_t | Any value. For decimals use scaled integers: 27.5 → `275` |

**Returns** `false` if a command is still waiting for its confirmation, or if the link is not `APASYNC_OK`. The command is then **not** stored — try again later.

Only one command can wait at a time. It is sent at once and then again every `APASYNC_CMD_RETRY_MS` (500 ms) until the other side confirms it. The other side carries it out exactly once, even if it receives it several times.

```cpp
if (!apaLink.sendCommand(CMD_SET_TARGET, 275)) {
    // busy or link not OK: try again later
}
```

---

### `isCommandPending()`
```cpp
bool isCommandPending() const;
```
**Returns** `true` while the last command waits for its confirmation. It becomes `false` when the other side confirmed it, or when it was dropped because the link went `LOST`.

---

### `lastCommandFailed()`
```cpp
bool lastCommandFailed() const;
```
**Returns** `true` if the last command was dropped because the link went `LOST` while it waited. Cleared by the next successful `sendCommand()`.

"Failed" means "not confirmed". The other side may still have carried it out and only the confirmation got lost. Check the other side's STATE to be sure.

```cpp
static bool wasPending = false;
bool pending = apaLink.isCommandPending();
if (wasPending && !pending) {
    Serial.println(apaLink.lastCommandFailed() ? F("command failed") : F("command confirmed"));
}
wasPending = pending;
```

---

## Diagnostics

### `getLinkState()`
```cpp
ApaSyncLinkState getLinkState() const;
```
**Returns** the current link state (see the enum below).

```cpp
if (apaLink.getLinkState() != APASYNC_OK) {
    // show "no connection" on the display
}
```

---

### `getErrorCount()`
```cpp
uint16_t getErrorCount() const;
```
**Returns** the number of bad packets since `begin()`: wrong CRC, or a packet that stopped half way. Stops at 65535.

Noise between packets (for example the ESP8266 boot text) is skipped and does not count. A few errors after a restart are normal. A count that keeps rising points to wiring, baud rate or a slow `loop()`.

---

## Enum `ApaSyncLinkState`

```cpp
enum ApaSyncLinkState : uint8_t {
    APASYNC_NO_LINK  = 0,
    APASYNC_OK       = 1,
    APASYNC_LOST     = 2,
    APASYNC_MISMATCH = 3
};
```

| Value | Meaning |
|-------|---------|
| `APASYNC_NO_LINK` | Nothing valid heard since `begin()` |
| `APASYNC_OK` | A valid packet arrived within `APASYNC_LINK_TIMEOUT_MS` |
| `APASYNC_LOST` | Was OK (or MISMATCH), then silence for `APASYNC_LINK_TIMEOUT_MS`. A waiting command is dropped. Heals by itself on the next valid packet |
| `APASYNC_MISMATCH` | The other side sends another contract version, or a known block id with another size. Its data is ignored. Update one firmware |

---

## Configuration constants

All of these are `#ifndef` defaults. Change them with `build_flags` in `platformio.ini`:

```ini
build_flags =
    -DAPASYNC_MAX_BLOCKS=3
    -DAPASYNC_RX_BUFFER_SIZE=8
```

> **Do not `#define` them in your sketch before `#include <APASYNC.h>`.** The library `.cpp` file is compiled separately and never sees the sketch's `#define`. For `APASYNC_MAX_BLOCKS` and `APASYNC_RX_BUFFER_SIZE` the sketch and the library would then disagree about the size of the object. APASYNC catches this: the build stops with a link error like `undefined reference to 'apasync_settings_2_57'` (2 blocks and a 57-byte buffer in the sketch, other values in the library). In the Arduino IDE there is no simple way to set build flags — keep the defaults there.

### Capacity

| Constant | Default | Range | Description |
|----------|---------|-------|-------------|
| `APASYNC_MAX_BLOCKS` | 4 | 1–16 | Send + receive blocks together. 6 bytes RAM each on AVR |
| `APASYNC_RX_BUFFER_SIZE` | 57 | 6–57 | Must hold your biggest **receive** block. Lower it to save RAM |

### Timing (milliseconds, max 65535)

| Constant | Default | Description |
|----------|---------|-------------|
| `APASYNC_CHECK_MS` | 200 | How often send blocks are checked for a change |
| `APASYNC_HEARTBEAT_MS` | 5000 | Every send block is sent at least this often |
| `APASYNC_LINK_TIMEOUT_MS` | 15000 | No valid packet this long → `LOST`. Must be longer than the heartbeat |
| `APASYNC_CMD_RETRY_MS` | 500 | A waiting command is sent again this often |
| `APASYNC_BYTE_TIMEOUT_MS` | 5 | A packet that stops half way is forgotten after this (judged only while the receive buffer is empty). Must be shorter than `APASYNC_PACKET_GAP_MS` |
| `APASYNC_PACKET_GAP_MS` | 10 | Minimum gap between two packets. Must be at least the time of one 64-byte packet on the wire: `64 × 10 / baud` (5.6 ms at 115200) |

The library checks some of these at build time (`static_assert`): block count 1–16, buffer 6–57, heartbeat and link timeout at most 65535, link timeout longer than heartbeat, byte timeout shorter than packet gap.

Simplest: use the same timing values on both MCUs. Different values work as long as each side's `APASYNC_LINK_TIMEOUT_MS` is longer than the OTHER side's `APASYNC_HEARTBEAT_MS` (better: at least 3 times longer, so one lost packet is not a lost link).

### Protocol constants (fixed — do not change)

| Constant | Value | Meaning |
|----------|-------|---------|
| `APASYNC_LIB_VERSION` | `"1.0.0"` | Library version string |
| `APASYNC_START_BYTE` | `0xA5` | First byte of every packet |
| `APASYNC_HEADER_SIZE` | 5 | start, kind, len, ver, ack |
| `APASYNC_CRC_SIZE` | 2 | CRC-16/CCITT-FALSE |
| `APASYNC_MAX_PACKET` | 64 | Biggest packet |
| `APASYNC_MAX_PAYLOAD` | 57 | Biggest block |
| `APASYNC_MAX_BLOCK_ID` | 62 | Block ids 0–62 are yours |
| `APASYNC_EMPTY_ID` | 63 | Reserved: empty "alive + ack" packet |
| `APASYNC_CMD_PAYLOAD` | 6 | Command payload: seq (1) + id (1) + value (4) |

---

## Known limits

- **A receiver restart may repeat a command.** If the receiving MCU restarts after it carried out a command but before its confirmation went out, the sender sends the command again and it is carried out a second time. This is fine for "set value" commands. Make action commands safe to repeat (for example "start" while already running = do nothing).
- **The link shows `LOST` while the other MCU is blocked.** If the other side does not call `update()` for longer than `APASYNC_LINK_TIMEOUT_MS` (15 s) — a long calibration, a blocking Wi-Fi connect — the link goes `LOST`. A waiting command is dropped and reported as failed. The link heals by itself on the next valid packet. The same holds if YOUR side was blocked: the link timer is 32-bit, so the state is right even after minutes without `update()`.
- **`MISMATCH` drops a waiting command.** The other side can't understand it; `lastCommandFailed()` turns true.
- **Timing constants are at most 65535 ms** (about 65 s): the internal timers are 16-bit, except the 32-bit link timer.
- **Max 57 bytes per block.** Bigger data: split it into several blocks.
- **Slow receiver with a small serial buffer.** At a heartbeat all send blocks go out 10 ms apart. A receiver with a 64-byte serial buffer (AVR) whose `loop()` takes longer than that can overflow when it RECEIVES big blocks (together more than ~60 bytes): packets are lost until a later heartbeat (seen in the PC test: about 7 s). Fix: keep the blocks an AVR receives small, or keep its `loop()` fast. Sending big blocks FROM an AVR to an ESP (256-byte buffer) is fine.
- **Block id 63 is reserved.** Your ids are 0–62.
- **One command at a time** per side. `sendCommand()` returns `false` while one is waiting; there is no queue.
- **CRC-based change detection.** A change is seen when the CRC of the block changes. Two different contents with the same CRC (about 1 in 65536) would not be sent as a change — the next heartbeat sends them anyway.

---

## RAM cost

APASYNC keeps no copy of your data. Its RAM is the object itself.

| Part | Bytes (AVR) |
|------|-------------|
| Stream reference | 2 |
| Block table: `APASYNC_MAX_BLOCKS` × 6 (pointer 2, size 1, id/flags 1, last CRC 2) | 24 (4 blocks) |
| Block count, round-robin send index | 2 |
| Receive buffer: `APASYNC_RX_BUFFER_SIZE` | 57 (default) |
| Receiver state (step, index, kind, len, ver, ack, running CRC, last byte time) | ~10 |
| Timers (check, heartbeat, packet gap, last valid packet, command retry) | 10 |
| Command (own seq / id / value, applied seq, peer ack) | 8 |
| Handler pointer, contract version, flags, error counter | ~7 |

**Measured** (`sizeof(ApaSync)` on an Arduino Mega):

| Settings | RAM |
|----------|-----|
| Defaults (4 blocks, 57-byte receive buffer) | 121 bytes |
| `-DAPASYNC_MAX_BLOCKS=3 -DAPASYNC_RX_BUFFER_SIZE=8` | 66 bytes |

On 32-bit MCUs (ESP, STM32) pointers are 4 bytes and alignment adds a few bytes, so the object is somewhat bigger.

The biggest saving is `APASYNC_RX_BUFFER_SIZE`: set it to the size of your biggest **receive** block (minimum 6, for commands).

---

*APASYNC — APA Devices · [kecup@vazac.eu](mailto:kecup@vazac.eu)*
