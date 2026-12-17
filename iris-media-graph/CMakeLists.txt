cmake_minimum_required(VERSION 3.18)
project(iris_media_graph LANGUAGES CXX)

if(MSVC)
    add_compile_options(/utf-8)
endif()

find_path(FFMPEG_INCLUDE_DIR libavcodec/avcodec.h REQUIRED)
find_package(Threads REQUIRED)
add_library(iris_media_graph STATIC
    ffmpeg/device_query.cpp
    ffmpeg/ffmpeg_capture_node.cpp
    ffmpeg/placeholder_node.cpp
    ffmpeg/ffmpeg_bgra_converter.cpp
    ffmpeg/ffmpeg_codec_node.cpp
    ffmpeg/ffmpeg_video_encode_node.cpp
    ffmpeg/ffmpeg_video_decode_node.cpp
    ffmpeg/ffmpeg_audio_encode_node.cpp
    ffmpeg/ffmpeg_audio_decode_node.cpp)
if(WIN32)
    target_sources(iris_media_graph PRIVATE
        render/windows_video_render_node.cpp
        render/windows_audio_render_node.cpp)
    target_link_libraries(iris_media_graph PRIVATE user32 gdi32 winmm)
endif()
set(media_libraries Threads::Threads)
target_compile_features(iris_media_graph PUBLIC cxx_std_17)
target_include_directories(iris_media_graph PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}
                                            PRIVATE ${FFMPEG_INCLUDE_DIR})
foreach(component avdevice avformat avcodec swscale swresample avutil)
    find_library(${component}_LIBRARY NAMES ${component} REQUIRED)
    list(APPEND media_libraries ${${component}_LIBRARY})
endforeach()
target_link_libraries(iris_media_graph PRIVATE ${media_libraries})

option(IRIS_MEDIA_GRAPH_RTP "Build the WebRTC RTP/RTCP transport graph" ON)
add_subdirectory(transport)

option(IRIS_MEDIA_GRAPH_TESTS "Build media graph tests (requires FFmpeg lavfi)" OFF)
if(IRIS_MEDIA_GRAPH_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
