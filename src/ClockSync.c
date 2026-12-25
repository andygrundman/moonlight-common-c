#include "Limelight-internal.h"

// SPTP message types and fields. See ClockSync.h for the exchange.
#define SPTP_MSG_SYNC      0x0
#define SPTP_MSG_DELAY_REQ 0x1
#define SPTP_MSG_ANNOUNCE  0xB
#define SPTP_VERSION       0x12 // minor 1, major 2

#define SPTP_FLAG_PTP_TIMESCALE     0x0008
#define SPTP_FLAG_UNICAST           0x0400
#define SPTP_FLAG_PROFILE_SPECIFIC1 0x2000
#define SPTP_FLAG_PROFILE_SPECIFIC2 0x4000 // Moonlight: reply to the request's source port
#define SPTP_TLV_ALTERNATE_RESPONSE_PORT 0x2007

#define SPTP_HEADER_SIZE     34
#define SPTP_TIMESTAMP_SIZE  10
#define SPTP_SYNC_SIZE       (SPTP_HEADER_SIZE + SPTP_TIMESTAMP_SIZE)
#define SPTP_ANNOUNCE_SIZE   (SPTP_HEADER_SIZE + 30)
#define SPTP_DELAY_REQ_SIZE  (SPTP_SYNC_SIZE + 6) // MessageLength on the wire: SYNC body + TLV
#define SPTP_DELAY_REQ_BUF   (SPTP_DELAY_REQ_SIZE + 2) // 2 trailing bytes, as the reference client sends

#define SPTP_FLAGS_POS       6
#define SPTP_CORRECTION_POS  8
#define SPTP_CLOCK_ID_POS    20
#define SPTP_PORT_NUM_POS    28
#define SPTP_SEQUENCE_POS    30
#define SPTP_LOG_INTERVAL_POS 33
#define SPTP_UTC_OFFSET_POS  (SPTP_HEADER_SIZE + 10)

// Exchange timing
#define CLOCK_SYNC_REPLY_TIMEOUT_MS   500
#define CLOCK_SYNC_FAST_INTERVAL_MS   100  // Until the window has CLOCK_SYNC_FAST_SAMPLES samples
#define CLOCK_SYNC_FAST_SAMPLES       16
#define CLOCK_SYNC_INTERVAL_MS        500
#define CLOCK_SYNC_MAX_BACKOFF_MS     5000
#define CLOCK_SYNC_BACKOFF_AFTER      5    // Consecutive failures before backing off
#define CLOCK_SYNC_POLL_SLICE_MS      50   // Upper bound on interrupt latency while waiting for replies

// Estimation
#define CLOCK_SYNC_WINDOW             64   // Samples kept (32 s at the steady interval)
#define CLOCK_SYNC_MIN_SAMPLES        5    // Samples needed before conversions are allowed
#define CLOCK_SYNC_MIN_FIT_SAMPLES    6    // Selected samples needed to estimate drift
#define CLOCK_SYNC_MIN_FIT_SPAN_NS    5000000000LL
#define CLOCK_SYNC_MAX_DRIFT_PPM      500
#define CLOCK_SYNC_MAX_DRIFT          (CLOCK_SYNC_MAX_DRIFT_PPM * 1e-6)
#define CLOCK_SYNC_MAX_AGE_US         5000000
#define CLOCK_SYNC_MAX_RTT_NS         1000000000LL
#define CLOCK_SYNC_STEP_THRESHOLD_NS  20000000LL // A sample this far off the estimate is an outlier
#define CLOCK_SYNC_SRTT_SHIFT         3    // Smoothed RTT gain is 1/8, about 4 s at the steady interval
#define CLOCK_SYNC_STEP_COUNT         3    // Consecutive outliers that mean the host clock stepped

typedef struct _CLOCK_SYNC_SAMPLE {
    int64_t clientNs;  // Midpoint of T3 and T2 on the client clock
    int64_t offsetNs;  // Host clock minus client clock
    int64_t rttNs;
    int64_t halfSpanNs; // Includes server residence time, unlike RTT
} CLOCK_SYNC_SAMPLE;

typedef struct _CLOCK_SYNC_ESTIMATE {
    int state;
    int64_t refClientNs; // Client time at which offsetNs applies
    int64_t offsetNs;    // Host clock minus client clock at refClientNs
    double drift;        // d(offset)/d(client time)
    int64_t minRttNs;
    int64_t avgRttNs;    // Mean RTT of the samples kept for the estimate (the lowest quarter)
    int64_t srttNs;      // Smoothed RTT of every exchange (EWMA), tracks current network conditions
    int64_t lastRttNs;
    int64_t jitterNs;
    int64_t uncertaintyNs; // Bound at refClientNs
    uint32_t windowSamples;
    uint32_t totalSamples;
    uint32_t requestsSent;
    uint32_t failedExchanges;
    uint32_t resets;
    uint64_t lastSampleUs;
} CLOCK_SYNC_ESTIMATE;

static PLT_MUTEX estimateLock;
static atomic_bool estimateLockCreated; // Never deleted, so LiClock* stay safe to call after the connection stops
static CLOCK_SYNC_ESTIMATE estimate;
static atomic_bool loggedNotRunning;
static atomic_bool loggedNotSynced;

static uint16_t SptpPortNumber;
static SOCKET sptpSocket = INVALID_SOCKET;
static PLT_THREAD clockSyncThread;
static bool clockSyncThreadRunning;
static uint64_t clockIdentity;
static uint16_t sequenceNumber;

// Owned by the sync thread
static CLOCK_SYNC_SAMPLE samples[CLOCK_SYNC_WINDOW];
static int sampleCount;
static int sampleNext;
static uint32_t samplesSinceReset;
static int consecutiveOutliers;

typedef struct _CLOCK_SYNC_EXCHANGE {
    int64_t t1, t2, t3, t4;
    int64_t cf1, cf2;
    uint16_t announceFlags;
    int16_t utcOffsetSec;
    bool haveSync, haveAnnounce;
} CLOCK_SYNC_EXCHANGE;

static int64_t clientNowNs(void) {
    return (int64_t)LiGetMicroseconds() * 1000;
}

static uint16_t get16(const uint8_t* p) {
    return (uint16_t)((p[0] << 8) | p[1]);
}

static uint32_t get32(const uint8_t* p) {
    return ((uint32_t)get16(p) << 16) | get16(p + 2);
}

static uint64_t get64(const uint8_t* p) {
    return ((uint64_t)get32(p) << 32) | get32(p + 4);
}

static void put16(uint8_t* p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static void put64(uint8_t* p, uint64_t v) {
    for (int i = 0; i < 8; i++) {
        p[i] = (uint8_t)(v >> (56 - 8 * i));
    }
}

// PTP timestamp: 48-bit seconds, 32-bit nanoseconds
static int64_t parseTimestamp(const uint8_t* p) {
    uint64_t sec = ((uint64_t)get16(p) << 32) | get32(p + 2);
    return (int64_t)sec * 1000000000LL + get32(p + 6);
}

// correctionField: signed nanoseconds with a 16-bit fraction, which is dropped
static int64_t parseCorrection(const uint8_t* p) {
    return (int64_t)get64(p) >> 16;
}

static void buildDelayReq(uint8_t* b, uint16_t seq) {
    memset(b, 0, SPTP_DELAY_REQ_BUF);
    b[0] = SPTP_MSG_DELAY_REQ; // sdoId 0
    b[1] = SPTP_VERSION;
    put16(b + 2, SPTP_DELAY_REQ_SIZE);
    put16(b + SPTP_FLAGS_POS, SPTP_FLAG_UNICAST | SPTP_FLAG_PROFILE_SPECIFIC1 | SPTP_FLAG_PROFILE_SPECIFIC2);
    put64(b + SPTP_CLOCK_ID_POS, clockIdentity);
    put16(b + SPTP_PORT_NUM_POS, 1);
    put16(b + SPTP_SEQUENCE_POS, seq);
    b[SPTP_LOG_INTERVAL_POS] = 0x7f;
    put16(b + SPTP_SYNC_SIZE, SPTP_TLV_ALTERNATE_RESPONSE_PORT);
    put16(b + SPTP_SYNC_SIZE + 2, 2); // TLV length, offset field only
    put16(b + SPTP_SYNC_SIZE + 4, 0); // No alternate port offset
}

static void handlePacket(const uint8_t* b, int n, int64_t rxNs, uint16_t seq, CLOCK_SYNC_EXCHANGE* ex) {
    if (n < SPTP_HEADER_SIZE || get16(b + SPTP_SEQUENCE_POS) != seq) {
        return;
    }

    switch (b[0] & 0x0f) {
    case SPTP_MSG_SYNC:
        if (n >= SPTP_SYNC_SIZE && !ex->haveSync) {
            ex->t2 = rxNs;
            ex->cf1 = parseCorrection(b + SPTP_CORRECTION_POS);
            ex->t4 = parseTimestamp(b + SPTP_HEADER_SIZE);
            ex->haveSync = true;
        }
        break;
    case SPTP_MSG_ANNOUNCE:
        if (n >= SPTP_ANNOUNCE_SIZE && !ex->haveAnnounce) {
            ex->t1 = parseTimestamp(b + SPTP_HEADER_SIZE);
            ex->cf2 = parseCorrection(b + SPTP_CORRECTION_POS);
            ex->announceFlags = get16(b + SPTP_FLAGS_POS);
            ex->utcOffsetSec = (int16_t)get16(b + SPTP_UTC_OFFSET_POS);
            ex->haveAnnounce = true;
        }
        break;
    default:
        break;
    }
}

// Returns true if both replies arrived. Never blocks for longer than CLOCK_SYNC_POLL_SLICE_MS
// at a time, so the thread notices an interrupt promptly.
static bool performExchange(CLOCK_SYNC_EXCHANGE* ex) {
    uint8_t req[SPTP_DELAY_REQ_BUF];
    uint16_t seq = sequenceNumber++;

    memset(ex, 0, sizeof(*ex));
    buildDelayReq(req, seq);

    ex->t3 = clientNowNs();
    if (send(sptpSocket, (char*)req, (int)sizeof(req), 0) < 0) {
        return false;
    }

    int64_t deadlineNs = ex->t3 + (int64_t)CLOCK_SYNC_REPLY_TIMEOUT_MS * 1000000;
    while (!(ex->haveSync && ex->haveAnnounce) && !PltIsThreadInterrupted(&clockSyncThread)) {
        int64_t leftNs = deadlineNs - clientNowNs();
        if (leftNs <= 0) {
            return false;
        }

        struct pollfd pfd;
        int timeoutMs = (int)(leftNs / 1000000) + 1;
        if (timeoutMs > CLOCK_SYNC_POLL_SLICE_MS) {
            timeoutMs = CLOCK_SYNC_POLL_SLICE_MS;
        }
        pfd.fd = sptpSocket;
        pfd.events = POLLIN;
        if (pollSockets(&pfd, 1, timeoutMs) <= 0) {
            continue;
        }

        // Drain everything that is queued. The socket is non-blocking.
        for (;;) {
            uint8_t buf[256];
            int n = (int)recv(sptpSocket, (char*)buf, (int)sizeof(buf), 0);
            if (n < 0) {
                // EWOULDBLOCK, or a pending ICMP error on the connected socket
                break;
            }
            handlePacket(buf, n, clientNowNs(), seq, ex);
        }
    }

    return ex->haveSync && ex->haveAnnounce;
}

static int64_t estimatedOffsetAt(const CLOCK_SYNC_ESTIMATE* e, int64_t clientNs) {
    return e->offsetNs + (int64_t)(e->drift * (double)(clientNs - e->refClientNs));
}

// Round up so the drift allowance is conservative even for sub-tick ages.
static int64_t driftAllowanceNs(int64_t elapsedNs) {
    const int divisor = 1000000 / CLOCK_SYNC_MAX_DRIFT_PPM;
    return (elapsedNs + divisor - 1) / divisor;
}

static bool expired(const CLOCK_SYNC_ESTIMATE* e) {
    return e->windowSamples && LiGetMicroseconds() - e->lastSampleUs >= CLOCK_SYNC_MAX_AGE_US;
}

// Readers can observe expiry even while the worker is asleep in backoff.
// Only the worker resets the sample ring, before accepting another exchange.
static CLOCK_SYNC_ESTIMATE readEstimate(void) {
    PltLockMutex(&estimateLock);
    CLOCK_SYNC_ESTIMATE e = estimate;
    PltUnlockMutex(&estimateLock);
    if (e.state != CLOCK_SYNC_STATE_STOPPED && expired(&e)) {
        e.state = CLOCK_SYNC_STATE_SYNCING;
        e.windowSamples = 0;
    }
    return e;
}

static void sortInt64(int64_t* v, int n) {
    for (int i = 1; i < n; i++) {
        int64_t x = v[i];
        int j = i - 1;
        while (j >= 0 && v[j] > x) {
            v[j + 1] = v[j];
            j--;
        }
        v[j + 1] = x;
    }
}

// Recompute the estimate from the window and publish it. Only the samples in the lowest
// quarter of RTTs are used, since queueing delay on either leg skews the offset of a sample
// by up to half of its extra RTT. With enough of them over a long enough span, a least
// squares line through them gives the drift as well.
static void updateEstimate(int64_t lastRttNs) {
    int64_t rtts[CLOCK_SYNC_WINDOW];
    int i, selectedCount, keep;
    int64_t rttThreshold, refClientNs, baseOffsetNs;
    int64_t newestClientNs = INT64_MIN;
    int64_t sumRttNs = 0;
    double sumX = 0, sumY = 0, sumXX = 0, sumXY = 0, minX = 0, maxX = 0;
    double drift = 0, offsetAtRef, sumAbsResidual = 0;

    LC_ASSERT(sampleCount > 0);

    for (i = 0; i < sampleCount; i++) {
        rtts[i] = samples[i].rttNs;
        if (samples[i].clientNs > newestClientNs) {
            newestClientNs = samples[i].clientNs;
        }
    }
    sortInt64(rtts, sampleCount);

    keep = sampleCount / 4;
    if (keep < CLOCK_SYNC_MIN_FIT_SAMPLES) {
        keep = sampleCount < CLOCK_SYNC_MIN_FIT_SAMPLES ? sampleCount : CLOCK_SYNC_MIN_FIT_SAMPLES;
    }
    rttThreshold = rtts[keep - 1];

    // Work in doubles relative to the newest sample and the first selected offset, so
    // the values stay small enough to keep full precision.
    refClientNs = newestClientNs;
    baseOffsetNs = 0;
    selectedCount = 0;
    for (i = 0; i < sampleCount; i++) {
        double x, y;
        if (samples[i].rttNs > rttThreshold) {
            continue;
        }
        if (selectedCount == 0) {
            baseOffsetNs = samples[i].offsetNs;
        }
        x = (double)(samples[i].clientNs - refClientNs);
        y = (double)(samples[i].offsetNs - baseOffsetNs);
        if (selectedCount == 0 || x < minX) {
            minX = x;
        }
        if (selectedCount == 0 || x > maxX) {
            maxX = x;
        }
        sumX += x;
        sumY += y;
        sumXX += x * x;
        sumXY += x * y;
        sumRttNs += samples[i].rttNs;
        selectedCount++;
    }

    if (selectedCount >= CLOCK_SYNC_MIN_FIT_SAMPLES && maxX - minX >= (double)CLOCK_SYNC_MIN_FIT_SPAN_NS) {
        double denom = selectedCount * sumXX - sumX * sumX;
        if (denom > 0) {
            drift = (selectedCount * sumXY - sumX * sumY) / denom;
            // A fit exactly at the limit can round a few ulps outside it.
            // Keep rejecting implausible fits caused by queueing spikes.
            if (drift > CLOCK_SYNC_MAX_DRIFT + 1e-12 || drift < -CLOCK_SYNC_MAX_DRIFT - 1e-12) {
                drift = 0;
            }
            else if (drift > CLOCK_SYNC_MAX_DRIFT) {
                drift = CLOCK_SYNC_MAX_DRIFT;
            }
            else if (drift < -CLOCK_SYNC_MAX_DRIFT) {
                drift = -CLOCK_SYNC_MAX_DRIFT;
            }
        }
    }
    offsetAtRef = (sumY - drift * sumX) / selectedCount;
    int64_t fittedOffsetNs = baseOffsetNs + (int64_t)offsetAtRef;
    int64_t uncertaintyNs = INT64_MAX;

    for (i = 0; i < sampleCount; i++) {
        double residual;
        if (samples[i].rttNs > rttThreshold) {
            continue;
        }
        // Each exchange bounds the true offset around its own midpoint.
        // Translate that interval to the fitted offset at the reference time,
        // allowing 500 ppm drift and one tick of client clock quantization.
        int64_t ageNs = refClientNs - samples[i].clientNs + samples[i].halfSpanNs;
        int64_t boundNs = llabs(samples[i].offsetNs - fittedOffsetNs) +
                          (samples[i].rttNs + 1) / 2 + driftAllowanceNs(ageNs) + 1000;
        if (boundNs < uncertaintyNs) {
            uncertaintyNs = boundNs;
        }
        residual = (double)(samples[i].offsetNs - baseOffsetNs) -
                   (offsetAtRef + drift * (double)(samples[i].clientNs - refClientNs));
        sumAbsResidual += residual < 0 ? -residual : residual;
    }

    PltLockMutex(&estimateLock);
    estimate.refClientNs = refClientNs;
    estimate.offsetNs = fittedOffsetNs;
    estimate.uncertaintyNs = uncertaintyNs;
    estimate.drift = drift;
    estimate.minRttNs = rtts[0];
    estimate.avgRttNs = sumRttNs / selectedCount;
    estimate.lastRttNs = lastRttNs;
    estimate.jitterNs = (int64_t)(sumAbsResidual / selectedCount);
    estimate.windowSamples = (uint32_t)sampleCount;
    estimate.totalSamples++;
    estimate.lastSampleUs = LiGetMicroseconds();
    bool synced = estimate.state == CLOCK_SYNC_STATE_SYNCING && samplesSinceReset >= CLOCK_SYNC_MIN_SAMPLES;
    if (synced) {
        estimate.state = CLOCK_SYNC_STATE_SYNCED;
    }
    PltUnlockMutex(&estimateLock);

    if (synced) {
        Limelog("Clock sync: synced, min RTT %lld us\n", (long long)(rtts[0] / 1000));
    }
}

static void addExchange(const CLOCK_SYNC_EXCHANGE* ex) {
    // A PTP timescale (TAI) host runs ahead of its own clock by the UTC offset
    int64_t shift = (ex->announceFlags & SPTP_FLAG_PTP_TIMESCALE) ? (int64_t)ex->utcOffsetSec * 1000000000LL : 0;
    int64_t c2s = (ex->t4 - shift) - ex->t3 - ex->cf2;
    int64_t s2c = ex->t2 - (ex->t1 - shift) - ex->cf1;
    CLOCK_SYNC_SAMPLE sample;

    sample.rttNs = c2s + s2c;
    sample.offsetNs = (c2s - s2c) / 2;
    sample.clientNs = ex->t3 + (ex->t2 - ex->t3) / 2;
    sample.halfSpanNs = ex->t2 - sample.clientNs;

    if (sample.rttNs < 0 || sample.rttNs > CLOCK_SYNC_MAX_RTT_NS) {
        return;
    }

    // The RTT does not depend on the offset, so every valid exchange counts here, outliers
    // included, and it carries over a resync.
    PltLockMutex(&estimateLock);
    if (expired(&estimate)) {
        sampleCount = sampleNext = consecutiveOutliers = 0;
        samplesSinceReset = 0;
        estimate.state = CLOCK_SYNC_STATE_SYNCING;
        estimate.windowSamples = 0;
    }
    if (estimate.srttNs == 0) {
        estimate.srttNs = sample.rttNs;
    }
    else {
        estimate.srttNs += (sample.rttNs - estimate.srttNs) / (1 << CLOCK_SYNC_SRTT_SHIFT);
    }
    PltUnlockMutex(&estimateLock);

    // Reject samples that are far off the current estimate. Several in a row means
    // the host clock stepped (it should be monotonic, but don't keep a stale estimate
    // forever if it isn't), so start over.
    if (samplesSinceReset >= CLOCK_SYNC_MIN_SAMPLES) {
        CLOCK_SYNC_ESTIMATE e;
        int64_t residual, threshold;

        PltLockMutex(&estimateLock);
        e = estimate;
        PltUnlockMutex(&estimateLock);

        residual = sample.offsetNs - estimatedOffsetAt(&e, sample.clientNs);
        if (residual < 0) {
            residual = -residual;
        }
        threshold = sample.rttNs > CLOCK_SYNC_STEP_THRESHOLD_NS ? sample.rttNs : CLOCK_SYNC_STEP_THRESHOLD_NS;
        if (residual > threshold) {
            if (++consecutiveOutliers < CLOCK_SYNC_STEP_COUNT) {
                return;
            }

            Limelog("Clock sync: host clock moved by %lld us, resyncing\n", (long long)(residual / 1000));
            sampleCount = 0;
            sampleNext = 0;
            samplesSinceReset = 0;
            PltLockMutex(&estimateLock);
            estimate.state = CLOCK_SYNC_STATE_SYNCING;
            estimate.resets++;
            PltUnlockMutex(&estimateLock);
        }
    }
    consecutiveOutliers = 0;

    samples[sampleNext] = sample;
    sampleNext = (sampleNext + 1) % CLOCK_SYNC_WINDOW;
    if (sampleCount < CLOCK_SYNC_WINDOW) {
        sampleCount++;
    }
    samplesSinceReset++;

    updateEstimate(sample.rttNs);
}

static void ClockSyncThreadProc(void* context) {
    uint32_t consecutiveFailures = 0;
    bool everReplied = false;

    while (!PltIsThreadInterrupted(&clockSyncThread)) {
        uint64_t startUs = LiGetMicroseconds();
        CLOCK_SYNC_EXCHANGE ex;
        bool ok = performExchange(&ex);
        int intervalMs;

        if (PltIsThreadInterrupted(&clockSyncThread)) {
            break;
        }

        PltLockMutex(&estimateLock);
        estimate.requestsSent++;
        if (!ok) {
            estimate.failedExchanges++;
        }
        PltUnlockMutex(&estimateLock);

        if (ok) {
            if (consecutiveFailures >= CLOCK_SYNC_BACKOFF_AFTER) {
                Limelog("Clock sync: host is responding again\n");
            }
            consecutiveFailures = 0;
            everReplied = true;
            addExchange(&ex);
        }
        else {
            consecutiveFailures++;
            if (consecutiveFailures == CLOCK_SYNC_BACKOFF_AFTER) {
                if (everReplied) {
                    Limelog("Clock sync: host stopped responding, backing off\n");
                }
                else {
                    Limelog("Clock sync: no reply from SPTP port %u (host may not support reply-to-source), backing off\n",
                            SptpPortNumber);
                }
            }
        }

        if (consecutiveFailures >= CLOCK_SYNC_BACKOFF_AFTER) {
            // Double the interval for each failure past the threshold, up to the limit
            uint32_t extra = consecutiveFailures - CLOCK_SYNC_BACKOFF_AFTER;
            intervalMs = CLOCK_SYNC_INTERVAL_MS;
            while (extra-- > 0 && intervalMs < CLOCK_SYNC_MAX_BACKOFF_MS) {
                intervalMs *= 2;
            }
            if (intervalMs > CLOCK_SYNC_MAX_BACKOFF_MS) {
                intervalMs = CLOCK_SYNC_MAX_BACKOFF_MS;
            }
        }
        else if (samplesSinceReset < CLOCK_SYNC_FAST_SAMPLES) {
            intervalMs = CLOCK_SYNC_FAST_INTERVAL_MS;
        }
        else {
            intervalMs = CLOCK_SYNC_INTERVAL_MS;
        }

        int elapsedMs = (int)((LiGetMicroseconds() - startUs) / 1000);
        if (elapsedMs < intervalMs) {
            PltSleepMsInterruptible(&clockSyncThread, intervalMs - elapsedMs);
        }
    }
}

int initializeClockSync(uint16_t sptpPort) {
    if (!estimateLockCreated) {
        int err = PltCreatePersistentMutex(&estimateLock);
        if (err != 0) {
            return err;
        }
        estimateLockCreated = true;
    }

    PltLockMutex(&estimateLock);
    memset(&estimate, 0, sizeof(estimate));
    estimate.state = CLOCK_SYNC_STATE_STOPPED;
    PltUnlockMutex(&estimateLock);

    loggedNotRunning = false;
    loggedNotSynced = false;
    SptpPortNumber = sptpPort;
    sampleCount = 0;
    sampleNext = 0;
    samplesSinceReset = 0;
    consecutiveOutliers = 0;
    return 0;
}

int startClockSync(void) {
    LC_SOCKADDR saddr;
    int err;

    LC_ASSERT(estimateLockCreated);
    LC_ASSERT(SptpPortNumber != 0);

    sptpSocket = bindUdpSocket(RemoteAddr.ss_family, &LocalAddr, AddrLen, 0, SOCK_QOS_TYPE_BEST_EFFORT);
    if (sptpSocket == INVALID_SOCKET) {
        return LastSocketError();
    }

    // Connect so that only the host's replies are delivered to this socket, and so
    // the replies come back through NAT and inbound firewalls as part of this flow.
    memcpy(&saddr, &RemoteAddr, sizeof(saddr));
    SET_PORT(&saddr, SptpPortNumber);
    if (connect(sptpSocket, (struct sockaddr*)&saddr, AddrLen) == SOCKET_ERROR) {
        err = LastSocketError();
        Limelog("Clock sync: connect() failed: %d\n", err);
        goto Fail;
    }

    if (setSocketNonBlocking(sptpSocket, true) != 0) {
        err = LastSocketError();
        Limelog("Clock sync: unable to make the socket non-blocking: %d\n", err);
        goto Fail;
    }

    PltGenerateRandomData((unsigned char*)&clockIdentity, (int)sizeof(clockIdentity));
    PltGenerateRandomData((unsigned char*)&sequenceNumber, (int)sizeof(sequenceNumber));

    PltLockMutex(&estimateLock);
    estimate.state = CLOCK_SYNC_STATE_SYNCING;
    PltUnlockMutex(&estimateLock);

    err = PltCreateThread("ClockSync", ClockSyncThreadProc, NULL, &clockSyncThread);
    if (err != 0) {
        goto Fail;
    }
    clockSyncThreadRunning = true;

    Limelog("Clock sync: using SPTP port %u\n", SptpPortNumber);
    return 0;

Fail:
    PltLockMutex(&estimateLock);
    estimate.state = CLOCK_SYNC_STATE_STOPPED;
    PltUnlockMutex(&estimateLock);
    closeSocket(sptpSocket);
    sptpSocket = INVALID_SOCKET;
    return err != 0 ? err : -1;
}

void stopClockSync(void) {
    if (clockSyncThreadRunning) {
        PltInterruptThread(&clockSyncThread);
        PltJoinThread(&clockSyncThread);
        clockSyncThreadRunning = false;
    }

    if (sptpSocket != INVALID_SOCKET) {
        closeSocket(sptpSocket);
        sptpSocket = INVALID_SOCKET;
    }

    if (estimateLockCreated) {
        PltLockMutex(&estimateLock);
        estimate.state = CLOCK_SYNC_STATE_STOPPED;
        PltUnlockMutex(&estimateLock);
    }
}

void destroyClockSync(void) {
    LC_ASSERT(!clockSyncThreadRunning);
    LC_ASSERT(sptpSocket == INVALID_SOCKET);

    // The estimate lock stays alive so the public functions remain safe to call
    // from other threads after the connection is torn down.
    SptpPortNumber = 0;
}

// Copies the estimate if conversions are possible, logging once per connection if not
static bool getSyncedEstimate(CLOCK_SYNC_ESTIMATE* e) {
    if (!estimateLockCreated) {
        return false;
    }

    *e = readEstimate();
    if (e->state == CLOCK_SYNC_STATE_SYNCED) {
        return true;
    }

    if (e->state == CLOCK_SYNC_STATE_STOPPED) {
        if (!atomic_exchange(&loggedNotRunning, true)) {
            Limelog("Clock sync is not running\n");
        }
    }
    else if (!atomic_exchange(&loggedNotSynced, true)) {
        Limelog("Clock sync is not synced yet\n");
    }
    return false;
}

bool LiClockConvertHostToClient(int64_t hostNs, int64_t* clientUs) {
    CLOCK_SYNC_ESTIMATE e;
    int64_t approxClientNs;

    if (!getSyncedEstimate(&e)) {
        return false;
    }

    // client = host - offset(client). The offset depends on the client time only
    // through drift (< 500 ppm), so evaluating it at an approximate client time is
    // accurate to well under a nanosecond for any realistic distance from refClientNs.
    approxClientNs = hostNs - e.offsetNs;
    *clientUs = (hostNs - estimatedOffsetAt(&e, approxClientNs)) / 1000;
    return true;
}

bool LiClockConvertClientToHost(int64_t clientUs, int64_t* hostNs) {
    CLOCK_SYNC_ESTIMATE e;
    int64_t clientNs = clientUs * 1000;

    if (!getSyncedEstimate(&e)) {
        return false;
    }

    *hostNs = clientNs + estimatedOffsetAt(&e, clientNs);
    return true;
}

bool LiGetClockSyncStats(PCLOCK_SYNC_STATS stats) {
    CLOCK_SYNC_ESTIMATE e;

    memset(stats, 0, sizeof(*stats));
    if (!estimateLockCreated) {
        stats->state = CLOCK_SYNC_STATE_STOPPED;
        return false;
    }

    e = readEstimate();
    stats->state = e.state;
    if (e.windowSamples) {
        int64_t nowNs = clientNowNs();
        stats->offsetNs = estimatedOffsetAt(&e, nowNs);
        stats->driftPpm = e.drift * 1e6;
        // Allow both real clock drift and movement of our fitted line.
        stats->uncertaintyNs = e.uncertaintyNs + llabs(stats->offsetNs - e.offsetNs) +
                               driftAllowanceNs(llabs(nowNs - e.refClientNs));
    }
    stats->minRttNs = e.minRttNs;
    stats->avgRttNs = e.avgRttNs;
    stats->srttNs = e.srttNs;
    stats->lastRttNs = e.lastRttNs;
    stats->jitterNs = e.jitterNs;
    stats->windowSamples = e.windowSamples;
    stats->totalSamples = e.totalSamples;
    stats->requestsSent = e.requestsSent;
    stats->failedExchanges = e.failedExchanges;
    stats->resets = e.resets;
    stats->lastSampleUs = e.lastSampleUs;
    return e.state != CLOCK_SYNC_STATE_STOPPED;
}
