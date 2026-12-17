find_package(Boost CONFIG REQUIRED COMPONENTS asio)
target_sources(iris_media_graph PRIVATE io_transport_graph.cpp)
target_link_libraries(iris_media_graph PRIVATE Boost::asio)
if(WIN32)
    target_link_libraries(iris_media_graph PRIVATE ws2_32)
endif()

if(NOT IRIS_MEDIA_GRAPH_RTP)
    return()
endif()

include(FetchContent)
if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
endif()

# Compile only the native RTP/RTCP subset, without PeerConnection or network I/O.
# FETCHCONTENT_SOURCE_DIR_* can point to local checkouts for offline builds.
set(CMAKE_CXX_STANDARD 20)
set(ABSL_PROPAGATE_CXX_STD ON)
set(ABSL_ENABLE_INSTALL OFF)
FetchContent_Declare(abseil
    URL https://codeload.github.com/abseil/abseil-cpp/tar.gz/refs/tags/20250814.1
    URL_HASH SHA256=1692F77D1739BACF3F94337188B78583CF09BAB7E420D2DC6C5605A4F86785A1)
FetchContent_Declare(webrtc
    URL https://api.github.com/repos/webrtc-mirror/webrtc/tarball/3710345e71ad3a7c1f4ed4efef152fd4fc24869a
    URL_HASH SHA256=6127F7CD82D95EA32FA33ECEA93A6CFDC71946D5928CD35D80104577B029953F)
FetchContent_MakeAvailable(abseil webrtc)
set_property(DIRECTORY "${abseil_SOURCE_DIR}" PROPERTY EXCLUDE_FROM_ALL YES)

set(rtp "${webrtc_SOURCE_DIR}/modules/rtp_rtcp/source")
set(webrtc_sources
    ${webrtc_SOURCE_DIR}/rtc_base/checks.cc
    ${webrtc_SOURCE_DIR}/rtc_base/copy_on_write_buffer.cc
    ${webrtc_SOURCE_DIR}/rtc_base/zero_memory.cc
    ${webrtc_SOURCE_DIR}/rtc_base/strings/string_builder.cc
    ${webrtc_SOURCE_DIR}/common_video/h264/h264_common.cc
    ${webrtc_SOURCE_DIR}/common_video/h265/h265_common.cc
    ${rtp}/rtp_packet.cc
    ${rtp}/rtp_packet_to_send.cc
    ${rtp}/rtp_header_extension_map.cc
    ${webrtc_SOURCE_DIR}/rtc_base/bit_buffer.cc
    ${webrtc_SOURCE_DIR}/rtc_base/byte_buffer.cc
    ${rtp}/leb128.cc
    ${rtp}/rtp_format_video_generic.cc
    ${rtp}/rtp_format_vp8.cc
    ${rtp}/rtp_format_vp9.cc
    ${rtp}/rtp_packetizer_av1.cc
    ${rtp}/rtp_format.cc
    ${rtp}/rtp_format_h264.cc
    ${rtp}/rtp_packetizer_h265.cc
    ${rtp}/rtcp_packet.cc
    ${rtp}/rtcp_packet/common_header.cc
    ${rtp}/rtcp_packet/nack.cc
    ${rtp}/rtcp_packet/rtpfb.cc
    ${rtp}/rtcp_packet/report_block.cc
    ${rtp}/rtcp_packet/receiver_report.cc
    ${rtp}/rtcp_packet/sender_report.cc
    ${rtp}/rtcp_packet/sdes.cc)

set(transport_sources
    ${CMAKE_CURRENT_SOURCE_DIR}/rtp_engine_graph.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/rtp_session.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/rtp_depacketize_node.cpp)
target_sources(iris_media_graph PRIVATE ${transport_sources} ${webrtc_sources})
target_compile_features(iris_media_graph PRIVATE cxx_std_20)
target_link_libraries(iris_media_graph PRIVATE absl::strings absl::inlined_vector)

# Keep WebRTC's platform macros local to its sources and the transport code.
set(webrtc_definitions RTC_DISABLE_LOGGING RTC_ENABLE_H265)
if(WIN32)
    list(APPEND webrtc_definitions WEBRTC_WIN NOMINMAX WIN32_LEAN_AND_MEAN)
else()
    list(APPEND webrtc_definitions WEBRTC_POSIX)
endif()
set_source_files_properties(${transport_sources} ${webrtc_sources}
    TARGET_DIRECTORY iris_media_graph
    PROPERTIES
        INCLUDE_DIRECTORIES "${webrtc_SOURCE_DIR}"
        COMPILE_DEFINITIONS "${webrtc_definitions}")
