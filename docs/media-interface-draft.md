# SIP 会话媒体接口

`src/core/media_session.cpp` 负责 SDP 解析、协商、生成和呼叫回调适配。
`iris-media-graph/graph/endpoint_av_graph.cpp` 组装终端音视频节点。

| Runtime 操作 | 会话图操作 | 影响 |
| --- | --- | --- |
| `setAudioMuted(id, true)` | `SetSending(MediaType::AUDIO, false)` | 关闭麦克风采集和音频编码 |
| `setVideoMuted(id, true)` | `SetSending(MediaType::VIDEO, false)` | 停止摄像头、预览和视频编码 |
| 以上操作传入 `false` | 重新打开对应采集源及编码器 | 另一轨道和对端接收持续运行 |
| 保持通话 | `Suspend()` | 暂停采集、接收处理和 RTCP 定时器，保留端口 |
| 恢复通话 | `Start()` | 按协商方向和已有静音状态恢复 |
| 读取媒体统计 | `GetStats()` | 当前图的 RTP 收发、发送错误和解码帧数 |

## 连接顺序

1. `MediaSession` 为每个启用的媒体类型调用 `Bind`，用返回的 RTP 和 RTCP 端口构建本地 SDP。
2. 会话跳过被拒绝的媒体段，优先使用媒体级连接地址，缺省时使用会话地址。未指定 RTCP 端口时采用 RTP 端口加一。会话调用 `Connect` 传入对端地址、收发方向和选定的载荷格式。
3. 按方向连接发送和接收节点。RTCP 接收端口将报文分发给同一轨道的收发节点。
4. 启动采集。空源提供静音 PCM 和带 URI 的 I420 画面，经过相同的编码和传输链路。

```text
采集 → 本地预览 / 编码 → RTP 分包 → UDP 发送
UDP 接收 → RTP 排序和重组 → 解码 → 音频或视频回调
```

SIP 音频使用 Opus/48000/2，视频使用 H264/90000。每种媒体支持一条轨道。

## 公共媒体类型

`include/iris/media.h` 保留 `using MediaKind = iris::media_graph::MediaType;`。
选择采集源时使用 `MediaKind::AUDIO` 或 `MediaKind::VIDEO`。配置、SDP 协商和
RTP 注册共享 `RtpPayloadFormat`，其中 `codec` 直接接收 `AudioCodec` 或 `VideoCodec`。

```cpp
using namespace iris::media_graph;
iris::MediaRuntimeConfig config;
config.codecPreferences = {
    {AudioCodec::Opus, 111, 48000, 2},
    {VideoCodec::H264, 96, 90000, 0, "packetization-mode=1"}
};
```

C++ 音频回调接收呼叫 ID 和 `const MediaPacket&`，视频回调在两者之间额外接收
`VideoFrameKind`。通过 `std::get_if<AudioFrameParams>` 或
`std::get_if<VideoFrameParams>` 读取 `packet.params`。原始字节由 `packet.payload`
持有。Rust 使用的 C 接口仍接收 BGRA 画面。

## 在独立 Graph 中使用空输入

```cpp
#include "tools/callback_port.h"
#include "nodes/source/placeholder_node.h"

using namespace iris::media_graph;

PlaceholderNode source;
auto sink = std::make_shared<CallbackPort>([](MediaPacketPtr packet) {
    const auto& video = std::get<VideoFrameParams>(packet->params);
    // Read video.width, video.height and packet->payload here.
});
source.port("video")->Link(sink);
int result = source.Run({VideoPixelFormat::YUV420P, 640, 360}, 15, "Iris");
// Keep source and sink alive until capture is no longer needed.
source.Stop();
```

每个 `PlaceholderNode` 实例独立运行一条轨道。音频实例连接 `audio` 端口，
调用 `Run(AudioFrameParams{AudioSampleFormat::S16, 48000, 2, 960, false})`
即可生成每帧 20 ms 的双声道静音。真实设备可通过
`iris-media-graph/tools/device_query.h` 中的 `queryMediaDevices` 枚举。
