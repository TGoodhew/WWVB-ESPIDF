/*
  WWVB Emulator for Adafruit Huzzah32 Featherboard (ESP32)

  There has been construction up the hill from me and this has caused the WWVB signal to be degraded all across my house except for one rear corner.
  Every daylight savings change I need to cycle my atomic clocks through this corner to get them updated. The goal of this emulator is to grab the current
  time via NTP and then create a local signal that my clocks can sync to.

  How WWVB works, in brief
  ------------------------
  WWVB (Fort Collins, Colorado) broadcasts a 60 kHz carrier. Each second it lowers the carrier at
  the start of the second and restores it later in the second; how long it stays low carries one
  symbol: 0.2 s for a 0, 0.5 s for a 1, and 0.8 s for a marker. Sixty symbols (one minute) make a
  frame that gives the UTC minute, hour, day of year, year, and daylight-saving-time flags. A
  radio-controlled clock times those low periods to read the frame.

  How this firmware works
  -----------------------
  1. app_main() starts Wi-Fi. On first boot, BLE provisioning gets the network name and password
     from Espressif's phone app (SetupWiFi(), wifi_event_handler()).
  2. Once Wi-Fi is up, SetupSNTP() starts the NTP client (ntp_client.c). It sets the ESP32's
     system time to UTC and keeps it there.
  3. The first time it does, SNTP_callback() starts the second tick (TimerSecond_ISR()). The tick
     fires on every whole second of system time and calls TransmitSecond(), which drops the
     carrier and starts the carrier-restore timer (TimerSignalReenable_ISR()) for 0.2, 0.5 or 0.8 s.
  4. The 60 symbols for each minute come from BuildWWVBFrame() (bit layout in wwvb_codec.c).
     Two buffers are used: the tick reads the "active" frame while FrameBuilderTask() fills the
     "staging" frame for the next minute, and they're swapped at second 0.
  5. The 60 kHz carrier itself is hardware PWM from the LEDC peripheral (Setup60KHzOutput()). The
     code only switches its duty between 50% (full carrier) and 0% (output held low).

  A note on names: functions ending in _ISR here are esp_timer callbacks. ESP-IDF runs them in its
  high-priority esp_timer task, not in a hardware interrupt, so they may call ESP-IDF functions
  such as logging and LEDC. They should still be short, because every timer shares that task.

  Change log (later changes are in the git history and README.md):

    0.1   Deploy default ESP32 app using ESP-IDF only
    0.2   Create a first version using the code generation from https://www.instructables.com/WWVB-radio-time-signal-generator-for-ATTINY45-or-A/
    0.3   Use ESP32 timers to enable tweaking of the modulation to match the proper signal timing
    0.4   Added encoding to create the bit patterns for Years, Days, Hours & Minutes from the system time converted to UTC
    0.5   Added BLE WiFi provisioning using the ESP-IDF example code
    0.6   Added SNTP call & synd to get UTC time
    0.7   Added 60KHz output using the ESP32 LEDC PWM
    0.8   Implemented ESP Logging & Error Checking
*/

#include <stdio.h>
#include <inttypes.h>
#include <string.h>
#include <time.h>
#include <sys/time.h>
#include "sdkconfig.h"
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_timer.h>
#include <driver/gpio.h>
#include <driver/ledc.h>
#include <esp_log.h>
#include <esp_wifi.h>
#include <nvs_flash.h>
#include <esp_netif.h>
#include <network_provisioning/manager.h>
#include <network_provisioning/scheme_ble.h>
#include "wwvb_codec.h"
#include "ntp_client.h"

// Debug output: prints each transmitted symbol (0, 1 or M) to the serial console as it is sent,
// and the current time at the end of each minute. Comment this out for a quieter log.
#define WWVBDEBUG

// Compile-time reminder in non-debug builds (WWVBDEBUG commented out) to change the BLE
// provisioning proof-of-possession from its default. The preprocessor can't compare strings, so
// this prints in every non-debug build, whether or not CONFIG_WWVB_WIFI_POP has been changed.
#if !defined(WWVBDEBUG) && defined(CONFIG_WWVB_WIFI_POP)
#if __cplusplus
#warning "Using default PoP ('abcd1234') for production build. Change CONFIG_WWVB_WIFI_POP for security."
#else
#pragma message("WARNING: Using default PoP for production build. Set CONFIG_WWVB_WIFI_POP.")
#endif
#endif

// Compile-time reminder that this build only outputs a test carrier (not a working transmitter)
#if CONFIG_WWVB_CARRIER_TEST
#pragma message("WARNING: CONFIG_WWVB_CARRIER_TEST is enabled - this build outputs a continuous carrier only, no WWVB time code.")
#endif

// LEDC duty resolution for the carrier. The LEDC clock divider is fixed point with 1/256 steps,
// and a coarser duty resolution leaves a larger divider, so the rounding error is smaller.
// From the 80 MHz APB clock: 1-bit gives 59,999.88 Hz, while 8-bit gives 60,015.0 Hz (+250 ppm),
// which sits on the edge of a WWVB receiver's narrow crystal filter (issue #72).
#define WWVB_DUTY_RESOLUTION LEDC_TIMER_1_BIT
// LEDC duty for full carrier: 50% at 1-bit resolution
#define WWVB_DUTY_FULL 1
// LEDC duty for reduced carrier: output held low (never floated, so a resonant coil can't kick back)
#define WWVB_DUTY_REDUCED 0
// LEDC hpoint for each carrier phase. At 1-bit resolution, moving the high half of the cycle by one
// count inverts the carrier: a 180 degree phase flip at the same frequency.
#define WWVB_HPOINT_NORMAL 0
#define WWVB_HPOINT_INVERTED 1

// A frame buffer holds the 60 amplitude symbols (0, 1, or 2 for a marker) followed by the 60
// phase bits (CONFIG_WWVB_PHASE_MODULATION; all 0 when it is off).
#define WWVB_FRAME_SLOTS 60
#define WWVB_PHASE_OFFSET WWVB_FRAME_SLOTS
#define WWVB_FRAME_BYTES (2 * WWVB_FRAME_SLOTS)

// Function prototypes for this file. The frame encoding is in wwvb_codec.c and the NTP client in
// ntp_client.c and ntp_math.c.
void TimerSignalReenable_ISR(void *param);
void ZeroCarrier();
void TimerSecond_ISR(void *param);
void TransmitSecond(time_t second);
bool TransmitAllowed(time_t second);
bool TxWindowContains(int minuteOfDay, int startHHMM, int endHHMM);
void TimerSyncWait_ISR(void *param);
#if CONFIG_WWVB_STATUS_HEARTBEAT_ENABLE
void TimerHeartbeat_ISR(void *param);
#endif
void FrameBuilderTask(void *param);
void SetupWiFi();
void SetupSNTP();
void SetupTimers();
void BuildWWVBFrame(time_t minuteStart, uint8_t *signal);
static time_t NearestSecond(const struct timeval *tv);
static int64_t UsecUntilSecond(const struct timeval *now, time_t second);
void calculateDSTDays(int year, int *startDay, int *endDay);
bool isDaylightSavingTime(int year, int daysPassed);
bool isDstAtStartOfUtcDay(int year, int dayOfYear);
void LogCurrentTime();
static void wifi_event_handler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data);
static void get_device_service_name(char *service_name, size_t max);
static void KeepWiFiAwake(void);
static void WiFiRetry_Callback(void *param);
static void ScheduleWiFiRetry(void);
void Setup60KHzOutput();
void SNTP_callback(const struct timeval *tv, int64_t rtt_us);
void HealthCheck_ISR();

// Settings from menuconfig (main/Kconfig), copied into typed constants
static const char *ntpServer = CONFIG_WWVB_NTP_SERVER;
static const gpio_num_t status_led_gpio = (gpio_num_t)CONFIG_WWVB_STATUS_LED_GPIO;
static const gpio_num_t wwvb_output_gpio = (gpio_num_t)CONFIG_WWVB_OUTPUT_GPIO;
static const uint32_t wwvb_carrier_freq_hz = (uint32_t)CONFIG_WWVB_CARRIER_FREQ_HZ;
static const int wifi_retry_limit = CONFIG_WWVB_WIFI_RETRY_LIMIT;
// The LED timers toggle the LED, so they run at twice the blink rate: one toggle per half cycle.
static const uint64_t status_led_blink_period_us = 1000000ULL / (2ULL * (uint64_t)CONFIG_WWVB_STATUS_LED_BLINK_HZ);
#if CONFIG_WWVB_STATUS_HEARTBEAT_ENABLE
static const uint64_t status_heartbeat_period_us = 1000000ULL / (2ULL * (uint64_t)CONFIG_WWVB_STATUS_HEARTBEAT_HZ);
#endif

// Frame double buffering. The second tick reads the symbol for each second from the "active"
// buffer, while FrameBuilderTask() writes the next minute's frame into the "staging" buffer. At
// second 0 of the new minute the tick swaps the two pointers, so the tick never reads a
// half-written frame and never has to wait for one to be built.
uint8_t WWVBBufferA[WWVB_FRAME_BYTES] = {0};
uint8_t WWVBBufferB[WWVB_FRAME_BYTES] = {0};
uint8_t *activeWWVBBuffer = WWVBBufferA;
uint8_t *stagingWWVBBuffer = WWVBBufferB;
// UTC start (seconds since the epoch) of the minute each buffer encodes, or -1 if it holds no frame.
volatile time_t activeFrameMinute = -1;
volatile time_t stagingFrameMinute = -1;
// Minute the frame builder task should build next (set by the second tick before notifying it).
volatile time_t builderTargetMinute = -1;
// Slot (second of the minute) last transmitted, derived from system time rather than counted.
volatile uint8_t slot = 0;
// Last second transmitted, so a duplicate tick after a clock step is ignored.
volatile time_t lastTransmittedSecond = -1;
// True once FrameBuilderTask() has finished writing the staging buffer.
volatile bool stagingFrameReady = false;
// Set by the first SNTP sync. Later syncs only correct system time; the ticks follow it.
volatile bool transmissionStarted = false;
// Whether the last tick was allowed to transmit (CONFIG_WWVB_TX_WINDOW_ENABLE), to log changes.
static bool txAllowed = true;
// Carrier phase (LEDC hpoint) the restore timer applies when it brings the carrier back this second.
static volatile uint32_t restoreHpoint = WWVB_HPOINT_NORMAL;
// FrameBuilderTask(), which the second tick wakes with a task notification.
TaskHandle_t frameBuilderTaskHandle = NULL;

// Slot at which the frame builder is asked to build the next minute's frame.
#define WWVB_BUILD_NEXT_FRAME_SLOT 30

// Wi-Fi and BLE provisioning state
bool is_provisioned = false;            // Wi-Fi credentials are already stored in NVS
bool provisioning_in_progress = false;  // BLE provisioning is running; don't connect yet
int s_retry_num = 0;                    // quick reconnect attempts since the last successful connection
// FreeRTOS event group app_main() waits on. The event handler sets WIFI_CONNECTED_BIT when an IP
// address is assigned.
EventGroupHandle_t s_wifi_event_group;
const int WIFI_CONNECTED_BIT = BIT0;

// Reconnecting after the quick retries. If CONFIG_WWVB_WIFI_RETRY_LIMIT attempts in a row fail, the
// access point is probably down (a router reboot or a power cut), so the firmware keeps trying, but
// less often: after 5 s, then 10 s, 20 s and so on, doubling up to 5 minutes between attempts.
// Connecting again resets both the quick retries and the delay.
#define WIFI_BACKOFF_FIRST_MS 5000
#define WIFI_BACKOFF_MAX_MS 300000
static uint32_t wifi_backoff_ms = 0; // delay before the next slow attempt; 0 until the quick retries run out

// Wi-Fi connection state, reported as st= in the HEALTH log line (0, 1 or 2)
typedef enum
{
    WIFI_STATE_DISCONNECTED = 0,
    WIFI_STATE_CONNECTING,
    WIFI_STATE_CONNECTED
} wifi_state_t;

// Counters and timings reported once a minute in the HEALTH log line (HealthCheck_ISR()). The
// timestamps and periods are on the esp_timer clock (time since boot), which never jumps when SNTP
// corrects system time.
typedef struct
{
    uint64_t uptime_sec;
    uint32_t frames_generated;     // frames built, by the builder task or at the tick
    uint32_t frames_swapped;       // staged frames swapped in at second 0
    uint32_t wifi_disconnects;
    uint32_t wifi_reconnects;      // times an IP address was obtained after being disconnected
    uint32_t sntp_syncs;           // times the NTP client set system time
    int64_t last_sync_time_ms;     // when it last did (used by the transmit window's age check)
    int64_t last_frame_generated_ms;
    int64_t last_frame_swapped_ms;
    int64_t last_second_tick_us;   // when the last tick ran
    int64_t last_second_period_us; // time between the last two ticks (should be about 1,000,000)
    int64_t max_second_jitter_us;  // largest difference of that period from 1 s
    int64_t last_minute_period_us; // time between the last two second-0 ticks (about 60,000,000)
    int64_t max_minute_drift_us;   // largest difference of that period from 60 s
    int64_t last_tick_offset_us;   // tick time minus the whole second it was meant for (system time)
    int64_t max_tick_offset_us;    // largest absolute tick offset seen
    int64_t last_sntp_step_us;     // how far the last SNTP resync moved system time
    int64_t last_sntp_rtt_us;      // round trip of the NTP reply the last sync used
    uint32_t frames_rebuilt;       // frames built at the tick because no matching staged frame was ready
    uint32_t duplicate_ticks;      // ticks skipped because their second was already transmitted
} runtime_metrics_t;

static wifi_state_t wifi_state = WIFI_STATE_DISCONNECTED;
static runtime_metrics_t runtime_metrics = {0};

// esp_timer software timers, created in SetupTimers(). esp_timer counts in microseconds from the
// same crystal as the rest of the chip; its callbacks run in ESP-IDF's esp_timer task.

// Restores full carrier 200, 500 or 800 ms into each second
esp_timer_handle_t TimerCarrierRestore = NULL;

// Second tick: a one-shot re-armed every second for the next whole second of system time
esp_timer_handle_t TimerSecond = NULL;
// Fast status LED blink while waiting for the first SNTP sync
esp_timer_handle_t TimerSyncWait = NULL;

#if CONFIG_WWVB_STATUS_HEARTBEAT_ENABLE
// Slow status LED blink once the time is set and transmission has started
esp_timer_handle_t TimerHeartbeat = NULL;
#endif

// One-shot: the next slow Wi-Fi reconnect attempt (created in SetupWiFi())
esp_timer_handle_t TimerWiFiRetry = NULL;

// LEDC channel driving the 60 kHz carrier on CONFIG_WWVB_OUTPUT_GPIO (set up in Setup60KHzOutput())
ledc_channel_config_t ledc_channel;

// Entry point, called by ESP-IDF once the chip has booted. It sets everything up in order, then
// idles: from then on the work is done by timers, the frame builder task and the NTP client task.
void app_main(void)
{
    // Unbuffered stdout, so each debug symbol appears on the serial console as it's sent.
    setvbuf(stdout, NULL, _IONBF, 0);

    ESP_LOGI("GPIO", "Configuring GPIO");

    // Status LED: blinks fast while waiting for the time, then slowly as a heartbeat.
    gpio_reset_pin(status_led_gpio);
    gpio_set_direction(status_led_gpio, GPIO_MODE_OUTPUT);

#if CONFIG_WWVB_CARRIER_TEST
    // Continuous, unkeyed carrier so a counter can measure its frequency. Wi-Fi,
    // provisioning, SNTP and the WWVB timers are never started.
    Setup60KHzOutput();
    ESP_ERROR_CHECK(ledc_set_duty(ledc_channel.speed_mode, ledc_channel.channel, WWVB_DUTY_FULL));
    ESP_ERROR_CHECK(ledc_update_duty(ledc_channel.speed_mode, ledc_channel.channel));
    ESP_ERROR_CHECK(gpio_set_level(status_led_gpio, 1)); // Solid LED: test build, not transmitting time
    ESP_LOGW("TEST", "CARRIER TEST MODE: continuous %" PRIu32 " Hz carrier on GPIO%d, no WWVB time code",
             wwvb_carrier_freq_hz, wwvb_output_gpio);
    while (1)
    {
        vTaskDelay(portMAX_DELAY);
    }
#endif

#if CONFIG_WWVB_TX_WINDOW_ENABLE
    // Local time is only used to place the transmit window; the time code itself is UTC.
    setenv("TZ", CONFIG_WWVB_TX_WINDOW_TZ, 1);
    tzset();
    ESP_LOGI("TX", "Transmit window %04d-%04d local (%s), %d min after boot, sync max age %d h",
             CONFIG_WWVB_TX_WINDOW_START, CONFIG_WWVB_TX_WINDOW_END, CONFIG_WWVB_TX_WINDOW_TZ,
             CONFIG_WWVB_TX_ON_DEMAND_MINUTES, CONFIG_WWVB_TX_MAX_SYNC_AGE_HOURS);
#endif

#if CONFIG_WWVB_PHASE_MODULATION
    ESP_LOGW("PM", "EXPERIMENTAL phase-modulated time code on (not yet verified with a receiver)");
#else
    ESP_LOGI("PM", "Amplitude time code only (phase modulation off)");
#endif

    ESP_LOGI("NVS", "Initializing NVS partition");

    /* Initialize NVS (non-volatile storage, a key-value store in flash). Wi-Fi keeps its
     * calibration data and the provisioned network name and password there. */
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        /* NVS partition was truncated
        * and needs to be erased */
        ESP_ERROR_CHECK(nvs_flash_erase());

        /* Retry nvs_flash_init */
        ESP_ERROR_CHECK(nvs_flash_init());
    }

    ESP_LOGI("WiFi", "Initializing WiFi");

    SetupWiFi();

    // Block here until wifi_event_handler() reports an IP address. On a first boot that includes
    // BLE provisioning, so it can take minutes. The event handler keeps retrying, so if the access
    // point is down at boot, the firmware carries on from here once it comes back.
    ESP_LOGI("WiFi", "Waiting for WiFi connection before SNTP initialization");
    xEventGroupWaitBits(s_wifi_event_group,
                        WIFI_CONNECTED_BIT,
                        pdFALSE,
                        pdFALSE,
                        portMAX_DELAY);

    ESP_LOGI("SNTP", "WWVB buffers will be initialized after SNTP sync");

    // Frame builder task: sleeps until the second tick asks it for the next minute's frame.
    // 4096-byte stack, priority 5 (above idle, below the NTP client and esp_timer tasks).
    xTaskCreatePinnedToCore(FrameBuilderTask,
                            "WWVBFrameBuilder",
                            4096,
                            NULL,
                            5,
                            &frameBuilderTaskHandle,
                            tskNO_AFFINITY);

    ESP_LOGI("SNTP", "Initializing Timers");

    SetupTimers(); // created, not started: SNTP_callback() starts the second tick

    ESP_LOGI("SNTP", "Initializing Signal Output");

    Setup60KHzOutput(); // output held low until the first SNTP sync

    ESP_LOGI("SNTP", "Initializing SNTP");

    SetupSNTP();

    // Nothing left for this task to do; everything else is driven by timers and other tasks.
    while (1)
    {
        vTaskDelay(1000 / portTICK_PERIOD_MS);
    }
}

// Start the fast "waiting for time" LED blink and the NTP client. The client calls
// SNTP_callback() each time it sets system time.
void SetupSNTP()
{
    // Toggle every half-cycle to achieve configured full-cycle blink rate.
    ESP_ERROR_CHECK(esp_timer_start_periodic(TimerSyncWait, status_led_blink_period_us));

    ntp_client_start(ntpServer, CONFIG_WWVB_NTP_POLL_SECONDS, SNTP_callback);
}

// System time and esp_timer time at the last second tick, used to measure how far an SNTP resync
// moves system time.
static int64_t lastTickSystemUs = 0;
static int64_t lastTickTimerUs = 0;

// Called by the NTP client (from its own task) each time it sets system time, with the time it set
// and the round trip of the NTP reply it used. The first call starts transmission; later calls only
// record how far the clock moved. Between replies the client also nudges system time once a second
// to correct the crystal's frequency error; those small corrections don't call this.
void SNTP_callback(const struct timeval *tv, int64_t rtt_us)
{
    runtime_metrics.sntp_syncs++;
    runtime_metrics.last_sync_time_ms = esp_timer_get_time() / 1000;
    runtime_metrics.last_sntp_rtt_us = rtt_us;

    if (transmissionStarted)
    {
        // A later resync only corrects system time. The second tick re-arms from system time every
        // second and the slot is derived from it, so transmission follows the correction without
        // the timers or frame buffers being touched here.
        if (lastTickTimerUs == 0)
        {
            // No tick yet, so nothing to measure the step against.
            ESP_LOGI("SNTP", "SNTP resync before the first tick (rtt %lld us)", rtt_us);
            return;
        }
        // The step is the new system time minus what system time would have been without the
        // resync: system time at the last tick plus the esp_timer time elapsed since then.
        int64_t synced_us = (int64_t)tv->tv_sec * 1000000LL + (int64_t)tv->tv_usec;
        int64_t predicted_us = lastTickSystemUs + (esp_timer_get_time() - lastTickTimerUs);
        runtime_metrics.last_sntp_step_us = synced_us - predicted_us;
        ESP_LOGI("SNTP", "SNTP resync moved system time by %+lld us (rtt %lld us)",
                 runtime_metrics.last_sntp_step_us, rtt_us);
        return;
    }

    // First sync: system time is now UTC, so transmission can start.
    ESP_LOGI("SNTP", "SNTP Synchronized (rtt %lld us)", rtt_us);
    transmissionStarted = true;

    // Stop the fast "waiting" blink and switch to the heartbeat.
    if (esp_timer_is_active(TimerSyncWait))
        ESP_ERROR_CHECK(esp_timer_stop(TimerSyncWait));
    ESP_ERROR_CHECK(gpio_set_level(status_led_gpio, 0));

#if CONFIG_WWVB_STATUS_HEARTBEAT_ENABLE
    ESP_ERROR_CHECK(esp_timer_start_periodic(TimerHeartbeat, status_heartbeat_period_us));
#endif

    // Full carrier until the first tick. Transmission starts at the next whole second, mid-minute
    // if need be; the tick builds the current minute's frame and picks the slot from the time.
    ESP_ERROR_CHECK(ledc_set_duty(ledc_channel.speed_mode, ledc_channel.channel, WWVB_DUTY_FULL));
    ESP_ERROR_CHECK(ledc_update_duty(ledc_channel.speed_mode, ledc_channel.channel));

    int64_t first_tick_us = UsecUntilSecond(tv, tv->tv_sec + 1);
    ESP_LOGI("SNTP", "WWVB transmission starts in %lld ms", first_tick_us / 1000);
    ESP_ERROR_CHECK(esp_timer_start_once(TimerSecond, first_tick_us));
}

// Bring up the network stack and Wi-Fi. If no Wi-Fi credentials are stored yet, start BLE
// provisioning so they can be sent from Espressif's phone app; otherwise connect straight away.
// Either way the result arrives later, as events handled by wifi_event_handler().
void SetupWiFi()
{
    /* Initialize TCP/IP */
    ESP_ERROR_CHECK(esp_netif_init());

    /* Initialize the event loop */
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_wifi_event_group = xEventGroupCreate();

    /* Timer for the slow reconnect attempts once the quick retries have run out */
    const esp_timer_create_args_t timer_wifi_retry_config = {
        .callback = &WiFiRetry_Callback,
        .name = "WiFi Retry"};
    ESP_ERROR_CHECK(esp_timer_create(&timer_wifi_retry_config, &TimerWiFiRetry));

    /* Register our event handler for Wi-Fi, IP and Provisioning related events */
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(NETWORK_PROV_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(PROTOCOMM_TRANSPORT_BLE_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(PROTOCOMM_SECURITY_SESSION_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL));

    /* Initialize Wi-Fi including netif with default config */
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    /* Configuration for the provisioning manager */
    network_prov_mgr_config_t network_prov_config = {
        .scheme = network_prov_scheme_ble,
        .scheme_event_handler = NETWORK_PROV_SCHEME_BLE_EVENT_HANDLER_FREE_BTDM};

    /* Initialize provisioning manager with the configuration parameters set above */
    ESP_ERROR_CHECK(network_prov_mgr_init(network_prov_config));

    /* Let's find out if the device is provisioned */
    ESP_ERROR_CHECK(network_prov_mgr_is_wifi_provisioned(&is_provisioned));

    ESP_LOGI("WiFI", "Is provisioned: %s", is_provisioned ? "true" : "false");

    /* If device is not yet provisioned start provisioning service */
    if (!is_provisioned)
    {
        ESP_LOGI("WiFi", "Starting provisioning");
        provisioning_in_progress = true;

        char service_name[12];
        get_device_service_name(service_name, sizeof(service_name));

        /* Do we want a proof-of-possession (ignored if Security 0 is selected):
         *      - this should be a string with length > 0
         *      - NULL if not used
         */
        const char *pop = CONFIG_WWVB_WIFI_POP;

        /* This is the structure for passing security parameters
         * for the protocomm security 1. For Security 1 it is just the PoP string.
         */
        network_prov_security1_params_t *sec_params = pop;

        /* 128-bit UUID of the BLE GATT service the provisioning app looks for (the value from
         * Espressif's provisioning example). */
        uint8_t custom_service_uuid[] = {
            /* LSB <---------------------------------------
             * ---------------------------------------> MSB */
            0xb4,
            0xdf,
            0x5a,
            0x1c,
            0x3f,
            0x6b,
            0xf4,
            0xbf,
            0xea,
            0x4a,
            0x82,
            0x03,
            0x04,
            0x90,
            0x1a,
            0x02,
        };

        ESP_ERROR_CHECK(network_prov_scheme_ble_set_service_uuid(custom_service_uuid));

        /* Start provisioning service */
        ESP_ERROR_CHECK(network_prov_mgr_start_provisioning(NETWORK_PROV_SECURITY_1, (const void *)sec_params, service_name, NULL));
    }
    else
    {
        ESP_LOGI("WiFi", "Already provisioned, starting Wi-Fi STA");

        /* We don't need the manager as device is already provisioned, so let's release it's resources */
        ESP_ERROR_CHECK_WITHOUT_ABORT(network_prov_mgr_deinit());

        /* Start Wi-Fi station */
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
        ESP_ERROR_CHECK(esp_wifi_start());
    }
}

// Handles Wi-Fi, IP and provisioning events from ESP-IDF's default event loop (registered in
// SetupWiFi()). It runs in the event loop task. In order, a normal boot sees:
//   WIFI_EVENT_STA_START      Wi-Fi started: connect (unless provisioning is still running)
//   IP_EVENT_STA_GOT_IP       connected with an IP address: wake app_main() via the event group
//   WIFI_EVENT_STA_DISCONNECTED  lost the connection (or a connection attempt failed): try again
//                             at once, up to CONFIG_WWVB_WIFI_RETRY_LIMIT times in a row, then
//                             keep trying with a growing delay (ScheduleWiFiRetry()).
// A first boot also sees the NETWORK_PROV_EVENT provisioning events before connecting.
static void wifi_event_handler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START)
    {
        /* Only attempt to connect if provisioning is complete */
        if (!provisioning_in_progress)
        {
            wifi_state = WIFI_STATE_CONNECTING;
            ESP_ERROR_CHECK(esp_wifi_connect());
        }
    } 
    else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) 
    {
        wifi_state = WIFI_STATE_DISCONNECTED;
        runtime_metrics.wifi_disconnects++;
        // The reason code is an ESP-IDF wifi_err_reason_t (for example 201: access point not found).
        const wifi_event_sta_disconnected_t *disconnected = (const wifi_event_sta_disconnected_t *)event_data;
        ESP_LOGI("WiFi", "connect to the AP fail (reason %d)", disconnected ? disconnected->reason : -1);
        if (s_retry_num < wifi_retry_limit)
        {
            ESP_ERROR_CHECK(esp_wifi_connect());
            s_retry_num++;
            ESP_LOGI("WiFi", "retry to connect to the AP (%d/%d)", s_retry_num, wifi_retry_limit);
        }
        else
        {
            ScheduleWiFiRetry();
        }
    }
    else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) 
    {
        ip_event_got_ip_t* event = (ip_event_got_ip_t*) event_data;
        ESP_LOGI("WiFi", "got ip:" IPSTR, IP2STR(&event->ip_info.ip));
        if (wifi_state != WIFI_STATE_CONNECTED)
        {
            runtime_metrics.wifi_reconnects++;
        }
        // Connected: start over with quick retries next time, and cancel any slow attempt.
        s_retry_num = 0;
        wifi_backoff_ms = 0;
        if (esp_timer_is_active(TimerWiFiRetry))
            ESP_ERROR_CHECK(esp_timer_stop(TimerWiFiRetry));
        // While provisioning, Bluetooth still shares the radio and Wi-Fi must stay in power save.
        // NETWORK_PROV_END turns it off once Bluetooth has been released.
        if (!provisioning_in_progress)
        {
            KeepWiFiAwake();
        }
        xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
        wifi_state = WIFI_STATE_CONNECTED;
    } 
    else if (event_base == NETWORK_PROV_EVENT)
    {
        switch (event_id) 
        {
            case NETWORK_PROV_START:
                ESP_LOGI("WiFi", "Provisioning started");
                break;
            case NETWORK_PROV_WIFI_CRED_RECV:
            {
                // Log the SSID only. The password must never reach the serial log.
                wifi_sta_config_t *wifi_sta_cfg = (wifi_sta_config_t *)event_data;
                ESP_LOGI("WiFi", "Received Wi-Fi credentials for SSID \"%.32s\"",
                         (const char *) wifi_sta_cfg->ssid);
                break;
            }
            case NETWORK_PROV_WIFI_CRED_FAIL:
            {
                network_prov_wifi_sta_fail_reason_t *reason = (network_prov_wifi_sta_fail_reason_t *)event_data;
                ESP_LOGE("WiFi", "Provisioning failed!\n\tReason : %s" "\n\tPlease reset to factory and retry provisioning",  (*reason == NETWORK_PROV_WIFI_STA_AUTH_ERROR) ?  "Wi-Fi station authentication failed" : "Wi-Fi access-point not found");
                break;
            }
            case NETWORK_PROV_WIFI_CRED_SUCCESS:
                ESP_LOGI("WiFi", "Provisioning successful");
                break;
            case NETWORK_PROV_END:
                /* De-initialize manager once provisioning is finished */
                provisioning_in_progress = false;
                ESP_ERROR_CHECK_WITHOUT_ABORT(network_prov_mgr_deinit());
                KeepWiFiAwake();
                /* Now attempt to connect with the provisioned credentials */
                ESP_LOGI("WiFi", "Provisioning complete, connecting to AP");
                ESP_ERROR_CHECK(esp_wifi_connect());
                break;
            default:
                break;
        }
    }
}

// Arm the next slow reconnect attempt, once the quick retries have run out. Each call doubles the
// delay for the one after, up to WIFI_BACKOFF_MAX_MS. Called from the event handler when an attempt
// fails, and from WiFiRetry_Callback() if an attempt can't even be started.
static void ScheduleWiFiRetry(void)
{
    if (wifi_backoff_ms == 0)
        wifi_backoff_ms = WIFI_BACKOFF_FIRST_MS;
    ESP_LOGW("WiFi", "Wi-Fi still down, trying again in %lu s", (unsigned long)(wifi_backoff_ms / 1000));
    if (esp_timer_is_active(TimerWiFiRetry))
        ESP_ERROR_CHECK(esp_timer_stop(TimerWiFiRetry));
    ESP_ERROR_CHECK(esp_timer_start_once(TimerWiFiRetry, (uint64_t)wifi_backoff_ms * 1000ULL));

    wifi_backoff_ms *= 2;
    if (wifi_backoff_ms > WIFI_BACKOFF_MAX_MS)
        wifi_backoff_ms = WIFI_BACKOFF_MAX_MS;
}

// esp_timer callback: make one slow reconnect attempt. If it fails, the event handler gets
// WIFI_EVENT_STA_DISCONNECTED and schedules the next one. If the attempt can't be started at all,
// schedule the next one here, so the retries never stop.
static void WiFiRetry_Callback(void *param)
{
    (void)param;
    esp_err_t err = esp_wifi_connect();
    if (err != ESP_OK)
    {
        ESP_LOGW("WiFi", "Could not start a reconnect attempt: %s", esp_err_to_name(err));
        ScheduleWiFiRetry();
    }
}

// Turn Wi-Fi power save off so SNTP replies arrive without delay. In the default modem-sleep mode
// the access point holds frames for the station until it next wakes for a beacon, so an SNTP reply
// can be held for tens of ms. Round-trip compensation can't remove a delay that is in only one
// direction, so each sync set the clock up to about 70 ms out. Measured against GPS, power save off
// brought this to within about 15 ms. Wi-Fi can't leave power save while Bluetooth shares the
// radio, so this runs only once provisioning has released Bluetooth.
static void KeepWiFiAwake(void)
{
#if CONFIG_WWVB_WIFI_POWER_SAVE_OFF
    esp_err_t err = esp_wifi_set_ps(WIFI_PS_NONE);
    if (err == ESP_OK)
    {
        ESP_LOGI("WiFi", "Wi-Fi power save off for accurate SNTP timing");
    }
    else
    {
        ESP_LOGW("WiFi", "Could not turn Wi-Fi power save off: %s", esp_err_to_name(err));
    }
#endif
}

// Log the current UTC time and DST state (called at the end of each minute when WWVBDEBUG is on).
// "DST: ON" is the DST status at the end of today's UTC day, the value sent in bit 57.
void LogCurrentTime()
{
    time_t rawtime;
    struct tm *utcTime;

    time(&rawtime);
    utcTime = gmtime(&rawtime);

    // Format the time as a string
    char strftime_buf[64];
    strftime(strftime_buf, sizeof(strftime_buf), "%c", utcTime);

    int year = utcTime->tm_year + 1900;
    int dayOfYear = utcTime->tm_yday + 1;
    int dstStartDay = 0;
    int dstEndDay = 0;
    bool isDst = isDaylightSavingTime(year, dayOfYear);
    calculateDSTDays(year, &dstStartDay, &dstEndDay);

    // Write the system time as a log entry
    ESP_LOGI("Time", "Current system time: %s (UTC day %d, DST: %s, start day: %d, end day: %d)",
             strftime_buf,
             dayOfYear,
             isDst ? "ON" : "OFF",
             dstStartDay,
             dstEndDay);
}

// Build the complete frame transmitted during the UTC minute that starts at minuteStart
// (seconds since the epoch, a multiple of 60). The minute is explicit, so the result doesn't
// depend on when the builder happens to run.
// signal must hold WWVB_FRAME_BYTES: signal[0..59] gets the amplitude symbols (0, 1, or 2 for a
// marker) and signal[60..119] the phase bits, which stay 0 unless CONFIG_WWVB_PHASE_MODULATION is on.
// WWVB sends the time at the start of the minute being transmitted, so this frame is the time at
// minuteStart: the frame sent from 12:34:00 to 12:34:59 says 12:34.
void BuildWWVBFrame(time_t minuteStart, uint8_t *signal)
{
    struct tm utcTime;
    gmtime_r(&minuteStart, &utcTime);

    memset(signal, 0, WWVB_FRAME_BYTES);
    encodeYear(utcTime.tm_year + 1900, signal);
    encodeDayOfYear(utcTime.tm_yday + 1, signal);
    encodeHour(utcTime.tm_hour, signal);
    encodeMinute(utcTime.tm_min, signal);
    setMarkersAndIndicators(signal);
    setDUT1(signal); // Always +0.0 s; consumer clocks don't use DUT1
    setLeapYear(utcTime.tm_year + 1900, signal);
    setLeapSecond(false, signal); // Ignore leap seconds in this scenario
    // Bit 58 = DST at the start of this UTC day, bit 57 = DST at its end, so change days
    // are announced as "DST begins today" (57/58 = 1/0) or "DST ends today" (0/1).
    int frameYear = utcTime.tm_year + 1900;
    int frameDay = utcTime.tm_yday + 1;
    setDST(isDstAtStartOfUtcDay(frameYear, frameDay), isDaylightSavingTime(frameYear, frameDay), signal);

#if CONFIG_WWVB_PHASE_MODULATION
    // The PM DST state bits dst_on[1] and dst_on[0] follow legacy bits 57 and 58. No NIST notice.
    encodePhaseFrame(wwvbMinutesSince2000((int64_t)minuteStart), signal[57], signal[58],
                     WWVB_PM_DST_NEXT_US, false, signal + WWVB_PHASE_OFFSET);
#endif
}

// Create the esp_timer timers. None is started here: SetupSNTP() starts the wait blink, and the
// first SNTP sync starts the second tick and the heartbeat.
void SetupTimers()
{
    // Second tick (one-shot, re-armed by each tick for the next whole second)
    const esp_timer_create_args_t timer_second_config = {
        .callback = &TimerSecond_ISR,
        .name = "Second Tick"};
    ESP_ERROR_CHECK(esp_timer_create(&timer_second_config, &TimerSecond));

    // Carrier restore (one-shot, 200/500/800 ms into each second)
    const esp_timer_create_args_t timer_restore_config = {
        .callback = &TimerSignalReenable_ISR,
        .name = "Carrier Restore"};
    ESP_ERROR_CHECK(esp_timer_create(&timer_restore_config, &TimerCarrierRestore));

    // Status LED blink while waiting for the first SNTP sync (CONFIG_WWVB_STATUS_LED_BLINK_HZ)
    const esp_timer_create_args_t timer_wait_sync_config = {
        .callback = &TimerSyncWait_ISR,
        .name = "Wait Sync Timer"};
    ESP_ERROR_CHECK(esp_timer_create(&timer_wait_sync_config, &TimerSyncWait));

#if CONFIG_WWVB_STATUS_HEARTBEAT_ENABLE
    // Setup periodic heartbeat LED timer
    const esp_timer_create_args_t timer_heartbeat_config = {
        .callback = &TimerHeartbeat_ISR,
        .name = "Heartbeat Timer"};
    ESP_ERROR_CHECK(esp_timer_create(&timer_heartbeat_config, &TimerHeartbeat));
#endif
}

// Toggle the status LED (periodic, while waiting for the first SNTP sync).
void TimerSyncWait_ISR(void *param)
{
    (void)param;
    static bool waiting_led_on;
    waiting_led_on = !waiting_led_on;
    ESP_ERROR_CHECK(gpio_set_level(status_led_gpio, waiting_led_on));
}

#if CONFIG_WWVB_STATUS_HEARTBEAT_ENABLE
// Toggle the status LED (periodic, once transmission has started).
void TimerHeartbeat_ISR(void *param)
{
    (void)param;
    static bool heartbeat_on;
    heartbeat_on = !heartbeat_on;
    ESP_ERROR_CHECK(gpio_set_level(status_led_gpio, heartbeat_on));
}
#endif

// Restores the 50% duty full carrier at the end of each symbol's reduced-carrier period, in this
// second's phase. The phase changes only here, while the carrier is off, so the flip is clean; the
// receiver reads the phase from the full-power part (NIST puts the flip 100 ms into the second,
// which is always inside our 200-800 ms off period).
// IRAM_ATTR places the function in internal RAM rather than flash, so it runs without waiting on
// the flash cache.
void IRAM_ATTR TimerSignalReenable_ISR(void *param)
{
    (void)param;
    ESP_ERROR_CHECK(ledc_set_duty_with_hpoint(ledc_channel.speed_mode, ledc_channel.channel, WWVB_DUTY_FULL, restoreHpoint));
    ESP_ERROR_CHECK(ledc_update_duty(ledc_channel.speed_mode, ledc_channel.channel));
}

// The whole second nearest to tv. A tick that fires a little early or late still maps to the
// second it was meant for.
static time_t NearestSecond(const struct timeval *tv)
{
    return tv->tv_sec + ((tv->tv_usec >= 500000) ? 1 : 0);
}

// Microseconds from now until the start of the given whole second (negative if it has passed).
static int64_t UsecUntilSecond(const struct timeval *now, time_t second)
{
    return ((int64_t)(second - now->tv_sec) * 1000000LL) - (int64_t)now->tv_usec;
}

// Second tick. Fires at each whole second of system time (UTC once SNTP has synchronized).
// It re-arms itself, sends this second's symbol (TransmitSecond()), then updates the timing
// figures for the HEALTH line.
void TimerSecond_ISR(void *param)
{
    (void)param;
    static int64_t last_minute_boundary_us = 0;

    struct timeval now;
    gettimeofday(&now, NULL);
    int64_t now_us = esp_timer_get_time();
    time_t second = NearestSecond(&now);

    // Re-arm for the next whole second before anything else, so the tick can never stop. The delay
    // comes from system time every second, so the tick stays on the UTC second instead of drifting
    // with the board crystal, and follows any correction an SNTP resync makes.
    ESP_ERROR_CHECK(esp_timer_start_once(TimerSecond, (uint64_t)UsecUntilSecond(&now, second + 1)));

    if (second == lastTransmittedSecond)
    {
        // System time stepped back after the timer was armed; this second has already been sent.
        runtime_metrics.duplicate_ticks++;
        return;
    }

    TransmitSecond(second);

    // How far from the whole second (by system time) this tick ran: positive when late.
    int64_t tick_offset_us = ((int64_t)(now.tv_sec - second) * 1000000LL) + (int64_t)now.tv_usec;
    int64_t abs_tick_offset_us = (tick_offset_us < 0) ? -tick_offset_us : tick_offset_us;
    runtime_metrics.last_tick_offset_us = tick_offset_us;
    if (abs_tick_offset_us > runtime_metrics.max_tick_offset_us)
        runtime_metrics.max_tick_offset_us = abs_tick_offset_us;
    lastTickSystemUs = ((int64_t)now.tv_sec * 1000000LL) + (int64_t)now.tv_usec;
    lastTickTimerUs = now_us;

    // Tick-to-tick period on the esp_timer clock. It differs from 1 s by the crystal correction
    // (about 10 us) and by any SNTP step, so maxJit records the largest step as well as jitter.
    if (runtime_metrics.last_second_tick_us != 0)
    {
        int64_t second_period_us = now_us - runtime_metrics.last_second_tick_us;
        int64_t second_jitter_us = second_period_us - 1000000;
        int64_t abs_second_jitter_us = (second_jitter_us < 0) ? -second_jitter_us : second_jitter_us;

        runtime_metrics.last_second_period_us = second_period_us;
        if (abs_second_jitter_us > runtime_metrics.max_second_jitter_us)
            runtime_metrics.max_second_jitter_us = abs_second_jitter_us;
    }
    runtime_metrics.last_second_tick_us = now_us;

    if (slot == 0)
    {
        if (last_minute_boundary_us != 0)
        {
            int64_t minute_period_us = now_us - last_minute_boundary_us;
            int64_t minute_drift_us = minute_period_us - 60000000;
            int64_t abs_minute_drift_us = (minute_drift_us < 0) ? -minute_drift_us : minute_drift_us;

            runtime_metrics.last_minute_period_us = minute_period_us;
            if (abs_minute_drift_us > runtime_metrics.max_minute_drift_us)
                runtime_metrics.max_minute_drift_us = abs_minute_drift_us;
        }
        last_minute_boundary_us = now_us;
    }
}

// Transmit the symbol for one whole second of UTC. The slot comes from the time itself, so the
// frame stays in step with UTC whatever happened to the previous ticks.
void TransmitSecond(time_t second)
{
    // Every symbol starts with reduced carrier, so drop it before any slower work.
    ZeroCarrier();

    uint8_t s = (uint8_t)(second % 60);
    time_t minuteStart = second - s;
    lastTransmittedSecond = second;
    slot = s;

    // Neighbour courtesy: outside the transmit window the output is held low (never floated), but
    // the frames are still kept in step so transmission resumes on the right slot.
    bool allowed = TransmitAllowed(second);
    if (allowed != txAllowed)
    {
        ESP_LOGI("TX", "%s", allowed ? "Transmit window open, carrier on" : "Outside transmit window, carrier held off");
        txAllowed = allowed;
    }

    // The active buffer must hold this minute's frame. Normally the frame built at slot 30 of the
    // previous minute is swapped in at slot 0. If there is none for this minute (the first second
    // after start-up, or system time was stepped), build it now.
    if (activeFrameMinute != minuteStart)
    {
        if (stagingFrameReady && stagingFrameMinute == minuteStart)
        {
            uint8_t *previousActive = activeWWVBBuffer;
            activeWWVBBuffer = stagingWWVBBuffer;
            stagingWWVBBuffer = previousActive;
            activeFrameMinute = minuteStart;
            stagingFrameReady = false;
            runtime_metrics.frames_swapped++;
            runtime_metrics.last_frame_swapped_ms = esp_timer_get_time() / 1000;
        }
        else
        {
            BuildWWVBFrame(minuteStart, activeWWVBBuffer);
            activeFrameMinute = minuteStart;
            runtime_metrics.frames_generated++;
            runtime_metrics.frames_rebuilt++;
            runtime_metrics.last_frame_generated_ms = esp_timer_get_time() / 1000;
        }
    }

    // The restore timer has always fired by now on a normal 1 s tick. Stop it in case a clock
    // step brought this tick early, rather than failing with ESP_ERR_INVALID_STATE. Outside the
    // transmit window it stays stopped, so the carrier is never restored.
    if (esp_timer_is_active(TimerCarrierRestore))
        ESP_ERROR_CHECK(esp_timer_stop(TimerCarrierRestore));

    // The carrier is already low (ZeroCarrier() above). Start the restore timer to bring it back
    // after this symbol's reduced-carrier time, in this second's phase.
    if (allowed)
    {
        uint8_t symbol = activeWWVBBuffer[s];
        uint64_t reduced_us;
        switch (symbol)
        {
        case 2:
            reduced_us = 800000; // Marker: 0.8 s reduced carrier
            break;
        case 1:
            reduced_us = 500000; // 1: 0.5 s reduced carrier
            break;
        default:
            reduced_us = 200000; // 0: 0.2 s reduced carrier
            break;
        }
        restoreHpoint = activeWWVBBuffer[WWVB_PHASE_OFFSET + s] ? WWVB_HPOINT_INVERTED : WWVB_HPOINT_NORMAL;
        ESP_ERROR_CHECK(esp_timer_start_once(TimerCarrierRestore, reduced_us));

#ifdef WWVBDEBUG
        printf("%c", (symbol == 2) ? 'M' : (char)('0' + symbol));
#endif
    }

    // Ask for next minute's frame from slot 30 on (or at once if transmission began after slot 30).
    time_t nextMinute = minuteStart + 60;
    if (s >= WWVB_BUILD_NEXT_FRAME_SLOT && builderTargetMinute != nextMinute)
    {
        builderTargetMinute = nextMinute;
        if (frameBuilderTaskHandle != NULL)
            xTaskNotifyGive(frameBuilderTaskHandle);
    }

    if (s == 59)
    {
#ifdef WWVBDEBUG
        if (allowed)
        {
            printf("\n");
            LogCurrentTime();
        }
#endif
        HealthCheck_ISR();
    }
}

// True if the local minute of the day (0-1439) is inside the window from startHHMM to endHHMM
// (local times as HHMM). The window may wrap past midnight; equal start and end mean all day.
bool TxWindowContains(int minuteOfDay, int startHHMM, int endHHMM)
{
    int start = (startHHMM / 100) * 60 + (startHHMM % 100);
    int end = (endHHMM / 100) * 60 + (endHHMM % 100);

    if (start == end)
        return true;
    if (start < end)
        return (minuteOfDay >= start) && (minuteOfDay < end);
    return (minuteOfDay >= start) || (minuteOfDay < end);
}

// Neighbour courtesy (CONFIG_WWVB_TX_WINDOW_ENABLE): transmit only for a while after boot, or in the
// nightly window while SNTP is still in sync. Always true when the option is off.
bool TransmitAllowed(time_t second)
{
#if CONFIG_WWVB_TX_WINDOW_ENABLE
    int64_t now_us = esp_timer_get_time();
    if (now_us < (int64_t)CONFIG_WWVB_TX_ON_DEMAND_MINUTES * 60000000LL)
        return true;

    int64_t sync_age_ms = (now_us / 1000) - runtime_metrics.last_sync_time_ms;
    if (sync_age_ms > (int64_t)CONFIG_WWVB_TX_MAX_SYNC_AGE_HOURS * 3600000LL)
        return false;

    struct tm local;
    localtime_r(&second, &local);
    return TxWindowContains(local.tm_hour * 60 + local.tm_min,
                            CONFIG_WWVB_TX_WINDOW_START, CONFIG_WWVB_TX_WINDOW_END);
#else
    (void)second;
    return true;
#endif
}

// FreeRTOS task that builds the next minute's frame into the staging buffer. It sleeps until the
// second tick sets builderTargetMinute and notifies it (from slot 30), so the frame is ready well
// before it is swapped in at slot 0. Building calls mktime() several times for the DST and leap
// year flags; doing it here keeps that work out of the time-critical tick.
void FrameBuilderTask(void *param)
{
    (void)param;

    while (1)
    {
        // Sleep until notified; pdTRUE clears the notification count on waking.
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        time_t target = builderTargetMinute;
        stagingFrameReady = false;
        BuildWWVBFrame(target, stagingWWVBBuffer);
        stagingFrameMinute = target;
        runtime_metrics.frames_generated++;
        runtime_metrics.last_frame_generated_ms = esp_timer_get_time() / 1000;
        stagingFrameReady = true;
    }
}

// Log the once-a-minute HEALTH line (called from the tick at slot 59). Fields, in order:
//   Up        seconds since boot
//   Frm       gen: frames built; sw: staged frames swapped in; rebuilt: frames built at the tick
//             because none was staged (1 at start-up is normal); genAge/swAge: ms since the last
//             build/swap (-1 if never)
//   Tick      last: last tick-to-tick period; maxJit: largest difference from 1 s;
//             off/maxOff: how late (negative: early) the last/worst tick ran against system time;
//             dup: ticks skipped because their second had already been sent
//   Min       last: last minute period; maxDrift: largest difference from 60 s
//   WiFi      dis: disconnects; con: connections; st: state (0 disconnected, 1 connecting,
//             2 connected)
//   SNTP      syn: times the NTP client set the clock; step: how far the last one moved it;
//             rtt: round trip of the NTP reply it used; freq: the crystal correction in parts per
//             billion (positive when the board clock runs slow)
// All times are in microseconds unless the field ends in ms or sec.
void HealthCheck_ISR()
{
    int64_t now_ms = esp_timer_get_time() / 1000;
    int64_t gen_age_ms = (runtime_metrics.last_frame_generated_ms > 0) ? (now_ms - runtime_metrics.last_frame_generated_ms) : -1;
    int64_t swap_age_ms = (runtime_metrics.last_frame_swapped_ms > 0) ? (now_ms - runtime_metrics.last_frame_swapped_ms) : -1;

    runtime_metrics.uptime_sec = esp_timer_get_time() / 1000000;
    ESP_LOGI("HEALTH", "Up:%llu sec|Frm:gen=%lu sw=%lu rebuilt=%lu genAge=%lldms swAge=%lldms|Tick:last=%lldus maxJit=%lldus off=%lldus maxOff=%lldus dup=%lu|Min:last=%lldus maxDrift=%lldus|WiFi:dis=%lu con=%lu st=%d|SNTP:syn=%lu step=%lldus rtt=%lldus freq=%+ldppb",
             runtime_metrics.uptime_sec,
             runtime_metrics.frames_generated,
             runtime_metrics.frames_swapped,
             runtime_metrics.frames_rebuilt,
             gen_age_ms,
             swap_age_ms,
             runtime_metrics.last_second_period_us,
             runtime_metrics.max_second_jitter_us,
             runtime_metrics.last_tick_offset_us,
             runtime_metrics.max_tick_offset_us,
             runtime_metrics.duplicate_ticks,
             runtime_metrics.last_minute_period_us,
             runtime_metrics.max_minute_drift_us,
             runtime_metrics.wifi_disconnects,
             runtime_metrics.wifi_reconnects,
             wifi_state,
             runtime_metrics.sntp_syncs,
             runtime_metrics.last_sntp_step_us,
             runtime_metrics.last_sntp_rtt_us,
             (long)ntp_client_frequency_ppb());
}

// Drop the carrier: LEDC duty 0 holds the output pin low (driven, not floating).
void ZeroCarrier()
{
    ESP_ERROR_CHECK(ledc_set_duty(ledc_channel.speed_mode, ledc_channel.channel, WWVB_DUTY_REDUCED));
    ESP_ERROR_CHECK(ledc_update_duty(ledc_channel.speed_mode, ledc_channel.channel));
}

// Set up the LEDC (LED control) peripheral as a 60 kHz square-wave generator on the output pin.
// LEDC is the ESP32's hardware PWM: a timer sets the frequency and a channel sets the duty and the
// pin. Once configured it runs with no CPU involvement; the firmware only changes the duty (and,
// for phase modulation, the hpoint) to key the carrier.
void Setup60KHzOutput()
{
    ledc_timer_config_t ledc_timer = {
        .duty_resolution = WWVB_DUTY_RESOLUTION, // resolution of PWM duty
        .freq_hz = wwvb_carrier_freq_hz,      // frequency of PWM signal
        .speed_mode = LEDC_HIGH_SPEED_MODE,   // timer mode
        .timer_num = LEDC_TIMER_0,            // timer index
        // Pin the 80 MHz APB clock. LEDC_AUTO_CLK tries the 1 MHz REF_TICK first, and at 1-bit
        // resolution its divider (8 + 85/256) is coarse enough to give 60,009.4 Hz.
        .clk_cfg = LEDC_USE_APB_CLK
    };
    
    ESP_ERROR_CHECK(ledc_timer_config(&ledc_timer));

    ledc_channel.channel = LEDC_CHANNEL_0;
    ledc_channel.duty = WWVB_DUTY_REDUCED; // Hold output low until SNTP synchronization
    ledc_channel.gpio_num = wwvb_output_gpio;
    ledc_channel.speed_mode = LEDC_HIGH_SPEED_MODE;
    ledc_channel.timer_sel = LEDC_TIMER_0;

    ESP_ERROR_CHECK(ledc_channel_config(&ledc_channel));
}

// BLE name the device advertises while provisioning: PROV_ plus the last three bytes of the Wi-Fi
// MAC address in hex (for example PROV_A1B2C3), so several boards can be told apart.
static void get_device_service_name(char *service_name, size_t max)
{
    uint8_t eth_mac[6];
    const char *ssid_prefix = "PROV_";
    ESP_ERROR_CHECK(esp_wifi_get_mac(WIFI_IF_STA, eth_mac));
    snprintf(service_name, max, "%s%02X%02X%02X",
             ssid_prefix, eth_mac[3], eth_mac[4], eth_mac[5]);
}

// ---- Daylight saving time (US rule) ----
// WWVB doesn't send local time; it sends UTC plus two DST bits, and the clock applies its own time
// zone. The bits follow the US rule since 2007: DST starts on the second Sunday in March and ends
// on the first Sunday in November, at 2 AM local time. Days are 1-based days of the year (1 January
// is day 1). The unit tests check these functions against known dates from 2023 to 2026.

// The days of the year DST starts and ends in the given year.
// mktime() fills in tm_wday (day of the week) and tm_yday (day of the year) for a date.
void calculateDSTDays(int year, int *startDay, int *endDay)
{
    struct tm date = {0};

    // Calculate the second Sunday in March
    date.tm_year = year - 1900;
    date.tm_mon = 2;   // March (0-based)
    date.tm_mday = 1;  // March 1st
    date.tm_hour = 12; // Noon, so a local DST change (TZ is set for the transmit window) cannot move the day
    mktime(&date);
    // tm_wday is 0 for Sunday. If 1 March is a Sunday, that's the first; otherwise the first
    // Sunday is (7 - tm_wday) days later, on the (8 - tm_wday)th.
    int firstSundayMarch = (date.tm_wday == 0) ? 1 : (8 - date.tm_wday);
    date.tm_mday = firstSundayMarch + 7; // Second Sunday
    mktime(&date);
    *startDay = date.tm_yday + 1; // 1-based day-of-year

    // Calculate the first Sunday in November
    date.tm_mon = 10;  // November (0-based)
    date.tm_mday = 1;  // November 1st
    mktime(&date);
    int firstSundayNovember = (date.tm_wday == 0) ? 1 : (8 - date.tm_wday);
    date.tm_mday = firstSundayNovember;
    mktime(&date);
    *endDay = date.tm_yday + 1; // 1-based day-of-year
}

// DST status at the end of the given UTC day (24:00 UTC), which is the value WWVB sends in bit 57.
// On the start day it is already on, and on the end day already off, because the change happens at
// 2 AM local time, which is before 24:00 UTC everywhere in the US.
bool isDaylightSavingTime(int year, int daysPassed)
{
    int startDay, endDay;
    calculateDSTDays(year, &startDay, &endDay);
    return (daysPassed >= startDay && daysPassed < endDay);
}

// DST status at 00:00 UTC on the given UTC day, which is the status at the end of the
// previous UTC day. On 1 January that is 31 December of the previous year.
bool isDstAtStartOfUtcDay(int year, int dayOfYear)
{
    if (dayOfYear > 1)
    {
        return isDaylightSavingTime(year, dayOfYear - 1);
    }

    int prevYear = year - 1;
    bool prevIsLeap = ((prevYear % 4 == 0) && (prevYear % 100 != 0)) || (prevYear % 400 == 0);
    return isDaylightSavingTime(prevYear, prevIsLeap ? 366 : 365);
}
