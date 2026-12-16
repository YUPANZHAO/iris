# Redirect only device discovery and opening in the test build.
add_library(capture_test_node OBJECT ../ffmpeg_capture_node.cpp)
target_compile_definitions(capture_test_node PRIVATE
    av_find_input_format=TestFindInputFormat
    avformat_open_input=TestOpenInput)
target_compile_features(capture_test_node PUBLIC cxx_std_17)
target_include_directories(capture_test_node PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/.. ${FFMPEG_INCLUDE_DIR})
target_link_libraries(capture_test_node PUBLIC ${capture_libraries})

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
