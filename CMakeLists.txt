cmake_minimum_required(VERSION 3.28...3.30)

include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/common/bootstrap.cmake" NO_POLICY_SCOPE)

project(${_name} VERSION ${_version})

option(ENABLE_FRONTEND_API "Use obs-frontend-api for UI functionality" OFF)
option(ENABLE_QT "Use Qt functionality" OFF)

include(compilerconfig)
include(defaults)
include(helpers)

add_library(${CMAKE_PROJECT_NAME} MODULE)

find_package(libobs REQUIRED)
target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE OBS::libobs)

# FFmpeg: use the obs-deps build matching the OBS release, so the plugin
# resolves the very same avcodec/avformat DLLs that OBS ships.
find_path(FFMPEG_INCLUDE_DIR libavformat/avformat.h REQUIRED)
foreach(_lib IN ITEMS avformat avcodec avutil swscale)
  find_library(FFMPEG_${_lib}_LIBRARY NAMES ${_lib} REQUIRED)
  target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE "${FFMPEG_${_lib}_LIBRARY}")
endforeach()
target_include_directories(${CMAKE_PROJECT_NAME} PRIVATE "${FFMPEG_INCLUDE_DIR}")
target_compile_definitions(${CMAKE_PROJECT_NAME} PRIVATE PLUGIN_VERSION="${PLUGIN_VERSION}")

target_sources(
  ${CMAKE_PROJECT_NAME}
  PRIVATE
    src/plugin-main.c
    src/mc-media-source.c
    src/mc-audio-track.c
    src/mc-common.h
    src/mc-decoder.c
    src/mc-decoder.h
)

set_target_properties_plugin(${CMAKE_PROJECT_NAME} PROPERTIES OUTPUT_NAME ${_name})
