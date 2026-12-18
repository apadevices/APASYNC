// APASYNC — Example 01_basic: the smallest working link
//
// Two boards, the SAME sketch on both. Each board sends its uptime to the
// other one and prints what it receives, plus the link state.
//
// How to use:
//   1. Upload this sketch to both boards.
//   2. Wire TX -> RX, RX -> TX, GND -> GND (level shifter for 5 V <-> 3.3 V).
//      Which pins: see "Pick the serial port" below.
//   3. Open the Serial Monitor at 115200 baud: "Link: OK" and the other
//      board's uptime should appear.
//
// Why one sketch works on both: send ids and receive ids are separate lists.
// "Send block 0" on one board is "receive block 0" on the other.
//
// For a real project with commands, see 01_core_side and 02_network_side.
//
// Key rules:
//   - call apaLink.update() every loop(); never use delay()
//   - never name the object "link" or "sync": both are system functions on
//     ESP32 and the build fails. We use "apaLink".

#include <APASYNC.h>

// ── The contract: both boards must agree on this ───────────────────────────────
// (In a bigger project this goes into one shared file, see 01_core_side.)
const uint8_t CONTRACT_VERSION = 1;         // change it when the block changes
const uint8_t BLOCK_HELLO      = 0;         // each board sends one, receives one

#pragma pack(push, 1)                       // no hidden padding bytes
struct Hello {
    uint32_t uptimeS;                       // seconds since start; fixed-width type!
};
#pragma pack(pop)
static_assert(sizeof(Hello) == 4, "Hello must be 4 bytes on every MCU");

// ── Pick the serial port for the link ──────────────────────────────────────────
#if defined(ESP8266)
    // ESP8266: Serial1 can only SEND, so the link uses Serial (pins TX/RX).
    // The text then goes out on Serial1 = pin GPIO2 / D4 (USB-serial adapter).
    // Disconnect the other board while you upload: Serial is the upload port.
    #define LINK_PORT   Serial
    #define DEBUG_PORT  Serial1
#elif defined(ESP32)
    #define LINK_PORT   Serial2             // RX GPIO16, TX GPIO17
    #define DEBUG_PORT  Serial
#elif defined(ARDUINO_ARCH_STM32)
    // STM32 (e.g. Nucleo): Serial goes to USB. We open USART1 ourselves.
    HardwareSerial linkSerial(PA10, PA9);   // RX = PA10, TX = PA9
    #define LINK_PORT   linkSerial
    #define DEBUG_PORT  Serial
#elif defined(__AVR__) && !defined(HAVE_HWSERIAL1)
    // Uno / Nano: USB uses the only hardware UART, so we use SoftwareSerial.
    // It needs a low baud rate and cannot receive while it sends; fine for a test.
    #include <SoftwareSerial.h>
    SoftwareSerial linkSerial(10, 11);      // RX = pin 10, TX = pin 11
    #define LINK_PORT   linkSerial
    #define LINK_BAUD   38400
    #define DEBUG_PORT  Serial
#else
    #define LINK_PORT   Serial1             // Mega (pins 18/19) and others: a free hardware UART
    #define DEBUG_PORT  Serial
#endif

#ifndef LINK_BAUD
#define LINK_BAUD   115200                  // both boards must use the same baud rate
#endif

Hello mine;                                 // we write it, APASYNC sends it
Hello theirs;                               // APASYNC writes it when a packet arrives

ApaSync apaLink(LINK_PORT);

void setup() {
    DEBUG_PORT.begin(115200);
    LINK_PORT.begin(LINK_BAUD);             // APASYNC does not start the port: we do

    apaLink.addSendBlock(BLOCK_HELLO, &mine, sizeof(mine));         // before begin()
    apaLink.addReceiveBlock(BLOCK_HELLO, &theirs, sizeof(theirs));
    apaLink.begin(CONTRACT_VERSION);
}

void loop() {
    apaLink.update();                       // every loop(), never blocks

    // We only change our struct. APASYNC sees the change and sends it.
    mine.uptimeS = millis() / 1000;

    if (apaLink.hasNewData(BLOCK_HELLO)) {  // true once per change
        DEBUG_PORT.print(F("Other board uptime: "));
        DEBUG_PORT.print(theirs.uptimeS);
        DEBUG_PORT.println(F(" s"));
    }

    static ApaSyncLinkState lastState = APASYNC_NO_LINK;
    ApaSyncLinkState state = apaLink.getLinkState();
    if (state != lastState) {
        lastState = state;
        DEBUG_PORT.print(F("Link: "));
        DEBUG_PORT.println(state == APASYNC_OK       ? F("OK") :
                           state == APASYNC_LOST     ? F("LOST") :
                           state == APASYNC_MISMATCH ? F("MISMATCH") : F("NO_LINK"));
    }
}
