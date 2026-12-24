/*
 * SPDX-FileCopyrightText: 2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Minimal RTSP 1.0 server (RFC 2326) for H.264 streaming over RTP.
 *
 * Supports up to RTSP_MAX_CLIENTS concurrent clients with UDP unicast RTP
 * transport; every active client receives the same encoded H.264 stream.
 * Methods: OPTIONS, DESCRIBE, SETUP, PLAY, TEARDOWN.
 *
 * Self-capture mode: when no UVC stream is active, the RTSP server
 * drives the camera and H.264 encoder directly. When UVC starts,
 * RTSP yields the hardware and relies on feed_h264() from UVC.
 */

#include "rtsp_server.h"
#include "rtp_sender.h"
#include "uvc_streaming.h"
#include "uvc_frame_config.h"
#include "esp_log.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "lwip/sockets.h"
#include "esp_netif.h"
#include "linux/videodev2.h"

#include <errno.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>

static const char *TAG = "rtsp";

#include "sdkconfig.h"

#define RTSP_PORT               CONFIG_ETH_RTSP_PORT
#define RTSP_BUF_SIZE           2048
#define RTSP_STACK_SIZE         8192
#define RTSP_CLIENT_STACK_SIZE  8192
#define RTSP_TASK_PRIO          10
#define RTSP_MAX_CLIENTS        4

/* Max H.264 frame size for RTSP copy buffer (256KB covers 1280x960 IDR frames) */
#define RTSP_FRAME_BUF_SIZE (256 * 1024)

/* RTSP session state */
typedef enum {
    RTSP_STATE_INIT,
    RTSP_STATE_READY,
    RTSP_STATE_PLAYING,
} rtsp_state_t;

/* Per-client RTSP + RTP session */
typedef struct {
    rtp_session_t rtp;
    rtsp_state_t  state;
    uint32_t      session_id;
    int           client_fd;
    struct sockaddr_in peer;
    bool          in_use;
} rtsp_client_t;

static struct {
    rtsp_client_t clients[RTSP_MAX_CLIENTS];
    SemaphoreHandle_t clients_mutex;

    /* H.264 frame double-buffer for decoupling UVC and RTP paths */
    uint8_t      *frame_buf;
    size_t        frame_len;
    SemaphoreHandle_t frame_ready;
    SemaphoreHandle_t frame_mutex;
} s_rtsp;

/* Number of clients currently in PLAYING state (volatile for lock-free reads) */
static volatile int s_playing_clients;

/* Self-capture: borrow UVC's camera + H.264 encoder when UVC is idle */
static uvc_stream_ctx_t *s_uvc_ctx;
static volatile bool      s_uvc_streaming;       /* true when UVC owns camera */
static volatile bool      s_self_capture_active;  /* true while self-capture loop runs */

/* ---- Client table helpers ----------------------------------------------- */

static void update_playing_count_locked(void)
{
    int n = 0;
    for (int i = 0; i < RTSP_MAX_CLIENTS; i++) {
        if (s_rtsp.clients[i].in_use &&
            s_rtsp.clients[i].state == RTSP_STATE_PLAYING) {
            n++;
        }
    }
    s_playing_clients = n;
}

static void client_set_state_locked(rtsp_client_t *c, rtsp_state_t state)
{
    c->state = state;
    update_playing_count_locked();
}

static bool rtsp_any_playing(void)
{
    return s_playing_clients > 0;
}

/* Send one H.264 frame to every client currently in PLAYING state */
static void rtsp_broadcast_h264(const uint8_t *frame, size_t len)
{
    if (!s_rtsp.clients_mutex) {
        return;
    }
    xSemaphoreTake(s_rtsp.clients_mutex, portMAX_DELAY);
    for (int i = 0; i < RTSP_MAX_CLIENTS; i++) {
        rtsp_client_t *c = &s_rtsp.clients[i];
        if (c->in_use && c->state == RTSP_STATE_PLAYING && c->rtp.active) {
            rtp_send_h264_frame(&c->rtp, frame, len);
        }
    }
    xSemaphoreGive(s_rtsp.clients_mutex);
}

/* ---- H.264 frame feeding (from UVC pipeline) ---------------------------- */

void rtsp_server_feed_h264(const uint8_t *data, size_t len)
{
    if (!rtsp_any_playing() || !s_rtsp.frame_buf) {
        return;
    }

    /* Copy frame under mutex -- drop if mutex busy (non-blocking) */
    if (xSemaphoreTake(s_rtsp.frame_mutex, 0) == pdTRUE) {
        size_t copy_len = (len > RTSP_FRAME_BUF_SIZE) ? RTSP_FRAME_BUF_SIZE : len;
        memcpy(s_rtsp.frame_buf, data, copy_len);
        s_rtsp.frame_len = copy_len;
        xSemaphoreGive(s_rtsp.frame_mutex);

        /* Signal RTP sender that a new frame is available */
        xSemaphoreGive(s_rtsp.frame_ready);
    }
    /* else: RTP sender is busy with previous frame, drop this one */
}

/* ---- UVC coordination --------------------------------------------------- */

void rtsp_server_notify_uvc_start(void)
{
    s_uvc_streaming = true;
    /* Wait for self-capture to finish (max ~500ms, typically < 50ms) */
    for (int i = 0; i < 50 && s_self_capture_active; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (s_self_capture_active) {
        ESP_LOGW(TAG, "Self-capture did not stop in time");
    }
}

void rtsp_server_notify_uvc_stop(void)
{
    s_uvc_streaming = false;
    /* Wake RTP sender so it can start self-capture if any client is PLAYING */
    if (rtsp_any_playing()) {
        xSemaphoreGive(s_rtsp.frame_ready);
    }
}

/* ---- RTSP protocol helpers ---------------------------------------------- */

static int rtsp_get_cseq(const char *request)
{
    const char *p = strstr(request, "CSeq:");
    if (!p) p = strstr(request, "cseq:");
    if (!p) return 0;
    return atoi(p + 5);
}

static bool get_local_addr(int fd, struct sockaddr_in *local)
{
    socklen_t len = sizeof(*local);
    memset(local, 0, sizeof(*local));
    return getsockname(fd, (struct sockaddr *)local, &len) == 0 &&
           local->sin_family == AF_INET;
}

/*
 * Get the local IP address of the interface used by this RTSP connection
 * (works for both Ethernet and WiFi). Returns "0.0.0.0" if not available.
 */
static void get_local_ip(int fd, char *buf, size_t buflen)
{
    struct sockaddr_in local;
    if (get_local_addr(fd, &local)) {
        esp_ip4_addr_t ip = { .addr = local.sin_addr.s_addr };
        esp_ip4addr_ntoa(&ip, buf, buflen);
        return;
    }
    snprintf(buf, buflen, "0.0.0.0");
}

static int send_response(int fd, const char *resp)
{
    return send(fd, resp, strlen(resp), 0);
}

static void handle_options(int fd, int cseq)
{
    char resp[256];
    snprintf(resp, sizeof(resp),
             "RTSP/1.0 200 OK\r\n"
             "CSeq: %d\r\n"
             "Public: OPTIONS, DESCRIBE, SETUP, PLAY, TEARDOWN, GET_PARAMETER, SET_PARAMETER\r\n"
             "\r\n",
             cseq);
    send_response(fd, resp);
}

/* VLC and live555 use GET_PARAMETER / SET_PARAMETER as session keepalive */
static void handle_keepalive(rtsp_client_t *c, int fd, int cseq)
{
    char resp[256];
    snprintf(resp, sizeof(resp),
             "RTSP/1.0 200 OK\r\n"
             "CSeq: %d\r\n"
             "Session: %08lx\r\n"
             "\r\n",
             cseq, (unsigned long)c->session_id);
    send_response(fd, resp);
}

static void handle_describe(int fd, int cseq)
{
    char local_ip[32];
    get_local_ip(fd, local_ip, sizeof(local_ip));

    char sdp[512];
    int sdp_len = snprintf(sdp, sizeof(sdp),
        "v=0\r\n"
        "o=- 0 0 IN IP4 %s\r\n"
        "s=ESP32-P4 Camera\r\n"
        "t=0 0\r\n"
        "m=video 0 RTP/AVP 96\r\n"
        "c=IN IP4 %s\r\n"
        "a=rtpmap:96 H264/90000\r\n"
        "a=fmtp:96 packetization-mode=1\r\n"
        "a=control:track1\r\n",
        local_ip, local_ip);

    char resp[1024];
    snprintf(resp, sizeof(resp),
             "RTSP/1.0 200 OK\r\n"
             "CSeq: %d\r\n"
             "Content-Type: application/sdp\r\n"
             "Content-Length: %d\r\n"
             "\r\n"
             "%s",
             cseq, sdp_len, sdp);
    send_response(fd, resp);
}

/*
 * Parse "Transport:" header to extract client_port.
 * Example: Transport: RTP/AVP;unicast;client_port=5000-5001
 */
static uint16_t parse_client_port(const char *request)
{
    const char *p = strstr(request, "client_port=");
    if (!p) return 0;
    return (uint16_t)atoi(p + 12);
}

static void handle_setup(rtsp_client_t *c, int fd, int cseq, const char *request,
                          struct sockaddr_in *client_addr)
{
    uint16_t client_port = parse_client_port(request);
    if (client_port == 0) {
        char resp[256];
        snprintf(resp, sizeof(resp),
                 "RTSP/1.0 461 Unsupported Transport\r\n"
                 "CSeq: %d\r\n\r\n", cseq);
        send_response(fd, resp);
        return;
    }

    /* Create this client's RTP socket bound to the RTSP connection's local IP
     * so media leaves through the same interface (Ethernet or WiFi). */
    if (c->rtp.sock_fd < 0) {
        struct sockaddr_in local;
        uint32_t local_ip = get_local_addr(fd, &local) ? local.sin_addr.s_addr : 0;
        if (rtp_session_init(&c->rtp, local_ip) != ESP_OK) {
            char resp[256];
            snprintf(resp, sizeof(resp),
                     "RTSP/1.0 500 Internal Server Error\r\n"
                     "CSeq: %d\r\n\r\n", cseq);
            send_response(fd, resp);
            return;
        }
    }

    xSemaphoreTake(s_rtsp.clients_mutex, portMAX_DELAY);
    rtp_session_set_dest(&c->rtp, client_addr->sin_addr.s_addr, client_port);
    c->session_id = esp_random();
    uint32_t sid = c->session_id;
    client_set_state_locked(c, RTSP_STATE_READY);
    xSemaphoreGive(s_rtsp.clients_mutex);

    /* Get the local RTP port (ephemeral, assigned by OS) */
    struct sockaddr_in local;
    socklen_t local_len = sizeof(local);
    getsockname(c->rtp.sock_fd, (struct sockaddr *)&local, &local_len);
    uint16_t server_port = ntohs(local.sin_port);

    char resp[512];
    snprintf(resp, sizeof(resp),
             "RTSP/1.0 200 OK\r\n"
             "CSeq: %d\r\n"
             "Transport: RTP/AVP;unicast;client_port=%d-%d;server_port=%d-%d\r\n"
             "Session: %08lx\r\n"
             "\r\n",
             cseq, client_port, client_port + 1,
             server_port, server_port + 1,
             (unsigned long)sid);
    send_response(fd, resp);

    ESP_LOGI(TAG, "SETUP: client_port=%d, session=%08lx",
             client_port, (unsigned long)sid);
}

static void handle_play(rtsp_client_t *c, int fd, int cseq)
{
    xSemaphoreTake(s_rtsp.clients_mutex, portMAX_DELAY);
    rtsp_state_t st = c->state;
    if (st != RTSP_STATE_READY && st != RTSP_STATE_PLAYING) {
        xSemaphoreGive(s_rtsp.clients_mutex);
        char resp[256];
        snprintf(resp, sizeof(resp),
                 "RTSP/1.0 455 Method Not Valid in This State\r\n"
                 "CSeq: %d\r\n\r\n", cseq);
        send_response(fd, resp);
        return;
    }

    rtp_session_start(&c->rtp);
    client_set_state_locked(c, RTSP_STATE_PLAYING);
    uint32_t sid = c->session_id;
    int playing = s_playing_clients;
    xSemaphoreGive(s_rtsp.clients_mutex);

    char resp[256];
    snprintf(resp, sizeof(resp),
             "RTSP/1.0 200 OK\r\n"
             "CSeq: %d\r\n"
             "Session: %08lx\r\n"
             "\r\n",
             cseq, (unsigned long)sid);
    send_response(fd, resp);

    /* Wake RTP sender to check for self-capture */
    xSemaphoreGive(s_rtsp.frame_ready);

    ESP_LOGI(TAG, "PLAY: RTP streaming started (session=%08lx, active clients=%d)",
             (unsigned long)sid, playing);
}

static void handle_teardown(rtsp_client_t *c, int fd, int cseq)
{
    xSemaphoreTake(s_rtsp.clients_mutex, portMAX_DELAY);
    rtp_session_stop(&c->rtp);
    client_set_state_locked(c, RTSP_STATE_INIT);
    int playing = s_playing_clients;
    xSemaphoreGive(s_rtsp.clients_mutex);

    char resp[256];
    snprintf(resp, sizeof(resp),
             "RTSP/1.0 200 OK\r\n"
             "CSeq: %d\r\n\r\n",
             cseq);
    send_response(fd, resp);

    ESP_LOGI(TAG, "TEARDOWN: session ended (active clients=%d)", playing);
}

/* ---- Self-capture: independent camera -> H.264 -> RTP loop -------------- */

/*
 * Runs when at least one RTSP client is PLAYING and no UVC stream is active.
 * Borrows the shared camera and H.264 encoder from the UVC context.
 * Exits when no clients remain or UVC claims the hardware.
 */
static void self_capture_loop(void)
{
    camera_ctx_t  *cam = &s_uvc_ctx->camera;
    encoder_ctx_t *enc = &s_uvc_ctx->h264_enc;

    /* Start camera in YUV420 mode (H.264 encoder input format) */
    if (camera_start(cam, CAMERA_CAPTURE_WIDTH, CAMERA_CAPTURE_HEIGHT,
                     V4L2_PIX_FMT_YUV420) != ESP_OK) {
        ESP_LOGE(TAG, "Self-capture: camera start failed");
        vTaskDelay(pdMS_TO_TICKS(1000));
        return;
    }

    /* Set RTSP-appropriate H.264 params BEFORE encoder_start (which sets
     * them before STREAMON). UVC uses defaults (all-IDR), RTSP uses its own
     * Kconfig values tuned for Ethernet/WiFi streaming quality/latency. */
    enc->h264_i_period = CONFIG_RTSP_H264_I_PERIOD;
    enc->h264_bitrate  = CONFIG_RTSP_H264_BITRATE;
    enc->h264_min_qp   = CONFIG_RTSP_H264_MIN_QP;
    enc->h264_max_qp   = CONFIG_RTSP_H264_MAX_QP;

    if (encoder_start(enc, CAMERA_CAPTURE_WIDTH, CAMERA_CAPTURE_HEIGHT,
                      V4L2_PIX_FMT_YUV420) != ESP_OK) {
        ESP_LOGE(TAG, "Self-capture: H.264 encoder start failed");
        camera_stop(cam);
        vTaskDelay(pdMS_TO_TICKS(1000));
        return;
    }

    s_self_capture_active = true;
    ESP_LOGI(TAG, "Self-capture: 1280x960 H.264 streaming to %d client(s)",
             s_playing_clients);

    while (rtsp_any_playing() && !s_uvc_streaming) {
        uint32_t buf_idx, bytesused;
        if (camera_dequeue(cam, &buf_idx, &bytesused) != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        uint8_t *enc_buf;
        uint32_t enc_len;
        esp_err_t ret = encoder_encode(enc, cam->cap_buffer[buf_idx],
                                       bytesused, &enc_buf, &enc_len);
        camera_enqueue(cam, buf_idx);

        if (ret == ESP_OK && enc_len > 0) {
            rtsp_broadcast_h264(enc_buf, enc_len);

            /* Re-queue encoder capture buffer for next encode */
            struct v4l2_buffer qbuf = {
                .index  = 0,
                .type   = V4L2_BUF_TYPE_VIDEO_CAPTURE,
                .memory = V4L2_MEMORY_MMAP,
            };
            ioctl(enc->m2m_fd, VIDIOC_QBUF, &qbuf);
        }
    }

    encoder_stop(enc);
    camera_stop(cam);

    /* Reset H.264 params so UVC's next encoder_start uses defaults (all-IDR) */
    enc->h264_i_period = 0;
    enc->h264_bitrate  = 0;
    enc->h264_min_qp   = 0;
    enc->h264_max_qp   = 0;

    s_self_capture_active = false;
    ESP_LOGI(TAG, "Self-capture stopped");
}

/* ---- RTP sender task ---------------------------------------------------- */

static void rtp_sender_task(void *arg)
{
    ESP_LOGI(TAG, "RTP sender task started");

    /* Temporary buffer for feed mode (avoid holding mutex during sendto) */
    uint8_t *send_buf = heap_caps_malloc(RTSP_FRAME_BUF_SIZE, MALLOC_CAP_SPIRAM);
    if (!send_buf) {
        ESP_LOGE(TAG, "Failed to allocate RTP send buffer");
        vTaskDelete(NULL);
        return;
    }

    while (1) {
        /* Wait until at least one client is PLAYING */
        if (!rtsp_any_playing()) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        /*
         * Self-capture mode: UVC is idle, drive camera + encoder directly.
         * Returns when no client is playing or UVC claims the hardware.
         */
        if (!s_uvc_streaming && s_uvc_ctx) {
            self_capture_loop();
            continue;
        }

        /*
         * Feed mode: UVC is streaming H.264, frames arrive via feed_h264().
         * Wait for the next frame or timeout to re-check state.
         */
        if (xSemaphoreTake(s_rtsp.frame_ready, pdMS_TO_TICKS(1000)) != pdTRUE) {
            continue;
        }

        if (!rtsp_any_playing()) {
            continue;
        }

        /* Copy frame out under mutex */
        size_t len = 0;
        if (xSemaphoreTake(s_rtsp.frame_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
            len = s_rtsp.frame_len;
            if (len > 0) {
                memcpy(send_buf, s_rtsp.frame_buf, len);
            }
            s_rtsp.frame_len = 0;
            xSemaphoreGive(s_rtsp.frame_mutex);
        }

        if (len > 0) {
            rtsp_broadcast_h264(send_buf, len);
        }
    }
}

/* ---- RTSP control task (one task per client) ---------------------------- */

static void rtsp_client_task(void *arg)
{
    rtsp_client_t *c = (rtsp_client_t *)arg;
    int client_fd = c->client_fd;
    struct sockaddr_in client_addr = c->peer;
    char buf[RTSP_BUF_SIZE];

    ESP_LOGI(TAG, "Client connected from %d.%d.%d.%d:%d",
             ((uint8_t *)&client_addr.sin_addr.s_addr)[0],
             ((uint8_t *)&client_addr.sin_addr.s_addr)[1],
             ((uint8_t *)&client_addr.sin_addr.s_addr)[2],
             ((uint8_t *)&client_addr.sin_addr.s_addr)[3],
             ntohs(client_addr.sin_port));

    /* Set TCP receive timeout */
    struct timeval tv = { .tv_sec = 60, .tv_usec = 0 };
    setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    while (1) {
        int n = recv(client_fd, buf, sizeof(buf) - 1, 0);
        if (n <= 0) {
            if (n == 0) {
                ESP_LOGI(TAG, "Client disconnected");
            } else {
                ESP_LOGW(TAG, "recv error: %d", errno);
            }
            break;
        }
        buf[n] = '\0';

        int cseq = rtsp_get_cseq(buf);

        if (strncmp(buf, "OPTIONS", 7) == 0) {
            handle_options(client_fd, cseq);
        } else if (strncmp(buf, "DESCRIBE", 8) == 0) {
            handle_describe(client_fd, cseq);
        } else if (strncmp(buf, "SETUP", 5) == 0) {
            handle_setup(c, client_fd, cseq, buf, &client_addr);
        } else if (strncmp(buf, "PLAY", 4) == 0) {
            handle_play(c, client_fd, cseq);
        } else if (strncmp(buf, "GET_PARAMETER", 13) == 0 ||
                   strncmp(buf, "SET_PARAMETER", 13) == 0) {
            handle_keepalive(c, client_fd, cseq);
        } else if (strncmp(buf, "TEARDOWN", 8) == 0) {
            handle_teardown(c, client_fd, cseq);
            break;
        } else {
            char resp[256];
            snprintf(resp, sizeof(resp),
                     "RTSP/1.0 405 Method Not Allowed\r\n"
                     "CSeq: %d\r\n\r\n", cseq);
            send_response(client_fd, resp);
        }
    }

    /* Clean up on disconnect */
    xSemaphoreTake(s_rtsp.clients_mutex, portMAX_DELAY);
    client_set_state_locked(c, RTSP_STATE_INIT);
    if (c->rtp.sock_fd >= 0) {
        rtp_session_close(&c->rtp);
        c->rtp.sock_fd = -1;
    }
    c->client_fd = -1;
    c->in_use = false;
    update_playing_count_locked();
    xSemaphoreGive(s_rtsp.clients_mutex);

    close(client_fd);
    vTaskDelete(NULL);
}

static void rtsp_server_task(void *arg)
{
    int listen_fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listen_fd < 0) {
        ESP_LOGE(TAG, "Socket create failed: errno %d", errno);
        vTaskDelete(NULL);
        return;
    }

    int opt = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in server_addr = {
        .sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_ANY),
        .sin_port = htons(RTSP_PORT),
    };

    if (bind(listen_fd, (struct sockaddr *)&server_addr, sizeof(server_addr)) < 0) {
        ESP_LOGE(TAG, "Bind failed: errno %d", errno);
        close(listen_fd);
        vTaskDelete(NULL);
        return;
    }

    if (listen(listen_fd, RTSP_MAX_CLIENTS) < 0) {
        ESP_LOGE(TAG, "Listen failed: errno %d", errno);
        close(listen_fd);
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "RTSP server listening on port %d (max %d clients)",
             RTSP_PORT, RTSP_MAX_CLIENTS);

    while (1) {
        struct sockaddr_in client_addr;
        socklen_t addr_len = sizeof(client_addr);
        int client_fd = accept(listen_fd, (struct sockaddr *)&client_addr, &addr_len);
        if (client_fd < 0) {
            ESP_LOGW(TAG, "Accept failed: errno %d", errno);
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }

        rtsp_client_t *c = NULL;
        xSemaphoreTake(s_rtsp.clients_mutex, portMAX_DELAY);
        for (int i = 0; i < RTSP_MAX_CLIENTS; i++) {
            if (!s_rtsp.clients[i].in_use) {
                c = &s_rtsp.clients[i];
                memset(c, 0, sizeof(*c));
                c->rtp.sock_fd = -1;
                c->client_fd = client_fd;
                c->peer = client_addr;
                c->state = RTSP_STATE_INIT;
                c->in_use = true;
                break;
            }
        }
        xSemaphoreGive(s_rtsp.clients_mutex);

        if (!c) {
            ESP_LOGW(TAG, "Max clients (%d) reached, rejecting connection",
                     RTSP_MAX_CLIENTS);
            close(client_fd);
            continue;
        }

        if (xTaskCreate(rtsp_client_task, "rtsp_client", RTSP_CLIENT_STACK_SIZE,
                        c, RTSP_TASK_PRIO, NULL) != pdPASS) {
            ESP_LOGE(TAG, "Client task create failed");
            xSemaphoreTake(s_rtsp.clients_mutex, portMAX_DELAY);
            c->in_use = false;
            c->client_fd = -1;
            c->rtp.sock_fd = -1;
            xSemaphoreGive(s_rtsp.clients_mutex);
            close(client_fd);
        }
    }
}

/* ---- Public API --------------------------------------------------------- */

esp_err_t rtsp_server_start(void *uvc_ctx)
{
    memset(&s_rtsp, 0, sizeof(s_rtsp));
    for (int i = 0; i < RTSP_MAX_CLIENTS; i++) {
        s_rtsp.clients[i].rtp.sock_fd = -1;
        s_rtsp.clients[i].client_fd = -1;
        s_rtsp.clients[i].state = RTSP_STATE_INIT;
    }
    s_playing_clients = 0;

    s_uvc_ctx = (uvc_stream_ctx_t *)uvc_ctx;
    s_uvc_streaming = false;
    s_self_capture_active = false;

    /* Allocate frame buffer in PSRAM (used in feed mode) */
    s_rtsp.frame_buf = heap_caps_malloc(RTSP_FRAME_BUF_SIZE, MALLOC_CAP_SPIRAM);
    ESP_RETURN_ON_FALSE(s_rtsp.frame_buf, ESP_ERR_NO_MEM, TAG,
                        "Frame buffer alloc failed (%d bytes)", RTSP_FRAME_BUF_SIZE);

    /* Create synchronization primitives */
    s_rtsp.clients_mutex = xSemaphoreCreateMutex();
    s_rtsp.frame_ready = xSemaphoreCreateBinary();
    s_rtsp.frame_mutex = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_rtsp.clients_mutex && s_rtsp.frame_ready && s_rtsp.frame_mutex,
                        ESP_ERR_NO_MEM, TAG, "Semaphore create failed");

    /* Start RTP sender task (increased stack for self-capture) */
    BaseType_t ret = xTaskCreate(rtp_sender_task, "rtp_sender",
                                  8192, NULL, RTSP_TASK_PRIO, NULL);
    ESP_RETURN_ON_FALSE(ret == pdPASS, ESP_ERR_NO_MEM, TAG,
                        "RTP sender task create failed");

    /* Start RTSP control task (spawns one task per client) */
    ret = xTaskCreate(rtsp_server_task, "rtsp_server",
                      RTSP_STACK_SIZE, NULL, RTSP_TASK_PRIO, NULL);
    ESP_RETURN_ON_FALSE(ret == pdPASS, ESP_ERR_NO_MEM, TAG,
                        "RTSP server task create failed");

    ESP_LOGI(TAG, "RTSP server started (port %d, max %d clients, self-capture enabled)",
             RTSP_PORT, RTSP_MAX_CLIENTS);

    return ESP_OK;
}
