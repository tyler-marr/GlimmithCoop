#pragma once
// Co-op session: keeps every player's board identical, and everyone in the host's puzzle.
//
// Ordering: the host orders all actions. Clients apply their own actions immediately
// (optimistic), send them as SUBMIT, and apply the host's ORDER stream. If a remote action is
// ordered before a client's unconfirmed actions, the client rolls back (undo/redo by each
// action's measured undo-depth delta), applies the remote action, and re-applies its own.
// Replaying a move doesn't always give the same board on every machine, so the host also sends
// BOARD with each ORDER: exactly what the move changed on its board, and its undo-history length.
// Clients keep a copy of the host's board from these and put any difference right in the same
// tick. Undo follows the host too: clients map the host's history lengths to their own, so an
// undo takes back the same move everywhere even when the two histories differ in length.
// Board hashes are still compared after each confirmed sequence (the only check with a host
// older than 0.9.9, which sends no BOARD).
//
// Follow the host: each time the host opens a puzzle the epoch increases and the host sends
// ENTER with a snapshot of its board. Clients close whatever puzzle they have open, open that
// puzzle, load the snapshot into the live grid, then apply ORDERs that arrived meanwhile.
// When the host closes the puzzle it sends EXIT and clients close theirs. Undo is floored at
// the synced depth on every machine. A client's own undo and redo are not done ahead: the game
// only reports them (depth unchanged), and they happen when the host's ORDER comes back.
//
// Protocol (one text line per message):
//   C->H  HELLO <proto> <name> <mod_version>
//   H->C  WELCOME <your_id> <host_name> <epoch> <seq> <mod_version>
//   H->C  BYE version <host_proto> <host_mod_version>   (protocol differs: the join is refused)
//   H->*  PLAYERS <id>:<name>,...
//   H->*  ENTER <epoch> <seq> <puzzle_path> <snapshot_base64> [<host_depth>]
//   H->*  EXIT <epoch>
//   C->H  SYNC                       (client asks for the current ENTER again)
//   C->H  SUBMIT <epoch> <cseq> <action>
//   H->*  ORDER <epoch> <seq> <player_id> <cseq> <action>
//   H->*  BOARD <epoch> <seq> <host_depth> <changes>   (just before ORDER <seq>)
//         <changes> = <offset>:<bytes>,... (hex, offsets into the snapshot) | - (none)
//                   | ? (not known for this move; the next BOARD includes its changes)
//   C->H  HASH <epoch> <seq> <hash>
//   H->C  DESYNC <epoch> <seq> <host_hash>
//   C->H  CUR <epoch> <cursor>       (the sender's cursor, ~20/s while it moves)
//   H->*  CURS <player_id> <epoch> <cursor>   (relayed to everyone else; host sends its own too)
//         <cursor> = P <gx> <gy> <pressed> (grid units, in the epoch's puzzle)
//                  | M <wx> <wy> <wz>       (world position on the map) | N (none)
//   C->H  DONE <list>                 (the sender's solved puzzles: comma-separated file stems, e.g. 0763,0129b)
//   H->*  DONES <player_id> <list>    (relayed; the host sends its own and, to a newcomer, everyone's)
//   H->*  VIEW <map> <x> <y> <z> <yaw> <zoom>   (where the host's map camera is, ~20/s while it moves)
//   H->*  WALLS <map> <name,...|->              (fog walls that are open in the host's save)
//   *     BYE

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "actions.hpp"
#include "net.hpp"

namespace session
{
    // Protocol 3 (0.9): mod versions in HELLO/WELCOME, "BYE version" refusal. Builds 0.8 and
    // older speak protocol 2 and answer a mismatch with "BYE protocol mismatch (host 2)".
    constexpr int kProtocol = 4; // 4: OUTLINE and FILL actions
    constexpr const char* kModVersion = "0.9.13";

    // What the session needs from the game. All calls happen on the game thread.
    struct GameApi
    {
        std::function<bool()> in_puzzle;                         // a puzzle is open and its grid exists
        std::function<bool()> local_busy;                        // the local player is mid-gesture (button held)
        std::function<std::string()> current_puzzle;             // open puzzle path, "" if none
        std::function<int32_t()> depth;                          // shared undo history length
        std::function<bool(const actions::Action&)> apply;       // apply as remote (not captured)
        std::function<void(int)> step_history;                   // n>0 undo n times, n<0 redo -n times (not captured)
        std::function<uint64_t()> board_hash;                    // edges + cells
        std::function<std::string()> snapshot;                   // base64 board snapshot of the open puzzle
        std::function<bool(const std::string&)> load_snapshot;   // load a base64 snapshot into the open puzzle
        std::function<std::vector<uint8_t>()> board;             // the same snapshot as plain bytes
        std::function<bool(const std::vector<uint8_t>&)> set_board; // make the open board equal to such a snapshot
        std::function<std::vector<uint8_t>(const std::string&)> decode; // base64 -> bytes
        std::function<bool(const std::string&)> open_puzzle;     // start opening a puzzle by path (async)
        enum class OnMap { No, Loading, Ready };
        std::function<OnMap(const std::string&)> puzzle_on_map; // can this puzzle be opened on the current map?
        std::function<void()> close_puzzle;
        std::function<void(bool)> set_undo_floor;                // true: floor at current depth; false: none
        std::function<uint64_t()> now_ms;
        std::function<void(const std::string&)> log;
        std::function<void(const std::string&)> notice;          // shown to the player on screen
        std::function<void(const std::string&)> host_view;       // client: a VIEW arrived
        std::function<void(const std::string&)> host_walls;      // client: a WALLS arrived
        std::function<void()> ended;                              // the other side ended the session: leave it
    };

    class Session
    {
      public:
        Session(GameApi game, std::string my_name) : m_game(std::move(game)), m_name(std::move(my_name)) {}

        bool active() const { return m_transport != nullptr; }
        bool is_host() const { return m_transport && m_transport->is_host(); }
        void set_defer(bool on) { m_defer_enabled = on; }

        void host(std::unique_ptr<net::Transport> t);
        void join(std::unique_ptr<net::Transport> t);
        void leave();

        // Call every networking tick with the local actions captured since the last call.
        void tick(std::vector<actions::Action> local);

        // The local player opened / closed a puzzle (from the game's enter/exit events).
        void on_local_enter(const std::string& puzzle);
        void on_local_exit();

        std::string status_json() const;

        // For the join status shown to a guest.
        bool welcomed() const { return m_my_id >= 0; }
        bool on_other_map() const { return m_wait_map && !m_wait_loading; } // the host's puzzle isn't on our map
        uint64_t opening_ms() const { return m_follow == Follow::Opening ? m_game.now_ms() - m_opening_since : 0; }

        // ---- cursors ----
        // Cursors arrive about every 50 ms (less when still). They are drawn kCursorDelayMs in the
        // past, between the two samples around that time, so movement is smooth rather than jumpy.
        static constexpr uint64_t kCursorDelayMs = 100;
        struct RemoteCursor
        {
            struct Sample
            {
                uint64_t t;      // playback time (receive time, evened out)
                float x, y, z;
            };
            char kind{'N'};          // 'P' puzzle (grid units), 'M' map (world), 'N' none
            int epoch{0};
            float x{}, y{}, z{};     // latest received
            bool pressed{false};
            std::vector<std::pair<float, float>> trail; // points while pressed (puzzle)
            std::vector<uint64_t> trail_t;              // playback time of each trail point
            std::deque<Sample> samples;
            uint64_t updated{0};
            uint64_t released_at{0};

            // Adds a received position; returns its playback time.
            uint64_t add_sample(uint64_t now, float sx, float sy, float sz);
            // Position at playback time t (interpolated; held at the ends). False if none yet.
            bool position_at(uint64_t t, float& ox, float& oy, float& oz) const;
            void clear_trail() { trail.clear(); trail_t.clear(); }
        };
        // Send our own cursor (payload as in the protocol, without the epoch). Rate-limit outside.
        void send_cursor(const std::string& payload);
        // Drops stale cursors and finished trails.
        void expire_cursors(uint64_t now_ms);
        // Host: tell everyone where our map camera is / which walls are open for us.
        void send_view(const std::string& payload);
        void send_walls(const std::string& payload); // kept, and sent to whoever joins later
        const std::string& sent_walls() const { return m_walls; } // "" none yet in this session
        // Client: the host has a puzzle open (whether or not we followed).
        bool host_in_puzzle() const { return m_transport && !m_transport->is_host() && !m_target_puzzle.empty(); }
        const std::map<int, RemoteCursor>& cursors() const { return m_cursors; }
        const std::map<int, std::string>& players() const { return m_players; }
        int epoch() const { return m_epoch; }
        int my_id() const { return m_my_id; }
        // True when our board is the shared one (host in its puzzle, or a synced client).
        bool shared_board() const;

        // ---- completion badges ----
        // Our solved puzzles (comma-separated stems, sorted). Call whenever; sends only changes.
        void set_my_done(const std::string& list);
        // Solved puzzle stems per player id (ours included once we have an id).
        const std::map<int, std::set<std::string>>& done() const { return m_done; }

        struct Stats
        {
            int rollbacks{0};
            int desyncs{0};
            int remote_applied{0};
            int local_sent{0};
            int syncs{0};
            int resyncs{0};  // fresh boards asked for after a DESYNC
            int corrections{0}; // moves that came out differently here and were put right
        };
        const Stats& stats() const { return m_stats; }

      private:
        struct Pending
        {
            int cseq;
            actions::Action action;
            int delta; // undo-history change caused by this action when it was applied
            int32_t depth; // undo-history length after it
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
        void match_board();                             // put our board right if it isn't the host's
        void map_depth(int32_t host_depth, int32_t ours);
        int32_t our_depth_for(int32_t host_depth) const;
        void step_to(int32_t depth);                    // undo down to this history length
        void broadcast(const std::string& line);
        void send_players();
        void note(const std::string& msg);
        void notice(const std::string& msg); // note + on screen
        void end(const std::string& why);    // notice, then ask the mod to leave (after this tick)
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
        std::string m_walls;                   // last WALLS payload
        std::vector<uint8_t> m_sent_board;     // our board as of the last BOARD

        // client
        std::deque<Pending> m_pending;
        int m_next_cseq{1};
        int32_t m_depth_mark{0};
        int m_hash_sent_seq{0};
        Follow m_follow{Follow::Idle};
        std::string m_target_puzzle;
        bool m_wait_map{false};                // the host's puzzle wasn't on our map: follow once it is
        bool m_wait_loading{false};            // ...or our map is still loading
        int m_map_seen{0};
        // Reopening a puzzle while the game still animates it opening or closing crashes the game,
        // so a client leaves kSettleMs between the two.
        uint64_t m_last_transition{0};
        bool m_close_wanted{false};            // the host left: close our puzzle once settled
        uint64_t m_last_map_check{0};
        std::string m_target_snapshot;
        int m_target_seq{0};
        int32_t m_target_depth{-1};            // the host's undo-history length there (-1 not sent)
        std::vector<Buffered> m_buffer;        // ORDERs received while opening
        struct HostBoard
        {
            int32_t depth;
            std::string changes;
        };
        std::map<int, HostBoard> m_boards;     // seq -> BOARD, until its ORDER is applied
        std::vector<uint8_t> m_host_board;     // the host's board after m_seq
        bool m_host_board_exact{false};        // false after a "?" until the next changes
        std::map<int32_t, int32_t> m_depths;   // host undo-history length -> ours
        // Moves from others that arrive while the local player is mid-drag wait until the
        // release: replaying them under a held gesture changed that gesture (desyncs when two
        // people drew at once). Host: SUBMITs not yet ordered. Client: ORDERs not yet applied.
        struct DeferredSubmit
        {
            int peer, cseq;
            actions::Action action;
        };
        std::vector<DeferredSubmit> m_deferred_submits;
        std::vector<Buffered> m_deferred_orders;
        uint64_t m_busy_since{0};
        uint64_t m_last_resync_ask{0};
        bool m_skip_hash{false};    // host_order: don't record a hash (an earlier local move of this tick)
        bool m_defer_enabled{true}; // tests can switch it off to show the old behaviour
        bool local_busy();
        void flush_deferred();
        uint64_t m_last_open_attempt{0};
        uint64_t m_opening_since{0};
        uint64_t m_hello_sent{0};              // until WELCOME; 0 once welcomed or warned
        std::string m_host_version;
        bool m_ending{false};

        std::map<int, RemoteCursor> m_cursors; // other players' cursors (by player id)

        void send_my_done();
        void store_done(int pid, const std::string& list);
        std::string m_my_done;                 // last list from the mod
        bool m_done_sent{false};               // m_my_done went out in this session
        std::map<int, std::set<std::string>> m_done;
        std::map<int, std::string> m_done_raw; // host: lists as received, for newcomers

        Stats m_stats;
        std::deque<std::string> m_log;
    };
} // namespace session
