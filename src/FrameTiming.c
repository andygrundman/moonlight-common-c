#include "Limelight-internal.h"

#define FRAME_TIMING_VERSION     1
#define FRAME_TIMING_ENTRY_SIZE  16
#define FRAME_TIMING_MAX_ENTRIES 64

// Exact entries kept, indexed by frame number
#define FRAME_TIMING_HISTORY     1024

// Furthest from the newest entry that a capture time is estimated (60 s at 90 kHz)
#define FRAME_TIMING_MAX_ESTIMATE_TICKS (60 * 90000)

#define RTP_CLOCK_HZ 90000

typedef struct _FRAME_TIMING_ENTRY {
    bool valid;
    uint32_t frameNumber;
    uint32_t rtpTimestamp;
    int64_t captureNs;
} FRAME_TIMING_ENTRY;

static PLT_MUTEX timingLock;
static bool timingLockCreated; // Never deleted, so lookups stay safe after the connection stops
static FRAME_TIMING_ENTRY history[FRAME_TIMING_HISTORY];
static FRAME_TIMING_ENTRY newest;
static bool loggedFirstPacket;
static bool loggedBadPacket;

int resetFrameTiming(void) {
    if (!timingLockCreated) {
        int err = PltCreateMutex(&timingLock);
        if (err != 0) {
            return err;
        }
        timingLockCreated = true;
    }

    PltLockMutex(&timingLock);
    memset(history, 0, sizeof(history));
    memset(&newest, 0, sizeof(newest));
    PltUnlockMutex(&timingLock);

    loggedFirstPacket = false;
    loggedBadPacket = false;
    return 0;
}

bool processFrameTimingPayload(const uint8_t* payload, int length) {
    BYTE_BUFFER bb;
    uint8_t version, count;
    FRAME_TIMING_ENTRY entries[FRAME_TIMING_MAX_ENTRIES];

    if (!timingLockCreated || length < 2) {
        goto Malformed;
    }

    BbInitializeWrappedBuffer(&bb, (char*)payload, 0, length, BYTE_ORDER_LITTLE);
    BbGet8(&bb, &version);
    BbGet8(&bb, &count);
    if (version != FRAME_TIMING_VERSION) {
        if (!loggedBadPacket) {
            loggedBadPacket = true;
            Limelog("Frame timing: ignoring unknown version %u\n", version);
        }
        return false;
    }
    if (count == 0 || count > FRAME_TIMING_MAX_ENTRIES || length < 2 + count * FRAME_TIMING_ENTRY_SIZE) {
        goto Malformed;
    }

    for (int i = 0; i < count; i++) {
        uint64_t captureNs;

        BbGet32(&bb, &entries[i].frameNumber);
        BbGet32(&bb, &entries[i].rtpTimestamp);
        BbGet64(&bb, &captureNs);
        entries[i].captureNs = (int64_t)captureNs;
        entries[i].valid = true;
    }

    PltLockMutex(&timingLock);
    for (int i = 0; i < count; i++) {
        history[entries[i].frameNumber % FRAME_TIMING_HISTORY] = entries[i];

        // Packets are unreliable and may arrive out of order, so only move the
        // estimation anchor forward.
        if (!newest.valid || (int32_t)(entries[i].frameNumber - newest.frameNumber) > 0) {
            newest = entries[i];
        }
    }
    PltUnlockMutex(&timingLock);

    if (!loggedFirstPacket) {
        loggedFirstPacket = true;
        Limelog("Frame timing: receiving capture timestamps from the host\n");
    }
    return true;

Malformed:
    if (!loggedBadPacket) {
        loggedBadPacket = true;
        Limelog("Frame timing: ignoring malformed packet of %d bytes\n", length);
    }
    return false;
}

int LiGetFrameCaptureTimeUs(int frameNumber, uint32_t rtpTimestamp, uint64_t* frameCaptureUs) {
    FRAME_TIMING_ENTRY exact, anchor;
    int32_t deltaTicks;
    int64_t captureClientUs = 0;
    *frameCaptureUs = 0;

    if (!timingLockCreated) {
        return FRAME_TIMING_NONE;
    }

    PltLockMutex(&timingLock);
    exact = history[(uint32_t)frameNumber % FRAME_TIMING_HISTORY];
    anchor = newest;
    PltUnlockMutex(&timingLock);

    if (exact.valid && exact.frameNumber == (uint32_t)frameNumber) {
        if (LiClockConvertHostToClient(exact.captureNs, &captureClientUs)) {
            *frameCaptureUs = (uint64_t)captureClientUs;
            return FRAME_TIMING_EXACT;
        }
    }

    if (!anchor.valid) {
        return FRAME_TIMING_NONE;
    }

    // The host derives the RTP timestamp from the capture time at 90 kHz, so
    // any frame's capture time follows from one entry, to within half a tick
    // (about 5.6 us). Signed difference handles RTP timestamp wraparound.
    deltaTicks = (int32_t)(rtpTimestamp - anchor.rtpTimestamp);
    if (deltaTicks > FRAME_TIMING_MAX_ESTIMATE_TICKS || deltaTicks < -FRAME_TIMING_MAX_ESTIMATE_TICKS) {
        return FRAME_TIMING_NONE;
    }

    int64_t hostCaptureNs = anchor.captureNs + (int64_t)deltaTicks * 1000000000LL / RTP_CLOCK_HZ;
    if (LiClockConvertHostToClient(hostCaptureNs, &captureClientUs)) {
        *frameCaptureUs = (uint64_t)captureClientUs;
        return FRAME_TIMING_ESTIMATED;
    }

    return FRAME_TIMING_NONE;
}
