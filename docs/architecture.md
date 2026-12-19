# Iris 架构

Iris 由三个明确层次组成：

```text
include/iris/   公共 C++ API
src/            SIP、Runtime、CallManager 和业务编排
iris-media-graph/  媒体节点和媒体图
```

## Runtime

```text
Runtime
    └── RuntimeImpl
            ├── PjEndpoint
            ├── AccountManager
            ├── CallManager
            └── TaskDispatcher
```

- 所有 Core 状态修改通过 `TaskDispatcher` 串行执行。
- `PjEndpoint`、`PjAccount` 和 `PjCall` 只负责 PJSUA2 适配。
- `RuntimeImpl` 负责将公共 API 命令转发给对应的 Manager。

## 呼叫与媒体

```text
CallManager
    └── CallRecord
            ├── PjCall
            └── MediaSession
                    ├── SDP 协商（src/sdp）
                    └── EndpointAVGraph
                            ├── IOTransportGraph
                            ├── 音频 Track → Opus 与 RtpEngineGraph
                            └── 视频 Track → H.264 与 RtpEngineGraph
```

`CallManager::calls_` 保存呼叫。`MediaSession` 调用 `src/sdp` 解析和协商 SDP，
把本地收发方向、载荷格式和对端 RTP/RTCP 地址交给 `EndpointAVGraph`。
会话持有音频、视频和预览回调端口，给媒体帧补上呼叫 ID 和视频来源。
终端图只依赖媒体库，可独立使用。

每个 `MediaSession` 拥有一张正在使用的图。
准备 re-INVITE 时，新图先绑定套接字并完成 SDP 协商。切换时先释放旧图的采集
设备，新图启动失败时尝试恢复旧图。挂断会释放两张图。

## 媒体节点与图

`iris-media-graph/` 根目录保留端口、节点和图的基类，以及共享的媒体类型和缓冲区。
新增节点按功能放进 `nodes/`，节点专用的配置和类在对应节点头文件中定义。
通用工具放在 `tools/`，可以脱离节点使用。图负责组装节点、连接端口和管理生命周期。
生产代码中的图平铺在 `graph/`，仅供测试和演示使用的图放在 `tests/`。

| 目录 | 内容 |
| --- | --- |
| `nodes/source/` | 音视频采集和占位源 |
| `nodes/codec/` | 音视频编解码节点 |
| `nodes/render/` | Windows 音视频渲染节点 |
| `nodes/udp/` | UDP 收发、发送队列和统计 |
| `nodes/rtp/` | RTP 流节点、RTP/RTCP 会话和解包 |
| `graph/` | `EndpointAVGraph`、`IOTransportGraph` 和 `RtpEngineGraph` |
| `tools/` | 回调端口、设备枚举、BGRA 转换、FFmpeg 编解码基类和 UUID 生成 |
| `tests/` | 测试、演示程序、`VideoAudioGraph` 和 `RtpLoopback` |

传输图的端口、配置和接线示例见[媒体图说明](../iris-media-graph/graph/README.md)。

## 线程与端口

- Core 队列串行执行协商、启动、暂停、静音和停止视频。
- 音频和视频独立采集，每条发送链同步执行编码和 RTP 分包。
- 同一个会话的 RTP 和 RTCP 套接字共享一个 Boost.Asio 工作线程。
  定时线程每 20 ms 驱动各轨道的 RTCP、重传和接收超时处理。
- 端口间使用弱引用连接。轨道持有编解码节点和回调端口。销毁时先停止定时器和
  采集，再关闭套接字并等待 IO 线程退出，最后释放媒体节点。
- C++ 回调在媒体线程直接接收 Graph 的 `MediaPacket`。要在回调后使用原始数据，
  可以保留 `packet.payload` 并复制所需的参数。CLI 和 C 桥在显示边界转换为 BGRA。

## 构建与测试

`iris::iris` 编译会话和 SDP 代码并链接 `iris_media_graph`。
`iris-sdp-test` 覆盖 SDP 构建、解析和协商。`iris-media-loopback` 与
`iris-media-null-loopback` 验证双向收发、回调、独立开关轨道和重新协商。
