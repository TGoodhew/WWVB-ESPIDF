#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "esp_task_wdt.h"
#include "unity.h"

void app_main(void)
{
    // Test app uses an interactive Unity menu; disable task WDT to avoid timeout
    // while waiting for console input.
    esp_task_wdt_deinit();
    unity_run_menu();
}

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
void calculateDSTDays(int year, int *startDay, int *endDay);
bool isDaylightSavingTime(int year, int daysPassed);

TEST_CASE("BitsEncoder encodes BCD values", "[wwvb]")
{
    TEST_ASSERT_EQUAL_HEX16(0x000, BitsEncoder(0));
    TEST_ASSERT_EQUAL_HEX16(0x059, BitsEncoder(59));
    TEST_ASSERT_EQUAL_HEX16(0x365, BitsEncoder(365));
}

TEST_CASE("encodeYear maps 2025 into expected bit positions", "[wwvb]")
{
    uint8_t signal[60] = {0};
    encodeYear(2025, signal);

    TEST_ASSERT_EQUAL_UINT8(0, signal[45]);
    TEST_ASSERT_EQUAL_UINT8(0, signal[46]);
    TEST_ASSERT_EQUAL_UINT8(1, signal[47]);
    TEST_ASSERT_EQUAL_UINT8(0, signal[48]);
    TEST_ASSERT_EQUAL_UINT8(0, signal[50]);
    TEST_ASSERT_EQUAL_UINT8(1, signal[51]);
    TEST_ASSERT_EQUAL_UINT8(0, signal[52]);
    TEST_ASSERT_EQUAL_UINT8(1, signal[53]);
}

TEST_CASE("encodeDayOfYear maps 365 into expected bit positions", "[wwvb]")
{
    uint8_t signal[60] = {0};
    encodeDayOfYear(365, signal);

    TEST_ASSERT_EQUAL_UINT8(1, signal[22]);
    TEST_ASSERT_EQUAL_UINT8(1, signal[23]);
    TEST_ASSERT_EQUAL_UINT8(0, signal[25]);
    TEST_ASSERT_EQUAL_UINT8(1, signal[26]);
    TEST_ASSERT_EQUAL_UINT8(1, signal[27]);
    TEST_ASSERT_EQUAL_UINT8(0, signal[28]);
    TEST_ASSERT_EQUAL_UINT8(0, signal[30]);
    TEST_ASSERT_EQUAL_UINT8(1, signal[31]);
    TEST_ASSERT_EQUAL_UINT8(0, signal[32]);
    TEST_ASSERT_EQUAL_UINT8(1, signal[33]);
}

TEST_CASE("encodeHour and encodeMinute set expected bits", "[wwvb]")
{
    uint8_t signal[60] = {0};
    encodeHour(23, signal);
    encodeMinute(59, signal);

    TEST_ASSERT_EQUAL_UINT8(1, signal[17]);
    TEST_ASSERT_EQUAL_UINT8(1, signal[18]);

    TEST_ASSERT_EQUAL_UINT8(1, signal[1]);
    TEST_ASSERT_EQUAL_UINT8(0, signal[2]);
    TEST_ASSERT_EQUAL_UINT8(1, signal[3]);
    TEST_ASSERT_EQUAL_UINT8(1, signal[5]);
    TEST_ASSERT_EQUAL_UINT8(0, signal[6]);
    TEST_ASSERT_EQUAL_UINT8(0, signal[7]);
    TEST_ASSERT_EQUAL_UINT8(1, signal[8]);
}

TEST_CASE("setMarkersAndIndicators sets markers and fixed zero bits", "[wwvb]")
{
    uint8_t signal[60];
    memset(signal, 0xFF, sizeof(signal));

    setMarkersAndIndicators(signal);

    TEST_ASSERT_EQUAL_UINT8(2, signal[0]);
    TEST_ASSERT_EQUAL_UINT8(2, signal[9]);
    TEST_ASSERT_EQUAL_UINT8(2, signal[19]);
    TEST_ASSERT_EQUAL_UINT8(2, signal[29]);
    TEST_ASSERT_EQUAL_UINT8(2, signal[39]);
    TEST_ASSERT_EQUAL_UINT8(2, signal[49]);
    TEST_ASSERT_EQUAL_UINT8(2, signal[59]);

    TEST_ASSERT_EQUAL_UINT8(0, signal[4]);
    TEST_ASSERT_EQUAL_UINT8(0, signal[10]);
    TEST_ASSERT_EQUAL_UINT8(0, signal[11]);
    TEST_ASSERT_EQUAL_UINT8(0, signal[14]);
    TEST_ASSERT_EQUAL_UINT8(0, signal[20]);
    TEST_ASSERT_EQUAL_UINT8(0, signal[21]);
    TEST_ASSERT_EQUAL_UINT8(0, signal[24]);
    TEST_ASSERT_EQUAL_UINT8(0, signal[34]);
    TEST_ASSERT_EQUAL_UINT8(0, signal[35]);
    TEST_ASSERT_EQUAL_UINT8(0, signal[44]);
    TEST_ASSERT_EQUAL_UINT8(0, signal[54]);
}

TEST_CASE("setDUT1 sends +0.0 s with a valid positive sign", "[wwvb]")
{
    uint8_t signal[60];
    memset(signal, 0xFF, sizeof(signal));

    setDUT1(signal);

    // Sign: 101 = positive (000 is not a valid pattern)
    TEST_ASSERT_EQUAL_UINT8(1, signal[36]);
    TEST_ASSERT_EQUAL_UINT8(0, signal[37]);
    TEST_ASSERT_EQUAL_UINT8(1, signal[38]);
    // Magnitude: 0.0 s
    TEST_ASSERT_EQUAL_UINT8(0, signal[40]);
    TEST_ASSERT_EQUAL_UINT8(0, signal[41]);
    TEST_ASSERT_EQUAL_UINT8(0, signal[42]);
    TEST_ASSERT_EQUAL_UINT8(0, signal[43]);
}

TEST_CASE("setLeapYear sets leap-year flag", "[wwvb]")
{
    uint8_t signal[60] = {0};
    setLeapYear(2024, signal);
    TEST_ASSERT_EQUAL_UINT8(1, signal[55]);

    setLeapYear(2023, signal);
    TEST_ASSERT_EQUAL_UINT8(0, signal[55]);
}

TEST_CASE("setLeapSecond and setDST set control bits", "[wwvb]")
{
    uint8_t signal[60] = {0};

    setLeapSecond(true, signal);
    TEST_ASSERT_EQUAL_UINT8(1, signal[56]);
    setLeapSecond(false, signal);
    TEST_ASSERT_EQUAL_UINT8(0, signal[56]);

    // DST in effect all day
    setDST(true, true, signal);
    TEST_ASSERT_EQUAL_UINT8(1, signal[57]);
    TEST_ASSERT_EQUAL_UINT8(1, signal[58]);

    // Standard time all day
    setDST(false, false, signal);
    TEST_ASSERT_EQUAL_UINT8(0, signal[57]);
    TEST_ASSERT_EQUAL_UINT8(0, signal[58]);
}

TEST_CASE("setDST announces change days per NIST bit 57/58 definition", "[wwvb]")
{
    uint8_t signal[60] = {0};

    // DST begins today: off at 00:00 UTC, on at 24:00 UTC -> 57/58 = 1/0
    setDST(false, true, signal);
    TEST_ASSERT_EQUAL_UINT8(1, signal[57]);
    TEST_ASSERT_EQUAL_UINT8(0, signal[58]);

    // DST ends today: on at 00:00 UTC, off at 24:00 UTC -> 57/58 = 0/1
    setDST(true, false, signal);
    TEST_ASSERT_EQUAL_UINT8(0, signal[57]);
    TEST_ASSERT_EQUAL_UINT8(1, signal[58]);
}

TEST_CASE("isDaylightSavingTime returns expected seasonal values", "[wwvb]")
{
    TEST_ASSERT_FALSE(isDaylightSavingTime(2025, 15));
    TEST_ASSERT_TRUE(isDaylightSavingTime(2025, 196));
    TEST_ASSERT_FALSE(isDaylightSavingTime(2025, 349));
}

TEST_CASE("isDaylightSavingTime honors 2025 transition boundaries", "[wwvb]")
{
    int startDay = 0;
    int endDay = 0;

    calculateDSTDays(2025, &startDay, &endDay);
    TEST_ASSERT_EQUAL_INT(68, startDay);   // 2025-03-09
    TEST_ASSERT_EQUAL_INT(306, endDay);    // 2025-11-02

    TEST_ASSERT_FALSE(isDaylightSavingTime(2025, 67));
    TEST_ASSERT_TRUE(isDaylightSavingTime(2025, 68));
    TEST_ASSERT_TRUE(isDaylightSavingTime(2025, 305));
    TEST_ASSERT_FALSE(isDaylightSavingTime(2025, 306));
}

TEST_CASE("encodeMinute only updates minute bit slots", "[wwvb]")
{
    uint8_t signal[60];
    memset(signal, 0xAA, sizeof(signal));

    encodeMinute(42, signal);

    for (int i = 0; i < 60; i++)
    {
        bool is_minute_slot = (i == 1 || i == 2 || i == 3 || i == 5 || i == 6 || i == 7 || i == 8);
        if (is_minute_slot)
        {
            TEST_ASSERT_TRUE(signal[i] == 0 || signal[i] == 1);
        }
        else
        {
            TEST_ASSERT_EQUAL_HEX8(0xAA, signal[i]);
        }
    }
}

TEST_CASE("setMarkersAndIndicators leaves non-marker fields untouched", "[wwvb]")
{
    uint8_t signal[60];
    memset(signal, 0xAA, sizeof(signal));

    setMarkersAndIndicators(signal);

    for (int i = 0; i < 60; i++)
    {
        bool is_marker_or_reserved = (i == 0 || i == 4 || i == 9 || i == 10 || i == 11 || i == 14 || i == 19 ||
                                      i == 20 || i == 21 || i == 24 || i == 29 || i == 34 || i == 35 || i == 39 ||
                                      i == 44 || i == 49 || i == 54 || i == 59);
        if (is_marker_or_reserved)
        {
            TEST_ASSERT_TRUE(signal[i] == 0 || signal[i] == 2);
        }
        else
        {
            TEST_ASSERT_EQUAL_HEX8(0xAA, signal[i]);
        }
    }
}
