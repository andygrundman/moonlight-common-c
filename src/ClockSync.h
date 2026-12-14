#pragma once

// SPTP (Simple Unicast PTP) clock sync client.
//
// Measures the offset between the host's monotonic clock and this client's
// LiGetMicroseconds() clock by exchanging SPTP messages with the host's
// responder (advertised as SptpPort in /serverinfo):
//
//   client -> DELAY_REQ   T3 = client TX time
//   server -> SYNC        T4 = server RX time (originTimestamp), CF1
//   server -> ANNOUNCE    T1 = server TX time of the SYNC (originTimestamp), CF2
//
//   C2S = T4 - T3 - CF2
//   S2C = T2 - T1 - CF1          (T2 = client RX time of the SYNC)
//   RTT = C2S + S2C
//   host - client = (C2S - S2C) / 2
//
// The request carries the ProfileSpecific2 flag in addition to the standard
// SPTP Unicast | ProfileSpecific1 flags. It asks the host to send both the
// SYNC and the ANNOUNCE back to the request's source address and port, so
// the client needs no inbound port and works through NAT. Hosts that do not
// understand the flag ignore the request, and clock sync stays unsynced.
//
// Thread safety: the sync thread publishes its estimate under a mutex, so the
// public LiClock* functions may be called from any thread.

int initializeClockSync(uint16_t sptpPort);
int startClockSync(void);
void stopClockSync(void);
void destroyClockSync(void);
