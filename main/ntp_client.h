// The firmware's own SNTP client. lwIP's client sets the clock from a single reply, and over
// Wi-Fi one reply in a few comes back with a much slower uplink than downlink, which sets the
// clock tens of ms wrong (measured against GPS). This one keeps the last few replies and sets the
// clock from the one with the shortest round trip, the way ntpd's clock filter does. Between
// replies it keeps system time on UTC by correcting for the board crystal's frequency error,
// learned from how far the clock had drifted at each reply.
#pragma once

#include <stdint.h>
#include <sys/time.h>

// Called from the client task each time it sets system time, with the time it set and the round
// trip of the reply it used.
typedef void (*ntp_sync_cb_t)(const struct timeval *tv, int64_t rtt_us);

// Start the client task. Until the first sync it sends a burst of requests 2 s apart and sets the
// clock from the best; after that it sends one request every poll_seconds.
void ntp_client_start(const char *server, uint32_t poll_seconds, ntp_sync_cb_t on_sync);

// The crystal correction the client is applying, in parts per billion: positive when the board
// clock runs slow and system time is being moved ahead to keep up with UTC.
int32_t ntp_client_frequency_ppb(void);
