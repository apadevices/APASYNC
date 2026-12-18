/**
 * APASYNC — implementation.
 * Version: 1.0.0
 *
 * Everything here is NON-BLOCKING:
 *   - update() only reads the bytes that are already waiting in the serial buffer,
 *   - it sends at most ONE packet per call, and only after APASYNC_PACKET_GAP_MS,
 *     so the serial send buffer is always empty enough and write() never waits,
 *   - there is no delay() and no loop that waits for anything.
 *
 * Design and reasons: tasks/design-1.0.0.md
 *
 * APADevices (kecup@vazac.eu) — dual license, see LICENSE.
 */

#include "APASYNC.h"
#include <string.h>

// 16-bit time is enough for the short timers (max 65 s) and saves RAM.
// Only the link timer (_lastValidMs) uses full 32-bit millis(): it must stay right
// even if update() was not called for minutes.
// Unsigned subtraction "now - then" stays correct when millis() wraps.
static inline uint16_t nowMs() { return (uint16_t)millis(); }

// The settings for this library build: their NAME is checked at link time (see APASYNC.h).
const uint8_t APASYNC_SETTINGS_CHECK = 0;

// Called by the constructor (in APASYNC.h). Sets every member to a safe start value.
void ApaSync::_init(uint8_t settingsCheck) {
    memset(_blocks, 0, sizeof(_blocks));
    memset(_rxBuf, 0, sizeof(_rxBuf));
    memset(&_flags, 0, sizeof(_flags));
    _blockCount  = 0;
    _nextSend    = 0;
    _rxStep      = RX_HUNT;
    _rxIndex     = 0;
    _rxKind      = 0;
    _rxLen       = 0;
    _rxVer       = 0;
    _rxAck       = 0;
    _rxCrc       = 0;
    _rxByteMs    = 0;
    _checkMs     = 0;
    _heartbeatMs = 0;
    _packetMs    = 0;
    _lastValidMs = 0;
    _cmdMs       = 0;
    _cmdSeq      = 0;
    _cmdId       = 0;
    _cmdValue    = 0;
    _appliedSeq  = 0;
    _peerAck     = 0;
    _handler     = nullptr;
    _version     = 0;
    // settingsCheck is always 0. It is USED here on purpose: an unused value would be
    // optimised away (LTO) together with the link-time settings check in APASYNC.h.
    _errorCount  = settingsCheck;
    _flags.linkState = APASYNC_NO_LINK;
}

// ── Setup ───────────────────────────────────────────────────────────────────────

bool ApaSync::addSendBlock(uint8_t id, const void* data, uint8_t size) {
    // The library only READS a send block; the cast just lets both kinds share one table.
    return _addBlock(id, const_cast<void*>(data), size, APASYNC_MAX_PAYLOAD, false);
}

bool ApaSync::addReceiveBlock(uint8_t id, void* data, uint8_t size) {
    return _addBlock(id, data, size, APASYNC_RX_BUFFER_SIZE, true);
}

bool ApaSync::_addBlock(uint8_t id, void* data, uint8_t size, uint8_t maxSize, bool receive) {
    if (_blockCount >= APASYNC_MAX_BLOCKS) return false;
    if (data == nullptr || size == 0 || size > maxSize) return false;
    if (id > APASYNC_MAX_BLOCK_ID) return false;
    if (_findBlock(id, receive) >= 0) return false;

    Block& b  = _blocks[_blockCount++];
    b.data    = data;
    b.size    = size;
    b.idFlags = id | (receive ? FLAG_RECEIVE : 0);
    // Remember the CRC of what the variable holds now:
    //  send block    -> the next change check compares against it,
    //  receive block -> hasNewData() reports only content that differs from it.
    b.lastCrc = _crcData(0xFFFF, data, size);
    if (!receive) b.idFlags |= FLAG_MARK;           // send it once at the start
    return true;
}

void ApaSync::onCommand(ApaSyncCommandHandler handler) {
    _handler = handler;
}

void ApaSync::begin(uint8_t contractVersion) {
    uint16_t now = nowMs();
    _version     = contractVersion;
    _rxStep      = RX_HUNT;
    _checkMs     = now;
    _heartbeatMs = now;
    _packetMs    = now - APASYNC_PACKET_GAP_MS;     // allow the first packet at once
    _lastValidMs = millis();
    _errorCount  = 0;

    uint8_t sendBlocks = 0;
    for (uint8_t i = 0; i < _blockCount; i++) {
        if (!(_blocks[i].idFlags & FLAG_RECEIVE)) {
            _blocks[i].idFlags |= FLAG_MARK;        // announce all our data right away
            sendBlocks++;
        }
    }

    _flags.linkState  = APASYNC_NO_LINK;
    _flags.cmdPending = 0;
    _flags.cmdDue     = 0;
    _flags.cmdFailed  = 0;
    _flags.ackDue     = 0;
    _flags.aliveDue   = (sendBlocks == 0);          // nothing to send? say "hello" anyway
    _flags.begun      = 1;
}

// ── Running ─────────────────────────────────────────────────────────────────────

void ApaSync::update() {
    if (!_flags.begun) return;

    _readPort();                                    // 1. take in what has arrived
    _updateLinkState();                             // 2. silence too long? -> LOST

    uint16_t now = nowMs();

    if ((uint16_t)(now - _checkMs) >= APASYNC_CHECK_MS) {           // 3. changed data?
        _checkMs = now;
        _checkChanges();
    }

    if ((uint16_t)(now - _heartbeatMs) >= APASYNC_HEARTBEAT_MS) {   // 4. heartbeat
        _heartbeatMs = now;
        bool anySend = false;
        for (uint8_t i = 0; i < _blockCount; i++) {
            if (!(_blocks[i].idFlags & FLAG_RECEIVE)) {
                _blocks[i].idFlags |= FLAG_MARK;
                anySend = true;
            }
        }
        if (!anySend) _flags.aliveDue = 1;
    }

    if (_flags.cmdPending && (uint16_t)(now - _cmdMs) >= APASYNC_CMD_RETRY_MS) {
        _flags.cmdDue = 1;                          // 5. no confirmation yet -> again
    }

    _sendNext();                                    // 6. at most one packet
}

bool ApaSync::hasNewData(uint8_t id) {
    int8_t i = _findBlock(id, true);
    if (i < 0) return false;
    if (!(_blocks[i].idFlags & FLAG_MARK)) return false;
    _blocks[i].idFlags &= (uint8_t)~FLAG_MARK;
    return true;
}

bool ApaSync::sendCommand(uint8_t id, int32_t value) {
    if (_flags.linkState != APASYNC_OK) return false;
    if (_flags.cmdPending) return false;

    // Next number = the last one the other side carried out + 1 (never 0).
    // This stays right even after either MCU restarted: the other side's "ack"
    // always tells us where it is.
    _cmdSeq = (uint8_t)(_peerAck + 1);
    if (_cmdSeq == 0) _cmdSeq = 1;
    _cmdId    = id;
    _cmdValue = value;

    _flags.cmdPending = 1;
    _flags.cmdDue     = 1;                          // send at the next free slot
    _flags.cmdFailed  = 0;
    return true;
}

bool ApaSync::isCommandPending() const {
    return _flags.cmdPending;
}

bool ApaSync::lastCommandFailed() const {
    return _flags.cmdFailed;
}

ApaSyncLinkState ApaSync::getLinkState() const {
    return (ApaSyncLinkState)_flags.linkState;
}

uint16_t ApaSync::getErrorCount() const {
    return _errorCount;
}

// ── Receiving ───────────────────────────────────────────────────────────────────

void ApaSync::_readPort() {
    uint16_t now = nowMs();

    if (_port.available() <= 0) {
        // Nothing waiting. If we are in the middle of a packet and no byte came
        // for a while although we keep looking, the rest of it was lost: forget it,
        // so it can't eat the next packet.
        // (Judged only here, with an EMPTY buffer: a slow loop() that finds the rest
        // of a good packet already waiting must never throw that packet away.)
        if (_rxStep != RX_HUNT && (uint16_t)(now - _rxByteMs) > APASYNC_BYTE_TIMEOUT_MS) {
            _rxStep = RX_HUNT;
            if (_errorCount < 0xFFFF) _errorCount++;
        }
        return;
    }

    // Only bytes already in the buffer: this loop never waits.
    while (_port.available() > 0) {
        int c = _port.read();
        if (c < 0) break;
        _rxByte((uint8_t)c, now);
    }
}

void ApaSync::_rxByte(uint8_t c, uint16_t now) {
    _rxByteMs = now;

    switch (_rxStep) {
        case RX_HUNT:                               // skip everything until a start byte
            if (c == APASYNC_START_BYTE) {
                _rxCrc  = 0xFFFF;
                _rxStep = RX_KIND;
            }
            break;

        case RX_KIND:
            _rxKind = c;
            _rxCrc  = _crcByte(_rxCrc, c);
            _rxStep = RX_LEN;
            break;

        case RX_LEN:
            if (c > APASYNC_MAX_PAYLOAD) {          // impossible length: it was noise
                if (_errorCount < 0xFFFF) _errorCount++;
                _rxStep = RX_HUNT;
                break;
            }
            _rxLen  = c;
            _rxCrc  = _crcByte(_rxCrc, c);
            _rxStep = RX_VER;
            break;

        case RX_VER:
            _rxVer  = c;
            _rxCrc  = _crcByte(_rxCrc, c);
            _rxStep = RX_ACK;
            break;

        case RX_ACK:
            _rxAck   = c;
            _rxCrc   = _crcByte(_rxCrc, c);
            _rxIndex = 0;
            _rxStep  = (_rxLen == 0) ? RX_CRC_LO : RX_PAYLOAD;
            break;

        case RX_PAYLOAD:
            // Bytes beyond our buffer still count for the CRC; such a packet is
            // too big for any of our blocks and is rejected in _rxPacketDone().
            if (_rxIndex < APASYNC_RX_BUFFER_SIZE) _rxBuf[_rxIndex] = c;
            _rxIndex++;
            _rxCrc = _crcByte(_rxCrc, c);
            if (_rxIndex >= _rxLen) _rxStep = RX_CRC_LO;
            break;

        case RX_CRC_LO:
            _rxIndex = c;                           // payload is done: keep the low CRC byte here
            _rxStep  = RX_CRC_HI;
            break;

        case RX_CRC_HI:
            _rxStep = RX_HUNT;
            if ((uint16_t)(_rxIndex | ((uint16_t)c << 8)) == _rxCrc) {
                _rxPacketDone();
            } else if (_errorCount < 0xFFFF) {
                _errorCount++;
            }
            break;
    }
}

void ApaSync::_rxPacketDone() {
    // The packet arrived intact. From here on the other side is alive.
    _lastValidMs = millis();

    if (_rxVer != _version) {                       // other contract version
        _setMismatch();
        return;
    }

    uint8_t id = _rxKind & APASYNC_ID_MASK;

    if ((_rxKind & APASYNC_KIND_MASK) == APASYNC_KIND_COMMAND) {
        if (_rxLen != APASYNC_CMD_PAYLOAD) {
            _setMismatch();
            return;
        }
        uint8_t seq = _rxBuf[0];
        if (seq != 0 && seq != _appliedSeq) {       // new command: carry it out once
            _appliedSeq = seq;
            int32_t value = (int32_t)((uint32_t)_rxBuf[2]
                                    | ((uint32_t)_rxBuf[3] << 8)
                                    | ((uint32_t)_rxBuf[4] << 16)
                                    | ((uint32_t)_rxBuf[5] << 24));
            if (_handler != nullptr) _handler(_rxBuf[1], value);
        }
        _flags.ackDue = 1;                          // confirm it (again, if our ack was lost)

    } else if ((_rxKind & APASYNC_KIND_MASK) == APASYNC_KIND_STATE) {
        if (id != APASYNC_EMPTY_ID) {
            int8_t i = _findBlock(id, true);
            if (i >= 0) {
                Block& b = _blocks[i];
                if (_rxLen != b.size) {             // same id, other size: contracts differ
                    _setMismatch();
                    return;
                }
                uint16_t crc = _crcData(0xFFFF, _rxBuf, b.size);
                if (crc != b.lastCrc) {             // real change: copy into the variable
                    memcpy(b.data, _rxBuf, b.size);
                    b.lastCrc  = crc;
                    b.idFlags |= FLAG_MARK;
                }
            }
            // unknown block id: not for us, ignore it (not an error)
        }
    }
    // Other kinds (10, 11) are reserved for later versions: ignored.

    // Every packet carries the other side's "last command I carried out".
    _peerAck = _rxAck;
    if (_flags.cmdPending && _peerAck == _cmdSeq) {
        _flags.cmdPending = 0;
        _flags.cmdDue     = 0;
    }

    if (_flags.linkState != APASYNC_OK) {           // link (back) up: give the other side
        for (uint8_t i = 0; i < _blockCount; i++) { // all our data now, not at the next heartbeat
            if (!(_blocks[i].idFlags & FLAG_RECEIVE)) _blocks[i].idFlags |= FLAG_MARK;
        }
    }
    _flags.linkState = APASYNC_OK;
}

void ApaSync::_updateLinkState() {
    if (_flags.linkState == APASYNC_NO_LINK || _flags.linkState == APASYNC_LOST) return;
    if ((uint32_t)(millis() - _lastValidMs) < APASYNC_LINK_TIMEOUT_MS) return;

    _flags.linkState = APASYNC_LOST;
    _dropCommand();                                 // nobody there to confirm it
}

void ApaSync::_setMismatch() {
    _flags.linkState = APASYNC_MISMATCH;
    _dropCommand();                                 // the other side can't understand it
}

void ApaSync::_dropCommand() {
    if (!_flags.cmdPending) return;
    _flags.cmdPending = 0;
    _flags.cmdDue     = 0;
    _flags.cmdFailed  = 1;
}

// ── Sending ─────────────────────────────────────────────────────────────────────

void ApaSync::_checkChanges() {
    // No copy of the old data: its CRC (2 bytes) is enough to see a change.
    for (uint8_t i = 0; i < _blockCount; i++) {
        Block& b = _blocks[i];
        if (b.idFlags & FLAG_RECEIVE) continue;
        uint16_t crc = _crcData(0xFFFF, b.data, b.size);
        if (crc != b.lastCrc) {
            b.lastCrc  = crc;
            b.idFlags |= FLAG_MARK;
        }
    }
}

void ApaSync::_sendNext() {
    uint16_t now = nowMs();
    if ((uint16_t)(now - _packetMs) < APASYNC_PACKET_GAP_MS) return;   // line still busy

    // 1. Our command first: it is what a person is waiting for.
    if (_flags.cmdDue) {
        uint8_t p[APASYNC_CMD_PAYLOAD];
        uint32_t v = (uint32_t)_cmdValue;
        p[0] = _cmdSeq;
        p[1] = _cmdId;
        p[2] = (uint8_t)v;                          // little-endian, the same on every MCU
        p[3] = (uint8_t)(v >> 8);
        p[4] = (uint8_t)(v >> 16);
        p[5] = (uint8_t)(v >> 24);
        _sendPacket(APASYNC_KIND_COMMAND, p, APASYNC_CMD_PAYLOAD);
        _flags.cmdDue = 0;
        _cmdMs = now;
        return;
    }

    // 2. A marked STATE block, taking turns so one busy block can't starve the others.
    for (uint8_t n = 0; n < _blockCount; n++) {
        uint8_t i = (uint8_t)((_nextSend + n) % _blockCount);
        Block& b = _blocks[i];
        if ((b.idFlags & FLAG_RECEIVE) || !(b.idFlags & FLAG_MARK)) continue;
        _sendPacket(APASYNC_KIND_STATE | (b.idFlags & APASYNC_ID_MASK), b.data, b.size);
        b.idFlags &= (uint8_t)~FLAG_MARK;
        _nextSend = (uint8_t)(i + 1);
        return;
    }

    // 3. Nothing else to say, but an ack or a heartbeat is due: empty packet.
    if (_flags.ackDue || _flags.aliveDue) {
        _sendPacket(APASYNC_KIND_STATE | APASYNC_EMPTY_ID, nullptr, 0);
    }
}

void ApaSync::_sendPacket(uint8_t kind, const void* payload, uint8_t len) {
    // Header and CRC are built here; the payload is written straight from
    // the caller's variable — no copy of your data.
    uint8_t head[APASYNC_HEADER_SIZE] = { APASYNC_START_BYTE, kind, len, _version, _appliedSeq };

    uint16_t crc = _crcData(0xFFFF, head + 1, APASYNC_HEADER_SIZE - 1);   // start byte not in CRC
    crc = _crcData(crc, payload, len);

    _port.write(head, APASYNC_HEADER_SIZE);
    if (len > 0) _port.write((const uint8_t*)payload, len);
    uint8_t tail[APASYNC_CRC_SIZE] = { (uint8_t)crc, (uint8_t)(crc >> 8) };
    _port.write(tail, APASYNC_CRC_SIZE);

    _packetMs = nowMs();
    _flags.ackDue   = 0;                            // every packet carries our ack
    _flags.aliveDue = 0;                            // and proves we are alive
}

// ── Helpers ─────────────────────────────────────────────────────────────────────

int8_t ApaSync::_findBlock(uint8_t id, bool receive) const {
    for (uint8_t i = 0; i < _blockCount; i++) {
        bool isReceive = (_blocks[i].idFlags & FLAG_RECEIVE) != 0;
        if (isReceive == receive && (_blocks[i].idFlags & APASYNC_ID_MASK) == id) return (int8_t)i;
    }
    return -1;
}

// CRC-16/CCITT-FALSE (poly 0x1021, start 0xFFFF), bit by bit: no 512-byte table.
uint16_t ApaSync::_crcByte(uint16_t crc, uint8_t b) {
    crc ^= (uint16_t)b << 8;
    for (uint8_t i = 0; i < 8; i++) {
        crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
    }
    return crc;
}

uint16_t ApaSync::_crcData(uint16_t crc, const void* data, uint8_t len) {
    const uint8_t* p = (const uint8_t*)data;
    for (uint8_t i = 0; i < len; i++) crc = _crcByte(crc, p[i]);
    return crc;
}
