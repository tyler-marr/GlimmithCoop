// Local TCP transport (development/testing). Non-blocking sockets polled from the game thread.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <WinSock2.h>
#include <WS2tcpip.h>
#include <Windows.h>

#include "net.hpp"

#include <map>

#pragma comment(lib, "Ws2_32.lib")

namespace net
{
    namespace
    {
        bool winsock_up()
        {
            static bool ok = [] {
                WSADATA d{};
                return WSAStartup(MAKEWORD(2, 2), &d) == 0;
            }();
            return ok;
        }

        void set_nonblocking(SOCKET s)
        {
            u_long on = 1;
            ioctlsocket(s, FIONBIO, &on);
            BOOL nodelay = TRUE;
            setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
        }

        struct Conn
        {
            SOCKET sock{INVALID_SOCKET};
            std::string inbuf;
            std::string outbuf;
        };

        // Reads available bytes; splits complete lines into events. Returns false if closed.
        bool pump_conn(Conn& c, int peer, std::vector<Event>& out)
        {
            char buf[4096];
            for (;;)
            {
                const int n = recv(c.sock, buf, sizeof(buf), 0);
                if (n > 0)
                {
                    c.inbuf.append(buf, n);
                    continue;
                }
                if (n == 0) return false;
                if (WSAGetLastError() == WSAEWOULDBLOCK) break;
                return false;
            }
            size_t pos;
            while ((pos = c.inbuf.find('\n')) != std::string::npos)
            {
                std::string line = c.inbuf.substr(0, pos);
                c.inbuf.erase(0, pos + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (!line.empty()) out.push_back({Event::Kind::Line, peer, std::move(line)});
            }
            // Flush pending output.
            while (!c.outbuf.empty())
            {
                const int n = ::send(c.sock, c.outbuf.data(), static_cast<int>(c.outbuf.size()), 0);
                if (n > 0) c.outbuf.erase(0, n);
                else if (WSAGetLastError() == WSAEWOULDBLOCK) break;
                else return false;
            }
            return true;
        }

        void queue_send(Conn& c, const std::string& line)
        {
            c.outbuf += line;
            c.outbuf += '\n';
            while (!c.outbuf.empty())
            {
                const int n = ::send(c.sock, c.outbuf.data(), static_cast<int>(c.outbuf.size()), 0);
                if (n > 0) c.outbuf.erase(0, n);
                else break; // would block or error: retried on next poll
            }
        }

        class TcpHost : public Transport
        {
          public:
            TcpHost(SOCKET listener, uint16_t port) : m_listener(listener), m_port(port) {}
            ~TcpHost() override { close(); }
            bool is_host() const override { return true; }

            void send(int peer, const std::string& line) override
            {
                auto it = m_conns.find(peer);
                if (it != m_conns.end()) queue_send(it->second, line);
            }

            void poll(std::vector<Event>& out) override
            {
                if (m_listener == INVALID_SOCKET) return;
                for (;;)
                {
                    SOCKET s = accept(m_listener, nullptr, nullptr);
                    if (s == INVALID_SOCKET) break;
                    set_nonblocking(s);
                    const int id = m_next_id++;
                    m_conns[id].sock = s;
                    out.push_back({Event::Kind::Connected, id, {}});
                }
                for (auto it = m_conns.begin(); it != m_conns.end();)
                {
                    if (!pump_conn(it->second, it->first, out))
                    {
                        closesocket(it->second.sock);
                        out.push_back({Event::Kind::Disconnected, it->first, {}});
                        it = m_conns.erase(it);
                    }
                    else
                    {
                        ++it;
                    }
                }
            }

            void close() override
            {
                for (auto& [id, c] : m_conns) closesocket(c.sock);
                m_conns.clear();
                if (m_listener != INVALID_SOCKET) closesocket(m_listener);
                m_listener = INVALID_SOCKET;
            }

            std::string describe() const override
            {
                return "tcp host 127.0.0.1:" + std::to_string(m_port) + " (" + std::to_string(m_conns.size()) + " connected)";
            }

          private:
            SOCKET m_listener;
            uint16_t m_port;
            std::map<int, Conn> m_conns;
            int m_next_id{1};
        };

        class TcpClient : public Transport
        {
          public:
            TcpClient(SOCKET s, std::string where) : m_where(std::move(where)) { m_conn.sock = s; }
            ~TcpClient() override { close(); }
            bool is_host() const override { return false; }

            void send(int, const std::string& line) override
            {
                if (m_conn.sock != INVALID_SOCKET) queue_send(m_conn, line);
            }

            void poll(std::vector<Event>& out) override
            {
                if (m_conn.sock == INVALID_SOCKET) return;
                if (!m_announced)
                {
                    m_announced = true;
                    out.push_back({Event::Kind::Connected, 0, {}});
                }
                if (!pump_conn(m_conn, 0, out))
                {
                    closesocket(m_conn.sock);
                    m_conn.sock = INVALID_SOCKET;
                    out.push_back({Event::Kind::Disconnected, 0, {}});
                }
            }

            void close() override
            {
                if (m_conn.sock != INVALID_SOCKET) closesocket(m_conn.sock);
                m_conn.sock = INVALID_SOCKET;
            }

            std::string describe() const override
            {
                return "tcp client -> " + m_where + (m_conn.sock == INVALID_SOCKET ? " (closed)" : "");
            }

          private:
            Conn m_conn;
            std::string m_where;
            bool m_announced{false};
        };
    } // namespace

    std::unique_ptr<Transport> tcp_host(uint16_t port, std::string& error)
    {
        if (!winsock_up())
        {
            error = "WSAStartup failed";
            return nullptr;
        }
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET)
        {
            error = "socket() failed";
            return nullptr;
        }
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || listen(s, 4) != 0)
        {
            error = "bind/listen failed on 127.0.0.1:" + std::to_string(port) + " (WSA " + std::to_string(WSAGetLastError()) + ")";
            closesocket(s);
            return nullptr;
        }
        set_nonblocking(s);
        return std::make_unique<TcpHost>(s, port);
    }

    std::unique_ptr<Transport> tcp_join(const std::string& host, uint16_t port, std::string& error)
    {
        if (!winsock_up())
        {
            error = "WSAStartup failed";
            return nullptr;
        }
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        if (inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1)
        {
            error = "bad address " + host;
            closesocket(s);
            return nullptr;
        }
        // Blocking connect (local only, fast), then switch to non-blocking.
        if (connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0)
        {
            error = "connect to " + host + ":" + std::to_string(port) + " failed (WSA " + std::to_string(WSAGetLastError()) + ")";
            closesocket(s);
            return nullptr;
        }
        set_nonblocking(s);
        return std::make_unique<TcpClient>(s, host + ":" + std::to_string(port));
    }
} // namespace net
