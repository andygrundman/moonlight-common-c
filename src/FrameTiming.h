#pragma once

// Frame timing metadata: maps each video frame's RTP timestamp to its capture
// time on the host clock (the SPTP monotonic timescale, see ClockSync.h).
//
// Requested with STREAM_CONFIGURATION.frameTimingIntervalMs, which is sent to
// the host as x-ml-video.enableFrameTiming:
//   0       off
//   1       every frame
//   N >= 2  the newest frame, at most once every N ms
//
// The host sends control packet 0x0319, unreliable on ENet channel 0x07.
// Payload, little-endian, after the control header:
//   u8   version (1)
//   u8   count (1 to 64)
//   count entries of:
//     u32  frame index (DECODE_UNIT.frameNumber)
//     u32  RTP timestamp, 90 kHz (DECODE_UNIT.rtpTimestamp)
//     i64  capture time in ns on the host clock
//
// Entries are sent by the host's control thread and may arrive up to ~150 ms
// after the frame itself.
//
// Thread safety: the control stream thread stores entries under a mutex, so
// LiGetFrameCaptureTimeUs() may be called from any thread.

#define FRAME_TIMING_PACKET_TYPE 0x0319

// Clears all entries. Called at the start and end of each connection.
int resetFrameTiming(void);

// Parses a frame timing payload (the bytes after the control packet type).
// Returns false if the payload is malformed or of an unknown version.
bool processFrameTimingPayload(const uint8_t* payload, int length);
