#define NOMINMAX
#include <Windows.h>

#include "steam.hpp"

#include <cstring>
#include <map>
#include <set>

namespace steam
{
    namespace
    {
        using SteamAPICall_t = uint64_t;

        // Binary-compatible copy of the SDK's CCallbackBase (steam_api_internal.h). Steam calls
        // these virtuals, so the layout must match exactly: no virtual destructor, same order.
        class CCallbackBase
        {
          public:
            CCallbackBase()
            {
                m_nCallbackFlags = 0;
                m_iCallback = 0;
            }
            virtual void Run(void* pvParam) = 0;
            virtual void Run(void* pvParam, bool bIOFailure, SteamAPICall_t hSteamAPICall) = 0;
            int GetICallback() { return m_iCallback; }
            virtual int GetCallbackSizeBytes() = 0;

          protected:
            uint8_t m_nCallbackFlags;
            int m_iCallback;
        };

#pragma pack(push, 8)
        struct LobbyCreated_t // k_iSteamMatchmakingCallbacks + 13
        {
            int32_t m_eResult;
            uint64_t m_ulSteamIDLobby;
        };
        struct LobbyEnter_t // k_iSteamMatchmakingCallbacks + 4
        {
            uint64_t m_ulSteamIDLobby;
            uint32_t m_rgfChatPermissions;
            bool m_bLocked;
            uint32_t m_EChatRoomEnterResponse;
        };
        struct GameLobbyJoinRequested_t // k_iSteamFriendsCallbacks + 33
        {
            uint64_t m_steamIDLobby;
            uint64_t m_steamIDFriend;
        };
        struct FriendGameInfo_t
        {
            uint64_t m_gameID; // the low 24 bits are the app id
            uint32_t m_unGameIP;
            uint16_t m_usGamePort;
            uint16_t m_usQueryPort;
            uint64_t m_steamIDLobby;
        };
#pragma pack(pop)
        constexpr int kLobbyCreated = 513;
        constexpr int kLobbyEnter = 504;
        constexpr int kGameLobbyJoinRequested = 333;

        constexpr int kResultOK = 1;
        constexpr uint32_t kEnterSuccess = 1;
        constexpr int kLobbyTypeFriendsOnly = 1;
        constexpr int kSendReliable = 8;
        constexpr int kSendAutoRestartBrokenSession = 32;
        constexpr int kIdentityTypeSteamID = 16;
        constexpr int kFriendFlagImmediate = 4;

        struct Api
        {
            HMODULE mod{};
            void* matchmaking{};
            void* friends{};
            void* user{};
            void* messages{};
            void* utils{};

            void (*RunCallbacks)();
            void (*RegisterCallback)(CCallbackBase*, int);
            void (*UnregisterCallback)(CCallbackBase*);
            void (*RegisterCallResult)(CCallbackBase*, SteamAPICall_t);
            void (*UnregisterCallResult)(CCallbackBase*, SteamAPICall_t);

            SteamAPICall_t (*CreateLobby)(void*, int, int);
            SteamAPICall_t (*JoinLobby)(void*, uint64_t);
            void (*LeaveLobby)(void*, uint64_t);
            int (*GetNumLobbyMembers)(void*, uint64_t);
            uint64_t (*GetLobbyMemberByIndex)(void*, uint64_t, int);
            uint64_t (*GetLobbyOwner)(void*, uint64_t);
            bool (*SetLobbyData)(void*, uint64_t, const char*, const char*);

            void (*ActivateGameOverlayInviteDialog)(void*, uint64_t);
            const char* (*GetPersonaName)(void*);
            const char* (*GetFriendPersonaName)(void*, uint64_t);
            uint64_t (*GetSteamID)(void*);
            // Optional: without these there is only no Join button.
            int (*GetFriendCount)(void*, int);
            uint64_t (*GetFriendByIndex)(void*, int, int);
            bool (*GetFriendGamePlayed)(void*, uint64_t, FriendGameInfo_t*);
            bool (*IsOverlayEnabled)(void*);
            uint32_t (*GetAppID)(void*);

            int (*SendMessageToUser)(void*, const void* identity, const void* data, uint32_t size, int flags, int channel);
            int (*ReceiveMessagesOnChannel)(void*, int channel, void** out, int max);
            bool (*AcceptSessionWithUser)(void*, const void* identity);
            bool (*CloseSessionWithUser)(void*, const void* identity);
            void (*MessageRelease)(void*);
        };
        Api g_api;
        bool g_loaded = false;

        template<typename T>
        bool get(T& fn, const char* name, std::string& missing)
        {
            fn = reinterpret_cast<T>(GetProcAddress(g_api.mod, name));
            if (!fn) missing += std::string(missing.empty() ? "" : ", ") + name;
            return fn != nullptr;
        }

        // SteamNetworkingIdentity for a Steam user: type, size, then the 64-bit id (136 bytes).
        struct Identity
        {
            alignas(8) uint8_t bytes[136]{};
            explicit Identity(uint64_t sid)
            {
                const int32_t type = kIdentityTypeSteamID, size = 8;
                std::memcpy(bytes, &type, 4);
                std::memcpy(bytes + 4, &size, 4);
                std::memcpy(bytes + 8, &sid, 8);
            }
        };

        // One-shot API call result.
        template<typename T, int K>
        class CallResult : public CCallbackBase
        {
          public:
            using Fn = std::function<void(const T&, bool io_failure)>;
            ~CallResult() { cancel(); }
            void set(SteamAPICall_t call, Fn fn)
            {
                cancel();
                m_call = call;
                m_fn = std::move(fn);
                m_iCallback = K;
                g_api.RegisterCallResult(this, call);
            }
            void cancel()
            {
                if (m_call && g_loaded) g_api.UnregisterCallResult(this, m_call);
                m_call = 0;
            }
            void Run(void* p) override { finish(p, false); }
            void Run(void* p, bool io, SteamAPICall_t call) override
            {
                if (call == m_call) finish(p, io);
            }
            int GetCallbackSizeBytes() override { return sizeof(T); }

          private:
            void finish(void* p, bool io)
            {
                m_call = 0; // Steam drops the registration after dispatch
                if (m_fn) m_fn(*static_cast<const T*>(p), io);
            }
            SteamAPICall_t m_call{0};
            Fn m_fn;
        };

        // Persistent callback.
        template<typename T, int K>
        class Callback : public CCallbackBase
        {
          public:
            using Fn = std::function<void(const T&)>;
            explicit Callback(Fn fn) : m_fn(std::move(fn))
            {
                m_iCallback = K;
                if (g_loaded)
                {
                    g_api.RegisterCallback(this, K);
                    m_registered = true;
                }
            }
            ~Callback()
            {
                if (m_registered && g_loaded) g_api.UnregisterCallback(this);
            }
            void Run(void* p) override { m_fn(*static_cast<const T*>(p)); }
            void Run(void* p, bool, SteamAPICall_t) override { m_fn(*static_cast<const T*>(p)); }
            int GetCallbackSizeBytes() override { return sizeof(T); }

          private:
            Fn m_fn;
            bool m_registered{false};
        };
    } // namespace

    bool load(std::string& error)
    {
        if (g_loaded) return true;
        g_api.mod = GetModuleHandleA("steam_api64.dll");
        if (!g_api.mod)
        {
            error = "steam_api64.dll is not loaded (game not started through Steam?)";
            return false;
        }
        std::string missing;
        bool ok = true;
        void* (*mm)() = nullptr;
        void* (*fr)() = nullptr;
        void* (*us)() = nullptr;
        void* (*nm)() = nullptr;
        ok &= get(mm, "SteamAPI_SteamMatchmaking_v009", missing);
        ok &= get(fr, "SteamAPI_SteamFriends_v017", missing);
        ok &= get(us, "SteamAPI_SteamUser_v021", missing);
        ok &= get(nm, "SteamAPI_SteamNetworkingMessages_SteamAPI_v002", missing);
        ok &= get(g_api.RunCallbacks, "SteamAPI_RunCallbacks", missing);
        ok &= get(g_api.RegisterCallback, "SteamAPI_RegisterCallback", missing);
        ok &= get(g_api.UnregisterCallback, "SteamAPI_UnregisterCallback", missing);
        ok &= get(g_api.RegisterCallResult, "SteamAPI_RegisterCallResult", missing);
        ok &= get(g_api.UnregisterCallResult, "SteamAPI_UnregisterCallResult", missing);
        ok &= get(g_api.CreateLobby, "SteamAPI_ISteamMatchmaking_CreateLobby", missing);
        ok &= get(g_api.JoinLobby, "SteamAPI_ISteamMatchmaking_JoinLobby", missing);
        ok &= get(g_api.LeaveLobby, "SteamAPI_ISteamMatchmaking_LeaveLobby", missing);
        ok &= get(g_api.GetNumLobbyMembers, "SteamAPI_ISteamMatchmaking_GetNumLobbyMembers", missing);
        ok &= get(g_api.GetLobbyMemberByIndex, "SteamAPI_ISteamMatchmaking_GetLobbyMemberByIndex", missing);
        ok &= get(g_api.GetLobbyOwner, "SteamAPI_ISteamMatchmaking_GetLobbyOwner", missing);
        ok &= get(g_api.SetLobbyData, "SteamAPI_ISteamMatchmaking_SetLobbyData", missing);
        ok &= get(g_api.ActivateGameOverlayInviteDialog, "SteamAPI_ISteamFriends_ActivateGameOverlayInviteDialog", missing);
        ok &= get(g_api.GetPersonaName, "SteamAPI_ISteamFriends_GetPersonaName", missing);
        ok &= get(g_api.GetFriendPersonaName, "SteamAPI_ISteamFriends_GetFriendPersonaName", missing);
        ok &= get(g_api.GetSteamID, "SteamAPI_ISteamUser_GetSteamID", missing);
        ok &= get(g_api.SendMessageToUser, "SteamAPI_ISteamNetworkingMessages_SendMessageToUser", missing);
        ok &= get(g_api.ReceiveMessagesOnChannel, "SteamAPI_ISteamNetworkingMessages_ReceiveMessagesOnChannel", missing);
        ok &= get(g_api.AcceptSessionWithUser, "SteamAPI_ISteamNetworkingMessages_AcceptSessionWithUser", missing);
        ok &= get(g_api.CloseSessionWithUser, "SteamAPI_ISteamNetworkingMessages_CloseSessionWithUser", missing);
        ok &= get(g_api.MessageRelease, "SteamAPI_SteamNetworkingMessage_t_Release", missing);
        if (!ok)
        {
            error = "missing Steam exports: " + missing;
            return false;
        }
        g_api.matchmaking = mm();
        g_api.friends = fr();
        g_api.user = us();
        g_api.messages = nm();
        if (!g_api.matchmaking || !g_api.friends || !g_api.user || !g_api.messages)
        {
            error = "Steam interfaces unavailable (Steam not initialised?)";
            return false;
        }
        std::string optional;
        void* (*ut)() = nullptr;
        bool extra = get(ut, "SteamAPI_SteamUtils_v010", optional);
        extra &= get(g_api.GetFriendCount, "SteamAPI_ISteamFriends_GetFriendCount", optional);
        extra &= get(g_api.GetFriendByIndex, "SteamAPI_ISteamFriends_GetFriendByIndex", optional);
        extra &= get(g_api.GetFriendGamePlayed, "SteamAPI_ISteamFriends_GetFriendGamePlayed", optional);
        extra &= get(g_api.IsOverlayEnabled, "SteamAPI_ISteamUtils_IsOverlayEnabled", optional);
        extra &= get(g_api.GetAppID, "SteamAPI_ISteamUtils_GetAppID", optional);
        g_api.utils = extra ? ut() : nullptr;
        g_loaded = true;
        return true;
    }

    bool loaded() { return g_loaded; }

    uint64_t my_id() { return g_loaded ? g_api.GetSteamID(g_api.user) : 0; }

    std::string my_name()
    {
        const char* n = g_loaded ? g_api.GetPersonaName(g_api.friends) : nullptr;
        return n ? n : "player";
    }

    std::string name_of(uint64_t sid)
    {
        const char* n = g_loaded ? g_api.GetFriendPersonaName(g_api.friends, sid) : nullptr;
        return n ? n : std::to_string(sid);
    }

    void run_callbacks()
    {
        if (g_loaded) g_api.RunCallbacks();
    }

    bool overlay_on() { return !g_loaded || !g_api.utils || g_api.IsOverlayEnabled(g_api.utils); }

    std::vector<FriendLobby> friend_lobbies()
    {
        std::vector<FriendLobby> out;
        if (!g_loaded || !g_api.utils) return out;
        const uint32_t app = g_api.GetAppID(g_api.utils);
        const int n = g_api.GetFriendCount(g_api.friends, kFriendFlagImmediate);
        for (int i = 0; i < n; ++i)
        {
            const uint64_t sid = g_api.GetFriendByIndex(g_api.friends, i, kFriendFlagImmediate);
            FriendGameInfo_t info{};
            if (!sid || !g_api.GetFriendGamePlayed(g_api.friends, sid, &info)) continue;
            if ((info.m_gameID & 0xFFFFFF) != app || !info.m_steamIDLobby) continue;
            bool known = false;
            for (const auto& l : out) known = known || l.lobby == info.m_steamIDLobby;
            if (!known) out.push_back({info.m_steamIDLobby, name_of(sid)});
        }
        return out;
    }

    std::string friends_summary()
    {
        if (!g_loaded || !g_api.utils) return "not available";
        const uint32_t app = g_api.GetAppID(g_api.utils);
        const int n = g_api.GetFriendCount(g_api.friends, kFriendFlagImmediate);
        int playing = 0, here = 0;
        for (int i = 0; i < n; ++i)
        {
            FriendGameInfo_t info{};
            if (!g_api.GetFriendGamePlayed(g_api.friends, g_api.GetFriendByIndex(g_api.friends, i, kFriendFlagImmediate), &info)) continue;
            ++playing;
            if ((info.m_gameID & 0xFFFFFF) == app) ++here;
        }
        return "app " + std::to_string(app) + ", " + std::to_string(n) + " friends, " + std::to_string(playing) + " in a game, " +
               std::to_string(here) + " in this one, overlay " + (overlay_on() ? "on" : "off");
    }

    // ---------------- Lobby ----------------
    // What to tell the player about an EChatRoomEnterResponse.
    static std::string why_not_entered(uint32_t response, bool io_failure)
    {
        if (io_failure) return "Steam didn't answer. Check your connection and try again.";
        switch (response)
        {
        case 2: return "that session has ended. Ask the host for a new invite.";
        case 3: return "Steam doesn't allow it. Ask the host for an invite.";
        case 4: return "the session is full.";
        case 7: return "Steam limits this account (it may need a purchase first).";
        case 10:
        case 11: return "one of the players there has blocked the other on Steam.";
        case 15: return "too many tries. Wait a minute and try again.";
        default: return "Steam refused (error " + std::to_string(response) + "). Ask the host for a new invite.";
        }
    }

    struct Lobby::Impl
    {
        CallResult<LobbyCreated_t, kLobbyCreated> created;
        CallResult<LobbyEnter_t, kLobbyEnter> entered;
        std::unique_ptr<Callback<GameLobbyJoinRequested_t, kGameLobbyJoinRequested>> join_requested;
    };

    Lobby::Lobby() : m_impl(std::make_unique<Impl>())
    {
        m_impl->join_requested = std::make_unique<Callback<GameLobbyJoinRequested_t, kGameLobbyJoinRequested>>(
            [this](const GameLobbyJoinRequested_t& r) { handle_join_requested(r.m_steamIDLobby, r.m_steamIDFriend); });
    }

    Lobby::~Lobby()
    {
        leave();
    }

    void Lobby::create(int max_members)
    {
        if (!g_loaded) return;
        leave();
        m_state = "creating";
        const SteamAPICall_t call = g_api.CreateLobby(g_api.matchmaking, kLobbyTypeFriendsOnly, max_members);
        m_impl->created.set(call, [this](const LobbyCreated_t& r, bool io) { handle_created(r.m_eResult, r.m_ulSteamIDLobby, io); });
    }

    void Lobby::join(uint64_t lobby)
    {
        if (!g_loaded) return;
        leave();
        m_state = "joining";
        const SteamAPICall_t call = g_api.JoinLobby(g_api.matchmaking, lobby);
        m_impl->entered.set(call, [this](const LobbyEnter_t& r, bool io) {
            handle_entered(r.m_ulSteamIDLobby, r.m_EChatRoomEnterResponse, io);
        });
    }

    void Lobby::leave()
    {
        if (g_loaded && m_lobby) g_api.LeaveLobby(g_api.matchmaking, m_lobby);
        m_lobby = 0;
        m_state = "idle";
    }

    void Lobby::open_invite_dialog() const
    {
        if (g_loaded && m_lobby) g_api.ActivateGameOverlayInviteDialog(g_api.friends, m_lobby);
    }

    uint64_t Lobby::owner() const
    {
        return (g_loaded && m_lobby) ? g_api.GetLobbyOwner(g_api.matchmaking, m_lobby) : 0;
    }

    std::vector<uint64_t> Lobby::members() const
    {
        std::vector<uint64_t> out;
        if (!g_loaded || !m_lobby) return out;
        const int n = g_api.GetNumLobbyMembers(g_api.matchmaking, m_lobby);
        for (int i = 0; i < n; ++i) out.push_back(g_api.GetLobbyMemberByIndex(g_api.matchmaking, m_lobby, i));
        return out;
    }

    void Lobby::handle_created(int result, uint64_t lobby, bool io_failure)
    {
        if (m_state != "creating") // given up meanwhile
        {
            if (!io_failure && result == kResultOK && lobby) g_api.LeaveLobby(g_api.matchmaking, lobby);
            return;
        }
        if (io_failure || result != kResultOK || !lobby)
        {
            m_state = "idle";
            if (m_on_fail) m_on_fail("Couldn't start co-op: Steam isn't answering. Check your connection and try again.", "lobby creation failed (EResult " + std::to_string(result) + (io_failure ? ", IO failure" : "") + ")");
            return;
        }
        m_lobby = lobby;
        m_state = "owner";
        g_api.SetLobbyData(g_api.matchmaking, lobby, "gcoop", "1");
        g_api.SetLobbyData(g_api.matchmaking, lobby, "host", my_name().c_str());
        if (m_on_ready) m_on_ready(lobby, true);
    }

    void Lobby::handle_entered(uint64_t lobby, uint32_t response, bool io_failure)
    {
        const bool entered = !io_failure && response == kEnterSuccess;
        if (m_state != "joining") // given up meanwhile
        {
            if (entered) g_api.LeaveLobby(g_api.matchmaking, lobby);
            return;
        }
        if (!entered)
        {
            m_state = "idle";
            if (m_on_fail) m_on_fail("Couldn't join: " + why_not_entered(response, io_failure), "could not enter lobby (response " + std::to_string(response) + (io_failure ? ", IO failure" : "") + ")");
            return;
        }
        m_lobby = lobby;
        if (owner() == my_id()) // the host left just before, and Steam passed the lobby on to us
        {
            leave();
            if (m_on_fail) m_on_fail("Couldn't join: that session has just ended.", "the lobby has no host any more");
            return;
        }
        m_state = "member";
        if (m_on_ready) m_on_ready(lobby, false);
    }

    void Lobby::handle_join_requested(uint64_t lobby, uint64_t friend_id)
    {
        if (m_on_invite) m_on_invite(lobby, friend_id);
    }

    // ---------------- Transport ----------------
    namespace
    {
        class LobbyTransport : public net::Transport
        {
          public:
            LobbyTransport(Lobby& lobby, bool host) : m_lobby(lobby), m_host(host), m_owner(lobby.owner()) {}
            ~LobbyTransport() override { close(); }

            bool is_host() const override { return m_host; }

            void send(int peer, const std::string& line) override
            {
                uint64_t sid = 0;
                if (m_host)
                {
                    auto it = m_sid_of.find(peer);
                    if (it == m_sid_of.end()) return;
                    sid = it->second;
                }
                else
                {
                    sid = m_lobby.owner();
                }
                if (!sid || !g_loaded) return;
                Identity id(sid);
                g_api.SendMessageToUser(g_api.messages, id.bytes, line.data(), static_cast<uint32_t>(line.size()),
                                        kSendReliable | kSendAutoRestartBrokenSession, 0);
            }

            void poll(std::vector<net::Event>& out) override
            {
                if (!g_loaded || m_closed) return;
                const uint64_t me = my_id();
                if (m_lobby.id() == 0)
                {
                    if (m_announced) out.push_back({net::Event::Kind::Disconnected, 0, {}});
                    m_closed = true;
                    return;
                }
                // A host that crashed or lost its connection: Steam passes the lobby on.
                if (const uint64_t o = m_lobby.owner(); !m_host && o && m_owner && o != m_owner)
                {
                    out.push_back({net::Event::Kind::Disconnected, 0, {}});
                    return; // the session leaves, which closes this
                }

                if (m_host)
                {
                    // Membership: new members become peers; departed members disconnect.
                    std::set<uint64_t> now;
                    for (uint64_t sid : m_lobby.members())
                        if (sid != me) now.insert(sid);
                    for (uint64_t sid : now)
                    {
                        Identity id(sid);
                        g_api.AcceptSessionWithUser(g_api.messages, id.bytes); // no-op unless a request is pending
                        if (!m_id_of.count(sid))
                        {
                            const int pid = m_next_id++;
                            m_id_of[sid] = pid;
                            m_sid_of[pid] = sid;
                            out.push_back({net::Event::Kind::Connected, pid, {}});
                        }
                    }
                    for (auto it = m_id_of.begin(); it != m_id_of.end();)
                    {
                        if (!now.count(it->first))
                        {
                            Identity id(it->first);
                            g_api.CloseSessionWithUser(g_api.messages, id.bytes);
                            out.push_back({net::Event::Kind::Disconnected, it->second, {}});
                            m_sid_of.erase(it->second);
                            it = m_id_of.erase(it);
                        }
                        else
                        {
                            ++it;
                        }
                    }
                }
                else if (!m_announced)
                {
                    m_announced = true;
                    out.push_back({net::Event::Kind::Connected, 0, {}});
                }

                void* msgs[64];
                const int n = g_api.ReceiveMessagesOnChannel(g_api.messages, 0, msgs, 64);
                const uint64_t owner = m_lobby.owner();
                for (int i = 0; i < n; ++i)
                {
                    auto* m = static_cast<uint8_t*>(msgs[i]);
                    void* data;
                    int32_t size, type;
                    uint64_t sid;
                    std::memcpy(&data, m + 0, 8);
                    std::memcpy(&size, m + 8, 4);
                    std::memcpy(&type, m + 16, 4); // m_identityPeer.m_eType
                    std::memcpy(&sid, m + 24, 8);  // m_identityPeer.m_steamID64
                    int peer = -1;
                    if (type == kIdentityTypeSteamID)
                    {
                        if (m_host)
                        {
                            auto it = m_id_of.find(sid);
                            if (it != m_id_of.end()) peer = it->second;
                        }
                        else if (sid == owner)
                        {
                            peer = 0;
                        }
                    }
                    if (peer >= 0 && data && size > 0)
                    {
                        std::string text(static_cast<const char*>(data), static_cast<size_t>(size));
                        size_t start = 0, nl;
                        while ((nl = text.find('\n', start)) != std::string::npos)
                        {
                            if (nl > start) out.push_back({net::Event::Kind::Line, peer, text.substr(start, nl - start)});
                            start = nl + 1;
                        }
                        if (start < text.size()) out.push_back({net::Event::Kind::Line, peer, text.substr(start)});
                    }
                    g_api.MessageRelease(m);
                }
            }

            void close() override
            {
                if (m_closed) return;
                m_closed = true;
                if (g_loaded)
                {
                    for (auto& [sid, pid] : m_id_of)
                    {
                        Identity id(sid);
                        g_api.CloseSessionWithUser(g_api.messages, id.bytes);
                    }
                    const uint64_t owner = m_lobby.owner();
                    if (!m_host && owner)
                    {
                        Identity id(owner);
                        g_api.CloseSessionWithUser(g_api.messages, id.bytes);
                    }
                }
                m_lobby.leave();
            }

            std::string describe() const override
            {
                return std::string("steam lobby ") + std::to_string(m_lobby.id()) + (m_host ? " (host, " : " (client, ") +
                       std::to_string(m_lobby.members().size()) + " member(s))";
            }

          private:
            Lobby& m_lobby;
            bool m_host;
            uint64_t m_owner; // the host, when we joined
            bool m_announced{false};
            bool m_closed{false};
            std::map<uint64_t, int> m_id_of;
            std::map<int, uint64_t> m_sid_of;
            int m_next_id{1};
        };
    } // namespace

    std::unique_ptr<net::Transport> lobby_transport(Lobby& lobby, bool as_host)
    {
        return std::make_unique<LobbyTransport>(lobby, as_host);
    }
} // namespace steam
