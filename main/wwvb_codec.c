#include "wwvb_codec.h"

#include <time.h>

uint16_t BitsEncoder(uint16_t n)
{
    uint16_t result = 0;

    const uint8_t div1 = n / 100;
    const uint8_t div2 = (n - (div1 * 100)) / 10;
    const uint8_t mod = n % 10;

    result = (div1 & 0xF) << 8;
    result |= (div2 & 0xF) << 4;
    result |= (mod & 0xF);

    return result;
}

void encodeYear(uint16_t year, uint8_t *signal)
{
    int yearBCD = year % 100;
    uint16_t bitsResult = BitsEncoder(yearBCD);

    signal[45] = (bitsResult & 0x80) >> 7;
    signal[46] = (bitsResult & 0x40) >> 6;
    signal[47] = (bitsResult & 0x20) >> 5;
    signal[48] = (bitsResult & 0x10) >> 4;
    signal[50] = (bitsResult & 0x08) >> 3;
    signal[51] = (bitsResult & 0x04) >> 2;
    signal[52] = (bitsResult & 0x02) >> 1;
    signal[53] = (bitsResult & 0x01);
}

void encodeDayOfYear(uint16_t dayOfYear, uint8_t *signal)
{
    uint16_t bitsResult = BitsEncoder(dayOfYear);

    signal[22] = (bitsResult & 0x0200) >> 9;
    signal[23] = (bitsResult & 0x0100) >> 8;
    signal[25] = (bitsResult & 0x0080) >> 7;
    signal[26] = (bitsResult & 0x0040) >> 6;
    signal[27] = (bitsResult & 0x0020) >> 5;
    signal[28] = (bitsResult & 0x0010) >> 4;
    signal[30] = (bitsResult & 0x0008) >> 3;
    signal[31] = (bitsResult & 0x0004) >> 2;
    signal[32] = (bitsResult & 0x0002) >> 1;
    signal[33] = (bitsResult & 0x0001);
}

void encodeHour(uint8_t hour, uint8_t *signal)
{
    uint16_t bitsResult = BitsEncoder(hour);

    signal[12] = (bitsResult & 0x20) >> 5;
    signal[13] = (bitsResult & 0x10) >> 4;
    signal[15] = (bitsResult & 0x08) >> 3;
    signal[16] = (bitsResult & 0x04) >> 2;
    signal[17] = (bitsResult & 0x02) >> 1;
    signal[18] = (bitsResult & 0x01);
}

void encodeMinute(uint8_t minute, uint8_t *signal)
{
    uint16_t bitsResult = BitsEncoder(minute);

    signal[1] = (bitsResult & 0x40) >> 6;
    signal[2] = (bitsResult & 0x20) >> 5;
    signal[3] = (bitsResult & 0x10) >> 4;
    signal[5] = (bitsResult & 0x08) >> 3;
    signal[6] = (bitsResult & 0x04) >> 2;
    signal[7] = (bitsResult & 0x02) >> 1;
    signal[8] = (bitsResult & 0x01);
}

void setMarkersAndIndicators(uint8_t *signal)
{
    signal[0] = 2;
    signal[9] = 2;
    signal[19] = 2;
    signal[29] = 2;
    signal[39] = 2;
    signal[49] = 2;
    signal[59] = 2;

    signal[4] = 0;
    signal[10] = 0;
    signal[11] = 0;
    signal[14] = 0;
    signal[20] = 0;
    signal[21] = 0;
    signal[24] = 0;
    signal[34] = 0;
    signal[35] = 0;
    signal[44] = 0;
    signal[54] = 0;
}

// DUT1 (UT1 - UTC) is sent as +0.0 s. Slots 36-38 carry the sign and must be 101 (positive) or
// 010 (negative); 000 isn't a valid pattern. Slots 40-43 are the magnitude in tenths of a second.
void setDUT1(uint8_t *signal)
{
    signal[36] = 1;
    signal[37] = 0;
    signal[38] = 1;
    signal[40] = 0;
    signal[41] = 0;
    signal[42] = 0;
    signal[43] = 0;
}

void setLeapYear(uint16_t year, uint8_t *signal)
{
    struct tm time_in = {0};
    time_in.tm_year = year - 1900;
    time_in.tm_mon = 2;
    time_in.tm_mday = 0;
    time_in.tm_hour = 12; // Noon, so a local DST change cannot move the day

    mktime(&time_in);
    signal[55] = (time_in.tm_mday == 29) ? 1 : 0;
}

void setLeapSecond(bool IsLeap, uint8_t *signal)
{
    signal[56] = IsLeap ? 1 : 0;
}

// NIST SP 432: bit 57 is the DST status at 24:00 UTC (end of the current UTC day) and
// bit 58 the status at 00:00 UTC (start of the day). 57/58 = 1/0 means DST begins today,
// 0/1 means DST ends today; receivers apply the change at 02:00 local time.
void setDST(bool dstAtStartOfDay, bool dstAtEndOfDay, uint8_t *signal)
{
    signal[57] = dstAtEndOfDay ? 1 : 0;
    signal[58] = dstAtStartOfDay ? 1 : 0;
}

// ---- Phase-modulated time code (NIST Enhanced WWVB Broadcast Format, Rev 1.01) ----

// 13-bit time-frame sync word sync_T[12..0], sent in slots 0-12 (Table 3)
static const uint8_t pmSyncT[13] = {0, 0, 1, 1, 1, 0, 1, 1, 0, 1, 0, 0, 0};

// Hamming (31,26) parity: time_par[n] is the XOR of these time-word bits (section 4.3)
static const uint32_t pmParityMask[5] = {
    (1u << 23) | (1u << 21) | (1u << 20) | (1u << 17) | (1u << 16) | (1u << 15) | (1u << 14) | (1u << 13) |
        (1u << 9) | (1u << 8) | (1u << 6) | (1u << 5) | (1u << 4) | (1u << 2) | (1u << 0),
    (1u << 24) | (1u << 22) | (1u << 21) | (1u << 18) | (1u << 17) | (1u << 16) | (1u << 15) | (1u << 14) |
        (1u << 10) | (1u << 9) | (1u << 7) | (1u << 6) | (1u << 5) | (1u << 3) | (1u << 1),
    (1u << 25) | (1u << 23) | (1u << 22) | (1u << 19) | (1u << 18) | (1u << 17) | (1u << 16) | (1u << 15) |
        (1u << 11) | (1u << 10) | (1u << 8) | (1u << 7) | (1u << 6) | (1u << 4) | (1u << 2),
    (1u << 24) | (1u << 21) | (1u << 19) | (1u << 18) | (1u << 15) | (1u << 14) | (1u << 13) | (1u << 12) |
        (1u << 11) | (1u << 7) | (1u << 6) | (1u << 4) | (1u << 3) | (1u << 2) | (1u << 0),
    (1u << 25) | (1u << 22) | (1u << 20) | (1u << 19) | (1u << 16) | (1u << 15) | (1u << 14) | (1u << 13) |
        (1u << 12) | (1u << 8) | (1u << 7) | (1u << 5) | (1u << 4) | (1u << 3) | (1u << 1),
};

// Minutes since 2000-01-01 00:00 UTC: the 26-bit time word for the minute starting at utcSeconds
uint32_t wwvbMinutesSince2000(int64_t utcSeconds)
{
    return (uint32_t)((utcSeconds - 946684800LL) / 60);
}

// The five parity bits time_par[4..0], returned with time_par[4] as bit 4
uint8_t wwvbTimeParity(uint32_t minutes)
{
    uint8_t parity = 0;
    for (int n = 0; n < 5; n++)
    {
        uint32_t bits = minutes & pmParityMask[n];
        uint8_t p = 0;
        while (bits)
        {
            p ^= 1;
            bits &= bits - 1;
        }
        parity |= (uint8_t)(p << n);
    }
    return parity;
}

// dst_ls[4..0] for the DST state when no leap second is scheduled (Table 4, rows 1-4).
// dstOn1 matches legacy bit 57 (DST at the end of the UTC day), dstOn0 legacy bit 58.
uint8_t wwvbDstLsCode(bool dstOn1, bool dstOn0)
{
    if (dstOn1)
        return dstOn0 ? 0x03 /* 00011: DST in effect */ : 0x16 /* 10110: DST starts today */;
    return dstOn0 ? 0x15 /* 10101: DST ends today */ : 0x08 /* 01000: DST not in effect */;
}

// Fill phase[0..59] with one one-minute PM time frame (Table 1). Reserved bits 29 and 39 are 0.
void encodePhaseFrame(uint32_t minutes, bool dstOn1, bool dstOn0, uint8_t dstNext, bool notice, uint8_t *phase)
{
#define TIME_BIT(n) ((uint8_t)((minutes >> (n)) & 1u))
    uint8_t parity = wwvbTimeParity(minutes);
    uint8_t dstLs = wwvbDstLsCode(dstOn1, dstOn0);

    for (int i = 0; i < 13; i++)
        phase[i] = pmSyncT[i];
    for (int i = 0; i < 5; i++)
        phase[13 + i] = (parity >> (4 - i)) & 1; // time_par[4..0]
    phase[18] = TIME_BIT(25);
    phase[19] = TIME_BIT(0); // LSB repeated on the legacy marker
    for (int i = 0; i < 9; i++)
        phase[20 + i] = TIME_BIT(24 - i); // time[24..16]
    phase[29] = 0;
    for (int i = 0; i < 9; i++)
        phase[30 + i] = TIME_BIT(15 - i); // time[15..7]
    phase[39] = 0;
    for (int i = 0; i < 7; i++)
        phase[40 + i] = TIME_BIT(6 - i); // time[6..0]
    phase[47] = (dstLs >> 4) & 1;
    phase[48] = (dstLs >> 3) & 1;
    phase[49] = notice ? 1 : 0;
    phase[50] = (dstLs >> 2) & 1;
    phase[51] = (dstLs >> 1) & 1;
    phase[52] = dstLs & 1;
    for (int i = 0; i < 6; i++)
        phase[53 + i] = (dstNext >> (5 - i)) & 1; // dst_next[5..0]
    phase[59] = 0;
#undef TIME_BIT
}
