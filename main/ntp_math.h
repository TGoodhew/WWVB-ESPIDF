// NTP packet handling, sample selection and the crystal frequency model for the firmware's own
// SNTP client (RFC 4330). Pure functions with no ESP-IDF dependencies, so they can be unit tested
// (test/main/test_ntp.c). ntp_math.c explains how an NTP exchange measures the time.
//
// Units: times are int64_t microseconds. "local" times are on the esp_timer clock (microseconds
// since boot); "utc" times are Unix time (microseconds since 1970-01-01 00:00 UTC).
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NTP_PACKET_SIZE 48
// Seconds from the NTP epoch (1900-01-01) to the Unix epoch (1970-01-01)
#define NTP_UNIX_EPOCH_OFFSET 2208988800LL
// Number of recent samples the filter chooses from
#define NTP_FILTER_SIZE 8
// Assumed worst-case drift of the local clock since a sample was taken, as ntpd's PHI (15 ppm)
#define NTP_FILTER_DRIFT_PPM 15
// Time constant of the frequency correction: the time since the first sync, kept between these.
// Short at first so the crystal's error is learned quickly, then long so the noise in each sample
// (a few ms) averages out.
#define NTP_FREQ_TAU_MIN_S 600
#define NTP_FREQ_TAU_MAX_S 3600
// A sample this far from the clock model is treated as a step, not as frequency error (ntpd's
// step threshold).
#define NTP_FREQ_MAX_RESIDUAL_US 128000
// Largest frequency correction, far beyond any working crystal.
#define NTP_FREQ_MAX_PPB 500000

typedef enum
{
    NTP_REPLY_OK = 0,
    NTP_REPLY_SHORT,          // fewer than 48 bytes
    NTP_REPLY_NOT_SERVER,     // mode isn't 4 (server)
    NTP_REPLY_WRONG_ORIGIN,   // doesn't answer our request (stale or spoofed)
    NTP_REPLY_KISS,           // stratum 0: kiss-o'-death, the server refused
    NTP_REPLY_UNSYNCHRONIZED, // the server says its own clock isn't set
    NTP_REPLY_BAD_TIMES,      // missing timestamps, or sent before received
} ntp_reply_status_t;

// Server timestamps from a reply, as Unix time in microseconds.
typedef struct
{
    int64_t receive_us;  // when the server received the request (T2)
    int64_t transmit_us; // when the server sent the reply (T3)
} ntp_reply_t;

// One request and reply. local_us is the midpoint of send and receive on the local monotonic
// clock (esp_timer), and utc_us is the server's midpoint, so UTC at local_us is utc_us. That is
// the RFC 4330 offset; it's wrong by half the difference between the uplink and downlink delay,
// which can be at most half the round trip.
typedef struct
{
    int64_t local_us;
    int64_t utc_us;
    int64_t rtt_us; // round trip, less the time the server held the request
} ntp_sample_t;

// The last NTP_FILTER_SIZE samples, as a ring buffer.
typedef struct
{
    ntp_sample_t samples[NTP_FILTER_SIZE];
    int count; // samples held, up to NTP_FILTER_SIZE
    int next;  // index the next sample is written to
} ntp_filter_t;

// Model of UTC against the local clock: the last sample used, and how much faster UTC runs than
// the local clock (the board crystal's error, with the sign flipped). Between NTP replies system
// time is kept on this model, so it doesn't drift with the crystal.
typedef struct
{
    bool set;               // false until the first sample has been used
    int64_t local_us;       // the last sample used: local time...
    int64_t utc_us;         // ...and UTC at that local time
    int64_t first_local_us; // the first sample used, for the time constant
    int32_t freq_ppb;       // parts per billion; positive when the local clock runs slow
} ntp_clock_t;

// Fill a client request. The transmit timestamp carries a random nonce instead of the time: the
// server copies it into the reply's origin timestamp, which matches the reply to the request.
void ntp_build_request(uint8_t packet[NTP_PACKET_SIZE], uint64_t nonce);

// Check a reply to the request sent with nonce, and return its server timestamps.
ntp_reply_status_t ntp_parse_reply(const uint8_t *packet, size_t length, uint64_t nonce, ntp_reply_t *reply);

// Convert a 64-bit NTP timestamp to Unix microseconds. Seconds below 2^31 are taken to be in NTP
// era 1 (from 2036-02-07), so this is right from 1968 to 2104.
int64_t ntp_timestamp_to_unix_us(uint64_t timestamp);

// Make a sample from the local send and receive times (esp_timer) and the reply.
ntp_sample_t ntp_make_sample(int64_t sent_local_us, int64_t received_local_us, const ntp_reply_t *reply);

// UTC at a given local time, by the sample.
int64_t ntp_sample_utc_at(const ntp_sample_t *sample, int64_t local_us);

const char *ntp_reply_status_name(ntp_reply_status_t status);

void ntp_filter_clear(ntp_filter_t *filter);
// Add a sample, replacing the oldest once the filter holds NTP_FILTER_SIZE.
void ntp_filter_add(ntp_filter_t *filter, const ntp_sample_t *sample);
// Pick the sample whose error can be largest by the least: half its round trip, plus how far the
// local clock may have drifted since it was taken. False if the filter is empty.
bool ntp_filter_best(const ntp_filter_t *filter, int64_t now_local_us, ntp_sample_t *best);

void ntp_clock_init(ntp_clock_t *clock);
// UTC at a given local time, by the model. Only meaningful once a sample has been used.
int64_t ntp_clock_utc_at(const ntp_clock_t *clock, int64_t local_us);
// Move the model onto a new sample. The difference between the sample and the model (returned, in
// microseconds) is the error built up since the last sample; a share of it, the interval over the
// time constant, goes into the frequency. Returns 0 for the first sample.
int64_t ntp_clock_update(ntp_clock_t *clock, const ntp_sample_t *sample);
