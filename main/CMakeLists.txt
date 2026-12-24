set(srcs
    "app_main.c"
    "camera_pipeline.c"
    "encoder_manager.c"
    "uvc_streaming.c"
    "perf_monitor.c"
    "wifi_init.c"
    "rtsp_server.c"
    "rtp_sender.c"
)

if(CONFIG_UVC_ENABLE)
    list(APPEND srcs "uvc_controls.c")
endif()

if(CONFIG_ETH_ENABLE)
    list(APPEND srcs "eth_init.c")
endif()

idf_component_register(
    SRCS ${srcs}
    INCLUDE_DIRS "."
    PRIV_REQUIRES
        esp_timer
        esp_hw_support
        esp_cam_sensor
        esp_video
        esp_driver_i2c
        espressif__tinyusb
        usb_device_uvc
        esp_eth
        esp_wifi
        nvs_flash
        esp_netif
        esp_event
        ip101
)
