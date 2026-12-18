/**
 * APASYNC — lightweight link between two microcontrollers over one serial line.
 * Version: 1.0.0
 *
 * Typical use: a "core" MCU (does the real work, owns all settings) talks to a
 * "network" MCU (Wi-Fi, app, cloud). Two kinds of messages travel the line:
 *
 *   STATE    "here is how things are now". Each block of data has ONE writer.
 *            Sent when it changed (checked every APASYNC_CHECK_MS) and again
 *            every APASYNC_HEARTBEAT_MS, so a lost packet is fixed by the next one.
 *
 *   COMMAND  "please do this once". Sent again and again until the other side
 *            confirms it, and carried out there exactly once.
 *
 * Packet on the wire (max 64 bytes, so it always fits the serial send buffer):
 *
 *   [0xA5][kind][len][ver][ack][ payload 0..57 bytes ][crc lo][crc hi]
 *
 *   kind  bits 7-6 = STATE (00) or COMMAND (01), bits 5-0 = block id
 *   len   payload length
 *   ver   contract version given to begin(); both sides must use the same one
 *   ack   number of the last COMMAND this side carried out (free confirmation)
 *   crc   CRC-16/CCITT-FALSE over kind..payload
 *
 * No heap, no delay(), no copy of your data. Design: tasks/design-1.0.0.md.
 *
 * APADevices (kecup@vazac.eu) — dual license, see LICENSE.
 */

#ifndef APASYNC_H
#define APASYNC_H

#include <Arduino.h>

#define APASYNC_LIB_VERSION "1.0.0"

// ── Capacity (override in platformio.ini build_flags, e.g. -DAPASYNC_MAX_BLOCKS=3) ──

#ifndef APASYNC_MAX_BLOCKS
#define APASYNC_MAX_BLOCKS      4       // send + receive blocks together; 6 bytes RAM each
#endif

#ifndef APASYNC_RX_BUFFER_SIZE
#define APASYNC_RX_BUFFER_SIZE  57      // must hold your biggest RECEIVE block (min 6, max 57)
#endif

// ── Timing in milliseconds (override in build_flags; max 65535) ─────────────────

#ifndef APASYNC_CHECK_MS
#define APASYNC_CHECK_MS        200     // how often send blocks are checked for a change
#endif

#ifndef APASYNC_HEARTBEAT_MS
#define APASYNC_HEARTBEAT_MS    5000    // every block is sent at least this often
#endif

#ifndef APASYNC_LINK_TIMEOUT_MS
#define APASYNC_LINK_TIMEOUT_MS 15000   // no valid packet this long -> link LOST
#endif

#ifndef APASYNC_CMD_RETRY_MS
#define APASYNC_CMD_RETRY_MS    500     // a waiting command is sent again this often
#endif

#ifndef APASYNC_BYTE_TIMEOUT_MS
#define APASYNC_BYTE_TIMEOUT_MS 5       // a packet that stops half way is forgotten when update()
                                        // finds the receive buffer EMPTY this long after the last
                                        // byte (counts as an error); must be < APASYNC_PACKET_GAP_MS
#endif

#ifndef APASYNC_PACKET_GAP_MS
#define APASYNC_PACKET_GAP_MS   10      // min gap between two packets; must be >= time of one
#endif                                  // 64-byte packet on the wire (5.6 ms at 115200 baud)

// ── Protocol (fixed — both sides must agree, do not change) ─────────────────────

#define APASYNC_START_BYTE      0xA5
#define APASYNC_HEADER_SIZE     5       // start, kind, len, ver, ack
#define APASYNC_CRC_SIZE        2
#define APASYNC_MAX_PACKET      64
#define APASYNC_MAX_PAYLOAD     (APASYNC_MAX_PACKET - APASYNC_HEADER_SIZE - APASYNC_CRC_SIZE)   // 57
#define APASYNC_KIND_STATE      0x00
#define APASYNC_KIND_COMMAND    0x40
#define APASYNC_KIND_MASK       0xC0
#define APASYNC_ID_MASK         0x3F
#define APASYNC_MAX_BLOCK_ID    62      // ids 0..62 are yours
#define APASYNC_EMPTY_ID        63      // reserved: empty STATE packet = "alive" + ack only
#define APASYNC_CMD_PAYLOAD     6       // seq (1) + id (1) + value (4)

static_assert(APASYNC_MAX_BLOCKS >= 1 && APASYNC_MAX_BLOCKS <= 16,
              "APASYNC_MAX_BLOCKS must be 1..16");
static_assert(APASYNC_RX_BUFFER_SIZE >= APASYNC_CMD_PAYLOAD && APASYNC_RX_BUFFER_SIZE <= APASYNC_MAX_PAYLOAD,
              "APASYNC_RX_BUFFER_SIZE must be 6..57");
static_assert(APASYNC_HEARTBEAT_MS <= 65535UL && APASYNC_LINK_TIMEOUT_MS <= 65535UL,
              "APASYNC timing constants must fit 16 bits (max 65535 ms)");
static_assert(APASYNC_BYTE_TIMEOUT_MS < APASYNC_PACKET_GAP_MS,
              "APASYNC_BYTE_TIMEOUT_MS must be shorter than APASYNC_PACKET_GAP_MS");
static_assert(APASYNC_LINK_TIMEOUT_MS > APASYNC_HEARTBEAT_MS,
              "APASYNC_LINK_TIMEOUT_MS must be longer than APASYNC_HEARTBEAT_MS");

// ── Link state ──────────────────────────────────────────────────────────────────

enum ApaSyncLinkState : uint8_t {
    APASYNC_NO_LINK  = 0,   // nothing valid heard since begin()
    APASYNC_OK       = 1,   // a valid packet arrived within APASYNC_LINK_TIMEOUT_MS
    APASYNC_LOST     = 2,   // was OK, then silence (e.g. the other MCU is busy or off)
    APASYNC_MISMATCH = 3    // the other side uses another contract version or block size
};

// ── Same settings in your sketch and in the library? ────────────────────────────
// APASYNC_MAX_BLOCKS and APASYNC_RX_BUFFER_SIZE change the SIZE of the object.
// If a sketch changes them with #define (instead of build_flags), the sketch and
// the library would disagree about that size and silently damage memory.
// So the object asks the library for a symbol whose NAME contains both values.
// Different values -> the build stops with a link error like:
//     undefined reference to `apasync_settings_3_57'
// Fix: set them in platformio.ini build_flags (-DAPASYNC_MAX_BLOCKS=3), never by #define.
#define APASYNC_JOIN2(a, b, c)   a##b##_##c
#define APASYNC_JOIN(a, b, c)    APASYNC_JOIN2(a, b, c)
#define APASYNC_SETTINGS_CHECK   APASYNC_JOIN(apasync_settings_, APASYNC_MAX_BLOCKS, APASYNC_RX_BUFFER_SIZE)
extern const uint8_t APASYNC_SETTINGS_CHECK;

// Your command handler: called once per command the other side sends.
typedef void (*ApaSyncCommandHandler)(uint8_t id, int32_t value);

// ── The class ───────────────────────────────────────────────────────────────────

class ApaSync {
public:
    // port: any Stream (Serial1, SoftwareSerial, ...). Start it yourself with begin(baud).
    explicit ApaSync(Stream& port) : _port(port) { _init(APASYNC_SETTINGS_CHECK); }

    // Register a block this side WRITES and sends. Call before begin().
    // false: table full, size 1..57 not met, id > 62, or id already used for a send block.
    // Send ids and receive ids are separate: both MCUs may number their own send blocks from 0.
    bool addSendBlock(uint8_t id, const void* data, uint8_t size);

    // Register a block this side RECEIVES into. Call before begin().
    // false: table full, size > APASYNC_RX_BUFFER_SIZE, id > 62, or id already used for a receive block.
    // The id must match the OTHER side's send block id.
    bool addReceiveBlock(uint8_t id, void* data, uint8_t size);

    // Optional: function called once for every command received. It runs INSIDE update():
    // keep it short and never call update() from it.
    void onCommand(ApaSyncCommandHandler handler);

    // Start the link. contractVersion: change it whenever a block changes.
    void begin(uint8_t contractVersion);

    // Call every loop(). Reads, checks, sends — never blocks.
    void update();

    // true once after a receive block got NEW content (flag cleared by this call).
    // "New" = different from what the variable holds: a first packet equal to it gives no flag.
    bool hasNewData(uint8_t id);

    // Ask the other side to do something once.
    // false: a command is still waiting, or the link is not OK.
    bool sendCommand(uint8_t id, int32_t value);

    bool isCommandPending() const;              // a command waits for its confirmation
    bool lastCommandFailed() const;             // the last command was dropped (link LOST or MISMATCH)
    ApaSyncLinkState getLinkState() const;
    uint16_t getErrorCount() const;             // bad packets since begin(), stops at 65535

private:
    // One registered block: 6 bytes on AVR.
    struct Block {
        void*    data;          // your variable
        uint8_t  size;          // its size in bytes
        uint8_t  idFlags;       // bits 5-0 id, bit 6 = receive block, bit 7 = "to send" / "new data"
        uint16_t lastCrc;       // CRC of the last content sent / received (change detection)
    };

    static const uint8_t FLAG_RECEIVE = 0x40;
    static const uint8_t FLAG_MARK    = 0x80;   // send block: must be sent; receive block: new data

    // Receiver steps (one byte at a time).
    enum RxStep : uint8_t { RX_HUNT, RX_KIND, RX_LEN, RX_VER, RX_ACK, RX_PAYLOAD, RX_CRC_LO, RX_CRC_HI };

    Stream&  _port;

    Block    _blocks[APASYNC_MAX_BLOCKS];
    uint8_t  _blockCount;
    uint8_t  _nextSend;                 // round-robin start for sending marked blocks

    uint8_t  _rxBuf[APASYNC_RX_BUFFER_SIZE];
    uint8_t  _rxStep;                   // RxStep
    uint8_t  _rxIndex;                  // payload bytes received so far
    uint8_t  _rxKind;
    uint8_t  _rxLen;
    uint8_t  _rxVer;
    uint8_t  _rxAck;
    uint16_t _rxCrc;                    // CRC as computed while bytes arrive
    uint16_t _rxByteMs;                 // time of the last received byte

    uint16_t _checkMs;                  // last change check
    uint16_t _heartbeatMs;              // last heartbeat
    uint16_t _packetMs;                 // last packet sent
    uint32_t _lastValidMs;              // last valid packet received (32-bit: stays right even
                                        // when update() was not called for minutes)
    uint16_t _cmdMs;                    // last time our command was sent

    uint8_t  _cmdSeq;                   // our command: number (0 = none yet)
    uint8_t  _cmdId;                    //              what
    int32_t  _cmdValue;                 //              value
    uint8_t  _appliedSeq;               // last command WE carried out (goes out as "ack")
    uint8_t  _peerAck;                  // last "ack" heard from the other side

    ApaSyncCommandHandler _handler;
    uint8_t  _version;
    uint16_t _errorCount;

    struct {
        uint8_t linkState  : 2;         // ApaSyncLinkState
        uint8_t cmdPending : 1;         // our command waits for confirmation
        uint8_t cmdDue     : 1;         // our command must be (re)sent at the next free slot
        uint8_t cmdFailed  : 1;         // our last command was dropped
        uint8_t ackDue     : 1;         // we carried out a command: tell the other side soon
        uint8_t aliveDue   : 1;         // heartbeat with no send block: send an empty packet
        uint8_t begun      : 1;         // begin() was called
    } _flags;

    void     _init(uint8_t settingsCheck);
    void     _setMismatch();
    void     _dropCommand();
    void     _readPort();
    void     _rxByte(uint8_t c, uint16_t now);
    void     _rxPacketDone();
    void     _checkChanges();
    void     _sendNext();
    void     _sendPacket(uint8_t kind, const void* payload, uint8_t len);
    void     _updateLinkState();
    int8_t   _findBlock(uint8_t id, bool receive) const;
    bool     _addBlock(uint8_t id, void* data, uint8_t size, uint8_t maxSize, bool receive);
    static uint16_t _crcByte(uint16_t crc, uint8_t b);
    static uint16_t _crcData(uint16_t crc, const void* data, uint8_t len);
};

#endif
