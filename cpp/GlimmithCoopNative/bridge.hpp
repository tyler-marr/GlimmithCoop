#pragma once
// Test bridge: a named pipe (\\.\pipe\GlimmithCoopTest) that accepts one text command per
// connection and replies with one line of JSON. Commands run on the game thread.
// Client: tools/gcoop.ps1. Only for development; not part of normal play.

#include <atomic>
#include <deque>
#include <functional>
#include <future>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace gcoop
{
    // Work queued from other threads and run on the game thread (drained from a ProcessEvent hook).
    class GameThreadQueue
    {
      public:
        void post(std::function<void()> fn);
        void drain();

      private:
        std::mutex m_mutex;
        std::deque<std::function<void()>> m_items;
    };

    using CommandHandler = std::function<std::string(const std::vector<std::string>& args)>;

    // Set (GCOOP_TEST=<name>) in a separate test copy of the game started by tools\sandbox.ps1: its
    // bridge gets its own pipe and the mod stays off Steam. Empty in normal play.
    std::string test_copy_name();

    class TestBridge
    {
      public:
        explicit TestBridge(GameThreadQueue& queue) : m_queue(queue) {}
        ~TestBridge();

        void add(const std::string& name, const std::string& help, CommandHandler handler);
        void start();
        void stop();

      private:
        void serve();
        std::string dispatch(const std::string& line);

        struct Entry
        {
            std::string help;
            CommandHandler handler;
        };

        GameThreadQueue& m_queue;
        std::map<std::string, Entry> m_commands;
        std::thread m_thread;
        std::atomic<bool> m_running{false};
    };

    // Small JSON helpers (enough for flat objects and int arrays).
    std::string json_escape(const std::string& s);
    std::string json_str(const std::string& s);
    template<typename T>
    std::string json_array(const std::vector<T>& v)
    {
        std::string out = "[";
        for (size_t i = 0; i < v.size(); ++i)
        {
            if (i) out += ",";
            out += std::to_string(v[i]);
        }
        return out + "]";
    }
    std::string json_error(const std::string& message);
} // namespace gcoop
