// Include the timing sources to exercise private helpers with simulated time and UDP.
#include "Limelight-internal.h"
#include <pthread.h>
#include <inttypes.h>

#define CHECK(expr)                                                                                               \
    do {                                                                                                          \
        if (!(expr)) {                                                                                            \
            fprintf(stderr, "line %d: %s\n", __LINE__, #expr);                                                    \
            return 1;                                                                                             \
        }                                                                                                         \
    } while (0)

static uint64_t nowUs = 10000000;
static uint64_t stopAtUs;
static void advance(PLT_THREAD* thread, uint32_t ms) {
    nowUs += (uint64_t)ms * 1000;
    if (nowUs >= stopAtUs)
        PltInterruptThread(thread);
}
// Run the actual retry loop without sockets, wall-clock delays, or a live host.
#define LiGetMicroseconds() (nowUs)
#define PltSleepMsInterruptible advance
// Queue complete datagrams and advance the same simulated clock on poll timeouts.
static uint8_t packets[8][64];
static int packetCount, nextPacket;
static bool wireMode;
static uint16_t sentSequence;

static int transmit(const char* data, int size) {
    if (!wireMode || size < 34 || data[0] != 1)
        return -1;
    sentSequence = (uint8_t)data[30] * 256 + (uint8_t)data[31];
    return size;
}

static int waitForReply(int timeoutMs) {
    if (nextPacket < packetCount)
        return 1;
    nowUs += (uint64_t)timeoutMs * 1000;
    return 0;
}

static int receiveReply(char* data, int size) {
    if (nextPacket == packetCount)
        return -1;
    uint8_t* p = packets[nextPacket++];
    int length = p[3];
    if (length > size)
        return -1;
    memcpy(data, p, length);
    nowUs += 10;
    return length;
}

#define send(fd, data, size, flags) transmit(data, size)
#define recv(fd, data, size, flags) receiveReply(data, size)
#define pollSockets(fds, count, timeout) waitForReply(timeout)

#include "ClockSync.c"
#include "FrameTiming.c"
#undef send
#undef recv
#undef pollSockets
#undef PltSleepMsInterruptible
#undef LiGetMicroseconds

static void sample(int64_t offsetNs, int64_t upUs, int64_t downUs) {
    int64_t tx = (int64_t)nowUs * 1000;
    int64_t host = tx + offsetNs + upUs * 1000;
    CLOCK_SYNC_EXCHANGE ex = {.t3 = tx,
                              .t4 = host,
                              .t1 = host,
                              .t2 = tx + (upUs + downUs) * 1000,
                              .haveSync = true,
                              .haveAnnounce = true};
    nowUs += upUs + downUs;
    addExchange(&ex);
    nowUs += 100000;
}

static void syncFive(int64_t offsetNs) {
    for (int i = 0; i < 5; i++)
        sample(offsetNs, 100, 100);
}

static bool syncedNotification;
static void queryFromLog(const char* format, ...) {
    (void)format;
    CLOCK_SYNC_STATS s;
    if (LiGetClockSyncStats(&s) && s.state == CLOCK_SYNC_STATE_SYNCED)
        syncedNotification = true;
}

static int log_reentry(void) {
    ListenerCallbacks.logMessage = queryFromLog;
    syncFive(0);
    CHECK(syncedNotification);
    return 0;
}

static int uncertainty(void) {
    sample(0, 100, 100);
    for (int i = 0; i < 4; i++)
        sample(0, 9100, 100);
    CLOCK_SYNC_STATS s;
    CHECK(LiGetClockSyncStats(&s) && s.state == CLOCK_SYNC_STATE_SYNCED);
    fprintf(stderr, "True offset 0 ns, estimate %" PRId64 " ns, bound %" PRId64 " ns\n", s.offsetNs,
            s.uncertaintyNs);
    CHECK(llabs(s.offsetNs) <= s.uncertaintyNs);
    return 0;
}

static int expiry(void) {
    syncFive(0);
    int64_t result;
    CHECK(LiClockConvertClientToHost(nowUs, &result));
    stopAtUs = nowUs + 60000000;
    ClockSyncThreadProc(NULL);
    CLOCK_SYNC_STATS s;
    LiGetClockSyncStats(&s);
    bool forward = LiClockConvertClientToHost(nowUs, &result);
    bool reverse = LiClockConvertHostToClient(nowUs * 1000, &result);
    fprintf(stderr, "%u failed exchanges, state %d, conversions %d/%d\n", s.failedExchanges, s.state, forward,
            reverse);
    CHECK(s.failedExchanges > 0 && nowUs >= stopAtUs);
    CHECK(s.state != CLOCK_SYNC_STATE_SYNCED && !forward && !reverse);
    CHECK(s.windowSamples == 0);
    // The first reply after an outage must start a new window, even if
    // the host moved well beyond the previous outlier threshold.
    for (int i = 0; i < 4; i++) {
        sample(50000000, 100, 100);
        CHECK(!LiClockConvertClientToHost(nowUs, &result));
    }
    sample(50000000, 100, 100);
    CHECK(LiGetClockSyncStats(&s) && s.state == CLOCK_SYNC_STATE_SYNCED);
    CHECK(s.windowSamples == 5 && s.offsetNs == 50000000);
    CHECK(LiClockConvertClientToHost(nowUs, &result));
    return 0;
}

static int conversion(void) {
    int64_t h, c;
    for (int i = 0; i < 4; i++)
        sample(-2000000, 100, 100);
    CHECK(!LiClockConvertClientToHost(10000000, &h));
    sample(-2000000, 100, 100);
    CHECK(LiClockConvertClientToHost(10000000, &h) && h == 9998000000LL);
    CHECK(LiClockConvertHostToClient(h, &c) && c == 10000000);
    stopClockSync();
    CHECK(!LiClockConvertHostToClient(h, &c));
    return 0;
}

static int step_recovery(void) {
    syncFive(0);
    CLOCK_SYNC_STATS s;
    for (int i = 0; i < 3; i++)
        sample(50000000, 100, 100);
    CHECK(LiGetClockSyncStats(&s) && s.resets == 1 && s.state == CLOCK_SYNC_STATE_SYNCING);
    syncFive(50000000);
    CHECK(LiGetClockSyncStats(&s) && s.state == CLOCK_SYNC_STATE_SYNCED && s.offsetNs == 50000000);
    return 0;
}

static void entry(uint8_t* p, uint32_t frame, uint32_t rtp, uint64_t ns) {
    for (int i = 0; i < 4; i++) {
        p[i] = frame >> (8 * i);
        p[4 + i] = rtp >> (8 * i);
    }
    for (int i = 0; i < 8; i++)
        p[8 + i] = ns >> (8 * i);
}

static int frame_order(void) {
    syncFive(1000000);
    uint8_t packet[18] = {1, 1};
    uint64_t us;
    entry(packet + 2, 12, 90000, 10001000000LL);
    CHECK(processFrameTimingPayload(packet, sizeof(packet)));
    CHECK(LiGetFrameCaptureTimeUs(11, 89100, &us) == FRAME_TIMING_ESTIMATED && us == 9990000);
    entry(packet + 2, 11, 89100, 9991003000LL);
    CHECK(processFrameTimingPayload(packet, sizeof(packet)));
    CHECK(LiGetFrameCaptureTimeUs(11, 89100, &us) == FRAME_TIMING_EXACT && us == 9990003);
    CHECK(LiGetFrameCaptureTimeUs(13, 90900, &us) == FRAME_TIMING_ESTIMATED && us == 10010000);
    CHECK(resetFrameTiming() == 0);
    CHECK(LiGetFrameCaptureTimeUs(12, 90000, &us) == FRAME_TIMING_NONE && us == 0);
    return 0;
}

static int frame_boundaries(void) {
    syncFive(0);
    uint8_t p[18] = {1, 1};
    uint64_t us;
    uint32_t tick = UINT32_MAX - 449;
    entry(p + 2, 20, tick, 10000000000LL);
    CHECK(processFrameTimingPayload(p, sizeof(p)));
    CHECK(LiGetFrameCaptureTimeUs(21, 450, &us) == FRAME_TIMING_ESTIMATED && us == 10010000);
    CHECK(LiGetFrameCaptureTimeUs(22, tick + 90000, &us) == FRAME_TIMING_ESTIMATED && us == 11000000);
    CHECK(LiGetFrameCaptureTimeUs(23, tick + 90001, &us) == FRAME_TIMING_NONE && us == 0);
    CHECK(LiGetFrameCaptureTimeUs(19, tick - 90001, &us) == FRAME_TIMING_NONE && us == 0);
    return 0;
}

static int frame_truncation(void) {
    syncFive(0);
    uint8_t p[2 + 65 * 16] = {1, 64};
    uint64_t us;
    for (int i = 0; i < 64; i++)
        entry(p + 2 + 16 * i, i + 1, 900 * i, 9000000000LL + 10000000LL * i);
    for (int len = 0; len < 2 + 64 * 16; len++)
        CHECK(!processFrameTimingPayload(p, len));
    p[1] = 65;
    CHECK(!processFrameTimingPayload(p, sizeof(p)));
    p[1] = 0;
    CHECK(!processFrameTimingPayload(p, 2));
    p[0] = 2;
    p[1] = 64;
    CHECK(!processFrameTimingPayload(p, 2 + 64 * 16));
    CHECK(LiGetFrameCaptureTimeUs(1, 0, &us) == FRAME_TIMING_NONE);
    p[0] = 1;
    CHECK(processFrameTimingPayload(p, 2 + 64 * 16));
    CHECK(LiGetFrameCaptureTimeUs(64, 63 * 900, &us) == FRAME_TIMING_EXACT && us == 9630000);
    return 0;
}

// Encode SPTP fields independently of the production parser.
static int reply(uint8_t type, uint16_t seq, uint8_t seconds) {
    CHECK(packetCount < 8);
    uint8_t* p = packets[packetCount++];
    p[0] = type;
    p[1] = 0x12;
    p[3] = type == 0 ? 44 : 64;
    p[30] = seq >> 8;
    p[31] = seq;
    p[39] = seconds;
    return 0;
}

static int protocol(void) {
    wireMode = true;
    sequenceNumber = 0xffff;
    CLOCK_SYNC_EXCHANGE ex;
    CHECK(reply(0, 0xfffe, 99) == 0);
    CHECK(reply(11, 0xffff, 12) == 0);
    CHECK(reply(11, 0xffff, 98) == 0);
    CHECK(reply(0, 0xffff, 11) == 0);
    CHECK(reply(0, 0xffff, 97) == 0);
    CHECK(performExchange(&ex) && sentSequence == 0xffff);
    CHECK(ex.t1 == 12000000000LL && ex.t4 == 11000000000LL);
    CHECK(ex.t2 - ex.t3 == 40000);
    // Next exchange wraps to zero. Neither stale replies nor duplicates may replace it.
    CHECK(reply(11, 0xffff, 96) == 0);
    CHECK(reply(0, 0, 13) == 0);
    CHECK(reply(11, 0, 14) == 0);
    CHECK(performExchange(&ex) && sentSequence == 0);
    CHECK(ex.t1 == 14000000000LL && ex.t4 == 13000000000LL);
    return 0;
}

static int missing_reply(void) {
    wireMode = true;
    for (int i = 0; i < 2; i++) {
        CLOCK_SYNC_EXCHANGE ex;
        CHECK(reply(i ? 11 : 0, sequenceNumber, 10) == 0);
        uint64_t start = nowUs;
        CHECK(!performExchange(&ex));
        CHECK(ex.haveSync == !i && ex.haveAnnounce == !!i);
        CHECK(nowUs - start >= 500000 && nowUs - start <= 501000);
    }
    return 0;
}

static int drift(void) {
    const int rates[] = {-500, -100, -50, 50, 100, 500};
    int failures = 0;
    for (unsigned r = 0; r < sizeof(rates) / sizeof(rates[0]); r++) {
        CHECK(initializeClockSync(123) == 0);
        estimate.state = CLOCK_SYNC_STATE_SYNCING;
        int64_t base = nowUs;
        int64_t maxError = 0;
        for (int i = 0; i < 192; i++) {
            // 100 us each way. Evaluate the true offset at the host endpoint.
            int64_t elapsed = (int64_t)nowUs + 100 - base;
            sample(elapsed * rates[r] / 1000, 100, 100);
            nowUs += 399800;
            if (i < 63)
                continue;
            int64_t expected = (int64_t)nowUs * 1000 + ((int64_t)nowUs - base) * rates[r] / 1000;
            int64_t host, client;
            CHECK(LiClockConvertClientToHost(nowUs, &host));
            CHECK(LiClockConvertHostToClient(expected, &client));
            int64_t error = llabs(host - expected);
            if (error > maxError)
                maxError = error;
            error = llabs(client - (int64_t)nowUs) * 1000;
            if (error > maxError)
                maxError = error;
        }
        fprintf(stderr, "%d ppm: peak conversion error %" PRId64 " ns\n", rates[r], maxError);
        failures += maxError > 1000;
    }
    return failures != 0;
}

static int jitter(void) {
    for (int i = 0; i < 192; i++) {
        sample(2000000, i % 4 == 0 ? 20100 : 100, i % 4 == 1 ? 10100 : 100);
        if (i < 63)
            continue;
        CLOCK_SYNC_STATS s;
        CHECK(LiGetClockSyncStats(&s) && s.state == CLOCK_SYNC_STATE_SYNCED);
        CHECK(s.resets == 0 && llabs(s.offsetNs - 2000000) <= 1000);
        CHECK(s.minRttNs == 200000 && s.avgRttNs == 200000 && s.srttNs > 200000);
    }
    return 0;
}

static int frame_history(void) {
    syncFive(0);
    uint8_t packet[18] = {1, 1};
    uint32_t first = UINT32_MAX - 511;
    uint64_t us;
    for (uint32_t i = 0; i < 1024; i++) {
        entry(packet + 2, first + i, i * 900, 1000000000LL + i * 10000000LL);
        CHECK(processFrameTimingPayload(packet, sizeof(packet)));
    }
    for (uint32_t i = 0; i < 1024; i++) {
        CHECK(LiGetFrameCaptureTimeUs((int)(first + i), i * 900, &us) == FRAME_TIMING_EXACT);
        CHECK(us == 1000000 + i * 10000);
    }
    // The anchor must advance across frame number wrap.
    CHECK(LiGetFrameCaptureTimeUs(512, 1024 * 900, &us) == FRAME_TIMING_ESTIMATED && us == 11240000);
    entry(packet + 2, 512, 1024 * 900, 11240000000LL);
    CHECK(processFrameTimingPayload(packet, sizeof(packet)));
    CHECK(LiGetFrameCaptureTimeUs((int)first, 0, &us) == FRAME_TIMING_NONE && us == 0);
    CHECK(LiGetFrameCaptureTimeUs((int)(first + 1), 900, &us) == FRAME_TIMING_EXACT && us == 1010000);
    CHECK(LiGetFrameCaptureTimeUs(512, 1024 * 900, &us) == FRAME_TIMING_EXACT && us == 11240000);
    return 0;
}

static atomic_int ready;
static void* reader(void* arg) {
    (void)arg;
    atomic_fetch_add(&ready, 1);
    while (atomic_load(&ready) != 2) {
    }
    int64_t us;
    LiClockConvertHostToClient(123000, &us);
    return NULL;
}

static int concurrent_queries(void) {
    // The first unsynced conversion changes a once-per-connection flag.
    // Repeat startup, joining both callers before reinitializing the clock.
    for (int i = 0; i < 32; i++) {
        pthread_t a, b;
        CHECK(initializeClockSync(123) == 0);
        estimate.state = CLOCK_SYNC_STATE_SYNCING;
        atomic_store(&ready, 0);
        CHECK(!pthread_create(&a, NULL, reader, NULL));
        CHECK(!pthread_create(&b, NULL, reader, NULL));
        CHECK(!pthread_join(a, NULL) && !pthread_join(b, NULL));
    }
    return 0;
}

int main(int argc, char** argv) {
    CHECK(argc == 2);
    if (!strcmp(argv[1], "ordinary_cleanup") || !strcmp(argv[1], "persistent_cleanup")) {
        CHECK(initializePlatform() == 0);
        if (!strcmp(argv[1], "ordinary_cleanup")) {
            PLT_MUTEX m;
            CHECK(PltCreateMutex(&m) == 0);
            PltDeleteMutex(&m);
        } else {
            CHECK(resetFrameTiming() == 0 && initializeClockSync(0) == 0);
            stopClockSync();
            destroyClockSync();
        }
        cleanupPlatform();
        return 0;
    }
    CHECK(initializeClockSync(123) == 0 && resetFrameTiming() == 0);
    estimate.state = CLOCK_SYNC_STATE_SYNCING;
#define RUN(name) if (!strcmp(argv[1], #name)) return name()
    RUN(protocol);
    RUN(missing_reply);
    RUN(jitter);
    RUN(drift);
    RUN(frame_history);
    RUN(log_reentry);
    RUN(uncertainty);
    RUN(expiry);
    RUN(conversion);
    RUN(step_recovery);
    RUN(frame_order);
    RUN(frame_boundaries);
    RUN(frame_truncation);
    RUN(concurrent_queries);
    return 2;
}
