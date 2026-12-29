// GlimmithCoopNative: C++ side of the GlimmithCoop co-op mod.
//
// Current stage: development tooling. Exposes a test bridge (named pipe, see bridge.hpp and
// tools/gcoop.ps1) to read the live puzzle state, apply moves through the game's own code,
// call game functions, and run memory/watchpoint probes. Log lines are prefixed [GCoopN].

#define NOMINMAX
#include <Windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <deque>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <set>
#include <sstream>
#include <vector>

#include <DynamicOutput/DynamicOutput.hpp>
#include <Mod/CppUserModBase.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/FStrProperty.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/FText.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/Property/FEnumProperty.hpp>
#include <Unreal/Hooks/Hooks.hpp>
#include <Unreal/NameTypes.hpp>
#include <Unreal/UObject.hpp>
#include <Unreal/UObjectGlobals.hpp>

#include "bridge.hpp"
#include "game.hpp"
#include "hook.hpp"
#include "hud.hpp"
#include "net.hpp"
#include "probe.hpp"
#include "session.hpp"
#include "steam.hpp"
#include "updater.hpp"

using namespace RC;
using namespace RC::Unreal;

namespace
{
    constexpr size_t kGridObjectSize = 0xBD8;    // UPuzzleGrid
    constexpr size_t kWidgetObjectSize = 0x4B0;  // WBP_PuzzleGrid_C
    constexpr size_t kCubePuzzleDirectory = 0x308;
    constexpr size_t kCubePuzzleFile = 0x318;

    std::string narrow(const std::wstring& w)
    {
        if (w.empty()) return {};
        const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
        std::string s(n, '\0');
        WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
        return s;
    }

    std::wstring widen(const std::string& s)
    {
        if (s.empty()) return {};
        const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
        std::wstring w(n, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
        return w;
    }

    std::string hex(uint64_t v)
    {
        char buf[32];
        snprintf(buf, sizeof(buf), "0x%llx", static_cast<unsigned long long>(v));
        return buf;
    }

    std::string read_fstring(const void* obj, size_t offset)
    {
        auto chars = game::read_tarray<wchar_t>(obj, offset);
        while (!chars.empty() && chars.back() == L'\0') chars.pop_back();
        return narrow(std::wstring(chars.begin(), chars.end()));
    }

    UObject* ptr_prop(UObject* obj, const CharType* name)
    {
        if (!obj) return nullptr;
        auto** p = obj->GetValuePtrByPropertyNameInChain<UObject*>(name);
        return p ? *p : nullptr;
    }

    UObject* puzzle_ui() { return UObjectGlobals::FindFirstOf(STR("PuzzleUIWidget")); }
    // The open puzzle, tracked from BPI_OnEnter/BPI_OnExit (the UI object outlives the puzzle,
    // so PuzzleUIWidget.CurrentPuzzleCube alone can't tell whether a puzzle is open).
    UObject* g_open_cube = nullptr;
    UObject* current_cube() { return g_open_cube; }
    UObject* current_grid() { return ptr_prop(current_cube(), STR("PuzzleGrid")); }
    UObject* current_grid_widget() { return ptr_prop(puzzle_ui(), STR("PuzzleGridWidget")); }

    std::string json_lines(const std::vector<std::string>& lines)
    {
        std::string out = "[";
        for (size_t i = 0; i < lines.size(); ++i)
        {
            if (i) out += ",";
            out += gcoop::json_str(lines[i]);
        }
        return out + "]";
    }

    int to_int(const std::string& s)
    {
        return static_cast<int>(std::stol(s, nullptr, 0));
    }

    // 2D array struct used by UPuzzleGrid: TArray (0x10), int32 at +0x10, int32 row stride at +0x14.
    int32_t stride_of(const void* grid, size_t array_offset)
    {
        return game::read<int32_t>(reinterpret_cast<uintptr_t>(grid) + array_offset + 0x14);
    }

    // Resolve an object reference used by bridge commands:
    //   "null" | "0x<address>" | "/Path/To.Object" (StaticFindObject) | "<ClassName>" (FindFirstOf)
    UObject* resolve_object(const std::string& ref)
    {
        if (ref == "null") return nullptr;
        if (ref.rfind("0x", 0) == 0) return reinterpret_cast<UObject*>(std::stoull(ref, nullptr, 16));
        if (!ref.empty() && ref[0] == '/') return UObjectGlobals::StaticFindObject<UObject*>(nullptr, nullptr, widen(ref).c_str());
        return UObjectGlobals::FindFirstOf(widen(ref));
    }

    std::string object_name(UObject* o)
    {
        return o ? narrow(o->GetFullName()) : std::string("null");
    }

    // All live instances of a native class and its Blueprint subclasses (skips class defaults).
    // FindAllOf matches exact class names only, so it misses BP subclasses like PuzzleCube_C.
    std::vector<UObject*> all_instances_of(const CharType* native_class_path)
    {
        std::vector<UObject*> out;
        auto* cls = UObjectGlobals::StaticFindObject<UClass*>(nullptr, nullptr, native_class_path);
        if (!cls) return out;
        UObjectGlobals::ForEachUObject([&](UObject* o, int32, int32) {
            if (o && o->IsA(cls) && o->GetName().rfind(STR("Default__"), 0) != 0) out.push_back(o);
            return LoopAction::Continue;
        });
        return out;
    }

    std::string puzzle_path(UObject* cube)
    {
        return read_fstring(cube, kCubePuzzleDirectory) + "/" + read_fstring(cube, kCubePuzzleFile);
    }

    std::string base64_encode(const std::vector<uint8_t>& in)
    {
        static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        std::string out;
        out.reserve((in.size() + 2) / 3 * 4);
        for (size_t i = 0; i < in.size(); i += 3)
        {
            const uint32_t n = (in[i] << 16) | ((i + 1 < in.size() ? in[i + 1] : 0) << 8) | (i + 2 < in.size() ? in[i + 2] : 0);
            out += t[(n >> 18) & 63];
            out += t[(n >> 12) & 63];
            out += i + 1 < in.size() ? t[(n >> 6) & 63] : '=';
            out += i + 2 < in.size() ? t[n & 63] : '=';
        }
        return out;
    }

    std::vector<uint8_t> base64_decode(const std::string& in)
    {
        auto val = [](char c) -> int {
            if (c >= 'A' && c <= 'Z') return c - 'A';
            if (c >= 'a' && c <= 'z') return c - 'a' + 26;
            if (c >= '0' && c <= '9') return c - '0' + 52;
            if (c == '+') return 62;
            if (c == '/') return 63;
            return -1;
        };
        std::vector<uint8_t> out;
        uint32_t buf = 0;
        int bits = 0;
        for (char c : in)
        {
            const int v = val(c);
            if (v < 0) continue;
            buf = (buf << 6) | v;
            bits += 6;
            if (bits >= 8)
            {
                bits -= 8;
                out.push_back(static_cast<uint8_t>((buf >> bits) & 0xFF));
            }
        }
        return out;
    }

    // Calls SetText(FText) on a UTextBlock. The FText is made by the game itself
    // (KismetTextLibrary.Conv_StringToText) and handed over bitwise; we never construct or destroy
    // an FText ourselves. (Building one with UE4SS's FText and destroying it corrupted the game's
    // heap, 2026-11-29.) Leaks one small text reference per call, which is fine for menu labels.
    // If label_owner is given, its FText "Label" property is also set (menu buttons rebuild their
    // text from Label when first shown, which would otherwise overwrite SetText).
    std::map<std::wstring, std::vector<uint8_t>> m_text_cache;
    UObject* m_label_font = nullptr;
    // Overlay style (tunable at runtime with overlay-style).
    float m_trail_thick = 8.0f, m_cursor_thick = 8.0f;
    int32_t m_font_size = 24;

    // A game-made FText's bytes for a string (see set_text_block). Cached; never freed.
    const std::vector<uint8_t>& game_text(const std::wstring& text)
    {
        auto it = m_text_cache.find(text);
        if (it != m_text_cache.end()) return it->second;
        auto& out = m_text_cache[text];
        auto* lib = resolve_object("/Script/Engine.Default__KismetTextLibrary");
        auto* conv_fn = lib ? lib->GetFunctionByNameInChain(STR("Conv_StringToText")) : nullptr;
        if (!conv_fn) return out;
        std::vector<uint64_t> storage(static_cast<size_t>(conv_fn->GetParmsSize()) / 8 + 2, 0);
        auto* buf = reinterpret_cast<uint8_t*>(storage.data());
        FProperty *in_prop = nullptr, *ret_prop = nullptr;
        for (FProperty* p : TFieldRange<FProperty>(conv_fn, EFieldIterationFlags::None))
        {
            if (p->HasAnyPropertyFlags(CPF_ReturnParm)) ret_prop = p;
            else if (p->HasAnyPropertyFlags(CPF_Parm)) in_prop = p;
        }
        if (!in_prop || !ret_prop) return out;
        auto* str = new (buf + in_prop->GetOffset_ForInternal()) FString(text.c_str());
        lib->ProcessEvent(conv_fn, buf);
        str->~FString();
        out.assign(buf + ret_prop->GetOffset_ForInternal(), buf + ret_prop->GetOffset_ForInternal() + ret_prop->GetSize());
        return out;
    }

    // Fonts loaded by the game (UFont), for labels. Picked by index (overlay-style font=N).
    std::vector<UObject*> loaded_fonts() { return all_instances_of(STR("/Script/Engine.Font")); }
    UObject* label_font()
    {
        if (!m_label_font)
        {
            auto fonts = loaded_fonts();
            // The game's UI font (a runtime composite font; distance-field fonts don't draw here).
            for (auto* f : fonts)
                if (f->GetFullName().find(STR("UI_ReadableFonts")) != StringType::npos) { m_label_font = f; break; }
            if (!m_label_font && !fonts.empty()) m_label_font = fonts[0];
        }
        return m_label_font;
    }

    void set_text_block(UObject* text_block, const std::wstring& text, UObject* label_owner = nullptr)
    {
        if (!text_block) return;
        auto* set_fn = text_block->GetFunctionByNameInChain(STR("SetText"));
        auto* lib = resolve_object("/Script/Engine.Default__KismetTextLibrary");
        auto* conv_fn = lib ? lib->GetFunctionByNameInChain(STR("Conv_StringToText")) : nullptr;
        if (!set_fn || !conv_fn) return;

        std::vector<uint64_t> conv_storage(static_cast<size_t>(conv_fn->GetParmsSize()) / 8 + 2, 0);
        auto* conv_buf = reinterpret_cast<uint8_t*>(conv_storage.data());
        FProperty* in_prop = nullptr;
        FProperty* ret_prop = nullptr;
        for (FProperty* p : TFieldRange<FProperty>(conv_fn, EFieldIterationFlags::None))
        {
            if (p->HasAnyPropertyFlags(CPF_ReturnParm)) ret_prop = p;
            else if (p->HasAnyPropertyFlags(CPF_Parm)) in_prop = p;
        }
        if (!in_prop || !ret_prop) return;
        auto* str = new (conv_buf + in_prop->GetOffset_ForInternal()) FString(text.c_str());
        lib->ProcessEvent(conv_fn, conv_buf);
        str->~FString();
        if (label_owner)
        {
            // Hand the game-made FText's reference to Label (its old value is leaked, never freed
            // by us). SetText below makes its own copy.
            if (auto* label = label_owner->GetValuePtrByPropertyNameInChain<uint8_t>(STR("Label")))
                std::memcpy(label, conv_buf + ret_prop->GetOffset_ForInternal(), ret_prop->GetSize());
        }

        std::vector<uint64_t> set_storage(static_cast<size_t>(set_fn->GetParmsSize()) / 8 + 2, 0);
        auto* set_buf = reinterpret_cast<uint8_t*>(set_storage.data());
        for (FProperty* p : TFieldRange<FProperty>(set_fn, EFieldIterationFlags::None))
        {
            if (p->HasAnyPropertyFlags(CPF_Parm) && !p->HasAnyPropertyFlags(CPF_ReturnParm))
            {
                std::memcpy(set_buf + p->GetOffset_ForInternal(), conv_buf + ret_prop->GetOffset_ForInternal(), p->GetSize());
                break;
            }
        }
        text_block->ProcessEvent(set_fn, set_buf);
    }

    // Calls obj->fn(object args by parameter name) and returns its UObject* return value (or null).
    UObject* call_obj(UObject* obj, const CharType* fn_name, std::initializer_list<std::pair<const CharType*, UObject*>> args = {})
    {
        if (!obj) return nullptr;
        auto* fn = obj->GetFunctionByNameInChain(fn_name);
        if (!fn) return nullptr;
        std::vector<uint64_t> storage(static_cast<size_t>(fn->GetParmsSize()) / 8 + 2, 0);
        auto* buf = reinterpret_cast<uint8_t*>(storage.data());
        FProperty* ret = nullptr;
        for (FProperty* p : TFieldRange<FProperty>(fn, EFieldIterationFlags::None))
        {
            if (p->HasAnyPropertyFlags(CPF_ReturnParm)) ret = p;
            for (const auto& [name, value] : args)
                if (p->GetName() == name) *reinterpret_cast<UObject**>(buf + p->GetOffset_ForInternal()) = value;
        }
        obj->ProcessEvent(fn, buf);
        return ret ? *reinterpret_cast<UObject**>(buf + ret->GetOffset_ForInternal()) : nullptr;
    }

    FProperty* find_prop(UObject* obj, const CharType* name)
    {
        if (!obj) return nullptr;
        for (FProperty* p : TFieldRange<FProperty>(obj->GetClassPrivate(), EFieldIterationFlags::IncludeSuper))
            if (p->GetName() == name) return p;
        return nullptr;
    }

    bool bool_prop(UObject* obj, const CharType* name)
    {
        FProperty* p = find_prop(obj, name);
        return p && p->IsA<FBoolProperty>() && static_cast<FBoolProperty*>(p)->GetPropertyValueInContainer(obj);
    }

    // dst->setter(src.prop): copies a plain-data property through the destination's one-argument
    // setter (so the widget updates its Slate side too). Skips if the sizes differ.
    void copy_via_setter(UObject* src, const CharType* prop, UObject* dst, const CharType* setter)
    {
        FProperty* p = find_prop(src, prop);
        auto* fn = dst ? dst->GetFunctionByNameInChain(setter) : nullptr;
        if (!p || !fn) return;
        FProperty* arg = nullptr;
        for (FProperty* f : TFieldRange<FProperty>(fn, EFieldIterationFlags::None))
            if (f->HasAnyPropertyFlags(CPF_Parm)) { arg = f; break; }
        if (!arg || arg->GetSize() != p->GetSize()) return;
        std::vector<uint64_t> storage(static_cast<size_t>(fn->GetParmsSize()) / 8 + 2, 0);
        auto* buf = reinterpret_cast<uint8_t*>(storage.data());
        std::memcpy(buf + arg->GetOffset_ForInternal(), reinterpret_cast<uint8_t*>(src) + p->GetOffset_ForInternal(), p->GetSize());
        dst->ProcessEvent(fn, buf);
    }

    // Copies padding, size and alignment from one panel slot to another (same kind of slot).
    void copy_slot(UObject* from, UObject* to)
    {
        if (!from || !to) return;
        copy_via_setter(from, STR("Padding"), to, STR("SetPadding"));
        copy_via_setter(from, STR("Size"), to, STR("SetSize"));
        copy_via_setter(from, STR("HorizontalAlignment"), to, STR("SetHorizontalAlignment"));
        copy_via_setter(from, STR("VerticalAlignment"), to, STR("SetVerticalAlignment"));
    }

    UObject* find_cube_by_path(const std::string& path)
    {
        for (auto* c : all_instances_of(STR("/Script/Geri.PuzzleCube")))
            if (puzzle_path(c) == path) return c;
        return nullptr;
    }

    // The puzzle's record in the active save (keyed by puzzle path), or 0 if it has none yet.
    uintptr_t save_record(const std::string& path)
    {
        auto* pm = UObjectGlobals::FindFirstOf(STR("PuzzleManager"));
        if (!pm) return 0;
        const auto save = game::read<uintptr_t>(reinterpret_cast<uintptr_t>(pm) + game::save_off::kActiveSaveData);
        if (!save) return 0;
        uintptr_t found = 0;
        game::for_each_save_entry(reinterpret_cast<void*>(save + game::save_off::kPuzzleData), [&](uintptr_t elem, uintptr_t v) {
            if (read_fstring(reinterpret_cast<void*>(elem), 0) != path) return false;
            found = v;
            return true;
        });
        return found;
    }

    bool puzzle_solved(const std::string& path)
    {
        const uintptr_t r = save_record(path);
        return r && game::read<uint8_t>(r + game::save_off::kSolved) != 0;
    }

    // Calls obj->fn(args...) through ProcessEvent, converting text args to the parameter types.
    // Supports int, float, bool, byte/enum, FString, FName and object parameters; returns the
    // return value and out-params as JSON. Struct parameters are not supported.
    std::string invoke(UObject* obj, UFunction* fn, const std::vector<std::string>& args)
    {
        const int32_t parms_size = fn->GetParmsSize();
        std::vector<uint64_t> storage(static_cast<size_t>(parms_size) / 8 + 2, 0);
        auto* buf = reinterpret_cast<uint8_t*>(storage.data());
        std::vector<FProperty*> strings_to_free;

        size_t next_arg = 0;
        for (FProperty* p : TFieldRange<FProperty>(fn, EFieldIterationFlags::None))
        {
            if (!p->HasAnyPropertyFlags(CPF_Parm)) continue;
            const bool is_return = p->HasAnyPropertyFlags(CPF_ReturnParm);
            const bool is_out_only = p->HasAnyPropertyFlags(CPF_OutParm) && !p->HasAnyPropertyFlags(CPF_ConstParm) &&
                                     !p->HasAnyPropertyFlags(CPF_ReferenceParm);
            void* where = buf + p->GetOffset_ForInternal();
            if (p->IsA<FStrProperty>())
            {
                new (where) FString();
                strings_to_free.push_back(p);
            }
            if (is_return || is_out_only) continue;
            if (next_arg >= args.size())
            {
                for (auto* s : strings_to_free) static_cast<FString*>(static_cast<void*>(buf + s->GetOffset_ForInternal()))->~FString();
                return gcoop::json_error("missing argument for parameter " + narrow(p->GetName()));
            }
            const std::string& a = args[next_arg++];
            if (p->IsA<FIntProperty>()) *static_cast<int32_t*>(where) = to_int(a);
            else if (p->IsA<FFloatProperty>()) *static_cast<float*>(where) = std::stof(a);
            else if (p->IsA<FBoolProperty>()) static_cast<FBoolProperty*>(p)->SetPropertyValue(where, a == "true" || a == "1");
            else if (p->IsA<FByteProperty>() || p->IsA<FEnumProperty>()) *static_cast<uint8_t*>(where) = static_cast<uint8_t>(to_int(a));
            else if (p->IsA<FStrProperty>()) *static_cast<FString*>(where) = FString(widen(a).c_str());
            else if (p->IsA<FNameProperty>()) *static_cast<FName*>(where) = FName(widen(a).c_str(), FNAME_Add);
            else if (p->IsA<FObjectProperty>()) *static_cast<UObject**>(where) = resolve_object(a);
            else
            {
                for (auto* s : strings_to_free) static_cast<FString*>(static_cast<void*>(buf + s->GetOffset_ForInternal()))->~FString();
                return gcoop::json_error("unsupported parameter type for " + narrow(p->GetName()));
            }
        }

        obj->ProcessEvent(fn, buf);

        std::string out = "{\"ok\":true,\"object\":" + gcoop::json_str(object_name(obj)) + ",\"outputs\":{";
        bool first = true;
        for (FProperty* p : TFieldRange<FProperty>(fn, EFieldIterationFlags::None))
        {
            if (!p->HasAnyPropertyFlags(CPF_ReturnParm | CPF_OutParm)) continue;
            const void* where = buf + p->GetOffset_ForInternal();
            std::string v;
            if (p->IsA<FIntProperty>()) v = std::to_string(*static_cast<const int32_t*>(where));
            else if (p->IsA<FFloatProperty>()) v = std::to_string(*static_cast<const float*>(where));
            else if (p->IsA<FBoolProperty>()) v = static_cast<FBoolProperty*>(p)->GetPropertyValue(where) ? "true" : "false";
            else if (p->IsA<FByteProperty>() || p->IsA<FEnumProperty>()) v = std::to_string(*static_cast<const uint8_t*>(where));
            else if (p->IsA<FStrProperty>()) v = gcoop::json_str(read_fstring(where, 0));
            else if (p->IsA<FNameProperty>()) v = gcoop::json_str(narrow(static_cast<const FName*>(where)->ToString()));
            else if (p->IsA<FObjectProperty>()) v = gcoop::json_str(object_name(*static_cast<UObject* const*>(where)));
            else v = "\"<unsupported type>\"";
            if (!first) out += ",";
            first = false;
            out += gcoop::json_str(narrow(p->GetName())) + ":" + v;
        }
        for (auto* s : strings_to_free) static_cast<FString*>(static_cast<void*>(buf + s->GetOffset_ForInternal()))->~FString();
        return out + "}}";
    }
} // namespace

class GlimmithCoopNative : public CppUserModBase
{
    gcoop::GameThreadQueue m_queue;
    gcoop::TestBridge m_bridge{m_queue};
    DWORD m_game_thread{0};

    std::vector<FName> m_events;
    std::mutex m_journal_mutex;
    std::deque<std::string> m_journal;  // recent puzzle events, newest last
    uint64_t m_journal_seq{0};

    probe::Snapshot m_snapshot;
    bool m_have_snapshot{false};

    std::map<std::string, std::vector<std::vector<uint8_t>>> m_snaps; // grid-snap test command
    uint8_t m_hold_left{1};                                           // hold test command

    // Co-op buttons added to the pause menu (WBP_EscapeMenu): Join <friend> / Host / Invite / Leave.
    enum class MenuAction { Progress, Join, Join2, Host, Invite, Follow, Leave, Update };
    struct MenuButton
    {
        UObject* widget;  // the WBP_MenuButton
        UObject* holder;  // what sits in the column (our SizeBox wrapper, or the button)
        MenuAction action;
        FWeakObjectPtr widget_weak;
        FWeakObjectPtr holder_weak;
    };
    FName m_fn_menu_opened{};
    FName m_fn_menu_click{};
    FName m_fn_construct{};
    UObject* m_menu_owner{nullptr};        // the escape menu our buttons live in
    FWeakObjectPtr m_menu_owner_weak;
    std::vector<MenuButton> m_menu_buttons;

    // "Check for updates" on the settings screen. The pause menu and the main menu each have
    // their own WBP_SettingsMenu, so there can be several.
    struct SettingsButton
    {
        FWeakObjectPtr menu;   // the WBP_SettingsMenu
        FWeakObjectPtr button; // our WBP_MenuButton in it
    };
    std::vector<SettingsButton> m_settings_buttons;

    // The game frees the escape menu (and our buttons with it) when it is closed and garbage
    // collected. Forget pointers that no longer point at a live object; using them crashed
    // 0.9 when a lobby event arrived after the menu was gone.
    bool menu_alive()
    {
        if (!m_menu_owner) return false;
        bool ok = m_menu_owner_weak.Get() == m_menu_owner;
        for (const auto& b : m_menu_buttons)
            ok = ok && b.widget_weak.Get() == b.widget && b.holder_weak.Get() == b.holder;
        if (!ok)
        {
            m_menu_buttons.clear();
            m_menu_owner = nullptr;
            m_menu_owner_weak = static_cast<UObject*>(nullptr);
        }
        return ok;
    }
    bool m_invite_after_host{false};

    // ---- joining ----
    std::vector<steam::FriendLobby> m_friend_lobbies; // friends in co-op we could join now
    std::vector<steam::FriendLobby> m_test_lobbies;   // made up by "net friend-dev" (lobby = local port)
    std::set<uint64_t> m_told_lobbies;                // lobbies the player knows about
    uint64_t m_friends_at{0};
    std::string m_joining_name;                       // who we're joining ("" not known)
    std::string m_other_map;                          // the loaded map when it isn't a campaign map (the main menu)
    std::wstring m_join_status;                       // stays on screen until it no longer applies
    bool m_told_to_load{false};                       // the status asked for a save or campaign to be loaded
    int m_menu_state{0}; // 0 none, 1 client, 2 host, 3 Steam is working on it (last state the buttons were set for)

    // ---- other players' cursors, drawn on the HUD ----
    FName m_fn_draw_hud{};
    hud::HudPainter m_painter;
    UObject* m_painter_hud{nullptr};
    // Puzzle cursors are painted inside the grid widget's OnPaint (the game never runs the HUD's
    // draw hook). We switch on the widget's bHasScriptImplementedPaint so the engine calls it.
    FName m_fn_on_paint{};
    hud::WidgetPainter m_wpainter;
    void* m_paint_enabled_widget{nullptr};
    hud::ParamCall m_get_mouse, m_viewport_size, m_project, m_hit_cursor;
    UObject* m_calls_pc{nullptr};
    size_t m_hit_location_offset{SIZE_MAX};
    uint64_t m_last_cursor_ms{0};
    std::string m_last_cursor_payload;
    // Widget-local pixels -> screen pixels, learned from the local mouse (two far-apart samples
    // per axis). Falls back to "widget scaled to viewport height, centred".
    struct Calib
    {
        void* widget{nullptr};
        bool have_x{false}, have_y{false};
        float lx0{}, sx0{}, lx1{}, sx1{};
        float ly0{}, sy0{}, ly1{}, sy1{};
    } m_calib;

    // "catch-grid-load": arm a watchpoint on the first PuzzleGrid constructed (finds the loader).
    std::atomic<bool> m_catch_grid_load{false};
    std::atomic<uintptr_t> m_caught_grid{0};

    // State for the "enter" command's simulated click (see pump_enter).
    UObject* m_enter_cube{nullptr};
    uint64_t m_enter_started{0};
    int m_enter_phase{0};  // 0 = press pending, 1 = release pending, 2 = holding focus
    bool m_pumping{false}; // game thread only

    hook::Inline m_cursor_hook;
    hook::Inline m_press_hook;
    hook::Inline m_release_hook;
    hook::Inline m_undo_hook;
    hook::Inline m_redo_hook;
    hook::Inline m_outline_hook;
    hook::Inline m_flood_hook;
    actions::Recorder m_recorder;
    std::unique_ptr<session::Session> m_session;

    // Steam
    bool m_steam_ok{false};
    std::string m_steam_error;
    std::unique_ptr<steam::Lobby> m_lobby;
    std::string m_net_note;                // last lobby/connection message for status
    uint64_t m_connect_lobby_at_start{0};  // from +connect_lobby on the command line
    uint64_t m_started_ms{0};
    uint64_t m_last_net_ms{0};

  public:
    GlimmithCoopNative()
    {
        ModName = STR("GlimmithCoopNative");
        ModVersion = widen(session::kModVersion);
        ModDescription = STR("Co-op sync for The Artisan of Glimmith");
        ModAuthors = STR("GlimmithCoop");
    }

    ~GlimmithCoopNative() override
    {
        m_bridge.stop();
        if (m_session) m_session->leave();
        game::g_recorder = nullptr;
        hook::uninstall(m_flood_hook);
        hook::uninstall(m_outline_hook);
        hook::uninstall(m_redo_hook);
        hook::uninstall(m_undo_hook);
        hook::uninstall(m_release_hook);
        hook::uninstall(m_press_hook);
        hook::uninstall(m_cursor_hook);
        if (m_game_thread && probe::armed_address()) probe::disarm(m_game_thread);
        probe::uninstall();
    }

    auto on_unreal_init() -> void override
    {
        const bool native_ok = game::init();
        if (native_ok)
            Output::send<LogLevel::Verbose>(STR("[GCoopN] native game functions verified\n"));
        else
            Output::send<LogLevel::Warning>(STR("[GCoopN] signature mismatch at {:#x}: game build changed, native moves disabled\n"), game::g_bad_rva);

        probe::install();

        if (native_ok)
        {
            // Hook the grid widget's mouse->cursor update so replayed input can supply positions.
            const bool hooked = hook::install(m_cursor_hook, game::g_base + game::kRvaCursorUpdate, game::kCursorUpdateStolen,
                                              reinterpret_cast<void*>(&game::cursor_update_detour));
            if (hooked) game::g_cursor_update_original = m_cursor_hook.trampoline;
            // Hook press/release to capture the local player's gestures.
            const bool hp = hook::install(m_press_hook, game::g_base + game::kRvaPointerPress, game::kPressStolen,
                                          reinterpret_cast<void*>(&game::press_detour));
            if (hp) game::g_press_original = m_press_hook.trampoline;
            const bool hr = hook::install(m_release_hook, game::g_base + game::kRvaPointerRelease, game::kReleaseStolen,
                                          reinterpret_cast<void*>(&game::release_detour));
            if (hr) game::g_release_original = m_release_hook.trampoline;
            // Hook grid undo/redo to capture every path (buttons, keys, drawing undo).
            const bool hu = hook::install(m_undo_hook, game::g_base + game::kRvaGridUndo, game::kUndoRedoStolen,
                                          reinterpret_cast<void*>(&game::undo_detour));
            if (hu) game::g_undo_original = m_undo_hook.trampoline;
            const bool hd = hook::install(m_redo_hook, game::g_base + game::kRvaGridRedo, game::kUndoRedoStolen,
                                          reinterpret_cast<void*>(&game::redo_detour));
            if (hd) game::g_redo_original = m_redo_hook.trampoline;
            // Middle click / OutlineRegion and FloodPaint don't go through press/release.
            const bool ho = hook::install(m_outline_hook, game::g_base + game::kRvaOutlineRegion, game::kOutlineStolen,
                                          reinterpret_cast<void*>(&game::outline_detour));
            if (ho) game::g_outline_original = m_outline_hook.trampoline;
            const bool hf = hook::install(m_flood_hook, game::g_base + game::kRvaFloodPaint, game::kFloodStolen,
                                          reinterpret_cast<void*>(&game::flood_detour));
            if (hf) game::g_flood_original = m_flood_hook.trampoline;
            if (hooked && hp && hr && hu && hd && ho && hf) game::g_recorder = &m_recorder;
            Output::send<LogLevel::Verbose>(STR("[GCoopN] hooks: cursor {} press {} release {} undo {} redo {} outline {} flood {}\n"), hooked, hp,
                                            hr, hu, hd, ho, hf);
        }

        const CharType* names[] = {
            STR("BPI_OnEnter"), STR("BPI_OnExit"), STR("BPI_OnBorderPlaced"), STR("BPI_OnBorderUnplaced"),
            STR("BPI_OnBorderErased"), STR("BPI_OnBorderUnerased"), STR("BPI_OnCellColorChanged"),
            STR("BPI_OnUndo"), STR("BPI_OnRestart"), STR("BPI_OnPuzzleSolved"), STR("BPI_ClearNotesSFX"),
        };
        for (auto* n : names) m_events.emplace_back(n, FNAME_Add);
        m_fn_menu_opened = FName(STR("BP_EscapeMenuOpened"), FNAME_Add);
        m_fn_construct = FName(STR("Construct"), FNAME_Add);
        m_fn_unlock = FName(STR("Unlock"), FNAME_Add);
        m_fn_slots[0] = FName(STR("BndEvt__WBP_MainMenu_Button_80_K2Node_ComponentBoundEvent_0_OnButtonClickedEvent__DelegateSignature"), FNAME_Add);
        m_fn_slots[1] = FName(STR("BndEvt__WBP_MainMenu_Slot2_K2Node_ComponentBoundEvent_1_OnButtonClickedEvent__DelegateSignature"), FNAME_Add);
        m_fn_slots[2] = FName(STR("BndEvt__WBP_MainMenu_Slot3_K2Node_ComponentBoundEvent_2_OnButtonClickedEvent__DelegateSignature"), FNAME_Add);
        m_fn_draw_hud = FName(STR("ReceiveDrawHUD"), FNAME_Add);
        m_fn_on_paint = FName(STR("OnPaint"), FNAME_Add);
        m_fn_menu_click = FName(STR("BndEvt__WBP_MenuButton_Button_109_K2Node_ComponentBoundEvent_2_OnButtonClickedEvent__DelegateSignature"), FNAME_Add);

        // The mod's own work runs between frames. It used to run after any ProcessEvent call, which can
        // be in the middle of the game's own work: opening the host's puzzle while the game was going
        // through its saved puzzles added one to that list and crashed it.
        Hook::RegisterEngineTickPostCallback(
            [this](Hook::TCallbackIterationData<void>&, UEngine*, float, bool) {
                m_ticking = true;
                m_game_thread = GetCurrentThreadId();
                pump();
            },
            {false, true, STR("GlimmithCoopNative"), STR("Pump")});
        Hook::RegisterProcessEventPostCallback(
            [this](Hook::TCallbackIterationData<void>&, UObject* context, UFunction* function, void* parms) {
                m_game_thread = GetCurrentThreadId();
                if (!m_ticking) pump(); // only until the first engine tick
                if (!function) return;
                const FName fn = function->GetFName();
                if (fn == m_fn_on_paint)
                {
                    if (context && context == m_paint_enabled_widget && parms) paint_puzzle_overlay(context, function, parms);
                    else if (context && context == m_map_overlay && parms) paint_map_overlay(function, parms);
                    else if (context && context == m_progress_overlay && parms) paint_progress(function, parms);
                    return;
                }
                if (fn == m_fn_draw_hud)
                {
                    draw_overlay(context); // still inside AHUD::DrawHUD: the canvas is valid
                    return;
                }
                for (int i = 0; i < 3; ++i)
                    if (fn == m_fn_slots[i] && context && context->GetClassPrivate()->GetName() == STR("WBP_MainMenu_C")) m_slot = i + 1;
                if (fn == m_fn_unlock)
                {
                    // The game opened this wall itself (solved here): it's ours to keep now.
                    std::erase_if(m_opened_walls, [&](const OpenedWall& w) { return w.actor.Get() == context; });
                    return;
                }
                if (fn == m_fn_menu_opened)
                {
                    m_progress_open = false;
                    m_queue.post([this, context] { inject_menu_buttons(context); });
                    return;
                }
                if (fn == m_fn_construct)
                {
                    if (context && context->GetClassPrivate()->GetName() == STR("WBP_SettingsMenu_C"))
                    {
                        FWeakObjectPtr weak(context);
                        m_queue.post([this, weak] { inject_settings_button(weak.Get()); });
                    }
                    return;
                }
                if (fn == m_fn_menu_click)
                {
                    for (const auto& b : m_settings_buttons)
                        if (context && b.button.Get() == context) m_queue.post([this] { on_settings_button(); });
                    for (const auto& b : m_menu_buttons)
                        if (b.widget == context)
                        {
                            const MenuAction act = b.action;
                            m_queue.post([this, act] { on_menu_button(act); });
                        }
                    return;
                }
                if (std::find(m_events.begin(), m_events.end(), fn) == m_events.end()) return;
                const std::string name = narrow(function->GetName());
                if (name == "BPI_OnEnter")
                {
                    g_open_cube = context;
                    const std::string path = puzzle_path(context);
                    m_queue.post([this, path] { if (m_session) m_session->on_local_enter(path); });
                }
                else if (name == "BPI_OnExit" && context == g_open_cube)
                {
                    g_open_cube = nullptr;
                    game::g_undo_floor_grid = nullptr;
                    m_queue.post([this] {
                        relock_forced();
                        if (m_session) m_session->on_local_exit();
                    });
                }
                record_event(name);
            },
            {false, true, STR("GlimmithCoopNative"), STR("GamePump")});

        m_started_ms = GetTickCount64();
        if (const int n = gcoop::update::remove_leftovers())
            Output::send<LogLevel::Verbose>(STR("[GCoopN] update: removed {} file(s) left from the last update\n"), n);
        if (gcoop::test_copy_name().empty()) m_steam_ok = steam::load(m_steam_error);
        else m_steam_error = "off in a test copy";
        if (m_steam_ok)
        {
            Output::send<LogLevel::Verbose>(STR("[GCoopN] steam: {} ({})\n"), widen(steam::my_name()), steam::my_id());
            setup_lobby();
            m_connect_lobby_at_start = connect_lobby_from_command_line();
        }
        else
        {
            Output::send<LogLevel::Warning>(STR("[GCoopN] steam unavailable: {}\n"), widen(m_steam_error));
        }
        m_session = std::make_unique<session::Session>(make_game_api(), m_steam_ok ? steam::my_name() : std::string("player"));
        static const FName puzzle_grid_name(STR("PuzzleGrid"), FNAME_Add);
        Hook::RegisterStaticConstructObjectPostCallback(
            [this](auto& data, const FStaticConstructObjectParameters&) {
                if (!m_catch_grid_load) return;
                UObject* obj = data.GetCurrentResolvedReturnValue();
                if (!obj || !obj->GetClassPrivate() || !(obj->GetClassPrivate()->GetNamePrivate() == puzzle_grid_name)) return;
                if (!m_catch_grid_load.exchange(false)) return;
                const uintptr_t addr = reinterpret_cast<uintptr_t>(obj) + game::grid_off::kEdgesH + 8; // TArray Num
                m_caught_grid = reinterpret_cast<uintptr_t>(obj);
                probe::arm(GetCurrentThreadId(), addr);
                if (m_game_thread && m_game_thread != GetCurrentThreadId()) probe::arm(m_game_thread, addr);
            },
            {false, true, STR("GlimmithCoopNative"), STR("CatchGridLoad")});

        register_commands();
        m_bridge.start();
        Output::send<LogLevel::Verbose>(STR("[GCoopN] ready\n"));
    }

  private:
    bool m_ticking{false};

    // Queued work and networking, on the game thread.
    void pump()
    {
        // Work run from here calls ProcessEvent, which can end up here again;
        // never pump recursively (that overflowed the stack once).
        if (m_pumping) return;
        m_pumping = true;
        m_queue.drain();
        if (m_enter_cube) pump_enter();
        const uint64_t now_ms = GetTickCount64();
        if (now_ms - m_last_net_ms >= 10)
        {
            m_last_net_ms = now_ms;
            net_tick(now_ms);
        }
        m_pumping = false;
    }

    // ---------------- cursors ----------------

    void bind_pc_calls(UObject* pc)
    {
        if (!pc || pc == m_calls_pc) return;
        m_calls_pc = pc;
        m_get_mouse.bind(pc, STR("GetMousePosition"));
        m_viewport_size.bind(pc, STR("GetViewportSize"));
        m_project.bind(pc, STR("ProjectWorldLocationToScreen"));
        m_hit_cursor.bind(pc, STR("GetHitResultUnderCursorByChannel"));
        m_hit_location_offset = SIZE_MAX;
        if (auto* hp = m_hit_cursor.prop(STR("HitResult")))
        {
            UScriptStruct* script_struct = static_cast<FStructProperty*>(hp)->GetStruct(); // TObjectPtr -> raw
            auto* st = reinterpret_cast<UStruct*>(script_struct);
            for (FProperty* f : TFieldRange<FProperty>(st, EFieldIterationFlags::IncludeSuper))
                if (f->GetName() == STR("Location")) m_hit_location_offset = f->GetOffset_ForInternal();
        }
    }

    bool mouse_screen(float& x, float& y)
    {
        if (!m_calls_pc || !m_get_mouse.ok()) return false;
        m_get_mouse.clear();
        m_get_mouse.call(m_calls_pc);
        x = m_get_mouse.get<float>(STR("LocationX"));
        y = m_get_mouse.get<float>(STR("LocationY"));
        return m_get_mouse.get<bool>(STR("ReturnValue"));
    }

    void calib_add(void* widget, float lx, float ly, float sx, float sy)
    {
        if (widget != m_calib.widget) m_calib = Calib{widget};
        auto widen_axis = [](bool& have, float& l0, float& s0, float& l1, float& s1, float l, float s) {
            if (!have && l0 == 0 && l1 == 0) { l0 = l1 = l; s0 = s1 = s; return; }
            if (l < l0) { l0 = l; s0 = s; }
            if (l > l1) { l1 = l; s1 = s; }
            have = (l1 - l0) > 100.0f;
        };
        widen_axis(m_calib.have_x, m_calib.lx0, m_calib.sx0, m_calib.lx1, m_calib.sx1, lx, sx);
        widen_axis(m_calib.have_y, m_calib.ly0, m_calib.sy0, m_calib.ly1, m_calib.sy1, ly, sy);
    }

    // Grid units -> screen pixels for the open puzzle's grid widget.
    bool grid_to_screen(void* gw, float gx, float gy, float& sx, float& sy)
    {
        const auto w = reinterpret_cast<uintptr_t>(gw);
        const float ox = game::read<float>(w + 0x368), oy = game::read<float>(w + 0x36C), scale = game::read<float>(w + 0x370);
        const float lx = ox + gx * scale, ly = oy + gy * scale;
        float vw = 0, vh = 0;
        if (m_calls_pc && m_viewport_size.ok())
        {
            m_viewport_size.clear();
            m_viewport_size.call(m_calls_pc);
            vw = static_cast<float>(m_viewport_size.get<int32_t>(STR("SizeX")));
            vh = static_cast<float>(m_viewport_size.get<int32_t>(STR("SizeY")));
        }
        const float ww = game::read<float>(w + 0x360), wh = game::read<float>(w + 0x364);
        const float k = (wh > 0 && vh > 0) ? vh / wh : 1.0f;
        if (gw == m_calib.widget && m_calib.have_x)
            sx = m_calib.sx0 + (lx - m_calib.lx0) * (m_calib.sx1 - m_calib.sx0) / (m_calib.lx1 - m_calib.lx0);
        else
            sx = vw / 2 + (lx - ww / 2) * k;
        if (gw == m_calib.widget && m_calib.have_y)
            sy = m_calib.sy0 + (ly - m_calib.ly0) * (m_calib.sy1 - m_calib.sy0) / (m_calib.ly1 - m_calib.ly0);
        else
            sy = vh / 2 + (ly - wh / 2) * k;
        return vw > 0;
    }

    // Our cursor as a protocol payload: P gx gy pressed | M x y z | N.
    std::string local_cursor_payload()
    {
        bind_pc_calls(UObjectGlobals::FindFirstOf(STR("PlayerController")));
        char buf[96];
        auto* gw = current_grid_widget();
        if (current_cube() && gw && m_session->shared_board())
        {
            const auto w = reinterpret_cast<uintptr_t>(gw);
            float sx, sy;
            if (!game::g_override_widget && mouse_screen(sx, sy))
                calib_add(gw, game::read<float>(w + 0x384), game::read<float>(w + 0x388), sx, sy);
            const bool pressed = game::read<uint8_t>(w + game::widget_off::kMouseState) != 0;
            snprintf(buf, sizeof(buf), "P %.3f %.3f %d", game::read<float>(w + game::widget_off::kCursorX),
                     game::read<float>(w + game::widget_off::kCursorY), pressed ? 1 : 0);
            return buf;
        }
        if (!current_cube() && m_calls_pc && m_hit_cursor.ok() && m_hit_location_offset != SIZE_MAX)
        {
            // The map's ground doesn't block Visibility (0); Camera (1) hits it (tested 2026-11-29).
            bool hit = false;
            for (uint8_t ch : {uint8_t{1}, uint8_t{0}, uint8_t{5}})
            {
                m_hit_cursor.clear();
                m_hit_cursor.set<uint8_t>(STR("TraceChannel"), ch);
                m_hit_cursor.set<bool>(STR("bTraceComplex"), true);
                m_hit_cursor.call(m_calls_pc);
                if ((hit = m_hit_cursor.get<bool>(STR("ReturnValue")))) break;
            }
            if (hit)
            {
                const uint8_t* hr = m_hit_cursor.param(STR("HitResult"));
                float v[3];
                std::memcpy(v, hr + m_hit_location_offset, sizeof(v));
                snprintf(buf, sizeof(buf), "M %.1f %.1f %.1f", v[0], v[1], v[2]);
                return buf;
            }
        }
        return "N";
    }

    // A transparent full-screen widget of our own, for drawing other players' cursors on the map.
    // It's a bare UUserWidget (no content): the class is abstract, so the flag is lifted for the
    // Create call. Re-made when the player controller changes (new world).
    void ensure_map_overlay()
    {
        auto* pc = UObjectGlobals::FindFirstOf(STR("PlayerController"));
        if (!pc || pc == m_map_overlay_pc) return;
        if (m_map_overlay)
        {
            // Rooted below, so still alive: take it off the old viewport and let GC have it.
            hud::ParamCall remove;
            if (remove.bind(m_map_overlay, STR("RemoveFromParent"))) remove.call(m_map_overlay);
            m_map_overlay->ClearRootSet();
        }
        m_map_overlay = nullptr;
        m_map_overlay_pc = nullptr;
        // While a map loads, its player controller exists before it belongs to a local player and
        // Create returns nothing. Keep trying, or this map never gets cursors, badges or messages.
        const uint64_t now = GetTickCount64();
        if (now - m_map_overlay_tried < 250) return;
        m_map_overlay_tried = now;
        auto* w = create_overlay(pc, 900); // above the Esc menu, whose haze would hide the messages
        if (!w)
        {
            if (!m_map_overlay_failed) Output::send<LogLevel::Warning>(STR("[GCoopN] map overlay: not ready yet, will retry\n"));
            m_map_overlay_failed = true;
            return;
        }
        m_map_overlay_failed = false;
        m_map_overlay = w;
        m_map_overlay_pc = pc;
        m_map_overlay_made = GetTickCount64();
        m_project_widget.bind(resolve_object("/Script/UMG.Default__WidgetLayoutLibrary"), STR("ProjectWorldLocationToWidgetPosition"));
        Output::send<LogLevel::Verbose>(STR("[GCoopN] map overlay created\n"));
    }

    // An empty full-screen widget to draw on, which lets clicks through. Null while a map loads.
    UObject* create_overlay(UObject* pc, int32_t z_order)
    {
        auto* lib = resolve_object("/Script/UMG.Default__WidgetBlueprintLibrary");
        auto* cls = UObjectGlobals::StaticFindObject<UClass*>(nullptr, nullptr, STR("/Script/UMG.UserWidget"));
        if (!lib || !cls) return nullptr;
        hud::ParamCall create;
        if (!create.bind(lib, STR("Create"))) return nullptr;
        create.set<UObject*>(STR("WorldContextObject"), pc);
        create.set<UObject*>(STR("WidgetType"), cls);
        create.set<UObject*>(STR("OwningPlayer"), pc);
        uint32_t& flags = cls->GetClassFlags();
        const uint32_t saved = flags;
        flags &= ~0x1u; // CLASS_Abstract
        create.call(lib);
        flags = saved;
        auto* w = create.get<UObject*>(STR("ReturnValue"));
        if (!w) return nullptr;
        // Nothing the GC sees holds this widget (the viewport keeps only its Slate side), so
        // without this it is collected about a minute later and m_map_overlay dangles.
        w->SetRootSet();
        for (FProperty* p : TFieldRange<FProperty>(w->GetClassPrivate(), EFieldIterationFlags::IncludeSuper))
            if (p->GetName() == STR("bHasScriptImplementedPaint") && p->IsA<FBoolProperty>())
                static_cast<FBoolProperty*>(p)->SetPropertyValueInContainer(w, true);
        hud::ParamCall vis, add;
        if (vis.bind(w, STR("SetVisibility"))) { vis.set<uint8_t>(STR("InVisibility"), 3); vis.call(w); } // HitTestInvisible
        if (add.bind(w, STR("AddToViewport"))) { add.set<int32_t>(STR("ZOrder"), z_order); add.call(w); }
        return w;
    }
    UObject* m_map_overlay{nullptr};
    UObject* m_map_overlay_pc{nullptr};
    uint64_t m_map_overlay_tried{0};
    uint64_t m_map_overlay_made{0};
    bool m_map_overlay_failed{false};
    hud::ParamCall m_project_widget;

    // A puzzle this save had not unlocked, opened to follow the host (game::enter_cube forced
    // its unlocked byte). Locked again once closed, unless it was solved meanwhile, so co-op
    // never changes which puzzles a save can reach on its own.
    UObject* m_forced_cube{nullptr};
    std::string m_forced_path;

    void relock_forced()
    {
        if (!m_forced_cube) return;
        UObject* cube = find_cube_by_path(m_forced_path); // still loaded (and the same object)?
        if (cube == m_forced_cube && !puzzle_solved(m_forced_path))
        {
            *reinterpret_cast<uint8_t*>(reinterpret_cast<uintptr_t>(cube) + game::kCubeUnlocked) = 0;
            net_note("locked " + m_forced_path + " again (not solved)");
        }
        else if (cube == m_forced_cube)
            net_note("kept " + m_forced_path + " unlocked: solved in co-op");
        m_forced_cube = nullptr;
        m_forced_path.clear();
    }

    // On-screen co-op messages (joined, left, version mismatch...), newest last, drawn at the
    // top of the screen by the overlay widget for a few seconds each.
    struct Notice
    {
        std::wstring text;
        uint64_t until;
    };
    std::deque<Notice> m_notices;
    static constexpr uint64_t kNoticeMs = 9000;

    void post_notice(const std::string& msg)
    {
        m_notices.push_back({widen(msg), GetTickCount64() + kNoticeMs});
        while (m_notices.size() > 3) m_notices.pop_front();
        Output::send<LogLevel::Verbose>(STR("[GCoopN] notice: {}\n"), widen(msg));
    }

    // The painted widget's local size. FPaintContext's first member is
    // `const FGeometry& AllottedGeometry` (a pointer here), and FGeometry starts with its Size.
    static void paint_size(const uint8_t* ctx, float size[2])
    {
        size[0] = 1920;
        size[1] = 1080;
        const auto* geo = *reinterpret_cast<const float* const*>(ctx);
        if (geo && geo[0] > 100 && geo[0] < 20000 && geo[1] > 100 && geo[1] < 20000)
        {
            size[0] = geo[0];
            size[1] = geo[1];
        }
    }

    // Pixels per UI unit (the geometry's Scale, after its size): about window height / 1080.
    static float paint_scale(const uint8_t* ctx)
    {
        const auto* geo = *reinterpret_cast<const float* const*>(ctx);
        return geo && geo[2] > 0.1f && geo[2] < 10 ? geo[2] : 1.0f;
    }

    // Dark bars with text, centred at the top.
    void paint_notices(uint8_t* ctx, size_t ctx_size)
    {
        const uint64_t now = GetTickCount64();
        while (!m_notices.empty() && m_notices.front().until < now) m_notices.pop_front();
        if (m_notices.empty() && m_join_status.empty()) return;
        float size[2];
        paint_size(ctx, size);
        const int32_t font = m_font_size;
        const float line_h = font * 1.9f;
        float y = size[1] * 0.06f;
        const auto bar = [&](const std::wstring& text) {
            const float w = static_cast<float>(text.size()) * font * 0.55f + font * 2.0f;
            const float x0 = (size[0] - w) / 2, x1 = x0 + w, yc = y + line_h / 2;
            // Thickness is in pixels and renders at about 0.7 of the value given.
            m_wpainter.line(ctx, ctx_size, x0, yc, x1, yc, {0.04f, 0.04f, 0.07f, 0.78f}, line_h * 1.45f * paint_scale(ctx));
            const auto& label = game_text(text);
            const float ty = yc - font * 0.72f;
            m_wpainter.text_font(ctx, ctx_size, label, x0 + font + 2, ty + 2, label_font(), font, {0, 0, 0, 0.9f});
            m_wpainter.text_font(ctx, ctx_size, label, x0 + font, ty, label_font(), font, {0.96f, 0.93f, 0.84f, 1});
            y += line_h + 8;
        };
        if (!m_join_status.empty()) bar(m_join_status);
        for (const auto& n : m_notices) bar(n.text);
    }

    // ---------------- completion badges ----------------
    // Every player's solved puzzles travel as file stems ("0763"); the map shows one small
    // square per player (in their colour) above each puzzle they have solved.

    static std::string puzzle_stem(const std::string& path)
    {
        const auto slash = path.find_last_of('/');
        std::string s = slash == std::string::npos ? path : path.substr(slash + 1);
        if (s.size() > 4 && s.compare(s.size() - 4, 4, ".puz") == 0) s.resize(s.size() - 4);
        return s;
    }

    // Our solved puzzles from the active save, sorted, comma-separated.
    std::string my_done_list()
    {
        auto* pm = UObjectGlobals::FindFirstOf(STR("PuzzleManager"));
        if (!pm) return {};
        const auto save = game::read<uintptr_t>(reinterpret_cast<uintptr_t>(pm) + game::save_off::kActiveSaveData);
        if (!save) return {};
        std::set<std::string> stems;
        game::for_each_save_entry(reinterpret_cast<void*>(save + game::save_off::kPuzzleData), [&](uintptr_t elem, uintptr_t v) {
            if (game::read<uint8_t>(v + game::save_off::kSolved)) stems.insert(puzzle_stem(read_fstring(reinterpret_cast<void*>(elem), 0)));
            return false;
        });
        std::string out;
        for (const auto& s : stems) out += (out.empty() ? "" : ",") + s;
        return out;
    }

    uint64_t m_last_done_ms{0};
    // ---------------- colour wheel (palette) ----------------
    // UPuzzleUIWidget.CustomPalette (TSet<int32> at +0x2D8) is the colour wheel's colours; the UI
    // mirrors it into the grid, whose auto colour picks from it. Players with different
    // wheels get different glass colours from the same merge, so the wheel is synced as an
    // ordered PALETTE action: the host's on entering a puzzle or when someone joins, and anyone's
    // when they change it.
    static constexpr size_t kUiCustomPalette = 0x2D8;
    std::vector<int32_t> m_palette_last;
    void* m_palette_grid{nullptr};
    size_t m_palette_players{0};

    // Values in the set's own order (the order auto colour counts through them), or sorted.
    static std::vector<int32_t> read_int_set(const void* set, bool sorted = true)
    {
        std::vector<int32_t> out;
        const auto s = reinterpret_cast<uintptr_t>(set);
        const auto data = game::read<uintptr_t>(s + 0x00);
        const auto num = game::read<int32_t>(s + 0x08);
        const auto secondary = game::read<uintptr_t>(s + 0x20);
        const auto num_bits = game::read<int32_t>(s + 0x28);
        if (!data || num <= 0 || num > 1024) return out;
        const uintptr_t bits = secondary ? secondary : s + 0x10;
        for (int32_t i = 0; i < num && i < num_bits; ++i)
            if ((game::read<uint32_t>(bits + (i / 32) * 4) >> (i % 32)) & 1)
                out.push_back(game::read<int32_t>(data + static_cast<uintptr_t>(i) * 12)); // TSetElement<int32>: value, hash next, hash index
        if (sorted) std::sort(out.begin(), out.end());
        return out;
    }

    void push_palette(const std::vector<int32_t>& colors, void* gw)
    {
        actions::Action a;
        a.kind = actions::Action::Kind::Palette;
        a.palette = colors;
        a.depth_after = game::history_depth_of_widget(gw);
        m_recorder.push(std::move(a));
    }

    void palette_tick()
    {
        auto* gw = current_grid_widget();
        auto* ui = puzzle_ui();
        if (!game::g_ok || !game::g_recorder || !gw || !ui || !current_cube() || !m_session->shared_board())
        {
            m_palette_grid = nullptr;
            return;
        }
        auto colors = read_int_set(reinterpret_cast<uint8_t*>(ui) + kUiCustomPalette);
        void* grid = game::read<void*>(reinterpret_cast<uintptr_t>(gw) + game::widget_off::kGrid);
        if (grid != m_palette_grid || m_session->players().size() != m_palette_players)
        {
            m_palette_grid = grid;
            m_palette_players = m_session->players().size();
            m_palette_last = colors;
            if (m_session->is_host())
            {
                apply_palette(colors); // same order as everyone gets
                push_palette(colors, gw);
            }
            return;
        }
        if (colors != m_palette_last)
        {
            m_palette_last = colors;
            apply_palette(colors);
            push_palette(colors, gw);
        }
    }

    std::string apply_palette(const std::vector<int32_t>& target)
    {
        auto* ui = puzzle_ui();
        if (!ui) return gcoop::json_error("no puzzle UI");
        auto* set_fn = ui->GetFunctionByNameInChain(STR("BP_SetPaletteColor"));
        if (!set_fn) return gcoop::json_error("missing BP_SetPaletteColor");
        // The same colours switched on in another order give other auto colours, so the set is
        // always filled in ascending order. Emptying it from the back makes the set hand out its
        // slots from the front again.
        const auto current = read_int_set(reinterpret_cast<uint8_t*>(ui) + kUiCustomPalette, false);
        if (current == target)
        {
            m_palette_last = target;
            return "{\"ok\":true}";
        }
        for (auto it = current.rbegin(); it != current.rend(); ++it) invoke(ui, set_fn, {std::to_string(*it), "false"});
        for (int32_t c : target) invoke(ui, set_fn, {std::to_string(c), "true"});
        if (auto* upd = ui->GetFunctionByNameInChain(STR("BPI_UpdatePalette"))) invoke(ui, upd, {});
        m_palette_last = read_int_set(reinterpret_cast<uint8_t*>(ui) + kUiCustomPalette); // not an echo
        return "{\"ok\":true}";
    }

    void done_tick(uint64_t now)
    {
        if (!m_session || !m_session->active() || now - m_last_done_ms < 2000) return;
        m_last_done_ms = now;
        m_session->set_my_done(my_done_list());
    }

    struct CubeSpot
    {
        std::string stem;
        float loc[3];
    };
    std::vector<CubeSpot> m_cube_spots; // puzzle cubes in the current world (built with the overlay)
    UObject* m_cube_spots_pc{nullptr};

    void build_cube_spots()
    {
        if (m_cube_spots_pc == m_map_overlay_pc) return;
        m_cube_spots_pc = m_map_overlay_pc;
        m_cube_spots.clear();
        for (auto* c : all_instances_of(STR("/Script/Geri.PuzzleCube")))
        {
            hud::ParamCall get_loc;
            if (!get_loc.bind(c, STR("K2_GetActorLocation"))) continue;
            get_loc.call(c);
            CubeSpot spot{puzzle_stem(puzzle_path(c)), {}};
            if (auto* r = get_loc.param(STR("ReturnValue"))) std::memcpy(spot.loc, r, sizeof(spot.loc));
            m_cube_spots.push_back(std::move(spot));
        }
        Output::send<LogLevel::Verbose>(STR("[GCoopN] badges: {} puzzle cubes\n"), m_cube_spots.size());
    }

    // Names of the session's players who have solved the puzzle at path.
    std::vector<std::pair<int, std::string>> solved_by(const std::string& stem)
    {
        std::vector<std::pair<int, std::string>> out;
        if (!m_session) return out;
        for (const auto& [pid, name] : m_session->players())
        {
            auto it = m_session->done().find(pid);
            if (it != m_session->done().end() && it->second.count(stem)) out.emplace_back(pid, name);
        }
        return out;
    }

    std::string done_summary()
    {
        std::string s;
        if (m_session)
            for (const auto& [pid, set] : m_session->done()) s += std::to_string(pid) + ":" + std::to_string(set.size()) + " ";
        return s;
    }

    uint64_t m_dbg_badges_drawn{0}, m_dbg_badge_us{0};
    float m_badge_lift{58.0f}; // pixels above the cube's projected origin
    float m_badge_size{12.0f};

    void paint_badges(uint8_t* ctx, size_t ctx_size)
    {
        if (m_session->done().empty() || !m_project_widget.ok() || !m_map_overlay_pc) return;
        build_cube_spots();
        LARGE_INTEGER t0, t1, freq;
        QueryPerformanceCounter(&t0);
        float size[2];
        paint_size(ctx, size);
        auto* lib = resolve_object("/Script/UMG.Default__WidgetLayoutLibrary");
        const hud::Color edge{0.05f, 0.05f, 0.08f, 0.9f};
        uint64_t drawn = 0;
        for (const auto& spot : m_cube_spots)
        {
            const auto who = solved_by(spot.stem);
            if (who.empty()) continue;
            m_project_widget.clear();
            m_project_widget.set<UObject*>(STR("PlayerController"), m_map_overlay_pc);
            if (auto* p = m_project_widget.param(STR("WorldLocation"))) std::memcpy(p, spot.loc, sizeof(spot.loc));
            m_project_widget.set<bool>(STR("bPlayerViewportRelative"), false);
            m_project_widget.call(lib);
            if (!m_project_widget.get<bool>(STR("ReturnValue"))) continue;
            float pos[2];
            std::memcpy(pos, m_project_widget.param(STR("ScreenPosition")), sizeof(pos));
            if (pos[0] < -20 || pos[1] < -20 || pos[0] > size[0] + 20 || pos[1] > size[1] + 20) continue;
            const float s = m_badge_size, gap = s + 6, y = pos[1] - m_badge_lift;
            float x = pos[0] - (static_cast<float>(who.size()) - 1) * gap / 2;
            for (const auto& [pid, name] : who)
            {
                // A near-zero-length thick line is a filled square: its caps extend it by the
                // thickness, so the length is left out.
                m_wpainter.line(ctx, ctx_size, x - 0.01f, y, x + 0.01f, y, edge, s + 4);
                m_wpainter.line(ctx, ctx_size, x - 0.01f, y, x + 0.01f, y, player_color(pid), s);
                x += gap;
            }
            ++drawn;
        }
        QueryPerformanceCounter(&t1);
        QueryPerformanceFrequency(&freq);
        m_dbg_badges_drawn = drawn;
        m_dbg_badge_us = static_cast<uint64_t>((t1.QuadPart - t0.QuadPart) * 1000000 / freq.QuadPart);
    }

    // The pause menu is showing (badges and cursors would draw over it).
    hud::ParamCall m_menu_in_viewport;
    UObject* m_menu_in_viewport_owner{nullptr};
    bool menu_open()
    {
        if (!menu_alive()) return false;
        if (m_menu_in_viewport_owner != m_menu_owner)
        {
            m_menu_in_viewport_owner = m_menu_owner;
            m_menu_in_viewport.bind(m_menu_owner, STR("IsInViewport"));
        }
        if (!m_menu_in_viewport.ok()) return false;
        m_menu_in_viewport.clear();
        m_menu_in_viewport.call(m_menu_owner);
        return m_menu_in_viewport.get<bool>(STR("ReturnValue"));
    }

    // The Esc menu is on the page with our buttons, not on Settings. Its pages sit in a
    // WidgetSwitcher, which must be showing the branch the Resume button is in.
    bool menu_first_page()
    {
        if (!menu_alive()) return false;
        UObject* child = ptr_prop(m_menu_owner, STR("ResumeButton"));
        for (int i = 0; i < 16 && child; ++i)
        {
            UObject* parent = call_obj(child, STR("GetParent"));
            if (parent && parent->GetClassPrivate()->GetName() == STR("WidgetSwitcher") && call_obj(parent, STR("GetActiveWidget")) != child) return false;
            child = parent;
        }
        return true;
    }

    // Closes the Esc menu as the player would: Back out of Settings, then Resume. Left open, it
    // stays on top of a puzzle the host opens, with both taking clicks.
    void close_menu()
    {
        if (!menu_open()) return;
        if (!menu_first_page())
            if (auto* settings = ptr_prop(m_menu_owner, STR("WBP_SettingsMenu")))
                if (auto* back = settings->GetFunctionByNameInChain(
                        STR("BndEvt__WBP_SettingsMenu_ResumeButton_1_K2Node_ComponentBoundEvent_0_OnClicked__DelegateSignature")))
                    invoke(settings, back, {});
        if (auto* close = m_menu_owner->GetFunctionByNameInChain(STR("BP_Close"))) invoke(m_menu_owner, close, {});
        net_note("closed the menu to follow the host");
    }

    void paint_map_overlay(UFunction* on_paint, void* parms)
    {
        ++m_dbg_map_paints;
        if (!m_wpainter.ok() && !m_wpainter.bind(resolve_object("/Script/UMG.Default__WidgetBlueprintLibrary"))) return;
        uint8_t* ctx = nullptr;
        size_t ctx_size = 0;
        for (FProperty* p : TFieldRange<FProperty>(on_paint, EFieldIterationFlags::None))
            if (p->GetName() == STR("Context"))
            {
                ctx = static_cast<uint8_t*>(parms) + p->GetOffset_ForInternal();
                ctx_size = static_cast<size_t>(p->GetSize());
            }
        if (!ctx) return;
        paint_notices(ctx, ctx_size);
        if (!m_session || !m_session->active() || current_cube() || menu_open()) return;
        paint_badges(ctx, ctx_size);
        if (m_session->cursors().empty()) return;
        if (!m_project_widget.ok() || !m_map_overlay_pc) return;
        auto* lib = resolve_object("/Script/UMG.Default__WidgetLayoutLibrary");
        const hud::Color shadow{0.05f, 0.05f, 0.08f, 0.85f};
        for (const auto& [pid, c] : m_session->cursors())
        {
            if (c.kind != 'M') continue;
            m_project_widget.clear();
            m_project_widget.set<UObject*>(STR("PlayerController"), m_map_overlay_pc);
            float loc[3];
            cursor_pos(c, loc[0], loc[1], loc[2]);
            if (auto* p = m_project_widget.param(STR("WorldLocation"))) std::memcpy(p, loc, sizeof(loc));
            m_project_widget.set<bool>(STR("bPlayerViewportRelative"), false);
            m_project_widget.call(lib);
            if (!m_project_widget.get<bool>(STR("ReturnValue"))) continue;
            float pos[2];
            std::memcpy(pos, m_project_widget.param(STR("ScreenPosition")), sizeof(pos));
            auto name_it = m_session->players().find(pid);
            const std::wstring name = name_it == m_session->players().end() ? L"player" : widen(name_it->second);
            const float x = pos[0], y = pos[1], r = 13.0f;
            const float d[5][2] = {{x, y - r}, {x + r, y}, {x, y + r}, {x - r, y}, {x, y - r}};
            for (int i = 0; i < 4; ++i) m_wpainter.line(ctx, ctx_size, d[i][0], d[i][1], d[i + 1][0], d[i + 1][1], shadow, m_cursor_thick + 3.0f);
            for (int i = 0; i < 4; ++i) m_wpainter.line(ctx, ctx_size, d[i][0], d[i][1], d[i + 1][0], d[i + 1][1], player_color(pid), m_cursor_thick);
            const auto& label = game_text(name);
            const float ty = y - (m_font_size + 6) * 0.75f;
            m_wpainter.text_font(ctx, ctx_size, label, x + r + 7, ty + 2, label_font(), m_font_size + 6, shadow);
            m_wpainter.text_font(ctx, ctx_size, label, x + r + 5, ty, label_font(), m_font_size + 6, player_color(pid));
            ++m_dbg_drawn;
        }
    }

    void cursor_tick(uint64_t now)
    {
        if (!m_notices.empty() || !m_join_status.empty()) ensure_map_overlay();
        if (!m_session || !m_session->active()) return;
        ensure_paint_hook();
        ensure_map_overlay();
        done_tick(now);
        palette_tick();
        m_session->expire_cursors(now);
        if (now - m_last_cursor_ms < 50) return;
        const std::string payload = local_cursor_payload();
        const bool pressed = payload.size() > 2 && payload[0] == 'P' && payload.back() == '1';
        if (payload != m_last_cursor_payload || now - m_last_cursor_ms > 1000 || pressed)
        {
            m_session->send_cursor(payload);
            m_last_cursor_payload = payload;
            m_last_cursor_ms = now;
        }
    }

    // Where to draw a remote cursor now: kCursorDelayMs in the past, between received samples.
    // Returns the playback time used (for cutting the trail).
    static uint64_t cursor_pos(const session::Session::RemoteCursor& c, float& x, float& y, float& z)
    {
        const uint64_t rt = GetTickCount64() - session::Session::kCursorDelayMs;
        if (!c.position_at(rt, x, y, z))
        {
            x = c.x;
            y = c.y;
            z = c.z;
        }
        return rt;
    }

    static hud::Color player_color(int pid, float alpha = 1.0f)
    {
        static const hud::Color colors[] = {
            {0.17f, 0.70f, 0.64f, 1}, // teal (host)
            {0.94f, 0.55f, 0.20f, 1}, // orange
            {0.30f, 0.45f, 0.95f, 1}, // blue
            {0.85f, 0.30f, 0.45f, 1}, // rose
        };
        hud::Color c = colors[((pid % 4) + 4) % 4];
        c.a = alpha;
        return c;
    }

    // Runs inside AHUD::ReceiveDrawHUD (canvas valid): other players' cursors, names and trails.
    // Turns on OnPaint calls for the open puzzle's grid widget (once per widget).
    void ensure_paint_hook()
    {
        auto* gw = current_grid_widget();
        if (!gw || gw == m_paint_enabled_widget) return;
        for (FProperty* p : TFieldRange<FProperty>(gw->GetClassPrivate(), EFieldIterationFlags::IncludeSuper))
        {
            if (p->GetName() == STR("bHasScriptImplementedPaint") && p->IsA<FBoolProperty>())
            {
                static_cast<FBoolProperty*>(p)->SetPropertyValueInContainer(gw, true);
                m_paint_enabled_widget = gw;
                break;
            }
        }
    }

    // Runs inside the grid widget's OnPaint: other players' cursors, names and trails in the
    // widget's local pixels (offset + grid * scale).
    void paint_puzzle_overlay(UObject* gw, UFunction* on_paint, void* parms)
    {
        ++m_dbg_draw_calls;
        if (!m_session || !m_session->active() || !m_session->shared_board()) { m_dbg_last_skip = "not in shared puzzle"; return; }
        if (!m_wpainter.ok() && !m_wpainter.bind(resolve_object("/Script/UMG.Default__WidgetBlueprintLibrary")))
        {
            m_dbg_last_skip = "widget painter not bound";
            return;
        }
        uint8_t* ctx = nullptr;
        size_t ctx_size = 0;
        for (FProperty* p : TFieldRange<FProperty>(on_paint, EFieldIterationFlags::None))
            if (p->GetName() == STR("Context"))
            {
                ctx = static_cast<uint8_t*>(parms) + p->GetOffset_ForInternal();
                ctx_size = static_cast<size_t>(p->GetSize());
            }
        if (!ctx) { m_dbg_last_skip = "no paint context"; return; }
        const auto w = reinterpret_cast<uintptr_t>(gw);
        const float ox = game::read<float>(w + 0x368), oy = game::read<float>(w + 0x36C), scale = game::read<float>(w + 0x370);
        auto to_local = [&](float gx, float gy, float& lx, float& ly) {
            lx = ox + gx * scale;
            ly = oy + gy * scale;
        };
        const hud::Color shadow{0.05f, 0.05f, 0.08f, 0.85f};
        // "Solved by: ..." above the grid, each name in its player's colour.
        if (g_open_cube)
        {
            const auto who = solved_by(puzzle_stem(puzzle_path(g_open_cube)));
            if (!who.empty())
            {
                const int32_t font = m_font_size - 4;
                const float y = (std::max)(4.0f, oy - font * 2.2f);
                // A dark bar like the notices (the grid widget washes out plain text on parchment).
                size_t chars = 11;
                for (const auto& w : who) chars += w.second.size() + 2;
                const float bar_h = font * 1.7f, x0 = ox - font * 0.6f;
                const float x1 = ox + static_cast<float>(chars) * font * 0.55f + font * 0.4f, yc = y + font * 0.72f;
                m_wpainter.line(ctx, ctx_size, x0, yc, x1, yc, {0.04f, 0.04f, 0.07f, 0.78f}, bar_h * 1.45f * paint_scale(ctx));
                float x = ox;
                auto put = [&](const std::wstring& s, hud::Color c) {
                    const auto& t = game_text(s);
                    m_wpainter.text_font(ctx, ctx_size, t, x + 2, y + 2, label_font(), font, shadow);
                    m_wpainter.text_font(ctx, ctx_size, t, x, y, label_font(), font, c);
                    x += static_cast<float>(s.size()) * font * 0.55f;
                };
                put(L"Solved by:", {0.96f, 0.93f, 0.84f, 1});
                x += font * 0.4f;
                for (size_t i = 0; i < who.size(); ++i)
                    put(widen(who[i].second) + (i + 1 < who.size() ? L"," : L""), player_color(who[i].first)), x += font * 0.4f;
            }
        }
        m_dbg_last_skip = m_session->cursors().empty() ? "no remote cursors" : "loop";
        for (const auto& [pid, c] : m_session->cursors())
        {
            if (c.kind != 'P' || c.epoch != m_session->epoch()) continue;
            auto name_it = m_session->players().find(pid);
            const std::wstring name = name_it == m_session->players().end() ? L"player" : widen(name_it->second);
            // trail, up to where the (delayed) cursor is now
            float cgx, cgy, cgz;
            const uint64_t rt = cursor_pos(c, cgx, cgy, cgz);
            float x, y;
            to_local(cgx, cgy, x, y);
            float px = 0, py = 0;
            bool have_prev = false;
            const auto trail_col = player_color(pid, c.pressed ? 0.9f : 0.5f);
            for (size_t i = 0; i < c.trail.size(); ++i)
            {
                if (i < c.trail_t.size() && c.trail_t[i] > rt) break;
                float qx, qy;
                to_local(c.trail[i].first, c.trail[i].second, qx, qy);
                if (have_prev) m_wpainter.line(ctx, ctx_size, px, py, qx, qy, trail_col, m_trail_thick);
                px = qx;
                py = qy;
                have_prev = true;
            }
            if (have_prev && c.pressed) m_wpainter.line(ctx, ctx_size, px, py, x, y, trail_col, m_trail_thick);
            // cursor: a diamond outline with a dark edge, then the name
            const float r = c.pressed ? 10.0f : 8.0f;
            const float d[5][2] = {{x, y - r}, {x + r, y}, {x, y + r}, {x - r, y}, {x, y - r}};
            for (int i = 0; i < 4; ++i)
                m_wpainter.line(ctx, ctx_size, d[i][0], d[i][1], d[i + 1][0], d[i + 1][1], shadow, m_cursor_thick + 3.0f);
            for (int i = 0; i < 4; ++i)
                m_wpainter.line(ctx, ctx_size, d[i][0], d[i][1], d[i + 1][0], d[i + 1][1], player_color(pid), m_cursor_thick);
            const auto& label = game_text(name);
            const float ty = y - m_font_size * 0.75f;
            if (!m_wpainter.text_font(ctx, ctx_size, label, x + r + 7, ty + 2, label_font(), m_font_size, shadow) ||
                !m_wpainter.text_font(ctx, ctx_size, label, x + r + 5, ty, label_font(), m_font_size, player_color(pid)))
            {
                m_wpainter.text(ctx, ctx_size, name, x + r + 5, y - 8, shadow);
                m_wpainter.text(ctx, ctx_size, name, x + r + 4, y - 9, player_color(pid));
            }
            ++m_dbg_drawn;
            m_dbg_last_skip = "drew " + std::to_string(pid) + " at local " + std::to_string(static_cast<int>(x)) + "," +
                              std::to_string(static_cast<int>(y));
        }
    }

    // Diagnostics for the overlay (bridge: overlay-debug).
    uint64_t m_dbg_draw_calls{0}, m_dbg_drawn{0}, m_dbg_map_paints{0};
    std::string m_dbg_last_skip;

    void draw_overlay(UObject* hudobj)
    {
        ++m_dbg_draw_calls;
        if (!m_session || !m_session->active()) { m_dbg_last_skip = "no session"; return; }
        if (m_session->cursors().empty()) { m_dbg_last_skip = "no remote cursors"; return; }
        if (!hudobj) { m_dbg_last_skip = "no hud"; return; }
        if (hudobj != m_painter_hud)
        {
            m_painter_hud = hudobj;
            m_painter.bind(hudobj);
        }
        if (!m_painter.ok()) { m_dbg_last_skip = "painter not bound"; return; }
        bind_pc_calls(UObjectGlobals::FindFirstOf(STR("PlayerController")));
        m_dbg_last_skip = "loop";
        const hud::Color shadow{0.05f, 0.05f, 0.08f, 0.85f};
        auto* gw = current_grid_widget();
        const bool in_shared_puzzle = current_cube() && gw && m_session->shared_board();
        for (const auto& [pid, c] : m_session->cursors())
        {
            auto name_it = m_session->players().find(pid);
            const std::wstring name = name_it == m_session->players().end() ? L"player" : widen(name_it->second);
            float sx = 0, sy = 0;
            if (c.kind == 'P' && in_shared_puzzle && c.epoch == m_session->epoch())
            {
                // trail while they hold the button
                float cgx, cgy, cgz;
                const uint64_t rt = cursor_pos(c, cgx, cgy, cgz);
                float px = 0, py = 0;
                bool have_prev = false;
                for (size_t i = 0; i < c.trail.size(); ++i)
                {
                    if (i < c.trail_t.size() && c.trail_t[i] > rt) break;
                    float qx, qy;
                    grid_to_screen(gw, c.trail[i].first, c.trail[i].second, qx, qy);
                    if (have_prev) m_painter.line(hudobj, px, py, qx, qy, player_color(pid, c.pressed ? 0.9f : 0.5f), 5.0f);
                    px = qx;
                    py = qy;
                    have_prev = true;
                }
                if (!grid_to_screen(gw, cgx, cgy, sx, sy)) continue;
            }
            else if (c.kind == 'M' && !current_cube() && m_project.ok() && m_calls_pc)
            {
                m_project.clear();
                float world[3];
                cursor_pos(c, world[0], world[1], world[2]);
                if (auto* wl = m_project.param(STR("WorldLocation"))) std::memcpy(wl, world, sizeof(world));
                m_project.call(m_calls_pc);
                if (!m_project.get<bool>(STR("ReturnValue"))) continue;
                const uint8_t* sl = m_project.param(STR("ScreenLocation"));
                std::memcpy(&sx, sl, 4);
                std::memcpy(&sy, sl + 4, 4);
            }
            else
            {
                continue;
            }
            ++m_dbg_drawn;
            m_dbg_last_skip = "drew at " + std::to_string(static_cast<int>(sx)) + "," + std::to_string(static_cast<int>(sy));
            const float size = c.pressed ? 18.0f : 14.0f;
            m_painter.rect(hudobj, sx - size / 2 - 2, sy - size / 2 - 2, size + 4, size + 4, shadow);
            m_painter.rect(hudobj, sx - size / 2, sy - size / 2, size, size, player_color(pid));
            m_painter.text(hudobj, name, sx + size / 2 + 5, sy + 2, shadow, 1.25f);
            m_painter.text(hudobj, name, sx + size / 2 + 4, sy + 1, player_color(pid), 1.25f);
        }
    }

    // ---------------- pause-menu buttons ----------------

    // Adds Host / Invite / Leave buttons to the escape menu's button column (once per menu).
    // Layout found 2026-11-29: ResumeButton -> ScaleBox -> SizeBox -> VerticalBox_99 (the column).
    void inject_menu_buttons(UObject* escape)
    {
        if (!escape) return;
        menu_alive();
        if (escape == m_menu_owner && !m_menu_buttons.empty())
        {
            update_menu_buttons();
            return;
        }
        auto* resume = ptr_prop(escape, STR("ResumeButton"));
        auto* pc = UObjectGlobals::FindFirstOf(STR("PlayerController"));
        auto* lib = resolve_object("/Script/UMG.Default__WidgetBlueprintLibrary");
        if (!resume || !pc || !lib) return;
        UObject* column = resume;
        for (int i = 0; i < 6 && column; ++i)
        {
            column = call_obj(column, STR("GetParent"));
            if (column && column->GetClassPrivate()->GetName() == STR("VerticalBox")) break;
        }
        if (!column || column->GetClassPrivate()->GetName() != STR("VerticalBox"))
        {
            Output::send<LogLevel::Warning>(STR("[GCoopN] menu: button column not found; co-op buttons not added\n"));
            return;
        }
        m_menu_buttons.clear();
        m_menu_owner = escape;
        m_menu_owner_weak = escape;
        // The game's wrapper boxes around Resume (SizeBox fixes the size, ScaleBox fits the
        // button into it). Ours get copies of both so they match.
        UObject* tmpl_scale = call_obj(resume, STR("GetParent"));
        UObject* tmpl_size = call_obj(tmpl_scale, STR("GetParent"));
        const bool wrap = tmpl_scale && tmpl_size && tmpl_scale->GetClassPrivate()->GetName() == STR("ScaleBox") &&
                          tmpl_size->GetClassPrivate()->GetName() == STR("SizeBox");
        const std::pair<MenuAction, const wchar_t*> specs[] = {
            {MenuAction::Progress, L"Puzzle progress"}, {MenuAction::Join, L"Join"}, {MenuAction::Join2, L"Join"}, {MenuAction::Host, L"Host co-op"}, {MenuAction::Invite, L"Invite friends"},
            {MenuAction::Follow, L"Follow host's view"}, {MenuAction::Leave, L"Leave co-op"},
            {MenuAction::Update, L"Update GlimmithCoop"}};
        for (const auto& [action, label] : specs)
        {
            auto* button = call_obj(lib, STR("Create"),
                                    {{STR("WorldContextObject"), escape}, {STR("WidgetType"), resume->GetClassPrivate()}, {STR("OwningPlayer"), pc}});
            if (!button) continue;
            set_text_block(ptr_prop(button, STR("ButtonText")), label, button);
            UObject* holder = button;
            if (wrap)
            {
                UObject* outer = tmpl_size->GetOuterPrivate(); // the menu's WidgetTree
                auto* size_box = UObjectGlobals::StaticConstructObject(FStaticConstructObjectParameters(tmpl_size->GetClassPrivate(), outer));
                auto* scale_box = UObjectGlobals::StaticConstructObject(FStaticConstructObjectParameters(tmpl_scale->GetClassPrivate(), outer));
                if (size_box && scale_box)
                {
                    const CharType* sizes[] = {STR("WidthOverride"), STR("HeightOverride"), STR("MinDesiredWidth"),
                                               STR("MinDesiredHeight"), STR("MaxDesiredWidth"), STR("MaxDesiredHeight")};
                    for (const CharType* s : sizes)
                        if (bool_prop(tmpl_size, (StringType(STR("bOverride_")) + s).c_str()))
                            copy_via_setter(tmpl_size, s, size_box, (StringType(STR("Set")) + s).c_str());
                    copy_via_setter(tmpl_scale, STR("Stretch"), scale_box, STR("SetStretch"));
                    copy_via_setter(tmpl_scale, STR("StretchDirection"), scale_box, STR("SetStretchDirection"));
                    copy_via_setter(tmpl_scale, STR("UserSpecifiedScale"), scale_box, STR("SetUserSpecifiedScale")); // 0.9
                    copy_via_setter(resume, STR("RenderTransform"), button, STR("SetRenderTransform")); // shifted 50 px right
                    copy_slot(ptr_prop(resume, STR("Slot")), call_obj(scale_box, STR("AddChild"), {{STR("Content"), button}}));
                    copy_slot(ptr_prop(tmpl_scale, STR("Slot")), call_obj(size_box, STR("AddChild"), {{STR("Content"), scale_box}}));
                    holder = size_box;
                }
            }
            auto* slot = call_obj(column, STR("AddChildToVerticalBox"), {{STR("Content"), holder}});
            if (holder != button) copy_slot(ptr_prop(tmpl_size, STR("Slot")), slot);
            else if (slot) // no wrapper: centre the button in the column
                if (auto* fn = slot->GetFunctionByNameInChain(STR("SetHorizontalAlignment"))) invoke(slot, fn, {"2"}); // HAlign_Center
            m_menu_buttons.push_back({button, holder, action, FWeakObjectPtr(button), FWeakObjectPtr(holder)});
        }
        Output::send<LogLevel::Verbose>(STR("[GCoopN] menu: added {} co-op buttons\n"), m_menu_buttons.size());
        update_menu_buttons();
    }

    // Shows the buttons that make sense right now: Join and Host when not in co-op; Invite for the host;
    // Leave whenever in a session. Also relabels Leave for the host.
    void update_menu_buttons()
    {
        const bool active = m_session && m_session->active();
        const bool host = active && m_session->is_host();
        const bool steam = m_steam_ok && m_lobby;
        const bool busy = lobby_busy();
        if (!menu_alive()) return;
        for (const auto& b : m_menu_buttons)
        {
            bool show = false;
            switch (b.action)
            {
            case MenuAction::Progress:
                show = true;
                set_text_block(ptr_prop(b.widget, STR("ButtonText")), m_progress_open ? L"Hide progress" : L"Puzzle progress", b.widget);
                break;
            case MenuAction::Join:
            case MenuAction::Join2:
            {
                const size_t i = b.action == MenuAction::Join ? 0 : 1;
                show = !active && !busy && i < m_friend_lobbies.size();
                if (!show) break;
                std::wstring name = widen(m_friend_lobbies[i].name);
                if (name.size() > 13) name = name.substr(0, 12) + L"\u2026";
                set_text_block(ptr_prop(b.widget, STR("ButtonText")), L"Join " + name, b.widget);
                break;
            }
            case MenuAction::Host: show = steam && !active && !busy; break;
            case MenuAction::Invite: show = steam && host && m_lobby->id() != 0; break;
            case MenuAction::Follow:
                show = active && !host;
                set_text_block(ptr_prop(b.widget, STR("ButtonText")), m_follow_view ? L"Stop following view" : L"Follow host's view", b.widget);
                break;
            case MenuAction::Leave:
                show = active;
                set_text_block(ptr_prop(b.widget, STR("ButtonText")), host ? L"End co-op" : L"Leave co-op", b.widget);
                break;
            case MenuAction::Update:
            {
                using S = gcoop::update::State;
                const S s = m_updater.state();
                const std::wstring ver = widen(m_updater.latest());
                std::wstring label;
                if (s == S::Available) label = L"Update to " + ver;
                else if (s == S::Downloading) label = L"Updating...";
                else if (s == S::Installed) label = L"Quit to update";
                else if (s == S::Failed && m_update_tried) label = L"Retry update";
                show = !label.empty();
                m_update_label = label;
                if (show) set_text_block(ptr_prop(b.widget, STR("ButtonText")), label, b.widget);
                break;
            }
            }
            if (auto* fn = b.holder->GetFunctionByNameInChain(STR("SetVisibility")))
                invoke(b.holder, fn, {show ? "0" : "1"}); // ESlateVisibility: 0 Visible, 1 Collapsed
        }
    }

    void on_menu_button(MenuAction action)
    {
        if (action == MenuAction::Update)
        {
            using S = gcoop::update::State;
            const S s = m_updater.state();
            if (s == S::Available || s == S::Failed)
            {
                m_update_tried = true;
                m_updater.install();
            }
            else if (s == S::Installed)
            {
                // The new files are in place; they load when the game starts again.
                auto* pc = UObjectGlobals::FindFirstOf(STR("PlayerController"));
                auto* lib = resolve_object("/Script/Engine.Default__KismetSystemLibrary");
                if (pc && lib)
                {
                    if (m_session) m_session->leave();
                    if (m_lobby) m_lobby->leave();
                    call_obj(lib, STR("QuitGame"), {{STR("WorldContextObject"), pc}, {STR("SpecificPlayer"), pc}}); // EQuitPreference::Quit
                }
            }
            update_menu_buttons();
            return;
        }
        if (action == MenuAction::Progress)
        {
            m_progress_open = !m_progress_open;
            m_progress_at = 0;
            update_menu_buttons();
            return;
        }
        if (action == MenuAction::Follow)
        {
            set_follow_view(!m_follow_view);
            return;
        }
        if (action == MenuAction::Join || action == MenuAction::Join2)
        {
            const size_t i = action == MenuAction::Join ? 0 : 1;
            if (i < m_friend_lobbies.size()) join_lobby(m_friend_lobbies[i].lobby, m_friend_lobbies[i].name);
            return;
        }
        if (!m_steam_ok || !m_lobby) return;
        switch (action)
        {
        default: break;
        case MenuAction::Host:
            m_session->leave();
            m_invite_after_host = true;
            m_lobby->create(4);
            net_note("menu: creating Steam lobby...");
            break;
        case MenuAction::Invite:
            invite_friends();
            break;
        case MenuAction::Leave:
            m_session->leave();
            m_lobby->leave();
            net_note("menu: left co-op");
            break;
        }
        update_menu_buttons();
    }

    void net_tick(uint64_t now_ms)
    {
        if (m_steam_ok)
        {
            steam::run_callbacks();
            if (m_connect_lobby_at_start && now_ms - m_started_ms > 5000)
            {
                const uint64_t lobby = m_connect_lobby_at_start;
                m_connect_lobby_at_start = 0;
                join_lobby(lobby, "");
            }
        }
        if (m_session && m_session->active()) m_session->tick(m_recorder.drain());
        join_tick(now_ms);
        cursor_tick(now_ms);
        {
            LARGE_INTEGER t0, t1, hz;
            QueryPerformanceCounter(&t0);
            view_tick(now_ms);
            QueryPerformanceCounter(&t1);
            QueryPerformanceFrequency(&hz);
            const double us = 1e6 * static_cast<double>(t1.QuadPart - t0.QuadPart) / static_cast<double>(hz.QuadPart);
            m_view_us += us;
            m_view_us_max = (std::max)(m_view_us_max, us);
            ++m_view_ticks;
        }
        update_tick();
        progress_tick();

        // Keep the pause-menu buttons in step with the session (it can end on its own, e.g. the
        // host leaves): refresh whenever active/host state changes.
        const int state = !m_session || !m_session->active() ? (lobby_busy() ? 3 : 0) : m_session->is_host() ? 2 : 1;
        if (state != m_menu_state)
        {
            m_menu_state = state;
            if (!m_menu_buttons.empty()) update_menu_buttons();
        }
    }

    // ---------------- puzzle progress ----------------
    // The map's areas are its PuzzleCounters (the stained glass windows): a name and the puzzles that
    // count for it. Solved puzzles per player come from the DONE lists. Windows that count other
    // windows (the finales) have no puzzles of their own and are left out.
    struct Area
    {
        std::wstring name;
        // Phase (the game's UnlockCategory): 0 the main path, 1 extras that open at the area's
        // second goal (silverObjective), 2 extras for after the campaign.
        struct Puzzle { std::string stem; int difficulty; int phase; FWeakObjectPtr cube; };
        std::vector<Puzzle> puzzles;
        int second_goal;
        float x;
    };
    static constexpr int kDifficulties = 7;
    struct ProgressRow
    {
        std::wstring name;
        std::vector<int> solved; // per column; -1 unknown
        int total;               // all puzzles; the ones nobody has open yet are "later"
        int later;
        std::array<int, kDifficulties> level_solved, level_total; // by us, of the open ones
    };
    std::vector<Area> m_areas;
    FWeakObjectPtr m_areas_pc;
    std::vector<std::pair<int, std::wstring>> m_progress_players; // columns: id, name
    std::vector<ProgressRow> m_progress_rows;                     // the last one is the total
    uint64_t m_progress_at{0};
    bool m_progress_open{false};
    UObject* m_progress_overlay{nullptr};
    FWeakObjectPtr m_progress_overlay_pc;

    static int cube_difficulty(UObject* cube)
    {
        hud::ParamCall d;
        if (!d.bind(cube, STR("GetPuzzleDifficulty"))) return 0;
        d.call(cube);
        return d.get<int32_t>(STR("ReturnValue"));
    }

    void build_areas()
    {
        auto* pc = cached(s_view_pc, STR("PlayerController"));
        if (!m_areas.empty() && m_areas_pc.Get() == pc) return;
        m_areas.clear();
        m_areas_pc = FWeakObjectPtr(pc);
        auto* text_lib = resolve_object("/Script/Engine.Default__KismetTextLibrary");
        for (auto* c : all_instances_of(STR("/Script/Geri.PuzzleCounter")))
        {
            auto* cubes = find_prop(c, STR("prerequisites"));
            auto* name = find_prop(c, STR("AreaName"));
            auto* root = ptr_prop(c, STR("RootComponent"));
            auto* loc = find_prop(root, STR("RelativeLocation"));
            if (!cubes || !name || !loc) continue;
            Area area{};
            std::set<std::string> stems;
            for (auto* cube : game::read_tarray<UObject*>(c, static_cast<size_t>(cubes->GetOffset_ForInternal())))
            {
                if (!cube) continue;
                const std::string stem = puzzle_stem(puzzle_path(cube));
                if (!stems.insert(stem).second) continue;
                auto* phase = cube->GetValuePtrByPropertyNameInChain<uint8_t>(STR("UnlockCategory"));
                area.puzzles.push_back({stem, cube_difficulty(cube), phase ? *phase : 0, FWeakObjectPtr(cube)});
            }
            if (stems.empty()) continue;
            auto* goal = c->GetValuePtrByPropertyNameInChain<int32_t>(STR("silverObjective"));
            area.second_goal = goal ? *goal : 0;
            hud::ParamCall to_string;
            if (to_string.bind(text_lib, STR("Conv_TextToString")))
            {
                if (auto* p = to_string.param(STR("InText")))
                    std::memcpy(p, reinterpret_cast<uint8_t*>(c) + name->GetOffset_ForInternal(), static_cast<size_t>(name->GetSize()));
                to_string.call(text_lib);
                if (auto* p = to_string.param(STR("ReturnValue"))) area.name = widen(read_fstring(p, 0));
            }
            if (area.name.empty()) area.name = c->GetName();
            area.x = *reinterpret_cast<float*>(reinterpret_cast<uint8_t*>(root) + loc->GetOffset_ForInternal());
            m_areas.push_back(std::move(area));
        }
        // Both maps run from east to west, so this is roughly the order they are played in.
        std::sort(m_areas.begin(), m_areas.end(), [](const Area& a, const Area& b) { return a.x > b.x; });
    }

    void refresh_progress(bool force = false)
    {
        const uint64_t now = GetTickCount64();
        if (!force && now - m_progress_at < 1000) return;
        m_progress_at = now;
        build_areas();
        std::set<std::string> mine;
        std::istringstream list(my_done_list());
        for (std::string s; std::getline(list, s, ',');) mine.insert(s);
        const bool active = m_session && m_session->active();
        std::vector<const std::set<std::string>*> sets;
        m_progress_players.clear();
        if (active)
            for (const auto& [pid, name] : m_session->players())
            {
                m_progress_players.emplace_back(pid, widen(name));
                const auto it = m_session->done().find(pid);
                sets.push_back(pid == m_session->my_id() ? &mine : it == m_session->done().end() ? nullptr : &it->second);
            }
        if (sets.empty())
        {
            m_progress_players.emplace_back(0, L"You");
            sets.push_back(&mine);
        }
        m_progress_rows.clear();
        std::map<std::string, Counted> all; // a puzzle can count for two areas
        for (const auto& area : m_areas)
        {
            // The second goal opens the area's extras, for anyone who reached it. A few puzzles open
            // early, and the late ones have no goal here: those count once unlocked or solved.
            const bool extras = area.second_goal > 0 && std::any_of(sets.begin(), sets.end(), [&](const auto* set) {
                return set && std::count_if(area.puzzles.begin(), area.puzzles.end(), [&](const auto& p) { return set->count(p.stem) > 0; }) >= area.second_goal;
            });
            std::map<std::string, Counted> puzzles;
            for (const auto& p : area.puzzles)
            {
                auto* cube = p.cube.Get();
                const bool is_open = p.phase == 0 || (p.phase == 1 && extras) || (cube && game::read<uint8_t>(reinterpret_cast<uintptr_t>(cube) + game::kCubeUnlocked)) ||
                                     std::any_of(sets.begin(), sets.end(), [&](const auto* set) { return set && set->count(p.stem) > 0; });
                puzzles[p.stem] = {p.difficulty, is_open};
                auto& total = all.try_emplace(p.stem, Counted{p.difficulty, false}).first->second;
                total.open = total.open || is_open;
            }
            m_progress_rows.push_back(count_row(area.name, puzzles, sets, mine));
        }
        m_progress_rows.push_back(count_row(L"Total", all, sets, mine));
    }

    struct Counted { int difficulty; bool open; };
    static ProgressRow count_row(const std::wstring& name, const std::map<std::string, Counted>& puzzles, const std::vector<const std::set<std::string>*>& sets,
                                 const std::set<std::string>& mine)
    {
        ProgressRow row{name, {}, static_cast<int>(puzzles.size()), 0, {}, {}};
        for (const auto* set : sets)
            row.solved.push_back(set ? static_cast<int>(std::count_if(puzzles.begin(), puzzles.end(), [&](const auto& p) { return set->count(p.first) > 0; })) : -1);
        for (const auto& [stem, p] : puzzles)
        {
            if (!p.open) { ++row.later; continue; }
            if (p.difficulty < 1 || p.difficulty > kDifficulties) continue;
            ++row.level_total[static_cast<size_t>(p.difficulty - 1)];
            if (mine.count(stem)) ++row.level_solved[static_cast<size_t>(p.difficulty - 1)];
        }
        return row;
    }

    // Keeps the panel's widget (above the menu) only while the panel is open.
    void progress_tick()
    {
        auto* pc = cached(s_view_pc, STR("PlayerController"));
        const bool want = m_progress_open && menu_open() && menu_first_page();
        if (m_progress_overlay && (!want || m_progress_overlay_pc.Get() != pc))
        {
            hud::ParamCall remove;
            if (remove.bind(m_progress_overlay, STR("RemoveFromParent"))) remove.call(m_progress_overlay);
            m_progress_overlay->ClearRootSet();
            m_progress_overlay = nullptr;
        }
        if (!want || m_progress_overlay || !pc) return;
        ensure_paint_hook();
        m_progress_overlay = create_overlay(pc, 1000);
        m_progress_overlay_pc = FWeakObjectPtr(pc);
    }

    void paint_progress(UFunction* on_paint, void* parms)
    {
        if (!m_wpainter.ok() && !m_wpainter.bind(resolve_object("/Script/UMG.Default__WidgetBlueprintLibrary"))) return;
        uint8_t* ctx = nullptr;
        size_t ctx_size = 0;
        for (FProperty* p : TFieldRange<FProperty>(on_paint, EFieldIterationFlags::None))
            if (p->GetName() == STR("Context"))
            {
                ctx = static_cast<uint8_t*>(parms) + p->GetOffset_ForInternal();
                ctx_size = static_cast<size_t>(p->GetSize());
            }
        if (!ctx || !m_progress_open) return;
        refresh_progress();
        // Areas somebody has started, and one line for the rest.
        std::vector<const ProgressRow*> rows;
        for (size_t i = 0; i + 1 < m_progress_rows.size(); ++i)
            if (std::any_of(m_progress_rows[i].solved.begin(), m_progress_rows[i].solved.end(), [](int n) { return n > 0; })) rows.push_back(&m_progress_rows[i]);
        const size_t rest = m_progress_rows.size() - 1 - rows.size();

        float size[2];
        paint_size(ctx, size);
        const float cols = static_cast<float>(m_progress_players.size());
        const bool later = !m_progress_rows.empty() && m_progress_rows.back().later > 0;
        const float lines = static_cast<float>(rows.size()) + 4.4f + (rest ? 1.0f : 0.0f) + (later ? 0.9f : 0.0f);
        const float line_h = (std::min)(40.0f, size[1] * 0.92f / lines);
        const float left = size[0] * 0.34f, room = size[0] * 0.64f;
        // Name, player columns (at least 4.5 wide), difficulties, puzzles and margins must fit.
        const int32_t font = static_cast<int32_t>((std::min)({22.0f, line_h * 0.62f, room / (11.0f + 4.5f * cols + 3.8f * kDifficulties + 7.5f + 2)}));
        const float f = static_cast<float>(font);
        const float total_w = f * 7.5f, level_w = f * 3.8f, levels_w = level_w * kDifficulties;
        const float col_w = (std::min)(f * 7, (room - f * 11 - levels_w - total_w - f * 2) / cols);
        // At least wide enough to cover the game's logo.
        const float name_w = (std::max)(f * 11, size[0] * 0.46f - col_w * cols - levels_w - total_w - f * 2);
        const float w = name_w + col_w * cols + levels_w + total_w + f * 2, h = line_h * lines;
        const float x0 = left + (room - w) / 2, y0 = (size[1] - h) / 2;
        const hud::Color paper{0.93f, 0.86f, 0.76f, 1}, ink{0.03f, 0.03f, 0.05f, 1}, faint{0.25f, 0.22f, 0.20f, 1}, done{0.0f, 0.22f, 0.10f, 1};
        // Positions are in UI units but a line's thickness is in pixels, whatever the UI scale.
        const float px = paint_scale(ctx);
        // A filled box is a stack of thin lines, overlapping so no gap can show between them. A
        // line's ends stick out by half its thickness.
        const auto box = [&](float x, float y, float bw, float bh, hud::Color c) {
            const float t = (std::min)(bh, 8.0f);
            const int n = bh > t ? static_cast<int>(std::ceil((bh - t) / (t * 0.7f))) : 0;
            for (int i = 0; i <= n; ++i)
            {
                const float yc = y + t / 2 + (n ? (bh - t) * static_cast<float>(i) / static_cast<float>(n) : 0.0f);
                m_wpainter.line(ctx, ctx_size, x + t / 2, yc, x + bw - t / 2, yc, c, t * px);
            }
        };
        const auto write = [&](const std::wstring& t, float x, float y, hud::Color c) { m_wpainter.text_font(ctx, ctx_size, game_text(t), x, y + (line_h - f * 1.5f) / 2, label_font(), font, c); };
        const auto centred = [&](const std::wstring& t, float x, float y, hud::Color c) { write(t, x - static_cast<float>(t.size()) * f * 0.29f, y, c); };
        box(x0 - 3, y0 - 3, w + 6, h + 6, ink);
        box(x0, y0, w, h, paper);
        for (float x : {x0 - 1.5f, x0 + w + 1.5f}) m_wpainter.line(ctx, ctx_size, x, y0 - 1.5f, x, y0 + h + 1.5f, ink, 3 * px);
        const float nx = x0 + f, cx = nx + name_w + col_w / 2, lx = nx + name_w + col_w * cols + level_w / 2, tx = nx + name_w + col_w * cols + levels_w + total_w / 2;
        float y = y0 + line_h * 0.25f;
        centred(cols > 1 ? L"Your puzzles by difficulty" : L"By difficulty", lx + level_w * (kDifficulties - 1) / 2.0f, y, faint);
        y += line_h * 0.85f;
        write(L"Area", nx, y, faint);
        const size_t fit = static_cast<size_t>((std::max)(3.0f, col_w * 0.8f / (f * 0.71f)));
        for (size_t i = 0; i < m_progress_players.size(); ++i)
        {
            const auto& [pid, name] = m_progress_players[i];
            const float x = cx + col_w * static_cast<float>(i);
            centred(name.size() > fit ? name.substr(0, fit - 1) + L"\u2026" : name, x, y, ink);
            box(x - col_w * 0.36f, y + line_h * 1.02f, col_w * 0.72f, 3, player_color(pid));
        }
        for (int i = 0; i < kDifficulties; ++i) centred(std::to_wstring(i + 1), lx + level_w * static_cast<float>(i), y, ink);
        centred(L"Puzzles", tx, y, faint);
        y += line_h * 1.35f;
        const auto row_out = [&](const ProgressRow& row, bool sum = false) { // the sums only have room for the solved count
            write(row.name, nx, y, ink);
            for (size_t i = 0; i < row.solved.size(); ++i)
                centred(row.solved[i] < 0 ? L"?" : std::to_wstring(row.solved[i]), cx + col_w * static_cast<float>(i), y, row.solved[i] ? ink : faint);
            for (size_t i = 0; i < row.level_total.size(); ++i)
            {
                const int have = row.level_solved[i], of = row.level_total[i];
                if (of) centred(std::to_wstring(have) + (sum ? L"" : L"/" + std::to_wstring(of)), lx + level_w * static_cast<float>(i), y, have == of ? done : have ? ink : faint);
            }
            centred(std::to_wstring(row.total - row.later) + (row.later ? L" (+" + std::to_wstring(row.later) + L")" : L""), tx, y, faint);
            y += line_h;
        };
        for (const auto* row : rows) row_out(*row);
        if (rest)
        {
            write(std::to_wstring(rest) + (rest == 1 ? L" area not started" : L" areas not started"), nx, y, faint);
            y += line_h;
        }
        y += line_h * 0.22f;
        box(nx, y, w - f * 2, 1.5f, faint);
        y += line_h * 0.18f;
        if (!m_progress_rows.empty()) row_out(m_progress_rows.back(), true);
        if (later) write(L"(+) more puzzles that open later", nx, y - line_h * 0.05f, faint);
    }

    // ---------------- shared map view and walls ----------------
    // The map camera is GeriMapCamera: its root's position, its controller's yaw, and the spring
    // arm's length (zoom). Regions a save hasn't reached are closed by BP_FogOfWar actors: a
    // visible fog mesh (Sphere) and an invisible blocker (Cylinder); an opened one has both
    // switched off. For guests the mod switches off those the host has open, and back on when
    // co-op ends. Never through the wall's own Unlock: that is the save's and achievements' way.
    struct MapView
    {
        float x{}, y{}, z{}, yaw{}, zoom{};
    };
    struct OpenedWall
    {
        FWeakObjectPtr actor;
        std::string name;
        struct Part { FWeakObjectPtr comp; bool visible; uint8_t collision; };
        std::vector<Part> parts;
    };
    std::vector<OpenedWall> m_opened_walls;
    std::string m_view_map;           // the campaign map we're on ("" none)
    UObject* m_view_pc{nullptr};
    std::string m_host_map, m_host_wall_map;
    std::set<std::string> m_host_open;
    MapView m_host_view, m_last_set, m_home;
    bool m_has_home{false}, m_has_last_set{false}, m_follow_view{false}, m_jump_wanted{false}, m_had_shared{false}, m_was_client{false};
    uint64_t m_host_view_at{0}, m_jump_since{0}, m_last_view_ms{0}, m_last_walls_ms{0}, m_last_follow_ms{0}, m_off_puzzle_since{0};
    std::string m_last_view_payload;
    FName m_fn_unlock;
    FName m_fn_slots[3];
    int m_slot{0};             // save slot last picked in the main menu (0 unknown)
    uint64_t m_note_since{0};  // walls are closed again since then (FILETIME); the note can go after the next save
    uint64_t m_last_note_ms{0};

    template<typename T>
    static T call_value(UObject* obj, const CharType* fn)
    {
        hud::ParamCall c;
        if (!c.bind(obj, fn)) return T{};
        c.call(obj);
        return c.get<T>(STR("ReturnValue"));
    }

    // Searching all objects takes ~0.1 ms, too long for every frame: remember what was found.
    static UObject* cached(FWeakObjectPtr& at, const CharType* cls)
    {
        if (auto* o = at.Get()) return o;
        auto* o = UObjectGlobals::FindFirstOf(cls);
        at = FWeakObjectPtr(o);
        return o;
    }
    static inline FWeakObjectPtr s_map_camera, s_view_pc;
    static UObject* map_camera() { return cached(s_map_camera, STR("GeriMapCamera")); }

    // Where the camera's values are, looked up once per camera (by name takes ~0.1 ms).
    struct CameraRefs
    {
        FWeakObjectPtr cam, root, arm;
        float *location{}, *rotation{}, *length{}, *zoom{};
        float min_zoom{}, max_zoom{};
        UObject** puzzle{};
    };
    static inline CameraRefs s_camera;

    static const CameraRefs* camera_refs()
    {
        auto* cam = map_camera();
        if (!cam) return nullptr;
        if (s_camera.cam.Get() == cam && s_camera.root.Get() && s_camera.arm.Get()) return &s_camera;
        s_camera = {};
        auto* root = ptr_prop(cam, STR("RootComponent"));
        auto* arm = ptr_prop(cam, STR("SpringArmComponent"));
        const auto at = [](UObject* o, const CharType* name) -> uint8_t* {
            auto* p = find_prop(o, name);
            return p ? reinterpret_cast<uint8_t*>(o) + p->GetOffset_ForInternal() : nullptr;
        };
        CameraRefs c;
        c.location = reinterpret_cast<float*>(at(root, STR("RelativeLocation")));
        c.rotation = reinterpret_cast<float*>(at(root, STR("RelativeRotation")));
        c.length = reinterpret_cast<float*>(at(arm, STR("TargetArmLength")));
        if (!c.location || !c.rotation || !c.length) return nullptr;
        // The zoom the player asked for: a private float just before PuzzleActor (found
        // 2026-12-28); the game sets the spring arm from it every frame.
        auto* puzzle = at(cam, STR("PuzzleActor"));
        const auto* lo = reinterpret_cast<const float*>(at(cam, STR("minZoom")));
        const auto* hi = reinterpret_cast<const float*>(at(cam, STR("maxZoom")));
        c.puzzle = reinterpret_cast<UObject**>(puzzle);
        if (puzzle && lo && hi)
        {
            c.zoom = reinterpret_cast<float*>(puzzle - 8);
            c.min_zoom = *lo;
            c.max_zoom = *hi;
        }
        c.cam = FWeakObjectPtr(cam);
        c.root = FWeakObjectPtr(root);
        c.arm = FWeakObjectPtr(arm);
        s_camera = c;
        return &s_camera;
    }

    // Null if the value there doesn't look like a zoom.
    static float* zoom_target(const CameraRefs& c)
    {
        return c.zoom && *c.zoom >= c.min_zoom - 1 && *c.zoom <= c.max_zoom + 1 ? c.zoom : nullptr;
    }

    static bool read_view(MapView& v)
    {
        const auto* c = camera_refs();
        if (!c) return false;
        std::memcpy(&v.x, c->location, 12);
        v.yaw = c->rotation[1];
        const float* z = zoom_target(*c);
        v.zoom = z ? *z : *c->length;
        return true;
    }

    static void write_view(const MapView& v)
    {
        auto* cam = map_camera();
        const auto* refs = camera_refs();
        hud::ParamCall move;
        if (!refs || !move.bind(cam, STR("K2_SetActorLocation"))) return;
        if (auto* p = move.param(STR("NewLocation"))) std::memcpy(p, &v.x, 12);
        move.set<bool>(STR("bTeleport"), true);
        move.call(cam);
        MapView now;
        if (read_view(now) && std::abs(now.yaw - v.yaw) > 0.1f)
        {
            auto* pc = ptr_prop(cam, STR("Controller"));
            hud::ParamCall turn;
            if (turn.bind(pc, STR("SetControlRotation")))
            {
                const float r[3] = {0, v.yaw, 0};
                if (auto* p = turn.param(STR("NewRotation"))) std::memcpy(p, r, 12);
                turn.call(pc);
            }
        }
        if (float* z = zoom_target(*refs)) *z = v.zoom;
        *refs->length = v.zoom;
    }

    static float distance(const MapView& a, const MapView& b) { return std::hypot(a.x - b.x, a.y - b.y); }

    static std::vector<UObject*> wall_parts(UObject* wall)
    {
        std::vector<UObject*> out;
        for (const CharType* n : {STR("Sphere"), STR("Cylinder")})
            if (auto* c = ptr_prop(wall, n)) out.push_back(c);
        return out;
    }
    static bool wall_closed(UObject* wall)
    {
        for (auto* c : wall_parts(wall))
            if (call_value<uint8_t>(c, STR("GetCollisionEnabled")) != 0) return true;
        return false;
    }

    // Is a closed wall between these two spots? (The walls are curtains between regions.)
    static bool wall_between(const MapView& from, const MapView& to)
    {
        std::vector<UObject*> walls;
        UObjectGlobals::FindAllOf(STR("BP_FogOfWar_C"), walls);
        for (auto* w : walls)
        {
            if (!wall_closed(w)) continue;
            for (auto* c : wall_parts(w))
            {
                hud::ParamCall trace;
                if (!trace.bind(c, STR("K2_LineTraceComponent"))) continue;
                for (bool back : {false, true}) // the meshes are one-sided
                {
                    trace.clear();
                    if (auto* p = trace.param(STR("TraceStart"))) std::memcpy(p, back ? &to.x : &from.x, 12);
                    if (auto* p = trace.param(STR("TraceEnd"))) std::memcpy(p, back ? &from.x : &to.x, 12);
                    trace.set<bool>(STR("bTraceComplex"), true);
                    trace.call(c);
                    if (trace.get<bool>(STR("ReturnValue"))) return true;
                }
            }
        }
        return false;
    }

    // Where this player was on the map before co-op, i.e. somewhere their own save lets them be, is
    // noted in a file (per map and save slot) while walls are open for them. The save remembers
    // where the camera was, so after a crash or quit behind a wall the note puts it right the next
    // time that slot is loaded. It stays until the game has saved once with the walls closed again.
    std::wstring walls_note() const
    {
        HMODULE self{};
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&map_camera), &self);
        wchar_t path[MAX_PATH]{};
        GetModuleFileNameW(self, path, MAX_PATH);
        return std::wstring(path) + L".walls-" + widen(m_view_map) + L"-" + std::to_wstring(m_slot);
    }

    static uint64_t filetime(const FILETIME& t) { return (static_cast<uint64_t>(t.dwHighDateTime) << 32) | t.dwLowDateTime; }

    // When the loaded slot was last written (0 unknown).
    uint64_t save_written()
    {
        auto* lib = resolve_object("/Script/Engine.Default__KismetSystemLibrary");
        auto* fn = lib ? lib->GetFunctionByNameInChain(STR("GetProjectSavedDirectory")) : nullptr;
        if (!fn || !m_slot) return 0;
        const std::string out = invoke(lib, fn, {});
        const std::string key = "\"ReturnValue\":\"";
        const auto a = out.find(key);
        const auto b = a == std::string::npos ? a : out.find('"', a + key.size());
        if (b == std::string::npos) return 0;
        const std::string file = out.substr(a + key.size(), b - a - key.size()) + "SaveGames/" + (m_view_map.rfind("DLC", 0) == 0 ? "DLC1_" : "") +
                                 "SaveFile" + std::to_string(m_slot) + ".sav";
        WIN32_FILE_ATTRIBUTE_DATA d{};
        return GetFileAttributesExW(widen(file).c_str(), GetFileExInfoStandard, &d) ? filetime(d.ftLastWriteTime) : 0;
    }

    void note_tick(uint64_t now)
    {
        if (!m_note_since || !m_opened_walls.empty() || now - m_last_note_ms < 2000) return;
        m_last_note_ms = now;
        if (save_written() <= m_note_since) return;
        m_note_since = 0;
        DeleteFileW(walls_note().c_str());
    }

    void open_host_walls()
    {
        std::vector<UObject*> walls;
        UObjectGlobals::FindAllOf(STR("BP_FogOfWar_C"), walls);
        for (auto* w : walls)
        {
            const std::string name = narrow(w->GetName());
            if (!m_host_open.count(name) || !wall_closed(w)) continue;
            std::erase_if(m_opened_walls, [&](const OpenedWall& o) { return o.actor.Get() == w || !o.actor.Get(); });
            OpenedWall o{FWeakObjectPtr(w), name, {}};
            for (auto* c : wall_parts(w))
            {
                o.parts.push_back({FWeakObjectPtr(c), bool_prop(c, STR("bVisible")), call_value<uint8_t>(c, STR("GetCollisionEnabled"))});
                set_wall_part(c, false, 0);
            }
            if (m_opened_walls.empty() && m_has_home)
                std::ofstream(walls_note()) << m_view_map << " " << m_home.x << " " << m_home.y << " " << m_home.z << " " << m_home.yaw << " " << m_home.zoom;
            m_opened_walls.push_back(std::move(o));
            net_note("opened wall " + name + " (open for the host)");
        }
    }

    static void set_wall_part(UObject* comp, bool visible, uint8_t collision)
    {
        if (auto* fn = comp->GetFunctionByNameInChain(STR("SetVisibility"))) invoke(comp, fn, {visible ? "true" : "false", "false"});
        if (auto* fn = comp->GetFunctionByNameInChain(STR("SetCollisionEnabled"))) invoke(comp, fn, {std::to_string(collision)});
    }

    // Puts back every wall that isn't in `keep`.
    void close_walls(const std::set<std::string>& keep)
    {
        const size_t before = m_opened_walls.size();
        std::erase_if(m_opened_walls, [&](const OpenedWall& o) {
            if (keep.count(o.name)) return false;
            for (const auto& p : o.parts)
                if (auto* c = p.comp.Get()) set_wall_part(c, p.visible, p.collision);
            net_note("closed wall " + o.name + " again");
            return true;
        });
        if (before != m_opened_walls.size()) leave_closed_region();
    }

    // If a closed wall is now between the player and where they were before co-op, put them back.
    void leave_closed_region()
    {
        MapView v;
        if (m_has_home && read_view(v) && wall_between(m_home, v))
        {
            write_view(m_home);
            m_has_last_set = false;
            net_note("moved the camera back to where it was before co-op (a region this save has closed)");
        }
        if (!m_opened_walls.empty()) return;
        FILETIME t;
        GetSystemTimeAsFileTime(&t);
        m_note_since = filetime(t);
    }

    // After a crash or quit with walls open: home is in the file.
    void recover_home()
    {
        std::ifstream in(walls_note());
        std::string map;
        MapView h;
        if (!(in >> map >> h.x >> h.y >> h.z >> h.yaw >> h.zoom) || map != m_view_map) return;
        in.close();
        m_home = h;
        m_has_home = true;
        leave_closed_region();
        m_has_home = false;
    }

    void on_host_view(const std::string& payload)
    {
        MapView v;
        char map[64]{};
        if (sscanf_s(payload.c_str(), "%63s %f %f %f %f %f", map, static_cast<unsigned>(sizeof(map)), &v.x, &v.y, &v.z, &v.yaw, &v.zoom) != 6) return;
        for (float f : {v.x, v.y, v.z, v.yaw, v.zoom})
            if (!std::isfinite(f) || std::abs(f) > 1e6f) return;
        v.zoom = std::clamp(v.zoom, 500.0f, 20000.0f);
        m_host_map = map;
        m_host_view = v;
        m_host_view_at = GetTickCount64();
    }

    void on_host_walls(const std::string& payload)
    {
        std::istringstream in(payload);
        std::string list;
        in >> m_host_wall_map >> list;
        m_host_open.clear();
        std::istringstream items(list);
        for (std::string n; std::getline(items, n, ',');)
            if (n != "-") m_host_open.insert(n);
        m_last_walls_ms = 0;
    }

    void set_follow_view(bool on)
    {
        if (on && (!m_session || !m_session->active() || m_session->is_host())) on = false;
        if (on == m_follow_view) return;
        m_follow_view = on;
        m_has_last_set = false;
        post_notice(on ? "Following the host's view. Move the camera to stop." : "Stopped following the host's view.");
        update_menu_buttons();
    }

    void view_tick(uint64_t now)
    {
        const bool client = m_session && m_session->active() && !m_session->is_host();
        const bool hosting = m_session && m_session->active() && m_session->is_host();
        if (client != m_was_client)
        {
            m_was_client = client;
            m_had_shared = false;
            m_host_view_at = 0;
            m_jump_wanted = client; // start where the host is
            m_jump_since = now;
            m_last_view_ms = 0;
            if (!client)
            {
                m_follow_view = false;
                m_host_open.clear();
                close_walls({});
                m_has_home = false;
            }
        }
        if (client)
        {
            // Back on the map after a puzzle we shared: start from the host's place again.
            if (m_session->shared_board()) m_had_shared = true;
            else if (!m_session->host_in_puzzle() && m_had_shared)
            {
                m_had_shared = false;
                m_jump_wanted = true;
                m_jump_since = now;
            }
            else if (m_session->host_in_puzzle() && m_had_shared) m_had_shared = m_jump_wanted = false; // left it on our own
        }

        // Which map is this? Only the campaign maps count, once they have started.
        auto* pc = cached(s_view_pc, STR("PlayerController"));
        if (pc != m_view_pc)
        {
            m_view_pc = pc;
            m_view_map.clear();
            m_other_map.clear();
            m_opened_walls.clear(); // they went with the old map
            m_has_home = false;
            m_note_since = 0;
            m_off_puzzle_since = now;
        }
        if (m_view_map.empty() && pc && now - m_off_puzzle_since > 2000)
        {
            m_off_puzzle_since = now;
            std::string name = narrow(pc->GetFullName());
            const auto dot = name.find('.'), slash = name.rfind('/', dot);
            if (dot != std::string::npos && slash != std::string::npos) name = name.substr(slash + 1, dot - slash - 1);
            if (name.find("Overworld") != std::string::npos && map_camera())
            {
                m_view_map = name;
                recover_home();
            }
            m_other_map = name.find("Overworld") == std::string::npos ? name : "";
        }
        if (!m_view_map.empty()) note_tick(now);
        if (now < m_walk_until)
        {
            hud::ParamCall walk;
            auto* cam = map_camera();
            if (walk.bind(cam, STR("AddMovementInput")))
            {
                const float dir[3] = {m_walk_x, 0, 0};
                if (auto* p = walk.param(STR("WorldDirection"))) std::memcpy(p, dir, 12);
                walk.set<float>(STR("ScaleValue"), 1.0f);
                walk.call(cam);
            }
        }
        if (m_view_map.empty() || (!client && !hosting)) return;
        if (client && !m_has_home) m_has_home = read_view(m_home);

        if (now - m_last_walls_ms > 1000)
        {
            m_last_walls_ms = now;
            if (hosting)
            {
                std::vector<UObject*> walls;
                UObjectGlobals::FindAllOf(STR("BP_FogOfWar_C"), walls);
                std::set<std::string> open;
                for (auto* w : walls)
                    if (!wall_closed(w)) open.insert(narrow(w->GetName()));
                std::string s = m_view_map + " ";
                for (const auto& n : open) s += (s.back() == ' ' ? "" : ",") + n;
                if (open.empty()) s += "-";
                if (s != m_session->sent_walls()) m_session->send_walls(s);
            }
            else
            {
                const std::set<std::string> none;
                const auto& want = m_host_wall_map == m_view_map ? m_host_open : none;
                close_walls(want);
                if (!want.empty()) open_host_walls();
            }
        }

        const auto* refs = camera_refs();
        if (current_cube() || (refs && refs->puzzle && *refs->puzzle))
        {
            m_off_puzzle_since = now;
            m_has_last_set = false;
            return;
        }
        if (hosting)
        {
            if (now - m_last_view_ms < 50) return;
            MapView v;
            if (!read_view(v)) return;
            char buf[128];
            snprintf(buf, sizeof(buf), "%s %.0f %.0f %.0f %.1f %.0f", m_view_map.c_str(), v.x, v.y, v.z, v.yaw, v.zoom);
            if (buf == m_last_view_payload && now - m_last_view_ms < 1000) return;
            m_last_view_payload = buf;
            m_last_view_ms = now;
            m_session->send_view(buf);
            return;
        }

        const bool fresh = m_host_view_at && m_host_map == m_view_map;
        if (m_jump_wanted && fresh && m_host_view_at > m_jump_since && now - m_off_puzzle_since > 300)
        {
            m_jump_wanted = false;
            m_has_last_set = false;
            open_host_walls_now();
            write_view(m_host_view);
            net_note("moved the camera to the host's");
        }
        if (!m_follow_view || !fresh) return;
        MapView v;
        if (!read_view(v)) return;
        if (m_has_last_set) m_drift = (std::max)(m_drift, distance(v, m_last_set));
        if (m_has_last_set && (distance(v, m_last_set) > 1 || std::abs(v.zoom - m_last_set.zoom) > 1))
        {
            set_follow_view(false); // the player moved (nothing else does: measured drift is 0)
            return;
        }
        // Already there: moving the camera costs 0.1-0.4 ms, so not for nothing. (Height is the game's.)
        if (distance(v, m_host_view) < 1 && std::abs(v.zoom - m_host_view.zoom) < 1 && std::abs(v.yaw - m_host_view.yaw) < 0.1f)
        {
            if (!m_has_last_set) m_last_set = v; // else keep it, so small moves by the player add up
            m_has_last_set = true;
            m_last_follow_ms = now;
            return;
        }
        const float dt = m_has_last_set ? (std::min)(0.1f, (now - m_last_follow_ms) / 1000.0f) : 0.016f;
        m_last_follow_ms = now;
        const float k = distance(v, m_host_view) > 15000 ? 1.0f : 1.0f - std::exp(-8.0f * dt);
        MapView t = v;
        t.x += (m_host_view.x - v.x) * k;
        t.y += (m_host_view.y - v.y) * k;
        t.z += (m_host_view.z - v.z) * k;
        t.zoom += (m_host_view.zoom - v.zoom) * k;
        t.yaw = m_host_view.yaw;
        write_view(t);
        m_last_set = t;
        m_has_last_set = true;
    }
    double m_view_us{0}, m_view_us_max{0}; // time spent in view_tick (tests)
    uint64_t m_view_ticks{0}, m_walk_until{0};
    float m_walk_x{1};
    float m_drift{0};                      // largest unasked camera move while following (tests)
    void open_host_walls_now()
    {
        if (m_host_wall_map == m_view_map && !m_host_open.empty()) open_host_walls();
    }

    // ---------------- updates ----------------

    gcoop::update::Updater m_updater{session::kModVersion};
    gcoop::update::State m_update_seen{gcoop::update::State::Idle};
    bool m_update_tried{false}; // the player pressed Update (so install failures are shown)
    std::wstring m_update_label; // what the Update button says (tests)

    // Reports the result of a check and download / install progress on screen. Nothing is asked of
    // GitHub until the player presses "Check for updates" (automatic checks were dropped at the
    // user's request after 0.9.7).
    void update_tick()
    {
        using S = gcoop::update::State;
        const S s = m_updater.state();
        if (s == m_update_seen) return;
        const S was = m_update_seen;
        m_update_seen = s;
        const std::string ver = m_updater.latest();
        switch (s)
        {
        case S::Available:
            net_note("update: " + ver + " available");
            if (was != S::Available)
                post_notice("GlimmithCoop " + ver + " is out (you have " + std::string(session::kModVersion) + "). Press Update to " + ver + " to install it.");
            break;
        case S::UpToDate:
            net_note("update: up to date (" + ver + ")");
            post_notice("You have the latest GlimmithCoop (" + std::string(session::kModVersion) + ").");
            break;
        case S::Downloading: post_notice("Downloading GlimmithCoop " + ver + "..."); break;
        case S::Installed:
            net_note("update: " + m_updater.log());
            post_notice("Updated to GlimmithCoop " + ver + ". It starts working next time you start the game (press Quit to update).");
            break;
        case S::Failed:
            net_note("update: " + m_updater.error());
            post_notice(was == S::Downloading ? "Update failed: " + m_updater.error() : "Couldn't check for updates. " + m_updater.error());
            break;
        default: break;
        }
        if (!m_menu_buttons.empty()) update_menu_buttons();
        update_settings_buttons();
    }

    // ---- "Check for updates" on the settings screen ----

    // Puts the button just above Back (ResumeButton_1, in a ScaleBox on a canvas). The place below
    // Back belongs to a button the game shows only sometimes (ResumeButton_3).
    void inject_settings_button(UObject* menu)
    {
        if (!menu) return;
        std::erase_if(m_settings_buttons, [](const SettingsButton& b) { return !b.menu.Get() || !b.button.Get(); });
        for (const auto& b : m_settings_buttons)
            if (b.menu.Get() == menu)
            {
                update_settings_buttons();
                return;
            }
        // By full name: ptr_prop ignores the "_1" (an FName number) and finds ResumeButton instead.
        auto* back_prop = find_prop(menu, STR("ResumeButton_1"));
        auto* back = back_prop ? *reinterpret_cast<UObject**>(reinterpret_cast<uint8_t*>(menu) + back_prop->GetOffset_ForInternal()) : nullptr;
        auto* pc = UObjectGlobals::FindFirstOf(STR("PlayerController"));
        auto* lib = resolve_object("/Script/UMG.Default__WidgetBlueprintLibrary");
        auto* tmpl = call_obj(back, STR("GetParent"));
        auto* canvas = call_obj(tmpl, STR("GetParent"));
        if (!pc || !lib || !canvas || tmpl->GetClassPrivate()->GetName() != STR("ScaleBox") ||
            canvas->GetClassPrivate()->GetName() != STR("CanvasPanel"))
        {
            Output::send<LogLevel::Warning>(STR("[GCoopN] settings: Back button not where expected; no update button (pc {} lib {} back {} parent {} canvas {})\n"), pc != nullptr, lib != nullptr,
                                            widen(object_name(back)), widen(object_name(tmpl)), widen(object_name(canvas)));
            return;
        }
        auto* button = call_obj(lib, STR("Create"),
                                {{STR("WorldContextObject"), menu}, {STR("WidgetType"), back->GetClassPrivate()}, {STR("OwningPlayer"), pc}});
        auto* scale = UObjectGlobals::StaticConstructObject(FStaticConstructObjectParameters(tmpl->GetClassPrivate(), tmpl->GetOuterPrivate()));
        if (!button || !scale) return;
        copy_via_setter(tmpl, STR("Stretch"), scale, STR("SetStretch"));
        copy_via_setter(tmpl, STR("StretchDirection"), scale, STR("SetStretchDirection"));
        copy_via_setter(tmpl, STR("UserSpecifiedScale"), scale, STR("SetUserSpecifiedScale"));
        copy_slot(ptr_prop(back, STR("Slot")), call_obj(scale, STR("AddChild"), {{STR("Content"), button}}));
        auto* back_slot = ptr_prop(tmpl, STR("Slot"));
        auto* slot = call_obj(canvas, STR("AddChildToCanvas"), {{STR("Content"), scale}});
        if (!back_slot || !slot) return;
        copy_via_setter(back_slot, STR("LayoutData"), slot, STR("SetLayout"));
        struct Vec2 { float x, y; };
        hud::ParamCall get_pos, set_pos;
        if (get_pos.bind(back_slot, STR("GetPosition")) && set_pos.bind(slot, STR("SetPosition")))
        {
            get_pos.call(back_slot);
            Vec2 pos = get_pos.get<Vec2>(STR("ReturnValue"));
            pos.y -= 112.67f; // the game's own spacing between these buttons
            set_pos.set<Vec2>(STR("InPosition"), pos);
            set_pos.call(slot);
        }
        m_settings_buttons.push_back({FWeakObjectPtr(menu), FWeakObjectPtr(button)});
        Output::send<LogLevel::Verbose>(STR("[GCoopN] settings: added the update button\n"));
        update_settings_buttons();
    }

    std::wstring settings_button_label()
    {
        using S = gcoop::update::State;
        switch (m_updater.state())
        {
        case S::Checking: return L"Checking...";
        case S::UpToDate: return L"Up to date";
        case S::Available: return L"Update to " + widen(m_updater.latest());
        case S::Downloading: return L"Updating...";
        case S::Installed: return L"Quit to update";
        case S::Failed: return m_update_tried ? L"Retry update" : L"Check for updates";
        default: return L"Check for updates";
        }
    }

    void update_settings_buttons()
    {
        const auto label = settings_button_label();
        for (const auto& b : m_settings_buttons)
            if (auto* w = b.button.Get(); w && b.menu.Get()) set_text_block(ptr_prop(w, STR("ButtonText")), label, w);
    }

    // Checks, or carries on with an update that a check has found.
    void on_settings_button()
    {
        using S = gcoop::update::State;
        const S s = m_updater.state();
        if (s == S::Available || s == S::Installed || (s == S::Failed && m_update_tried)) on_menu_button(MenuAction::Update);
        else if (!m_updater.busy())
        {
            m_updater.start_check();
        }
        update_settings_buttons();
    }

    void net_note(const std::string& msg)
    {
        m_net_note = msg;
        Output::send<LogLevel::Verbose>(STR("[GCoopN] net: {}\n"), widen(msg));
    }

    void setup_lobby()
    {
        m_lobby = std::make_unique<steam::Lobby>();
        m_lobby->on_ready([this](uint64_t lobby, bool is_owner) {
            m_recorder.drain(); // start clean
            if (is_owner)
            {
                m_session->host(steam::lobby_transport(*m_lobby, true));
                net_note("hosting in Steam lobby " + std::to_string(lobby));
                if (m_invite_after_host)
                {
                    m_invite_after_host = false;
                    post_notice("You're hosting. Friends can also press Join in their own Esc menu.");
                    invite_friends();
                }
            }
            else
            {
                m_session->join(steam::lobby_transport(*m_lobby, false));
                net_note("joined Steam lobby " + std::to_string(lobby) + " hosted by " + steam::name_of(m_lobby->owner()));
            }
            update_menu_buttons();
        });
        m_lobby->on_fail([this](const std::string& why, const std::string& detail) {
            m_invite_after_host = false;
            net_note(detail);
            post_notice(why);
            m_friends_at = 0;
            update_menu_buttons();
        });
        m_lobby->on_invite_accepted([this](uint64_t lobby, uint64_t friend_id) {
            net_note("accepted invite from " + steam::name_of(friend_id) + " to lobby " + std::to_string(lobby));
            join_lobby(lobby, steam::name_of(friend_id));
        });
    }

    bool lobby_busy() const { return m_lobby && (m_lobby->state() == "joining" || m_lobby->state() == "creating"); }

    void join_lobby(uint64_t lobby, const std::string& name)
    {
        m_joining_name = name;
        m_told_lobbies.insert(lobby);
        m_session->leave();
        net_note("joining lobby " + std::to_string(lobby) + (name.empty() ? "" : " (" + name + ")"));
        if (!m_test_lobbies.empty())
        {
            std::string err;
            auto t = net::tcp_join("127.0.0.1", static_cast<uint16_t>(lobby), err);
            m_recorder.drain();
            if (t) m_session->join(std::move(t));
            else post_notice("Couldn't join: " + err);
        }
        else if (m_lobby) m_lobby->join(lobby);
        update_menu_buttons();
    }

    void invite_friends()
    {
        if (!steam::overlay_on())
        {
            post_notice("The Steam overlay seems to be off, so the invite list may not open. Friends can press Join in their Esc menu instead.");
            net_note("the Steam overlay is off");
        }
        m_lobby->open_invite_dialog();
        net_note("opened Steam invite dialog");
    }

    // Looks for friends to join, and keeps the join status line up to date.
    void join_tick(uint64_t now)
    {
        const bool active = m_session && m_session->active();
        if (!active && !lobby_busy() && (m_steam_ok || !m_test_lobbies.empty()) && now - m_friends_at > (menu_open() ? 2000u : 10000u))
        {
            m_friends_at = now;
            auto found = m_test_lobbies.empty() ? steam::friend_lobbies() : m_test_lobbies;
            for (const auto& l : found)
                if (m_told_lobbies.insert(l.lobby).second)
                    post_notice(l.name + " is playing co-op. To join: Esc, Join " + l.name + (m_view_map.empty() ? " (once your save is loaded)." : "."));
            if (found != m_friend_lobbies)
            {
                m_friend_lobbies = std::move(found);
                update_menu_buttons();
            }
        }
        std::wstring status = widen(join_status());
        if (!active) m_told_to_load = false;
        else if (m_told_to_load && status.empty() && !m_view_map.empty()) // the right map has loaded
        {
            m_told_to_load = false;
            post_notice("You're in " + host_name() + "'s co-op now.");
        }
        if (status == m_join_status) return;
        m_join_status = std::move(status);
        if (!m_join_status.empty()) Output::send<LogLevel::Verbose>(STR("[GCoopN] join status: {}\n"), m_join_status);
    }

    std::string host_name() const
    {
        const auto it = m_session->players().find(0);
        if (it != m_session->players().end()) return it->second;
        return m_joining_name.empty() ? "the host" : m_joining_name;
    }

    // What a joining player is waiting for ("" nothing). Shown until it changes.
    std::string join_status()
    {
        if (m_lobby && m_lobby->state() == "creating") return "Starting co-op...";
        if (m_lobby && m_lobby->state() == "joining") return "Joining " + (m_joining_name.empty() ? std::string("your friend") : m_joining_name) + "...";
        if (!m_session || !m_session->active() || m_session->is_host()) return {};
        const std::string host = host_name();
        if (!m_session->welcomed()) return "Connecting to " + host + "...";
        const std::string host_map = m_host_view_at ? m_host_map : std::string();
        const auto campaign = [](const std::string& map) { return map.rfind("DLC", 0) == 0 ? std::string("Lunar Lights") : std::string("the main campaign"); };
        if (!m_other_map.empty())
        {
            m_told_to_load = true;
            return "Connected to " + host + ". " + (host_map.empty() ? "Load" : host_map.rfind("DLC", 0) == 0 ? "Press Lunar Lights and load" : "Press Play and load") + " your save to join them.";
        }
        if (m_view_map.empty()) return {}; // loading
        if (!host_map.empty() && host_map != m_view_map)
        {
            m_told_to_load = true;
            return host + " is in " + campaign(host_map) + ". Load your save there (from the main menu) to join them.";
        }
        if (m_session->on_other_map()) return host + " is in the other campaign (main or Lunar Lights). Load your save there to join them.";
        if (m_session->opening_ms() > 500) return "Loading " + host + "'s puzzle...";
        return {};
    }

    // Steam launches the game with "+connect_lobby <id>" when an invite is accepted while the
    // game isn't running.
    static uint64_t connect_lobby_from_command_line()
    {
        const std::string cmd = GetCommandLineA();
        const auto pos = cmd.find("+connect_lobby");
        if (pos == std::string::npos) return 0;
        try
        {
            return std::stoull(cmd.substr(pos + 14));
        }
        catch (...)
        {
            return 0;
        }
    }

    std::string net_status_json() const
    {
        std::string s = "{\"ok\":true,\"steam\":{\"available\":" + std::string(m_steam_ok ? "true" : "false");
        if (m_steam_ok)
        {
            s += ",\"me\":" + gcoop::json_str(steam::my_name()) + ",\"id\":\"" + std::to_string(steam::my_id()) + "\"";
            if (m_lobby)
            {
                s += ",\"lobby\":\"" + std::to_string(m_lobby->id()) + "\",\"lobby_state\":" + gcoop::json_str(m_lobby->state());
                std::vector<std::string> names;
                for (uint64_t m : m_lobby->members()) names.push_back(steam::name_of(m));
                s += ",\"members\":" + json_lines(names);
            }
        }
        else
        {
            s += ",\"error\":" + gcoop::json_str(m_steam_error);
        }
        s += "},\"note\":" + gcoop::json_str(m_net_note) + ",\"session\":" + m_session->status_json() + "}";
        return s;
    }

    // Runs on every game-thread pump while an "enter" is in progress.
    void pump_enter()
    {
        auto* cam = UObjectGlobals::FindFirstOf(STR("GeriMapCamera"));
        auto* pc = UObjectGlobals::FindFirstOf(STR("GeriPlayerController"));
        const uint64_t elapsed = GetTickCount64() - m_enter_started;
        if (!cam || !pc || elapsed > 1500)
        {
            m_enter_cube = nullptr;
            return;
        }
        for (const CharType* name : {STR("FocusedObject"), STR("DownClickObject")})
        {
            if (m_enter_phase == 0 && name == std::wstring_view(STR("DownClickObject"))) continue;
            if (auto** p = cam->GetValuePtrByPropertyNameInChain<UObject*>(name)) *p = m_enter_cube;
        }
        if (m_enter_phase == 0 && elapsed > 100)
        {
            m_enter_phase = 1;
            if (auto* fn = pc->GetFunctionByNameInChain(STR("SimulateLeftMouseDown"))) invoke(pc, fn, {});
        }
        else if (m_enter_phase == 1 && elapsed > 300)
        {
            m_enter_phase = 2;
            if (auto* fn = pc->GetFunctionByNameInChain(STR("SimulateLeftMouseUp"))) invoke(pc, fn, {});
        }
    }

    // Current palette colour and input mode from the puzzle UI (defaults for press/tap/drag).
    std::pair<int32_t, uint8_t> ui_color_mode(const std::vector<std::string>& a, size_t mode_idx)
    {
        int32_t color = 0;
        uint8_t mode = 0;
        if (auto* ui = puzzle_ui())
        {
            const auto u = reinterpret_cast<uintptr_t>(ui);
            color = game::read<int32_t>(u + game::ui_off::kSelectedColor);
            mode = game::read<uint8_t>(u + game::ui_off::kSelectedInputMode);
        }
        if (a.size() > mode_idx) mode = static_cast<uint8_t>(to_int(a[mode_idx]));
        if (a.size() > mode_idx + 1) color = to_int(a[mode_idx + 1]);
        return {color, mode};
    }

    void record_event(const std::string& name)
    {
        {
            std::lock_guard lock(m_journal_mutex);
            m_journal.push_back(std::to_string(++m_journal_seq) + " " + name);
            if (m_journal.size() > 200) m_journal.pop_front();
        }
        Output::send<LogLevel::Verbose>(STR("[GCoopN] event {}\n"), widen(name));

        // Whole-board actions the local player took. Gestures, undo and redo are captured by
        // native hooks; restart and clear-notes by their events.
        if (!game::capturing_local()) return;
        actions::Action a;
        if (name == "BPI_OnRestart") a.kind = actions::Action::Kind::Restart;
        else if (name == "BPI_ClearNotesSFX") a.kind = actions::Action::Kind::ClearNotes;
        else return;
        a.depth_after = game::history_depth(current_grid());
        m_recorder.push(std::move(a));
    }

    // Board fingerprint for divergence checks: FNV-1a over edge states and cell colours.
    static uint64_t board_hash()
    {
        auto* grid = current_grid();
        if (!grid) return 0;
        uint64_t h = 1469598103934665603ull;
        auto mix = [&](const void* p, size_t n) {
            const auto* b = static_cast<const uint8_t*>(p);
            for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 1099511628211ull;
        };
        auto eh = game::read_tarray<uint8_t>(grid, game::grid_off::kEdgesH);
        auto ev = game::read_tarray<uint8_t>(grid, game::grid_off::kEdgesV);
        auto cells = game::read_tarray<int32_t>(grid, game::grid_off::kCellColors);
        mix(eh.data(), eh.size());
        mix(ev.data(), ev.size());
        mix(cells.data(), cells.size() * sizeof(int32_t));
        return h;
    }

    session::GameApi make_game_api()
    {
        session::GameApi api;
        api.in_puzzle = [] { return current_grid() != nullptr && current_grid_widget() != nullptr; };
        api.depth = [] { return game::history_depth(current_grid()); };
        // Others' moves (and our own re-applied in a rollback) are never captured as new local moves.
        api.apply = [this](const actions::Action& a) {
            const bool was = game::g_applying_remote;
            game::g_applying_remote = true;
            const bool ok = apply_action(a).find("\"ok\":true") != std::string::npos;
            game::g_applying_remote = was;
            return ok;
        };
        api.step_history = [](int n) {
            auto* ui = puzzle_ui();
            if (!ui) return;
            auto* fn = ui->GetFunctionByNameInChain(n > 0 ? STR("BP_Undo") : STR("BP_Redo"));
            if (!fn) return;
            game::g_applying_remote = true;
            for (int i = 0; i < std::abs(n); ++i) invoke(ui, fn, {});
            game::g_applying_remote = false;
        };
        api.board_hash = [] { return board_hash(); };
        api.current_puzzle = [] { return g_open_cube ? puzzle_path(g_open_cube) : std::string(); };
        api.snapshot = [] {
            auto* grid = current_grid();
            return grid ? base64_encode(game::board_snapshot(grid)) : std::string();
        };
        api.load_snapshot = [](const std::string& b64) {
            // The grid refresh fires BPI_OnRestart; that must not be captured as a local action.
            game::g_applying_remote = true;
            const bool ok = game::load_board_snapshot(current_grid(), base64_decode(b64));
            game::g_applying_remote = false;
            return ok;
        };
        api.board = [] {
            auto* grid = current_grid();
            return grid ? game::board_snapshot(grid) : std::vector<uint8_t>{};
        };
        api.set_board = [](const std::vector<uint8_t>& board) {
            game::g_applying_remote = true;
            const bool ok = game::load_board_snapshot(current_grid(), board);
            game::g_applying_remote = false;
            return ok;
        };
        api.decode = [](const std::string& b64) { return base64_decode(b64); };
        api.puzzle_on_map = [this](const std::string& path) {
            using OnMap = session::GameApi::OnMap;
            auto* cube = find_cube_by_path(path);
            if (!cube) return OnMap::No;
            // The overlay needs a player controller with a local player, so it doubles as "this map
            // has started"; give the map a second after that.
            auto* pc = UObjectGlobals::FindFirstOf(STR("PlayerController"));
            const bool started = pc && pc == m_map_overlay_pc && GetTickCount64() - m_map_overlay_made > 1000;
            return started && game::cube_ready(cube) ? OnMap::Ready : OnMap::Loading;
        };
        api.open_puzzle = [this](const std::string& path) {
            auto* cube = find_cube_by_path(path);
            if (!cube) return false;
            close_menu();
            // Direct call (works whatever the camera or mouse is doing, and for puzzles this save
            // hasn't unlocked); fall back to the simulated click if natives are off.
            bool forced = false;
            if (game::enter_cube(cube, true, &forced))
            {
                if (forced)
                {
                    m_forced_cube = cube;
                    m_forced_path = path;
                    net_note("opened " + path + ", which this save has not unlocked yet");
                }
                return true;
            }
            m_enter_cube = cube;
            m_enter_started = GetTickCount64();
            m_enter_phase = 0;
            return true;
        };
        api.close_puzzle = [] {
            auto* ui = puzzle_ui();
            if (!ui || !current_cube()) return;
            if (auto* fn = ui->GetFunctionByNameInChain(STR("BP_Close"))) invoke(ui, fn, {});
        };
        api.set_undo_floor = [this](bool on) {
            auto* grid = current_grid();
            game::g_undo_floor_grid = on ? grid : nullptr;
            game::g_undo_floor_depth = on ? game::history_depth(grid) : 0;
            game::g_undo_via_host = on && m_session && !m_session->is_host();
        };
        api.now_ms = [] { return GetTickCount64(); };
        api.local_busy = [this] { return m_recorder.active(); };
        api.log = [](const std::string& m) { Output::send<LogLevel::Verbose>(STR("[GCoopN] session: {}\n"), widen(m)); };
        api.notice = [this](const std::string& m) { post_notice(m); };
        api.host_view = [this](const std::string& p) { on_host_view(p); };
        api.host_walls = [this](const std::string& p) { on_host_walls(p); };
        api.ended = [this] {
            m_queue.post([this] {
                m_session->leave();
                if (m_lobby) m_lobby->leave();
                update_menu_buttons();
            });
        };
        return api;
    }

    // Applies an action received from another player, through the game's own code.
    std::string apply_action(const actions::Action& a)
    {
        using K = actions::Action::Kind;
        // Same auto-colour picks as the player who did it (see game::kGridColorSeed).
        if (a.has_seed)
            if (auto* gw = current_grid_widget()) game::set_color_seed(game::grid_of(gw), a.seed);
        if (a.kind == K::Gesture)
        {
            auto* gw = current_grid_widget();
            if (!gw) return gcoop::json_error("not in a puzzle");
            if (!game::replay_gesture(gw, a.points, a.color, a.mode, a.left)) return gcoop::json_error("replay unavailable");
            return "{\"ok\":true}";
        }
        if (a.kind == K::Palette) return apply_palette(a.palette);
        if (a.kind == K::Outline || a.kind == K::Fill)
        {
            auto* gw = current_grid_widget();
            if (!gw) return gcoop::json_error("not in a puzzle");
            const bool ok = a.kind == K::Outline ? game::replay_outline(gw, a.cell_x, a.cell_y)
                                                 : !a.points.empty() && game::replay_fill(gw, a.color, a.points[0].first, a.points[0].second);
            return ok ? "{\"ok\":true}" : gcoop::json_error("replay unavailable");
        }
        const CharType* fn_name = a.kind == K::Undo      ? STR("BP_Undo")
                                  : a.kind == K::Redo    ? STR("BP_Redo")
                                  : a.kind == K::Restart ? STR("BP_Restart")
                                                         : STR("BP_ClearNotes");
        auto* ui = puzzle_ui();
        if (!ui) return gcoop::json_error("no puzzle UI");
        auto* fn = ui->GetFunctionByNameInChain(fn_name);
        if (!fn) return gcoop::json_error("missing UI function");
        game::g_applying_remote = true;
        invoke(ui, fn, {});
        game::g_applying_remote = false;
        return "{\"ok\":true}";
    }

    // Everything below runs on the game thread (the bridge posts handlers to m_queue).
    void register_commands()
    {
        using Args = std::vector<std::string>;

        m_bridge.add("ping", "-> mod version and whether native functions verified", [](const Args&) {
            return std::string("{\"ok\":true,\"version\":\"") + session::kModVersion + "\",\"native\":" + (game::g_ok ? "true" : "false") + "}";
        });

        m_bridge.add("update", "[check [url] | install | menu] -> in-game updater state; check asks GitHub (or url) for the latest release",
                     [this](const Args& a) {
            if (!a.empty() && a[0] == "check")
            {
                if (a.size() > 1) m_updater.set_source(widen(a[1]));
                m_updater.start_check();
            }
            else if (!a.empty() && a[0] == "install") { m_update_tried = true; m_updater.install(); }
            else if (!a.empty() && a[0] == "menu") on_menu_button(MenuAction::Update);
            static const char* names[] = {"idle", "checking", "uptodate", "available", "downloading", "installed", "failed"};
            return std::string("{\"ok\":true,\"state\":\"") + names[static_cast<int>(m_updater.state())] + "\",\"current\":" +
                   gcoop::json_str(session::kModVersion) + ",\"latest\":" + gcoop::json_str(m_updater.latest()) +
                   ",\"error\":" + gcoop::json_str(m_updater.error()) + ",\"log\":" + gcoop::json_str(m_updater.log()) + "}";
        });

        m_bridge.add("state", "-> full board state of the open puzzle (edges, cells, regions, cursor...)", [](const Args&) {
            auto* cube = current_cube();
            auto* grid = current_grid();
            if (!cube || !grid) return std::string("{\"ok\":true,\"in_puzzle\":false}");
            const auto g = reinterpret_cast<uintptr_t>(grid);
            auto edges_h = game::read_tarray<uint8_t>(grid, game::grid_off::kEdgesH);
            auto edges_v = game::read_tarray<uint8_t>(grid, game::grid_off::kEdgesV);
            auto cells = game::read_tarray<int32_t>(grid, game::grid_off::kCellColors);
            auto regions = game::read_tarray<int32_t>(grid, game::grid_off::kCellRegions);
            auto mask = game::read_tarray<uint8_t>(grid, game::grid_off::kCellMask);
            std::string out = "{\"ok\":true,\"in_puzzle\":true";
            out += ",\"puzzle\":" + gcoop::json_str(read_fstring(cube, kCubePuzzleDirectory) + "/" + read_fstring(cube, kCubePuzzleFile));
            out += ",\"grid\":" + gcoop::json_str(hex(g));
            out += ",\"cell_stride\":" + std::to_string(stride_of(grid, game::grid_off::kCellColors));
            out += ",\"h_stride\":" + std::to_string(stride_of(grid, game::grid_off::kEdgesH));
            out += ",\"v_stride\":" + std::to_string(stride_of(grid, game::grid_off::kEdgesV));
            out += ",\"undo_count\":" + std::to_string(game::read<int32_t>(g + game::grid_off::kUndoStack + 8));
            if (auto* w = current_grid_widget())
            {
                const auto wa = reinterpret_cast<uintptr_t>(w);
                char buf[96];
                snprintf(buf, sizeof(buf), "[%.3f,%.3f]", game::read<float>(wa + game::widget_off::kCursorX),
                         game::read<float>(wa + game::widget_off::kCursorY));
                out += ",\"cursor\":" + std::string(buf);
                out += ",\"mouse_state\":" + std::to_string(game::read<uint8_t>(wa + game::widget_off::kMouseState));
            }
            out += ",\"edges_h\":" + gcoop::json_array(std::vector<int>(edges_h.begin(), edges_h.end()));
            out += ",\"edges_v\":" + gcoop::json_array(std::vector<int>(edges_v.begin(), edges_v.end()));
            out += ",\"cells\":" + gcoop::json_array(cells);
            out += ",\"regions\":" + gcoop::json_array(regions);
            out += ",\"mask\":" + gcoop::json_array(std::vector<int>(mask.begin(), mask.end()));
            return out + "}";
        });

        m_bridge.add("edge", "<type 0=h|1=v> <x> <y> -> edge state via the game's GetEdgeState", [](const Args& a) {
            if (a.size() != 3) return gcoop::json_error("usage: edge <type> <x> <y>");
            if (!game::g_ok) return gcoop::json_error("native functions disabled");
            auto* grid = current_grid();
            if (!grid) return gcoop::json_error("not in a puzzle");
            const int s = game::get_edge_state(grid, to_int(a[1]), to_int(a[2]), static_cast<uint8_t>(to_int(a[0])));
            return "{\"ok\":true,\"state\":" + std::to_string(s) + "}";
        });

        m_bridge.add("place", "<type> <x> <y> -> place a border through the game's PlaceBorder", [](const Args& a) {
            if (a.size() != 3) return gcoop::json_error("usage: place <type> <x> <y>");
            if (!game::g_ok) return gcoop::json_error("native functions disabled");
            auto* grid = current_grid();
            if (!grid) return gcoop::json_error("not in a puzzle");
            const auto type = static_cast<uint8_t>(to_int(a[0]));
            const int x = to_int(a[1]), y = to_int(a[2]);
            const int before = game::get_edge_state(grid, x, y, type);
            game::place_border(grid, x, y, type);
            const int after = game::get_edge_state(grid, x, y, type);
            return "{\"ok\":true,\"before\":" + std::to_string(before) + ",\"after\":" + std::to_string(after) + "}";
        });

        m_bridge.add("ui", "-> puzzle UI selection: colour, input mode (0 Hybrid,1 Merge,2 Borders,3 Drawing)", [this](const Args&) {
            auto* ui = puzzle_ui();
            if (!ui) return gcoop::json_error("no puzzle UI");
            auto [color, mode] = ui_color_mode({}, 99);
            return "{\"ok\":true,\"color\":" + std::to_string(color) + ",\"mode\":" + std::to_string(mode) + "}";
        });

        m_bridge.add("cursor", "<x> <y> -> set the grid-space cursor (cells are 1 unit; cell c spans c..c+1)", [](const Args& a) {
            if (a.size() != 2) return gcoop::json_error("usage: cursor <x> <y>");
            auto* gw = current_grid_widget();
            if (!gw) return gcoop::json_error("not in a puzzle");
            game::set_cursor(gw, std::stof(a[0]), std::stof(a[1]));
            return std::string("{\"ok\":true}");
        });

        m_bridge.add("tap", "<x> <y> [mode] [color] [button 1=left|0=right] -> replay a press+release at a grid point", [this](const Args& a) {
            if (a.size() < 2) return gcoop::json_error("usage: tap <x> <y> [mode] [color] [button]");
            auto* gw = current_grid_widget();
            if (!gw) return gcoop::json_error("not in a puzzle");
            auto [color, mode] = ui_color_mode(a, 2);
            const uint8_t left = a.size() > 4 ? static_cast<uint8_t>(to_int(a[4]) != 0) : 1;
            const float x = std::stof(a[0]), y = std::stof(a[1]);
            if (!game::replay_gesture(gw, {{x, y}}, color, mode, left)) return gcoop::json_error("replay unavailable (natives or hook missing)");
            return "{\"ok\":true,\"mode\":" + std::to_string(mode) + ",\"color\":" + std::to_string(color) + "}";
        });

        m_bridge.add("net",
                     "host | invite | join <lobby> | leave | status  (Steam);  friends -> joinable friends and the join status;  friend-dev [<name> <port>...]  (test copies);  host-dev [port] | join-dev [port]  (local TCP for tests)",
                     [this](const Args& a) {
                         if (a.empty() || a[0] == "status") return net_status_json();
                         if (a[0] == "leave")
                         {
                             m_session->leave();
                             if (m_lobby) m_lobby->leave();
                             return net_status_json();
                         }
                         if (a[0] == "host" || a[0] == "invite" || a[0] == "join")
                         {
                             if (!m_steam_ok || !m_lobby) return gcoop::json_error("Steam unavailable: " + m_steam_error);
                             if (a[0] == "host")
                             {
                                 m_session->leave();
                                 m_lobby->create(4);
                                 net_note("creating Steam lobby...");
                             }
                             else if (a[0] == "invite")
                             {
                                 if (!m_lobby->id()) return gcoop::json_error("not in a lobby; use net host first");
                                 m_lobby->open_invite_dialog();
                                 net_note("opened Steam invite dialog");
                             }
                             else
                             {
                                 if (a.size() < 2) return gcoop::json_error("usage: net join <lobby id>");
                                 join_lobby(std::stoull(a[1]), "");
                             }
                             return net_status_json();
                         }
                         if (a[0] == "friends")
                         {
                             std::vector<std::string> l;
                             for (const auto& f : m_steam_ok ? steam::friend_lobbies() : m_test_lobbies) l.push_back(f.name + " " + std::to_string(f.lobby));
                             return "{\"ok\":true,\"friends\":" + json_lines(l) + ",\"join_status\":" + gcoop::json_str(narrow(m_join_status)) + "}";
                         }
                         if (a[0] == "steam-probe") // reads only; the copy stays off Steam otherwise
                         {
                             if (gcoop::test_copy_name().empty()) return gcoop::json_error("only in a test copy");
                             std::string e;
                             if (!steam::load(e)) return gcoop::json_error(e);
                             std::vector<std::string> l;
                             for (const auto& f : steam::friend_lobbies()) l.push_back(f.name + " " + std::to_string(f.lobby));
                             return "{\"ok\":true,\"summary\":" + gcoop::json_str(steam::friends_summary()) + ",\"lobbies\":" + json_lines(l) + "}";
                         }
                         if (a[0] == "friend-dev") // pretend these friends host on local ports
                         {
                             if (gcoop::test_copy_name().empty()) return gcoop::json_error("only in a test copy");
                             m_test_lobbies.clear();
                             for (size_t i = 1; i + 1 < a.size(); i += 2) m_test_lobbies.push_back({static_cast<uint64_t>(to_int(a[i + 1])), a[i]});
                             if (m_test_lobbies.empty()) m_friend_lobbies.clear();
                             m_friends_at = 0;
                             update_menu_buttons();
                             return std::string("{\"ok\":true}");
                         }
                         const uint16_t port = static_cast<uint16_t>(a.size() > 1 ? to_int(a[1]) : 27700);
                         std::string err;
                         if (a[0] == "host-dev")
                         {
                             auto t = net::tcp_host(port, err);
                             if (!t) return gcoop::json_error(err);
                             m_recorder.drain(); // start clean
                             m_session->host(std::move(t));
                             return net_status_json();
                         }
                         if (a[0] == "join-dev")
                         {
                             auto t = net::tcp_join("127.0.0.1", port, err);
                             if (!t) return gcoop::json_error(err);
                             m_recorder.drain();
                             m_session->join(std::move(t));
                             return net_status_json();
                         }
                         return gcoop::json_error("usage: net host | invite | join <lobby> | leave | status | host-dev [port] | join-dev [port]");
                     });

        m_bridge.add("record", "<puzzle path substring> -> the puzzle's save record (solved, opened, cells, components, edges)", [](const Args& a) {
            if (a.size() != 1) return gcoop::json_error("usage: record <puzzle path substring>");
            auto* pm = UObjectGlobals::FindFirstOf(STR("PuzzleManager"));
            if (!pm) return gcoop::json_error("no PuzzleManager");
            const auto save = game::read<uintptr_t>(reinterpret_cast<uintptr_t>(pm) + game::save_off::kActiveSaveData);
            if (!save) return gcoop::json_error("no active save");
            std::string out;
            int matches = 0;
            game::for_each_save_entry(reinterpret_cast<void*>(save + game::save_off::kPuzzleData), [&](uintptr_t elem, uintptr_t v) {
                const std::string key = read_fstring(reinterpret_cast<void*>(elem), 0);
                if (key.find(a[0]) == std::string::npos) return false;
                ++matches;
                auto cells = game::read_tarray<int32_t>(reinterpret_cast<void*>(v), game::save_off::kCellColors);
                auto comps = game::read_tarray<int32_t>(reinterpret_cast<void*>(v), game::save_off::kComponentIds);
                auto edges = game::read_tarray<uint8_t>(reinterpret_cast<void*>(v), game::save_off::kEdgeStates);
                out = "{\"ok\":true,\"key\":" + gcoop::json_str(key) + ",\"address\":" + gcoop::json_str(hex(v)) +
                      ",\"solved\":" + std::to_string(game::read<uint8_t>(v + game::save_off::kSolved)) +
                      ",\"opened\":" + std::to_string(game::read<uint8_t>(v + game::save_off::kOpened)) +
                      ",\"cells\":" + gcoop::json_array(cells) + ",\"components\":" + gcoop::json_array(comps) +
                      ",\"edges\":" + gcoop::json_array(std::vector<int>(edges.begin(), edges.end())) + "}";
                return true;
            });
            return matches ? out : gcoop::json_error("no save record matches " + a[0]);
        });

        m_bridge.add("record-poke", "<puzzle> <edges|cells|components> <index> <value> -> change one value in a save record (tests)", [](const Args& a) {
            if (a.size() != 4) return gcoop::json_error("usage: record-poke <puzzle> <edges|cells|components> <index> <value>");
            auto* pm = UObjectGlobals::FindFirstOf(STR("PuzzleManager"));
            if (!pm) return gcoop::json_error("no PuzzleManager");
            const auto save = game::read<uintptr_t>(reinterpret_cast<uintptr_t>(pm) + game::save_off::kActiveSaveData);
            bool done = false;
            std::string err = "no save record matches " + a[0];
            game::for_each_save_entry(reinterpret_cast<void*>(save + game::save_off::kPuzzleData), [&](uintptr_t elem, uintptr_t v) {
                if (read_fstring(reinterpret_cast<void*>(elem), 0).find(a[0]) == std::string::npos) return false;
                const size_t off = a[1] == "edges" ? game::save_off::kEdgeStates
                                   : a[1] == "cells" ? game::save_off::kCellColors
                                                     : game::save_off::kComponentIds;
                const auto data = game::read<uintptr_t>(v + off);
                const auto num = game::read<int32_t>(v + off + 8);
                const int idx = to_int(a[2]);
                if (!data || idx < 0 || idx >= num)
                {
                    err = "index out of range (num " + std::to_string(num) + ")";
                    return true;
                }
                if (a[1] == "edges") *reinterpret_cast<uint8_t*>(data + idx) = static_cast<uint8_t>(to_int(a[3]));
                else *reinterpret_cast<int32_t*>(data + idx * 4) = to_int(a[3]);
                done = true;
                return true;
            });
            return done ? std::string("{\"ok\":true}") : gcoop::json_error(err);
        });

        m_bridge.add("grid-snap", "save <name> | load <name> [norefresh] -> copy board arrays out of / into the live grid (tests)",
                     [this](const Args& a) {
                         if (a.size() < 2) return gcoop::json_error("usage: grid-snap save|load <name> [norefresh]");
                         auto* grid = current_grid();
                         if (!grid) return gcoop::json_error("not in a puzzle");
                         const size_t offs[] = {game::grid_off::kEdgesH, game::grid_off::kEdgesV, game::grid_off::kCellColors,
                                                game::grid_off::kCellRegions};
                         const size_t elem[] = {1, 1, 4, 4};
                         const auto g = reinterpret_cast<uintptr_t>(grid);
                         if (a[0] == "save")
                         {
                             std::vector<std::vector<uint8_t>> snap;
                             for (int i = 0; i < 4; ++i)
                             {
                                 const auto data = game::read<uintptr_t>(g + offs[i]);
                                 const auto num = game::read<int32_t>(g + offs[i] + 8);
                                 std::vector<uint8_t> bytes(static_cast<size_t>(num) * elem[i]);
                                 std::memcpy(bytes.data(), reinterpret_cast<void*>(data), bytes.size());
                                 snap.push_back(std::move(bytes));
                             }
                             m_snaps[a[1]] = std::move(snap);
                             return std::string("{\"ok\":true}");
                         }
                         auto it = m_snaps.find(a[1]);
                         if (it == m_snaps.end()) return gcoop::json_error("no snapshot " + a[1]);
                         for (int i = 0; i < 4; ++i)
                         {
                             const auto num = game::read<int32_t>(g + offs[i] + 8);
                             if (static_cast<size_t>(num) * elem[i] != it->second[i].size()) return gcoop::json_error("size mismatch");
                         }
                         const std::string mode = a.size() > 2 ? a[2] : "";
                         const uint8_t* src[4];
                         for (int i = 0; i < 4; ++i) src[i] = it->second[i].data();
                         if (mode != "norefresh") game::set_board(grid, src);
                         else
                             for (int i = 0; i < 4; ++i)
                                 std::memcpy(reinterpret_cast<void*>(game::read<uintptr_t>(g + offs[i])), src[i], it->second[i].size());
                         if (mode != "norefresh") game::refresh(grid);
                         return std::string("{\"ok\":true}");
                     });

        m_bridge.add("menu", "inject | show | hide | click <progress|host|invite|follow|leave|update|check> | progress | list -> pause-menu co-op buttons (tests)", [this](const Args& a) {
            if (a.empty()) return gcoop::json_error("usage: menu inject|show|hide|click <host|invite|leave>|list");
            auto* escape = UObjectGlobals::FindFirstOf(STR("WBP_EscapeMenu_C"));
            if (!escape) return gcoop::json_error("no escape menu yet");
            menu_alive();
            if (a[0] == "progress")
            {
                refresh_progress(true);
                std::vector<std::string> out, detail; // detail: name|open|later|solved/total per difficulty
                for (const auto& row : m_progress_rows)
                {
                    std::string d = narrow(row.name) + "|" + std::to_string(row.total - row.later) + "|" + std::to_string(row.later);
                    for (size_t i = 0; i < row.level_total.size(); ++i) d += "|" + std::to_string(row.level_solved[i]) + "/" + std::to_string(row.level_total[i]);
                    detail.push_back(d);
                    std::string l = narrow(row.name);
                    for (int n : row.solved) l += "|" + std::to_string(n);
                    out.push_back(l + "|" + std::to_string(row.total));
                }
                return "{\"ok\":true,\"open\":" + std::string(m_progress_open ? "true" : "false") + ",\"shown\":" + (m_progress_overlay ? "true" : "false") + ",\"rows\":" + json_lines(out) + ",\"detail\":" + json_lines(detail) + "}";
            }
            if (a[0] == "inject") inject_menu_buttons(escape);
            else if (a[0] == "show")
            {
                if (auto* fn = escape->GetFunctionByNameInChain(STR("AddToViewport"))) invoke(escape, fn, {"50"});
            }
            else if (a[0] == "hide")
            {
                if (auto* fn = escape->GetFunctionByNameInChain(STR("RemoveFromParent"))) invoke(escape, fn, {});
            }
            else if (a[0] == "click" && a.size() > 1 && a[1] == "check")
            {
                for (const auto& b : m_settings_buttons)
                    if (auto* w = b.button.Get())
                        if (auto* fn = w->GetFunctionByNameInChain(
                                STR("BndEvt__WBP_MenuButton_Button_109_K2Node_ComponentBoundEvent_2_OnButtonClickedEvent__DelegateSignature")))
                        {
                            invoke(w, fn, {});
                            break;
                        }
            }
            else if (a[0] == "click" && a.size() > 1)
            {
                const MenuAction want = a[1] == "join" ? MenuAction::Join : a[1] == "join2" ? MenuAction::Join2 : a[1] == "host" ? MenuAction::Host : a[1] == "invite" ? MenuAction::Invite : a[1] == "update" ? MenuAction::Update : a[1] == "follow" ? MenuAction::Follow : a[1] == "progress" ? MenuAction::Progress : MenuAction::Leave;
                for (const auto& b : m_menu_buttons)
                    if (b.action == want)
                        if (auto* fn = b.widget->GetFunctionByNameInChain(
                                STR("BndEvt__WBP_MenuButton_Button_109_K2Node_ComponentBoundEvent_2_OnButtonClickedEvent__DelegateSignature")))
                            invoke(b.widget, fn, {}); // goes through ProcessEvent, like a real click
            }
            std::vector<std::string> lines;
            for (const auto& b : m_menu_buttons)
            {
                auto* fn = b.holder->GetFunctionByNameInChain(STR("GetVisibility"));
                std::string vis = fn ? invoke(b.holder, fn, {}) : "?";
                const auto p = vis.find("\"ReturnValue\":");
                const char* nm = b.action == MenuAction::Join ? "join" : b.action == MenuAction::Join2 ? "join2" : b.action == MenuAction::Host ? "host" : b.action == MenuAction::Invite ? "invite" : b.action == MenuAction::Update ? "update" : b.action == MenuAction::Follow ? "follow" : b.action == MenuAction::Progress ? "progress" : "leave";
                lines.push_back(std::string(nm) + " visibility=" + (p != std::string::npos ? vis.substr(p + 14, 1) : "?") +
                                (b.action == MenuAction::Update ? " text=" + narrow(m_update_label) : std::string()));
            }
            lines.push_back("settings buttons=" + std::to_string(m_settings_buttons.size()) + " text=" + narrow(settings_button_label()));
            return "{\"ok\":true,\"buttons\":" + json_lines(lines) + "}";
        });

        m_bridge.add("getprop", "<object> <property> [property...] -> raw value (hex; as float too when 4 bytes; bools decoded)", [](const Args& a) {
            if (a.size() < 2) return gcoop::json_error("usage: getprop <object> <property> [property...]");
            UObject* obj = resolve_object(a[0]);
            if (!obj) return gcoop::json_error("no object " + a[0]);
            std::vector<std::string> lines;
            for (size_t i = 1; i < a.size(); ++i)
            {
                FProperty* p = find_prop(obj, widen(a[i]).c_str());
                if (!p) { lines.push_back(a[i] + " = (no such property)"); continue; }
                if (p->IsA<FBoolProperty>())
                {
                    lines.push_back(a[i] + " = " + (static_cast<FBoolProperty*>(p)->GetPropertyValueInContainer(obj) ? "true" : "false"));
                    continue;
                }
                const auto* bytes = reinterpret_cast<const uint8_t*>(obj) + p->GetOffset_ForInternal();
                const int32_t n = (std::min)(p->GetSize(), 64);
                std::string h;
                char b[4];
                for (int32_t k = 0; k < n; ++k) { snprintf(b, sizeof(b), "%02x", bytes[k]); h += b; }
                if (n == 4) { float f; std::memcpy(&f, bytes, 4); h += " (" + std::to_string(f) + ")"; }
                lines.push_back(a[i] + " = " + h);
            }
            return "{\"ok\":true,\"values\":" + json_lines(lines) + "}";
        });

        m_bridge.add("notice", "[\"<text>\"] -> show an on-screen co-op message (tests); no text: list the current ones", [this](const Args& a) {
            if (a.empty())
            {
                std::vector<std::string> lines;
                for (const auto& n : m_notices) lines.push_back(narrow(n.text));
                return "{\"ok\":true,\"notices\":" + json_lines(lines) + "}";
            }
            std::string s;
            for (const auto& x : a) s += (s.empty() ? "" : " ") + x;
            post_notice(s);
            return std::string("{\"ok\":true,\"notices\":") + std::to_string(m_notices.size()) + "}";
        });

        m_bridge.add("overlay-debug", "-> cursor overlay diagnostics", [this](const Args&) {
            std::string cur;
            if (m_session)
                for (const auto& [pid, c] : m_session->cursors())
                {
                    float ix, iy, iz;
                    cursor_pos(c, ix, iy, iz);
                    cur += std::to_string(pid) + ":" + c.kind + " e" + std::to_string(c.epoch) + " (" + std::to_string(c.x) + "," +
                           std::to_string(c.y) + ") drawn (" + std::to_string(ix) + "," + std::to_string(iy) + ") p" + std::to_string(c.pressed) +
                           " trail" + std::to_string(c.trail.size()) + "; ";
                }
            return "{\"ok\":true,\"draw_calls\":" + std::to_string(m_dbg_draw_calls) + ",\"drawn\":" + std::to_string(m_dbg_drawn) +
                   ",\"last\":" + gcoop::json_str(m_dbg_last_skip) + ",\"painter\":" + (m_painter.ok() ? "true" : "false") +
                   ",\"shared\":" + ((m_session && m_session->shared_board()) ? "true" : "false") +
                   ",\"epoch\":" + std::to_string(m_session ? m_session->epoch() : -1) + ",\"cursors\":" + gcoop::json_str(cur) +
                   ",\"map_overlay\":" + gcoop::json_str(hex(reinterpret_cast<uintptr_t>(m_map_overlay))) + ",\"map_paints\":" + std::to_string(m_dbg_map_paints) +
                   ",\"wpainter\":" + (m_wpainter.ok() ? "true" : "false") + ",\"cube_spots\":" + std::to_string(m_cube_spots.size()) +
                   ",\"badges_drawn\":" + std::to_string(m_dbg_badges_drawn) + ",\"badge_us\":" + std::to_string(m_dbg_badge_us) +
                   ",\"done\":" + gcoop::json_str(done_summary()) + "}";
        });

        m_bridge.add("overlay-style", "[aa=0|1] [trail=px] [cursor=px] [size=pt] [font=N] [lift=px] -> tune / show the cursor overlay style", [this](const Args& a) {
            auto fonts = loaded_fonts();
            for (const auto& kv : a)
            {
                const auto eq = kv.find('=');
                if (eq == std::string::npos) continue;
                const std::string k = kv.substr(0, eq), v = kv.substr(eq + 1);
                if (k == "aa") m_wpainter.antialias = v != "0";
                else if (k == "trail") m_trail_thick = std::stof(v);
                else if (k == "cursor") m_cursor_thick = std::stof(v);
                else if (k == "size") m_font_size = std::stoi(v);
                else if (k == "font" && std::stoul(v) < fonts.size()) m_label_font = fonts[std::stoul(v)];
                else if (k == "lift") m_badge_lift = std::stof(v);
                else if (k == "badge") m_badge_size = std::stof(v);
            }
            std::vector<std::string> names;
            for (auto* f : fonts) names.push_back((f == label_font() ? "* " : "  ") + narrow(f->GetFullName()));
            return "{\"ok\":true,\"aa\":" + std::string(m_wpainter.antialias ? "true" : "false") + ",\"trail\":" + std::to_string(m_trail_thick) +
                   ",\"cursor\":" + std::to_string(m_cursor_thick) + ",\"size\":" + std::to_string(m_font_size) + ",\"fonts\":" + json_lines(names) + "}";
        });

        m_bridge.add("board-snap","-> base64 snapshot of the open puzzle's board (as sent in ENTER)", [](const Args&) {
            auto* grid = current_grid();
            if (!grid) return gcoop::json_error("not in a puzzle");
            return "{\"ok\":true,\"puzzle\":" + gcoop::json_str(puzzle_path(current_cube())) + ",\"snapshot\":\"" +
                   base64_encode(game::board_snapshot(grid)) + "\"}";
        });

        m_bridge.add("catch-grid-load", "on | status -> watch the next PuzzleGrid constructed (load a save after this)", [this](const Args& a) {
            if (!a.empty() && a[0] == "on") m_catch_grid_load = true;
            return "{\"ok\":true,\"armed\":" + std::string(m_catch_grid_load ? "true" : "false") + ",\"caught_grid\":" +
                   gcoop::json_str(hex(m_caught_grid.load())) + "}";
        });

        m_bridge.add("exit", "-> close the open puzzle (as the Exit button does)", [](const Args&) {
            auto* ui = puzzle_ui();
            if (!ui || !current_cube()) return gcoop::json_error("not in a puzzle");
            auto* fn = ui->GetFunctionByNameInChain(STR("BP_Close"));
            if (!fn) return gcoop::json_error("no BP_Close");
            return invoke(ui, fn, {});
        });

        m_bridge.add("outbox", "-> drain the local player's captured actions (text form)", [this](const Args&) {
            std::vector<std::string> lines;
            for (const auto& a : m_recorder.drain()) lines.push_back(a.to_text());
            return "{\"ok\":true,\"actions\":" + json_lines(lines) + "}";
        });

        m_bridge.add("apply", "\"<action text>\" -> apply an action as if received from another player", [this](const Args& a) {
            if (a.empty()) return gcoop::json_error("usage: apply \"<action text>\"");
            std::string line;
            for (size_t i = 0; i < a.size(); ++i) line += (i ? " " : "") + a[i];
            actions::Action act;
            if (!actions::Action::from_text(line, act)) return gcoop::json_error("cannot parse action");
            return apply_action(act);
        });

        m_bridge.add("inputaction", "<tertiary|flood> <x> <y> -> run the UI's own handler for that input action at a grid point, as local input (tests)",
                     [this](const Args& a) {
                         if (a.size() != 3 || !game::g_ok) return gcoop::json_error("usage: inputaction <tertiary|flood> <x> <y>");
                         auto* ui = puzzle_ui();
                         auto* gw = current_grid_widget();
                         if (!ui || !gw) return gcoop::json_error("not in a puzzle");
                         const uintptr_t rva = a[0] == "tertiary" ? game::kRvaUiTertiaryClick : a[0] == "flood" ? game::kRvaUiFloodPaint : 0;
                         if (!rva) return gcoop::json_error("unknown action");
                         const bool was = game::g_simulate_local;
                         game::g_simulate_local = true;
                         game::g_override_widget = gw;
                         game::g_override_x = std::stof(a[1]);
                         game::g_override_y = std::stof(a[2]);
                         reinterpret_cast<void(__fastcall*)(void*)>(game::g_base + rva)(ui);
                         game::g_override_widget = nullptr;
                         game::g_simulate_local = was;
                         return std::string("{\"ok\":true}");
                     });

        m_bridge.add("view", "[set <x> <y> <z> <yaw> <zoom> | follow <on|off> | walk <ms> [west] | cost] -> map camera, following and opened walls", [this](const Args& a) {
            if (a.size() == 6 && a[0] == "set")
                write_view({std::stof(a[1]), std::stof(a[2]), std::stof(a[3]), std::stof(a[4]), std::stof(a[5])});
            else if (a.size() == 2 && a[0] == "follow") set_follow_view(a[1] == "on");
            else if (a.size() >= 2 && a[0] == "walk") // like holding a movement key
            {
                m_walk_until = GetTickCount64() + std::stoul(a[1]);
                m_walk_x = a.size() > 2 && a[2] == "west" ? -1.0f : 1.0f;
            }
            else if (a.size() == 1 && a[0] == "cost")
            {
                char c[160];
                snprintf(c, sizeof(c), "{\"ok\":true,\"ticks\":%llu,\"avg_us\":%.1f,\"max_us\":%.1f,\"drift\":%.3f}", static_cast<unsigned long long>(m_view_ticks),
                         m_view_ticks ? m_view_us / static_cast<double>(m_view_ticks) : 0.0, m_view_us_max, m_drift);
                m_view_us = m_view_us_max = 0;
                m_view_ticks = 0;
                m_drift = 0;
                return std::string(c);
            }
            MapView v;
            const bool ok = read_view(v);
            std::string walls;
            for (const auto& w : m_opened_walls) walls += (walls.empty() ? "" : ",") + w.name;
            char buf[200];
            snprintf(buf, sizeof(buf), "{\"ok\":true,\"on_map\":%s,\"map\":\"%s\",\"view\":[%.0f,%.0f,%.0f,%.1f,%.0f],\"follow\":%s,\"home\":%s,\"opened\":\"",
                     ok ? "true" : "false", m_view_map.c_str(), v.x, v.y, v.z, v.yaw, v.zoom, m_follow_view ? "true" : "false",
                     m_has_home ? "true" : "false");
            return buf + walls + "\"}";
        });

        m_bridge.add("palette", "-> the colour wheel's colours in the set's own order (UI CustomPalette)", [this](const Args&) {
            auto* ui = puzzle_ui();
            if (!ui) return gcoop::json_error("no puzzle UI");
            std::string s;
            for (int32_t c : read_int_set(reinterpret_cast<uint8_t*>(ui) + kUiCustomPalette, false)) s += (s.empty() ? "" : ",") + std::to_string(c);
            return "{\"ok\":true,\"palette\":\"" + s + "\"}";
        });

        m_bridge.add("defer", "<on|off> -> hold others' moves while the local player is mid-drag (default on; off = 0.9.4 behaviour, tests)", [this](const Args& a) {
            if (a.size() != 1 || !m_session) return gcoop::json_error("usage: defer <on|off>");
            m_session->set_defer(a[0] == "on");
            return std::string("{\"ok\":true}");
        });

        m_bridge.add("simlocal", "<on|off> -> treat replayed input as local (tests capture)", [](const Args& a) {
            if (a.size() != 1) return gcoop::json_error("usage: simlocal <on|off>");
            game::g_simulate_local = a[0] == "on";
            return std::string("{\"ok\":true,\"simlocal\":") + (game::g_simulate_local ? "true" : "false") + "}";
        });

        m_bridge.add("funcptr", "<object> <Function> -> native function pointer (RVA) of a UFunction", [](const Args& a) {
            if (a.size() != 2) return gcoop::json_error("usage: funcptr <object> <Function>");
            auto* obj = resolve_object(a[0]);
            if (!obj) return gcoop::json_error("object not found");
            auto* fn = obj->GetFunctionByNameInChain(widen(a[1]).c_str());
            if (!fn) return gcoop::json_error("no such function");
            const auto p = reinterpret_cast<uintptr_t>(fn->GetFuncPtr());
            return "{\"ok\":true,\"rva\":" + gcoop::json_str(hex(p - game::g_base)) + "}";
        });

        m_bridge.add("hover", "<x> <y> -> run one input frame at a grid point; dump widget bytes 0x3E0..0x440", [](const Args& a) {
            if (a.size() != 2) return gcoop::json_error("usage: hover <x> <y>");
            auto* gw = current_grid_widget();
            if (!gw || !game::g_cursor_update_original) return gcoop::json_error("not in a puzzle or hook missing");
            game::g_override_widget = gw;
            game::g_override_x = std::stof(a[0]);
            game::g_override_y = std::stof(a[1]);
            game::input_frame(gw);
            game::g_override_widget = nullptr;
            auto snap = probe::take(reinterpret_cast<uintptr_t>(gw) + 0x3E0, 0x60);
            std::string hexs;
            for (size_t i = 0; i < snap.bytes.size(); ++i)
            {
                char buf[4];
                snprintf(buf, sizeof(buf), "%02x", snap.bytes[i]);
                hexs += buf;
                if (i % 8 == 7) hexs += ' ';
            }
            return "{\"ok\":true,\"bytes_3e0\":\"" + hexs + "\"}";
        });

        // A gesture in three steps, so a test can keep the button "held" while other moves arrive.
        // The cursor stays pinned to the given point between steps (as if the mouse were held still).
        m_bridge.add("hold", "<x> <y> [mode] [color] [button] | move <x> <y> | release -> a held gesture in steps (tests; use simlocal on to capture)",
                     [this](const Args& a) {
            auto* gw = current_grid_widget();
            if (!gw) return gcoop::json_error("not in a puzzle");
            if (!game::g_ok || !game::g_cursor_update_original) return gcoop::json_error("native functions disabled");
            if (!a.empty() && a[0] == "release")
            {
                game::g_override_widget = gw;
                game::input_frame(gw);
                game::pointer_release(gw, m_hold_left);
                game::g_override_widget = nullptr;
                return std::string("{\"ok\":true}");
            }
            if (!a.empty() && a[0] == "move")
            {
                if (a.size() < 3) return gcoop::json_error("usage: hold move <x> <y>");
                game::g_override_widget = gw;
                game::g_override_x = std::stof(a[1]);
                game::g_override_y = std::stof(a[2]);
                game::input_frame(gw);
                return std::string("{\"ok\":true}");
            }
            if (a.size() < 2) return gcoop::json_error("usage: hold <x> <y> [mode] [color] [button]");
            auto [color, mode] = ui_color_mode(a, 2);
            m_hold_left = a.size() > 4 ? static_cast<uint8_t>(to_int(a[4])) : 1;
            game::g_override_widget = gw;
            game::g_override_x = std::stof(a[0]);
            game::g_override_y = std::stof(a[1]);
            game::input_frame(gw);
            game::pointer_press(gw, color, mode, m_hold_left);
            return std::string("{\"ok\":true}");
        });

        m_bridge.add("drag", "<x1> <y1> <x2> <y2> [steps] [mode] [color] [button] -> replay press, move, release", [this](const Args& a) {
            if (a.size() < 4) return gcoop::json_error("usage: drag <x1> <y1> <x2> <y2> [steps] [mode] [color] [button]");
            auto* gw = current_grid_widget();
            if (!gw) return gcoop::json_error("not in a puzzle");
            const float x1 = std::stof(a[0]), y1 = std::stof(a[1]), x2 = std::stof(a[2]), y2 = std::stof(a[3]);
            const int steps = a.size() > 4 ? std::clamp(to_int(a[4]), 1, 200) : 8;
            auto [color, mode] = ui_color_mode(a, 5);
            std::vector<std::pair<float, float>> pts;
            for (int i = 0; i <= steps; ++i)
            {
                const float f = static_cast<float>(i) / steps;
                pts.emplace_back(x1 + (x2 - x1) * f, y1 + (y2 - y1) * f);
            }
            const uint8_t left = a.size() > 7 ? static_cast<uint8_t>(to_int(a[7]) != 0) : 1;
            if (!game::replay_gesture(gw, pts, color, mode, left)) return gcoop::json_error("replay unavailable (natives or hook missing)");
            return "{\"ok\":true,\"points\":" + std::to_string(pts.size()) + "}";
        });

        m_bridge.add("call",
                     "<object> <Function> [args...] -> call a UFunction; object = ClassName | /Path.Object | 0xaddr; "
                     "args: numbers, true/false, \"quoted strings\", object refs",
                     [](const Args& a) {
                         if (a.size() < 2) return gcoop::json_error("usage: call <object> <Function> [args...]");
                         auto* obj = resolve_object(a[0]);
                         if (!obj) return gcoop::json_error("object not found: " + a[0]);
                         auto* fn = obj->GetFunctionByNameInChain(widen(a[1]).c_str());
                         if (!fn) return gcoop::json_error("no function " + a[1] + " on " + object_name(obj));
                         return invoke(obj, fn, std::vector<std::string>(a.begin() + 2, a.end()));
                     });

        m_bridge.add("console", "\"<command>\" -> run an Unreal console command (e.g. shot, stat fps)", [](const Args& a) {
            if (a.empty()) return gcoop::json_error("usage: console <command...>");
            std::string cmd;
            for (size_t i = 0; i < a.size(); ++i) cmd += (i ? " " : "") + a[i];
            // APlayerController::ConsoleCommand isn't a UFunction in 4.27; use the Kismet library.
            auto* lib = resolve_object("/Script/Engine.Default__KismetSystemLibrary");
            auto* pc = UObjectGlobals::FindFirstOf(STR("PlayerController"));
            if (!lib || !pc) return gcoop::json_error("KismetSystemLibrary or PlayerController missing");
            auto* fn = lib->GetFunctionByNameInChain(STR("ExecuteConsoleCommand"));
            if (!fn) return gcoop::json_error("no ExecuteConsoleCommand");
            return invoke(lib, fn, {hex(reinterpret_cast<uintptr_t>(pc)), cmd, hex(reinterpret_cast<uintptr_t>(pc))});
        });

        m_bridge.add("areas", "-> every region's goals and puzzles (stem, difficulty, category, unlocked, needed, position, opened puzzles)", [this](const Args&) {
            std::vector<std::string> out;
            for (auto* c : all_instances_of(STR("/Script/Geri.PuzzleCounter")))
            {
                auto i32 = [](UObject* o, const CharType* n) { auto* p = o->GetValuePtrByPropertyNameInChain<int32_t>(n); return p ? *p : -1; };
                auto* cubes = find_prop(c, STR("prerequisites"));
                if (!cubes) continue;
                std::string l = narrow(c->GetName()) + "|" + std::to_string(i32(c, STR("minObjective"))) + "|" + std::to_string(i32(c, STR("silverObjective"))) + "|" + std::to_string(i32(c, STR("gildObjective")));
                for (auto* cube : game::read_tarray<UObject*>(c, static_cast<size_t>(cubes->GetOffset_ForInternal())))
                {
                    if (!cube) continue;
                    const int diff = cube_difficulty(cube);
                    auto* root = ptr_prop(cube, STR("RootComponent"));
                    auto* loc = find_prop(root, STR("RelativeLocation"));
                    const float* xyz = loc ? reinterpret_cast<float*>(reinterpret_cast<uint8_t*>(root) + loc->GetOffset_ForInternal()) : nullptr;
                    auto* cat = cube->GetValuePtrByPropertyNameInChain<uint8_t>(STR("UnlockCategory"));
                    l += "|" + puzzle_stem(puzzle_path(cube)) + "," + std::to_string(diff) + "," + std::to_string(cat ? *cat : -1) + "," + std::to_string(game::read<uint8_t>(reinterpret_cast<uintptr_t>(cube) + game::kCubeUnlocked)) + "," +
                         std::to_string(i32(cube, STR("numPrerequisitesRequired"))) + "," + (xyz ? std::to_string(int(xyz[0])) + "," + std::to_string(int(xyz[1])) + "," + std::to_string(int(xyz[2])) : std::string("0,0,0")) + ",";
                    if (auto* next = find_prop(cube, STR("puzzleUnlocks")))
                        for (auto* n : game::read_tarray<UObject*>(cube, static_cast<size_t>(next->GetOffset_ForInternal())))
                            if (n) l += puzzle_stem(puzzle_path(n)) + ";";
                }
                out.push_back(l);
            }
            return "{\"ok\":true,\"areas\":" + json_lines(out) + "}";
        });

        m_bridge.add("puzzles", "[filter] -> puzzle cubes on the map (path, address)", [](const Args& a) {
            auto cubes = all_instances_of(STR("/Script/Geri.PuzzleCube"));
            std::vector<std::string> lines;
            for (auto* c : cubes)
            {
                const std::string path = puzzle_path(c);
                if (!a.empty() && path.find(a[0]) == std::string::npos) continue;
                if (lines.size() < 60) lines.push_back(path + " @ " + hex(reinterpret_cast<uintptr_t>(c)));
            }
            return "{\"ok\":true,\"total\":" + std::to_string(cubes.size()) + ",\"puzzles\":" + json_lines(lines) + "}";
        });

        m_bridge.add("enter", "<puzzle path substring | 0xaddr> -> open a puzzle as if clicked on the map", [this](const Args& a) {
            if (a.size() != 1) return gcoop::json_error("usage: enter <puzzle path substring | 0xaddr>");
            UObject* cube = nullptr;
            if (a[0].rfind("0x", 0) == 0) cube = resolve_object(a[0]);
            else
            {
                for (auto* c : all_instances_of(STR("/Script/Geri.PuzzleCube")))
                {
                    if (puzzle_path(c).find(a[0]) != std::string::npos)
                    {
                        cube = c;
                        break;
                    }
                }
            }
            if (!cube) return gcoop::json_error("no puzzle matches " + a[0]);
            if (game::enter_cube(cube, false))
                return "{\"ok\":true,\"cube\":" + gcoop::json_str(object_name(cube)) + ",\"via\":\"direct\"}";
            if (!UObjectGlobals::FindFirstOf(STR("GeriMapCamera")) || !UObjectGlobals::FindFirstOf(STR("GeriPlayerController")))
                return gcoop::json_error("map camera or player controller missing");
            // The camera clicks whatever it has focused, but its per-frame hover trace replaces
            // FocusedObject. Hold the focus on the cube for ~1 s (re-applied every pump) and
            // press/release the mouse inside that window; see pump_enter().
            m_enter_cube = cube;
            m_enter_started = GetTickCount64();
            m_enter_phase = 0;
            return "{\"ok\":true,\"cube\":" + gcoop::json_str(object_name(cube)) + ",\"note\":\"clicking over the next second\"}";
        });

        m_bridge.add("props", "<object> [filter] -> list reflected properties and functions of an object's class", [](const Args& a) {
            if (a.empty()) return gcoop::json_error("usage: props <object> [filter]");
            auto* obj = resolve_object(a[0]);
            if (!obj) return gcoop::json_error("object not found: " + a[0]);
            const std::string filter = a.size() > 1 ? a[1] : "";
            std::vector<std::string> lines;
            for (FProperty* p : TFieldRange<FProperty>(obj->GetClassPrivate(), EFieldIterationFlags::IncludeSuper))
            {
                const std::string n = narrow(p->GetName());
                if (!filter.empty() && n.find(filter) == std::string::npos) continue;
                lines.push_back("prop " + n + " +" + hex(p->GetOffset_ForInternal()));
            }
            for (UFunction* f : TFieldRange<UFunction>(obj->GetClassPrivate(), EFieldIterationFlags::IncludeSuper))
            {
                const std::string n = narrow(f->GetName());
                if (!filter.empty() && n.find(filter) == std::string::npos) continue;
                lines.push_back("func " + n);
            }
            return "{\"ok\":true,\"object\":" + gcoop::json_str(object_name(obj)) + ",\"members\":" + json_lines(lines) + "}";
        });

        m_bridge.add("find", "<Class> -> instances of a class (first 30)", [](const Args& a) {
            if (a.size() != 1) return gcoop::json_error("usage: find <Class>");
            std::vector<UObject*> objs;
            UObjectGlobals::FindAllOf(widen(a[0]).c_str(), objs);
            std::vector<std::string> names;
            for (size_t i = 0; i < objs.size() && i < 30; ++i) names.push_back(narrow(objs[i]->GetFullName()) + " @ " + hex(reinterpret_cast<uintptr_t>(objs[i])));
            return "{\"ok\":true,\"count\":" + std::to_string(objs.size()) + ",\"objects\":" + json_lines(names) + "}";
        });

        m_bridge.add("events", "[since] -> recent puzzle events (BPI_*), numbered", [this](const Args& a) {
            const uint64_t since = a.empty() ? 0 : std::stoull(a[0]);
            std::vector<std::string> lines;
            {
                std::lock_guard lock(m_journal_mutex);
                for (const auto& e : m_journal)
                    if (std::stoull(e.substr(0, e.find(' '))) > since) lines.push_back(e);
            }
            return "{\"ok\":true,\"latest\":" + std::to_string(m_journal_seq) + ",\"events\":" + json_lines(lines) + "}";
        });

        m_bridge.add("peek", "<grid|widget|0xaddr> <offset> <count> -> raw bytes as hex", [](const Args& a) {
            if (a.size() != 3) return gcoop::json_error("usage: peek <grid|widget|0xaddr> <offset> <count>");
            uintptr_t base = 0;
            if (a[0] == "grid") base = reinterpret_cast<uintptr_t>(current_grid());
            else if (a[0] == "widget") base = reinterpret_cast<uintptr_t>(current_grid_widget());
            else base = static_cast<uintptr_t>(std::stoull(a[0], nullptr, 0));
            if (!base) return gcoop::json_error("no such object right now");
            const int count = std::clamp(to_int(a[2]), 1, 4096);
            auto snap = probe::take(base + to_int(a[1]), count);
            std::string hexs;
            for (uint8_t b : snap.bytes)
            {
                char buf[4];
                snprintf(buf, sizeof(buf), "%02x", b);
                hexs += buf;
            }
            return "{\"ok\":true,\"address\":" + gcoop::json_str(hex(base + to_int(a[1]))) + ",\"bytes\":\"" + hexs + "\"}";
        });

        m_bridge.add("snapshot", "[grid|widget] -> remember the object's memory for a later diff", [this](const Args& a) {
            const bool widget = !a.empty() && a[0] == "widget";
            auto* obj = widget ? current_grid_widget() : current_grid();
            if (!obj) return gcoop::json_error("not in a puzzle");
            m_snapshot = probe::take(reinterpret_cast<uintptr_t>(obj), widget ? kWidgetObjectSize : kGridObjectSize);
            m_have_snapshot = true;
            return "{\"ok\":true,\"fields\":" + json_lines(probe::describe(m_snapshot)) + "}";
        });

        m_bridge.add("diff", "-> byte changes since the last snapshot (then re-snapshots)", [this](const Args&) {
            if (!m_have_snapshot) return gcoop::json_error("take a snapshot first");
            auto now = probe::take(m_snapshot.object, m_snapshot.bytes.size());
            auto lines = probe::diff(m_snapshot, now);
            m_snapshot = std::move(now);
            return "{\"ok\":true,\"changes\":" + json_lines(lines) + "}";
        });

        m_bridge.add("watch", "<grid|widget|0xaddr> <offset> | off -> hardware write watch (4 bytes)", [this](const Args& a) {
            if (a.size() == 1 && a[0] == "off")
            {
                const bool ok = probe::disarm(m_game_thread);
                return std::string("{\"ok\":") + (ok ? "true" : "false") + "}";
            }
            if (a.size() != 2) return gcoop::json_error("usage: watch <grid|widget|0xaddr> <offset> | watch off");
            uintptr_t base = 0;
            if (a[0] == "grid") base = reinterpret_cast<uintptr_t>(current_grid());
            else if (a[0] == "widget") base = reinterpret_cast<uintptr_t>(current_grid_widget());
            else base = static_cast<uintptr_t>(std::stoull(a[0], nullptr, 0));
            if (!base) return gcoop::json_error("no such object right now");
            const uintptr_t addr = (base + to_int(a[1])) & ~uintptr_t{3};
            const bool ok = probe::arm(m_game_thread, addr);
            return std::string("{\"ok\":") + (ok ? "true" : "false") + ",\"address\":" + gcoop::json_str(hex(addr)) + "}";
        });

        m_bridge.add("hits", "-> call stacks recorded by the watch since last asked", [](const Args&) {
            return "{\"ok\":true,\"hits\":" + json_lines(probe::take_new_hits()) + "}";
        });
    }
};

#define GLIMMITH_COOP_API __declspec(dllexport)
extern "C"
{
    GLIMMITH_COOP_API CppUserModBase* start_mod()
    {
        return new GlimmithCoopNative();
    }

    GLIMMITH_COOP_API void uninstall_mod(CppUserModBase* mod)
    {
        delete mod;
    }
}
