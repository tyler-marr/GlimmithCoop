#include "session.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <sstream>

namespace session
{
    namespace
    {
        std::string sanitize_name(std::string n)
        {
            for (char& c : n)
                if (c == ' ' || c == ',' || c == ':' || c < 0x20) c = '_';
            return n.empty() ? "player" : n;
        }

        std::string json_escape(const std::string& s)
        {
            std::string o;
            for (char c : s)
            {
                if (c == '"' || c == '\\') o += '\\';
                if (static_cast<unsigned char>(c) >= 0x20) o += c;
            }
            return o;
        }

        std::string hex64(uint64_t v)
        {
            char buf[24];
            snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(v));
            return buf;
        }

        // What changed between two snapshots, as "<offset>:<bytes>,..." in hex; "-" if nothing did.
        std::string board_changes(const std::vector<uint8_t>& from, const std::vector<uint8_t>& to)
        {
            if (from.size() != to.size()) return "?";
            static const char* digits = "0123456789abcdef";
            std::string s;
            char head[16];
            for (size_t i = 0; i < to.size();)
            {
                if (from[i] == to[i]) { ++i; continue; }
                snprintf(head, sizeof(head), "%s%zx:", s.empty() ? "" : ",", i);
                s += head;
                // Runs continue over up to 3 equal bytes: shorter than starting another.
                size_t end = i + 1;
                for (size_t k = end; k < to.size() && k < end + 4; ++k)
                    if (from[k] != to[k]) end = k + 1;
                for (; i < end; ++i)
                {
                    s += digits[to[i] >> 4];
                    s += digits[to[i] & 15];
                }
            }
            return s.empty() ? "-" : s;
        }

        bool apply_changes(std::vector<uint8_t>& board, const std::string& changes)
        {
            if (changes == "-") return true;
            auto hex = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; };
            std::istringstream in(changes);
            for (std::string run; std::getline(in, run, ',');)
            {
                const auto colon = run.find(':');
                if (colon == std::string::npos || colon == 0 || colon > 7 || (run.size() - colon - 1) % 2) return false;
                size_t at = 0;
                for (size_t i = 0; i < colon; ++i)
                {
                    if (hex(run[i]) < 0) return false;
                    at = at * 16 + hex(run[i]);
                }
                for (size_t i = colon + 1; i < run.size(); i += 2, ++at)
                {
                    // The first 16 bytes are the array sizes: never changed by a move.
                    if (at < 16 || at >= board.size() || hex(run[i]) < 0 || hex(run[i + 1]) < 0) return false;
                    board[at] = static_cast<uint8_t>(hex(run[i]) * 16 + hex(run[i + 1]));
                }
            }
            return true;
        }

        // The part players see: borders and colours. The region ids after them are only labels and
        // can differ between equal boards.
        size_t visible_size(const std::vector<uint8_t>& snap)
        {
            if (snap.size() < 16) return snap.size();
            int32_t n[4];
            std::memcpy(n, snap.data(), sizeof(n));
            const size_t size = 16 + static_cast<size_t>(n[0]) + static_cast<size_t>(n[1]) + 4 * static_cast<size_t>(n[2]);
            return (std::min)(size, snap.size());
        }

        bool waits_for_host(const actions::Action& a)
        {
            return a.kind == actions::Action::Kind::Undo || a.kind == actions::Action::Kind::Redo;
        }

        constexpr uint64_t kOpenRetryMs = 3000;
        constexpr uint64_t kOpenGiveUpMs = 30000;
        constexpr uint64_t kSettleMs = 1000;
    } // namespace

    void Session::note(const std::string& msg)
    {
        m_log.push_back(msg);
        if (m_log.size() > 100) m_log.pop_front();
        if (m_game.log) m_game.log(msg);
    }

    void Session::notice(const std::string& msg)
    {
        note(msg);
        if (m_game.notice) m_game.notice(msg);
    }

    void Session::end(const std::string& why)
    {
        notice(why);
        m_ending = true; // tick() hands over to the mod once this message is handled
    }

    void Session::host(std::unique_ptr<net::Transport> t)
    {
        leave();
        m_transport = std::move(t);
        m_my_id = 0;
        m_seq = 0;
        m_epoch = 1;
        m_players = {{0, sanitize_name(m_name)}};
        m_hash_at.clear();
        m_stats = {};
        m_done.clear();
        m_done_raw.clear();
        m_done_sent = false;
        send_my_done();
        m_host_puzzle = m_game.current_puzzle();
        if (!m_host_puzzle.empty()) m_game.set_undo_floor(true);
        m_walls.clear();
        m_sent_board = m_host_puzzle.empty() ? std::vector<uint8_t>{} : m_game.board();
        note("hosting: " + m_transport->describe());
    }

    void Session::join(std::unique_ptr<net::Transport> t)
    {
        leave();
        m_transport = std::move(t);
        m_my_id = -1; // until WELCOME
        m_seq = 0;
        m_epoch = 0;
        m_pending.clear();
        m_buffer.clear();
        m_follow = Follow::Idle;
        m_target_puzzle.clear();
        m_wait_map = false;
        m_close_wanted = false;
        m_next_cseq = 1;
        m_hash_sent_seq = 0;
        m_depth_mark = 0;
        m_stats = {};
        m_done.clear();
        m_done_raw.clear();
        m_done_sent = false;
        m_host_version.clear();
        m_ending = false;
        m_hello_sent = m_game.now_ms();
        m_transport->send(0, "HELLO " + std::to_string(kProtocol) + " " + sanitize_name(m_name) + " " + kModVersion);
        note("joining: " + m_transport->describe());
    }

    void Session::leave()
    {
        if (!m_transport) return;
        broadcast("BYE");
        m_transport->close();
        m_transport.reset();
        m_players.clear();
        m_cursors.clear();
        m_done.clear();
        m_done_raw.clear();
        m_pending.clear();
        m_buffer.clear();
        m_follow = Follow::Idle;
        m_game.set_undo_floor(false);
        note("left session");
    }

    void Session::broadcast(const std::string& line)
    {
        if (!m_transport) return;
        if (!m_transport->is_host())
        {
            m_transport->send(0, line);
            return;
        }
        for (const auto& [id, name] : m_players)
            if (id != 0) m_transport->send(id, line);
    }

    void Session::send_players()
    {
        std::string s = "PLAYERS ";
        bool first = true;
        for (const auto& [id, name] : m_players)
        {
            if (!first) s += ",";
            first = false;
            s += std::to_string(id) + ":" + name;
        }
        broadcast(s);
    }

    // ---------------- host ----------------

    void Session::host_send_enter(int peer)
    {
        if (m_host_puzzle.empty() || !m_game.in_puzzle()) return;
        const std::string line = "ENTER " + std::to_string(m_epoch) + " " + std::to_string(m_seq) + " " + m_host_puzzle + " " +
                                 m_game.snapshot() + " " + std::to_string(m_game.depth());
        if (peer < 0) broadcast(line);
        else m_transport->send(peer, line);
    }

    void Session::host_order(int player_id, int cseq, const actions::Action& a, bool apply_locally)
    {
        if (m_host_puzzle.empty() || !m_game.in_puzzle())
        {
            note("drop action from player " + std::to_string(player_id) + ": host has no puzzle open");
            return;
        }
        if (apply_locally)
        {
            m_game.apply(a);
            ++m_stats.remote_applied;
        }
        ++m_seq;
        // A hash for every seq, so every guest HASH can be compared (recording once per tick
        // missed most of them when several moves landed in one tick, and drift went unnoticed).
        if (!m_skip_hash)
        {
            m_hash_at[m_seq] = m_game.board_hash();
            while (m_hash_at.size() > 256) m_hash_at.erase(m_hash_at.begin());
        }
        // Mid-tick the board already holds later local moves: leave them to the next BOARD.
        std::string changes = "?";
        const int32_t depth = !apply_locally && a.depth_after >= 0 ? a.depth_after : m_game.depth();
        if (!m_skip_hash)
        {
            auto now = m_game.board();
            changes = board_changes(m_sent_board, now);
            m_sent_board = std::move(now);
        }
        broadcast("BOARD " + std::to_string(m_epoch) + " " + std::to_string(m_seq) + " " + std::to_string(depth) + " " + changes);
        const std::string text = a.to_text();
        if (m_game.log) m_game.log("order " + std::to_string(m_epoch) + "/" + std::to_string(m_seq) + " p" + std::to_string(player_id) + " " + text.substr(0, 120));
        broadcast("ORDER " + std::to_string(m_epoch) + " " + std::to_string(m_seq) + " " + std::to_string(player_id) + " " +
                  std::to_string(cseq) + " " + text);
    }

    void Session::on_local_enter(const std::string& puzzle)
    {
        m_last_transition = m_game.now_ms();
        if (!m_transport) return;
        if (m_transport->is_host())
        {
            ++m_epoch;
            m_seq = 0;
            m_hash_at.clear();
            m_deferred_submits.clear();
            m_host_puzzle = puzzle;
            m_game.set_undo_floor(true);
            m_sent_board = m_game.board();
            host_send_enter(-1);
            note("host opened " + puzzle + " (epoch " + std::to_string(m_epoch) + ")");
            return;
        }
        // A client that wandered off and opened the host's puzzle again asks to resync.
        if (m_follow == Follow::Idle && !m_target_puzzle.empty() && puzzle == m_target_puzzle) m_transport->send(0, "SYNC");
    }

    void Session::on_local_exit()
    {
        m_last_transition = m_game.now_ms();
        if (!m_transport) return;
        if (m_transport->is_host())
        {
            if (m_host_puzzle.empty()) return;
            m_host_puzzle.clear();
            m_game.set_undo_floor(false);
            broadcast("EXIT " + std::to_string(m_epoch));
            note("host closed the puzzle");
            return;
        }
        if (m_follow == Follow::Synced)
        {
            // The client left the host's puzzle on their own: stop applying moves until they
            // come back (on_local_enter sends SYNC) or the host opens another puzzle.
            m_follow = Follow::Idle;
            m_pending.clear();
            m_game.set_undo_floor(false);
            note("left the host's puzzle; moves paused until you rejoin it");
        }
    }

    // ---------------- client ----------------

    void Session::client_on_order(int seq, int player_id, int cseq, const actions::Action& a)
    {
        if (m_game.log)
            m_game.log("order " + std::to_string(m_epoch) + "/" + std::to_string(seq) + " p" + std::to_string(player_id) + " " +
                       (player_id == m_my_id ? std::string("(mine, cseq ") + std::to_string(cseq) + ")" : a.to_text().substr(0, 120)) +
                       " pending=" + std::to_string(m_pending.size()) + " depth=" + std::to_string(m_game.depth()));
        if (seq != m_seq + 1) note("warning: sequence gap " + std::to_string(m_seq) + " -> " + std::to_string(seq));
        m_seq = seq;

        // The host's own result of this move, if it sent one (0.9.9 and later).
        HostBoard host{-1, "?"};
        const auto board = m_boards.find(seq);
        const bool has_board = board != m_boards.end();
        if (has_board) host = std::move(board->second);
        m_boards.erase(m_boards.begin(), m_boards.upper_bound(seq));
        const bool was_exact = m_host_board_exact;
        auto take_host_board = [&] {
            m_host_board_exact = has_board && host.changes != "?" && apply_changes(m_host_board, host.changes);
        };

        const bool in_order = player_id == m_my_id && !m_pending.empty() && m_pending.front().cseq == cseq;
        if (in_order && waits_for_host(a)) m_pending.pop_front(); // not done here yet: do it now, below
        else if (player_id == m_my_id)
        {
            if (in_order)
            {
                const Pending mine = m_pending.front();
                m_pending.pop_front();
                take_host_board();
                if (has_board)
                {
                    int32_t ours = mine.depth;
                    if (m_pending.empty())
                    {
                        match_board();
                        ours = m_depth_mark = m_game.depth();
                    }
                    map_depth(host.depth, ours);
                }
            }
            else
            {
                note("desync: confirmation for cseq " + std::to_string(cseq) + " not at head of pending");
                ++m_stats.desyncs;
                take_host_board();
                if (m_pending.empty()) match_board();
            }
            return;
        }

        auto apply_remote = [&] {
            if (has_board && a.kind == actions::Action::Kind::Undo) step_to(our_depth_for(host.depth));
            else m_game.apply(a);
            ++m_stats.remote_applied;
            take_host_board();
            match_board();
            if (has_board) map_depth(host.depth, m_game.depth());
        };

        if (m_pending.empty())
        {
            apply_remote();
            m_depth_mark = m_game.depth();
            return;
        }

        // Rollback: take back our unconfirmed actions (newest first), apply the remote action,
        // then re-apply ours, re-measuring each one's undo-history delta.
        ++m_stats.rollbacks;
        for (auto it = m_pending.rbegin(); it != m_pending.rend(); ++it)
            if (it->delta != 0) m_game.step_history(it->delta);
        if (was_exact) match_board(); // the move must start from the board the host had
        apply_remote();
        for (auto& p : m_pending)
        {
            const int32_t before = m_game.depth();
            if (!waits_for_host(p.action)) m_game.apply(p.action);
            p.depth = m_game.depth();
            p.delta = p.depth - before;
        }
        m_depth_mark = m_game.depth();
        note("rollback: remote seq " + std::to_string(seq) + " ordered before " + std::to_string(m_pending.size()) +
             " pending action(s)");
    }

    void Session::match_board()
    {
        if (!m_host_board_exact) return;
        const auto now = m_game.board();
        const size_t n = visible_size(m_host_board);
        if (now.size() != m_host_board.size() || std::equal(now.begin(), now.begin() + n, m_host_board.begin())) return;
        ++m_stats.corrections;
        if (m_game.log)
        {
            auto shown = now;
            std::copy(m_host_board.begin() + n, m_host_board.end(), shown.begin() + n);
            m_game.log("corrected at seq " + std::to_string(m_seq) + ": " + board_changes(shown, m_host_board).substr(0, 200));
        }
        m_game.set_board(m_host_board);
    }

    void Session::map_depth(int32_t host_depth, int32_t ours)
    {
        // Anything further on was undone and replaced, or is redone from here.
        m_depths.erase(m_depths.lower_bound(host_depth), m_depths.end());
        m_depths[host_depth] = ours;
    }

    int32_t Session::our_depth_for(int32_t host_depth) const
    {
        const auto hi = m_depths.lower_bound(host_depth);
        if (hi != m_depths.end() && hi->first == host_depth) return hi->second;
        // From before we joined: our history has nothing to take back, only the board can follow.
        if (hi == m_depths.begin()) return hi == m_depths.end() ? -1 : hi->second;
        // Inside a move of several history entries.
        const auto lo = std::prev(hi);
        const int32_t inside = lo->second + (host_depth - lo->first);
        return hi == m_depths.end() ? inside : (std::min)(inside, hi->second);
    }

    void Session::step_to(int32_t depth)
    {
        const int32_t now = m_game.depth();
        if (depth >= 0 && now > depth) m_game.step_history(now - depth);
    }

    // Drives a client towards the host's puzzle: close another puzzle, open the target, load.
    void Session::client_follow_tick()
    {
        const uint64_t now = m_game.now_ms();
        if (m_wait_map && m_follow == Follow::Idle && now - m_last_map_check > 1500)
        {
            // The host's puzzle wasn't on our map (still in the main menu or loading, or the other
            // campaign). Once it is, ask for the host's current board. Two looks in a row, so a map
            // that has only just appeared gets time to finish loading.
            m_last_map_check = now;
            const auto on_map = m_game.puzzle_on_map(m_target_puzzle);
            m_wait_loading = on_map != GameApi::OnMap::No;
            m_map_seen = on_map == GameApi::OnMap::Ready ? m_map_seen + 1 : 0;
            if (m_map_seen >= 2)
            {
                m_wait_map = false;
                note("the host's puzzle is on our map now: asking for its board");
                m_transport->send(0, "SYNC");
            }
        }
        const bool settled = now - m_last_transition >= kSettleMs;
        if (m_close_wanted && settled)
        {
            m_close_wanted = false;
            if (!m_game.current_puzzle().empty())
            {
                m_last_transition = now;
                m_game.close_puzzle();
            }
        }
        if (m_follow != Follow::Opening) return;
        const std::string open = m_game.current_puzzle();
        if (open == m_target_puzzle && m_game.in_puzzle())
        {
            client_finish_sync();
            return;
        }
        if (now - m_opening_since > kOpenGiveUpMs)
        {
            m_follow = Follow::Idle;
            note("could not open " + m_target_puzzle);
            notice("Couldn't open the host's puzzle. The host can leave and re-open it to try again.");
            return;
        }
        if (!settled || now - m_last_open_attempt < kOpenRetryMs) return;
        if (!open.empty())
        {
            m_last_transition = now;
            note("closing " + open + " to follow the host");
            m_game.close_puzzle();
        }
        else if (const auto on_map = m_game.puzzle_on_map(m_target_puzzle);
                 on_map != GameApi::OnMap::Ready || !m_game.open_puzzle(m_target_puzzle))
        {
            m_last_open_attempt = now;
            const bool loading = on_map == GameApi::OnMap::Loading;
            note((loading ? "map still loading, waiting to open " : "puzzle not found on this map: ") + m_target_puzzle);
            m_follow = Follow::Idle;
            m_wait_map = true;
            m_wait_loading = on_map != GameApi::OnMap::No;
            m_map_seen = 0;
            m_last_map_check = now;
        }
        else
        {
            m_last_open_attempt = now;
            m_last_transition = now;
        }
    }

    void Session::client_finish_sync()
    {
        if (!m_game.load_snapshot(m_target_snapshot))
        {
            note("could not load the host's board for " + m_target_puzzle + " (grid size differs?)");
            notice("Couldn't load the host's board (different game version?).");
            m_follow = Follow::Idle;
            return;
        }
        m_game.set_undo_floor(true);
        m_pending.clear();
        m_depth_mark = m_game.depth();
        m_host_board = m_game.decode(m_target_snapshot);
        m_host_board_exact = true;
        m_depths.clear();
        if (m_target_depth >= 0) m_depths[m_target_depth] = m_depth_mark;
        m_boards.erase(m_boards.begin(), m_boards.upper_bound(m_target_seq));
        m_seq = m_target_seq;
        m_hash_sent_seq = 0;
        m_follow = Follow::Synced;
        ++m_stats.syncs;
        note("synced to the host's board in " + m_target_puzzle + " at seq " + std::to_string(m_target_seq));
        std::vector<Buffered> buffered;
        buffered.swap(m_buffer);
        for (const auto& b : buffered)
            if (b.seq > m_seq) client_on_order(b.seq, b.player_id, b.cseq, b.action);
    }

    // ---------------- cursors ----------------

    bool Session::shared_board() const
    {
        if (!m_transport) return false;
        if (m_transport->is_host()) return !m_host_puzzle.empty();
        return m_follow == Follow::Synced;
    }

    void Session::send_cursor(const std::string& payload)
    {
        if (!m_transport) return;
        if (m_transport->is_host())
            broadcast("CURS 0 " + std::to_string(m_epoch) + " " + payload);
        else if (m_my_id >= 0)
            m_transport->send(0, "CUR " + std::to_string(m_epoch) + " " + payload);
    }

    void Session::send_view(const std::string& payload)
    {
        if (is_host()) broadcast("VIEW " + payload);
    }

    void Session::send_walls(const std::string& payload)
    {
        if (!is_host()) return;
        m_walls = payload;
        broadcast("WALLS " + payload);
    }

    void Session::store_cursor(int pid, int epoch, const std::string& payload)
    {
        std::istringstream in(payload);
        char kind = 'N';
        in >> kind;
        auto& c = m_cursors[pid];
        const uint64_t now = m_game.now_ms();
        c.updated = now;
        const int prev_epoch = c.epoch;
        c.epoch = epoch;
        if (kind == 'P')
        {
            float x = 0, y = 0;
            int pressed = 0;
            in >> x >> y >> pressed;
            const bool was = c.kind == 'P' && c.pressed;
            if (c.kind != 'P' || prev_epoch != epoch) c.samples.clear(); // another board: don't glide across
            const uint64_t t = c.add_sample(now, x, y, 0);
            if (pressed && !was) c.clear_trail();           // a new press starts a new trail
            if (!pressed && was) c.released_at = now;       // trail fades after release
            if (pressed)
            {
                if (c.trail.empty() || std::abs(c.trail.back().first - x) + std::abs(c.trail.back().second - y) > 0.02f)
                    if (c.trail.size() < 2000)
                    {
                        c.trail.emplace_back(x, y);
                        c.trail_t.push_back(t);
                    }
            }
            c.kind = 'P';
            c.x = x;
            c.y = y;
            c.pressed = pressed != 0;
        }
        else if (kind == 'M')
        {
            if (c.kind != 'M') c.samples.clear();
            in >> c.x >> c.y >> c.z;
            c.add_sample(now, c.x, c.y, c.z);
            c.kind = 'M';
            c.pressed = false;
            c.clear_trail();
        }
        else
        {
            c.kind = 'N';
            c.pressed = false;
            c.clear_trail();
            c.samples.clear();
        }
    }

    uint64_t Session::RemoteCursor::add_sample(uint64_t now, float sx, float sy, float sz)
    {
        constexpr uint64_t kStep = 50; // the sender's rate
        uint64_t t = now;
        if (!samples.empty())
        {
            const Sample last = samples.back();
            if (now > last.t + 3 * kStep)
            {
                // Moving again after a pause: start from where it rested, one step ago, rather
                // than gliding over the whole pause.
                samples.push_back({now - kStep, last.x, last.y, last.z});
            }
            else
            {
                // Messages that arrive bunched together are spread out again (at least 20 ms
                // apart), but never more than 150 ms behind real time.
                t = (std::max)(now, last.t + 20);
                if (t > now + 150) t = now;
                if (t < last.t) samples.clear();
            }
        }
        samples.push_back({t, sx, sy, sz});
        while (samples.size() > 64 || (samples.size() > 2 && samples[1].t + 2000 < now)) samples.pop_front();
        return t;
    }

    bool Session::RemoteCursor::position_at(uint64_t t, float& ox, float& oy, float& oz) const
    {
        if (samples.empty()) return false;
        const Sample* a = &samples.front();
        const Sample* b = a;
        for (const auto& s : samples)
        {
            b = &s;
            if (s.t >= t) break;
            a = &s;
        }
        float f = 1;
        if (b->t > a->t && t < b->t) f = t <= a->t ? 0.0f : static_cast<float>(t - a->t) / static_cast<float>(b->t - a->t);
        ox = a->x + (b->x - a->x) * f;
        oy = a->y + (b->y - a->y) * f;
        oz = a->z + (b->z - a->z) * f;
        return true;
    }

    bool Session::local_busy()
    {
        const bool busy = m_defer_enabled && m_game.local_busy && m_game.local_busy();
        if (!busy)
        {
            m_busy_since = 0;
            return false;
        }
        const uint64_t now = m_game.now_ms();
        if (!m_busy_since) m_busy_since = now;
        return now - m_busy_since < 15000; // never hold others' moves forever (a missed release)
    }

    void Session::flush_deferred()
    {
        if (local_busy()) return;
        if (!m_deferred_submits.empty())
        {
            std::vector<DeferredSubmit> held;
            held.swap(m_deferred_submits);
            if (!m_host_puzzle.empty())
                for (const auto& d : held) host_order(d.peer, d.cseq, d.action, true);
        }
        if (!m_deferred_orders.empty())
        {
            std::vector<Buffered> held;
            held.swap(m_deferred_orders);
            if (m_follow == Follow::Synced)
                for (const auto& b : held) client_on_order(b.seq, b.player_id, b.cseq, b.action);
        }
    }

    void Session::expire_cursors(uint64_t now)
    {
        for (auto it = m_cursors.begin(); it != m_cursors.end();)
        {
            auto& c = it->second;
            if (!c.pressed && !c.trail.empty() && c.released_at && now - c.released_at > 600 + kCursorDelayMs) c.clear_trail();
            if (now - c.updated > 5000 || !m_players.count(it->first)) it = m_cursors.erase(it);
            else ++it;
        }
    }

    // ---------------- messages ----------------

    void Session::on_line(int peer, const std::string& line)
    {
        std::istringstream in(line);
        std::string cmd;
        in >> cmd;
        auto rest = [&]() {
            std::string r;
            std::getline(in, r);
            if (!r.empty() && r[0] == ' ') r.erase(0, 1);
            return r;
        };

        if (m_transport->is_host())
        {
            if (cmd == "HELLO")
            {
                int proto = 0;
                std::string name, version;
                in >> proto >> name >> version; // protocol 2 (0.8) sends no version
                const std::string who = sanitize_name(name);
                if (proto != kProtocol)
                {
                    m_transport->send(peer, "BYE version " + std::to_string(kProtocol) + " " + kModVersion);
                    note("rejected peer " + std::to_string(peer) + ": protocol " + std::to_string(proto));
                    notice(who + " couldn't join: they have " +
                           (version.empty() ? std::string("an older GlimmithCoop") : "GlimmithCoop " + version) + " and you have " +
                           kModVersion + ". You both need the same version.");
                    return;
                }
                if (m_players.size() >= 4)
                {
                    m_transport->send(peer, "BYE session full");
                    notice(who + " couldn't join: the session is full.");
                    return;
                }
                m_players[peer] = who;
                m_transport->send(peer, "WELCOME " + std::to_string(peer) + " " + m_players[0] + " " + std::to_string(m_epoch) +
                                            " " + std::to_string(m_seq) + " " + kModVersion);
                send_players();
                if (!m_walls.empty()) m_transport->send(peer, "WALLS " + m_walls);
                host_send_enter(peer);
                for (const auto& [id, list] : m_done_raw) m_transport->send(peer, "DONES " + std::to_string(id) + " " + list);
                note("player " + std::to_string(peer) + " joined: " + who + " (" + version + ")");
                if (version != kModVersion)
                    notice(who + " joined with GlimmithCoop " + version + " (you have " + kModVersion + "). Update both if anything acts up.");
                else
                    notice(who + " joined.");
            }
            else if (cmd == "SYNC")
            {
                host_send_enter(peer);
            }
            else if (cmd == "DONE")
            {
                const std::string list = rest();
                if (!m_players.count(peer)) return;
                store_done(peer, list);
                m_done_raw[peer] = list;
                for (const auto& [id, name] : m_players)
                    if (id != 0 && id != peer) m_transport->send(id, "DONES " + std::to_string(peer) + " " + list);
            }
            else if (cmd == "CUR")
            {
                int epoch = 0;
                in >> epoch;
                const std::string payload = rest();
                store_cursor(peer, epoch, payload);
                const std::string relay = "CURS " + std::to_string(peer) + " " + std::to_string(epoch) + " " + payload;
                for (const auto& [id, name] : m_players)
                    if (id != 0 && id != peer) m_transport->send(id, relay);
            }
            else if (cmd == "SUBMIT")
            {
                int epoch = 0, cseq = 0;
                in >> epoch >> cseq;
                actions::Action a;
                if (epoch != m_epoch) return; // from a previous puzzle: drop
                if (!actions::Action::from_text(rest(), a))
                {
                    note("bad SUBMIT from " + std::to_string(peer));
                    return;
                }
                if (local_busy() || !m_deferred_submits.empty()) m_deferred_submits.push_back({peer, cseq, a});
                else host_order(peer, cseq, a, true);
            }
            else if (cmd == "HASH")
            {
                int epoch = 0, seq = 0;
                std::string h;
                in >> epoch >> seq >> h;
                auto it = m_hash_at.find(seq);
                if (epoch == m_epoch && it != m_hash_at.end() && hex64(it->second) != h)
                {
                    ++m_stats.desyncs;
                    m_transport->send(peer, "DESYNC " + std::to_string(m_epoch) + " " + std::to_string(seq) + " " + hex64(it->second));
                    note("DESYNC with player " + std::to_string(peer) + " at seq " + std::to_string(seq) + ": theirs " + h + " ours " +
                         hex64(it->second));
                }
            }
            else if (cmd == "BYE")
            {
                auto it = m_players.find(peer);
                if (it == m_players.end()) return;
                const std::string who = it->second;
                m_players.erase(it);
                m_done.erase(peer);
                m_done_raw.erase(peer);
                send_players();
                note("player " + std::to_string(peer) + " left");
                notice(who + " left.");
            }
            return;
        }

        // client
        if (cmd == "WELCOME")
        {
            std::string host_name;
            int epoch = 0, seq = 0;
            in >> m_my_id >> host_name >> epoch >> seq >> m_host_version;
            m_epoch = epoch;
            m_seq = seq;
            m_hello_sent = 0;
            send_my_done();
            note("welcomed as player " + std::to_string(m_my_id) + " by " + host_name + " (" + m_host_version + ")");
            if (m_host_version != kModVersion)
                notice("Joined " + host_name + ", who has GlimmithCoop " + m_host_version + " (you have " + kModVersion +
                       "). Update both if anything acts up.");
            else
                notice("Joined " + host_name + "'s co-op.");
        }
        else if (cmd == "PLAYERS")
        {
            m_players.clear();
            std::string list = rest(), item;
            std::istringstream items(list);
            while (std::getline(items, item, ','))
            {
                const auto colon = item.find(':');
                if (colon != std::string::npos) m_players[std::stoi(item.substr(0, colon))] = item.substr(colon + 1);
            }
        }
        else if (cmd == "ENTER")
        {
            int epoch = 0, seq = 0;
            std::string puzzle, snap;
            in >> epoch >> seq >> puzzle >> snap;
            if (!(in >> m_target_depth)) m_target_depth = -1;
            m_epoch = epoch;
            m_target_puzzle = puzzle;
            m_target_snapshot = snap;
            m_target_seq = seq;
            m_buffer.clear();
            m_boards.clear();
            m_pending.clear();
            m_deferred_orders.clear();
            m_follow = Follow::Opening;
            m_wait_map = false;
            m_close_wanted = false;
            m_opening_since = m_game.now_ms();
            m_last_open_attempt = 0;
            note("host is in " + puzzle + " (epoch " + std::to_string(epoch) + "): following");
            client_follow_tick();
        }
        else if (cmd == "EXIT")
        {
            int epoch = 0;
            in >> epoch;
            if (epoch != m_epoch) return;
            const bool was_following = m_follow != Follow::Idle;
            m_follow = Follow::Idle;
            m_target_puzzle.clear();
            m_wait_map = false;
            m_buffer.clear();
            m_pending.clear();
            m_deferred_orders.clear();
            m_game.set_undo_floor(false);
            m_close_wanted = was_following;
            note("host closed the puzzle");
            client_follow_tick(); // closes it now unless it only just opened
        }
        else if (cmd == "BOARD")
        {
            int epoch = 0, seq = 0;
            HostBoard b{};
            in >> epoch >> seq >> b.depth >> b.changes;
            if (epoch == m_epoch && m_follow != Follow::Idle && !b.changes.empty()) m_boards[seq] = std::move(b);
        }
        else if (cmd == "ORDER")
        {
            int epoch = 0, seq = 0, pid = 0, cseq = 0;
            in >> epoch >> seq >> pid >> cseq;
            if (epoch != m_epoch) return; // a previous puzzle's move
            actions::Action a;
            if (!actions::Action::from_text(rest(), a))
            {
                note("bad ORDER " + std::to_string(seq));
                return;
            }
            if (m_follow == Follow::Opening) m_buffer.push_back({seq, pid, cseq, a});
            else if (m_follow == Follow::Synced && (local_busy() || !m_deferred_orders.empty())) m_deferred_orders.push_back({seq, pid, cseq, a});
            else if (m_follow == Follow::Synced) client_on_order(seq, pid, cseq, a);
            // Idle (wandered off): ignore; SYNC on return brings a fresh snapshot.
        }
        else if (cmd == "DONES")
        {
            int pid = 0;
            in >> pid;
            if (pid != m_my_id) store_done(pid, rest());
        }
        else if (cmd == "VIEW")
        {
            if (m_game.host_view) m_game.host_view(rest());
        }
        else if (cmd == "WALLS")
        {
            if (m_game.host_walls) m_game.host_walls(rest());
        }
        else if (cmd == "CURS")
        {
            int pid = 0, epoch = 0;
            in >> pid >> epoch;
            if (pid != m_my_id) store_cursor(pid, epoch, rest());
        }
        else if (cmd == "DESYNC")
        {
            ++m_stats.desyncs;
            note("host reports desync: " + line);
            // Don't stay out of step: ask for the host's board (at most every 3 s, and only when
            // nothing of ours is in flight, or the fresh copy would miss it).
            const uint64_t now = m_game.now_ms();
            if (m_follow == Follow::Synced && m_pending.empty() && m_deferred_orders.empty() && !local_busy() &&
                now - m_last_resync_ask > 3000)
            {
                m_last_resync_ask = now;
                ++m_stats.resyncs;
                m_transport->send(0, "SYNC");
                note("asked the host for its board to resync");
            }
        }
        else if (cmd == "BYE")
        {
            note("host closed the session: " + line);
            std::string why;
            in >> why;
            if (why == "version")
            {
                int proto = 0;
                std::string version;
                in >> proto >> version;
                end("Can't join: the host has GlimmithCoop " + version + " and you have " + kModVersion +
                    ". You both need the same version.");
            }
            else if (why == "protocol") // "BYE protocol mismatch (host 2)" from 0.8 and older
                end(std::string("Can't join: the host has an older GlimmithCoop (0.8 or earlier) and you have ") + kModVersion +
                    ". You both need the same version.");
            else if (why == "session")
                end("Can't join: the session is full.");
            else
                end("The host ended co-op.");
        }
    }

    void Session::tick(std::vector<actions::Action> local)
    {
        if (!m_transport) return;

        // 1. Local actions (already applied by the game).
        if (m_transport->is_host())
        {
            for (size_t i = 0; i < local.size(); ++i)
            {
                // The board already has all of this tick's local moves: only the last seq's hash is right.
                m_skip_hash = i + 1 < local.size();
                host_order(0, 0, local[i], false);
                ++m_stats.local_sent;
            }
            m_skip_hash = false;
        }
        else
        {
            for (auto& a : local)
            {
                if (m_my_id < 0 || m_follow != Follow::Synced) continue; // not in the shared puzzle
                const int delta = (a.depth_after >= 0 ? a.depth_after : m_game.depth()) - m_depth_mark;
                m_depth_mark += delta;
                const int cseq = m_next_cseq++;
                m_pending.push_back({cseq, a, delta, m_depth_mark});
                m_transport->send(0, "SUBMIT " + std::to_string(m_epoch) + " " + std::to_string(cseq) + " " + a.to_text());
                ++m_stats.local_sent;
            }
        }

        // 1b. Moves held back during a local drag go in now, after it (and ordered after it).
        flush_deferred();

        // 2. Network input.
        std::vector<net::Event> events;
        m_transport->poll(events);
        for (const auto& e : events)
        {
            switch (e.kind)
            {
            case net::Event::Kind::Connected:
                if (m_transport->is_host()) note("peer " + std::to_string(e.peer) + " connected");
                break;
            case net::Event::Kind::Disconnected:
                if (m_transport->is_host())
                {
                    auto it = m_players.find(e.peer);
                    note("peer " + std::to_string(e.peer) + " disconnected");
                    if (it != m_players.end())
                    {
                        const std::string who = it->second;
                        m_players.erase(it);
                        m_done.erase(e.peer);
                        m_done_raw.erase(e.peer);
                        send_players();
                        notice(who + " disconnected.");
                    }
                }
                else
                {
                    note("disconnected from host");
                    if (!m_ending) end("Lost the connection to the host.");
                }
                break;
            case net::Event::Kind::Line:
                try { on_line(e.peer, e.line); }
                catch (const std::exception& x) // a garbled message must not take the game down
                {
                    note("bad message from " + std::to_string(e.peer) + " (" + x.what() + "): " + e.line.substr(0, 80));
                }
                break;
            }
            if (!m_transport) return;
            if (m_ending) break;
        }
        if (m_ending)
        {
            // Hand over to the mod (it leaves the session and the Steam lobby).
            m_ending = false;
            if (m_game.ended) m_game.ended();
            if (!m_transport) return;
        }

        // A host that never answers HELLO is most likely on a build too old to say why.
        if (!m_transport->is_host() && m_my_id < 0 && m_hello_sent && m_game.now_ms() - m_hello_sent > 15000)
        {
            m_hello_sent = 0;
            notice(std::string("No answer from the host yet. Check you both have the same GlimmithCoop version (you have ") +
                   kModVersion + "). To stop trying: Esc, Leave co-op.");
        }

        // 3. Follow the host.
        if (!m_transport->is_host()) client_follow_tick();

        // 4. Hashes for divergence detection.
        if (m_transport->is_host())
        {
            if (!m_host_puzzle.empty() && m_game.in_puzzle() && m_seq > 0 && m_hash_at.find(m_seq) == m_hash_at.end())
            {
                m_hash_at[m_seq] = m_game.board_hash();
                while (m_hash_at.size() > 256) m_hash_at.erase(m_hash_at.begin());
            }
        }
        else if (m_follow == Follow::Synced && m_pending.empty() && m_deferred_orders.empty() && m_seq > m_hash_sent_seq && m_my_id >= 0 && m_game.in_puzzle())
        {
            m_hash_sent_seq = m_seq;
            m_transport->send(0, "HASH " + std::to_string(m_epoch) + " " + std::to_string(m_seq) + " " + hex64(m_game.board_hash()));
        }
    }

    std::string Session::status_json() const
    {
        std::string s = "{\"active\":" + std::string(active() ? "true" : "false");
        if (m_transport)
        {
            s += ",\"role\":\"" + std::string(m_transport->is_host() ? "host" : "client") + "\"";
            s += ",\"transport\":\"" + json_escape(m_transport->describe()) + "\"";
        }
        const char* follow = m_follow == Follow::Synced ? "synced" : m_follow == Follow::Opening ? "opening" : "idle";
        s += ",\"my_id\":" + std::to_string(m_my_id) + ",\"epoch\":" + std::to_string(m_epoch) + ",\"seq\":" + std::to_string(m_seq);
        s += ",\"puzzle\":\"" + json_escape(is_host() ? m_host_puzzle : m_target_puzzle) + "\",\"follow\":\"" + follow + "\"";
        s += ",\"pending\":" + std::to_string(m_pending.size()) + ",\"buffered\":" + std::to_string(m_buffer.size());
        s += ",\"rollbacks\":" + std::to_string(m_stats.rollbacks) + ",\"desyncs\":" + std::to_string(m_stats.desyncs) + ",\"resyncs\":" + std::to_string(m_stats.resyncs) + ",\"corrections\":" + std::to_string(m_stats.corrections) + ",\"deferred\":" + std::to_string(m_deferred_submits.size() + m_deferred_orders.size());
        s += ",\"syncs\":" + std::to_string(m_stats.syncs);
        s += ",\"remote_applied\":" + std::to_string(m_stats.remote_applied) + ",\"local_sent\":" + std::to_string(m_stats.local_sent);
        s += ",\"players\":{";
        bool first = true;
        for (const auto& [id, name] : m_players)
        {
            if (!first) s += ",";
            first = false;
            s += "\"" + std::to_string(id) + "\":\"" + json_escape(name) + "\"";
        }
        s += "},\"log\":[";
        first = true;
        const size_t start = m_log.size() > 15 ? m_log.size() - 15 : 0;
        for (size_t i = start; i < m_log.size(); ++i)
        {
            if (!first) s += ",";
            first = false;
            s += "\"" + json_escape(m_log[i]) + "\"";
        }
        return s + "]}";
    }
} // namespace session

namespace session
{
    // ---------------- completion badges ----------------

    void Session::store_done(int pid, const std::string& list)
    {
        auto& s = m_done[pid];
        s.clear();
        std::istringstream items(list);
        std::string item;
        while (std::getline(items, item, ','))
            if (!item.empty() && item != "-") s.insert(item);
    }

    void Session::send_my_done()
    {
        if (!m_transport) return;
        const std::string list = m_my_done.empty() ? "-" : m_my_done;
        if (m_transport->is_host())
        {
            store_done(0, m_my_done);
            m_done_raw[0] = list;
            broadcast("DONES 0 " + list);
        }
        else
        {
            if (m_my_id < 0) return; // after WELCOME
            store_done(m_my_id, m_my_done);
            m_transport->send(0, "DONE " + list);
        }
        m_done_sent = true;
    }

    void Session::set_my_done(const std::string& list)
    {
        if (list == m_my_done && m_done_sent) return;
        m_my_done = list;
        send_my_done();
    }
} // namespace session
