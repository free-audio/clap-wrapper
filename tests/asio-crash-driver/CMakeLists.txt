# A test ASIO driver that fails on purpose, for the standalone's ASIO backend: crashes,
# hangs, a NULL callback, a storm of reset requests, abort, stack overflow and a heap
# overwrite, chosen by a registry value. For a Windows test machine only; never part of a
# build that ships, and not added by any CMakeLists of this repository. Build it on its own:
#
#   cmake -S tests/asio-crash-driver -B build-crash -A x64 -DASIO_SDK_ROOT=<the ASIO SDK>
#   cmake --build build-crash --config Release
#   regsvr32 build-crash\Release\ClapWrapperAsioCrashDriver.dll
#   regsvr32 /u build-crash\Release\ClapWrapperAsioCrashDriver.dll     (to remove it again)
#
# It registers itself for the current user only, without administrator rights: its class
# under HKCU\Software\Classes\CLSID and the driver under HKCU\Software\ASIO, which the
# standalone lists next to HKLM\SOFTWARE\ASIO. Choose what it does, per user too:
#
#   reg add HKCU\Software\clap-wrapper\AsioCrashDriver /v FailMode /t REG_DWORD /d <mode>
#   reg add HKCU\Software\clap-wrapper\AsioCrashDriver /v AfterCallbacks /t REG_DWORD /d 100
#
# The modes are listed at the top of crash_driver.cpp. It needs the SDK's driver base
# (common/combase.cpp, dllentry.cpp), which stays in the SDK; not the SDK's register.cpp,
# which writes to HKLM.
cmake_minimum_required(VERSION 3.21)
project(clap-wrapper-asio-crash-driver LANGUAGES CXX)

if (NOT WIN32)
    message(FATAL_ERROR "The ASIO crash-test driver is for Windows only")
endif()
set(ASIO_SDK_ROOT "" CACHE PATH "The ASIO SDK, as downloaded")
if (NOT EXISTS "${ASIO_SDK_ROOT}/common/combase.cpp")
    message(FATAL_ERROR "Set ASIO_SDK_ROOT to the ASIO SDK (with common/combase.cpp in it)")
endif()

add_library(ClapWrapperAsioCrashDriver SHARED
        crash_driver.cpp
        crash_driver.def
        ${ASIO_SDK_ROOT}/common/combase.cpp
        ${ASIO_SDK_ROOT}/common/dllentry.cpp)
target_include_directories(ClapWrapperAsioCrashDriver PRIVATE ${ASIO_SDK_ROOT}/common)
target_compile_definitions(ClapWrapperAsioCrashDriver PRIVATE _CRT_SECURE_NO_WARNINGS)
target_link_libraries(ClapWrapperAsioCrashDriver PRIVATE ole32 advapi32 winmm)
