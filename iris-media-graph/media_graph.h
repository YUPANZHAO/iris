#pragma once

#include "media_memory.h"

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
        link_port_ = port;
    }

protected:
    virtual void OnPacket(MediaPacketPtr packet) {
        auto port = link_port_.lock();
        if(port) port->PushPacket(std::move(packet));
    }

protected:
    PortId id_;
    std::weak_ptr<MediaPort> link_port_;
};

using MediaPortPtr = std::shared_ptr<MediaPort>;

using NodeId = std::string;

class MediaNode {
public:
    MediaNode(std::string name) : MediaNode(generate_uuid(), name) {}
    MediaNode() : MediaNode("") { name = id_; }
    virtual ~MediaNode() {}

    NodeId      id()    const { return id_; }
    std::string name()  const { return name_; }

    MediaPortPtr at(PortId id) {
        auto iter = ports_.find(id);
        return iter == ports_.end() ? nullptr : iter->second();
    }

private:
    MediaNode(NodeId id, std::string name) : id_(id), name_(name) {}

protected:
    void AddPort(MediaPortPtr port) { ports_[port->id()] = port; }
    void RemovePort(PortId id)      { ports_.erase(id); }

protected:
    NodeId id_;
    std::string name_;
    std::unorder_map<PortId, MediaPortPtr> ports_;
};

using MediaNodePtr = std::shared_ptr<MediaNode>;

class MediaGraph : public MediaNode {
public:
    MediaNodePtr at(NodeId id) {
        auto iter = nodes_.find(id);
        return iter == nodes_.end() ? nullptr : iter->second();
    }

    void AddNode(MediaNodePtr node) { nodes_[node->id()] = node; }
    void RemoveNode(NodeId id)      { nodes_.erase(id); }

protected:
    std::unorder_map<NodeId, MediaNodePtr> nodes_;
};

} // namespace iris::media_graph