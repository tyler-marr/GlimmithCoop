#pragma once
// Steamworks access for the co-op mod, using the game's own steam_api64.dll (SDK v1.51 flat API).
// Lobbies (friends-only, max 4) carry membership and invites; ISteamNetworkingMessages carries
// the session protocol lines peer-to-peer (relayed by Steam, no port forwarding).
// Everything here runs on the game thread.

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "net.hpp"

namespace steam
{
    // Loads the flat API from steam_api64.dll. Safe to call repeatedly.
    bool load(std::string& error);
    bool loaded();

    uint64_t my_id();
    std::string my_name();
    std::string name_of(uint64_t steam_id);

    // Dispatches Steam callbacks (lobby results, invites). Call every game-thread pump.
    void run_callbacks();

    // The Steam overlay can show (it's off in some setups, and then the invite list never opens).
    bool overlay_on();

    // Friends playing this game who are in a co-op lobby we could join, one per lobby.
    struct FriendLobby
    {
        uint64_t lobby;
        std::string name;
        bool operator==(const FriendLobby&) const = default;
    };
    std::vector<FriendLobby> friend_lobbies();
    std::string friends_summary(); // counts, for tests

    // Lobby manager. One lobby at a time.
    class Lobby
    {
      public:
        // Called when a lobby we created or joined is ready: (lobby id, we are the owner).
        using ReadyFn = std::function<void(uint64_t lobby, bool is_owner)>;
        using FailFn = std::function<void(const std::string& why, const std::string& detail)>; // for the player; for the log
        // Called when the player accepts a Steam invite / clicks "Join Game" for our app.
        using InviteFn = std::function<void(uint64_t lobby, uint64_t friend_id)>;

        Lobby();
        ~Lobby();

        void on_ready(ReadyFn f) { m_on_ready = std::move(f); }
        void on_fail(FailFn f) { m_on_fail = std::move(f); }
        void on_invite_accepted(InviteFn f) { m_on_invite = std::move(f); }

        void create(int max_members = 4);
        void join(uint64_t lobby);
        void leave();
        void open_invite_dialog() const;

        uint64_t id() const { return m_lobby; }
        uint64_t owner() const;
        std::vector<uint64_t> members() const;
        const std::string& state() const { return m_state; } // idle, creating, joining, owner or member

        // Internal: called by the callback objects.
        void handle_created(int result, uint64_t lobby, bool io_failure);
        void handle_entered(uint64_t lobby, uint32_t response, bool io_failure);
        void handle_join_requested(uint64_t lobby, uint64_t friend_id);

      private:
        struct Impl;
        std::unique_ptr<Impl> m_impl;
        uint64_t m_lobby{0};
        std::string m_state{"idle"};
        ReadyFn m_on_ready;
        FailFn m_on_fail;
        InviteFn m_on_invite;
    };

    // Session transport over a lobby: the lobby owner is the host (peer 0 for clients); every
    // other member gets a peer id on the host. Each protocol line is one reliable message.
    std::unique_ptr<net::Transport> lobby_transport(Lobby& lobby, bool as_host);
} // namespace steam
