cmake_minimum_required(VERSION 3.10)
project(snapsync C)

if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
  if(DEFINED ENV{VITASDK})
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "toolchain file")
  else()
    message(FATAL_ERROR "请先 export VITASDK=/path/to/vitasdk")
  endif()
endif()

include("${VITASDK}/share/vita.cmake" REQUIRED)

set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wl,-q -Wall -O2 -std=gnu11 -fno-strict-aliasing")

# ---- 引导模块 v9：零 crt0 / 零 libc，只依赖真正必要的系统库 ----
add_executable(bootstrap2 src/bootstrap2.c)
target_link_libraries(bootstrap2
    SceIofilemgr_stub
    SceKernelThreadMgr_stub
    SceSysmodule_stub
    SceKernelModulemgr_stub
)
set_target_properties(bootstrap2 PROPERTIES LINK_FLAGS "-nostartfiles -Wl,-e,module_start")
target_compile_options(bootstrap2 PRIVATE -fno-stack-protector)
vita_create_self(snapsync.suprx bootstrap2 CONFIG exports.yml UNSAFE)

# ---- 业务模块：真正干活的，需要 SceHttp / SceSsl ----
add_executable(core src/snapsync.c)
target_link_libraries(core
    taihen_stub
    SceKernelThreadMgr_stub
    SceKernelModulemgr_stub
    SceIofilemgr_stub
    SceSysmem_stub
    SceNet_stub
    SceNetCtl_stub_weak
    SceSysmodule_stub
    SceRtc_stub
    SceLibKernel_stub
    SceHttp_stub
    SceSsl_stub
    SceAppMgr_stub_weak
)
vita_create_self(core.suprx core CONFIG exports.yml UNSAFE)

# ---- 探针模块：只为诊断 *main 是否被加载 ----
add_executable(probe src/probe.c)
target_link_libraries(probe
    SceIofilemgr_stub
    SceLibKernel_stub
)
vita_create_self(probe.suprx probe CONFIG exports.yml UNSAFE)

# ---- 探针 B：完全不带 crt0/libc，只导出 module_start，用来验证「依赖库缺失」假说 ----
add_executable(probe2 src/probe2.c)
target_link_libraries(probe2
    SceIofilemgr_stub
)
set_target_properties(probe2 PROPERTIES LINK_FLAGS "-nostartfiles -Wl,-e,module_start")
vita_create_self(probe2.suprx probe2 CONFIG exports.yml UNSAFE)

# ---- 网络探针：零 crt0，import 网络库，验证 SceShell 里能不能真的发起 HTTP ----
add_executable(netprobe src/netprobe.c)
target_link_libraries(netprobe
    SceIofilemgr_stub
    SceKernelThreadMgr_stub
    SceNet_stub
    SceHttp_stub
)
set_target_properties(netprobe PROPERTIES LINK_FLAGS "-nostartfiles -Wl,-e,module_start")
target_compile_options(netprobe PRIVATE -fno-stack-protector)
vita_create_self(netprobe.suprx netprobe CONFIG exports.yml UNSAFE)

# ---- 一次性安装器（VPK 小程序）：把两个模块和配置写到位 ----
add_executable(installer src/installer.c)
target_link_libraries(installer
    SceKernelThreadMgr_stub
    SceIofilemgr_stub
    SceSysmem_stub
    SceLibKernel_stub
    SceKernelModulemgr_stub
)
set(VITA_ELF_CREATE_FLAGS "" CACHE STRING "" FORCE)
vita_create_self(installer.self installer UNSAFE)
vita_create_vpk(snapsyncinstaller.vpk SNAP00001 installer.self
    NAME "snapsync 安装器"
    VERSION 01.00
)

# ---- 上传器（独立 App，绝不进 SceShell）：扫描截图 → 传飞书相册 ----
add_executable(uploader src/uploader.c)
target_link_libraries(uploader
    SceDisplay_stub
    SceIofilemgr_stub
    SceLibKernel_stub
    SceKernelThreadMgr_stub
    SceKernelModulemgr_stub
    SceSysmem_stub
    SceSysmodule_stub
    SceNet_stub
    SceNetCtl_stub
    SceHttp_stub
    SceSsl_stub
    SceRtc_stub
    SceAppMgr_stub
)
set(VITA_ELF_CREATE_FLAGS "" CACHE STRING "" FORCE)
vita_create_self(uploader.self uploader UNSAFE)
vita_create_vpk(SnapSync.vpk SNAP00002 uploader.self
    NAME "SnapSync"
    VERSION 01.00
)
