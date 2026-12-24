# ESP32-P4 UVC Webcam + RTSP IP Camera 项目详解

> 本文档基于对项目全部源码、头文件、Kconfig、UVC 描述符与分析文档的深入阅读整理，
> 涵盖功能定位、软件架构、使用方法、任务调度与设计亮点。

---

## 一、项目定位

运行在 **Olimex ESP32-P4-DevKit** 开发板上的**双输出视频采集设备**，同时具备两种身份：

1. **USB UVC 1.5 摄像头** —— 插上 USB 高速口后，主机（Windows/Linux/Mac）识别为标准 UVC 摄像头，免驱即可使用
2. **RTSP 网络摄像头** —— 通过以太网推 H.264 流，任何支持 RTSP 的播放器（VLC/ffplay）都能拉流

核心卖点：**同一块板子、同一颗传感器，USB 和以太网两路输出并行可用，但同一时刻只有一路真正驱动硬件**，通过资源仲裁避免冲突。

---

## 二、硬件配置

| 项目 | 规格 |
|------|------|
| 主控 | ESP32-P4（双核 RISC-V，400MHz） |
| 传感器 | OV5647（5MP），2-lane MIPI CSI，1920×1080 RAW10 30fps |
| 内存 | 32MB PSRAM（hex 模式，200MHz） |
| USB | 高速 bulk（专用 DP/DN 引脚，**不是 USB-C 口**，USB-C 仅作串口/JTAG） |
| 以太网 | IP101GR PHY（板载 RMII，100Mbps） |

### 关键引脚（来自 `main/board_olimex_p4.h`）

| 功能 | GPIO |
|------|------|
| I2C SDA (SCCB) | 7 |
| I2C SCL (SCCB) | 8 |
| XCLK (24MHz) | 40 |
| MIPI CSI | 43-48（专用） |
| 以太网 MDC | 31 |
| 以太网 MDIO | 52 |
| 以太网 PHY RST | 51 |

---

## 三、软件架构

### 3.1 整体数据流

```
OV5647 ──MIPI CSI──> ISP (RAW10 Bayer → UYVY YUV422) ──> V4L2 采集 (1920×1080)
                                                              │
                                                        ┌─────┴──────┐
                                                        │            │
                                                   H.264 硬编     JPEG 硬编
                                                   (M2M V4L2)    (M2M V4L2)
                                                        │            │
                                                  ┌─────┴────┐       │
                                                  │          │       │
                                              RTSP/RTP    UVC USB (H.264 + MJPEG + UYVY)
                                            (以太网, 554端口)   (高速 bulk)
```

> **核心设计**：采集（V4L2 DQBUF）→ 可选编码（M2M V4L2）→ 分发到 USB 或以太网。
> 95% 以上的数据搬运由 DMA 完成，CPU 只做 ioctl 调度和少量 memcpy/组包。

### 3.2 模块分层

```
┌─────────────────────────────────────────────────────┐
│  app_main.c          启动编排（7个阶段初始化）        │
├─────────────────────────────────────────────────────┤
│  camera_pipeline.c   V4L2 采集 + ISP 初始化 + 色温配置│
│  encoder_manager.c    JPEG/H.264 硬编生命周期管理     │
├─────────────────────────────────────────────────────┤
│  uvc_streaming.c     UVC 格式协商、帧分发、裁剪       │
│  uvc_controls.c      PU/XU 控制桥（亮度/对比度等）   │
│  uvc_descriptors.h   多格式 UVC 描述符（3格式11分辨率）│
├─────────────────────────────────────────────────────┤
│  eth_init.c          IP101 PHY + EMAC + 静态IP/DHCP │
│  rtsp_server.c       RTSP 协议（OPTIONS/DESCRIBE/...）│
│  rtp_sender.c        H.264 RTP 分包（NAL/FU-A）       │
├─────────────────────────────────────────────────────┤
│  perf_monitor.c      每5秒打印 CPU/内存/码率         │
└─────────────────────────────────────────────────────┘
         依赖外部组件: esp_video / esp_cam_sensor / esp_h264 /
                       espressif__tinyusb / espressif/ip101
```

### 3.3 启动流程（`main/app_main.c`）

| 阶段 | 动作 | 关键说明 |
|------|------|----------|
| Phase 1 | `camera_init()` | 初始化 MIPI CSI + ISP + OV5647，**不可重试**（esp_video_init 会注册 ISP 设备） |
| Phase 2 | `uvc_stream_init()` | 打开相机 + 两个编码器 + 注册 UVC 回调 |
| Phase 3 | `uvc_ctrl_init()` | 缓存 ISP 文件描述符，供 PU 控制回调复用 |
| Phase 4 | 应用 Kconfig 默认值 | JPEG 质量、H.264 码率/GOP/QP |
| Phase 5 | `eth_init()` | 非阻塞，后台 DHCP |
| Phase 6 | `rtsp_server_start()` | 监听 554 端口，**自采集模式**（USB 空闲时自己驱动相机） |
| Phase 7 | `perf_monitor_start()` | 每 5 秒打印性能数据 |

### 3.4 资源仲裁机制（关键设计）

USB 和 RTSP **不会同时驱动硬件**，通过三个函数握手（见 `main/rtsp_server.h`）：

```
USB 开始推流:  rtsp_server_notify_uvc_start()  → 阻塞等待 RTSP 停掉自采集
USB 推流中:    rtsp_server_feed_h264()         → UVC 编码后的帧喂给 RTP
USB 停止推流:  rtsp_server_notify_uvc_stop()   → RTSP 恢复自采集（若 PLAY 仍在）
```

这样保证了零冲突，两路接口都可用。

---

## 四、核心功能详解

### 4.1 USB UVC 1.5 三格式输出

`main/uvc_descriptors.h` 定义了一个**自定义多格式描述符**，同时通告三种格式：

| 格式 | bFormatIndex | 分辨率与帧率 | 特点 |
|------|-------------|-------------|------|
| **YUY2**（未压缩） | 1 | 640×480@30, 800×640@15 | 2字节/像素，带宽受限 |
| **MJPEG** | 2 | 640×480@30, 800×640@50, 800×800@50, 1280×960@45, **1920×1080@30** | 硬件 JPEG 编码 |
| **H.264**（Frame-Based） | 3 | 640×480@30, 800×640@50, 1280×960@45, **1920×1080@30** | 硬件 H.264，Constrained Baseline |

> 非原生分辨率（如 1280×720）从 1080p 采集结果**中心裁剪**（`crop_buf` 缓冲），不重配置传感器。

### 4.2 UVC 处理单元（PU）控制

支持主机实时调节：亮度、对比度、饱和度、锐度、增益。
通过 `apply_tinyusb_patches.sh` 给 TinyUSB 打补丁（`tud_video_entity_control_xfer_cb`），
把类请求转发到应用层，否则主机调参时会超时 5 秒。

### 4.3 ISP 色温配置文件

从树莓派 libcamera 的 OV5647 标定数据移植了 **6 套色温 profile**（`main/Kconfig.projbuild`）：

| Profile | 色温 |
|---------|------|
| Tungsten | 2873K |
| Indoor-Warm | 3725K |
| Fluorescent | 5095K |
| **Daylight（默认）** | 6015K |
| Cloudy | 6865K |
| Shade | 7600K |

每套包含 CCM（色彩校正矩阵）+ AWB 增益 + Gamma 曲线 + 锐化参数。
启动时应用默认值，运行时通过 UVC white_balance_temperature 控制切换。

### 4.4 RTSP/RTP 推流

- **URL**: `rtsp://<device-ip>:554/stream`
- **编码**: H.264 Constrained Baseline，1920×1080@30
- **默认码率**: 8 Mbps，GOP=10
- **传输**: RTP/AVP over UDP 单播
- **分包**: 按 RFC 6184，NAL ≤ MTU 单发，> MTU 用 FU-A 分片
- **并发**: 单客户端

### 4.5 H.264 编码器参数双轨制

USB 和 RTSP **用同一颗硬件编码器**，但参数独立（因为带宽差异巨大）：

| 参数 | USB UVC | RTSP 以太网 | 原因 |
|------|---------|------------|------|
| 码率 | 1 Mbps | 8 Mbps | USB HS bulk 带宽共享，以太网 100Mbps 余量充足 |
| GOP | 30 | 10 | USB 丢了影响小，以太网丢包需快速恢复（333ms） |
| QP 范围 | 25-50 | 20-38 | 以太网有带宽换质量 |

> ESP32-P4 硬件 H.264 **只支持 Constrained Baseline**（无 B 帧、单参考帧、CAVLC 熵编码），
> 这是低延迟设计的选择，适合视频会议/摄像头场景。详见 `docs/h264-encoding-primer.md`。

---

## 五、任务调度与资源占用

来自 `docs/cpu-ram-dma-analysis.md`：

| 任务 | 核心 | 优先级 | 用途 |
|------|------|--------|------|
| video_task | CPU0 | 23 | 相机采集 + 编码循环（UVC） |
| tinyusb_task | CPU1 | 24 | USB 设备协议栈 |
| rtsp_server | 任意 | 10 | RTSP 协议处理（TCP） |
| rtp_sender | 任意 | 10 | 自采集 + RTP 分包（UDP） |
| perf_mon | 任意 | 1 | 性能统计 |

### 带宽预算

| 接口 | 最大带宽 | 典型占用 | 余量 |
|------|---------|---------|------|
| USB HS bulk | ~40 MB/s | H.264: ~0.15 MB/s | >85% |
| 以太网 100Mbps | 12.5 MB/s | RTSP 1080p: ~1.5 MB/s | 88% |
| PSRAM 总线 | ~800 MB/s | 采集+编码峰值 ~300 MB/s | 62% |
| MIPI CSI 2-lane | ~1.5 Gbps | RAW10 1080p@30 ~750 Mbps | 50% |

### RAM 占用估算

| 类别 | 内部 SRAM | PSRAM |
|------|----------|-------|
| FreeRTOS + IDF 开销 | ~100KB | — |
| 任务栈 | ~60KB | — |
| V4L2 相机缓冲（4×1920×1080×2） | — | ~16.6MB |
| JPEG 编码器 M2M 缓冲 | — | ~8.3MB |
| H.264 编码器 M2M 缓冲 | — | ~8.3MB |
| UVC 帧缓冲 | — | ~4.1MB |
| 裁剪缓冲（激活时） | — | ~1.8MB |
| RTP 包缓冲 | — | ~64KB |
| LWIP + 以太网 DMA 缓冲 | ~32KB | — |
| TinyUSB + DWC2 DMA 缓冲 | ~16KB | — |
| **合计估算** | **~210KB / 512KB** | **~27MB / 32MB** |

---

## 六、使用方法

### 6.1 构建与烧录（已封装为 build.sh）

```bash
# 一键构建（自动 set-target + 打 TinyUSB 补丁）
./build.sh

# 彻底清理（切换 Kconfig 或 IDF 版本后用）
./build.sh clean

# 修改配置
./build.sh menuconfig
```

> 当前脚本已锁定 **ESP-IDF v6.1.1**，自动探测路径 `/home/song/.espressif/v6.1.1/esp-idf`。

#### ESP32-P4 烧录 / 监控 / 调试命令

板载 USB-C 口即 USB-Serial/JTAG，默认串口为 `/dev/ttyACM0`。烧录和监控使用 `espflash`（不需要先 `source export.sh`，但需先用 `./build.sh` 生成 `build/` 下产物）。

烧录与监控（espflash 4.x）：

```bash
# 烧录 bootloader + 分区表 + app（参数与 build/flasher_args.json 一致）
espflash flash -p /dev/ttyACM0 -c esp32p4 \
  -m dio -s 2mb -f 80mhz \
  --bootloader build/bootloader/bootloader.bin \
  --partition-table build/partition_table/partition-table.bin \
  build/esp_video_uvc.elf

# 烧录后直接进入串口监控（在烧录命令上加 -M）
espflash flash -p /dev/ttyACM0 -c esp32p4 \
  -m dio -s 2mb -f 80mhz \
  --bootloader build/bootloader/bootloader.bin \
  --partition-table build/partition_table/partition-table.bin \
  -M build/esp_video_uvc.elf

# 仅串口监控（默认 115200 bps，--elf 用于解析回溯符号）
espflash monitor -p /dev/ttyACM0 -c esp32p4 --elf build/esp_video_uvc.elf

# 擦除整片 Flash
espflash erase-flash -p /dev/ttyACM0 -c esp32p4
```

退出监控：

- `espflash monitor`：按 **Ctrl+C** 退出，`Ctrl+R` 复位芯片。
- `idf.py monitor`：按 **Ctrl+]** 退出（`Ctrl+T` 打开监控菜单）。

在线调试（OpenOCD + GDB，走板载 USB-Serial/JTAG；需先 `source /home/song/.espressif/v6.1.1/esp-idf/export.sh`）：

```bash
# 终端 1：启动 OpenOCD（自动使用 board/esp32p4-builtin.cfg）
idf.py openocd

# 终端 2：启动 GDB 并连接到 OpenOCD
idf.py gdb

# 可选：图形前端（需先安装 gdbgui）
idf.py gdbgui
```

如仍沿用 `idf.py` 烧录/监控：

```bash
source /home/song/.espressif/v6.1.1/esp-idf/export.sh
idf.py -p /dev/ttyACM0 flash monitor   # Ctrl+] 退出监控
```

### 6.2 USB 摄像头使用（Linux 主机）

```bash
# 列出可用格式
v4l2-ctl -d /dev/video0 --list-formats-ext

# MJPEG 1080p 播放
ffplay /dev/video0 -input_format mjpeg -video_size 1920x1080

# H.264 1080p 播放
ffplay /dev/video0 -input_format h264 -video_size 1920x1080

# 录制
ffmpeg -f v4l2 -input_format mjpeg -video_size 1920x1080 -i /dev/video0 output.mkv
```

### 6.3 RTSP 拉流

```bash
# ffplay 低延迟播放
ffplay -fflags nobuffer -flags low_delay -framedrop rtsp://192.168.0.200:554/stream

# VLC
vlc rtsp://192.168.0.200:554/stream

# 录制（直接拷贝不重编码）
ffmpeg -i rtsp://192.168.0.200:554/stream -c copy output.mp4
```

> 默认静态 IP 为 `192.168.0.200`，可在 `menuconfig → Ethernet / RTSP` 改为 DHCP 或其他静态地址。

### 6.4 运行时调参

- **USB 调参**：用 `v4l2-ctl` 或 `tools/uvc_control_gui.py` 调节亮度/对比度/色温
- **性能监控**：串口每 5 秒打印一次 CPU 占用、堆内存、USB 吞吐量

---

## 七、关键文件清单

| 文件 | 职责 |
|------|------|
| `main/app_main.c` | 7 阶段启动编排 |
| `main/camera_pipeline.c` | V4L2 采集 + ISP + 6 套色温 profile |
| `main/encoder_manager.c` | JPEG/H.264 M2M 编码器生命周期 |
| `main/uvc_streaming.c` | UVC 帧分发、中心裁剪、格式协商 |
| `main/uvc_controls.c` | PU/XU 控制桥接 ISP/编码器 |
| `main/uvc_descriptors.h` | 三格式 UVC 1.5 描述符 |
| `main/eth_init.c` | IP101 PHY + EMAC + 静态IP/DHCP |
| `main/rtsp_server.c` | RTSP 协议 + 自采集循环 |
| `main/rtp_sender.c` | H.264 RTP 分包（RFC 6184 FU-A） |
| `main/perf_monitor.c` | 性能监控任务 |
| `main/board_olimex_p4.h` | 板级引脚定义 |
| `components/usb_device_uvc/` | 本地 UVC 类驱动（fork 自 v1.2.0，加多格式支持） |
| `apply_tinyusb_patches.sh` | TinyUSB 补丁（UVC 回调 + DWC2 性能优化） |
| `build.sh` | 一键构建脚本（锁定 ESP-IDF v6.1.1） |
| `sdkconfig.defaults` | 默认配置（OV5647、PSRAM hex、USB HS、FreeRTOS 1000Hz） |
| `docs/cpu-ram-dma-analysis.md` | CPU/RAM/DMA 资源分析 |
| `docs/h264-encoding-primer.md` | H.264 编码原理参考 |

---

## 八、设计亮点总结

1. **纯 DMA 架构**：95% 数据搬运由硬件完成，双核 CPU 占用合计 < 3%（原生 1080p USB 输出时）
2. **三格式单描述符**：自定义 UVC 1.5 描述符同时通告 YUY2/MJPEG/H.264，主机按需协商
3. **双轨编码器参数**：同一颗硬件编码器，USB 低码率 vs 以太网高码率独立配置
4. **优雅资源仲裁**：USB/RTSP 通过三个握手函数零冲突共享相机硬件
5. **补丁化 TinyUSB**：用 shell 补丁脚本给托管组件打 UVC 回调 + DWC2 性能优化（INCR16 AHB burst、DTHRCTL 阈值、LEVEL3 ISR），不污染源码树
