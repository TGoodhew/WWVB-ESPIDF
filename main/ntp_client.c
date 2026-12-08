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

static const char *s_server;
static uint32_t s_poll_seconds;
static ntp_sync_cb_t s_on_sync;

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

// Send one request and wait for its reply. Replies to earlier, timed-out requests are skipped.
static bool QueryServer(int sock, const struct sockaddr_in *server, ntp_sample_t *sample)
{
    uint8_t packet[NTP_PACKET_SIZE];
    uint64_t nonce = ((uint64_t)esp_random() << 32) | esp_random();
    if (nonce == 0)
        nonce = 1;
    ntp_build_request(packet, nonce);

    int64_t sent_us = esp_timer_get_time();
    if (sendto(sock, packet, sizeof(packet), 0, (const struct sockaddr *)server, sizeof(*server)) != sizeof(packet))
    {
        ESP_LOGW(TAG, "NTP request not sent (errno %d)", errno);
        return false;
    }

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
            break;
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

static void SetClock(const ntp_sample_t *sample)
{
    int64_t utc_us = ntp_sample_utc_at(sample, esp_timer_get_time());
    struct timeval tv = {.tv_sec = (time_t)(utc_us / 1000000), .tv_usec = (suseconds_t)(utc_us % 1000000)};
    settimeofday(&tv, NULL);
    s_on_sync(&tv, sample->rtt_us);
}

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
                vTaskDelay(pdMS_TO_TICKS(NTP_RESOLVE_RETRY_MS));
                continue;
            }
        }
        if (!resolved)
        {
            if (!ResolveServer(&server))
            {
                vTaskDelay(pdMS_TO_TICKS(NTP_RESOLVE_RETRY_MS));
                continue;
            }
            resolved = true;
            failures = 0;
            ntp_filter_clear(&filter); // samples are only compared against the same server
        }

        int requests = synced ? 1 : NTP_BURST_COUNT;
        for (int i = 0; i < requests; i++)
        {
            if (i > 0)
                vTaskDelay(pdMS_TO_TICKS(NTP_BURST_SPACING_MS));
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
            SetClock(&best);
            last_used_local_us = best.local_us;
            synced = true;
        }

        if (failures >= NTP_MAX_FAILURES)
        {
            ESP_LOGW(TAG, "%d NTP requests unanswered, looking %s up again", failures, s_server);
            resolved = false;
        }
        vTaskDelay(pdMS_TO_TICKS(synced ? s_poll_seconds * 1000UL : NTP_BURST_SPACING_MS));
    }
}

void ntp_client_start(const char *server, uint32_t poll_seconds, ntp_sync_cb_t on_sync)
{
    s_server = server;
    s_poll_seconds = poll_seconds;
    s_on_sync = on_sync;
    xTaskCreatePinnedToCore(NtpClientTask, "NTPClient", NTP_TASK_STACK, NULL, NTP_TASK_PRIORITY, NULL, tskNO_AFFINITY);
}
