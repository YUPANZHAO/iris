# Redirect only device discovery and opening in the test build.
add_library(capture_test_node OBJECT ../nodes/source/ffmpeg_capture_node.cpp)
target_compile_definitions(capture_test_node PRIVATE
    av_find_input_format=TestFindInputFormat
    avformat_open_input=TestOpenInput)
target_compile_features(capture_test_node PUBLIC cxx_std_17)
target_include_directories(capture_test_node PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/.. ${FFMPEG_INCLUDE_DIR})
target_link_libraries(capture_test_node PUBLIC ${media_libraries})

add_executable(capture_test capture_test.cpp)
target_link_libraries(capture_test PRIVATE capture_test_node)
add_executable(capture_config_test capture_config_test.cpp)
target_link_libraries(capture_config_test PRIVATE capture_test_node)

add_test(NAME capture_eof COMMAND capture_test)
add_test(NAME capture_stop COMMAND capture_test stop)
add_test(NAME capture_formats COMMAND capture_test formats)
add_test(NAME capture_lifecycle COMMAND capture_test lifecycle)
add_test(NAME capture_config COMMAND capture_config_test)
set_tests_properties(capture_eof capture_stop capture_formats capture_lifecycle capture_config
                     PROPERTIES TIMEOUT 10)

add_executable(video_encode_test video_encode_test.cpp)
target_include_directories(video_encode_test PRIVATE ${FFMPEG_INCLUDE_DIR})
target_link_libraries(video_encode_test PRIVATE iris_media_graph)
add_test(NAME video_encode_h264 COMMAND video_encode_test h264)
add_test(NAME video_encode_h265 COMMAND video_encode_test h265)
add_test(NAME video_encode_lifecycle COMMAND video_encode_test lifecycle)
set_tests_properties(video_encode_h264 video_encode_h265 video_encode_lifecycle
                     PROPERTIES TIMEOUT 20)

add_executable(placeholder_node_test placeholder_node_test.cpp)
target_link_libraries(placeholder_node_test PRIVATE iris_media_graph)
add_test(NAME placeholder_node COMMAND placeholder_node_test)
set_tests_properties(placeholder_node PROPERTIES TIMEOUT 10)

add_executable(codec_test codec_test.cpp)
target_link_libraries(codec_test PRIVATE iris_media_graph)
add_test(NAME video_decode_filter COMMAND codec_test video)
add_test(NAME audio_decode_filter COMMAND codec_test audio)
add_test(NAME audio_resample COMMAND codec_test resample)
set_tests_properties(video_decode_filter audio_decode_filter audio_resample PROPERTIES TIMEOUT 20)

add_executable(io_transport_graph_test io_transport_graph_test.cpp)
target_link_libraries(io_transport_graph_test PRIVATE iris_media_graph)
add_test(NAME io_transport_graph COMMAND io_transport_graph_test)
set_tests_properties(io_transport_graph PROPERTIES TIMEOUT 10)

if(IRIS_MEDIA_GRAPH_RTP)
    add_executable(endpoint_av_graph_test endpoint_av_graph_test.cpp)
    target_link_libraries(endpoint_av_graph_test PRIVATE iris_media_graph)
    add_test(NAME endpoint_av_graph COMMAND endpoint_av_graph_test)
    set_tests_properties(endpoint_av_graph PROPERTIES TIMEOUT 10)

    target_compile_definitions(io_transport_graph_test PRIVATE IRIS_MEDIA_GRAPH_RTP)
    add_executable(rtp_engine_graph_test rtp_engine_graph_test.cpp)
    target_link_libraries(rtp_engine_graph_test PRIVATE iris_media_graph)
    add_test(NAME rtp_engine_graph COMMAND rtp_engine_graph_test)
    set_tests_properties(rtp_engine_graph PROPERTIES TIMEOUT 10)
endif()

if(WIN32)
    add_executable(video_audio_demo video_audio_demo.cpp)
    target_include_directories(video_audio_demo PRIVATE ${FFMPEG_INCLUDE_DIR})
    target_link_libraries(video_audio_demo PRIVATE iris_media_graph)
    # Keep the demo runnable outside a shell with the FFmpeg bin directory on PATH.
    get_filename_component(ffmpeg_prefix "${FFMPEG_INCLUDE_DIR}" DIRECTORY)
    foreach(component avcodec avdevice avfilter avformat avutil swresample swscale openh264 opus x264 x265)
        file(GLOB dlls "${ffmpeg_prefix}/bin/${component}*.dll")
        list(APPEND demo_dlls ${dlls})
    endforeach()
    if(demo_dlls)
        add_custom_command(TARGET video_audio_demo POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different ${demo_dlls}
                    $<TARGET_FILE_DIR:video_audio_demo> VERBATIM)
    endif()

    add_executable(video_audio_graph_test video_audio_graph_test.cpp)
    target_link_libraries(video_audio_graph_test PRIVATE capture_test_node iris_media_graph ole32)
    if(IRIS_MEDIA_GRAPH_RTP)
        target_compile_definitions(video_audio_demo PRIVATE IRIS_MEDIA_GRAPH_RTP)
        target_compile_definitions(video_audio_graph_test PRIVATE IRIS_MEDIA_GRAPH_RTP)
    endif()
    add_test(NAME video_audio_graph COMMAND video_audio_graph_test)
    set_tests_properties(video_audio_graph PROPERTIES TIMEOUT 20 SKIP_RETURN_CODE 77)
endif()
