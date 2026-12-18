/**
 * FakeWire.h — a fake serial cable for the APASYNC PC tests.
 *
 * Two Stream objects (portA, portB) are joined crosswise: what A writes, B reads,
 * and the other way round. Each direction is a Channel.
 *
 * A Channel also:
 *   - cuts the sender's byte stream into packets (start 0xA5, then 7 + len bytes),
 *   - checks every packet against the design (layout, CRC, size, 10 ms gap) and
 *     stores anything wrong in g_wireStats.violations,
 *   - keeps a log of every packet (time, bytes, what happened to it),
 *   - can damage packets on purpose: drop, flip a bit, cut half way, add noise, delay.
 *
 * No real time: a byte is "delivered" with a time stamp, and the receiver can only
 * read it once fakeMillis reached that time.
 */

#ifndef FAKE_WIRE_H
#define FAKE_WIRE_H

#include "Arduino.h"
#include "APASYNC.h"        // protocol constants only (the contract)

#include <cstdio>
#include <deque>
#include <string>
#include <vector>

// ── Reference CRC, written from the design only ──────────────────────────────────
// CRC-16/CCITT-FALSE: poly 0x1021, init 0xFFFF, no reflection, no final XOR.
// Check value: "123456789" -> 0x29B1.
inline uint16_t refCrc16(const uint8_t* data, size_t len) {
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < len; i++) {
        crc ^= static_cast<uint16_t>(data[i]) << 8;
        for (int bit = 0; bit < 8; bit++) {
            crc = (crc & 0x8000) ? static_cast<uint16_t>((crc << 1) ^ 0x1021)
                                 : static_cast<uint16_t>(crc << 1);
        }
    }
    return crc;
}

// true when "now" is at or after "t" (works across the 32-bit millis() wrap).
inline bool timeReached(uint32_t now, uint32_t t) {
    return static_cast<int32_t>(now - t) >= 0;
}

// Summary of every packet checked in every test.
struct WireStats {
    long   packets   = 0;
    size_t maxPacket = 0;
    std::vector<std::string> violations;
};
extern WireStats g_wireStats;

// Kind filters for log queries and faults.
const int KIND_ANY         = -1;       // any packet
const int KIND_ANY_COMMAND = -2;       // any COMMAND packet

// One packet as the sender wrote it (before any damage).
struct Packet {
    uint32_t             t;            // fakeMillis when its last byte was written
    std::vector<uint8_t> bytes;        // start .. crc hi
    std::string          fate;         // "ok", "dropped", "flipped", "cut", "noise+ok", "delayed", "cable cut"

    uint8_t        kind() const    { return bytes[1]; }
    uint8_t        len() const     { return bytes[2]; }
    uint8_t        ver() const     { return bytes[3]; }
    uint8_t        ack() const     { return bytes[4]; }
    const uint8_t* payload() const { return &bytes[5]; }
    bool isCommand() const         { return (kind() & APASYNC_KIND_MASK) == APASYNC_KIND_COMMAND; }

    // COMMAND payload: seq (1) + id (1) + value (int32, little-endian)
    uint8_t cmdSeq() const { return payload()[0]; }
    uint8_t cmdId() const  { return payload()[1]; }
    int32_t cmdValue() const {
        uint32_t v = static_cast<uint32_t>(payload()[2])
                   | static_cast<uint32_t>(payload()[3]) << 8
                   | static_cast<uint32_t>(payload()[4]) << 16
                   | static_cast<uint32_t>(payload()[5]) << 24;
        return static_cast<int32_t>(v);
    }
};

inline bool kindMatches(uint8_t kind, int filter) {
    if (filter == KIND_ANY) return true;
    if (filter == KIND_ANY_COMMAND) return (kind & APASYNC_KIND_MASK) == APASYNC_KIND_COMMAND;
    return kind == static_cast<uint8_t>(filter);
}

// ── One direction of the cable ───────────────────────────────────────────────────

class Channel {
public:
    explicit Channel(const char* name) : _name(name) {}
    Channel(const Channel&) = delete;
    Channel& operator=(const Channel&) = delete;

    // ---- Fault injection: applies to the next packet(s) whose kind matches ----

    void dropNext(int kind, int count = 1)                 { _set(FAULT_DROP, kind, count); }
    void flipNext(int kind, size_t offset, uint8_t mask)   { _set(FAULT_FLIP, kind, 1); _offset = offset; _mask = mask; }
    // deliver only the first keepBytes bytes, then nothing at all for silenceMs
    void cutNext(int kind, size_t keepBytes, uint32_t silenceMs) {
        _set(FAULT_CUT, kind, 1); _offset = keepBytes; _silenceMs = silenceMs;
    }
    void noiseBeforeNext(int kind, const std::vector<uint8_t>& noise) { _set(FAULT_NOISE, kind, 1); _noise = noise; }
    void delayNext(int kind, uint32_t ms)                  { _set(FAULT_DELAY, kind, 1); _silenceMs = ms; }
    bool faultPending() const                              { return _fault != FAULT_NONE; }

    // Bytes on the line right now (e.g. boot garbage), not tied to a packet.
    void injectNoise(const std::vector<uint8_t>& noise)    { _deliver(noise, fakeMillis); }

    // true: the cable is cut in this direction, every packet is lost.
    bool cableCut = false;

    // Receiver's UART buffer size in bytes (0 = unlimited). When full, new bytes are
    // lost, like a real HardwareSerial (AVR: 64 bytes). Lost bytes counted here:
    size_t rxCapacity = 0;
    long   rxOverflow = 0;

    // The sender MCU restarted: forget its half-written packet and the gap rule.
    void senderRestarted() { _frame.clear(); _haveLast = false; }

    // ---- Log of every packet written by the sender ----

    std::vector<Packet> log;
    uint32_t lastDeliveredMs = 0;      // time of the last packet that reached the receiver

    // Packets of a kind written in [from, to] (inclusive).
    std::vector<const Packet*> select(int kind, uint32_t from, uint32_t to) const {
        std::vector<const Packet*> out;
        for (const Packet& p : log) {
            if (kindMatches(p.kind(), kind) && timeReached(p.t, from) && timeReached(to, p.t)) out.push_back(&p);
        }
        return out;
    }
    int count(int kind, uint32_t from, uint32_t to) const { return static_cast<int>(select(kind, from, to).size()); }
    const Packet* last(int kind) const {
        for (size_t i = log.size(); i-- > 0;) {
            if (kindMatches(log[i].kind(), kind)) return &log[i];
        }
        return nullptr;
    }

    // ---- Sender side: called for every byte the library writes ----

    void senderByte(uint8_t c) {
        if (_frame.empty() && c != APASYNC_START_BYTE) {
            _violation("byte 0x%02X written outside a packet", c);
            _deliver(std::vector<uint8_t>(1, c), fakeMillis);
            return;
        }
        _frame.push_back(c);
        if (_frame.size() == 3 && c > APASYNC_MAX_PAYLOAD) {
            _violation("len %u > %u", c, APASYNC_MAX_PAYLOAD);
            _deliver(_frame, fakeMillis);
            _frame.clear();
            return;
        }
        if (_frame.size() >= 3 && _frame.size() == 7u + _frame[2]) _finishPacket();
    }

    // ---- Receiver side ----

    int rxAvailable() const {
        int n = 0;
        for (const RxByte& r : _rx) {
            if (!timeReached(fakeMillis, r.at)) break;
            n++;
        }
        return n;
    }
    int rxPeek() const { return rxAvailable() ? _rx.front().b : -1; }
    int rxRead() {
        if (!rxAvailable()) return -1;
        uint8_t b = _rx.front().b;
        _rx.pop_front();
        return b;
    }

private:
    enum FaultType { FAULT_NONE, FAULT_DROP, FAULT_FLIP, FAULT_CUT, FAULT_NOISE, FAULT_DELAY };
    struct RxByte { uint8_t b; uint32_t at; };

    const char*          _name;
    std::vector<uint8_t> _frame;
    std::deque<RxByte>   _rx;
    bool                 _haveLast = false;
    uint32_t             _lastT    = 0;
    uint32_t             _holdUntil = 0;       // nothing is delivered before this time

    FaultType            _fault = FAULT_NONE;
    int                  _faultKind = KIND_ANY;
    int                  _faultCount = 0;
    size_t               _offset = 0;
    uint8_t              _mask = 0;
    uint32_t             _silenceMs = 0;
    std::vector<uint8_t> _noise;

    void _set(FaultType f, int kind, int count) { _fault = f; _faultKind = kind; _faultCount = count; }

    void _violation(const char* fmt, unsigned a, unsigned b = 0) {
        char msg[160];
        int n = snprintf(msg, sizeof msg, "[%s t=%lu] ", _name, static_cast<unsigned long>(fakeMillis));
        snprintf(msg + n, sizeof msg - n, fmt, a, b);
        g_wireStats.violations.push_back(msg);
    }

    // Queue bytes for the receiver, never earlier than at, never before older bytes (FIFO).
    void _deliver(const std::vector<uint8_t>& bytes, uint32_t at) {
        if (!timeReached(at, _holdUntil)) at = _holdUntil;
        if (!_rx.empty() && !timeReached(at, _rx.back().at)) at = _rx.back().at;
        for (uint8_t b : bytes) {
            if (rxCapacity && _rx.size() >= rxCapacity) { rxOverflow++; continue; }
            _rx.push_back(RxByte{b, at});
        }
        lastDeliveredMs = at;
    }

    // Check one packet against design section 3.
    void _check(const Packet& p) {
        const size_t size = p.bytes.size();
        g_wireStats.packets++;
        if (size > g_wireStats.maxPacket) g_wireStats.maxPacket = size;
        if (size > APASYNC_MAX_PACKET) _violation("packet of %u bytes > 64", static_cast<unsigned>(size));

        const uint8_t len = p.len();
        uint16_t crc  = refCrc16(&p.bytes[1], 4u + len);                          // kind .. payload
        uint16_t sent = static_cast<uint16_t>(p.bytes[5 + len] | (p.bytes[6 + len] << 8));   // lo, hi
        if (crc != sent) _violation("CRC on wire 0x%04X, expected 0x%04X", sent, crc);

        const uint8_t type = p.kind() & APASYNC_KIND_MASK;
        const uint8_t id   = p.kind() & APASYNC_ID_MASK;
        if (type != APASYNC_KIND_STATE && type != APASYNC_KIND_COMMAND) _violation("unknown kind bits 0x%02X", p.kind());
        if (type == APASYNC_KIND_STATE && id == APASYNC_EMPTY_ID && len != 0) _violation("empty packet (id 63) with len %u", len);
        if (type == APASYNC_KIND_COMMAND) {
            if (id != 0) _violation("COMMAND with id bits %u (should be 0)", id);
            if (len != APASYNC_CMD_PAYLOAD) _violation("COMMAND with len %u (should be 6)", len);
            else if (p.cmdSeq() == 0) _violation("COMMAND with seq 0", 0);
        }
        if (_haveLast && p.t - _lastT < APASYNC_PACKET_GAP_MS)
            _violation("two packets only %u ms apart (gap must be >= %u)", p.t - _lastT, APASYNC_PACKET_GAP_MS);
        _haveLast = true;
        _lastT    = p.t;
    }

    void _finishPacket() {
        Packet p;
        p.t     = fakeMillis;
        p.bytes = _frame;
        _frame.clear();
        _check(p);

        bool hit = _fault != FAULT_NONE && kindMatches(p.kind(), _faultKind);
        if (cableCut) {
            p.fate = "cable cut";
        } else if (!hit) {
            p.fate = "ok";
            _deliver(p.bytes, fakeMillis);
        } else {
            std::vector<uint8_t> b = p.bytes;
            switch (_fault) {
            case FAULT_DROP:
                p.fate = "dropped";
                break;
            case FAULT_FLIP:
                p.fate = "flipped";
                if (_offset < b.size()) b[_offset] ^= _mask;
                _deliver(b, fakeMillis);
                break;
            case FAULT_CUT:
                p.fate = "cut";
                if (_offset < b.size()) b.resize(_offset);
                _deliver(b, fakeMillis);
                _holdUntil = fakeMillis + _silenceMs;
                break;
            case FAULT_NOISE:
                p.fate = "noise+ok";
                _deliver(_noise, fakeMillis);
                _deliver(b, fakeMillis);
                break;
            case FAULT_DELAY:
                p.fate = "delayed";
                _deliver(b, fakeMillis + _silenceMs);
                break;
            case FAULT_NONE:
                break;
            }
            if (--_faultCount <= 0) _fault = FAULT_NONE;
        }
        log.push_back(p);
    }
};

// ── A Stream end of the cable ────────────────────────────────────────────────────

class Port : public Stream {
public:
    Port(Channel& out, Channel& in) : _out(out), _in(in) {}
    using Print::write;
    size_t write(uint8_t c) override   { _out.senderByte(c); return 1; }
    int availableForWrite() override   { return APASYNC_MAX_PACKET; }   // bytes leave at once
    int available() override           { return _in.rxAvailable(); }
    int read() override                { return _in.rxRead(); }
    int peek() override                { return _in.rxPeek(); }

private:
    Channel& _out;
    Channel& _in;
};

// The whole cable: portA for side A, portB for side B.
struct FakeWire {
    Channel aToB{"A->B"};
    Channel bToA{"B->A"};
    Port    portA{aToB, bToA};
    Port    portB{bToA, aToB};

    FakeWire() {}
    FakeWire(const FakeWire&) = delete;
    FakeWire& operator=(const FakeWire&) = delete;
};

#endif
