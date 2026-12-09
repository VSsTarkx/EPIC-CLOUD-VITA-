cmake_minimum_required(VERSION 3.10)
set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "toolchain file")
project(EpicVitaCloud)

include("$ENV{VITASDK}/share/vita.cmake" REQUIRED)

set(VITA_APP_NAME "Epic Cloud Vita")
set(VITA_TITLEID  "EPICVITA1")
set(VITA_VERSION  "02.00")

set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -std=gnu++17 -O3 -ffast-math -mfpu=neon -Wno-narrowing")
set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -Wl,-q,--no-rosegment,-z,max-page-size=0x1000,--section-start=.data=0x82000000")

include_directories(src)

add_executable(${PROJECT_NAME}
  src/main.cpp
  src/cloud_engine.cpp
  src/qrcodegen.cpp
)

target_link_options(${PROJECT_NAME} PRIVATE
  -Wl,-q
  -Wl,--no-rosegment
  -Wl,-z,max-page-size=0x1000
  -Wl,--section-start=.data=0x82000000
)

target_link_libraries(${PROJECT_NAME}
  imgui
  opus
  curl
  ssl
  crypto
  zstd
  mbedtls
  mbedx509
  mbedcrypto
  z
  SceHttp_stub
  SceSsl_stub
  vitaGL
  vitashark
  mathneon
  SceShaccCg_stub
  SceShaccCgExt
  taihen_stub
  SceGxm_stub
  SceDisplay_stub
  SceCtrl_stub
  SceAudio_stub
  SceTouch_stub
  SceNet_stub
  SceNetCtl_stub
  SceSysmodule_stub
  SceVideodec_stub
  SceCommonDialog_stub
  SceAppUtil_stub
  SceAppMgr_stub
  SceKernelDmacMgr_stub
  ScePgf_stub
  ScePower_stub
  pthread
  m
  c
)

vita_create_self(${PROJECT_NAME}.self ${PROJECT_NAME} UNSAFE)
vita_create_vpk(${PROJECT_NAME}.vpk ${VITA_TITLEID} ${PROJECT_NAME}.self
  VERSION ${VITA_VERSION}
  NAME ${VITA_APP_NAME}
)
