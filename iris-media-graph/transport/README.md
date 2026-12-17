# RtpEngineGraph

每次申请创建一个独立的发送或接收节点。调用方负责协商 PT 和时钟频率、按会话分发网络包、收发数据报，以及约每 20 ms 调用一次 `graph.Process()`。图内没有套接字或定时线程。

| 方向 | 申请接口 | 输入 | 输出 |
| --- | --- | --- | --- |
| 发送 | `RequestSendPorts` | `media_in`、`rtcp_in` | `rtp_out`、`rtcp_out` |
| 接收 | `RequestReceivePorts` | `rtp_in`、`rtcp_in` | `media_out`、`rtcp_out` |

单向流只申请对应的一组。申请失败返回 `std::nullopt`。使用 `ReleasePorts(ports.id)` 释放，旧输入端口会停止处理数据。端口之间使用弱引用连接，调用方应保留下游节点。

## 接线示例

下面用本地回环展示 H.264 的接线。实际使用时把 RTP 和 RTCP 输出接到网络层，将对端发来的完整数据报交给对应的输入端口。

```cpp
RtpEngineGraph graph;
auto tx = graph.RequestSendPorts({1234, 96, 1200}).value();
auto rx = graph.RequestReceivePorts({1234, 96, 5678}).value();
RtpDepacketizeNode video(VideoCodec::H264);

encoder.port("out")->Link(tx.media_in);
tx.rtp_out->Link(rx.rtp_in);
tx.rtcp_out->Link(rx.rtcp_in);
rx.rtcp_out->Link(tx.rtcp_in);
rx.media_out->Link(video.port("in"));
video.port("out")->Link(decoder.port("in"));
```

- 网络包使用 `MediaType::RTP` 或 `MediaType::RTCP` 和 `DatagramParams{}`，每个 `MediaBuffer` 存一份完整数据报。
- `media_in` 可直接接收带微秒 PTS 的 G.711 编码数据或 H.264/H.265 Annex B 访问单元。最大包长包含 RTP 头。G.711 按完整采样切分，视频由 WebRTC 分包。
- 其他负载使用 `MediaType::RTP_PAYLOAD` 和 `RtpPayloadParams{timestamp, marker}`，时间戳使用 RTP 时钟单位。每次输入对应一个包，超长负载会丢弃。自定义载荷的分片规则由上游定义。
- `media_out` 输出去掉 RTP 头、扩展和填充的有序负载，保留时间戳、标记位和序号。PT 与编码格式的对应关系由外部提供。可按需连接 `RtpDepacketizeNode` 还原视频访问单元或 G.711 编码包。接收端的 `clock_rate` 用于抖动统计，G.711 常用 8000。
- RTCP 支持 SR、RR、SDES CNAME 和单独发送的 Generic NACK。重传使用原 SSRC 和序号，无独立 RTX 流。默认缓存最近 512 个发送包。接收端发现缺包后最多等待 200 ms，每 50 ms 重试一次。关闭 `nack` 时直接跳过缺口。

## 构建

`IRIS_MEDIA_GRAPH_RTP` 默认开启。CMake 将 transport 和 WebRTC 的 RTP/RTCP 源文件直接编入 `iris_media_graph`。启用时库内部使用 C++20，公开接口仍兼容 C++17。

首次配置时 CMake 获取固定版本的 WebRTC 与 Abseil。离线构建可通过 `FETCHCONTENT_SOURCE_DIR_WEBRTC` 和 `FETCHCONTENT_SOURCE_DIR_ABSEIL` 指定匹配版本的源码根目录。
