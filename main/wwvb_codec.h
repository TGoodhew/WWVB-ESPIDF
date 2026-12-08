#ifndef WWVB_CODEC_H
#define WWVB_CODEC_H

#include <stdbool.h>
#include <stdint.h>

uint16_t BitsEncoder(uint16_t n);
void encodeYear(uint16_t year, uint8_t *signal);
void encodeDayOfYear(uint16_t dayOfYear, uint8_t *signal);
void encodeHour(uint8_t hour, uint8_t *signal);
void encodeMinute(uint8_t minute, uint8_t *signal);
void setMarkersAndIndicators(uint8_t *signal);
void setDUT1(uint8_t *signal);
void setLeapYear(uint16_t year, uint8_t *signal);
void setLeapSecond(bool IsLeap, uint8_t *signal);
void setDST(bool dstAtStartOfDay, bool dstAtEndOfDay, uint8_t *signal);

// Phase-modulated (PM) time code: NIST "Enhanced WWVB Broadcast Format", Rev 1.01 (2013).
// A phase bit of 1 inverts the carrier; 0 leaves it as is.

// dst_next for the current US rule: the next change is at 2 AM local, on the 2nd Sunday of
// March when DST is off and on the 1st Sunday of November when it is on (Table 8, rows 10 and 37).
#define WWVB_PM_DST_NEXT_US 0x1B // 011011

uint32_t wwvbMinutesSince2000(int64_t utcSeconds);
uint8_t wwvbTimeParity(uint32_t minutes);
uint8_t wwvbDstLsCode(bool dstOn1, bool dstOn0);
void encodePhaseFrame(uint32_t minutes, bool dstOn1, bool dstOn0, uint8_t dstNext, bool notice, uint8_t *phase);

#endif
