// Runs real Sessions (cpp/GlimmithCoopNative/session.cpp) against a pretend game, no Unreal:
// one host and one to three guests, delayed messages, everybody moving and undoing at once, and
// replays that deliberately come out differently on each machine (other colour, no effect, other
// number of undo entries). At the end every board must equal the host's. Run: tools\test-session.ps1
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <random>
#include <thread>

#include "session.hpp"

static thread_local uint64_t g_now = 100000;

struct State
{
    std::vector<uint8_t> edges = std::vector<uint8_t>(80, 1);
    std::vector<int32_t> cells = std::vector<int32_t>(36, 0), regions = std::vector<int32_t>(36, 0);
    std::set<int> strokes;
    bool operator==(const State& o) const { return edges == o.edges && cells == o.cells && strokes == o.strokes; }
};

struct Game
{
    State s;
    std::vector<std::pair<State, State>> undo, redo; // before, after: undone as differences, like the game's
    std::mt19937 rng;
    double odd = 0; // how often a move comes out differently from what it says
    int floor = -1;
    bool guest = false, busy = false;
    std::vector<actions::Action> out;

    bool chance(double p) { return std::uniform_real_distribution<>(0, 1)(rng) < p; }
    int pick(int n) { return static_cast<int>(rng() % n); }
    int depth() const { return static_cast<int>(undo.size()); }

    // Changes only what differs between `from` and `to`.
    void patch(const State& from, const State& to)
    {
        for (size_t i = 0; i < s.edges.size(); ++i) if (from.edges[i] != to.edges[i]) s.edges[i] = to.edges[i];
        for (size_t i = 0; i < s.cells.size(); ++i) if (from.cells[i] != to.cells[i]) s.cells[i] = to.cells[i];
        for (int k : from.strokes) if (!to.strokes.count(k)) s.strokes.erase(k);
        for (int k : to.strokes) if (!from.strokes.count(k)) s.strokes.insert(k);
    }
    void commit(const State& before) { undo.push_back({before, s}); redo.clear(); }
    bool do_undo()
    {
        if (undo.empty() || (floor >= 0 && depth() <= floor)) return false;
        auto e = undo.back(); undo.pop_back(); patch(e.second, e.first); redo.push_back(e); return true;
    }
    void do_redo()
    {
        if (redo.empty()) return;
        auto e = redo.back(); redo.pop_back(); patch(e.first, e.second); undo.push_back(e);
    }
    void apply(const actions::Action& a)
    {
        using K = actions::Action::Kind;
        if (a.kind == K::Undo) { do_undo(); return; }
        if (a.kind == K::Redo) { do_redo(); return; }
        const int at = static_cast<int>(a.points[0].first);
        State before = s;
        if (a.mode == 3) { s.strokes.insert(at); commit(before); return; }
        if (chance(odd / 3)) return; // nothing happens here
        s.cells[at % 36] = chance(odd) ? 1 + pick(8) : a.color;
        for (auto& r : s.regions) r = pick(1000); // labels: never equal between machines
        commit(before);
        for (int i = 0; i < at % 3 + (chance(odd) ? 1 : 0); ++i)
        {
            before = s;
            s.edges[(at * 7 + i) % 80] ^= 3;
            commit(before);
        }
    }
    void local(actions::Action a)
    {
        using K = actions::Action::Kind;
        if (guest && (a.kind == K::Undo || a.kind == K::Redo)) {} // left to the host
        else if (a.kind == K::Undo) { if (!do_undo()) return; }
        else apply(a);
        a.depth_after = depth();
        out.push_back(a);
    }
    void random_move(int& stroke, double p_undo, double p_redo)
    {
        actions::Action a;
        if (chance(p_undo)) a.kind = actions::Action::Kind::Undo;
        else if (chance(p_redo)) a.kind = actions::Action::Kind::Redo;
        else if (chance(0.25)) { a.mode = 3; a.points = {{static_cast<float>(++stroke), 0.f}}; }
        else { a.color = 1 + pick(8); a.points = {{static_cast<float>(pick(36)), 0.f}}; }
        local(a);
    }
    std::vector<uint8_t> board() const
    {
        const int32_t n[4] = {40, 40, 36, 36};
        std::vector<uint8_t> b(16 + 80 + 288);
        std::memcpy(b.data(), n, 16);
        std::memcpy(b.data() + 16, s.edges.data(), 80);
        std::memcpy(b.data() + 96, s.cells.data(), 144);
        std::memcpy(b.data() + 240, s.regions.data(), 144);
        return b;
    }
    bool set_board(const std::vector<uint8_t>& b)
    {
        if (b.size() != 384) return false;
        const State before = s;
        std::memcpy(s.edges.data(), b.data() + 16, 80);
        std::memcpy(s.cells.data(), b.data() + 96, 144);
        std::memcpy(s.regions.data(), b.data() + 240, 144);
        if (!(s == before)) commit(before); // the real game adds an entry too
        return true;
    }
    uint64_t hash() const
    {
        const auto b = board();
        uint64_t h = 1469598103934665603ull;
        for (size_t i = 16; i < 240; ++i) h = (h ^ b[i]) * 1099511628211ull;
        return h;
    }
};

struct Wire
{
    struct Msg { uint64_t due; int from, to; std::string line; };
    std::deque<Msg> q;
    std::map<std::pair<int, int>, uint64_t> last;
    std::mt19937 rng{7};
    bool drop_board = false;
    void send(int from, int to, const std::string& l)
    {
        if (drop_board && l.rfind("BOARD", 0) == 0) return;
        auto& t = last[{from, to}];
        t = (std::max)(t, g_now + 20 + rng() % 120);
        q.push_back({t, from, to, l});
    }
};

struct Pipe : net::Transport
{
    Wire& w; int me;
    Pipe(Wire& wire, int id) : w(wire), me(id) {}
    bool is_host() const override { return me == 0; }
    void send(int peer, const std::string& l) override { w.send(me, peer, l); }
    void poll(std::vector<net::Event>& out) override
    {
        for (auto it = w.q.begin(); it != w.q.end();)
            if (it->to == me && it->due <= g_now) { out.push_back({net::Event::Kind::Line, it->from, it->line}); it = w.q.erase(it); }
            else ++it;
    }
    void close() override {}
    std::string describe() const override { return "sim"; }
};

struct Result { bool boards = true, strokes = true; int desyncs = 0, resyncs = 0, corrections = 0; };

static std::string hexs(const std::vector<uint8_t>& b) { std::string s; char t[3]; for (auto c : b) { snprintf(t, 3, "%02x", c); s += t; } return s; }
static std::vector<uint8_t> unhex(const std::string& s) { std::vector<uint8_t> b; for (size_t i = 0; i + 1 < s.size(); i += 2) b.push_back(static_cast<uint8_t>(std::stoi(s.substr(i, 2), nullptr, 16))); return b; }

static Result run(unsigned seed, int guests, double odd, double p_undo, double p_redo, bool late, bool drop_board, bool verbose)
{
    Wire wire; wire.rng.seed(seed); wire.drop_board = drop_board;
    std::vector<std::unique_ptr<Game>> g;
    std::vector<std::unique_ptr<session::Session>> s;
    for (int i = 0; i <= guests; ++i)
    {
        g.push_back(std::make_unique<Game>());
        Game* p = g.back().get();
        p->rng.seed(seed * 31 + i); p->odd = odd; p->guest = i > 0;
        session::GameApi api;
        api.in_puzzle = [] { return true; };
        api.local_busy = [p] { return p->busy; };
        api.current_puzzle = [] { return std::string("P"); };
        api.depth = [p] { return p->depth(); };
        api.apply = [p](const actions::Action& a) { p->apply(a); return true; };
        api.step_history = [p](int n) { for (; n > 0; --n) p->do_undo(); for (; n < 0; ++n) p->do_redo(); };
        api.board_hash = [p] { return p->hash(); };
        api.snapshot = [p] { return hexs(p->board()); };
        api.load_snapshot = [p](const std::string& t) { return p->set_board(unhex(t)); };
        api.board = [p] { return p->board(); };
        api.set_board = [p](const std::vector<uint8_t>& b) { return p->set_board(b); };
        api.decode = unhex;
        api.open_puzzle = [](const std::string&) { return true; };
        api.puzzle_on_map = [](const std::string&) { return session::GameApi::OnMap::Ready; };
        api.close_puzzle = [] {};
        api.set_undo_floor = [p](bool on) { p->floor = on ? p->depth() : -1; };
        api.now_ms = [] { return g_now; };
        if (verbose) api.log = [i](const std::string& m) { printf("%llu [%d] %s\n", g_now, i, m.c_str()); };
        s.push_back(std::make_unique<session::Session>(std::move(api), "p" + std::to_string(i)));
    }
    int stroke = 0;
    s[0]->host(std::make_unique<Pipe>(wire, 0));
    auto tick = [&] {
        g_now += 16;
        for (size_t i = 0; i < s.size(); ++i)
            if (s[i]->active()) { auto o = std::move(g[i]->out); g[i]->out.clear(); s[i]->tick(std::move(o)); }
            else g[i]->out.clear();
    };
    if (late) for (int k = 0; k < 600; ++k) { if (g[0]->chance(0.1)) g[0]->random_move(stroke, 0.1, 0); tick(); }
    const std::set<int> before_join = g[0]->s.strokes;
    for (int i = 1; i <= guests; ++i) s[i]->join(std::make_unique<Pipe>(wire, i));
    for (int k = 0; k < 60; ++k) tick();
    for (int k = 0; k < 2500; ++k)
    {
        for (auto& p : g)
        {
            if (p->busy) { if (p->chance(0.1)) { p->busy = false; p->random_move(stroke, 0, 0); } }
            else if (p->chance(0.02)) p->busy = true;
            else if (p->chance(0.05)) p->random_move(stroke, p_undo, p_redo);
            else if (p->chance(p_undo * 0.02)) for (int n = 0; n < 12; ++n) p->random_move(stroke, 1, 0); // mashing undo
        }
        tick();
    }
    for (auto& p : g) p->busy = false;
    for (int k = 0; k < 400; ++k) tick();
    Result r;
    for (int i = 1; i <= guests; ++i)
    {
        r.boards &= g[i]->s.edges == g[0]->s.edges && g[i]->s.cells == g[0]->s.cells;
        std::set<int> h; // drawings from before the join aren't sent
        for (int k : g[0]->s.strokes) if (!before_join.count(k)) h.insert(k);
        r.strokes &= h == g[i]->s.strokes;
        r.desyncs += s[i]->stats().desyncs; r.resyncs += s[i]->stats().resyncs; r.corrections += s[i]->stats().corrections;
    }
    return r;
}

int main(int argc, char** argv)
{
    if (argc > 1) { run(std::stoi(argv[1]), 1, 0.3, 0.35, 0, false, false, true); return 0; }
    struct Case { const char* name; int guests; double odd, undo, redo; bool late, old; };
    const Case cases[] = {
        {"2 players, replays exact", 1, 0, 0.35, 0, false, false},
        {"2 players, replays differ", 1, 0.3, 0.35, 0, false, false},
        {"2 players, replays differ, redo", 1, 0.3, 0.3, 0.2, false, false},
        {"2 players, late join, replays differ", 1, 0.3, 0.5, 0, true, false},
        {"3 players, replays differ", 2, 0.3, 0.35, 0.1, false, false},
        {"4 players, late join, replays differ", 3, 0.3, 0.4, 0.1, true, false},
        {"(before: no BOARD) 2 players, replays differ", 1, 0.3, 0.35, 0, false, true},
    };
    bool ok = true;
    for (const auto& c : cases)
    {
        const int runs = 150;
        int bad = 0, strokes = 0, desyncs = 0, resyncs = 0, corrections = 0, first = -1;
        std::vector<Result> all(runs);
        std::vector<std::thread> pool;
        const int threads = (std::max)(2, static_cast<int>(std::thread::hardware_concurrency()) / 2); // leave room for a running game
        for (int t = 0; t < threads; ++t)
            pool.emplace_back([&, t] {
                for (int i = t; i < runs; i += threads) { g_now = 100000; all[i] = run(1000 + i, c.guests, c.odd, c.undo, c.redo, c.late, c.old, false); }
            });
        for (auto& t : pool) t.join();
        for (int i = 0; i < runs; ++i)
        {
            const Result& r = all[i];
            if (!r.boards || r.desyncs) { ++bad; if (first < 0) first = 1000 + i; }
            strokes += !r.strokes; desyncs += r.desyncs; resyncs += r.resyncs; corrections += r.corrections;
        }
        printf("%-46s boards wrong or desynced %3d/%d  drawings differ %3d  desyncs %d  resyncs %d  corrected moves %d%s\n", c.name, bad, runs,
               strokes, desyncs, resyncs, corrections, first < 0 ? "" : ("  first seed " + std::to_string(first)).c_str());
        if (!c.old && bad) ok = false;
    }
    puts(ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
