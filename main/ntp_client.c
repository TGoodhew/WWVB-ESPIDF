// The firmware's own SNTP client: a FreeRTOS task that asks an NTP server for the time over UDP
// (lwIP sockets) and keeps the ESP32's system time on UTC. Why it exists instead of lwIP's built-in
// client is explained in ntp_client.h. The packet handling and the maths are in ntp_math.c, which
// has no ESP-IDF calls so it can be unit tested; this file does the networking, timing and logging.
//
// The task loop (NtpClientTask()):
//   1. Open a UDP socket and look up the server's address (again after repeated failures).
//   2. Send requests: a burst of 8, 2 s apart, until the first sync; then one per poll interval.
//      Each good reply becomes a sample in the filter (the last 8 samples).
//   3. Take the filter's best sample. If it is newer than the last one used, update the clock
//      model with it, set system time from the model and tell main.c (the on_sync callback).
//   4. Wait for the next poll. While waiting, set system time from the model once a second, so
//      the crystal's frequency error is corrected continuously rather than in a jump at each poll.

#include "ntp_client.h"

#include <errno.h>
#include <string.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_log.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <lwip/netdb.h>
#include <lwip/sockets.h>

#include "ntp_math.h"

static const char *TAG = "SNTP";

#define NTP_PORT "123"
// Until the first sync: 8 requests 2 s apart, as ntpd's iburst, which public servers allow.
#define NTP_BURST_COUNT 8
#define NTP_BURST_SPACING_MS 2000
#define NTP_REPLY_TIMEOUT_MS 1000
// Look the server name up again after this many requests in a row get no usable reply.
#define NTP_MAX_FAILURES 8
#define NTP_RESOLVE_RETRY_MS 5000
#define NTP_TASK_STACK 4096
// Above the frame builder, so the task wakes as soon as a reply arrives and the receive time is
// taken without delay. Below lwIP's tcpip task.
#define NTP_TASK_PRIORITY 10
// How often system time is put back on the clock model between NTP requests. At a 10 ppm crystal
// error that is a 10 us correction each time.
#define NTP_DISCIPLINE_INTERVAL_MS 1000

static const char *s_server;        // host name from CONFIG_WWVB_NTP_SERVER
static uint32_t s_poll_seconds;     // CONFIG_WWVB_NTP_POLL_SECONDS
static ntp_sync_cb_t s_on_sync;     // SNTP_callback() in main.c
static ntp_clock_t s_clock;         // UTC against esp_timer; used only by the client task
static volatile int32_t s_freq_ppb; // copy of s_clock.freq_ppb for ntp_client_frequency_ppb()

// Look up the server's IPv4 address with DNS. pool.ntp.org hands out different servers in turn,
// so a fresh lookup after repeated failures usually moves the client to another server.
static bool ResolveServer(struct sockaddr_in *addr)
{
    struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_DGRAM};
    struct addrinfo *result = NULL;

    int err = getaddrinfo(s_server, NTP_PORT, &hints, &result);
    if (err != 0 || result == NULL)
    {
        ESP_LOGW(TAG, "Could not look up %s (error %d)", s_server, err);
        return false;
    }
    memcpy(addr, result->ai_addr, sizeof(*addr));
    freeaddrinfo(result);

    char ip[16];
    inet_ntop(AF_INET, &addr->sin_addr, ip, sizeof(ip));
    ESP_LOGI(TAG, "NTP server %s is %s", s_server, ip);
    return true;
}

// Send one request and wait up to NTP_REPLY_TIMEOUT_MS for its reply. Replies to earlier,
// timed-out requests are skipped. On success, fills in sample and returns true.
static bool QueryServer(int sock, const struct sockaddr_in *server, ntp_sample_t *sample)
{
    uint8_t packet[NTP_PACKET_SIZE];
    // A random number identifies this request; the server echoes it back (see ntp_build_request()).
    uint64_t nonce = ((uint64_t)esp_random() << 32) | esp_random();
    if (nonce == 0)
        nonce = 1;
    ntp_build_request(packet, nonce);

    // T1 and T4 are read from esp_timer right next to the send and the receive.
    int64_t sent_us = esp_timer_get_time();
    if (sendto(sock, packet, sizeof(packet), 0, (const struct sockaddr *)server, sizeof(*server)) != sizeof(packet))
    {
        ESP_LOGW(TAG, "NTP request not sent (errno %d)", errno);
        return false;
    }

    // Keep reading until this request's reply arrives or the deadline passes. Each read waits only
    // for the time left (SO_RCVTIMEO), so a stray packet doesn't extend the timeout.
    int64_t deadline_us = sent_us + (int64_t)NTP_REPLY_TIMEOUT_MS * 1000;
    while (1)
    {
        int64_t remaining_us = deadline_us - esp_timer_get_time();
        if (remaining_us <= 0)
            break;
        struct timeval timeout = {.tv_sec = remaining_us / 1000000, .tv_usec = remaining_us % 1000000};
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

        uint8_t reply[128]; // room for extension fields, which are ignored
        struct sockaddr_in from;
        socklen_t from_len = sizeof(from);
        int length = recvfrom(sock, reply, sizeof(reply), 0, (struct sockaddr *)&from, &from_len);
        int64_t received_us = esp_timer_get_time();
        if (length < 0)
            break; // timed out
        // Ignore packets from anywhere but the server, and late replies to an earlier request.
        if (from.sin_addr.s_addr != server->sin_addr.s_addr || from.sin_port != server->sin_port)
            continue;

        ntp_reply_t parsed;
        ntp_reply_status_t status = ntp_parse_reply(reply, (size_t)length, nonce, &parsed);
        if (status == NTP_REPLY_WRONG_ORIGIN)
            continue;
        if (status != NTP_REPLY_OK)
        {
            ESP_LOGW(TAG, "NTP reply rejected: %s", ntp_reply_status_name(status));
            return false;
        }
        *sample = ntp_make_sample(sent_us, received_us, &parsed);
        return true;
    }

    ESP_LOGW(TAG, "No NTP reply within %d ms", NTP_REPLY_TIMEOUT_MS);
    return false;
}

// Log a reply. Once in sync, also log how far system time is from what the reply says, a direct
// view of the clock's error at that moment (including the reply's own network error).
static void LogSample(const ntp_sample_t *sample, bool synced)
{
    if (!synced)
    {
        ESP_LOGI(TAG, "NTP reply: rtt %lld us", sample->rtt_us);
        return;
    }
    struct timeval now;
    gettimeofday(&now, NULL);
    int64_t local_us = esp_timer_get_time();
    int64_t system_us = (int64_t)now.tv_sec * 1000000LL + now.tv_usec;
    ESP_LOGI(TAG, "NTP reply: rtt %lld us, clock %+lld us from it", sample->rtt_us,
             system_us - ntp_sample_utc_at(sample, local_us));
}

// Set system time from the clock model. On ESP-IDF, settimeofday() only records the difference
// between system time and the internal clock, so calling it every second is cheap. (adjtime(),
// which slews the clock, can't be used for this: it only slews at a fixed rate of 1/64.)
static struct timeval SetSystemTime(void)
{
    int64_t utc_us = ntp_clock_utc_at(&s_clock, esp_timer_get_time());
    struct timeval tv = {.tv_sec = (time_t)(utc_us / 1000000), .tv_usec = (suseconds_t)(utc_us % 1000000)};
    settimeofday(&tv, NULL);
    return tv;
}

// Move the clock model onto the chosen sample (which also updates the frequency estimate), set
// system time from it, and tell main.c. The logged "Clock was N us from the reply" is how far the
// model had drifted from the sample: positive when system time was ahead.
static void UseSample(const ntp_sample_t *sample)
{
    bool first = !s_clock.set;
    int64_t residual_us = ntp_clock_update(&s_clock, sample);
    s_freq_ppb = s_clock.freq_ppb;
    struct timeval tv = SetSystemTime();
    if (!first)
    {
        ESP_LOGI(TAG, "Clock was %+lld us from the reply; crystal correction now %+ld ppb",
                 -residual_us, (long)s_clock.freq_ppb);
    }
    s_on_sync(&tv, sample->rtt_us);
}

// Wait, keeping system time on the clock model (once there is one) so it doesn't drift with the
// board crystal. xTaskDelayUntil() wakes at fixed intervals from last_wake, so the time spent
// setting the clock doesn't add up over a long wait.
static void WaitDisciplined(uint32_t wait_ms)
{
    TickType_t last_wake = xTaskGetTickCount();
    uint32_t waited_ms = 0;
    while (waited_ms < wait_ms)
    {
        uint32_t step_ms = wait_ms - waited_ms;
        if (step_ms > NTP_DISCIPLINE_INTERVAL_MS)
            step_ms = NTP_DISCIPLINE_INTERVAL_MS;
        xTaskDelayUntil(&last_wake, pdMS_TO_TICKS(step_ms));
        waited_ms += step_ms;
        if (s_clock.set)
            SetSystemTime();
    }
}

// The client task; see the loop outline at the top of this file. It never returns.
static void NtpClientTask(void *param)
{
    (void)param;
    ntp_filter_t filter;
    ntp_filter_clear(&filter);
    struct sockaddr_in server;
    bool resolved = false;
    int sock = -1;
    int failures = 0;
    bool synced = false;
    int64_t last_used_local_us = 0;

    while (1)
    {
        if (sock < 0)
        {
            sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            if (sock < 0)
            {
                ESP_LOGE(TAG, "Could not open a UDP socket (errno %d)", errno);
                WaitDisciplined(NTP_RESOLVE_RETRY_MS);
                continue;
            }
        }
        if (!resolved)
        {
            if (!ResolveServer(&server))
            {
                WaitDisciplined(NTP_RESOLVE_RETRY_MS);
                continue;
            }
            resolved = true;
            failures = 0;
            ntp_filter_clear(&filter); // samples are only compared against the same server
        }

        // Until the first sync, a burst; after it, a single request.
        int requests = synced ? 1 : NTP_BURST_COUNT;
        for (int i = 0; i < requests; i++)
        {
            if (i > 0)
                WaitDisciplined(NTP_BURST_SPACING_MS);
            ntp_sample_t sample;
            if (QueryServer(sock, &server, &sample))
            {
                failures = 0;
                ntp_filter_add(&filter, &sample);
                LogSample(&sample, synced);
            }
            else
            {
                failures++;
            }
        }

        // Set the clock only from a sample newer than the last one used. An older one would only
        // repeat a correction already made.
        ntp_sample_t best;
        if (ntp_filter_best(&filter, esp_timer_get_time(), &best) &&
            (!synced || best.local_us > last_used_local_us))
        {
            UseSample(&best);
            last_used_local_us = best.local_us;
            synced = true;
        }

        if (failures >= NTP_MAX_FAILURES)
        {
            ESP_LOGW(TAG, "%d NTP requests unanswered, looking %s up again", failures, s_server);
            resolved = false;
        }
        // Not yet synced (every request in the burst failed): try another burst shortly.
        WaitDisciplined(synced ? s_poll_seconds * 1000UL : NTP_BURST_SPACING_MS);
    }
}

// Called once from main.c after Wi-Fi is connected.
void ntp_client_start(const char *server, uint32_t poll_seconds, ntp_sync_cb_t on_sync)
{
    s_server = server;
    s_poll_seconds = poll_seconds;
    s_on_sync = on_sync;
    ntp_clock_init(&s_clock);
    xTaskCreatePinnedToCore(NtpClientTask, "NTPClient", NTP_TASK_STACK, NULL, NTP_TASK_PRIORITY, NULL, tskNO_AFFINITY);
}

int32_t ntp_client_frequency_ppb(void)
{
    return s_freq_ppb;
}
