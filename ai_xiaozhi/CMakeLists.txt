# For more information about build system see
# https://docs.espressif.com/projects/esp-idf/en/latest/api-guides/build-system.html
# The following five lines of boilerplate have to be in your project's
# CMakeLists in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.16)

include("$ENV{IDF_PATH}/tools/cmake/project.cmake")
# VERSION 会写进 esp_app_desc.version（OTA 列表/设备详情页版本号都以它为准）：
#   详情页显示 V1.0（取前两段），/api/status 返回完整 "1.0.0"
# 打包不同版本的 OTA 包时用 -DXZ_OTA_VER=x.y.z 覆盖，不需要改本文件：
#   idf.py -DXZ_OTA_VER=2.0.0 build   → build/esp32_aixiaozhi.bin 就是 V2.0 的包
# 注意：该值会缓存在 build/CMakeCache.txt，之后不加 -D 也仍是上次的值，
#       要回到默认 6.0.0 需再执行一次 idf.py -DXZ_OTA_VER=6.0.0 build。
#
# V6（2026-12-01）冻结说明：网速优化线到此结束，不再继续调 WiFi/下载吞吐。
#   本版保留内容：下载缓冲优先内部 RAM；可选音频管线由 ?pipe=1 打开（默认 pipe=0，
#   行为与 V5 等价）；WiFi 强制 HT20（XIAOZHI_WIFI_FORCE_HT20=1）保留。
#   结论：语音模式下 SD 下载 70~190 KB/s 是设备与热点之间的空口上限，
#   SD 读/内部 RAM/TCP 窗口/语音模式均已排除，改代码无收益。
if(NOT DEFINED XZ_OTA_VER OR XZ_OTA_VER STREQUAL "")
    set(XZ_OTA_VER "6.0.0")
endif()
project(esp32_aixiaozhi VERSION ${XZ_OTA_VER})

# ---------------------------------------------------------------------------
# M2 摄像头：让 espressif/esp32-camera 使用新版 I2C 驱动（sccb-ng.c）
#
# 本板 OV2640 的 SCCB（SIOD/SIOC）与 ES8311 共用 GPIO0/1，而音频链路用的是
# driver/i2c_master 新驱动。esp32-camera 在 IDF < 5.4 时默认编译 driver/sccb.c
# （legacy I2C 驱动）：
#   1. legacy 驱动与本工程的新 I2C 驱动同时链接时，启动阶段会 abort
#      （CONFIG_I2C_SKIP_LEGACY_CONFLICT_CHECK 关闭时）；
#   2. 两套驱动无法同时占用同一组引脚，谁后初始化谁抢走引脚复用。
# sccb-ng.c 走新驱动并支持“复用已创建的 I2C 总线”
# （camera_config_t.pin_sccb_sda = -1 + sccb_i2c_port 指定端口号），
# 它用到的 i2c_master_get_bus_handle() 在 IDF 5.3 中已存在，因此这里直接换源。
# 若将来升级到 IDF >= 5.4，组件会自己选择 sccb-ng.c，本块自动失效（幂等）。
# ---------------------------------------------------------------------------
# ---------------------------------------------------------------------------
# 可选：GCC LTO（链接时优化）
#   总开关在 sdkconfig：CONFIG_CU_GCC_LTO_ENABLE。
#   关掉它（改回 "is not set"）即完全回退到普通编译/链接，本文件无需改动。
#   只对纯代码组件生效：字体是只读数据、esp-dl 是汇编，LTO 对它们没有收益，
#   所以这里只包 main（应用代码）与 lvgl（图形库代码）。
# ---------------------------------------------------------------------------
# ！！当前默认关闭（sdkconfig 里 CONFIG_CU_GCC_LTO_ENABLE is not set）！！
# 实测结论（Windows + IDF 5.3.4 + EIDE 内置工具链）：
#   1. cu_gcc_lto_set() 用 -flto=auto/-flto-partition=max，lto-wrapper 通过 msys make
#      并行 LTRANS，报 "couldn't commit memory for cygwin heap" 链接失败；
#   2. 本文件改成 -flto=1/-flto-partition=one 后，编译端是 IR、链接端 IDF 的
#      LINK_OPTIONS 里仍是 -fno-lto，ld 直接报 "plugin needed to handle lto object"
#      → undefined reference to `app_main`。
# 要真正启用需改 IDF 的 LINK_OPTIONS 注入方式，收益（估 3%~8%）与风险不匹配，
# 因此保留该开关但默认关闭；将来在 Linux 或换工具链后可再评估。
if(CONFIG_CU_GCC_LTO_ENABLE)
    # 注意：这里刻意不用 cmake_utilities 的 cu_gcc_lto_set()。
    # 它写死 "-flto=auto + -flto-partition=max"，lto-wrapper 会通过 msys 的 make
    # 并行拉起大量 LTRANS 子进程，在 Windows 上直接报
    #   make.exe: *** couldn't commit memory for cygwin heap, Win32 error 0
    #   lto-wrapper.exe: fatal error: make returned 1 exit status
    # 导致链接失败。这里改成单进程 LTRANS，不调用 make：
    #   -flto=1              → 不做并行 LTRANS
    #   -flto-partition=one  → 全部 IR 合成一个分区，避免多分区/多进程
    set(CMAKE_AR "${_CMAKE_TOOLCHAIN_PREFIX}gcc-ar")
    set(CMAKE_RANLIB "${_CMAKE_TOOLCHAIN_PREFIX}gcc-ranlib")
    set(_xz_lto_compile "-flto=1" "-flto-compression-level=9")
    set(_xz_lto_link "-flto=1" "-fuse-linker-plugin" "-flto-partition=one")
    foreach(_xz_lto_comp main lvgl__lvgl)
        idf_component_get_property(_xz_lto_target ${_xz_lto_comp} COMPONENT_LIB)
        if(_xz_lto_target)
            target_compile_options(${_xz_lto_target} PRIVATE ${_xz_lto_compile})
        endif()
    endforeach()
    # IDF 在 project.cmake 中给 ELF 加了 -fno-lto；用 link_options 追加，
    # 让 -flto 出现在命令行后段并覆盖前者（target_link_libraries 的普通库项会排在其前面）。
    target_link_options(${project_elf} PRIVATE ${_xz_lto_link})
    message(STATUS "LTO: 单进程 LTRANS (-flto=1 -flto-partition=one)，组件 main/lvgl")
endif()

if(TARGET __idf_espressif__esp32-camera)
    set(_xz_cam_lib __idf_espressif__esp32-camera)
    # 优先用组件自身声明的 SOURCE_DIR，兼容组件经理缓存目录或 EXTRA_COMPONENT_DIRS。
    get_target_property(_xz_cam_dir ${_xz_cam_lib} SOURCE_DIR)
    if(NOT _xz_cam_dir OR NOT EXISTS "${_xz_cam_dir}/driver/sccb-ng.c")
        set(_xz_cam_dir "${CMAKE_SOURCE_DIR}/managed_components/espressif__esp32-camera")
    endif()
    get_target_property(_xz_cam_srcs ${_xz_cam_lib} SOURCES)
    if(_xz_cam_srcs)
        # 幂等：IDF >= 5.4 组件已自带 sccb-ng.c，此时跳过替换，避免重复源文件。
        if(NOT "${_xz_cam_srcs}" MATCHES "sccb-ng\\.c")
            list(FILTER _xz_cam_srcs EXCLUDE REGEX "sccb\\.c$")
            set_property(TARGET ${_xz_cam_lib} PROPERTY SOURCES ${_xz_cam_srcs})
            target_sources(${_xz_cam_lib} PRIVATE "${_xz_cam_dir}/driver/sccb-ng.c")
        endif()
        # sccb-ng.c 会 include IDF 5.4 才有的私有头 esp_private/i2c_platform.h，
        # 5.3 下用本工程提供的空占位头（该文件实际未使用其中任何符号）。
        set(_xz_cam_compat "${CMAKE_SOURCE_DIR}/main/camera/compat")
        if(EXISTS "${_xz_cam_compat}")
            target_include_directories(${_xz_cam_lib} PRIVATE "${_xz_cam_compat}")
        endif()
        message(STATUS "M2: esp32-camera 使用 sccb-ng.c（复用工程 I2C 总线）")
    endif()
endif()
