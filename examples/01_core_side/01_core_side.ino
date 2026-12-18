// APASYNC — Example 01: core side
//
// The "core" MCU does the real work and owns all settings.
// Load 02_network_side on the other MCU; both use the same contract.h.
//
// What this sketch does:
//   - SENDS its live state (BLOCK_LIVE): temperature, uptime, target, LED
//   - RECEIVES the small block of the network MCU (BLOCK_NET): Wi-Fi status
//   - CARRIES OUT commands from the network MCU (CMD_SET_LED, CMD_SET_TARGET).
//     The core MCU is the boss: it checks every value and refuses bad ones.
//     The network MCU never gets a "yes/no" answer: it simply sees the result
//     in the next LiveBlock it receives.
//   - prints the link state when it changes
//
// Wiring: TX of this board -> RX of the other, RX -> TX, and GND -> GND.
// 5 V board <-> 3.3 V board: use a level shifter (see README.md).
//
// Key rules:
//   - call apaLink.update() every loop(); never use delay()
//   - never name the object "link" or "sync": both are system functions on
//     ESP32 and the build fails. We use "apaLink".

#include <APASYNC.h>
#include "contract.h"

// ── Pick the serial ports ──────────────────────────────────────────────────────
// LINK_PORT  = the wire to the other MCU
// DEBUG_PORT = text for the Serial Monitor (USB)
#if defined(ESP8266)
    // ESP8266: Serial1 can only SEND (pin GPIO2 / D4). So the link uses Serial
    // (pins TX/RX) and the text goes out on GPIO2: connect the RX of a
    // USB-serial adapter to GPIO2 to read it.
    #define LINK_PORT   Serial
    #define DEBUG_PORT  Serial1
#elif defined(ESP32)
    // ESP32: Serial2 (RX GPIO16, TX GPIO17) is free on most boards.
    #define LINK_PORT   Serial2
    #define DEBUG_PORT  Serial
#elif defined(ARDUINO_ARCH_STM32)
    // STM32 (e.g. Nucleo): Serial goes to USB, and Serial1 is not always
    // defined. We open USART1 ourselves.
    HardwareSerial linkSerial(PA10, PA9);   // RX = PA10, TX = PA9
    #define LINK_PORT   linkSerial
    #define DEBUG_PORT  Serial
#elif defined(__AVR__) && !defined(HAVE_HWSERIAL1)
    // Uno / Nano: the only hardware UART is used by USB. SoftwareSerial works
    // for a test, but only at a low baud rate, and it cannot receive while it
    // sends (some packets are lost; APASYNC repairs that). Use a board with a
    // second hardware UART (e.g. a Mega) for real use.
    #include <SoftwareSerial.h>
    SoftwareSerial linkSerial(10, 11);      // RX = pin 10, TX = pin 11
    #define LINK_PORT   linkSerial
    #define LINK_BAUD   38400
    #define DEBUG_PORT  Serial
#else
    // Mega (TX1 = pin 18, RX1 = pin 19) and other boards with a free Serial1.
    #define LINK_PORT   Serial1
    #define DEBUG_PORT  Serial
#endif

#ifndef LINK_BAUD
#define LINK_BAUD   115200                  // both MCUs must use the same baud rate
#endif

#ifndef LED_BUILTIN
#define LED_BUILTIN 13                      // some boards do not define it
#endif

// ── The data ───────────────────────────────────────────────────────────────────
LiveBlock live;                             // we WRITE this, APASYNC sends it
NetBlock  net;                              // APASYNC WRITES this when a packet arrives

ApaSync apaLink(LINK_PORT);

// ── Command handler ────────────────────────────────────────────────────────────
// APASYNC calls this once for every command the network MCU sends (from inside
// apaLink.update()). It is called even if we then refuse the value: the
// command was delivered, we just did not like it.
void handleCommand(uint8_t id, int32_t value) {
    switch (id) {
    case CMD_SET_LED:
        if (value == 0 || value == 1) {
            live.ledOn = (uint8_t)value;    // the change shows up in our STATE
            digitalWrite(LED_BUILTIN, live.ledOn ? HIGH : LOW);
            DEBUG_PORT.print(F("Command: LED "));
            DEBUG_PORT.println(live.ledOn ? F("on") : F("off"));
        } else {
            DEBUG_PORT.print(F("Command: LED value refused: "));
            DEBUG_PORT.println(value);
        }
        break;

    case CMD_SET_TARGET:
        // The range check lives HERE, on the core MCU, because the core MCU
        // owns the setting. A bad value from an app can never get through.
        if (value >= TARGET_MIN10 && value <= TARGET_MAX10) {
            live.target10 = (int16_t)value;
            DEBUG_PORT.print(F("Command: target set to "));
            DEBUG_PORT.println(live.target10);
        } else {
            // We do nothing. live.target10 keeps its old value, so the
            // network MCU sees in the next LiveBlock that nothing changed.
            DEBUG_PORT.print(F("Command: target refused (out of range): "));
            DEBUG_PORT.println(value);
        }
        break;

    default:
        // A command id we do not know (maybe a newer network firmware).
        DEBUG_PORT.print(F("Command: unknown id "));
        DEBUG_PORT.println(id);
        break;
    }
}

// ── Helper: print a link state as text ─────────────────────────────────────────
void printLinkState(ApaSyncLinkState state) {
    switch (state) {
    case APASYNC_NO_LINK:  DEBUG_PORT.println(F("NO_LINK (nothing heard yet)"));        break;
    case APASYNC_OK:       DEBUG_PORT.println(F("OK"));                                 break;
    case APASYNC_LOST:     DEBUG_PORT.println(F("LOST (other MCU silent)"));            break;
    case APASYNC_MISMATCH: DEBUG_PORT.println(F("MISMATCH (update one firmware)"));     break;
    }
}

void setup() {
    DEBUG_PORT.begin(115200);
    LINK_PORT.begin(LINK_BAUD);             // APASYNC does not start the port: we do

    pinMode(LED_BUILTIN, OUTPUT);

    // Start values of our state.
    live.temperature10 = 200;               // 20.0 C
    live.uptimeS       = 0;
    live.target10      = 250;               // 25.0 C
    live.ledOn         = 0;

    // Register the blocks BEFORE begin(). They return false if something is
    // wrong (table full, block too big, id used twice) - worth checking once.
    if (!apaLink.addSendBlock(BLOCK_LIVE, &live, sizeof(live))) {
        DEBUG_PORT.println(F("addSendBlock failed"));
    }
    if (!apaLink.addReceiveBlock(BLOCK_NET, &net, sizeof(net))) {
        DEBUG_PORT.println(F("addReceiveBlock failed"));
    }
    apaLink.onCommand(handleCommand);
    apaLink.begin(CONTRACT_VERSION);

    DEBUG_PORT.println(F("APASYNC core side started"));
}

void loop() {
    // Reads incoming bytes, sends what changed, resends what is waiting.
    // It never blocks - but it must be called often, so no delay() anywhere.
    apaLink.update();

    // ── Our "real work": once a second, update the live state ──────────────────
    // We only change the struct. APASYNC notices the change by itself
    // (it checks every 200 ms) and sends the block. No "send" call needed.
    static uint32_t lastSecond = 0;
    if (millis() - lastSecond >= 1000) {
        lastSecond += 1000;
        live.uptimeS++;

        // Fake temperature that slowly goes up and down between 20.0 and 26.0 C.
        // Replace this with your real sensor reading.
        static int8_t step = 1;
        live.temperature10 += step;
        if (live.temperature10 >= 260 || live.temperature10 <= 200) step = -step;
    }

    // ── New data from the network MCU? ─────────────────────────────────────────
    // true only once per real change, so this prints only when net changed.
    if (apaLink.hasNewData(BLOCK_NET)) {
        DEBUG_PORT.print(F("Network MCU: Wi-Fi "));
        DEBUG_PORT.print(net.wifiOk ? F("OK") : F("down"));
        DEBUG_PORT.print(F(", RSSI "));
        DEBUG_PORT.print(net.rssi);
        DEBUG_PORT.println(F(" dBm"));
    }

    // ── Print the link state when it changes ───────────────────────────────────
    static ApaSyncLinkState lastState = APASYNC_NO_LINK;
    ApaSyncLinkState state = apaLink.getLinkState();
    if (state != lastState) {
        lastState = state;
        DEBUG_PORT.print(F("Link: "));
        printLinkState(state);
        DEBUG_PORT.print(F("  bad packets so far: "));
        DEBUG_PORT.println(apaLink.getErrorCount());
    }
}
