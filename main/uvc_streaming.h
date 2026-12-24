/*
 * SPDX-FileCopyrightText: 2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include "esp_err.h"
#include "sdkconfig.h"
#include "camera_pipeline.h"
#include "encoder_manager.h"
#if CONFIG_UVC_ENABLE
#include "usb_device_uvc.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    STREAM_FORMAT_YUY2,
    STREAM_FORMAT_MJPEG,
    STREAM_FORMAT_H264,
} stream_format_t;

typedef struct {
    /* Camera */
    camera_ctx_t camera;

    /* Encoders (opened once, started/stopped per stream) */
    encoder_ctx_t jpeg_enc;
    encoder_ctx_t h264_enc;

    /* Active stream state */
    stream_format_t active_format;
    encoder_ctx_t *active_encoder;   /* NULL for UYVY (no encoding) */
    bool streaming;

    /* Negotiated resolution (may differ from camera capture resolution) */
    uint16_t negotiated_width;
    uint16_t negotiated_height;

    /* Crop staging buffer (allocated when negotiated res < capture res) */
    uint8_t *crop_buf;
    uint32_t crop_buf_size;

    /* UVC frame buffer */
#if CONFIG_UVC_ENABLE
    uvc_fb_t fb;
    uint32_t pending_cam_buf_idx;  /* Camera buffer held during raw UYVY (no crop) */
#endif

    /* Performance counters (written in hot path, read by perf monitor) */
    volatile uint32_t perf_frame_count;
    volatile uint64_t perf_byte_count;
} uvc_stream_ctx_t;

/**
 * @brief Initialize the shared video streaming pipeline
 *
 * Opens the camera and H.264 encoder used by both UVC and RTSP self-capture.
 */
esp_err_t uvc_stream_init(uvc_stream_ctx_t *ctx);

#if CONFIG_UVC_ENABLE
/**
 * @brief Register the USB UVC device
 *
 * Opens the JPEG encoder, allocates the UVC transfer buffer, and registers
 * the UVC device callbacks. Must be called after uvc_stream_init().
 */
esp_err_t uvc_stream_init_device(uvc_stream_ctx_t *ctx);
#endif

#ifdef __cplusplus
}
#endif
