cmake_minimum_required(VERSION 3.16)
project(KoopAromaCast VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(PkgConfig REQUIRED)
pkg_check_modules(SDL2 REQUIRED IMPORTED_TARGET sdl2 SDL2_image SDL2_ttf)
pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET libavformat libavcodec libswscale libswresample libavutil)

add_executable(KoopAromaCast
  src/main.cpp
  src/network_utils.cpp
  src/mjpeg_server.cpp
  src/ssdp_dlna.cpp
  src/renderer.cpp
  src/media_player.cpp
)

target_include_directories(KoopAromaCast PRIVATE
  ${CMAKE_SOURCE_DIR}/src
)

target_compile_definitions(KoopAromaCast PRIVATE AROMACAST_WITH_FFMPEG=1)

target_link_libraries(KoopAromaCast PRIVATE
  PkgConfig::SDL2
  PkgConfig::FFMPEG
  m
)

wut_create_rpx(KoopAromaCast)

wut_create_wuhb(KoopAromaCast
  NAME "KoopAroma Cast"
  SHORTNAME "KoopAromaCast"
  AUTHOR "WiiUDev"
  ICON "${CMAKE_SOURCE_DIR}/assets/icon.png"
  TVSPLASH "${CMAKE_SOURCE_DIR}/assets/tv_splash.png"
  DRCSPLASH "${CMAKE_SOURCE_DIR}/assets/drc_splash.png"
)
