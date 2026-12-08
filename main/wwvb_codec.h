// WWVB time code encoding: builds the symbols for one minute of the WWVB broadcast.
// Pure functions with no ESP-IDF dependencies, so they can be unit tested (test/main/test_main.c).
// The slot layout is described in wwvb_codec.c and in README.md.
#ifndef WWVB_CODEC_H
#define WWVB_CODEC_H

#include <stdbool.h>
#include <stdint.h>

// ---- Amplitude time code (the classic WWVB code most clocks read) ----
// signal points to a 60-slot frame; signal[s] is the symbol for second s: 0, 1, or 2 for a marker.

uint16_t BitsEncoder(uint16_t n);                       // 0-999 to BCD, e.g. 365 -> 0x365
void encodeYear(uint16_t year, uint8_t *signal);        // last two digits, slots 45-53
void encodeDayOfYear(uint16_t dayOfYear, uint8_t *signal); // 1-366, slots 22-33
void encodeHour(uint8_t hour, uint8_t *signal);         // UTC hour, slots 12-18
void encodeMinute(uint8_t minute, uint8_t *signal);     // slots 1-8
void setMarkersAndIndicators(uint8_t *signal);          // markers and always-zero slots
void setDUT1(uint8_t *signal);                          // UT1 - UTC, always +0.0 s, slots 36-43
void setLeapYear(uint16_t year, uint8_t *signal);       // slot 55
void setLeapSecond(bool IsLeap, uint8_t *signal);       // slot 56
// Slots 57 and 58: DST status at the end and at the start of the current UTC day.
void setDST(bool dstAtStartOfDay, bool dstAtEndOfDay, uint8_t *signal);

// ---- Phase-modulated (PM) time code: NIST "Enhanced WWVB Broadcast Format", Rev 1.01 (2013) ----
// A phase bit of 1 inverts the carrier; 0 leaves it as is.

// dst_next for the current US rule: the next change is at 2 AM local, on the 2nd Sunday of
// March when DST is off and on the 1st Sunday of November when it is on (Table 8, rows 10 and 37).
#define WWVB_PM_DST_NEXT_US 0x1B // 011011

uint32_t wwvbMinutesSince2000(int64_t utcSeconds); // the 26-bit time word
uint8_t wwvbTimeParity(uint32_t minutes);          // its five Hamming parity bits
uint8_t wwvbDstLsCode(bool dstOn1, bool dstOn0);   // 5-bit DST/leap-second code, no leap second
// Fill phase[0..59] with the PM frame for one minute.
void encodePhaseFrame(uint32_t minutes, bool dstOn1, bool dstOn0, uint8_t dstNext, bool notice, uint8_t *phase);

#endif
