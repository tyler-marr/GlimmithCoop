#pragma once
// Puzzle actions: what one player does on a board, in a form that can be sent to other players
// and replayed through the game's own input code.
//
// Text form (one line per action), used by the test bridge and the first network protocol:
//   G <mode> <color> <button> [s<seed>] <x,y> <x,y> ...
//                                      pointer gesture: press at first point, input frame per
//                                      point, release at last point (grid space);
//                                      button 1 = left, 0 = right (right-drag in Drawing erases)
//   UNDO | REDO | RESTART | CLEARNOTES
//   OUTLINE <cell x> <cell y>          middle click / OutlineRegion: border around the shape
//   FILL <color> <x,y>                 FloodPaint at the cursor
//   PALETTE <c,c,...|->                the colour wheel's colours (auto colour picks from them)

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
        enum class Kind { Gesture, Undo, Redo, Restart, ClearNotes, Outline, Fill, Palette } kind{Kind::Gesture};
        std::vector<int32_t> palette; // Palette: the colours in the colour wheel, sorted
        // The grid's colour-picking state (UPuzzleGrid +0x28, a float stepped by a constant on every
        // auto colour pick) before a gesture / OUTLINE / FILL. Each machine's differs, so actions
        // carry the local player's and replays set it first: same picks everywhere. Sent as s<hex>.
        bool has_seed{false};
        uint32_t seed{0};

        std::string seed_text() const
        {
            if (!has_seed) return {};
            char buf[16];
            snprintf(buf, sizeof(buf), " s%08x", seed);
            return buf;
        }

        static bool parse_seed(const std::string& tok, Action& out)
        {
            if (tok.size() != 9 || tok[0] != 's') return false;
            try { out.seed = static_cast<uint32_t>(std::stoul(tok.substr(1), nullptr, 16)); }
            catch (...) { return false; }
            out.has_seed = true;
            return true;
        }
        uint8_t mode{};
        int32_t color{};
        uint8_t left{1};
        std::vector<std::pair<float, float>> points; // Fill: one point, the cursor
        int32_t cell_x{}, cell_y{};                  // Outline: the cell clicked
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
            case Kind::Outline: return "OUTLINE " + std::to_string(cell_x) + " " + std::to_string(cell_y) + seed_text();
            case Kind::Fill:
            {
                char buf[64];
                const auto [fx, fy] = points.empty() ? std::pair<float, float>{0, 0} : points.front();
                snprintf(buf, sizeof(buf), "FILL %d %.3f,%.3f", color, fx, fy);
                return buf + seed_text();
            }
            case Kind::Palette:
            {
                std::string s = "PALETTE ";
                if (palette.empty()) return s + "-";
                for (size_t i = 0; i < palette.size(); ++i) s += (i ? "," : "") + std::to_string(palette[i]);
                return s;
            }
            case Kind::Gesture: break;
            }
            std::string s = "G " + std::to_string(mode) + " " + std::to_string(color) + " " + std::to_string(left);
            s += seed_text();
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
            if (head == "OUTLINE")
            {
                out.kind = Kind::Outline;
                if (!(in >> out.cell_x >> out.cell_y)) return false;
                if (std::string tok; in >> tok) return parse_seed(tok, out);
                return true;
            }
            if (head == "PALETTE")
            {
                out.kind = Kind::Palette;
                std::string list;
                if (!(in >> list)) return false;
                if (list == "-") return true;
                std::istringstream items(list);
                for (std::string item; std::getline(items, item, ',');)
                {
                    try { out.palette.push_back(std::stoi(item)); }
                    catch (...) { return false; }
                }
                return true;
            }
            if (head == "FILL")
            {
                out.kind = Kind::Fill;
                std::string pt;
                float x, y;
                if (!(in >> out.color >> pt) || sscanf_s(pt.c_str(), "%f,%f", &x, &y) != 2) return false;
                out.points.emplace_back(x, y);
                if (std::string tok; in >> tok) return parse_seed(tok, out);
                return true;
            }
            if (head != "G") return false;
            int mode = 0, left = 1;
            if (!(in >> mode >> out.color >> left)) return false;
            out.mode = static_cast<uint8_t>(mode);
            out.left = static_cast<uint8_t>(left != 0);
            for (std::string pt; in >> pt;)
            {
                if (pt[0] == 's' && out.points.empty())
                {
                    if (!parse_seed(pt, out)) return false;
                    continue;
                }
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
        void begin_gesture(void* widget, uint8_t mode, int32_t color, uint8_t left, float x, float y, uint32_t seed)
        {
            m_widget = widget;
            m_current = Action{};
            m_current.kind = Action::Kind::Gesture;
            m_current.mode = mode;
            m_current.color = color;
            m_current.has_seed = true;
            m_current.seed = seed;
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
