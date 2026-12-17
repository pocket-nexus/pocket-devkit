cmake_minimum_required(VERSION 3.16)

if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
  if(DEFINED ENV{VITASDK})
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "toolchain file")
  else()
    message(FATAL_ERROR "Please define VITASDK to point to your SDK path!")
  endif()
endif()

project(pocket_usb C)
include("${VITASDK}/share/vita.cmake" REQUIRED)

set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wl,-q -Wall -Wextra -Wno-unused-parameter -O2 -nostdlib")

add_executable(pocket_usb
  pocket_usb.c
)

target_link_libraries(pocket_usb
  SceSysmemForDriver_stub
  SceThreadmgrForDriver_stub
  SceIofilemgrForDriver_stub
  SceUdcdForDriver_stub
  SceCpuForDriver_stub
  SceSysclibForDriver_stub
  SceAppMgrForDriver_stub
  gcc
)

vita_create_self(pocket-usb.skprx pocket_usb
  UNSAFE
  CONFIG ${CMAKE_CURRENT_SOURCE_DIR}/pocket_usb.yml
)

vita_create_stubs(pocket_usb_stubs pocket_usb
  ${CMAKE_CURRENT_SOURCE_DIR}/pocket_usb.yml
  KERNEL
)
