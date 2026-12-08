// NTP packet handling, sample filter and crystal frequency model for ntp_client.c.
//
// How an NTP exchange measures the time (RFC 4330 section 5):
//   T1  the client sends a request          (client clock)
//   T2  the server receives it              (server clock, UTC)
//   T3  the server sends its reply          (server clock, UTC)
//   T4  the client receives the reply       (client clock)
// The network delay is the round trip less the time the server held the request:
//   rtt = (T4 - T1) - (T3 - T2)
// Assuming the request and the reply took equally long, the server's midpoint (T2 + T3) / 2 and
// the client's midpoint (T1 + T4) / 2 are the same instant. ntp_make_sample() keeps that pair of
// times as a sample. If the two directions took different times, the sample is wrong by half the
// difference, which is at most rtt / 2; that's why the filter prefers samples with a short rtt.
//
// The client times T1 and T4 on the esp_timer clock (microseconds since boot), not on system
// time, so the measurement isn't affected by the client's own corrections to system time.

#include "ntp_math.h"

#include <string.h>

// Packet field offsets (RFC 4330 section 4). Each timestamp is 8 bytes, big-endian.
#define NTP_OFFSET_ORIGIN 24
#define NTP_OFFSET_RECEIVE 32
#define NTP_OFFSET_TRANSMIT 40

// First byte of the packet: leap indicator (top 2 bits), version (next 3) and mode (low 3).
// LI 0 (no warning), version 4, mode 3 (client)
#define NTP_REQUEST_FLAGS 0x23
#define NTP_MODE_SERVER 4
#define NTP_LI_UNSYNCHRONIZED 3
#define NTP_MAX_STRATUM 15

// NTP sends multi-byte numbers big-endian (most significant byte first).
static uint64_t read_u64_be(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 0; i < 8; i++)
    {
        v = (v << 8) | p[i];
    }
    return v;
}

static void write_u64_be(uint8_t *p, uint64_t v)
{
    for (int i = 7; i >= 0; i--)
    {
        p[i] = (uint8_t)(v & 0xFF);
        v >>= 8;
    }
}

// A request is 48 bytes, all zero apart from the first byte and the transmit timestamp. A client
// doesn't need to send its real time: the server only copies the transmit timestamp back.
void ntp_build_request(uint8_t packet[NTP_PACKET_SIZE], uint64_t nonce)
{
    memset(packet, 0, NTP_PACKET_SIZE);
    packet[0] = NTP_REQUEST_FLAGS;
    write_u64_be(&packet[NTP_OFFSET_TRANSMIT], nonce);
}

// An NTP timestamp is a 64-bit fixed-point number: the top 32 bits are whole seconds since
// 1900-01-01 00:00 UTC, and the low 32 bits are the fraction of a second in units of 1/2^32 s
// (about 0.23 ns). The 32-bit seconds count wraps in February 2036 (the start of "era 1").
int64_t ntp_timestamp_to_unix_us(uint64_t timestamp)
{
    uint32_t seconds = (uint32_t)(timestamp >> 32);
    uint64_t fraction = timestamp & 0xFFFFFFFFULL;

    int64_t unix_seconds = (int64_t)seconds - NTP_UNIX_EPOCH_OFFSET;
    if (seconds < 0x80000000UL)
    {
        unix_seconds += 0x100000000LL; // era 1
    }
    // Fraction to microseconds: fraction * 10^6 / 2^32, rounded to nearest (+ 2^31 before >> 32).
    int64_t micros = (int64_t)((fraction * 1000000ULL + 0x80000000ULL) >> 32);
    return unix_seconds * 1000000LL + micros;
}

// Checks, in order: long enough, sent by a server, answers this request (the origin timestamp is
// our nonce), not a refusal, the server's own clock is synchronized, and the timestamps are sane.
ntp_reply_status_t ntp_parse_reply(const uint8_t *packet, size_t length, uint64_t nonce, ntp_reply_t *reply)
{
    if (length < NTP_PACKET_SIZE)
        return NTP_REPLY_SHORT;
    if ((packet[0] & 0x07) != NTP_MODE_SERVER)
        return NTP_REPLY_NOT_SERVER;
    if (read_u64_be(&packet[NTP_OFFSET_ORIGIN]) != nonce)
        return NTP_REPLY_WRONG_ORIGIN;

    uint8_t leap = packet[0] >> 6;
    uint8_t stratum = packet[1];
    if (stratum == 0)
        return NTP_REPLY_KISS;
    if (leap == NTP_LI_UNSYNCHRONIZED || stratum > NTP_MAX_STRATUM)
        return NTP_REPLY_UNSYNCHRONIZED;

    uint64_t receive = read_u64_be(&packet[NTP_OFFSET_RECEIVE]);
    uint64_t transmit = read_u64_be(&packet[NTP_OFFSET_TRANSMIT]);
    if (receive == 0 || transmit == 0)
        return NTP_REPLY_BAD_TIMES;

    reply->receive_us = ntp_timestamp_to_unix_us(receive);
    reply->transmit_us = ntp_timestamp_to_unix_us(transmit);
    if (reply->transmit_us < reply->receive_us)
        return NTP_REPLY_BAD_TIMES;
    return NTP_REPLY_OK;
}

// sent_local_us is T1, received_local_us is T4, and the reply holds T2 and T3 (see the top of
// this file).
ntp_sample_t ntp_make_sample(int64_t sent_local_us, int64_t received_local_us, const ntp_reply_t *reply)
{
    ntp_sample_t sample;
    int64_t held_us = reply->transmit_us - reply->receive_us; // T3 - T2

    sample.local_us = sent_local_us + (received_local_us - sent_local_us) / 2;
    sample.utc_us = reply->receive_us + held_us / 2;
    sample.rtt_us = (received_local_us - sent_local_us) - held_us;
    if (sample.rtt_us < 0)
        sample.rtt_us = 0; // timestamp resolution on a very short path
    return sample;
}

// Assumes the local clock runs at exactly the right rate since the sample (no frequency correction).
int64_t ntp_sample_utc_at(const ntp_sample_t *sample, int64_t local_us)
{
    return sample->utc_us + (local_us - sample->local_us);
}

const char *ntp_reply_status_name(ntp_reply_status_t status)
{
    switch (status)
    {
        case NTP_REPLY_OK: return "ok";
        case NTP_REPLY_SHORT: return "too short";
        case NTP_REPLY_NOT_SERVER: return "not a server reply";
        case NTP_REPLY_WRONG_ORIGIN: return "doesn't match the request";
        case NTP_REPLY_KISS: return "kiss-o'-death";
        case NTP_REPLY_UNSYNCHRONIZED: return "server not synchronized";
        case NTP_REPLY_BAD_TIMES: return "bad timestamps";
    }
    return "unknown";
}

void ntp_filter_clear(ntp_filter_t *filter)
{
    memset(filter, 0, sizeof(*filter));
}

// The filter is a ring buffer: next is where the next sample goes, wrapping round to 0, so once it
// is full each new sample overwrites the oldest.
void ntp_filter_add(ntp_filter_t *filter, const ntp_sample_t *sample)
{
    filter->samples[filter->next] = *sample;
    filter->next = (filter->next + 1) % NTP_FILTER_SIZE;
    if (filter->count < NTP_FILTER_SIZE)
        filter->count++;
}

// Largest error the sample can have at now_local_us, in microseconds: half its round trip (uneven
// network delay), plus 15 ppm of the time since it was taken (how far the local clock may have
// drifted since). An old sample with a short round trip can still lose to a new one with a
// slightly longer round trip.
static int64_t error_bound_us(const ntp_sample_t *sample, int64_t now_local_us)
{
    int64_t age_us = now_local_us - sample->local_us;
    if (age_us < 0)
        age_us = 0;
    return sample->rtt_us / 2 + (age_us * NTP_FILTER_DRIFT_PPM) / 1000000;
}

void ntp_clock_init(ntp_clock_t *clock)
{
    memset(clock, 0, sizeof(*clock));
}

// UTC = UTC at the last sample + local time elapsed since + the frequency correction on that
// elapsed time. For example, 1000 s after the sample with freq_ppb = +10000 (10 ppm), UTC is
// 1000.01 s after it.
int64_t ntp_clock_utc_at(const ntp_clock_t *clock, int64_t local_us)
{
    int64_t elapsed_us = local_us - clock->local_us;
    return clock->utc_us + elapsed_us + (elapsed_us * clock->freq_ppb) / 1000000000LL;
}

// Each update compares the new sample with what the model predicted for the same moment. If the
// model ran slow, the residual is positive and the frequency goes up a little; if fast, down. This
// is a simple frequency-locked loop. The model is then moved onto the sample, so system time
// follows each sample used, and the frequency only stops the drift between samples.
int64_t ntp_clock_update(ntp_clock_t *clock, const ntp_sample_t *sample)
{
    if (!clock->set)
    {
        clock->set = true;
        clock->local_us = sample->local_us;
        clock->utc_us = sample->utc_us;
        clock->first_local_us = sample->local_us;
        return 0;
    }

    int64_t residual_us = sample->utc_us - ntp_clock_utc_at(clock, sample->local_us);
    int64_t residual_abs_us = (residual_us < 0) ? -residual_us : residual_us;
    // Learn only from a sample newer than the model's, and only from a residual small enough to be
    // drift. A larger one (a server change, or a clock step) moves the model without touching the
    // frequency.
    if (sample->local_us > clock->local_us && residual_abs_us <= NTP_FREQ_MAX_RESIDUAL_US)
    {
        // The residual is (frequency error x interval) plus the noise of two samples. Adding
        // residual / tau to the frequency removes interval / tau of the error each time, so the
        // frequency settles over tau, and the noise mostly cancels from one sample to the next.
        int64_t tau_us = sample->local_us - clock->first_local_us;
        if (tau_us < NTP_FREQ_TAU_MIN_S * 1000000LL)
            tau_us = NTP_FREQ_TAU_MIN_S * 1000000LL;
        if (tau_us > NTP_FREQ_TAU_MAX_S * 1000000LL)
            tau_us = NTP_FREQ_TAU_MAX_S * 1000000LL;

        int64_t freq_ppb = clock->freq_ppb + (residual_us * 1000000000LL) / tau_us;
        if (freq_ppb > NTP_FREQ_MAX_PPB)
            freq_ppb = NTP_FREQ_MAX_PPB;
        if (freq_ppb < -NTP_FREQ_MAX_PPB)
            freq_ppb = -NTP_FREQ_MAX_PPB;
        clock->freq_ppb = (int32_t)freq_ppb;
    }

    clock->local_us = sample->local_us;
    clock->utc_us = sample->utc_us;
    return residual_us;
}

// The sample with the smallest error_bound_us() at now_local_us.
bool ntp_filter_best(const ntp_filter_t *filter, int64_t now_local_us, ntp_sample_t *best)
{
    if (filter->count == 0)
        return false;

    int best_index = 0;
    int64_t best_bound = error_bound_us(&filter->samples[0], now_local_us);
    for (int i = 1; i < filter->count; i++)
    {
        int64_t bound = error_bound_us(&filter->samples[i], now_local_us);
        if (bound < best_bound)
        {
            best_bound = bound;
            best_index = i;
        }
    }
    *best = filter->samples[best_index];
    return true;
}
