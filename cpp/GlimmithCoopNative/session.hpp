#pragma once
// Co-op session: keeps every player's board identical, and everyone in the host's puzzle.
//
// Ordering: the host orders all actions. Clients apply their own actions immediately
// (optimistic), send them as SUBMIT, and apply the host's ORDER stream. If a remote action is
// ordered before a client's unconfirmed actions, the client rolls back (undo/redo by each
// action's measured undo-depth delta), applies the remote action, and re-applies its own.
// Board hashes are compared after each confirmed sequence to detect divergence.
//
// Follow the host: each time the host opens a puzzle the epoch increases and the host sends
// ENTER with a snapshot of its board. Clients close whatever puzzle they have open, open that
// puzzle, load the snapshot into the live grid, then apply ORDERs that arrived meanwhile.
// When the host closes the puzzle it sends EXIT and clients close theirs. Undo is floored at
// the synced depth on every machine.
//
// Protocol (one text line per message):
//   C->H  HELLO <proto> <name>
//   H->C  WELCOME <your_id> <host_name> <epoch> <seq>
//   H->*  PLAYERS <id>:<name>,...
//   H->*  ENTER <epoch> <seq> <puzzle_path> <snapshot_base64>
//   H->*  EXIT <epoch>
//   C->H  SYNC                       (client asks for the current ENTER again)
//   C->H  SUBMIT <epoch> <cseq> <action>
//   H->*  ORDER <epoch> <seq> <player_id> <cseq> <action>
//   C->H  HASH <epoch> <seq> <hash>
//   H->C  DESYNC <epoch> <seq> <host_hash>
//   C->H  CUR <epoch> <cursor>       (the sender's cursor, ~20/s while it moves)
//   H->*  CURS <player_id> <epoch> <cursor>   (relayed to everyone else; host sends its own too)
//         <cursor> = P <gx> <gy> <pressed> (grid units, in the epoch's puzzle)
//                  | M <wx> <wy> <wz>       (world position on the map) | N (none)
//   *     BYE

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "actions.hpp"
#include "net.hpp"

namespace session
{
    constexpr int kProtocol = 2;

    // What the session needs from the game. All calls happen on the game thread.
    struct GameApi
    {
        std::function<bool()> in_puzzle;                         // a puzzle is open and its grid exists
        std::function<std::string()> current_puzzle;             // open puzzle path, "" if none
        std::function<int32_t()> depth;                          // shared undo history length
        std::function<bool(const actions::Action&)> apply;       // apply as remote (not captured)
        std::function<void(int)> step_history;                   // n>0 undo n times, n<0 redo -n times (not captured)
        std::function<uint64_t()> board_hash;                    // edges + cells
        std::function<std::string()> snapshot;                   // base64 board snapshot of the open puzzle
        std::function<bool(const std::string&)> load_snapshot;   // load a base64 snapshot into the open puzzle
        std::function<bool(const std::string&)> open_puzzle;     // start opening a puzzle by path (async)
        std::function<void()> close_puzzle;
        std::function<void(bool)> set_undo_floor;                // true: floor at current depth; false: none
        std::function<uint64_t()> now_ms;
        std::function<void(const std::string&)> log;
    };

    class Session
    {
      public:
        Session(GameApi game, std::string my_name) : m_game(std::move(game)), m_name(std::move(my_name)) {}

        bool active() const { return m_transport != nullptr; }
        bool is_host() const { return m_transport && m_transport->is_host(); }

        void host(std::unique_ptr<net::Transport> t);
        void join(std::unique_ptr<net::Transport> t);
        void leave();

        // Call every networking tick with the local actions captured since the last call.
        void tick(std::vector<actions::Action> local);

        // The local player opened / closed a puzzle (from the game's enter/exit events).
        void on_local_enter(const std::string& puzzle);
        void on_local_exit();

        std::string status_json() const;

        // ---- cursors ----
        struct RemoteCursor
        {
            char kind{'N'};          // 'P' puzzle (grid units), 'M' map (world), 'N' none
            int epoch{0};
            float x{}, y{}, z{};
            bool pressed{false};
            std::vector<std::pair<float, float>> trail; // points while pressed (puzzle)
            uint64_t updated{0};
            uint64_t released_at{0};
        };
        // Send our own cursor (payload as in the protocol, without the epoch). Rate-limit outside.
        void send_cursor(const std::string& payload);
        // Drops stale cursors and finished trails.
        void expire_cursors(uint64_t now_ms);
        const std::map<int, RemoteCursor>& cursors() const { return m_cursors; }
        const std::map<int, std::string>& players() const { return m_players; }
        int epoch() const { return m_epoch; }
        int my_id() const { return m_my_id; }
        // True when our board is the shared one (host in its puzzle, or a synced client).
        bool shared_board() const;

        struct Stats
        {
            int rollbacks{0};
            int desyncs{0};
            int remote_applied{0};
            int local_sent{0};
            int syncs{0};
        };
        const Stats& stats() const { return m_stats; }

      private:
        struct Pending
        {
            int cseq;
            actions::Action action;
            int delta; // undo-history change caused by this action when it was applied
        };
        struct Buffered
        {
            int seq, player_id, cseq;
            actions::Action action;
        };
        enum class Follow { Idle, Opening, Synced };

        void on_line(int peer, const std::string& line);
        void host_order(int player_id, int cseq, const actions::Action& a, bool apply_locally);
        void host_send_enter(int peer); // peer < 0: everyone
        void client_on_order(int seq, int player_id, int cseq, const actions::Action& a);
        void client_follow_tick();
        void client_finish_sync();
        void broadcast(const std::string& line);
        void send_players();
        void note(const std::string& msg);
        void store_cursor(int pid, int epoch, const std::string& payload);

        GameApi m_game;
        std::string m_name;
        std::unique_ptr<net::Transport> m_transport;

        // shared
        int m_my_id{0};
        int m_epoch{0};
        int m_seq{0};                          // last ordered (host) / last applied (client) sequence
        std::map<int, std::string> m_players;  // id -> name

        // host
        std::map<int, uint64_t> m_hash_at;     // seq -> host board hash after that seq
        std::string m_host_puzzle;             // puzzle the host has open ("" none)

        // client
        std::deque<Pending> m_pending;
        int m_next_cseq{1};
        int32_t m_depth_mark{0};
        int m_hash_sent_seq{0};
        Follow m_follow{Follow::Idle};
        std::string m_target_puzzle;
        std::string m_target_snapshot;
        int m_target_seq{0};
        std::vector<Buffered> m_buffer;        // ORDERs received while opening
        uint64_t m_last_open_attempt{0};
        uint64_t m_opening_since{0};

        std::map<int, RemoteCursor> m_cursors; // other players' cursors (by player id)

        Stats m_stats;
        std::deque<std::string> m_log;
    };
} // namespace session
