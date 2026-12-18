// contract.h — the "contract" between the two MCUs of the APASYNC example pair.
//
// Both sketches (01_core_side and 02_network_side) must use EXACTLY this file.
// Arduino examples cannot share a file, so each example folder has its own copy.
// In your own project keep ONE copy and include it from both firmwares
// (see "The contract file" in README.md).
//
// Rules (they make the bytes look the same on AVR, ESP8266, ESP32 and STM32):
//   - only fixed-width types: uint8_t, int16_t, uint32_t, float, char text[N] ...
//     never int, long, double, size_t, pointers or String (their size differs per MCU)
//   - #pragma pack(push, 1) so the compiler adds no hidden padding bytes
//   - static_assert on every block size, so a wrong type fails the BUILD
//   - change CONTRACT_VERSION whenever a block or a command changes

#ifndef APASYNC_EXAMPLE_CONTRACT_H
#define APASYNC_EXAMPLE_CONTRACT_H

#include <stdint.h>

// Both sides send this number. If they differ, the link shows MISMATCH
// and no data is used: you then know one firmware is out of date.
const uint8_t CONTRACT_VERSION = 1;

// ── Block ids (0..62). Each block has ONE writer. ─────────────────────────────
const uint8_t BLOCK_LIVE = 0;           // core MCU -> network MCU
const uint8_t BLOCK_NET  = 1;           // network MCU -> core MCU

// ── Command ids (network MCU asks, core MCU decides) ──────────────────────────
const uint8_t CMD_SET_LED    = 1;       // value: 0 = LED off, 1 = LED on
const uint8_t CMD_SET_TARGET = 2;       // value: target temperature x10 (25.0 C -> 250)

const int32_t TARGET_MIN10 = 150;       // 15.0 C  - the core MCU refuses anything outside
const int32_t TARGET_MAX10 = 350;       // 35.0 C

#pragma pack(push, 1)

// Live state of the core MCU. Decimals are sent as scaled integers:
// 23.5 C is sent as 235. Smaller than float and exact.
struct LiveBlock {
    int16_t  temperature10;             // measured temperature x10
    uint32_t uptimeS;                   // seconds since the core MCU started
    int16_t  target10;                  // current target x10 (set by CMD_SET_TARGET)
    uint8_t  ledOn;                     // 0 or 1 (set by CMD_SET_LED)
};

// Small state block of the network MCU.
struct NetBlock {
    uint8_t  wifiOk;                    // 1 = Wi-Fi connected
    int8_t   rssi;                      // Wi-Fi signal strength in dBm (-90 .. -30)
};

#pragma pack(pop)

static_assert(sizeof(LiveBlock) == 9, "LiveBlock must be 9 bytes on every MCU");
static_assert(sizeof(NetBlock)  == 2, "NetBlock must be 2 bytes on every MCU");

#endif
