#include "transport/io_transport_graph.h"
#ifdef IRIS_MEDIA_GRAPH_RTP
#include "transport/rtp_engine_graph.h"
#endif

#undef NDEBUG
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <future>
#include <thread>

using namespace iris::media_graph;
using namespace std::chrono_literals;

namespace {

const UdpEndpoint loopback{"127.0.0.1", 0};

struct Sink final : MediaPort {
    std::mutex mutex;
    std::condition_variable ready;
    std::deque<MediaPacketPtr> packets;

    void OnPacket(MediaPacketPtr packet) override {
        std::lock_guard<std::mutex> lock(mutex);
        packets.push_back(std::move(packet));
        ready.notify_one();
    }

    MediaPacketPtr Next() {
        std::unique_lock<std::mutex> lock(mutex);
        assert(ready.wait_for(lock, 2s, [&] { return !packets.empty(); }));
        auto packet = std::move(packets.front());
        packets.pop_front();
        return packet;
    }
};

MediaPacketPtr Packet(std::vector<uint8_t> bytes, MediaType type = MediaType::UDP) {
    return std::make_shared<MediaPacket>(MediaPacket{
        type, DatagramParams{}, std::make_shared<MediaBuffer>(std::move(bytes))});
}

void Loopback() {
    IOTransportGraph graph;
    assert(!graph.RequestUdpPorts({{"invalid", 0}}));
    assert(!graph.RequestUdpPorts({loopback, loopback}));
    assert(!graph.RequestUdpPorts({loopback, {}, MediaType::VIDEO}));
    assert(!graph.RequestUdpPorts({loopback, {}, MediaType::UDP, 0}));
    assert(!graph.RequestUdpPorts({loopback, {}, MediaType::UDP, 256, 0}));
    assert(!graph.RequestUdpPorts({loopback, {}, MediaType::UDP, 256, 2, 0ms}));
    auto a = graph.RequestUdpPorts({loopback}).value();
    auto b = graph.RequestUdpPorts({loopback, a.local, MediaType::RTP}).value();
    auto c = graph.RequestUdpPorts({loopback, b.local, MediaType::RTCP}).value();
    assert(a.local.port && b.local.port && a.local.port != b.local.port);
    assert(!graph.RequestUdpPorts({b.local}));
    assert(graph.port(a.send_in->id()) == a.send_in);
    auto retained = graph.node(b.id);
    assert(retained->port(b.receive_out->id()) == b.receive_out);

    auto sink = std::make_shared<Sink>();
    a.receive_out->Link(sink);
    b.receive_out->Link(sink);
    c.receive_out->Link(sink);
    b.send_in->PushPacket(Packet({0, 1, 0}));
    auto first = sink->Next();
    auto source = std::get<DatagramParams>(first->params).source;
    assert(source.address == b.local.address && source.port == b.local.port);
    assert(first->type == MediaType::UDP && first->payload->size() == 3);
    a.send_in->PushPacket(Packet({1})); // No remote yet.
    assert(graph.SetRemote(a.id, source));
    assert(!graph.SetRemote(a.id, {"::1", 1234}));
    assert(!graph.SetRemote(a.id, {"0.0.0.0", 1234}));

    c.send_in->PushPacket(Packet({9})); // Filtered by b.
    a.send_in->PushPacket(nullptr);
    a.send_in->PushPacket(Packet({7}, MediaType::AUDIO));
    a.send_in->PushPacket(Packet(std::vector<uint8_t>(65508)));
    std::vector<uint8_t> bytes(4096, 42);
    bytes[123] = 0;
    a.send_in->PushPacket(Packet(bytes, MediaType::RTP));
    a.send_in->PushPacket(Packet({5}));
    auto second = sink->Next();
    assert(second->type == MediaType::RTP && second->payload->size() == bytes.size());
    assert(std::equal(bytes.begin(), bytes.end(), second->payload->data()));
    auto third = sink->Next();
    assert(third->payload->size() == 1 && third->payload->data()[0] == 5);
    assert(graph.GetSendStats(a.id)->dropped_invalid == 2);

    assert(graph.SetRemote(b.id, c.local));
    b.send_in->PushPacket(Packet({}, MediaType::RTCP));
    auto empty = sink->Next();
    assert(empty->type == MediaType::RTCP && !empty->payload->size());

    assert(graph.ReleasePorts(b.id) && !graph.ReleasePorts(b.id));
    assert(!graph.GetSendStats(b.id));
    assert(!graph.node(b.id) && !graph.SetRemote(b.id, a.local));
    assert(!graph.port(b.send_in->id()) && !graph.port(b.receive_out->id()));
    auto replacement = graph.RequestUdpPorts({b.local, c.local}).value();
    b.send_in->PushPacket(Packet({6}));
    replacement.send_in->PushPacket(Packet({8}));
    auto last = sink->Next();
    assert(last->payload->size() == 1 && last->payload->data()[0] == 8);
}

IOTransportGraph::SendStats WaitForDrain(IOTransportGraph& graph, const NodeId& id) {
    auto deadline = std::chrono::steady_clock::now() + 2s;
    for (;;) {
        auto stats = graph.GetSendStats(id).value();
        if (!stats.queued_packets) {
            assert(!stats.queued_bytes);
            return stats;
        }
        assert(std::chrono::steady_clock::now() < deadline);
        std::this_thread::sleep_for(1ms);
    }
}

void SendQueue() {
    // Hold the graph's only worker inside a callback. The first send on each
    // socket stays outstanding regardless of the OS send buffer size.
    struct Gate final : MediaPort {
        std::promise<void> entered, resume;
        void OnPacket(MediaPacketPtr) override {
            entered.set_value();
            resume.get_future().wait();
        }
    };
    IOTransportGraph graph;
    auto gate = std::make_shared<Gate>();
    auto trigger = graph.RequestUdpPorts({loopback}).value();
    assert(graph.SetRemote(trigger.id, trigger.local));
    trigger.receive_out->Link(gate);
    trigger.send_in->PushPacket(Packet({0}));
    assert(gate->entered.get_future().wait_for(2s) == std::future_status::ready);

    auto rx = graph.RequestUdpPorts({loopback}).value();
    auto sink = std::make_shared<Sink>();
    rx.receive_out->Link(sink);
    auto tx = graph.RequestUdpPorts({loopback, rx.local, MediaType::UDP, 5, 3, 2s}).value();
    tx.send_in->PushPacket(Packet({1}));
    tx.send_in->PushPacket(Packet({2, 2}));
    tx.send_in->PushPacket(Packet({3, 3}));
    tx.send_in->PushPacket(Packet({4})); // Byte limit evicts 2.
    auto stats = graph.GetSendStats(tx.id).value();
    assert(stats.queued_packets == 3 && stats.queued_bytes == 4 && stats.dropped_overflow == 1);
    tx.send_in->PushPacket(Packet({5})); // Packet limit evicts 3.
    tx.send_in->PushPacket(Packet({6, 6, 6, 6, 6})); // Cannot fit alongside 1.
    stats = graph.GetSendStats(tx.id).value();
    assert(stats.queued_packets == 3 && stats.queued_bytes == 3 && stats.dropped_overflow == 3);
    assert(graph.SetRemote(tx.id, tx.local)); // Queued packets keep their original destination.

    auto timed = graph.RequestUdpPorts({loopback, {}, MediaType::UDP, 16, 3, 20ms}).value();
    assert(graph.SetRemote(timed.id, timed.local));
    timed.send_in->PushPacket(Packet({7}));
    timed.send_in->PushPacket(Packet({8}));
    std::this_thread::sleep_for(30ms);

    auto closing = graph.RequestUdpPorts({loopback, timed.local, MediaType::UDP, 16, 2}).value();
    closing.send_in->PushPacket(Packet({}));
    auto waiting = Packet({});
    std::weak_ptr<MediaBuffer> buffer = waiting->payload;
    closing.send_in->PushPacket(std::move(waiting));
    closing.send_in->PushPacket(Packet({}));
    assert(buffer.expired() && graph.GetSendStats(closing.id)->dropped_overflow == 1);
    assert(graph.ReleasePorts(closing.id));

    gate->resume.set_value();
    for (int expected : {1, 4, 5}) {
        auto p = sink->Next();
        assert(p->payload->size() == 1 && p->payload->data()[0] == expected);
    }
    stats = WaitForDrain(graph, tx.id);
    assert(stats.sent_packets == 3 && stats.dropped_packets() == 3);
    stats = WaitForDrain(graph, timed.id);
    assert(stats.sent_packets == 1 && stats.dropped_expired == 1);
    timed.send_in->PushPacket(Packet({9}));
    assert(WaitForDrain(graph, timed.id).sent_packets == 2);
}

#ifdef IRIS_MEDIA_GRAPH_RTP
void RtpLoopback() {
    RtpEngineGraph rtp;
    auto tx = rtp.RequestSendPorts({1234, 96}).value();
    auto rx = rtp.RequestReceivePorts({1234, 96, 5678}).value();
    IOTransportGraph io;
    auto a = io.RequestUdpPorts({loopback, {}, MediaType::RTP}).value();
    auto b = io.RequestUdpPorts({loopback, a.local, MediaType::RTP}).value();
    assert(io.SetRemote(a.id, b.local));
    tx.rtp_out->Link(a.send_in);
    b.receive_out->Link(rx.rtp_in);
    auto sink = std::make_shared<Sink>();
    rx.media_out->Link(sink);

    std::vector<uint8_t> bytes{1, 0, 3};
    tx.media_in->PushPacket(std::make_shared<MediaPacket>(MediaPacket{
        MediaType::RTP_PAYLOAD, RtpPayloadParams{9000, true}, std::make_shared<MediaBuffer>(bytes)}));
    auto packet = sink->Next();
    auto params = std::get<RtpPayloadParams>(packet->params);
    assert(packet->type == MediaType::RTP_PAYLOAD && params.timestamp == 9000 && params.marker);
    assert(packet->payload->size() == bytes.size());
    assert(std::equal(bytes.begin(), bytes.end(), packet->payload->data()));
}
#endif

void ReleaseInCallback() {
    struct Release final : MediaPort {
        IOTransportGraph& graph;
        NodeId id;
        std::promise<bool> released;

        Release(IOTransportGraph& graph, NodeId id) : graph(graph), id(id) {}
        void OnPacket(MediaPacketPtr) override { released.set_value(graph.ReleasePorts(id)); }
    };

    IOTransportGraph graph;
    auto rx = graph.RequestUdpPorts({loopback}).value();
    auto tx = graph.RequestUdpPorts({loopback, rx.local}).value();
    auto sink = std::make_shared<Release>(graph, rx.id);
    auto released = sink->released.get_future();
    rx.receive_out->Link(sink);
    tx.send_in->PushPacket(Packet({1}));
    assert(released.wait_for(2s) == std::future_status::ready && released.get());
    assert(!graph.node(rx.id));
}

void Shutdown() {
    MediaNodePtr retained;
    IOTransportGraph::UdpPorts ports;
    {
        IOTransportGraph graph;
        ports = graph.RequestUdpPorts({loopback}).value();
        retained = graph.node(ports.id);
        assert(graph.SetRemote(ports.id, ports.local));
    }
    ports.send_in->PushPacket(Packet({1}));
    IOTransportGraph graph;
    assert(graph.RequestUdpPorts({ports.local}));
}

} // namespace

int main() {
    Loopback();
    SendQueue();
#ifdef IRIS_MEDIA_GRAPH_RTP
    RtpLoopback();
#endif
    ReleaseInCallback();
    Shutdown();
}
