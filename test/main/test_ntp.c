// Unity tests for main/ntp_math.c ([ntp]): NTP request and reply handling, timestamp conversion,
// the sample filter, and the crystal frequency correction ([freq]). The packets are built here, so
// no network or time server is needed. ntp_client.c, the networking part, isn't unit tested.

#include <stdint.h>
#include <string.h>

#include "unity.h"
#include "../../main/ntp_math.h"

// 2026-07-01 00:00:00 UTC
#define JULY0_UNIX 1782864000LL
#define JULY0_NTP ((uint64_t)(JULY0_UNIX + NTP_UNIX_EPOCH_OFFSET))
#define NONCE 0x0123456789ABCDEFULL

static void put_u64(uint8_t *p, uint64_t v)
{
    for (int i = 7; i >= 0; i--)
    {
        p[i] = (uint8_t)v;
        v >>= 8;
    }
}

// NTP timestamp for Unix microseconds (whole microseconds only round-trip exactly in tests)
static uint64_t ntp_ts(int64_t unix_us)
{
    uint64_t seconds = (uint64_t)(unix_us / 1000000 + NTP_UNIX_EPOCH_OFFSET);
    uint64_t micros = (uint64_t)(unix_us % 1000000);
    return (seconds << 32) | ((micros << 32) / 1000000);
}

// A good stratum 2 server reply to the request sent with NONCE.
static void make_reply(uint8_t *packet, int64_t receive_us, int64_t transmit_us)
{
    memset(packet, 0, NTP_PACKET_SIZE);
    packet[0] = 0x24; // LI 0, version 4, mode 4 (server)
    packet[1] = 2;
    put_u64(&packet[24], NONCE);
    put_u64(&packet[32], ntp_ts(receive_us));
    put_u64(&packet[40], ntp_ts(transmit_us));
}

static ntp_sample_t sample(int64_t local_us, int64_t rtt_us)
{
    ntp_sample_t s = {.local_us = local_us, .utc_us = local_us + 1000, .rtt_us = rtt_us};
    return s;
}

TEST_CASE("ntp_build_request is a version 4 client request carrying the nonce", "[ntp]")
{
    uint8_t packet[NTP_PACKET_SIZE];
    memset(packet, 0xAA, sizeof(packet));

    ntp_build_request(packet, NONCE);

    TEST_ASSERT_EQUAL_HEX8(0x23, packet[0]);
    for (int i = 1; i < 40; i++)
        TEST_ASSERT_EQUAL_HEX8(0, packet[i]);
    const uint8_t expected[8] = {0x01, 0x23, 0x45, 0x67, 0x89, 0xAB, 0xCD, 0xEF};
    TEST_ASSERT_EQUAL_HEX8_ARRAY(expected, &packet[40], 8);
}

TEST_CASE("ntp_timestamp_to_unix_us converts seconds and fraction", "[ntp]")
{
    // Half a second past 2026-07-01 00:00:00
    TEST_ASSERT_TRUE(ntp_timestamp_to_unix_us((JULY0_NTP << 32) | 0x80000000ULL) == JULY0_UNIX * 1000000LL + 500000);
    // The Unix epoch
    TEST_ASSERT_TRUE(ntp_timestamp_to_unix_us((uint64_t)NTP_UNIX_EPOCH_OFFSET << 32) == 0);
}

TEST_CASE("ntp_timestamp_to_unix_us carries into NTP era 1 after 2036", "[ntp]")
{
    // NTP seconds wrap to 0 at 2036-02-07 06:28:16 UTC = Unix 2085978496
    TEST_ASSERT_TRUE(ntp_timestamp_to_unix_us(0) == 2085978496LL * 1000000LL);
    TEST_ASSERT_TRUE(ntp_timestamp_to_unix_us(10ULL << 32) == 2085978506LL * 1000000LL);
}

TEST_CASE("ntp_parse_reply accepts a good reply", "[ntp]")
{
    uint8_t packet[NTP_PACKET_SIZE];
    int64_t t2 = JULY0_UNIX * 1000000LL + 30000;
    make_reply(packet, t2, t2 + 1000);

    ntp_reply_t reply;
    TEST_ASSERT_EQUAL_INT(NTP_REPLY_OK, ntp_parse_reply(packet, sizeof(packet), NONCE, &reply));
    TEST_ASSERT_TRUE(reply.receive_us == t2);
    TEST_ASSERT_TRUE(reply.transmit_us == t2 + 1000);
}

TEST_CASE("ntp_parse_reply rejects bad replies", "[ntp]")
{
    uint8_t packet[NTP_PACKET_SIZE];
    ntp_reply_t reply;
    int64_t t2 = JULY0_UNIX * 1000000LL;

    make_reply(packet, t2, t2);
    TEST_ASSERT_EQUAL_INT(NTP_REPLY_SHORT, ntp_parse_reply(packet, NTP_PACKET_SIZE - 1, NONCE, &reply));

    packet[0] = 0x23; // a client request, not a reply
    TEST_ASSERT_EQUAL_INT(NTP_REPLY_NOT_SERVER, ntp_parse_reply(packet, sizeof(packet), NONCE, &reply));

    make_reply(packet, t2, t2);
    TEST_ASSERT_EQUAL_INT(NTP_REPLY_WRONG_ORIGIN, ntp_parse_reply(packet, sizeof(packet), NONCE + 1, &reply));

    make_reply(packet, t2, t2);
    packet[1] = 0; // kiss-o'-death
    TEST_ASSERT_EQUAL_INT(NTP_REPLY_KISS, ntp_parse_reply(packet, sizeof(packet), NONCE, &reply));

    make_reply(packet, t2, t2);
    packet[0] = 0xE4; // LI 3: server clock not synchronized
    TEST_ASSERT_EQUAL_INT(NTP_REPLY_UNSYNCHRONIZED, ntp_parse_reply(packet, sizeof(packet), NONCE, &reply));

    make_reply(packet, t2, t2);
    packet[1] = 16;
    TEST_ASSERT_EQUAL_INT(NTP_REPLY_UNSYNCHRONIZED, ntp_parse_reply(packet, sizeof(packet), NONCE, &reply));

    make_reply(packet, t2, t2 - 1000); // sent before it was received
    TEST_ASSERT_EQUAL_INT(NTP_REPLY_BAD_TIMES, ntp_parse_reply(packet, sizeof(packet), NONCE, &reply));

    make_reply(packet, t2, t2);
    put_u64(&packet[32], 0);
    TEST_ASSERT_EQUAL_INT(NTP_REPLY_BAD_TIMES, ntp_parse_reply(packet, sizeof(packet), NONCE, &reply));
}

TEST_CASE("ntp_make_sample gives the RFC 4330 offset and round trip", "[ntp]")
{
    // Local clock 5 s behind UTC. Uplink 30 ms, server holds 1 ms, downlink 10 ms.
    int64_t offset = 5000000;
    int64_t t1 = 100000000;
    ntp_reply_t reply = {.receive_us = t1 + offset + 30000, .transmit_us = t1 + offset + 31000};
    int64_t t4 = t1 + 41000;

    ntp_sample_t s = ntp_make_sample(t1, t4, &reply);

    TEST_ASSERT_TRUE(s.rtt_us == 40000);
    // Half the 20 ms difference between uplink and downlink shows up as error
    TEST_ASSERT_TRUE(ntp_sample_utc_at(&s, t4) == t4 + offset + 10000);
    // Equal delays: no error
    reply.receive_us = t1 + offset + 20000;
    reply.transmit_us = t1 + offset + 21000;
    s = ntp_make_sample(t1, t4, &reply);
    TEST_ASSERT_TRUE(ntp_sample_utc_at(&s, t4 + 60000000) == t4 + 60000000 + offset);
}

TEST_CASE("ntp_filter_best is false when empty", "[ntp]")
{
    ntp_filter_t filter;
    ntp_sample_t best;
    ntp_filter_clear(&filter);
    TEST_ASSERT_FALSE(ntp_filter_best(&filter, 0, &best));
}

TEST_CASE("ntp_filter_best picks the shortest round trip", "[ntp]")
{
    ntp_filter_t filter;
    ntp_sample_t best;
    ntp_filter_clear(&filter);
    int64_t rtts[] = {180000, 26000, 230000, 41000};
    for (int i = 0; i < 4; i++)
    {
        ntp_sample_t s = sample(2000000LL * i, rtts[i]);
        ntp_filter_add(&filter, &s);
    }

    TEST_ASSERT_TRUE(ntp_filter_best(&filter, 8000000, &best));
    TEST_ASSERT_TRUE(best.rtt_us == 26000);
    TEST_ASSERT_TRUE(best.local_us == 2000000);
}

TEST_CASE("ntp_filter_best prefers a newer sample once an old one has aged", "[ntp]")
{
    ntp_filter_t filter;
    ntp_sample_t best;
    ntp_filter_clear(&filter);
    ntp_sample_t old = sample(0, 20000);
    ntp_sample_t newer = sample(1000000000, 40000);
    ntp_filter_add(&filter, &old);
    ntp_filter_add(&filter, &newer);

    // 100 s on, the old sample's bound is 10 + 1.5 ms against 20 ms: still the old one
    TEST_ASSERT_TRUE(ntp_filter_best(&filter, 100000000, &best));
    TEST_ASSERT_TRUE(best.local_us == 0);
    // 1000 s on, it is 10 + 15 ms against 20 ms: the newer one
    TEST_ASSERT_TRUE(ntp_filter_best(&filter, 1000000000, &best));
    TEST_ASSERT_TRUE(best.local_us == 1000000000);
}

TEST_CASE("ntp_filter_add drops the oldest sample once full", "[ntp]")
{
    ntp_filter_t filter;
    ntp_sample_t best;
    ntp_filter_clear(&filter);
    ntp_sample_t good = sample(0, 10000);
    ntp_filter_add(&filter, &good);
    for (int i = 1; i < NTP_FILTER_SIZE; i++)
    {
        ntp_sample_t s = sample(1000LL * i, 50000);
        ntp_filter_add(&filter, &s);
    }
    TEST_ASSERT_TRUE(ntp_filter_best(&filter, 10000, &best));
    TEST_ASSERT_TRUE(best.rtt_us == 10000);

    ntp_sample_t s = sample(1000LL * NTP_FILTER_SIZE, 50000);
    ntp_filter_add(&filter, &s);
    TEST_ASSERT_TRUE(ntp_filter_best(&filter, 10000, &best));
    TEST_ASSERT_TRUE(best.rtt_us == 50000);
}

// --- Clock model and crystal frequency correction ---

// A sample from a local clock that runs slow by ppm, with UTC 5000 s ahead of it, plus noise.
static ntp_sample_t drifting_sample(int64_t local_us, int ppm, int64_t noise_us)
{
    ntp_sample_t s = {
        .local_us = local_us,
        .utc_us = local_us + (local_us * ppm) / 1000000 + 5000000000LL + noise_us,
        .rtt_us = 30000,
    };
    return s;
}

TEST_CASE("ntp_clock_utc_at applies the frequency correction", "[ntp][freq]")
{
    ntp_clock_t clock;
    ntp_clock_init(&clock);
    ntp_sample_t s = sample(1000000, 30000);
    ntp_clock_update(&clock, &s);

    TEST_ASSERT_TRUE(ntp_clock_utc_at(&clock, 1000000 + 1000000000) == s.utc_us + 1000000000);
    clock.freq_ppb = 12000; // local clock 12 ppm slow
    TEST_ASSERT_TRUE(ntp_clock_utc_at(&clock, 1000000 + 1000000000) == s.utc_us + 1000000000 + 12000);
}

TEST_CASE("ntp_clock_update takes the first sample as it is", "[ntp][freq]")
{
    ntp_clock_t clock;
    ntp_clock_init(&clock);
    ntp_sample_t s = drifting_sample(10000000, 12, 0);

    TEST_ASSERT_TRUE(ntp_clock_update(&clock, &s) == 0);
    TEST_ASSERT_TRUE(clock.set);
    TEST_ASSERT_EQUAL_INT32(0, clock.freq_ppb);
    TEST_ASSERT_TRUE(ntp_clock_utc_at(&clock, s.local_us) == s.utc_us);
}

TEST_CASE("ntp_clock_update learns a 12 ppm slow crystal", "[ntp][freq]")
{
    ntp_clock_t clock;
    ntp_clock_init(&clock);
    int64_t residual_us = 0;

    // A sample every 64 s for two hours
    for (int k = 0; k <= 112; k++)
    {
        ntp_sample_t s = drifting_sample(10000000LL + k * 64000000LL, 12, 0);
        residual_us = ntp_clock_update(&clock, &s);
        if (k == 1)
            TEST_ASSERT_TRUE(residual_us == 768); // 12 ppm over the first 64 s
    }

    TEST_ASSERT_INT32_WITHIN(500, 12000, clock.freq_ppb);
    // ...so the clock now drifts by well under 0.1 ms between samples
    TEST_ASSERT_TRUE(residual_us >= 0 && residual_us < 100);
}

TEST_CASE("ntp_clock_update averages out sample noise", "[ntp][freq]")
{
    ntp_clock_t clock;
    ntp_clock_init(&clock);

    // Samples alternately 1.5 ms early and late, as from uneven network delay
    for (int k = 0; k <= 112; k++)
    {
        ntp_sample_t s = drifting_sample(10000000LL + k * 64000000LL, 12, (k % 2) ? 1500 : -1500);
        ntp_clock_update(&clock, &s);
    }

    TEST_ASSERT_INT32_WITHIN(1500, 12000, clock.freq_ppb);
}

TEST_CASE("ntp_clock_update treats a large jump as a step, not frequency", "[ntp][freq]")
{
    ntp_clock_t clock;
    ntp_clock_init(&clock);
    ntp_sample_t s = drifting_sample(10000000, 0, 0);
    ntp_clock_update(&clock, &s);

    s = drifting_sample(74000000, 0, 200000); // 200 ms out, 64 s later
    TEST_ASSERT_TRUE(ntp_clock_update(&clock, &s) == 200000);
    TEST_ASSERT_EQUAL_INT32(0, clock.freq_ppb);
    TEST_ASSERT_TRUE(ntp_clock_utc_at(&clock, s.local_us) == s.utc_us);
}

TEST_CASE("ntp_clock_update keeps the frequency within bounds", "[ntp][freq]")
{
    ntp_clock_t clock;
    ntp_clock_init(&clock);
    clock.freq_ppb = NTP_FREQ_MAX_PPB - 1000;
    ntp_sample_t s = drifting_sample(10000000, 0, 0);
    ntp_clock_update(&clock, &s);
    clock.freq_ppb = NTP_FREQ_MAX_PPB - 1000;

    // 100 ms ahead of the model after 64 s: 100 ms / 600 s would add 166,667 ppb
    s.local_us += 64000000;
    s.utc_us = ntp_clock_utc_at(&clock, s.local_us) + 100000;
    ntp_clock_update(&clock, &s);
    TEST_ASSERT_EQUAL_INT32(NTP_FREQ_MAX_PPB, clock.freq_ppb);
}
