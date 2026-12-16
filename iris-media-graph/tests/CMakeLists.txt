# Redirect only device discovery and opening in the test build.
add_library(capture_test_node OBJECT ../ffmpeg/ffmpeg_capture_node.cpp)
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

add_executable(codec_test codec_test.cpp)
target_link_libraries(codec_test PRIVATE iris_media_graph)
add_test(NAME video_decode_filter COMMAND codec_test video)
add_test(NAME audio_decode_filter COMMAND codec_test audio)
add_test(NAME audio_resample COMMAND codec_test resample)
set_tests_properties(video_decode_filter audio_decode_filter audio_resample PROPERTIES TIMEOUT 20)
