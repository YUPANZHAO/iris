#pragma once

#include "media_memory.h"
#include "media_utils.h"
#include <mutex>
#include <unordered_map>

namespace iris::media_graph {

using PortId = std::string;

class MediaPort {
public:
    MediaPort(PortId id) : id_(id) {}
    MediaPort() : MediaPort(generate_uuid()) {}

    PortId id() const { return id_; }

    void PushPacket(MediaPacketPtr packet) {
        OnPacket(std::move(packet));
    }

    void Link(std::shared_ptr<MediaPort> port) {
        std::lock_guard<std::mutex> lock(link_mutex_);
        link_port_ = port;
    }

protected:
    virtual void OnPacket(MediaPacketPtr packet) {
        std::shared_ptr<MediaPort> port;
        {
            std::lock_guard<std::mutex> lock(link_mutex_);
            port = link_port_.lock();
        }
        if (port) port->PushPacket(std::move(packet));
    }

private:
    PortId id_;
    std::mutex link_mutex_;
    std::weak_ptr<MediaPort> link_port_;
};

using MediaPortPtr = std::shared_ptr<MediaPort>;

using NodeId = std::string;

class MediaNode {
public:
    MediaNode(std::string name) : MediaNode(generate_uuid(), name) {}
    MediaNode() : MediaNode("") { name_ = id_; }
    virtual ~MediaNode() {}

    NodeId      id()    const { return id_; }
    std::string name()  const { return name_; }

    MediaPortPtr port(PortId id) {
        std::lock_guard<std::mutex> lock(registry_mutex_);
        auto iter = ports_.find(id);
        return iter == ports_.end() ? nullptr : iter->second;
    }

private:
    MediaNode(NodeId id, std::string name) : id_(id), name_(name) {}

protected:
    void AddPort(MediaPortPtr port) {
        std::lock_guard<std::mutex> lock(registry_mutex_);
        ports_[port->id()] = port;
    }
    void RemovePort(PortId id) {
        std::lock_guard<std::mutex> lock(registry_mutex_);
        ports_.erase(id);
    }

protected:
    NodeId id_;
    std::string name_;
    // Dynamic graphs can publish a node and all its ports under one lock.
    std::mutex registry_mutex_;
    std::unordered_map<PortId, MediaPortPtr> ports_;
};

using MediaNodePtr = std::shared_ptr<MediaNode>;

class MediaGraph : public MediaNode {
public:
    MediaNodePtr node(NodeId id) {
        std::lock_guard<std::mutex> lock(registry_mutex_);
        auto iter = nodes_.find(id);
        return iter == nodes_.end() ? nullptr : iter->second;
    }

protected:
    void AddNode(MediaNodePtr node) {
        std::lock_guard<std::mutex> lock(registry_mutex_);
        nodes_[node->id()] = node;
    }
    void RemoveNode(NodeId id) {
        std::lock_guard<std::mutex> lock(registry_mutex_);
        nodes_.erase(id);
    }

protected:
    std::unordered_map<NodeId, MediaNodePtr> nodes_;
};

} // namespace iris::media_graph
