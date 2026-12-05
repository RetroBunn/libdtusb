cmake_minimum_required(VERSION 3.13)
if(POLICY CMP0091)
  cmake_policy(SET CMP0091 NEW) # lets MSVC builds link the C runtime statically
endif()
# Release unless another build type is asked for, with a single-configuration
# generator such as Ninja. Set before project(), which otherwise makes it
# Debug for MSVC.
get_property(multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
if(NOT multi_config AND NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Release, Debug, RelWithDebInfo or MinSizeRel" FORCE)
endif()
project(libdtusb C)
# MSVC: no Visual C++ redistributable needed by the programs and DLLs
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)

if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  add_compile_options(-Wall -Wextra)
endif()

set(DTUSB_SOURCES src/arm.c src/imx1.c src/dtusb.c)

# static library
add_library(dtusb_static STATIC ${DTUSB_SOURCES})
target_include_directories(dtusb_static PUBLIC include)
if(MSVC)
  # dtusb.lib is the import library of dtusb.dll under MSVC
  set_target_properties(dtusb_static PROPERTIES OUTPUT_NAME dtusb_static)
else()
  set_target_properties(dtusb_static PROPERTIES OUTPUT_NAME dtusb)
endif()
if(NOT WIN32)
  find_package(Threads REQUIRED)
  target_link_libraries(dtusb_static PUBLIC Threads::Threads m)
endif()

# shared library (dtusb.dll / libdtusb.so) for use from other languages
add_library(dtusb_shared SHARED ${DTUSB_SOURCES})
target_include_directories(dtusb_shared PUBLIC include)
target_compile_definitions(dtusb_shared PRIVATE DTUSB_BUILD_DLL)
set_target_properties(dtusb_shared PROPERTIES OUTPUT_NAME dtusb PREFIX "")
if(NOT WIN32)
  target_link_libraries(dtusb_shared PUBLIC Threads::Threads m)
endif()
if(MINGW)
  target_link_options(dtusb_shared PRIVATE -static-libgcc)
endif()

add_executable(dtsay tools/dtsay.c)
target_link_libraries(dtsay PRIVATE dtusb_static)
if(WIN32)
  target_link_libraries(dtsay PRIVATE winmm)
endif()
if(MINGW)
  target_link_options(dtsay PRIVATE -static-libgcc -static)
endif()

if(WIN32)
  # the emulated unit as a program with a window: in serial mode on a serial
  # port (one end of a com0com pair), in USB mode a USB device over USB/IP
  # (for usbip-win2)
  add_executable(dtusbapp WIN32 tools/dtusbapp.c tools/serial.c tools/usbip.c tools/live.c)
  target_link_libraries(dtusbapp PRIVATE dtusb_static winmm ws2_32 comdlg32 advapi32)
  if(MINGW)
    target_link_options(dtusbapp PRIVATE -static-libgcc -static)
  endif()
  if(CMAKE_C_COMPILER_ID MATCHES "GNU")
    # fixed MAX_PATH buffers, as Windows itself uses
    target_compile_options(dtusbapp PRIVATE -Wno-format-truncation)
  endif()
endif()

add_executable(dtrun tools/dtrun.c src/arm.c src/imx1.c)

# single-step shim used by tests/difftest.py (compares the CPU core with Unicorn)
add_library(armstep SHARED tests/armstep.c src/arm.c)
set_target_properties(armstep PROPERTIES PREFIX "")

add_executable(apitest tests/apitest.c)
target_link_libraries(apitest PRIVATE dtusb_static)
enable_testing()
# The firmware is not part of libdtusb, so the tests that run it need the
# folder holding the speech modules: -DDTUSB_FIRMWARE_DIR=... or, by default,
# the DTUSB_FIRMWARE environment variable when CMake is first run.
set(DTUSB_FIRMWARE_DIR "$ENV{DTUSB_FIRMWARE}" CACHE PATH
    "Folder with the DECtalk USB speech modules (DTU*.BIN), for the tests")
if(DTUSB_FIRMWARE_DIR)
  add_test(NAME api COMMAND apitest ${DTUSB_FIRMWARE_DIR}/DTUUSENG.BIN ${DTUSB_FIRMWARE_DIR})
else()
  message(STATUS "DTUSB_FIRMWARE_DIR is not set: the tests that need the firmware are left out")
endif()

# drop-in replacement for Access Solutions' dtusbd.dll (32-bit build) or
# dtusbd64.dll (64-bit build)
if(WIN32)
  if(CMAKE_SIZEOF_VOID_P EQUAL 4)
    set(DTUSBD_NAME dtusbd)
  else()
    set(DTUSBD_NAME dtusbd64)
  endif()
  add_library(dtusbd SHARED drivers/dtusbd.c drivers/dtusbd.def)
  target_link_libraries(dtusbd PRIVATE dtusb_static winmm)
  set_target_properties(dtusbd PROPERTIES OUTPUT_NAME ${DTUSBD_NAME} PREFIX "")
  if(MINGW)
    target_link_options(dtusbd PRIVATE -static-libgcc -static)
  endif()

  add_executable(drivertest tests/drivertest.c)
  if(CMAKE_C_COMPILER_ID MATCHES "GNU")
    # fixed MAX_PATH buffers, as Windows itself uses
    target_compile_options(dtusbd PRIVATE -Wno-format-truncation)
    target_compile_options(drivertest PRIVATE -Wno-format-truncation)
  endif()
  if(DTUSB_FIRMWARE_DIR)
    add_test(NAME driver COMMAND drivertest $<TARGET_FILE:dtusbd> ${DTUSB_FIRMWARE_DIR})
  endif()
endif()

# the SAPI 5 voices (sapi/): MSVC only, as the SAPI headers come with its
# Windows SDK
if(MSVC)
  add_subdirectory(sapi)
endif()
