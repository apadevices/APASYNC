// APASYNC — Example 02: network side
//
// The "network" MCU talks to Wi-Fi / an app / the cloud. It does NOT own the
// settings: it only ASKS the core MCU to change them, with sendCommand().
// Load 01_core_side on the other MCU; both use the same contract.h.
//
// What this sketch does:
//   - RECEIVES the live state of the core MCU (BLOCK_LIVE)
//   - SENDS its own small block (BLOCK_NET): Wi-Fi status (simulated here)
//   - every 4 seconds SENDS a command to the core MCU, in this order:
//       LED on -> LED off -> target 27.5 C -> target 99.9 C (refused!) -> again
//   - shows isCommandPending() and lastCommandFailed()
//
// A command does not come back with "yes" or "no". The core MCU decides, and
// the result shows up in the next LiveBlock: watch "target" in the output.
// The refused 99.9 C never appears there.
//
// Wiring: TX of this board -> RX of the other, RX -> TX, and GND -> GND.
// 5 V board <-> 3.3 V board: use a level shifter (see README.md).
// ESP8266: the link uses UART0 (the programming port). Disconnect the core MCU
// while you upload this sketch.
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
    // sends (some packets are lost; APASYNC repairs that).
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

// ── The data ───────────────────────────────────────────────────────────────────
LiveBlock live;                             // APASYNC WRITES this when a packet arrives
NetBlock  net;                              // we WRITE this, APASYNC sends it

ApaSync apaLink(LINK_PORT);

// ── The demo command list ──────────────────────────────────────────────────────
// In a real project a command comes from the app (a button, a slider).
struct DemoCommand {
    uint8_t id;
    int32_t value;
};

const DemoCommand demoCommands[] = {
    { CMD_SET_LED,    1   },                // LED on
    { CMD_SET_LED,    0   },                // LED off
    { CMD_SET_TARGET, 275 },                // 27.5 C - allowed
    { CMD_SET_TARGET, 999 },                // 99.9 C - the core MCU refuses it
};
const uint8_t DEMO_COUNT = sizeof(demoCommands) / sizeof(demoCommands[0]);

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

    net.wifiOk = 0;
    net.rssi   = -70;

    // Register the blocks BEFORE begin(). Note the mirror image of the core
    // side: what the core SENDS, we RECEIVE, and the other way round.
    if (!apaLink.addReceiveBlock(BLOCK_LIVE, &live, sizeof(live))) {
        DEBUG_PORT.println(F("addReceiveBlock failed"));
    }
    if (!apaLink.addSendBlock(BLOCK_NET, &net, sizeof(net))) {
        DEBUG_PORT.println(F("addSendBlock failed"));
    }
    // No onCommand() here: in this example only the network MCU sends commands.
    apaLink.begin(CONTRACT_VERSION);

    DEBUG_PORT.println(F("APASYNC network side started"));
}

void loop() {
    // Reads incoming bytes, sends what changed, resends what is waiting.
    // It never blocks - but it must be called often, so no delay() anywhere.
    apaLink.update();

    // ── Simulated Wi-Fi: connected for 20 s, down for 10 s, ... ────────────────
    // Replace with e.g. (WiFi.status() == WL_CONNECTED) and WiFi.RSSI().
    // We only change the struct; APASYNC sends it when it changed.
    uint32_t seconds = millis() / 1000;
    net.wifiOk = (seconds % 30) < 20 ? 1 : 0;
    net.rssi   = net.wifiOk ? -60 : -90;

    // ── New live data from the core MCU? ───────────────────────────────────────
    if (apaLink.hasNewData(BLOCK_LIVE)) {
        // Scaled integers back to decimals: 235 / 10.0 = 23.5
        DEBUG_PORT.print(F("Core MCU: temp "));
        DEBUG_PORT.print(live.temperature10 / 10.0f, 1);
        DEBUG_PORT.print(F(" C, target "));
        DEBUG_PORT.print(live.target10 / 10.0f, 1);
        DEBUG_PORT.print(F(" C, LED "));
        DEBUG_PORT.print(live.ledOn ? F("on") : F("off"));
        DEBUG_PORT.print(F(", uptime "));
        DEBUG_PORT.print(live.uptimeS);
        DEBUG_PORT.println(F(" s"));
    }

    // ── Every 4 seconds: send the next demo command ────────────────────────────
    static uint32_t lastCommandMs = 0;
    static uint8_t  next = 0;
    if (millis() - lastCommandMs >= 4000) {
        lastCommandMs = millis();

        // sendCommand() returns false if the previous command still waits for
        // its confirmation, or if the link is not OK. Then we simply try again
        // next time - the command is NOT queued.
        if (apaLink.sendCommand(demoCommands[next].id, demoCommands[next].value)) {
            DEBUG_PORT.print(F("Sent command "));
            DEBUG_PORT.print(demoCommands[next].id);
            DEBUG_PORT.print(F(" value "));
            DEBUG_PORT.println(demoCommands[next].value);
            next = (next + 1) % DEMO_COUNT;
        } else if (apaLink.isCommandPending()) {
            DEBUG_PORT.println(F("Not sent: the last command still waits"));
        } else {
            DEBUG_PORT.println(F("Not sent: link is not OK"));
        }
    }

    // ── Did the waiting command finish? ────────────────────────────────────────
    // isCommandPending() goes from true to false when the core MCU confirmed
    // the command, or when it was dropped (link LOST, or MISMATCH = other firmware).
    // lastCommandFailed() tells which of the two happened.
    static bool wasPending = false;
    bool pending = apaLink.isCommandPending();
    if (wasPending && !pending) {
        if (apaLink.lastCommandFailed()) {
            // Dropped does not prove "not done": the core MCU may have done it
            // and only the confirmation got lost. Look at the next LiveBlock.
            DEBUG_PORT.println(F("Command FAILED (link lost or mismatch) - check the core state"));
        } else {
            DEBUG_PORT.println(F("Command confirmed by the core MCU"));
        }
    }
    wasPending = pending;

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
