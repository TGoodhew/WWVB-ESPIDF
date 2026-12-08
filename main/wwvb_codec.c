// WWVB frame encoding. Each function writes one field into a 60-slot frame, signal[0..59], where
// signal[s] is the symbol sent in second s of the minute: 0, 1, or 2 for a marker. The slot
// numbers and bit weights are from NIST Special Publication 432 and NIST's "WWVB time code
// format" page (linked in README.md). BuildWWVBFrame() in main.c calls these in turn.
//
// The amplitude fields are binary-coded decimal (BCD): each decimal digit is sent as its own
// 4-bit binary group. For example minute 37 is sent as 3 (011) and 7 (0111), with bit weights
// 40, 20, 10 and 8, 4, 2, 1. Slots between the groups are always 0 or markers.

#include "wwvb_codec.h"

#include <time.h>

// Convert a number from 0 to 999 to BCD: hundreds in bits 8-11, tens in bits 4-7, ones in bits
// 0-3. For example 365 becomes 0x365. The encode functions below pick single bits out of this.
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

// Year (last two digits) in slots 45-48 (tens: 80, 40, 20, 10) and 50-53 (ones: 8, 4, 2, 1).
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

// Day of the year (1-366) in slots 22-23 (hundreds: 200, 100), 25-28 (tens: 80, 40, 20, 10) and
// 30-33 (ones: 8, 4, 2, 1).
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

// UTC hour (0-23) in slots 12-13 (tens: 20, 10) and 15-18 (ones: 8, 4, 2, 1).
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

// Minute (0-59) in slots 1-3 (tens: 40, 20, 10) and 5-8 (ones: 8, 4, 2, 1).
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

// Markers (value 2) in slots 0, 9, 19, 29, 39, 49 and 59. The marker in slot 59 followed by the one
// in slot 0 of the next minute, two in a row, is how a receiver finds the start of the minute.
// Also clears the unused slots, which are always sent as 0.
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

// Slot 55: 1 in a leap year. Day 0 of March is normalised by mktime() to the last day of February,
// which is the 29th only in a leap year.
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

// Slot 56: 1 warns that a leap second will be added at the end of this month. The firmware always
// sends 0.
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
// Since 2012 WWVB also sends one bit per second in the carrier's phase: 0 leaves it as it is, 1
// inverts it. This is a separate code from the amplitude one above, for receivers such as the
// Everset ES100. Instead of BCD fields it sends the minute as a single binary count (minutes
// since 2000), protected by Hamming parity bits. The phase bits go in their own 60-slot array,
// phase[0..59]; table and section numbers below refer to the NIST document.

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

// Minutes since 2000-01-01 00:00 UTC: the 26-bit time word for the minute starting at utcSeconds.
// 946684800 is 2000-01-01 00:00 UTC in Unix time (seconds since 1970-01-01).
uint32_t wwvbMinutesSince2000(int64_t utcSeconds)
{
    return (uint32_t)((utcSeconds - 946684800LL) / 60);
}

// The five parity bits time_par[4..0], returned with time_par[4] as bit 4. Each parity bit is the
// XOR of a different subset of the time word's bits (pmParityMask), which lets a receiver detect
// and correct a wrong bit.
uint8_t wwvbTimeParity(uint32_t minutes)
{
    uint8_t parity = 0;
    for (int n = 0; n < 5; n++)
    {
        uint32_t bits = minutes & pmParityMask[n];
        uint8_t p = 0;
        // XOR of the selected bits: flip p once per set bit (bits &= bits - 1 clears the lowest).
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
// minutes: from wwvbMinutesSince2000(); dstOn1/dstOn0: the same flags as amplitude bits 57 and 58;
// dstNext: the next DST change (WWVB_PM_DST_NEXT_US); notice: the NIST notice bit (slot 49).
// The time word is spread over slots 18-46, most significant bit first, skipping slot 19 (which
// repeats the lowest bit) and the reserved slots 29 and 39.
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
