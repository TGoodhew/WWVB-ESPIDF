// Unity tests for main/main.c: the second tick, frame building and swapping, SNTP_callback(), the
// transmit window, DST, and parts of Wi-Fi handling.
//
// How it works: main.c is compiled into this file with #include, after #define-ing selected
// ESP-IDF calls (timers, GPIO, LEDC, task notify, Wi-Fi) to test_ fakes below. The fakes record
// how they were called (in g_fakes) and return values the test sets, such as the system time. The
// tests can then call main.c's functions directly, including static ones, on the target board,
// without real timers, Wi-Fi or a time server. app_main is renamed so test_main.c's app_main runs.

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/time.h>

#include "unity.h"

// Pull in FreeRTOS before the overrides below: task.h defines xTaskNotifyGive as a
// macro, so it must already be included (and include-guarded) when we redefine it.
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"

// These can't pick up a prototype from the renamed header declaration (a macro, or a header
// already included above), and C23 rejects implicit declarations.
BaseType_t test_xTaskNotifyGive(TaskHandle_t xTaskToNotify);
EventBits_t test_xEventGroupSetBits(EventGroupHandle_t xEventGroup, const EventBits_t uxBitsToSet);
int test_gettimeofday(struct timeval *tv, void *tz);

// Redirect selected runtime dependencies to deterministic test doubles.
#define app_main wwvb_app_main_disabled_for_tests
#define time test_time
#define gettimeofday test_gettimeofday
#define esp_timer_get_time test_esp_timer_get_time
#define esp_timer_start_once test_esp_timer_start_once
#define esp_timer_start_periodic test_esp_timer_start_periodic
#define esp_timer_stop test_esp_timer_stop
#define esp_timer_is_active test_esp_timer_is_active
#define gpio_set_level test_gpio_set_level
#define ledc_set_duty test_ledc_set_duty
#define ledc_update_duty test_ledc_update_duty
#define ledc_set_duty_with_hpoint test_ledc_set_duty_with_hpoint
#undef xTaskNotifyGive
#define xTaskNotifyGive(xTaskToNotify) test_xTaskNotifyGive(xTaskToNotify)
#define esp_wifi_connect test_esp_wifi_connect
#undef xEventGroupSetBits
#define xEventGroupSetBits test_xEventGroupSetBits
#define esp_wifi_get_mac test_esp_wifi_get_mac
#define esp_wifi_set_ps test_esp_wifi_set_ps
#define network_prov_mgr_deinit test_network_prov_mgr_deinit

// Compile production source into this translation unit so static symbols
// can be directly tested here.
#include "../../main/main.c"

#undef time
#undef gettimeofday
#undef esp_timer_get_time
#undef esp_timer_start_once
#undef esp_timer_start_periodic
#undef esp_timer_stop
#undef esp_timer_is_active
#undef gpio_set_level
#undef ledc_set_duty
#undef ledc_update_duty
#undef ledc_set_duty_with_hpoint
#undef xTaskNotifyGive
#undef esp_wifi_connect
#undef xEventGroupSetBits
#undef esp_wifi_get_mac
#undef esp_wifi_set_ps
#undef network_prov_mgr_deinit

#define MAX_TIMER_STARTS 8

typedef struct
{
	esp_timer_handle_t handle;
	uint64_t timeout_us;
} timer_start_t;

typedef struct
{
	time_t fake_now;
	int time_calls;
	struct timeval fake_tv;
	int64_t fake_now_us;
	int esp_timer_get_time_calls;

	timer_start_t start_once[MAX_TIMER_STARTS];
	int start_once_calls;

	esp_timer_handle_t start_periodic_handle;
	uint64_t start_periodic_period_us;
	int start_periodic_calls;

	int stop_calls;

	esp_timer_handle_t active_timer_handle;

	gpio_num_t gpio_last_num;
	uint32_t gpio_last_level;
	int gpio_set_calls;

	uint32_t ledc_last_duty;
	int ledc_set_duty_calls;
	int ledc_update_calls;
	uint32_t ledc_last_hpoint;
	int ledc_hpoint_calls;

	TaskHandle_t last_notified_task;
	int notify_calls;

	int wifi_connect_calls;
	esp_err_t wifi_connect_result; // what the fake esp_wifi_connect() returns (ESP_OK after reset)

	EventBits_t event_bits_or;
	int event_group_set_calls;

	uint8_t fake_mac[6];
	int wifi_get_mac_calls;

	int wifi_set_ps_calls;
	wifi_ps_type_t wifi_last_ps;
	int prov_deinit_calls;
} test_fakes_t;

static test_fakes_t g_fakes;

// Clear the fakes and put main.c's globals back to their boot values. Every test starts with this.
static void reset_test_fakes(void)
{
	memset(&g_fakes, 0, sizeof(g_fakes));
	memset(WWVBBufferA, 0, sizeof(WWVBBufferA));
	memset(WWVBBufferB, 0, sizeof(WWVBBufferB));
	activeWWVBBuffer = WWVBBufferA;
	stagingWWVBBuffer = WWVBBufferB;
	activeFrameMinute = -1;
	stagingFrameMinute = -1;
	builderTargetMinute = -1;
	lastTransmittedSecond = -1;
	slot = 0;
	stagingFrameReady = false;
	transmissionStarted = false;
	txAllowed = true;
	restoreHpoint = WWVB_HPOINT_NORMAL;
	lastTickSystemUs = 0;
	lastTickTimerUs = 0;
	frameBuilderTaskHandle = NULL;
	s_retry_num = 0;
	wifi_backoff_ms = 0;
	provisioning_in_progress = false;
	wifi_state = WIFI_STATE_DISCONNECTED;
	memset(&runtime_metrics, 0, sizeof(runtime_metrics));

	TimerCarrierRestore = (esp_timer_handle_t)0x10;
	TimerSecond = (esp_timer_handle_t)0x13;
	TimerSyncWait = (esp_timer_handle_t)0x15;
	TimerWiFiRetry = (esp_timer_handle_t)0x17;
#if CONFIG_WWVB_STATUS_HEARTBEAT_ENABLE
	TimerHeartbeat = (esp_timer_handle_t)0x16;
#endif

	ledc_channel.speed_mode = LEDC_HIGH_SPEED_MODE;
	ledc_channel.channel = LEDC_CHANNEL_0;
}

time_t test_time(time_t *tloc)
{
	g_fakes.time_calls++;
	if (tloc != NULL)
	{
		*tloc = g_fakes.fake_now;
	}
	return g_fakes.fake_now;
}

int test_gettimeofday(struct timeval *tv, void *tz)
{
	(void)tz;
	*tv = g_fakes.fake_tv;
	return 0;
}

int64_t test_esp_timer_get_time(void)
{
	g_fakes.esp_timer_get_time_calls++;
	return g_fakes.fake_now_us;
}

esp_err_t test_esp_timer_start_once(esp_timer_handle_t timer, uint64_t timeout_us)
{
	if (g_fakes.start_once_calls < MAX_TIMER_STARTS)
	{
		g_fakes.start_once[g_fakes.start_once_calls].handle = timer;
		g_fakes.start_once[g_fakes.start_once_calls].timeout_us = timeout_us;
	}
	g_fakes.start_once_calls++;
	return ESP_OK;
}

esp_err_t test_esp_timer_start_periodic(esp_timer_handle_t timer, uint64_t period)
{
	g_fakes.start_periodic_calls++;
	g_fakes.start_periodic_handle = timer;
	g_fakes.start_periodic_period_us = period;
	return ESP_OK;
}

esp_err_t test_esp_timer_stop(esp_timer_handle_t timer)
{
	g_fakes.stop_calls++;
	if (timer == g_fakes.active_timer_handle)
		g_fakes.active_timer_handle = NULL;
	return ESP_OK;
}

bool test_esp_timer_is_active(esp_timer_handle_t timer)
{
	return (timer == g_fakes.active_timer_handle);
}

esp_err_t test_gpio_set_level(gpio_num_t gpio_num, uint32_t level)
{
	g_fakes.gpio_set_calls++;
	g_fakes.gpio_last_num = gpio_num;
	g_fakes.gpio_last_level = level;
	return ESP_OK;
}

esp_err_t test_ledc_set_duty(ledc_mode_t speed_mode, ledc_channel_t channel, uint32_t duty)
{
	(void)speed_mode;
	(void)channel;
	g_fakes.ledc_set_duty_calls++;
	g_fakes.ledc_last_duty = duty;
	return ESP_OK;
}

esp_err_t test_ledc_set_duty_with_hpoint(ledc_mode_t speed_mode, ledc_channel_t channel, uint32_t duty, uint32_t hpoint)
{
	(void)speed_mode;
	(void)channel;
	g_fakes.ledc_hpoint_calls++;
	g_fakes.ledc_last_duty = duty;
	g_fakes.ledc_last_hpoint = hpoint;
	return ESP_OK;
}

esp_err_t test_ledc_update_duty(ledc_mode_t speed_mode, ledc_channel_t channel)
{
	(void)speed_mode;
	(void)channel;
	g_fakes.ledc_update_calls++;
	return ESP_OK;
}

BaseType_t test_xTaskNotifyGive(TaskHandle_t xTaskToNotify)
{
	g_fakes.notify_calls++;
	g_fakes.last_notified_task = xTaskToNotify;
	return pdTRUE;
}

esp_err_t test_esp_wifi_connect(void)
{
	g_fakes.wifi_connect_calls++;
	return g_fakes.wifi_connect_result;
}

EventBits_t test_xEventGroupSetBits(EventGroupHandle_t xEventGroup, const EventBits_t uxBitsToSet)
{
	(void)xEventGroup;
	g_fakes.event_group_set_calls++;
	g_fakes.event_bits_or |= uxBitsToSet;
	return g_fakes.event_bits_or;
}

esp_err_t test_esp_wifi_get_mac(wifi_interface_t ifx, uint8_t mac[6])
{
	(void)ifx;
	g_fakes.wifi_get_mac_calls++;
	memcpy(mac, g_fakes.fake_mac, 6);
	return ESP_OK;
}

esp_err_t test_esp_wifi_set_ps(wifi_ps_type_t type)
{
	g_fakes.wifi_set_ps_calls++;
	g_fakes.wifi_last_ps = type;
	return ESP_OK;
}

esp_err_t test_network_prov_mgr_deinit(void)
{
	g_fakes.prov_deinit_calls++;
	return ESP_OK;
}

// Last timeout a one-shot timer was started with, or 0 if it wasn't started.
static uint64_t started_once_us(esp_timer_handle_t timer)
{
	uint64_t found = 0;
	int n = (g_fakes.start_once_calls < MAX_TIMER_STARTS) ? g_fakes.start_once_calls : MAX_TIMER_STARTS;
	for (int i = 0; i < n; i++)
	{
		if (g_fakes.start_once[i].handle == timer)
			found = g_fakes.start_once[i].timeout_us;
	}
	return found;
}

static void set_system_time(time_t sec, suseconds_t usec)
{
	g_fakes.fake_tv.tv_sec = sec;
	g_fakes.fake_tv.tv_usec = usec;
}

// 2026-01-01 00:00:00 UTC, the start of a minute
#define MINUTE0 ((time_t)1767225600)

static int decode_minute(const uint8_t *signal)
{
	int bits = (signal[1] << 6) | (signal[2] << 5) | (signal[3] << 4) | (signal[5] << 3) |
			   (signal[6] << 2) | (signal[7] << 1) | signal[8];
	int tens = (bits >> 4) & 0xF;
	int ones = bits & 0xF;
	return (tens * 10) + ones;
}

static int decode_hour(const uint8_t *signal)
{
	int bits = (signal[12] << 5) | (signal[13] << 4) | (signal[15] << 3) |
			   (signal[16] << 2) | (signal[17] << 1) | signal[18];
	int tens = (bits >> 4) & 0xF;
	int ones = bits & 0xF;
	return (tens * 10) + ones;
}

static int decode_day_of_year(const uint8_t *signal)
{
	int bits = (signal[22] << 9) | (signal[23] << 8) | (signal[25] << 7) | (signal[26] << 6) |
			   (signal[27] << 5) | (signal[28] << 4) | (signal[30] << 3) | (signal[31] << 2) |
			   (signal[32] << 1) | signal[33];
	int hundreds = (bits >> 8) & 0xF;
	int tens = (bits >> 4) & 0xF;
	int ones = bits & 0xF;
	return (hundreds * 100) + (tens * 10) + ones;
}

static int decode_year_2digit(const uint8_t *signal)
{
	int bits = (signal[45] << 7) | (signal[46] << 6) | (signal[47] << 5) | (signal[48] << 4) |
			   (signal[50] << 3) | (signal[51] << 2) | (signal[52] << 1) | signal[53];
	int tens = (bits >> 4) & 0xF;
	int ones = bits & 0xF;
	return (tens * 10) + ones;
}

TEST_CASE("BuildWWVBFrame encodes the given minute across year rollover", "[main][frame]")
{
	reset_test_fakes();
	uint8_t signal[WWVB_FRAME_BYTES] = {0};

	BuildWWVBFrame(MINUTE0, signal); // 2026-01-01 00:00 UTC

	TEST_ASSERT_EQUAL_INT(0, decode_minute(signal));
	TEST_ASSERT_EQUAL_INT(0, decode_hour(signal));
	TEST_ASSERT_EQUAL_INT(1, decode_day_of_year(signal));
	TEST_ASSERT_EQUAL_INT(26, decode_year_2digit(signal));
	TEST_ASSERT_EQUAL_UINT8(0, signal[57]);
	TEST_ASSERT_EQUAL_UINT8(0, signal[58]);
}

TEST_CASE("BuildWWVBFrame encodes leap-day rollover correctly", "[main][frame]")
{
	reset_test_fakes();
	uint8_t signal[WWVB_FRAME_BYTES] = {0};

	BuildWWVBFrame((time_t)1709164800, signal); // 2024-02-29 00:00 UTC

	TEST_ASSERT_EQUAL_INT(0, decode_minute(signal));
	TEST_ASSERT_EQUAL_INT(0, decode_hour(signal));
	TEST_ASSERT_EQUAL_INT(60, decode_day_of_year(signal));
	TEST_ASSERT_EQUAL_INT(24, decode_year_2digit(signal));
	TEST_ASSERT_EQUAL_UINT8(1, signal[55]);
}

TEST_CASE("BuildWWVBFrame encodes non-leap Feb rollover correctly", "[main][frame]")
{
	reset_test_fakes();
	uint8_t signal[WWVB_FRAME_BYTES] = {0};

	BuildWWVBFrame((time_t)1740787200, signal); // 2025-03-01 00:00 UTC

	TEST_ASSERT_EQUAL_INT(0, decode_minute(signal));
	TEST_ASSERT_EQUAL_INT(0, decode_hour(signal));
	TEST_ASSERT_EQUAL_INT(60, decode_day_of_year(signal));
	TEST_ASSERT_EQUAL_INT(25, decode_year_2digit(signal));
	TEST_ASSERT_EQUAL_UINT8(0, signal[55]);
}

// Tick at second `s` of MINUTE0's minute, with that minute's frame already active.
static void tick_in_current_minute(int s, uint8_t symbol)
{
	reset_test_fakes();
	activeFrameMinute = MINUTE0;
	activeWWVBBuffer[s] = symbol;
	set_system_time(MINUTE0 + s, 150);
	SecondTick_Callback(NULL);
}

TEST_CASE("SecondTick_Callback reduces carrier for 200 ms on symbol 0", "[main][tick]")
{
	tick_in_current_minute(5, 0);

	TEST_ASSERT_EQUAL_UINT8(5, slot);
	TEST_ASSERT_EQUAL_UINT32(0, g_fakes.ledc_last_duty);
	TEST_ASSERT_EQUAL_UINT32(200000UL, (uint32_t)started_once_us(TimerCarrierRestore));
}

TEST_CASE("SecondTick_Callback reduces carrier for 500 ms on symbol 1", "[main][tick]")
{
	tick_in_current_minute(8, 1);

	TEST_ASSERT_EQUAL_UINT8(8, slot);
	TEST_ASSERT_EQUAL_UINT32(0, g_fakes.ledc_last_duty);
	TEST_ASSERT_EQUAL_UINT32(500000UL, (uint32_t)started_once_us(TimerCarrierRestore));
}

TEST_CASE("SecondTick_Callback reduces carrier for 800 ms on a marker", "[main][tick]")
{
	tick_in_current_minute(9, 2);

	TEST_ASSERT_EQUAL_UINT8(9, slot);
	TEST_ASSERT_EQUAL_UINT32(0, g_fakes.ledc_last_duty);
	TEST_ASSERT_EQUAL_UINT32(800000UL, (uint32_t)started_once_us(TimerCarrierRestore));
}

TEST_CASE("SecondTick_Callback stops a still-running restore timer before restarting it", "[main][tick]")
{
	reset_test_fakes();
	activeFrameMinute = MINUTE0;
	g_fakes.active_timer_handle = TimerCarrierRestore;
	set_system_time(MINUTE0 + 5, 150);

	SecondTick_Callback(NULL);

	TEST_ASSERT_EQUAL_INT(1, g_fakes.stop_calls);
	TEST_ASSERT_EQUAL_UINT32(200000UL, (uint32_t)started_once_us(TimerCarrierRestore));
}

TEST_CASE("SecondTick_Callback re-arms for the next whole second of system time", "[main][tick]")
{
	// Fired 150 us late: next tick in 999,850 us
	tick_in_current_minute(5, 0);
	TEST_ASSERT_EQUAL_UINT32(999850UL, (uint32_t)started_once_us(TimerSecond));
	TEST_ASSERT_EQUAL_INT32(150, (int32_t)runtime_metrics.last_tick_offset_us);

	// Fired 3 ms early (system time stepped forward): still second 6, next tick in 1,003,000 us
	reset_test_fakes();
	activeFrameMinute = MINUTE0;
	set_system_time(MINUTE0 + 5, 997000);
	SecondTick_Callback(NULL);
	TEST_ASSERT_EQUAL_UINT8(6, slot);
	TEST_ASSERT_EQUAL_UINT32(1003000UL, (uint32_t)started_once_us(TimerSecond));
	TEST_ASSERT_EQUAL_INT32(-3000, (int32_t)runtime_metrics.last_tick_offset_us);
}

TEST_CASE("SecondTick_Callback tick a few ms early at the minute boundary encodes the new minute", "[main][tick][frame]")
{
	reset_test_fakes();
	activeFrameMinute = MINUTE0 - 60;          // still holding the previous minute's frame
	set_system_time(MINUTE0 + 59, 997000);     // 3 ms before 00:01:00

	SecondTick_Callback(NULL);

	TEST_ASSERT_EQUAL_UINT8(0, slot);
	TEST_ASSERT_TRUE(activeFrameMinute == MINUTE0 + 60);
	TEST_ASSERT_EQUAL_INT(1, decode_minute(activeWWVBBuffer));
	TEST_ASSERT_EQUAL_UINT8(2, activeWWVBBuffer[0]);
	TEST_ASSERT_EQUAL_UINT32(800000UL, (uint32_t)started_once_us(TimerCarrierRestore));
	TEST_ASSERT_EQUAL_UINT32(1, runtime_metrics.frames_rebuilt);
}

TEST_CASE("SecondTick_Callback swaps in the staged frame at the minute boundary", "[main][tick]")
{
	reset_test_fakes();
	uint8_t *old_active = activeWWVBBuffer;
	uint8_t *old_staging = stagingWWVBBuffer;
	activeFrameMinute = MINUTE0 - 60;
	stagingFrameMinute = MINUTE0;
	stagingFrameReady = true;
	set_system_time(MINUTE0, 100);

	SecondTick_Callback(NULL);

	TEST_ASSERT_EQUAL_PTR(old_staging, activeWWVBBuffer);
	TEST_ASSERT_EQUAL_PTR(old_active, stagingWWVBBuffer);
	TEST_ASSERT_TRUE(activeFrameMinute == MINUTE0);
	TEST_ASSERT_FALSE(stagingFrameReady);
	TEST_ASSERT_EQUAL_UINT32(1, runtime_metrics.frames_swapped);
	TEST_ASSERT_EQUAL_UINT32(0, runtime_metrics.frames_rebuilt);
}

TEST_CASE("SecondTick_Callback rebuilds rather than swap in a staged frame for another minute", "[main][tick]")
{
	reset_test_fakes();
	uint8_t *old_active = activeWWVBBuffer;
	activeFrameMinute = MINUTE0 - 60;
	stagingFrameMinute = MINUTE0 + 60; // e.g. built before system time was stepped back
	stagingFrameReady = true;
	set_system_time(MINUTE0, 100);

	SecondTick_Callback(NULL);

	TEST_ASSERT_EQUAL_PTR(old_active, activeWWVBBuffer);
	TEST_ASSERT_TRUE(activeFrameMinute == MINUTE0);
	TEST_ASSERT_EQUAL_INT(0, decode_minute(activeWWVBBuffer));
	TEST_ASSERT_TRUE(stagingFrameReady);
	TEST_ASSERT_EQUAL_UINT32(0, runtime_metrics.frames_swapped);
	TEST_ASSERT_EQUAL_UINT32(1, runtime_metrics.frames_rebuilt);
}

TEST_CASE("SecondTick_Callback leaves the frame alone mid-minute", "[main][tick]")
{
	reset_test_fakes();
	uint8_t *old_active = activeWWVBBuffer;
	uint8_t *old_staging = stagingWWVBBuffer;
	activeFrameMinute = MINUTE0;
	stagingFrameMinute = MINUTE0 + 60;
	stagingFrameReady = true;
	set_system_time(MINUTE0 + 1, 100);

	SecondTick_Callback(NULL);

	TEST_ASSERT_EQUAL_PTR(old_active, activeWWVBBuffer);
	TEST_ASSERT_EQUAL_PTR(old_staging, stagingWWVBBuffer);
	TEST_ASSERT_TRUE(stagingFrameReady);
	TEST_ASSERT_EQUAL_UINT32(0, runtime_metrics.frames_swapped);
	TEST_ASSERT_EQUAL_UINT32(0, runtime_metrics.frames_rebuilt);
}

TEST_CASE("SecondTick_Callback asks for the next minute's frame once, from slot 30", "[main][tick]")
{
	reset_test_fakes();
	frameBuilderTaskHandle = (TaskHandle_t)0x20;
	activeFrameMinute = MINUTE0;

	set_system_time(MINUTE0 + 29, 100);
	SecondTick_Callback(NULL);
	TEST_ASSERT_EQUAL_INT(0, g_fakes.notify_calls);

	set_system_time(MINUTE0 + 30, 100);
	SecondTick_Callback(NULL);
	TEST_ASSERT_EQUAL_INT(1, g_fakes.notify_calls);
	TEST_ASSERT_TRUE(builderTargetMinute == MINUTE0 + 60);

	set_system_time(MINUTE0 + 31, 100);
	SecondTick_Callback(NULL);
	TEST_ASSERT_EQUAL_INT(1, g_fakes.notify_calls);
}

TEST_CASE("SecondTick_Callback asks for the next frame at once when starting after slot 30", "[main][tick]")
{
	reset_test_fakes();
	frameBuilderTaskHandle = (TaskHandle_t)0x20;
	set_system_time(MINUTE0 + 45, 100); // first tick after start-up, no frame yet

	SecondTick_Callback(NULL);

	TEST_ASSERT_TRUE(activeFrameMinute == MINUTE0);
	TEST_ASSERT_EQUAL_INT(1, g_fakes.notify_calls);
	TEST_ASSERT_TRUE(builderTargetMinute == MINUTE0 + 60);
}

TEST_CASE("SecondTick_Callback ignores a duplicate tick for a second already sent", "[main][tick]")
{
	reset_test_fakes();
	activeFrameMinute = MINUTE0;
	lastTransmittedSecond = MINUTE0 + 10;
	set_system_time(MINUTE0 + 10, 400000); // system time stepped back 0.6 s

	SecondTick_Callback(NULL);

	TEST_ASSERT_EQUAL_INT(0, g_fakes.ledc_set_duty_calls);
	TEST_ASSERT_EQUAL_UINT32(0, (uint32_t)started_once_us(TimerCarrierRestore));
	TEST_ASSERT_EQUAL_UINT32(600000UL, (uint32_t)started_once_us(TimerSecond));
	TEST_ASSERT_EQUAL_UINT32(1, runtime_metrics.duplicate_ticks);
}

TEST_CASE("SecondTick_Callback runs the health check after slot 59", "[main][tick]")
{
	reset_test_fakes();
	activeFrameMinute = MINUTE0;
	g_fakes.fake_now_us = 5000000;
	set_system_time(MINUTE0 + 59, 100);

	SecondTick_Callback(NULL);

	TEST_ASSERT_EQUAL_UINT8(59, slot);
	TEST_ASSERT_EQUAL_UINT32(5, (uint32_t)runtime_metrics.uptime_sec);
}

TEST_CASE("SNTP_callback first sync starts the tick at the next whole second", "[main][sntp]")
{
	reset_test_fakes();
	struct timeval tv = {.tv_sec = MINUTE0 + 25, .tv_usec = 250000};

	SNTP_callback(&tv, 31000);

	TEST_ASSERT_TRUE(transmissionStarted);
	TEST_ASSERT_EQUAL_UINT32(750000UL, (uint32_t)started_once_us(TimerSecond));
	TEST_ASSERT_EQUAL_UINT32(WWVB_DUTY_FULL, g_fakes.ledc_last_duty);
	TEST_ASSERT_EQUAL_UINT32(1, runtime_metrics.sntp_syncs);
	TEST_ASSERT_EQUAL_INT32(31000, (int32_t)runtime_metrics.last_sntp_rtt_us);
}

TEST_CASE("SNTP_callback resync before the first tick reports no step", "[main][sntp]")
{
	reset_test_fakes();
	struct timeval tv = {.tv_sec = MINUTE0 + 25, .tv_usec = 250000};
	SNTP_callback(&tv, 31000);
	int calls_before = g_fakes.start_once_calls;

	// A second sync lands before the first tick has fired
	g_fakes.fake_now_us = 400000;
	SNTP_callback(&tv, 28000);

	TEST_ASSERT_EQUAL_UINT32(2, runtime_metrics.sntp_syncs);
	TEST_ASSERT_EQUAL_INT32(0, (int32_t)runtime_metrics.last_sntp_step_us);
	TEST_ASSERT_EQUAL_INT32(28000, (int32_t)runtime_metrics.last_sntp_rtt_us);
	TEST_ASSERT_EQUAL_INT(calls_before, g_fakes.start_once_calls);
}

TEST_CASE("SNTP_callback resync mid-minute does not change the slot sequence", "[main][sntp]")
{
	reset_test_fakes();
	transmissionStarted = true;
	activeFrameMinute = MINUTE0;
	uint8_t *old_active = activeWWVBBuffer;
	uint8_t *old_staging = stagingWWVBBuffer;

	// Tick for second 25, 150 us late
	g_fakes.fake_now_us = 100000000;
	set_system_time(MINUTE0 + 25, 150);
	SecondTick_Callback(NULL);
	TEST_ASSERT_EQUAL_UINT8(25, slot);

	// 0.4 s later, SNTP finds the clock 9.85 ms slow and steps it forward
	int calls_before = g_fakes.start_once_calls;
	int duty_calls_before = g_fakes.ledc_set_duty_calls;
	g_fakes.fake_now_us = 100400000;
	struct timeval synced = {.tv_sec = MINUTE0 + 25, .tv_usec = 410000};
	SNTP_callback(&synced, 27000);

	TEST_ASSERT_EQUAL_INT(calls_before, g_fakes.start_once_calls);
	TEST_ASSERT_EQUAL_INT(duty_calls_before, g_fakes.ledc_set_duty_calls);
	TEST_ASSERT_EQUAL_PTR(old_active, activeWWVBBuffer);
	TEST_ASSERT_EQUAL_PTR(old_staging, stagingWWVBBuffer);
	TEST_ASSERT_EQUAL_INT32(9850, (int32_t)runtime_metrics.last_sntp_step_us);

	// The already-armed tick now fires 9.85 ms late by the corrected clock: still second 26
	set_system_time(MINUTE0 + 26, 9850);
	SecondTick_Callback(NULL);
	TEST_ASSERT_EQUAL_UINT8(26, slot);
	TEST_ASSERT_TRUE(activeFrameMinute == MINUTE0);
	TEST_ASSERT_EQUAL_UINT32(0, runtime_metrics.frames_rebuilt);
	// ...and re-arms onto the corrected second
	TEST_ASSERT_EQUAL_UINT32(990150UL, (uint32_t)started_once_us(TimerSecond));
}

// --- Transmit window (CONFIG_WWVB_TX_WINDOW_ENABLE is on in the test build) ---

// 2026-07-01 00:00:00 UTC, in US daylight saving time
#define JULY0 ((time_t)1782864000)
#define MINUTES_US(m) ((int64_t)(m) * 60000000LL)

// Past the on-demand period after boot, with a sync a second ago, in US Pacific time.
static void set_window_state(int64_t uptime_us)
{
	setenv("TZ", CONFIG_WWVB_TX_WINDOW_TZ, 1);
	tzset();
	g_fakes.fake_now_us = uptime_us;
	runtime_metrics.last_sync_time_ms = (uptime_us / 1000) - 1000;
}

TEST_CASE("TxWindowContains handles a window that wraps past midnight", "[main][window]")
{
	// 23:55 to 04:30
	TEST_ASSERT_FALSE(TxWindowContains(23 * 60 + 54, 2355, 430));
	TEST_ASSERT_TRUE(TxWindowContains(23 * 60 + 55, 2355, 430));
	TEST_ASSERT_TRUE(TxWindowContains(0, 2355, 430));
	TEST_ASSERT_TRUE(TxWindowContains(4 * 60 + 29, 2355, 430));
	TEST_ASSERT_FALSE(TxWindowContains(4 * 60 + 30, 2355, 430));
	TEST_ASSERT_FALSE(TxWindowContains(12 * 60, 2355, 430));
}

TEST_CASE("TxWindowContains handles a same-day window and an all-day window", "[main][window]")
{
	TEST_ASSERT_FALSE(TxWindowContains(59, 100, 500));
	TEST_ASSERT_TRUE(TxWindowContains(60, 100, 500));
	TEST_ASSERT_TRUE(TxWindowContains(4 * 60 + 59, 100, 500));
	TEST_ASSERT_FALSE(TxWindowContains(5 * 60, 100, 500));
	TEST_ASSERT_TRUE(TxWindowContains(12 * 60, 0, 0));
	TEST_ASSERT_TRUE(TxWindowContains(12 * 60, 2355, 2355));
}

TEST_CASE("TransmitAllowed always transmits during the on-demand period after boot", "[main][window]")
{
	reset_test_fakes();
	set_window_state(MINUTES_US(CONFIG_WWVB_TX_ON_DEMAND_MINUTES) - 1);
	TEST_ASSERT_TRUE(TransmitAllowed(MINUTE0)); // 16:00 local, outside the window
}

TEST_CASE("TransmitAllowed follows the local window after the on-demand period", "[main][window]")
{
	reset_test_fakes();
	set_window_state(MINUTES_US(CONFIG_WWVB_TX_ON_DEMAND_MINUTES));
	// MINUTE0 is 16:00 PST on 31 Dec 2025
	TEST_ASSERT_FALSE(TransmitAllowed(MINUTE0));
	TEST_ASSERT_FALSE(TransmitAllowed(MINUTE0 + 7 * 3600 + 54 * 60)); // 23:54 PST
	TEST_ASSERT_TRUE(TransmitAllowed(MINUTE0 + 7 * 3600 + 55 * 60));  // 23:55 PST
	TEST_ASSERT_TRUE(TransmitAllowed(MINUTE0 + 12 * 3600 + 29 * 60)); // 04:29 PST
	TEST_ASSERT_FALSE(TransmitAllowed(MINUTE0 + 12 * 3600 + 30 * 60)); // 04:30 PST
}

TEST_CASE("TransmitAllowed uses daylight saving time for the window", "[main][window]")
{
	reset_test_fakes();
	set_window_state(MINUTES_US(CONFIG_WWVB_TX_ON_DEMAND_MINUTES));
	// 07:30 UTC is 00:30 PDT in July (in the window); in standard time it would be 23:30
	TEST_ASSERT_TRUE(TransmitAllowed(JULY0 + 7 * 3600 + 30 * 60));
	// 11:45 UTC is 04:45 PDT (closed); in standard time it would be 03:45
	TEST_ASSERT_FALSE(TransmitAllowed(JULY0 + 11 * 3600 + 45 * 60));
}

TEST_CASE("TransmitAllowed stops when the last SNTP sync is too old", "[main][window]")
{
	reset_test_fakes();
	set_window_state(MINUTES_US(CONFIG_WWVB_TX_ON_DEMAND_MINUTES) + MINUTES_US(CONFIG_WWVB_TX_MAX_SYNC_AGE_HOURS * 60));
	time_t inWindow = MINUTE0 + 8 * 3600; // 00:00 PST
	TEST_ASSERT_TRUE(TransmitAllowed(inWindow));

	runtime_metrics.last_sync_time_ms = (g_fakes.fake_now_us / 1000) - ((int64_t)CONFIG_WWVB_TX_MAX_SYNC_AGE_HOURS * 3600000LL) - 1;
	TEST_ASSERT_FALSE(TransmitAllowed(inWindow));
}

TEST_CASE("SecondTick_Callback holds the carrier off outside the window but keeps the frames in step", "[main][tick][window]")
{
	reset_test_fakes();
	set_window_state(MINUTES_US(60));
	stagingFrameMinute = MINUTE0;
	stagingFrameReady = true;
	uint8_t *staged = stagingWWVBBuffer;
	g_fakes.active_timer_handle = TimerCarrierRestore; // last symbol's restore still pending
	set_system_time(MINUTE0, 150); // 16:00 PST, slot 0

	SecondTick_Callback(NULL);

	TEST_ASSERT_FALSE(txAllowed);
	TEST_ASSERT_EQUAL_UINT32(WWVB_DUTY_REDUCED, g_fakes.ledc_last_duty);
	TEST_ASSERT_EQUAL_INT(1, g_fakes.stop_calls); // restore cancelled...
	TEST_ASSERT_EQUAL_UINT32(0, (uint32_t)started_once_us(TimerCarrierRestore)); // ...and not restarted
	TEST_ASSERT_EQUAL_UINT32(999850UL, (uint32_t)started_once_us(TimerSecond));
	TEST_ASSERT_EQUAL_UINT8(0, slot);
	TEST_ASSERT_TRUE(activeFrameMinute == MINUTE0);
	TEST_ASSERT_EQUAL_PTR(staged, activeWWVBBuffer);
	TEST_ASSERT_EQUAL_UINT32(1, runtime_metrics.frames_swapped);

	// Slot 30 still asks for the next minute's frame
	set_system_time(MINUTE0 + 30, 150);
	SecondTick_Callback(NULL);
	TEST_ASSERT_TRUE(builderTargetMinute == MINUTE0 + 60);
	TEST_ASSERT_EQUAL_UINT32(0, (uint32_t)started_once_us(TimerCarrierRestore));
}

TEST_CASE("SecondTick_Callback resumes transmitting when the window opens", "[main][tick][window]")
{
	reset_test_fakes();
	set_window_state(MINUTES_US(60));
	time_t opens = MINUTE0 + 7 * 3600 + 55 * 60; // 23:55 PST

	set_system_time(opens - 1, 150);
	SecondTick_Callback(NULL);
	TEST_ASSERT_FALSE(txAllowed);
	TEST_ASSERT_EQUAL_UINT32(0, (uint32_t)started_once_us(TimerCarrierRestore));

	set_system_time(opens, 150);
	SecondTick_Callback(NULL);
	TEST_ASSERT_TRUE(txAllowed);
	TEST_ASSERT_EQUAL_UINT8(0, slot);
	TEST_ASSERT_EQUAL_UINT32(800000UL, (uint32_t)started_once_us(TimerCarrierRestore)); // marker
}

TEST_CASE("calculateDSTDays supports multiple years", "[main][dst]")
{
	int start = 0;
	int end = 0;

	calculateDSTDays(2023, &start, &end);
	TEST_ASSERT_EQUAL_INT(71, start);
	TEST_ASSERT_EQUAL_INT(309, end);

	calculateDSTDays(2024, &start, &end);
	TEST_ASSERT_EQUAL_INT(70, start);
	TEST_ASSERT_EQUAL_INT(308, end);

	calculateDSTDays(2026, &start, &end);
	TEST_ASSERT_EQUAL_INT(67, start);
	TEST_ASSERT_EQUAL_INT(305, end);
}

TEST_CASE("isDaylightSavingTime matches start and end boundaries", "[main][dst]")
{
	TEST_ASSERT_FALSE(isDaylightSavingTime(2024, 69));
	TEST_ASSERT_TRUE(isDaylightSavingTime(2024, 70));
	TEST_ASSERT_TRUE(isDaylightSavingTime(2024, 307));
	TEST_ASSERT_FALSE(isDaylightSavingTime(2024, 308));

	TEST_ASSERT_FALSE(isDaylightSavingTime(2026, 66));
	TEST_ASSERT_TRUE(isDaylightSavingTime(2026, 67));
	TEST_ASSERT_TRUE(isDaylightSavingTime(2026, 304));
	TEST_ASSERT_FALSE(isDaylightSavingTime(2026, 305));
}

TEST_CASE("isDstAtStartOfUtcDay uses previous UTC day, rolling back over the year", "[main][dst]")
{
	// 2026: DST starts on day 67 (8 Mar), ends on day 305 (1 Nov)
	TEST_ASSERT_FALSE(isDstAtStartOfUtcDay(2026, 67));
	TEST_ASSERT_TRUE(isDstAtStartOfUtcDay(2026, 68));
	TEST_ASSERT_TRUE(isDstAtStartOfUtcDay(2026, 305));
	TEST_ASSERT_FALSE(isDstAtStartOfUtcDay(2026, 306));

	// 1 January looks at 31 December of the previous year (leap and non-leap)
	TEST_ASSERT_FALSE(isDstAtStartOfUtcDay(2026, 1));
	TEST_ASSERT_FALSE(isDstAtStartOfUtcDay(2025, 1));
}

// Build the frame for the minute after `when`, so 12:00:00 UTC lands mid-day.
static void build_frame_at(time_t when, uint8_t *signal)
{
	reset_test_fakes();
	BuildWWVBFrame(when - (when % 60) + 60, signal);
}

TEST_CASE("BuildWWVBFrame DST bits across the 2026 DST start", "[main][frame][dst]")
{
	uint8_t signal[WWVB_FRAME_BYTES];

	build_frame_at((time_t)1772884800, signal); // 2026-03-07 12:00 UTC, day before
	TEST_ASSERT_EQUAL_INT(66, decode_day_of_year(signal));
	TEST_ASSERT_EQUAL_UINT8(0, signal[57]);
	TEST_ASSERT_EQUAL_UINT8(0, signal[58]);

	build_frame_at((time_t)1772971200, signal); // 2026-03-08 12:00 UTC, DST begins today
	TEST_ASSERT_EQUAL_INT(67, decode_day_of_year(signal));
	TEST_ASSERT_EQUAL_UINT8(1, signal[57]);
	TEST_ASSERT_EQUAL_UINT8(0, signal[58]);

	build_frame_at((time_t)1773057600, signal); // 2026-03-09 12:00 UTC, DST in effect
	TEST_ASSERT_EQUAL_INT(68, decode_day_of_year(signal));
	TEST_ASSERT_EQUAL_UINT8(1, signal[57]);
	TEST_ASSERT_EQUAL_UINT8(1, signal[58]);
}

TEST_CASE("BuildWWVBFrame DST bits across the 2026 DST end", "[main][frame][dst]")
{
	uint8_t signal[WWVB_FRAME_BYTES];

	build_frame_at((time_t)1793448000, signal); // 2026-10-31 12:00 UTC, DST in effect
	TEST_ASSERT_EQUAL_INT(304, decode_day_of_year(signal));
	TEST_ASSERT_EQUAL_UINT8(1, signal[57]);
	TEST_ASSERT_EQUAL_UINT8(1, signal[58]);

	build_frame_at((time_t)1793534400, signal); // 2026-11-01 12:00 UTC, DST ends today
	TEST_ASSERT_EQUAL_INT(305, decode_day_of_year(signal));
	TEST_ASSERT_EQUAL_UINT8(0, signal[57]);
	TEST_ASSERT_EQUAL_UINT8(1, signal[58]);

	build_frame_at((time_t)1793620800, signal); // 2026-11-02 12:00 UTC, standard time
	TEST_ASSERT_EQUAL_INT(306, decode_day_of_year(signal));
	TEST_ASSERT_EQUAL_UINT8(0, signal[57]);
	TEST_ASSERT_EQUAL_UINT8(0, signal[58]);
}

#if CONFIG_WWVB_PHASE_MODULATION
// Phase-modulated time code helpers: read fields back out of the phase half of a frame buffer.
static uint32_t decode_pm_minutes(const uint8_t *frame)
{
	const uint8_t *p = frame + WWVB_PHASE_OFFSET;
	uint32_t t = (uint32_t)p[18] << 25;
	for (int i = 0; i < 9; i++)
		t |= (uint32_t)p[20 + i] << (24 - i);
	for (int i = 0; i < 9; i++)
		t |= (uint32_t)p[30 + i] << (15 - i);
	for (int i = 0; i < 7; i++)
		t |= (uint32_t)p[40 + i] << (6 - i);
	return t;
}

static uint8_t decode_pm_dst_ls(const uint8_t *frame)
{
	const uint8_t *p = frame + WWVB_PHASE_OFFSET;
	return (uint8_t)((p[47] << 4) | (p[48] << 3) | (p[50] << 2) | (p[51] << 1) | p[52]);
}

TEST_CASE("BuildWWVBFrame adds the phase time code for the same minute", "[main][frame][pm]")
{
	static const uint8_t sync_T[13] = {0, 0, 1, 1, 1, 0, 1, 1, 0, 1, 0, 0, 0};
	reset_test_fakes();
	uint8_t signal[WWVB_FRAME_BYTES];

	BuildWWVBFrame(MINUTE0, signal); // 2026-01-01 00:00 UTC

	const uint8_t *p = signal + WWVB_PHASE_OFFSET;
	TEST_ASSERT_EQUAL_UINT8_ARRAY(sync_T, p, 13);
	TEST_ASSERT_EQUAL_UINT32(wwvbMinutesSince2000((int64_t)MINUTE0), decode_pm_minutes(signal));
	TEST_ASSERT_EQUAL_UINT8(p[46], p[19]); // time[0] repeated
	TEST_ASSERT_EQUAL_HEX8(0x08, decode_pm_dst_ls(signal)); // 01000: DST not in effect
	TEST_ASSERT_EQUAL_UINT8(0, p[49]);                       // no NIST notice
	TEST_ASSERT_EQUAL_UINT8(0, p[59]);
	uint8_t dst_next = (uint8_t)((p[53] << 5) | (p[54] << 4) | (p[55] << 3) | (p[56] << 2) | (p[57] << 1) | p[58]);
	TEST_ASSERT_EQUAL_HEX8(WWVB_PM_DST_NEXT_US, dst_next);
	// The amplitude half is unchanged by the phase code
	TEST_ASSERT_EQUAL_UINT8(2, signal[0]);
	TEST_ASSERT_EQUAL_INT(26, decode_year_2digit(signal));
}

TEST_CASE("BuildWWVBFrame phase DST state follows bits 57 and 58", "[main][frame][dst][pm]")
{
	uint8_t signal[WWVB_FRAME_BYTES];

	build_frame_at((time_t)1772971200, signal); // 2026-03-08 12:00 UTC, DST begins today
	TEST_ASSERT_EQUAL_HEX8(0x16, decode_pm_dst_ls(signal)); // 10110
	build_frame_at((time_t)1773057600, signal); // 2026-03-09 12:00 UTC, DST in effect
	TEST_ASSERT_EQUAL_HEX8(0x03, decode_pm_dst_ls(signal)); // 00011
	build_frame_at((time_t)1793534400, signal); // 2026-11-01 12:00 UTC, DST ends today
	TEST_ASSERT_EQUAL_HEX8(0x15, decode_pm_dst_ls(signal)); // 10101
	build_frame_at((time_t)1793620800, signal); // 2026-11-02 12:00 UTC, standard time
	TEST_ASSERT_EQUAL_HEX8(0x08, decode_pm_dst_ls(signal)); // 01000
}
#endif

TEST_CASE("Carrier restore applies the second's phase bit", "[main][tick][pm]")
{
	reset_test_fakes();
	activeFrameMinute = MINUTE0;
	activeWWVBBuffer[7] = 1;
	activeWWVBBuffer[WWVB_PHASE_OFFSET + 7] = 1;
	set_system_time(MINUTE0 + 7, 150);
	SecondTick_Callback(NULL);
	CarrierRestore_Callback(NULL);

	TEST_ASSERT_EQUAL_UINT32(WWVB_DUTY_FULL, g_fakes.ledc_last_duty);
	TEST_ASSERT_EQUAL_UINT32(WWVB_HPOINT_INVERTED, g_fakes.ledc_last_hpoint);

	activeWWVBBuffer[8] = 0;
	activeWWVBBuffer[WWVB_PHASE_OFFSET + 8] = 0;
	set_system_time(MINUTE0 + 8, 150);
	SecondTick_Callback(NULL);
	TEST_ASSERT_EQUAL_UINT32(WWVB_DUTY_REDUCED, g_fakes.ledc_last_duty); // carrier off, phase unchanged
	TEST_ASSERT_EQUAL_UINT32(1, g_fakes.ledc_hpoint_calls);
	CarrierRestore_Callback(NULL);

	TEST_ASSERT_EQUAL_UINT32(WWVB_DUTY_FULL, g_fakes.ledc_last_duty);
	TEST_ASSERT_EQUAL_UINT32(WWVB_HPOINT_NORMAL, g_fakes.ledc_last_hpoint);
}

TEST_CASE("get_device_service_name formats PROV suffix from MAC", "[main][wifi]")
{
	reset_test_fakes();
	char service_name[12] = {0};
	g_fakes.fake_mac[0] = 0xAA;
	g_fakes.fake_mac[1] = 0xBB;
	g_fakes.fake_mac[2] = 0xCC;
	g_fakes.fake_mac[3] = 0xA1;
	g_fakes.fake_mac[4] = 0xB2;
	g_fakes.fake_mac[5] = 0xC3;

	get_device_service_name(service_name, sizeof(service_name));

	TEST_ASSERT_EQUAL_INT(1, g_fakes.wifi_get_mac_calls);
	TEST_ASSERT_EQUAL_STRING("PROV_A1B2C3", service_name);
}

TEST_CASE("wifi_event_handler connects on STA_START only when not provisioning", "[main][wifi]")
{
	reset_test_fakes();

	provisioning_in_progress = false;
	wifi_event_handler(NULL, WIFI_EVENT, WIFI_EVENT_STA_START, NULL);
	TEST_ASSERT_EQUAL_INT(1, g_fakes.wifi_connect_calls);
	TEST_ASSERT_EQUAL_INT(WIFI_STATE_CONNECTING, wifi_state);

	reset_test_fakes();
	provisioning_in_progress = true;
	wifi_event_handler(NULL, WIFI_EVENT, WIFI_EVENT_STA_START, NULL);
	TEST_ASSERT_EQUAL_INT(0, g_fakes.wifi_connect_calls);
}

TEST_CASE("wifi_event_handler retries at once, then schedules a slow retry", "[main][wifi]")
{
	reset_test_fakes();

	// Last quick retry: reconnects straight away
	s_retry_num = wifi_retry_limit - 1;
	wifi_event_handler(NULL, WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, NULL);
	TEST_ASSERT_EQUAL_INT(wifi_retry_limit, s_retry_num);
	TEST_ASSERT_EQUAL_INT(1, g_fakes.wifi_connect_calls);
	TEST_ASSERT_EQUAL_UINT32(1, runtime_metrics.wifi_disconnects);
	TEST_ASSERT_EQUAL_UINT32(0, (uint32_t)started_once_us(TimerWiFiRetry));

	// Quick retries used up: no immediate attempt, but one is scheduled 5 s later
	wifi_event_handler(NULL, WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, NULL);
	TEST_ASSERT_EQUAL_INT(wifi_retry_limit, s_retry_num);
	TEST_ASSERT_EQUAL_INT(1, g_fakes.wifi_connect_calls);
	TEST_ASSERT_EQUAL_UINT32(5000000UL, (uint32_t)started_once_us(TimerWiFiRetry));
	TEST_ASSERT_EQUAL_UINT32(2, runtime_metrics.wifi_disconnects);
}

TEST_CASE("wifi_event_handler slow retries double up to 5 minutes and never stop", "[main][wifi]")
{
	static const uint32_t expected_s[MAX_TIMER_STARTS] = {5, 10, 20, 40, 80, 160, 300, 300};
	reset_test_fakes();
	s_retry_num = wifi_retry_limit;

	for (int i = 0; i < MAX_TIMER_STARTS; i++)
		wifi_event_handler(NULL, WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, NULL);

	TEST_ASSERT_EQUAL_INT(MAX_TIMER_STARTS, g_fakes.start_once_calls);
	for (int i = 0; i < MAX_TIMER_STARTS; i++)
	{
		TEST_ASSERT_EQUAL_PTR(TimerWiFiRetry, g_fakes.start_once[i].handle);
		TEST_ASSERT_EQUAL_UINT32(expected_s[i] * 1000000UL, (uint32_t)g_fakes.start_once[i].timeout_us);
	}
	TEST_ASSERT_EQUAL_INT(0, g_fakes.wifi_connect_calls);
}

TEST_CASE("WiFiRetry_Callback connects, or reschedules if the attempt can't start", "[main][wifi]")
{
	reset_test_fakes();
	WiFiRetry_Callback(NULL);
	TEST_ASSERT_EQUAL_INT(1, g_fakes.wifi_connect_calls);
	TEST_ASSERT_EQUAL_INT(0, g_fakes.start_once_calls); // a failure arrives as a disconnect event

	reset_test_fakes();
	g_fakes.wifi_connect_result = ESP_FAIL;
	wifi_backoff_ms = 20000;
	WiFiRetry_Callback(NULL);
	TEST_ASSERT_EQUAL_INT(1, g_fakes.wifi_connect_calls);
	TEST_ASSERT_EQUAL_UINT32(20000000UL, (uint32_t)started_once_us(TimerWiFiRetry));
}

TEST_CASE("wifi_event_handler GOT_IP resets the retries and cancels a slow retry", "[main][wifi]")
{
	reset_test_fakes();
	ip_event_got_ip_t got_ip = {0};
	s_retry_num = wifi_retry_limit;
	wifi_backoff_ms = 80000;
	g_fakes.active_timer_handle = TimerWiFiRetry;

	wifi_event_handler(NULL, IP_EVENT, IP_EVENT_STA_GOT_IP, &got_ip);
	TEST_ASSERT_EQUAL_INT(0, s_retry_num);
	TEST_ASSERT_EQUAL_UINT32(0, wifi_backoff_ms);
	TEST_ASSERT_EQUAL_INT(1, g_fakes.stop_calls);

	// The next drop starts with a quick retry again
	wifi_event_handler(NULL, WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, NULL);
	TEST_ASSERT_EQUAL_INT(1, g_fakes.wifi_connect_calls);
	TEST_ASSERT_EQUAL_INT(1, s_retry_num);
}

TEST_CASE("wifi_event_handler GOT_IP updates state and counters", "[main][wifi]")
{
	reset_test_fakes();
	ip_event_got_ip_t got_ip = {0};

	wifi_state = WIFI_STATE_DISCONNECTED;
	s_retry_num = 5;
	wifi_event_handler(NULL, IP_EVENT, IP_EVENT_STA_GOT_IP, &got_ip);

	TEST_ASSERT_EQUAL_INT(WIFI_STATE_CONNECTED, wifi_state);
	TEST_ASSERT_EQUAL_INT(0, s_retry_num);
	TEST_ASSERT_EQUAL_UINT32(1, runtime_metrics.wifi_reconnects);
	TEST_ASSERT_NOT_EQUAL(0, g_fakes.event_bits_or & WIFI_CONNECTED_BIT);

	wifi_event_handler(NULL, IP_EVENT, IP_EVENT_STA_GOT_IP, &got_ip);
	TEST_ASSERT_EQUAL_UINT32(1, runtime_metrics.wifi_reconnects);
}

TEST_CASE("wifi_event_handler GOT_IP turns power save off unless provisioning", "[main][wifi]")
{
	reset_test_fakes();
	ip_event_got_ip_t got_ip = {0};

	provisioning_in_progress = false;
	wifi_event_handler(NULL, IP_EVENT, IP_EVENT_STA_GOT_IP, &got_ip);
	TEST_ASSERT_EQUAL_INT(1, g_fakes.wifi_set_ps_calls);
	TEST_ASSERT_EQUAL_INT(WIFI_PS_NONE, g_fakes.wifi_last_ps);

	// Bluetooth still shares the radio while provisioning, so power save must stay on.
	reset_test_fakes();
	provisioning_in_progress = true;
	wifi_event_handler(NULL, IP_EVENT, IP_EVENT_STA_GOT_IP, &got_ip);
	TEST_ASSERT_EQUAL_INT(0, g_fakes.wifi_set_ps_calls);
}

TEST_CASE("wifi_event_handler PROV_END releases Bluetooth, then turns power save off", "[main][wifi]")
{
	reset_test_fakes();

	provisioning_in_progress = true;
	wifi_event_handler(NULL, NETWORK_PROV_EVENT, NETWORK_PROV_END, NULL);
	TEST_ASSERT_FALSE(provisioning_in_progress);
	TEST_ASSERT_EQUAL_INT(1, g_fakes.prov_deinit_calls);
	TEST_ASSERT_EQUAL_INT(1, g_fakes.wifi_set_ps_calls);
	TEST_ASSERT_EQUAL_INT(WIFI_PS_NONE, g_fakes.wifi_last_ps);
	TEST_ASSERT_EQUAL_INT(1, g_fakes.wifi_connect_calls);
}
