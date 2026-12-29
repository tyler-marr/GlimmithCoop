#define NOMINMAX
#include <Windows.h>

#include "bridge.hpp"

#include <chrono>
#include <filesystem>
#include <sstream>

namespace gcoop
{
    void GameThreadQueue::post(std::function<void()> fn)
    {
        std::lock_guard lock(m_mutex);
        m_items.push_back(std::move(fn));
    }

    void GameThreadQueue::drain()
    {
        std::deque<std::function<void()>> items;
        {
            std::lock_guard lock(m_mutex);
            if (m_items.empty()) return;
            items.swap(m_items);
        }
        for (auto& fn : items) fn();
    }

    std::string json_escape(const std::string& s)
    {
        std::string out;
        out.reserve(s.size());
        for (char c : s)
        {
            switch (c)
            {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20)
                {
                    char buf[8];
                    snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                }
                else
                {
                    out += c;
                }
            }
        }
        return out;
    }

    std::string json_str(const std::string& s)
    {
        return "\"" + json_escape(s) + "\"";
    }

    std::string json_error(const std::string& message)
    {
        return "{\"ok\":false,\"error\":" + json_str(message) + "}";
    }

    TestBridge::~TestBridge()
    {
        stop();
    }

    void TestBridge::add(const std::string& name, const std::string& help, CommandHandler handler)
    {
        m_commands[name] = Entry{help, std::move(handler)};
    }

    std::string test_copy_name()
    {
        char buf[32]{};
        const DWORD n = GetEnvironmentVariableA("GCOOP_TEST", buf, sizeof(buf));
        return n > 0 && n < sizeof(buf) ? std::string(buf, n) : std::string();
    }

    static std::wstring pipe_name()
    {
        const std::string copy = test_copy_name();
        std::wstring s = L"\\\\.\\pipe\\GlimmithCoopTest";
        if (!copy.empty()) s += L"-" + std::wstring(copy.begin(), copy.end());
        return s;
    }

    // The bridge can do anything to the game, so players never get it: it needs a test copy
    // (GCOOP_TEST) or the file test-bridge.txt in the mod's folder, which deploy.ps1 creates.
    static bool bridge_allowed()
    {
        if (!test_copy_name().empty()) return true;
        HMODULE self{};
        wchar_t path[MAX_PATH * 2]{};
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                reinterpret_cast<LPCWSTR>(&bridge_allowed), &self) ||
            !GetModuleFileNameW(self, path, static_cast<DWORD>(std::size(path))))
            return false;
        std::error_code ec;
        return std::filesystem::exists(std::filesystem::path(path).parent_path().parent_path() / L"test-bridge.txt", ec);
    }

    void TestBridge::start()
    {
        if (!bridge_allowed()) return;
        if (m_running.exchange(true)) return;
        m_thread = std::thread([this] { serve(); });
    }

    void TestBridge::stop()
    {
        if (!m_running.exchange(false)) return;
        // Unblock ConnectNamedPipe by connecting once ourselves.
        HANDLE h = CreateFileW(pipe_name().c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        if (m_thread.joinable()) m_thread.join();
    }

    void TestBridge::serve()
    {
        while (m_running)
        {
            HANDLE pipe = CreateNamedPipeW(pipe_name().c_str(), PIPE_ACCESS_DUPLEX,
                                           PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 64 * 1024, 64 * 1024, 0, nullptr);
            if (pipe == INVALID_HANDLE_VALUE)
            {
                std::this_thread::sleep_for(std::chrono::seconds(1));
                continue;
            }
            const BOOL connected = ConnectNamedPipe(pipe, nullptr) ? TRUE : (GetLastError() == ERROR_PIPE_CONNECTED);
            if (connected && m_running)
            {
                std::string line;
                char buf[1024];
                DWORD read = 0;
                while (line.find('\n') == std::string::npos && ReadFile(pipe, buf, sizeof(buf), &read, nullptr) && read > 0)
                {
                    line.append(buf, read);
                }
                while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
                std::string reply = line.empty() ? json_error("empty command") : dispatch(line);
                reply += "\n";
                DWORD written = 0;
                WriteFile(pipe, reply.data(), static_cast<DWORD>(reply.size()), &written, nullptr);
                FlushFileBuffers(pipe);
            }
            DisconnectNamedPipe(pipe);
            CloseHandle(pipe);
        }
    }

    std::string TestBridge::dispatch(const std::string& line)
    {
        // Split on whitespace; "double quotes" group words into one argument.
        std::vector<std::string> args;
        {
            std::string cur;
            bool in_quotes = false, have = false;
            for (char c : line)
            {
                if (c == '"')
                {
                    in_quotes = !in_quotes;
                    have = true;
                }
                else if (!in_quotes && (c == ' ' || c == '\t'))
                {
                    if (have) args.push_back(cur);
                    cur.clear();
                    have = false;
                }
                else
                {
                    cur += c;
                    have = true;
                }
            }
            if (have) args.push_back(cur);
        }
        if (args.empty()) return json_error("empty command");

        const std::string name = args.front();
        args.erase(args.begin());

        if (name == "help")
        {
            std::string out = "{\"ok\":true,\"commands\":{";
            bool first = true;
            for (const auto& [n, e] : m_commands)
            {
                if (!first) out += ",";
                first = false;
                out += json_str(n) + ":" + json_str(e.help);
            }
            return out + "}}";
        }

        auto it = m_commands.find(name);
        if (it == m_commands.end()) return json_error("unknown command '" + name + "' (try help)");

        // Run on the game thread and wait for the answer.
        auto promise = std::make_shared<std::promise<std::string>>();
        auto future = promise->get_future();
        CommandHandler handler = it->second.handler;
        m_queue.post([promise, handler, args] {
            try
            {
                promise->set_value(handler(args));
            }
            catch (const std::exception& e)
            {
                promise->set_value(json_error(std::string("exception: ") + e.what()));
            }
        });
        if (future.wait_for(std::chrono::seconds(10)) != std::future_status::ready)
        {
            return json_error("timed out waiting for the game thread (is the game paused or loading?)");
        }
        return future.get();
    }
} // namespace gcoop
