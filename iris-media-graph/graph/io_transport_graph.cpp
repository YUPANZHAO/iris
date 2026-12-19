#include "io_transport_graph.h"

#if defined(_WIN32) && !defined(_WIN32_WINNT)
#define _WIN32_WINNT 0x0601
#endif
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <thread>

namespace iris::media_graph {
namespace asio = boost::asio;

// Share a single receive thread across sockets. The context can outlive the
// graph if a downstream callback destroys the graph on the receive thread.
struct IOTransportGraph::Runtime {
    std::shared_ptr<asio::io_context> context = std::make_shared<asio::io_context>();
    asio::executor_work_guard<asio::io_context::executor_type> work{context->get_executor()};
    std::thread worker{[io = context] { io->run(); }};

    ~Runtime() {
        work.reset();
        if (worker.get_id() == std::this_thread::get_id()) worker.detach();
        else worker.join();
    }
};

IOTransportGraph::IOTransportGraph() : runtime_(std::make_unique<Runtime>()) {}

IOTransportGraph::~IOTransportGraph() {
    std::unique_ptr<Runtime> runtime;
    {
        std::lock_guard<std::mutex> lock(registry_mutex_);
        runtime = std::move(runtime_);
        for (auto& [id, node] : nodes_) std::static_pointer_cast<UdpNode>(node)->Stop();
    }
    // Join outside the registry lock so callbacks can finish.
}

std::optional<IOTransportGraph::UdpPorts> IOTransportGraph::RequestUdpPorts(UdpConfig config) {
    if (!UdpNode::IsDatagram(config.receive_type) || !config.max_queue_bytes ||
        !config.max_queue_packets || config.max_queue_delay.count() <= 0) return {};
    std::lock_guard<std::mutex> lock(registry_mutex_);
    if (!runtime_) return {};
    auto node = std::make_shared<UdpNode>(*runtime_->context, std::move(config));
    auto ports = node->Open();
    if (!ports) return {};
    nodes_.emplace(ports->id, node);
    ports_.emplace(ports->send_in->id(), ports->send_in);
    ports_.emplace(ports->receive_out->id(), ports->receive_out);
    return ports;
}

bool IOTransportGraph::SetRemote(const NodeId& id, UdpEndpoint remote) {
    std::lock_guard<std::mutex> lock(registry_mutex_);
    auto it = nodes_.find(id);
    return it != nodes_.end() && std::static_pointer_cast<UdpNode>(it->second)->SetRemote(remote);
}

std::optional<IOTransportGraph::SendStats> IOTransportGraph::GetSendStats(const NodeId& id) {
    std::lock_guard<std::mutex> lock(registry_mutex_);
    auto it = nodes_.find(id);
    if (it == nodes_.end()) return {};
    return std::static_pointer_cast<UdpNode>(it->second)->Stats();
}

bool IOTransportGraph::ReleasePorts(const NodeId& id) {
    std::lock_guard<std::mutex> lock(registry_mutex_);
    auto it = nodes_.find(id);
    if (it == nodes_.end()) return false;
    auto node = std::static_pointer_cast<UdpNode>(it->second);
    node->Stop();
    ports_.erase(node->ports.send_in->id());
    ports_.erase(node->ports.receive_out->id());
    nodes_.erase(it);
    return true;
}

} // namespace iris::media_graph
