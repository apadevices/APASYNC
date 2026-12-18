/**
 * APASYNC PC test suite.
 *
 * Written from tasks/design-1.0.0.md (section 10) and the public header only,
 * so it checks what the design promises, not what the code happens to do.
 *
 * Two ApaSync objects, A (core MCU) and B (network MCU), talk over a FakeWire.
 * Time is fake: step() moves fakeMillis 1 ms forward and calls update() on both.
 *
 *   A sends:    BLOCK_LIVE (40 B), BLOCK_SETTINGS (20 B)   receives: BLOCK_NET (2 B)
 *   B sends:    BLOCK_NET (2 B)                            receives: BLOCK_LIVE, BLOCK_SETTINGS
 *
 * Build and run: bash run.sh   (exit code 0 = all passed)
 */

#include "Arduino.h"
#include "APASYNC.h"
#include "FakeWire.h"

#include <cstdarg>
#include <cstdio>
#include <memory>
#include <utility>
#include <vector>

uint32_t  fakeMillis = 0;
WireStats g_wireStats;

// ── Mini test framework ──────────────────────────────────────────────────────────

static int g_pass = 0;
static int g_fail = 0;

static void group(const char* title) { printf("\n=== %s ===\n", title); }

__attribute__((format(printf, 3, 4)))
static void check(bool ok, int line, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    printf(ok ? "  PASS  " : "  FAIL  ");
    vprintf(fmt, args);
    va_end(args);
    if (!ok) printf("   (test.cpp line %d, t=%lu)", line, static_cast<unsigned long>(fakeMillis));
    printf("\n");
    if (ok) g_pass++; else g_fail++;
}
#define CHECK(cond, ...) check((cond), __LINE__, __VA_ARGS__)

__attribute__((format(printf, 1, 2)))
static void info(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    printf("  info  ");
    vprintf(fmt, args);
    va_end(args);
    printf("\n");
}

// ── The contract shared by both sides (as a user's apasync_contract.h would be) ──

const uint8_t BLOCK_LIVE     = 1;
const uint8_t BLOCK_SETTINGS = 2;
const uint8_t BLOCK_NET      = 10;
const uint8_t KIND_LIVE      = APASYNC_KIND_STATE | BLOCK_LIVE;       // kind byte on the wire
const uint8_t KIND_SETTINGS  = APASYNC_KIND_STATE | BLOCK_SETTINGS;
const uint8_t KIND_NET       = APASYNC_KIND_STATE | BLOCK_NET;
const uint8_t KIND_EMPTY     = APASYNC_KIND_STATE | APASYNC_EMPTY_ID;

#pragma pack(push, 1)
struct LiveBlock {                 // core -> network, changes often
    uint32_t counter;
    int32_t  values[8];
    uint8_t  spare[4];
};
struct SettingsBlock {             // core -> network, changes rarely
    int16_t  setpoint;
    uint8_t  mode;
    char     name[17];
};
struct NetBlock {                  // network -> core
    uint8_t  wifi;
    uint8_t  app;
};
#pragma pack(pop)
static_assert(sizeof(LiveBlock) == 40, "LiveBlock must be 40 bytes");
static_assert(sizeof(SettingsBlock) == 20, "SettingsBlock must be 20 bytes");
static_assert(sizeof(NetBlock) == 2, "NetBlock must be 2 bytes");

// ── Command handlers: record every call ──────────────────────────────────────────

typedef std::vector<std::pair<uint8_t, int32_t>> CmdLog;
static CmdLog g_cmdA;              // commands carried out by A
static CmdLog g_cmdB;              // commands carried out by B
static void onCommandA(uint8_t id, int32_t value) { g_cmdA.push_back(std::make_pair(id, value)); }
static void onCommandB(uint8_t id, int32_t value) { g_cmdB.push_back(std::make_pair(id, value)); }

// Simple repeatable pseudo-random bytes (same every run).
static uint32_t g_seed = 12345;
static uint8_t randomByte() {
    g_seed = g_seed * 1103515245u + 12345u;
    return static_cast<uint8_t>(g_seed >> 16);
}

// ── Test rig: two sides on one fake wire ─────────────────────────────────────────

struct RigOptions {
    uint8_t  verA = 1;
    uint8_t  verB = 1;
    uint8_t  bLiveSize = sizeof(LiveBlock);    // B's idea of the LIVE block size
    bool     bReceivesSettings = true;         // false: SETTINGS is an unknown id for B
    bool     bSends = true;                    // false: B has no send block (listen only)
    uint8_t  bNetSize = sizeof(NetBlock);      // B's idea of the NET block size
    bool     bPowered = true;                  // false: B never runs (no peer)
    uint32_t startMs = 100000;
};

struct Rig {
    RigOptions    opt;
    FakeWire      wire;
    LiveBlock     aLive{}, bLive{};
    SettingsBlock aSet{},  bSet{};
    NetBlock      aNet{},  bNet{};
    std::unique_ptr<ApaSync> A, B;
    bool          setupOk = true;               // every addXxxBlock() returned true

    // B's loop() speed: bPaused = B's update() not called at all (MCU busy);
    // bSlowMax > 0 = B calls update() only every bSlowMin..bSlowMax ms (random).
    bool          bPaused = false;
    uint32_t      bSlowMin = 0, bSlowMax = 0;
    uint32_t      bNextUpdate = 0;

    explicit Rig(const RigOptions& o = RigOptions()) : opt(o) {
        fakeMillis = o.startMs;
        g_cmdA.clear();
        g_cmdB.clear();

        aLive.counter = 1;
        for (int i = 0; i < 8; i++) aLive.values[i] = 1000 * i + 7;
        for (int i = 0; i < 4; i++) aLive.spare[i] = static_cast<uint8_t>(i + 1);
        aSet.setpoint = 724;
        aSet.mode = 2;
        strcpy(aSet.name, "pool");
        if (o.bSends) { bNet.wifi = 1; bNet.app = 3; }

        A.reset(new ApaSync(wire.portA));
        setupOk &= A->addSendBlock(BLOCK_LIVE, &aLive, sizeof(aLive));
        setupOk &= A->addSendBlock(BLOCK_SETTINGS, &aSet, sizeof(aSet));
        setupOk &= A->addReceiveBlock(BLOCK_NET, &aNet, sizeof(aNet));
        A->onCommand(onCommandA);
        A->begin(o.verA);
        startB();
    }

    void startB() {
        B.reset(new ApaSync(wire.portB));
        setupOk &= B->addReceiveBlock(BLOCK_LIVE, &bLive, opt.bLiveSize);
        if (opt.bReceivesSettings) setupOk &= B->addReceiveBlock(BLOCK_SETTINGS, &bSet, sizeof(bSet));
        if (opt.bSends) setupOk &= B->addSendBlock(BLOCK_NET, &bNet, opt.bNetSize);
        B->onCommand(onCommandB);
        B->begin(opt.verB);
    }

    // B's MCU restarts: new object, RAM cleared, same peer, same cable.
    void restartB() {
        wire.bToA.senderRestarted();
        memset(&bLive, 0, sizeof bLive);
        memset(&bSet, 0, sizeof bSet);
        startB();
    }

    void step(uint32_t ms = 1) {
        while (ms--) {
            fakeMillis++;
            A->update();
            if (!opt.bPowered || bPaused) continue;
            if (bSlowMax == 0) {
                B->update();
            } else if (timeReached(fakeMillis, bNextUpdate)) {
                B->update();
                bNextUpdate = fakeMillis + bSlowMin + randomByte() % (bSlowMax - bSlowMin + 1);
            }
        }
    }
    void stepTo(uint32_t t) { while (!timeReached(fakeMillis, t)) step(1); }

    // Run until cond() is true, at most maxMs. elapsed = ms it took.
    template <class F>
    bool runUntil(F cond, uint32_t maxMs, uint32_t* elapsed = nullptr) {
        for (uint32_t i = 0; i <= maxMs; i++) {
            if (cond()) { if (elapsed) *elapsed = i; return true; }
            if (i < maxMs) step(1);
        }
        if (elapsed) *elapsed = maxMs;
        return false;
    }

    bool liveSynced() const { return memcmp(&aLive, &bLive, sizeof aLive) == 0; }
    bool setSynced() const  { return memcmp(&aSet, &bSet, sizeof aSet) == 0; }
    bool netSynced() const  { return memcmp(&aNet, &bNet, sizeof aNet) == 0; }
    bool bothOk() const     { return A->getLinkState() == APASYNC_OK && B->getLinkState() == APASYNC_OK; }

    // Wait until the link is up and all data arrived, then clear the "new data" flags.
    bool settle() {
        bool ok = runUntil([&] { return bothOk() && liveSynced() && setSynced() && netSynced(); },
                           APASYNC_HEARTBEAT_MS + 1000);
        step(50);
        B->hasNewData(BLOCK_LIVE);
        B->hasNewData(BLOCK_SETTINGS);
        A->hasNewData(BLOCK_NET);
        return ok;
    }

    // Send one command from B to A and wait until it is confirmed.
    bool commandBtoA(uint8_t id, int32_t value, uint32_t maxMs = 2000) {
        if (!B->sendCommand(id, value)) return false;
        return runUntil([&] { return !B->isCommandPending(); }, maxMs);
    }
};

static const char* stateName(uint8_t s) {
    switch (s) {
    case APASYNC_NO_LINK:  return "NO_LINK";
    case APASYNC_OK:       return "OK";
    case APASYNC_LOST:     return "LOST";
    case APASYNC_MISMATCH: return "MISMATCH";
    default:               return "?";
    }
}

// ═════════════════════════════════════════════════════════════════════════════════
// 1. State sent on change, not more than every 200 ms; heartbeat every 5 s
// ═════════════════════════════════════════════════════════════════════════════════

static void test1_onChangeAndHeartbeat() {
    group("1. On-change send (rate limited) and heartbeat");
    Rig r;
    CHECK(r.setupOk, "all blocks registered");
    CHECK(r.settle(), "link OK on both sides and all blocks synced within %u ms", APASYNC_HEARTBEAT_MS + 1000);
    info("A=%s B=%s", stateName(r.A->getLinkState()), stateName(r.B->getLinkState()));

    // One change -> arrives within one check period (+ a few packet gaps).
    r.aLive.counter++;
    uint32_t took = 0;
    bool ok = r.runUntil([&] { return r.liveSynced(); }, 1000, &took);
    CHECK(ok && took <= APASYNC_CHECK_MS + 4 * APASYNC_PACKET_GAP_MS,
          "one change arrives within %u ms (took %u ms)", APASYNC_CHECK_MS + 4 * APASYNC_PACKET_GAP_MS, took);
    CHECK(r.B->hasNewData(BLOCK_LIVE), "hasNewData(LIVE) true after the change");
    CHECK(!r.B->hasNewData(BLOCK_LIVE), "hasNewData(LIVE) false on the second call");
    CHECK(!r.B->hasNewData(BLOCK_SETTINGS), "hasNewData(SETTINGS) false (it did not change)");

    // Value changes every 1 ms for 2 s -> at most one packet per 200 ms (+ maybe a heartbeat).
    uint32_t t0 = fakeMillis + 1;
    for (int i = 0; i < 2000; i++) { r.aLive.counter++; r.step(1); }
    int n = r.wire.aToB.count(KIND_LIVE, t0, fakeMillis);
    int maxN = 2000 / APASYNC_CHECK_MS + 2;
    CHECK(n >= 8 && n <= maxN, "value changing every 1 ms for 2 s -> %d LIVE packets (expected 8..%d)", n, maxN);
    std::vector<const Packet*> ps = r.wire.aToB.select(KIND_LIVE, t0, fakeMillis);
    int shortGaps = 0;
    for (size_t i = 1; i < ps.size(); i++) {
        if (ps[i]->t - ps[i - 1]->t < APASYNC_CHECK_MS - APASYNC_PACKET_GAP_MS) shortGaps++;
    }
    CHECK(shortGaps <= 2, "LIVE packets closer than ~%u ms: %d (only a heartbeat may cause these, max 2)",
          APASYNC_CHECK_MS, shortGaps);
    CHECK(r.wire.aToB.count(KIND_SETTINGS, t0, fakeMillis) <= 1, "unchanged SETTINGS not sent during the burst (heartbeat at most)");

    r.step(APASYNC_CHECK_MS + 100);
    CHECK(r.liveSynced(), "after the burst B holds the final value");
    r.B->hasNewData(BLOCK_LIVE);       // clear

    // 20 s with no change: only heartbeats.
    t0 = fakeMillis + 1;
    r.step(20000);
    const uint8_t kinds[2] = {KIND_LIVE, KIND_SETTINGS};
    for (uint8_t kind : kinds) {
        ps = r.wire.aToB.select(kind, t0, fakeMillis);
        bool spacing = true;
        for (size_t i = 1; i < ps.size(); i++) {
            uint32_t d = ps[i]->t - ps[i - 1]->t;
            if (d < APASYNC_HEARTBEAT_MS - 100 || d > APASYNC_HEARTBEAT_MS + 100) spacing = false;
        }
        CHECK(ps.size() >= 3 && ps.size() <= 5, "no change for 20 s: %u heartbeat packets of block %u (expected 3..5)",
              static_cast<unsigned>(ps.size()), kind & APASYNC_ID_MASK);
        CHECK(spacing, "heartbeats of block %u are %u ms (+-100) apart", kind & APASYNC_ID_MASK, APASYNC_HEARTBEAT_MS);
    }
    int netN = r.wire.bToA.count(KIND_NET, t0, fakeMillis);
    CHECK(netN >= 3 && netN <= 5, "B's NET block heartbeats too: %d in 20 s", netN);
    int allA = r.wire.aToB.count(KIND_ANY, t0, fakeMillis);
    CHECK(allA <= 10, "no chatter: A sent %d packets in 20 quiet seconds (max 2 blocks x 5)", allA);
    CHECK(!r.B->hasNewData(BLOCK_LIVE) && !r.B->hasNewData(BLOCK_SETTINGS),
          "heartbeat repeats do NOT raise hasNewData on B");
    CHECK(!r.A->hasNewData(BLOCK_NET), "heartbeat repeats do NOT raise hasNewData on A");

    // A change in the other direction.
    r.bNet.app = 9;
    ok = r.runUntil([&] { return r.netSynced(); }, 1000, &took);
    CHECK(ok && took <= APASYNC_CHECK_MS + 4 * APASYNC_PACKET_GAP_MS, "B -> A change arrives (took %u ms)", took);
    CHECK(r.A->hasNewData(BLOCK_NET) && !r.A->hasNewData(BLOCK_NET), "A: hasNewData(NET) true exactly once");
    CHECK(!r.A->hasNewData(55), "hasNewData() of an unknown id is false");
}

// ═════════════════════════════════════════════════════════════════════════════════
// 2. Lost packet -> fixed by the heartbeat
// ═════════════════════════════════════════════════════════════════════════════════

static void test2_lostPacket() {
    group("2. Lost packet repaired by the heartbeat");
    Rig r;
    CHECK(r.settle(), "link up");

    r.wire.aToB.dropNext(KIND_LIVE);
    r.aLive.counter += 1000;
    r.step(APASYNC_CHECK_MS + 50);
    const Packet* p = r.wire.aToB.last(KIND_LIVE);
    CHECK(p && p->fate == "dropped", "the LIVE packet with the change was sent and dropped on the wire");
    CHECK(!r.liveSynced(), "B still holds the old value");
    CHECK(!r.B->hasNewData(BLOCK_LIVE), "B: no new data yet");

    uint32_t took = 0;
    bool ok = r.runUntil([&] { return r.liveSynced(); }, APASYNC_HEARTBEAT_MS + 500, &took);
    CHECK(ok, "the heartbeat brings the value (took %u ms after the loss, max %u)", took, APASYNC_HEARTBEAT_MS + 250);
    CHECK(r.B->hasNewData(BLOCK_LIVE), "B: hasNewData(LIVE) true once the repair arrived");
    CHECK(r.B->getErrorCount() == 0, "a lost packet is not a bad packet: error count %u", r.B->getErrorCount());

    // A late (delayed) packet is still fine.
    r.wire.aToB.delayNext(KIND_LIVE, 150);
    r.aLive.counter++;
    ok = r.runUntil([&] { return r.liveSynced(); }, 1000, &took);
    CHECK(ok && took >= 150, "a packet delayed 150 ms on the wire is still accepted (took %u ms)", took);
    CHECK(r.bothOk(), "link stays OK");
}

// ═════════════════════════════════════════════════════════════════════════════════
// 3. Broken bytes / wrong CRC / noise -> dropped, error count up, next packet OK
// ═════════════════════════════════════════════════════════════════════════════════

static void test3_badCrcAndNoise() {
    group("3. Bad CRC and noise");
    Rig r;
    CHECK(r.settle(), "link up");

    struct Spot { size_t offset; const char* name; };
    const Spot spots[] = {
        {1, "kind"}, {3, "ver"}, {4, "ack"}, {5 + 10, "payload"}, {5 + 40, "crc lo"}, {5 + 41, "crc hi"}};
    for (const Spot& s : spots) {
        uint16_t err0 = r.B->getErrorCount();
        r.wire.aToB.flipNext(KIND_LIVE, s.offset, 0x10);
        r.aLive.counter++;
        r.step(APASYNC_CHECK_MS + 50);
        const Packet* p = r.wire.aToB.last(KIND_LIVE);
        CHECK(p && p->fate == "flipped", "[%s] one bit flipped in a LIVE packet", s.name);
        CHECK(r.B->getErrorCount() == err0 + 1, "[%s] error count %u -> %u (+1)", s.name, err0, r.B->getErrorCount());
        CHECK(!r.liveSynced() && !r.B->hasNewData(BLOCK_LIVE), "[%s] damaged data NOT written into B's variable", s.name);
        CHECK(r.B->getLinkState() == APASYNC_OK, "[%s] link stays OK (bad CRC is not a MISMATCH): %s",
              s.name, stateName(r.B->getLinkState()));
        r.aLive.counter++;
        bool ok = r.runUntil([&] { return r.liveSynced(); }, 400);
        CHECK(ok, "[%s] the next packet is accepted", s.name);
        CHECK(r.B->getErrorCount() == err0 + 1, "[%s] no extra errors after the good packet", s.name);
        r.B->hasNewData(BLOCK_LIVE);
    }

    // Boot garbage (no 0xA5 in it) right before a packet: skipped, packet accepted.
    std::vector<uint8_t> garbage;
    while (garbage.size() < 40) {
        uint8_t b = randomByte();
        if (b != APASYNC_START_BYTE) garbage.push_back(b);
    }
    r.wire.aToB.noiseBeforeNext(KIND_LIVE, garbage);
    r.aLive.counter++;
    CHECK(r.runUntil([&] { return r.liveSynced(); }, 400), "40 garbage bytes right before a packet: packet still accepted");

    // A false start with len > 57 right before a packet: not a packet, hunt again.
    r.wire.aToB.noiseBeforeNext(KIND_LIVE, std::vector<uint8_t>{APASYNC_START_BYTE, 0x01, 200});
    r.aLive.counter++;
    CHECK(r.runUntil([&] { return r.liveSynced(); }, 400),
          "0xA5 + len 200 right before a packet: rejected at once, the real packet accepted");

    // A burst of random noise (with 0xA5 in it) between packets: link recovers.
    std::vector<uint8_t> noise;
    for (int i = 0; i < 300; i++) noise.push_back(i % 37 == 0 ? APASYNC_START_BYTE : randomByte());
    uint16_t err0 = r.B->getErrorCount();
    r.wire.aToB.injectNoise(noise);
    r.step(50);
    r.aLive.counter++;
    uint32_t took = 0;
    bool ok = r.runUntil([&] { return r.liveSynced(); }, 1500, &took);
    CHECK(ok, "300 random noise bytes (incl. 0xA5): the next change still arrives (took %u ms)", took);
    CHECK(r.B->getLinkState() == APASYNC_OK, "link still OK after noise: %s", stateName(r.B->getLinkState()));
    info("error count after the noise burst: %u -> %u", err0, r.B->getErrorCount());
}

// ═════════════════════════════════════════════════════════════════════════════════
// 4. Packet cut half way -> forgotten after 20 ms, next packet OK
// ═════════════════════════════════════════════════════════════════════════════════

static void test4_cutPacket() {
    group("4. Packet cut half way");
    Rig r;
    CHECK(r.settle(), "link up");

    // The sender stops after 20 of 47 bytes; the line is quiet for 25 ms (> 20 ms byte timeout).
    r.wire.aToB.cutNext(KIND_LIVE, 20, APASYNC_BYTE_TIMEOUT_MS + 5);
    r.aLive.counter++;
    r.step(APASYNC_CHECK_MS + 20);
    const Packet* p = r.wire.aToB.last(KIND_LIVE);
    CHECK(p && p->fate == "cut", "a LIVE packet was cut after 20 bytes");
    CHECK(!r.liveSynced(), "half a packet is not written into B's variable");
    r.aLive.counter++;
    uint32_t took = 0;
    bool ok = r.runUntil([&] { return r.liveSynced(); }, 600, &took);
    CHECK(ok, "the next packet (after > %u ms of quiet) is accepted (took %u ms)", APASYNC_BYTE_TIMEOUT_MS, took);
    CHECK(r.B->getLinkState() == APASYNC_OK, "link OK");
    info("error count after the cut: %u", r.B->getErrorCount());

    // Cut followed 10 ms later by another packet (inside the byte timeout): that packet
    // may be swallowed, but the heartbeat repairs everything.
    r.wire.aToB.cutNext(KIND_LIVE, 20, 0);
    r.aLive.counter++;
    r.aSet.setpoint++;                 // two changes -> two packets, 10 ms apart
    ok = r.runUntil([&] { return r.liveSynced() && r.setSynced(); }, APASYNC_HEARTBEAT_MS + 500, &took);
    CHECK(ok, "cut + packet right behind it: both blocks right again within a heartbeat (took %u ms)", took);
    CHECK(r.B->getLinkState() == APASYNC_OK, "link OK");
}

// ═════════════════════════════════════════════════════════════════════════════════
// 5. Command done exactly once, resends ignored, ack ends the resends
// ═════════════════════════════════════════════════════════════════════════════════

// Sequence numbers of B's commands as first seen on the wire (resends merged).
static std::vector<uint8_t> commandSeqs(const Channel& ch) {
    std::vector<uint8_t> seqs;
    for (const Packet& p : ch.log) {
        if (!p.isCommand() || p.len() != APASYNC_CMD_PAYLOAD) continue;
        if (seqs.empty() || seqs.back() != p.cmdSeq()) seqs.push_back(p.cmdSeq());
    }
    return seqs;
}

static void test5_commands() {
    group("5. Exactly-once commands");
    Rig r;
    CHECK(r.settle(), "link up");

    CHECK(!r.B->isCommandPending(), "nothing pending at start");
    CHECK(r.B->sendCommand(5, 720), "sendCommand(5, 720) accepted");
    CHECK(r.B->isCommandPending(), "isCommandPending() true right after sending");
    CHECK(!r.B->sendCommand(6, 1), "a second sendCommand() while one waits returns false");
    uint32_t took = 0;
    bool ok = r.runUntil([&] { return !r.B->isCommandPending(); }, 1000, &took);
    CHECK(ok, "the ack arrives, isCommandPending() false (took %u ms)", took);
    CHECK(g_cmdA.size() == 1 && g_cmdA[0].first == 5 && g_cmdA[0].second == 720,
          "A's handler called once with (5, 720): %u call(s)", static_cast<unsigned>(g_cmdA.size()));
    CHECK(!r.B->lastCommandFailed(), "lastCommandFailed() false");

    const Packet* c = r.wire.bToA.last(KIND_ANY_COMMAND);
    CHECK(c && c->kind() == APASYNC_KIND_COMMAND && c->len() == 6 && c->cmdSeq() != 0 && c->cmdId() == 5 &&
              c->cmdValue() == 720,
          "COMMAND on the wire: kind 0x40, len 6, seq %u, id %u, value %ld (little-endian)",
          c ? c->cmdSeq() : 0, c ? c->cmdId() : 0, c ? static_cast<long>(c->cmdValue()) : 0L);
    uint8_t seq1 = c ? c->cmdSeq() : 0;
    const Packet* a = r.wire.aToB.last(KIND_ANY);
    CHECK(a && a->ack() == seq1, "A's packets now carry ack = %u (seen %u)", seq1, a ? a->ack() : 0);

    uint32_t t0 = fakeMillis + 1;
    r.step(2000);
    CHECK(r.wire.bToA.count(KIND_ANY_COMMAND, t0, fakeMillis) == 0, "no resends after the ack");

    // Block A -> B so the ack can't reach B: B resends, A must not do it again.
    r.wire.aToB.cableCut = true;
    t0 = fakeMillis + 1;
    CHECK(r.B->sendCommand(9, -123456), "sendCommand(9, -123456) accepted");
    r.step(1600);
    std::vector<const Packet*> cs = r.wire.bToA.select(KIND_ANY_COMMAND, t0, fakeMillis);
    CHECK(cs.size() >= 3 && cs.size() <= 5, "no ack: command sent %u times in 1.6 s (expected 3..5, every %u ms)",
          static_cast<unsigned>(cs.size()), APASYNC_CMD_RETRY_MS);
    bool spacing = true, sameSeq = true;
    for (size_t i = 1; i < cs.size(); i++) {
        uint32_t d = cs[i]->t - cs[i - 1]->t;
        if (d < APASYNC_CMD_RETRY_MS - 50 || d > APASYNC_CMD_RETRY_MS + 60) spacing = false;
        if (cs[i]->cmdSeq() != cs[0]->cmdSeq()) sameSeq = false;
    }
    CHECK(spacing, "resends are %u ms (+-50) apart", APASYNC_CMD_RETRY_MS);
    CHECK(sameSeq && !cs.empty() && cs[0]->cmdSeq() == (seq1 == 255 ? 1 : seq1 + 1),
          "every resend carries the same seq = previous + 1 (%u)", cs.empty() ? 0 : cs[0]->cmdSeq());
    CHECK(g_cmdA.size() == 2 && g_cmdA[1].first == 9 && g_cmdA[1].second == -123456,
          "A carried it out exactly once despite resends (handler calls: %u)", static_cast<unsigned>(g_cmdA.size()));
    CHECK(r.B->isCommandPending(), "B still waits for the ack");

    r.wire.aToB.cableCut = false;
    ok = r.runUntil([&] { return !r.B->isCommandPending(); }, APASYNC_HEARTBEAT_MS + 1000, &took);
    CHECK(ok, "cable back: ack arrives, pending cleared (took %u ms)", took);
    if (took > APASYNC_CMD_RETRY_MS + 100) info("note: ack took %u ms - A does not re-ack a duplicate at once", took);
    t0 = fakeMillis + 1;
    r.step(2000);
    CHECK(r.wire.bToA.count(KIND_ANY_COMMAND, t0, fakeMillis) == 0, "resends stopped");
    CHECK(g_cmdA.size() == 2, "still exactly 2 commands carried out");

    // The other direction: A (core) -> B.
    CHECK(r.A->sendCommand(3, 42), "A -> B sendCommand(3, 42) accepted");
    ok = r.runUntil([&] { return !r.A->isCommandPending(); }, 1000);
    CHECK(ok && g_cmdB.size() == 1 && g_cmdB[0].first == 3 && g_cmdB[0].second == 42, "B carried it out once, A got the ack");

    // 300 commands in a row: seq wraps 255 -> 1, none skipped, none repeated.
    CmdLog expect = g_cmdA;
    int refused = 0, timedOut = 0;
    for (int i = 0; i < 300 && refused + timedOut < 5; i++) {
        uint8_t id = static_cast<uint8_t>(i % 50);
        int32_t value = i * 7 - 1000;
        if (!r.B->sendCommand(id, value)) { refused++; r.step(10); continue; }
        expect.push_back(std::make_pair(id, value));
        if (!r.runUntil([&] { return !r.B->isCommandPending(); }, 2000)) timedOut++;
    }
    CHECK(refused == 0 && timedOut == 0, "300 commands: all accepted (%d refused) and confirmed (%d timed out)",
          refused, timedOut);
    CHECK(g_cmdA == expect, "A carried out every command exactly once, in order (%u calls, expected %u)",
          static_cast<unsigned>(g_cmdA.size()), static_cast<unsigned>(expect.size()));
    std::vector<uint8_t> seqs = commandSeqs(r.wire.bToA);
    bool seqOk = true, wrapped = false;
    for (size_t i = 0; i < seqs.size(); i++) {
        if (seqs[i] == 0) seqOk = false;
        if (i > 0) {
            uint8_t want = seqs[i - 1] == 255 ? 1 : seqs[i - 1] + 1;
            if (seqs[i] != want) seqOk = false;
            if (seqs[i - 1] == 255) wrapped = true;
        }
    }
    CHECK(seqOk && wrapped, "seq on the wire goes +1 each command, never 0, wraps 255 -> 1 (%u seqs)",
          static_cast<unsigned>(seqs.size()));
}

// ═════════════════════════════════════════════════════════════════════════════════
// 6. Sender restart -> new seq = peer ack + 1, no command skipped or repeated
// ═════════════════════════════════════════════════════════════════════════════════

static void test6_senderRestart() {
    group("6. Sender restart");
    Rig r;
    CHECK(r.settle(), "link up");
    CHECK(r.commandBtoA(1, 11), "command (1, 11) done before the restart");

    int restarts = 0;
    auto restartAndSend = [&](uint8_t id, int32_t value) {
        restarts++;
        r.restartB();
        bool refused = !r.B->sendCommand(id, value);
        bool up = r.runUntil([&] { return r.B->getLinkState() == APASYNC_OK; }, APASYNC_HEARTBEAT_MS + 1000);
        const Packet* a = r.wire.aToB.last(KIND_ANY);
        uint8_t ack = a ? a->ack() : 0;
        uint32_t tSent = fakeMillis;
        bool sent = up && r.B->sendCommand(id, value);
        bool done = sent && r.runUntil([&] { return !r.B->isCommandPending(); }, 2000);
        std::vector<const Packet*> cs = r.wire.bToA.select(KIND_ANY_COMMAND, tSent, fakeMillis);
        const Packet* c = cs.empty() ? nullptr : cs.front();
        uint8_t want = ack == 255 ? 1 : ack + 1;
        CHECK(refused, "restart %d: sendCommand() refused before the link is OK", restarts);
        CHECK(up && sent && done, "restart %d: link OK again, command (%u, %ld) sent and confirmed",
              restarts, id, static_cast<long>(value));
        CHECK(c && c->cmdSeq() == want, "restart %d: first seq %u = peer's ack %u + 1", restarts, c ? c->cmdSeq() : 0, ack);
    };

    restartAndSend(2, 22);
    CHECK(g_cmdA.size() == 2 && g_cmdA[1].second == 22, "the first command after a restart is NOT skipped (%u calls)",
          static_cast<unsigned>(g_cmdA.size()));
    for (int k = 0; k < 4; k++) restartAndSend(3, 100 + k);
    CmdLog expect = {{1, 11}, {2, 22}, {3, 100}, {3, 101}, {3, 102}, {3, 103}};
    CHECK(g_cmdA == expect, "after 5 restarts: every command carried out exactly once, in order");

    // Restart while a command waits for its ack (A did it, the ack never reached B).
    r.wire.aToB.cableCut = true;
    CHECK(r.B->sendCommand(4, 44), "command (4, 44) sent, ack blocked");
    r.step(100);
    CHECK(g_cmdA.size() == 7, "A carried it out");
    r.wire.aToB.cableCut = false;
    restartAndSend(5, 55);
    r.step(2000);
    expect.push_back(std::make_pair(4, 44));
    expect.push_back(std::make_pair(5, 55));
    CHECK(g_cmdA == expect, "restart with an unconfirmed command: nothing repeated, nothing skipped (%u calls)",
          static_cast<unsigned>(g_cmdA.size()));
}

// ═════════════════════════════════════════════════════════════════════════════════
// 7. Version / length mismatch -> MISMATCH
// ═════════════════════════════════════════════════════════════════════════════════

static bool allZero(const void* p, size_t n) {
    const uint8_t* b = static_cast<const uint8_t*>(p);
    for (size_t i = 0; i < n; i++) if (b[i]) return false;
    return true;
}

static void test7_mismatch() {
    group("7. Contract mismatch");
    {
        RigOptions o;
        o.verA = 1;
        o.verB = 2;
        Rig r(o);
        r.step(APASYNC_HEARTBEAT_MS + 1000);
        CHECK(r.A->getLinkState() == APASYNC_MISMATCH, "version 1 vs 2: A is %s", stateName(r.A->getLinkState()));
        CHECK(r.B->getLinkState() == APASYNC_MISMATCH, "version 1 vs 2: B is %s", stateName(r.B->getLinkState()));
        CHECK(allZero(&r.bLive, sizeof r.bLive) && allZero(&r.aNet, sizeof r.aNet),
              "data from the other version is NOT written into the variables");
        CHECK(!r.B->hasNewData(BLOCK_LIVE), "no hasNewData() on a mismatch");
        CHECK(!r.B->sendCommand(1, 1), "sendCommand() refused while MISMATCH");
        CHECK(r.B->getErrorCount() == 0, "a mismatch is not a CRC error (error count %u)", r.B->getErrorCount());
    }
    {
        RigOptions o;
        o.bLiveSize = sizeof(LiveBlock) - 1;          // B thinks LIVE is 39 bytes
        Rig r(o);
        r.step(APASYNC_HEARTBEAT_MS + 1000);
        CHECK(r.B->getLinkState() == APASYNC_MISMATCH, "LIVE block 40 vs 39 bytes: B is %s", stateName(r.B->getLinkState()));
        CHECK(allZero(&r.bLive, sizeof r.bLive), "the 40-byte data is NOT written into B's 39-byte variable");
        CHECK(r.A->getLinkState() == APASYNC_OK, "A (its receive block matches) is %s", stateName(r.A->getLinkState()));
    }
    {
        RigOptions o;
        o.bReceivesSettings = false;                  // SETTINGS is an unknown id for B
        Rig r(o);
        r.step(APASYNC_HEARTBEAT_MS + 1000);
        CHECK(r.B->getLinkState() == APASYNC_OK, "unknown block id is ignored, not a mismatch: B is %s",
              stateName(r.B->getLinkState()));
        CHECK(r.B->getErrorCount() == 0, "unknown block id is not an error");
        CHECK(r.liveSynced(), "the known block still arrives");
    }
}

// ═════════════════════════════════════════════════════════════════════════════════
// 8. Silence -> LOST after 15 s; back to OK on the next packet
// ═════════════════════════════════════════════════════════════════════════════════

static void silenceRun(Rig& r, const char* tag) {
    r.wire.aToB.cableCut = true;
    r.wire.bToA.cableCut = true;
    uint32_t lastB = r.wire.aToB.lastDeliveredMs;    // last packet that reached B
    CHECK(r.B->sendCommand(7, 70), "%s cable cut: a command can still be started (link not yet LOST)", tag);
    r.stepTo(lastB + APASYNC_LINK_TIMEOUT_MS - 100);
    CHECK(r.B->getLinkState() == APASYNC_OK, "%s %u ms of silence: still OK (%s)", tag,
          APASYNC_LINK_TIMEOUT_MS - 100, stateName(r.B->getLinkState()));
    CHECK(r.B->isCommandPending(), "%s command still waiting", tag);
    r.stepTo(lastB + APASYNC_LINK_TIMEOUT_MS + 100);
    CHECK(r.B->getLinkState() == APASYNC_LOST && r.A->getLinkState() == APASYNC_LOST,
          "%s %u ms of silence: LOST (A %s, B %s)", tag, APASYNC_LINK_TIMEOUT_MS + 100,
          stateName(r.A->getLinkState()), stateName(r.B->getLinkState()));
    CHECK(!r.B->isCommandPending() && r.B->lastCommandFailed(), "%s the waiting command is dropped and reported failed", tag);
    CHECK(g_cmdA.empty(), "%s A never carried it out", tag);
    CHECK(!r.B->sendCommand(1, 1), "%s sendCommand() refused while LOST", tag);
    r.step(30000);
    CHECK(r.B->getLinkState() == APASYNC_LOST, "%s still LOST (not NO_LINK) after 45 s", tag);

    r.wire.aToB.cableCut = false;
    r.wire.bToA.cableCut = false;
    r.aLive.counter++;
    r.bNet.app++;
    uint32_t took = 0;
    bool ok = r.runUntil([&] { return r.bothOk(); }, APASYNC_CHECK_MS + 100, &took);
    CHECK(ok, "%s cable back: OK again on the next packet (took %u ms)", tag, took);
    CHECK(r.commandBtoA(8, 80) && !r.B->lastCommandFailed(), "%s a new command works, lastCommandFailed() false again", tag);
    CHECK(g_cmdA.size() == 1 && g_cmdA[0].second == 80, "%s only the new command was carried out", tag);
}

static void test8_linkState() {
    group("8. Link states");
    {
        Rig r;
        CHECK(r.A->getLinkState() == APASYNC_NO_LINK, "right after begin(): NO_LINK");
        CHECK(r.settle(), "link up");
        silenceRun(r, "[normal]");
    }
    {
        RigOptions o;
        o.startMs = 0xFFFFFFFFu - 3000;              // millis() wraps during this run
        Rig r(o);
        CHECK(r.settle(), "[millis wrap] link up across the 32-bit millis() wrap");
        r.aLive.counter++;
        CHECK(r.runUntil([&] { return r.liveSynced(); }, 400), "[millis wrap] changes still arrive");
        silenceRun(r, "[millis wrap]");
    }
    {
        RigOptions o;
        o.bPowered = false;                           // the peer never runs
        Rig r(o);
        r.step(20000);
        CHECK(r.A->getLinkState() == APASYNC_NO_LINK, "no peer for 20 s: NO_LINK (%s)", stateName(r.A->getLinkState()));
        CHECK(r.A->getErrorCount() == 0, "no peer: no errors");
        CHECK(!r.A->sendCommand(1, 1), "no peer: sendCommand() refused");
    }
    {
        RigOptions o;
        o.bSends = false;                             // B only listens (no send block)
        Rig r(o);
        CHECK(r.settle(), "listen-only B: link OK on both sides (B sends empty 'alive' packets)");
        r.step(20000);
        CHECK(r.A->getLinkState() == APASYNC_OK, "listen-only B: A stays OK for 20 s (%s)", stateName(r.A->getLinkState()));
        bool allEmpty = !r.wire.bToA.log.empty();
        for (const Packet& p : r.wire.bToA.log) {
            if (p.kind() != KIND_EMPTY || p.len() != 0) allEmpty = false;
        }
        CHECK(allEmpty, "listen-only B sends only empty packets (id 63, len 0): %u packets",
              static_cast<unsigned>(r.wire.bToA.log.size()));
        CHECK(r.A->sendCommand(4, 44) && r.runUntil([&] { return !r.A->isCommandPending(); }, 1000),
              "A -> listen-only B command confirmed (ack in an empty packet)");
        CHECK(g_cmdB.size() == 1 && g_cmdB[0].second == 44, "listen-only B carried it out once");
    }
}

// ═════════════════════════════════════════════════════════════════════════════════
// 9. Packet size limits, table-full returns, packet layout
// ═════════════════════════════════════════════════════════════════════════════════

static void test9_limitsAndLayout() {
    group("9. Limits and packet layout");
    {
        CHECK(refCrc16(reinterpret_cast<const uint8_t*>("123456789"), 9) == 0x29B1,
              "reference CRC-16/CCITT-FALSE of \"123456789\" is 0x29B1");

        fakeMillis = 5000;
        FakeWire w;
        ApaSync s(w.portA);
        uint8_t big[APASYNC_MAX_PAYLOAD + 1];
        for (size_t i = 0; i < sizeof big; i++) big[i] = static_cast<uint8_t>(i + 1);
        uint8_t small[4] = {9, 8, 7, 6};

        CHECK(!s.addSendBlock(1, big, 0), "addSendBlock size 0 -> false");
        CHECK(!s.addSendBlock(1, big, APASYNC_MAX_PAYLOAD + 1), "addSendBlock size 58 -> false");
        CHECK(!s.addSendBlock(APASYNC_EMPTY_ID, small, 4), "addSendBlock id 63 -> false");
        CHECK(!s.addSendBlock(100, small, 4), "addSendBlock id 100 -> false");
        CHECK(s.addSendBlock(1, big, APASYNC_MAX_PAYLOAD), "addSendBlock size 57 -> true");
        CHECK(!s.addSendBlock(1, small, 4), "addSendBlock duplicate id 1 -> false");
        CHECK(s.addSendBlock(APASYNC_MAX_BLOCK_ID, small, 4), "addSendBlock id 62 -> true");
        CHECK(!s.addReceiveBlock(5, big, APASYNC_RX_BUFFER_SIZE + 1), "addReceiveBlock size %u (> RX buffer) -> false",
              APASYNC_RX_BUFFER_SIZE + 1);
        CHECK(!s.addReceiveBlock(APASYNC_EMPTY_ID, small, 4), "addReceiveBlock id 63 -> false");
        int count = 2;
        bool more = true;
        for (uint8_t id = 10; more && id < 40; id++) {
            more = s.addReceiveBlock(id, small, 2);
            if (more) count++;
        }
        CHECK(count == APASYNC_MAX_BLOCKS, "table holds exactly APASYNC_MAX_BLOCKS = %d blocks (got %d)",
              APASYNC_MAX_BLOCKS, count);
        CHECK(!s.addSendBlock(50, small, 2), "table full: addSendBlock -> false");
        CHECK(!s.addReceiveBlock(51, small, 2), "table full: addReceiveBlock -> false");

        s.begin(3);
        CHECK(s.getLinkState() == APASYNC_NO_LINK, "after begin(): NO_LINK");
        CHECK(!s.sendCommand(1, 1), "sendCommand() refused while NO_LINK");
        CHECK(!s.isCommandPending() && !s.lastCommandFailed() && s.getErrorCount() == 0, "clean start: nothing pending, no errors");

        for (int i = 0; i < 1000; i++) { fakeMillis++; s.update(); }
        const Packet* p = w.aToB.last(APASYNC_KIND_STATE | 1);
        CHECK(p && p->bytes.size() == APASYNC_MAX_PACKET, "a 57-byte block gives a packet of exactly 64 bytes (%u)",
              p ? static_cast<unsigned>(p->bytes.size()) : 0);
        CHECK(p && memcmp(p->payload(), big, APASYNC_MAX_PAYLOAD) == 0, "  ...and its payload is the block's bytes");
    }
    {
        // Same id for one send and one receive block is allowed (separate tables).
        FakeWire w;
        ApaSync s(w.portA);
        uint8_t x[2], y[2];
        CHECK(s.addSendBlock(7, x, 2) && s.addReceiveBlock(7, y, 2), "id 7 as send AND receive block -> both true");
        CHECK(!s.addReceiveBlock(7, y, 2), "id 7 twice as receive block -> false");
    }
    {
        // Byte-exact layout of one STATE packet.
        RigOptions o;
        o.verA = o.verB = 0x37;
        Rig r(o);
        CHECK(r.settle(), "link up (version 0x37)");
        const Packet* p = r.wire.aToB.last(KIND_LIVE);
        bool ok = p != nullptr && p->bytes.size() == 7 + sizeof(LiveBlock);
        CHECK(ok, "LIVE packet is 7 + 40 = 47 bytes (%u)", p ? static_cast<unsigned>(p->bytes.size()) : 0);
        if (ok) {
            const std::vector<uint8_t>& b = p->bytes;
            uint16_t crc = refCrc16(&b[1], 4 + sizeof(LiveBlock));
            CHECK(b[0] == 0xA5, "byte 0 start = 0xA5 (0x%02X)", b[0]);
            CHECK(b[1] == 0x01, "byte 1 kind = STATE | id 1 = 0x01 (0x%02X)", b[1]);
            CHECK(b[2] == 40, "byte 2 len = 40 (%u)", b[2]);
            CHECK(b[3] == 0x37, "byte 3 ver = 0x37 (0x%02X)", b[3]);
            CHECK(b[4] == 0, "byte 4 ack = 0, no command yet (%u)", b[4]);
            CHECK(memcmp(&b[5], &r.aLive, sizeof(LiveBlock)) == 0, "bytes 5..44 = the LIVE struct, byte for byte");
            CHECK(b[45] == (crc & 0xFF) && b[46] == (crc >> 8),
                  "bytes 45..46 = CRC 0x%04X over kind..payload, low byte first (wire: %02X %02X)", crc, b[45], b[46]);
        }
    }
}

// ═════════════════════════════════════════════════════════════════════════════════
// 10. MISMATCH drops a waiting command (fix 1)
// ═════════════════════════════════════════════════════════════════════════════════

static void test10_mismatchDropsCommand() {
    group("10. MISMATCH drops a waiting command");
    struct Case { const char* name; uint8_t verB; uint8_t netSize; };
    const Case cases[] = {{"version 1 vs 2", 2, sizeof(NetBlock)}, {"NET block 2 vs 1 bytes", 1, 1}};
    for (const Case& k : cases) {
        Rig r;
        CHECK(r.settle(), "[%s] link up", k.name);
        r.wire.aToB.cableCut = true;               // B never gets the command, so no ack comes back
        CHECK(r.A->sendCommand(3, 33), "[%s] A sends command (3, 33)", k.name);
        r.step(600);
        CHECK(r.A->isCommandPending(), "[%s] the command waits for its ack", k.name);

        r.opt.verB     = k.verB;                   // B restarts with another contract
        r.opt.bNetSize = k.netSize;
        r.restartB();
        bool mm = r.runUntil([&] { return r.A->getLinkState() == APASYNC_MISMATCH; }, APASYNC_HEARTBEAT_MS + 1000);
        CHECK(mm, "[%s] A: link state MISMATCH (%s)", k.name, stateName(r.A->getLinkState()));
        CHECK(!r.A->isCommandPending(), "[%s] A: isCommandPending() false", k.name);
        CHECK(r.A->lastCommandFailed(), "[%s] A: lastCommandFailed() true", k.name);
        uint32_t t0 = fakeMillis + 1;
        r.step(3000);
        int resends = r.wire.aToB.count(KIND_ANY_COMMAND, t0, fakeMillis);
        CHECK(resends == 0, "[%s] the command is not sent again after the mismatch (%d packets in 3 s)", k.name, resends);
        CHECK(g_cmdB.empty(), "[%s] B never carried it out", k.name);
        CHECK(!r.A->sendCommand(4, 44), "[%s] sendCommand() refused while MISMATCH", k.name);
    }
}

// ═════════════════════════════════════════════════════════════════════════════════
// 11. Byte timeout: 5 ms, and only while the receive buffer is empty (fix 2)
// ═════════════════════════════════════════════════════════════════════════════════

static bool blockSynced(const Rig& r, uint8_t kind) {
    return kind == KIND_LIVE ? r.liveSynced() : r.setSynced();
}

static void test11_byteTimeout() {
    group("11. Byte timeout (forget a cut packet only when the line is quiet)");
    CHECK(APASYNC_BYTE_TIMEOUT_MS < APASYNC_PACKET_GAP_MS, "APASYNC_BYTE_TIMEOUT_MS %u < APASYNC_PACKET_GAP_MS %u",
          APASYNC_BYTE_TIMEOUT_MS, APASYNC_PACKET_GAP_MS);
    {
        // (a) Cut packet, next packet one gap later, receiver updating every 1 ms.
        Rig r;
        CHECK(r.settle(), "(a) link up");
        uint16_t err0 = r.B->getErrorCount();
        uint32_t t0 = fakeMillis + 1;
        r.wire.aToB.cutNext(KIND_ANY, 20, 0);      // the first packet after the change: 20 bytes only
        r.aLive.counter++;
        r.aSet.setpoint++;                         // two changes -> two packets one gap apart
        r.step(APASYNC_CHECK_MS + 60);
        std::vector<const Packet*> ps = r.wire.aToB.select(KIND_ANY, t0, fakeMillis);
        bool shape = ps.size() >= 2 && ps[0]->fate == "cut" && ps[1]->fate == "ok";
        uint32_t gap = shape ? ps[1]->t - ps[0]->t : 0;
        CHECK(shape && gap < 20, "(a) scenario: packet 1 cut after 20 bytes, packet 2 follows %u ms later", gap);
        if (shape) {
            CHECK(blockSynced(r, ps[1]->kind()), "(a) packet 2 (block %u) received at once - no heartbeat needed",
                  ps[1]->kind() & APASYNC_ID_MASK);
            CHECK(!blockSynced(r, ps[0]->kind()), "(a) the cut block is not written");
        }
        CHECK(r.B->getLinkState() == APASYNC_OK, "(a) link OK");
        info("(a) error count %u -> %u", err0, r.B->getErrorCount());
        bool ok = r.runUntil([&] { return r.liveSynced() && r.setSynced(); }, APASYNC_HEARTBEAT_MS + 500);
        CHECK(ok, "(a) the cut block is repaired by the heartbeat");
    }
    {
        // (b) Slow receiver: B calls update() only every 25-40 ms. Bytes wait in the
        //     (unlimited) fake UART buffer. No good packet may be lost.
        Rig r;
        CHECK(r.settle(), "(b) link up");
        r.bSlowMin = 25;
        r.bSlowMax = 40;
        uint16_t err0 = r.B->getErrorCount();
        bool allArrived = true, newData = true;
        for (int round = 0; round < 10; round++) {
            r.aLive.counter++;
            r.aSet.setpoint++;
            allArrived &= r.runUntil([&] { return r.liveSynced() && r.setSynced(); }, 1000);
            newData &= r.B->hasNewData(BLOCK_LIVE) && r.B->hasNewData(BLOCK_SETTINGS);
            r.step(randomByte());
        }
        CHECK(allArrived, "(b) slow receiver: 10 changes of both blocks all arrived");
        CHECK(newData, "(b) slow receiver: hasNewData() true for every change");
        uint32_t t0 = fakeMillis + 1;
        for (int i = 0; i < 3000; i++) {           // burst: both blocks change all the time
            r.aLive.counter++;
            if (i % 7 == 0) r.aSet.setpoint++;
            r.step(1);
        }
        int sent = r.wire.aToB.count(KIND_ANY, t0, fakeMillis);
        bool ok = r.runUntil([&] { return r.liveSynced() && r.setSynced(); }, 1000);
        CHECK(ok, "(b) after a 3 s burst (%d packets, many back to back) B holds the final values", sent);
        CHECK(r.B->getErrorCount() == err0, "(b) no good packet lost: error count stays %u (now %u)",
              err0, r.B->getErrorCount());
        CHECK(r.bothOk(), "(b) link OK on both sides (A %s, B %s)", stateName(r.A->getLinkState()),
              stateName(r.B->getLinkState()));
    }
    {
        // (b2) For information: the same slow receiver with a real 64-byte UART buffer (AVR).
        Rig r;
        r.settle();
        r.wire.aToB.rxCapacity = 64;
        r.bSlowMin = 25;
        r.bSlowMax = 40;
        uint16_t err0 = r.B->getErrorCount();
        for (int i = 0; i < 3000; i++) {
            r.aLive.counter++;
            if (i % 7 == 0) r.aSet.setpoint++;
            r.step(1);
        }
        // A heartbeat sends LIVE (47 B) + SETTINGS (27 B) back to back = 74 B > 64 B: whenever the
        // receiver does not read in between, one of them overflows. Give it a few heartbeats.
        uint32_t took = 0;
        bool ok = r.runUntil([&] { return r.liveSynced() && r.setSynced(); }, 3 * APASYNC_HEARTBEAT_MS + 1000, &took);
        info("(b2) 64-byte UART buffer, receiver every 25-40 ms: %ld bytes overflowed, error count %u -> %u, "
             "synced again: %s (after %u ms), link %s", r.wire.aToB.rxOverflow, err0, r.B->getErrorCount(),
             ok ? "yes" : "NO", took, stateName(r.B->getLinkState()));
    }
    {
        // (c) Slow receiver and a real cut packet: may lose a packet, but never gets stuck.
        Rig r;
        CHECK(r.settle(), "(c) link up");
        r.bSlowMin = 25;
        r.bSlowMax = 40;
        r.wire.aToB.cutNext(KIND_ANY, 20, 0);
        r.aLive.counter++;
        r.aSet.setpoint++;
        uint32_t took = 0;
        bool ok = r.runUntil([&] { return r.liveSynced() && r.setSynced(); }, APASYNC_HEARTBEAT_MS + 1000, &took);
        CHECK(ok, "(c) slow receiver + cut packet: both blocks right again (took %u ms, heartbeat at worst)", took);
        CHECK(r.B->getLinkState() == APASYNC_OK, "(c) link OK (%s)", stateName(r.B->getLinkState()));
        r.aLive.counter++;
        ok = r.runUntil([&] { return r.liveSynced(); }, 600, &took);
        CHECK(ok, "(c) not stuck: the next change arrives normally (took %u ms)", took);
        info("(c) error count %u", r.B->getErrorCount());
    }
}

// ═════════════════════════════════════════════════════════════════════════════════
// 12. update() not called for 70 s: 32-bit link timer (fix 3)
// ═════════════════════════════════════════════════════════════════════════════════

static void test12_longPause() {
    group("12. Receiver does not call update() for 70 s");
    {
        // Silence on the line during the pause -> LOST at the first update() afterwards.
        // (A 16-bit timer would see 70000 - 65536 = 4464 ms and still say OK.)
        Rig r;
        CHECK(r.settle(), "link up");
        r.wire.aToB.cableCut = true;
        r.wire.bToA.cableCut = true;
        r.bPaused = true;
        r.step(70000);
        r.bPaused = false;
        r.step(1);
        CHECK(r.B->getLinkState() == APASYNC_LOST, "silent line, 70 s without update(): LOST at the first update() (%s)",
              stateName(r.B->getLinkState()));
        r.wire.aToB.cableCut = false;
        r.wire.bToA.cableCut = false;
        r.aLive.counter++;
        r.bNet.app++;
        CHECK(r.runUntil([&] { return r.bothOk(); }, APASYNC_HEARTBEAT_MS + 1000), "cable back: both sides OK again");
    }
    {
        // The sender kept sending, the line is fine; only B was busy for 70 s.
        Rig r;
        CHECK(r.settle(), "link up");
        r.bPaused = true;
        r.aLive.counter++;
        r.step(70000);
        CHECK(r.A->getLinkState() == APASYNC_LOST, "A heard nothing from the busy B for 70 s: LOST (%s)",
              stateName(r.A->getLinkState()));
        r.bPaused = false;
        uint32_t took = 0;
        bool ok = r.runUntil([&] { return r.B->getLinkState() == APASYNC_OK; }, 500, &took);
        CHECK(ok, "B busy 70 s, sender kept sending: B OK again after the pause (took %u ms)", took);
        CHECK(r.runUntil([&] { return r.liveSynced(); }, 1000), "B got the data changed during the pause");
        ok = r.runUntil([&] { return r.A->getLinkState() == APASYNC_OK; }, APASYNC_HEARTBEAT_MS + 1000, &took);
        CHECK(ok, "A OK again once B sends again (took %u ms)", took);
        info("error count on B after reading the 70 s backlog: %u", r.B->getErrorCount());
    }
}

// ═════════════════════════════════════════════════════════════════════════════════
// Wire rules, checked on every packet of every test above
// ═════════════════════════════════════════════════════════════════════════════════

static void testWireRules() {
    group("Wire rules (every packet written in every test)");
    CHECK(g_wireStats.packets > 0, "%ld packets checked", g_wireStats.packets);
    CHECK(g_wireStats.maxPacket <= APASYNC_MAX_PACKET, "largest packet %u bytes (max 64)",
          static_cast<unsigned>(g_wireStats.maxPacket));
    CHECK(g_wireStats.violations.empty(),
          "every packet: start 0xA5, valid kind, len <= 57, CRC right, >= %u ms gap (%u violations)",
          APASYNC_PACKET_GAP_MS, static_cast<unsigned>(g_wireStats.violations.size()));
    for (size_t i = 0; i < g_wireStats.violations.size() && i < 15; i++) info("%s", g_wireStats.violations[i].c_str());
}

int main() {
    printf("APASYNC %s PC tests\n", APASYNC_LIB_VERSION);
    test1_onChangeAndHeartbeat();
    test2_lostPacket();
    test3_badCrcAndNoise();
    test4_cutPacket();
    test5_commands();
    test6_senderRestart();
    test7_mismatch();
    test8_linkState();
    test9_limitsAndLayout();
    test10_mismatchDropsCommand();
    test11_byteTimeout();
    test12_longPause();
    testWireRules();
    printf("\n=== SUMMARY: %d passed, %d failed ===\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
