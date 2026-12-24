#!/bin/bash
# =============================================================================
# build.sh — ESP32-P4 UVC Webcam + RTSP 项目一键构建脚本
#
# 用法:
#   ./build.sh              # 正常构建（首次自动 set-target + 打 TinyUSB 补丁）
#   ./build.sh build        # 仅执行 idf.py build
#   ./build.sh set-target   # 仅执行 idf.py set-target esp32p4
#   ./build.sh patch        # 仅应用 TinyUSB 补丁
#   ./build.sh flash        # 构建并烧录
#   ./build.sh monitor      # 构建并进入串口监控
#   ./build.sh clean        # idf.py fullclean + 删除 sdkconfig
#   ./build.sh menuconfig   # 打开 menuconfig
#   ./build.sh help         # 显示帮助
#
# 环境变量:
#   IDF_PATH   — ESP-IDF v6.1.1 安装路径（默认自动探测，优先锁定 v6.1.1）
#   PORT       — 烧录串口（默认 /dev/ttyACM0）
# =============================================================================

set -e

PROJECT_DIR="$(cd "$(dirname "$0")" && pwd)"
cd "$PROJECT_DIR"

TARGET="esp32p4"
IDF_VERSION_EXPECTED="v6.1.1"
PORT="${PORT:-/dev/ttyACM0}"

# ── 颜色输出 ──────────────────────────────────────────────────────────────────
if [ -t 1 ]; then
    C_RED='\033[0;31m'
    C_GREEN='\033[0;32m'
    C_YELLOW='\033[1;33m'
    C_BLUE='\033[0;34m'
    C_RESET='\033[0m'
else
    C_RED='' C_GREEN='' C_YELLOW='' C_BLUE='' C_RESET=''
fi

log_info()  { echo -e "${C_BLUE}[INFO]${C_RESET}  $*"; }
log_ok()    { echo -e "${C_GREEN}[OK]${C_RESET}    $*"; }
log_warn()  { echo -e "${C_YELLOW}[WARN]${C_RESET}  $*"; }
log_err()   { echo -e "${C_RED}[ERROR]${C_RESET} $*" >&2; }

# ── 探测 ESP-IDF 环境（锁定 v6.1.1）─────────────────────────────────────────
setup_idf_env() {
    # 校验当前已加载的 IDF 版本
    check_version() {
        local ver
        ver="$(idf.py --version 2>/dev/null | grep -oE 'v[0-9]+\.[0-9]+\.[0-9]+' || echo '')"
        if [ -n "$ver" ]; then
            if [ "$ver" = "$IDF_VERSION_EXPECTED" ]; then
                log_ok "ESP-IDF 版本匹配: $ver"
                return 0
            else
                log_warn "当前 IDF 版本为 $ver，与期望的 $IDF_VERSION_EXPECTED 不一致，尝试切换 ..."
                return 1
            fi
        fi
        return 1
    }

    # 若 idf.py 已在 PATH 中且版本匹配，直接使用
    if command -v idf.py >/dev/null 2>&1 && check_version; then
        return 0
    fi

    # 优先使用用户指定的 IDF_PATH（必须指向 v6.1.1）
    if [ -n "$IDF_PATH" ] && [ -f "$IDF_PATH/export.sh" ]; then
        log_info "使用指定的 IDF_PATH: $IDF_PATH"
        # shellcheck disable=SC1091
        . "$IDF_PATH/export.sh"
        check_version || {
            log_err "IDF_PATH 指向的版本不是 $IDF_VERSION_EXPECTED，请检查路径。"
            exit 1
        }
        return 0
    fi

    # 自动探测 v6.1.1 常见安装位置（优先带版本号目录）
    local candidates=(
        # ESP-IDF 官方安装器标准布局: ~/.espressif/<version>/esp-idf/
        "$HOME/.espressif/v6.1.1/esp-idf/export.sh"
        "$HOME/.espressif/$IDF_VERSION_EXPECTED/esp-idf/export.sh"
        # 手动 clone 常见位置
        "$HOME/esp/esp-idf-v6.1.1/export.sh"
        "$HOME/esp/esp-idf/export.sh"
        "$HOME/.espressif/esp-idf-v6.1.1/export.sh"
        "$HOME/.espressif/esp-idf/export.sh"
        "/opt/esp-idf-v6.1.1/export.sh"
        "/opt/esp-idf/export.sh"
        "/home/$USER/esp/esp-idf-v6.1.1/export.sh"
        "/home/$USER/esp/esp-idf/export.sh"
    )

    for candidate in "${candidates[@]}"; do
        if [ -f "$candidate" ]; then
            log_info "自动找到 ESP-IDF: $candidate"
            # shellcheck disable=SC1090
            . "$candidate"
            if check_version; then
                return 0
            else
                log_warn "$candidate 不是 $IDF_VERSION_EXPECTED，继续探测 ..."
            fi
        fi
    done

    log_err "未找到 ESP-IDF $IDF_VERSION_EXPECTED 环境。"
    log_err "请安装 v6.1.1，或通过 export IDF_PATH=/path/to/esp-idf-v6.1.1 指定。"
    exit 1
}

# ── 首次构建: set-target ────────────────────────────────────────────────────
ensure_target() {
    if [ -f "sdkconfig" ] && grep -q "CONFIG_IDF_TARGET=\"$TARGET\"" sdkconfig; then
        log_ok "目标已设置为 $TARGET"
    else
        log_info "设置目标芯片为 $TARGET ..."
        idf.py set-target "$TARGET"
    fi
}

# ── 检测 CMake 生成器冲突（跨 IDF 版本切换时常见）─────────────────────────
check_generator_conflict() {
    # 仅当 build/ 目录已存在 CMakeCache 时才检测
    local cache="build/CMakeCache.txt"
    if [ ! -f "$cache" ]; then
        return 0
    fi

    local cache_gen
    cache_gen="$(grep -i '^CMAKE_GENERATOR:' "$cache" 2>/dev/null | cut -d= -f2 || echo '')"
    # IDF 默认使用 Ninja；若缓存中是 Unix Makefiles 等其他生成器，说明是旧版本残留
    if [ -n "$cache_gen" ] && [[ "$cache_gen" != *"Ninja"* ]]; then
        log_warn "检测到 CMake 生成器冲突: 缓存中为 '$cache_gen'，当前 IDF 使用 Ninja"
        log_warn "这通常是跨 IDF 版本切换导致的旧 build/ 缓存残留"
        log_info "自动清理 build/ 目录以重新配置 ..."
        rm -rf build
        log_ok "已清理旧 build/ 目录"
    fi
}

# ── 应用 TinyUSB 补丁 ────────────────────────────────────────────────────────
apply_patches() {
    if [ ! -d "managed_components/espressif__tinyusb" ]; then
        log_info "managed_components 尚未下载，先执行一次构建以拉取依赖 ..."
        idf.py build
    fi

    log_info "应用 TinyUSB 补丁 ..."
    bash apply_tinyusb_patches.sh
}

# ── 构建 ─────────────────────────────────────────────────────────────────────
do_build() {
    setup_idf_env
    check_generator_conflict
    ensure_target

    # 若 managed_components 存在但补丁未应用（如全新 clone 后已有 build），自动打补丁
    if [ -d "managed_components/espressif__tinyusb" ]; then
        if ! grep -q 'tud_video_entity_control_xfer_cb' \
                managed_components/espressif__tinyusb/src/class/video/video_device.c 2>/dev/null; then
            log_info "检测到 TinyUSB 补丁尚未应用，自动执行 ..."
            apply_patches
        fi
    fi

    log_info "开始构建 (target=$TARGET) ..."
    idf.py build
    log_ok "构建完成！固件位于 build/ 目录"
}

# ── 烧录 ─────────────────────────────────────────────────────────────────────
do_flash() {
    do_build
    log_info "烧录到 $PORT ..."
    idf.py -p "$PORT" flash
    log_ok "烧录完成"
}

# ── 监控 ─────────────────────────────────────────────────────────────────────
do_monitor() {
    do_build
    log_info "启动串口监控 ($PORT) ..."
    idf.py -p "$PORT" monitor
}

# ── 清理 ─────────────────────────────────────────────────────────────────────
do_clean() {
    setup_idf_env
    log_info "执行彻底清理: fullclean + 删除 build/ + sdkconfig + managed_components ..."
    idf.py fullclean || true
    rm -rf build
    rm -f sdkconfig
    # 跨版本切换时 managed_components 锁文件可能不兼容，一并清理
    if [ -d "managed_components" ]; then
        rm -rf managed_components
        log_info "已删除 managed_components（下次构建重新拉取依赖）"
    fi
    log_ok "清理完成，下次 ./build.sh 将从头配置"
}

# ── menuconfig ────────────────────────────────────────────────────────────────
do_menuconfig() {
    setup_idf_env
    ensure_target
    idf.py menuconfig
}

# ── 帮助 ──────────────────────────────────────────────────────────────────────
show_help() {
    cat <<EOF
用法: $(basename "$0") [命令]

命令:
  (无)        正常构建（自动 set-target + 打补丁 + build）
  build       仅执行 idf.py build
  set-target  仅设置目标芯片为 $TARGET
  patch       仅应用 TinyUSB 补丁 (apply_tinyusb_patches.sh)
  flash       构建并烧录到 $PORT
  monitor     构建并进入串口监控
  clean       fullclean + 删除 sdkconfig
  menuconfig  打开 menuconfig 配置界面
  help        显示此帮助信息

环境变量:
  IDF_PATH    ESP-IDF v6.1.1 安装路径（默认自动探测，优先带版本号目录）
  PORT        烧录串口，默认 $PORT

期望 IDF 版本: $IDF_VERSION_EXPECTED
EOF
}

# ── 主入口 ───────────────────────────────────────────────────────────────────
ACTION="${1:-build}"

case "$ACTION" in
    build)
        do_build
        ;;
    set-target)
        setup_idf_env
        ensure_target
        ;;
    patch)
        setup_idf_env
        apply_patches
        ;;
    flash)
        do_flash
        ;;
    monitor)
        do_monitor
        ;;
    clean)
        do_clean
        ;;
    menuconfig)
        do_menuconfig
        ;;
    help|-h|--help)
        show_help
        ;;
    *)
        log_err "未知命令: $ACTION"
        show_help
        exit 1
        ;;
esac
