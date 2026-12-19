# EndpointAVGraph

`EndpointAVGraph` 组合采集、编解码、RTP/RTCP 和 UDP，支持一条音频轨道和一条视频轨道。
启用 `IRIS_MEDIA_GRAPH_RTP` 后，只需链接 `iris_media_graph`。调用方提供媒体参数，图内自行驱动 RTP 定时器。

下面用两个本地终端单向传输音频，省略错误处理。

```cpp
#include "graph/endpoint_av_graph.h"
#include "tools/callback_port.h"

using namespace iris::media_graph;

EndpointAVGraph::Config config;
config.bind_address = "127.0.0.1";
config.audio_input = "null";
EndpointAVGraph sender(config), receiver(config);
EndpointAVGraph::Endpoints from, to;
sender.Bind(MediaType::AUDIO, from);
receiver.Bind(MediaType::AUDIO, to);
RtpPayloadFormat opus{AudioCodec::Opus, 111, 48000, 2};
sender.Connect(MediaType::AUDIO, {MediaDirection::SendOnly, opus, to});
receiver.Connect(MediaType::AUDIO, {MediaDirection::RecvOnly, opus, from});
auto sink = std::make_shared<CallbackPort>([](MediaPacketPtr pcm) { /* 播放 PCM */ });
receiver.port("audio")->Link(sink);
receiver.Start();
sender.Start();
```

- 默认绑定 `0.0.0.0`。此时向对端提供本机可达的 IP 和 `Bind` 返回的端口号。
- `Connect` 使用本地视角的方向。每条轨道只连接一次，`Inactive` 无需对端地址或编码参数。
- `audio`、`video` 输出远端解码帧，`preview` 输出本地编码前的视频帧。调用方需持有下游端口，回调在媒体线程同步执行。
- 串行调用生命周期接口。`SetSending` 独立控制一条轨道的采集和编码。`Suspend` 暂停整张图并保留端口，`Start` 可恢复。完整示例见 [endpoint_av_graph_test.cpp](../tests/endpoint_av_graph_test.cpp)。

# IOTransportGraph

`RequestUdpPorts` 每次绑定一个独立的 UDP 套接字，返回节点 ID、实际绑定地址 `local`、发送入口 `send_in` 和接收出口 `receive_out`。使用数字 IPv4 或 IPv6 地址，端口号填 0 可由系统分配。绑定失败或参数无效时返回 `std::nullopt`。

下面把同一进程里的两个 RTP 端口通过本机 UDP 回环连接。示例省略了错误处理。

```cpp
#include "graph/io_transport_graph.h"
#include "graph/rtp_engine_graph.h"

using namespace iris::media_graph;

RtpEngineGraph rtp;
auto tx = rtp.RequestSendPorts({1234, 96}).value();
auto rx = rtp.RequestReceivePorts({1234, 96, 5678}).value();

IOTransportGraph io;
UdpEndpoint local{"127.0.0.1", 0};
auto a = io.RequestUdpPorts({local, {}, MediaType::RTP}).value();
auto b = io.RequestUdpPorts({local, a.local, MediaType::RTP}).value();
io.SetRemote(a.id, b.local);
tx.rtp_out->Link(a.send_in);
b.receive_out->Link(rx.rtp_in);
```

- 未指定 `remote` 时只接收，允许任意来源。`SetRemote` 同时设置发送目标和接收来源过滤，地址族应与本地一致，端口号须非零。设置失败时保留原配置。已入队的数据报保留入队时的目标地址。
- 每个包对应一份完整数据报。发送入口接受 `MediaType::UDP`、`RTP` 和 `RTCP`，只发送 `payload` 字节。
- 接收包的 `DatagramParams::source` 记录来源地址。`receive_type` 默认为 `MediaType::UDP`，可为 RTP 和 RTCP 分别申请端口并指定类型。图内不解析报文。
- 每张图使用一个 Boost.Asio 线程处理收发回调，无需调用 `Process()`。下游应避免长时间阻塞。可在回调中调用 `ReleasePorts(id)`，释放后旧发送入口失效，等待中的数据报被清除，已开始的回调可以继续完成。

## UDP 发送队列

每个套接字独立排队，按 FIFO 顺序调用 `async_send_to`，一次只提交一包。上游无需等待发送完成。以下 `UdpConfig` 限制均须大于零。

| 配置 | 默认值 | 含义 |
| --- | --- | --- |
| `max_queue_bytes` | 256 KiB | 所有未完成数据报的负载字节数上限 |
| `max_queue_packets` | 256 | 未完成数据报数量上限，含空数据报 |
| `max_queue_delay` | 100 ms | 从入队到提交或重试的最长等待时间 |

容量计算包含正在发送或等待重试的队首包。队列满时优先淘汰最旧的等待包。若新包与队首包合计就会超过上限，则直接丢弃新包，保留原队列。提交前检查是否过期。若系统返回 `no_buffer_space`、`would_block` 或 `try_again`，间隔 1 ms 重试，直到成功或过期。等待时间限制无法撤回已经交给系统的发送操作。

`GetSendStats(id)` 返回该端口组的统计快照，释放后返回 `std::nullopt`。`queued_packets` 和 `queued_bytes` 是当前积压量。`sent_packets` 统计本机发送成功的包数，无法确认对端收到。`retries` 统计重试调度次数。`dropped_packets()` 汇总未配置目标或超长（`dropped_invalid`）、容量不足（`dropped_overflow`）、过期（`dropped_expired`）和最终发送失败（`send_errors`）的包数。

# RtpEngineGraph

每次申请创建一个独立的发送或接收节点。调用方负责协商 PT 和时钟频率、按会话分发网络包、收发数据报，以及约每 20 ms 调用一次 `graph.Process()`。图内没有套接字或定时线程。

| 方向 | 申请接口 | 输入 | 输出 |
| --- | --- | --- | --- |
| 发送 | `RequestSendPorts` | `media_in`、`rtcp_in` | `rtp_out`、`rtcp_out` |
| 接收 | `RequestReceivePorts` | `rtp_in`、`rtcp_in` | `media_out`、`rtcp_out` |

单向流只申请对应的一组。SDP 未指定远端 SSRC 时，设置 `ReceiveConfig::learn_ssrc` 并保留 `ssrc = 0`，接收端会锁定首个匹配 PT 的有效 RTP 包的 SSRC。申请失败返回 `std::nullopt`。使用 `ReleasePorts(ports.id)` 释放，旧输入端口会停止处理数据。端口之间使用弱引用连接，调用方应保留下游节点。

## 接线示例

下面用本地回环展示 H.264 的接线。实际使用时把 RTP 和 RTCP 输出接到网络层，将对端发来的完整数据报交给对应的输入端口。

```cpp
RtpEngineGraph graph;
graph.RegisterPayloadType(96, VideoCodec::H264);
auto tx = graph.RequestSendPorts({1234, 96, 1200}).value();
auto rx = graph.RequestReceivePorts({1234, 96, 5678}).value();

encoder.port("out")->Link(tx.media_in);
tx.rtp_out->Link(rx.rtp_in);
tx.rtcp_out->Link(rx.rtcp_in);
rx.rtcp_out->Link(tx.rtcp_in);
rx.media_out->Link(decoder.port("in"));
```

- 网络包使用 `MediaType::RTP` 或 `MediaType::RTCP` 和 `DatagramParams{}`，每个 `MediaBuffer` 存一份完整数据报。
- `media_in` 可直接接收带微秒 PTS 的 G.711、Opus 编码数据或 H.264/H.265 Annex B 访问单元。最大包长包含 RTP 头。Opus 每个编码包对应一份 RTP 负载，G.711 按完整采样切分，视频由 WebRTC 分包。
- 其他负载使用 `MediaType::RTP_PAYLOAD` 和 `RtpPayloadParams{timestamp, marker}`，时间戳使用 RTP 时钟单位。每次输入对应一个包，超长负载会丢弃。自定义载荷的分片规则由上游定义。
- 在申请接收端口前，使用 `RegisterPayloadType(pt, codec)` 登记协商好的动态 PT。音频可用第三个参数指定声道数，默认单声道。PT 0 和 8 已分别预设为 PCMU 和 PCMA。重新登记只影响之后申请的接收端口。
- 每路已登记的接收流在图内独立完成重组。`media_out` 直接输出 H.264/H.265 Annex B 完整访问单元或 G.711、Opus 编码包，PTS 从零开始。接收时钟默认视频 90000 Hz、G.711 为 8000 Hz，Opus 为 48000 Hz。未登记的 PT 仍输出 `RTP_PAYLOAD`，保留时间戳、标记位和序号。
- RTCP 支持 SR、RR、SDES CNAME 和单独发送的 Generic NACK。重传使用原 SSRC 和序号，无独立 RTX 流。默认缓存最近 512 个发送包。接收端发现缺包后最多等待 200 ms，每 50 ms 重试一次。关闭 `nack` 时直接跳过缺口。

## Windows 音视频回环示例

启用 `IRIS_MEDIA_GRAPH_TESTS` 和 `IRIS_MEDIA_GRAPH_RTP` 后，构建 `video_audio_demo`。先用 `video_audio_demo --list` 查看设备编号，再用 `video_audio_demo --test 0 0 h264` 运行 3 秒静音测试。两个数字分别选择摄像头和麦克风，视频编码也可以改为 `h265`。去掉 `--test` 可持续预览并播放麦克风声音，建议佩戴耳机。

音频和视频各自使用一对由系统分配的 `127.0.0.1` UDP 端口传输 RTP，另各用一对端口双向传输 RTCP。编码器输出经 `RtpEngineGraph` 分包，`IOTransportGraph` 从本机另一端口接收后送回 RTP 接收端。图内的 `RtpDepacketizeNode` 还原码流，`media_out` 直接连接解码器。测试模式会输出两路收到的 RTP 包数、渲染帧数和音频采样数。关闭 `IRIS_MEDIA_GRAPH_RTP` 时示例保留编解码器直连模式。

## 构建

UDP 依赖 Boost.Asio（vcpkg 的 `boost-asio[core]`），关闭 `IRIS_MEDIA_GRAPH_RTP` 仍可使用。`IRIS_MEDIA_GRAPH_RTP` 默认开启，CMake 将 WebRTC 的 RTP/RTCP 源文件直接编入 `iris_media_graph`。启用时库内部使用 C++20，公开接口仍兼容 C++17。

首次配置时 CMake 获取固定版本的 WebRTC 与 Abseil。离线构建可通过 `FETCHCONTENT_SOURCE_DIR_WEBRTC` 和 `FETCHCONTENT_SOURCE_DIR_ABSEIL` 指定匹配版本的源码根目录。
