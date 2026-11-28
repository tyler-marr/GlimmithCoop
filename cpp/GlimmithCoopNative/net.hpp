#pragma once
// Transports for the co-op session: move text lines between players.
// Peer ids: on a host transport, each connected client gets an id >= 1; on a client transport,
// the host is peer 0. All methods are called from the game thread.

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace net
{
    struct Event
    {
        enum class Kind { Connected, Disconnected, Line } kind;
        int peer{};
        std::string line;
    };

    class Transport
    {
      public:
        virtual ~Transport() = default;
        virtual bool is_host() const = 0;
        virtual void send(int peer, const std::string& line) = 0;
        virtual void poll(std::vector<Event>& out) = 0;
        virtual void close() = 0;
        virtual std::string describe() const = 0;
    };

    // Local TCP transport for development and the fake-player test tool (127.0.0.1 only).
    std::unique_ptr<Transport> tcp_host(uint16_t port, std::string& error);
    std::unique_ptr<Transport> tcp_join(const std::string& host, uint16_t port, std::string& error);
} // namespace net
