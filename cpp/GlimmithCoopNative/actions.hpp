#pragma once
// Puzzle actions: what one player does on a board, in a form that can be sent to other players
// and replayed through the game's own input code.
//
// Text form (one line per action), used by the test bridge and the first network protocol:
//   G <mode> <color> <button> <x,y> <x,y> ...
//                                      pointer gesture: press at first point, input frame per
//                                      point, release at last point (grid space);
//                                      button 1 = left, 0 = right (right-drag in Drawing erases)
//   UNDO | REDO | RESTART | CLEARNOTES

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <mutex>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace actions
{
    struct Action
    {
        enum class Kind { Gesture, Undo, Redo, Restart, ClearNotes } kind{Kind::Gesture};
        uint8_t mode{};
        int32_t color{};
        uint8_t left{1};
        std::vector<std::pair<float, float>> points;
        // Shared undo-history length right after the action was applied locally (-1 unknown).
        // Not sent over the network; the session uses it to know how far to roll back.
        int32_t depth_after{-1};

        std::string to_text() const
        {
            switch (kind)
            {
            case Kind::Undo: return "UNDO";
            case Kind::Redo: return "REDO";
            case Kind::Restart: return "RESTART";
            case Kind::ClearNotes: return "CLEARNOTES";
            case Kind::Gesture: break;
            }
            std::string s = "G " + std::to_string(mode) + " " + std::to_string(color) + " " + std::to_string(left);
            char buf[48];
            for (const auto& [x, y] : points)
            {
                snprintf(buf, sizeof(buf), " %.3f,%.3f", x, y);
                s += buf;
            }
            return s;
        }

        static bool from_text(const std::string& line, Action& out)
        {
            std::istringstream in(line);
            std::string head;
            in >> head;
            out = Action{};
            if (head == "UNDO") { out.kind = Kind::Undo; return true; }
            if (head == "REDO") { out.kind = Kind::Redo; return true; }
            if (head == "RESTART") { out.kind = Kind::Restart; return true; }
            if (head == "CLEARNOTES") { out.kind = Kind::ClearNotes; return true; }
            if (head != "G") return false;
            int mode = 0, left = 1;
            if (!(in >> mode >> out.color >> left)) return false;
            out.mode = static_cast<uint8_t>(mode);
            out.left = static_cast<uint8_t>(left != 0);
            for (std::string pt; in >> pt;)
            {
                float x, y;
                if (sscanf_s(pt.c_str(), "%f,%f", &x, &y) != 2) return false;
                out.points.emplace_back(x, y);
            }
            return !out.points.empty();
        }
    };

    // Records the local player's actions. Game thread writes; any thread may drain.
    class Recorder
    {
      public:
        // Called from the hooked press handler (local input only).
        void begin_gesture(void* widget, uint8_t mode, int32_t color, uint8_t left, float x, float y)
        {
            m_widget = widget;
            m_current = Action{};
            m_current.kind = Action::Kind::Gesture;
            m_current.mode = mode;
            m_current.color = color;
            m_current.left = left;
            m_current.points.emplace_back(x, y);
            m_active = true;
        }

        // Called after each cursor update while a gesture is active.
        void add_point(void* widget, float x, float y)
        {
            if (!m_active || widget != m_widget) return;
            const auto& [lx, ly] = m_current.points.back();
            if (std::abs(lx - x) < 0.01f && std::abs(ly - y) < 0.01f) return;
            if (m_current.points.size() < 4096) m_current.points.emplace_back(x, y);
        }

        void end_gesture(void* widget, float x, float y, int32_t depth_after)
        {
            if (!m_active || widget != m_widget) return;
            add_point(widget, x, y);
            m_active = false;
            m_current.depth_after = depth_after;
            push(std::move(m_current));
        }

        void push(Action a)
        {
            std::lock_guard lock(m_mutex);
            m_outbox.push_back(std::move(a));
            if (m_outbox.size() > 1000) m_outbox.pop_front();
        }

        std::vector<Action> drain()
        {
            std::lock_guard lock(m_mutex);
            std::vector<Action> out(m_outbox.begin(), m_outbox.end());
            m_outbox.clear();
            return out;
        }

        bool active() const { return m_active; }

      private:
        std::mutex m_mutex;
        std::deque<Action> m_outbox;
        Action m_current;
        void* m_widget{};
        bool m_active{false};
    };
} // namespace actions
