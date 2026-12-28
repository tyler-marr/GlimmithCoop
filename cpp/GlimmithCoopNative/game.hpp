#pragma once
// Native game functions and memory layout of The Artisan of Glimmith
// (Steam build 27636403, 2026-12-24: the DLC / puzzle editor update). RVAs and offsets come from disassembly and
// memory probes; see NOTES.md. Every function is checked against its first bytes before
// use, so a game update disables native calls instead of crashing.

#define NOMINMAX
#include <Windows.h>

#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

#include "actions.hpp"

namespace game
{
    // ---- UPuzzleGrid field offsets ----
    namespace grid_off
    {
        constexpr size_t kEdgesH = 0x110;       // TArray<uint8 EEdgeState>, horizontal edges
        constexpr size_t kEdgesHStride = 0x124; // int32 row stride for horizontal edges
        constexpr size_t kEdgesV = 0x128;       // TArray<uint8 EEdgeState>, vertical edges
        constexpr size_t kEdgesVStride = 0x13C; // int32 row stride for vertical edges
        constexpr size_t kCellColors = 0xE0;    // TArray<int32>
        constexpr size_t kCellColorsStride = 0xF4;
        constexpr size_t kCellRegions = 0xF8;   // TArray<int32> region/component id per cell
        constexpr size_t kCellRegionsStride = 0x10C;
        constexpr size_t kCellMask = 0x70;      // TArray<uint8>? cells inside the puzzle shape
        // Part of the puzzle's definition, only changed in the puzzle editor, so not synced:
        // +0x88 shaded cells (TArray<bool>), +0xA0 cross connections (TArray<bool>, per vertex).
        constexpr size_t kUndoStack = 0x3F0;    // TArray of 0x28-byte entries (edge changes of the current move)
        constexpr size_t kActive = 0x3E0;       // uint8, 0 = grid inactive (natives bail)
        constexpr size_t kGridWidget = 0xBD0;   // UPuzzleGridWidget* showing this grid
    } // namespace grid_off

    // ---- UPuzzleGridWidget field offsets ----
    namespace widget_off
    {
        constexpr size_t kGrid = 0x318;         // UPuzzleGrid*
        constexpr size_t kCursorX = 0x38C;      // float, cursor position in grid space
        constexpr size_t kCursorY = 0x390;      // float
        constexpr size_t kMouseState = 0x3CC;   // uint8 EMouseState
        constexpr size_t kEditMode = 0x430;     // bool, true in the puzzle editor
    } // namespace widget_off

    struct FEdgeCoordinate
    {
        const void* vtbl;  // slot 4 = IsInBounds(grid+0x38)
        int32_t X;
        int32_t Y;
        uint8_t Type;      // 0 horizontal, 1 vertical, 0xFF none
        uint8_t pad[7];
    };
    static_assert(sizeof(FEdgeCoordinate) == 0x18);

    // ---- UPuzzleUIWidget field offsets ----
    namespace ui_off
    {
        constexpr size_t kGridWidget = 0x2B8;       // UPuzzleGridWidget*
        constexpr size_t kSelectedColor = 0x2D0;    // int32
        constexpr size_t kSelectedInputMode = 0x328; // uint8 EInputMode
    } // namespace ui_off

    // ---- RVAs ----
    constexpr uintptr_t kRvaPlaceBorder = 0xE04A10;
    constexpr uintptr_t kRvaGetEdgeState = 0xDC9A30;
    constexpr uintptr_t kRvaEdgeVtbl = 0x37FB630;
    constexpr uintptr_t kRvaEdgeInBounds = 0xDD6A30;
    // Setters behind every board change: write one value and queue it for redrawing.
    constexpr uintptr_t kRvaSetEdge = 0xE05320;       // (grid, edge, uint8 state, int32 draw order)
    constexpr uintptr_t kRvaSetCellColor = 0xE04AA0;  // (grid, cell, int32)
    constexpr uintptr_t kRvaSetCellRegion = 0xE04BD0; // (grid, cell, int32)
    constexpr uintptr_t kRvaCellVtbl = 0x37FB5E0;
    // Grid widget pointer press/release, as called by the UI's left-mouse handlers
    // (0xDDFFD0 / 0xDE00F0): Press(gridWidget, bool pressed, int32 color, uint8 inputMode),
    // Release(gridWidget, bool pressed). Both first refresh the cursor from the real mouse
    // (0xDE4C50), which only recomputes the grid-space cursor if the mouse moved.
    constexpr uintptr_t kRvaPointerPress = 0xDDF2E0;
    constexpr uintptr_t kRvaPointerRelease = 0xDDF870;
    // One input "frame" for the grid widget: refresh cursor (0xE2A7E0), pick hovered element,
    // run the mouse state machine (0xDCEE00).
    constexpr uintptr_t kRvaInputFrame = 0xDE4C50;
    // Mouse -> grid-space cursor. Shifts history (+0x37C..+0x38B -> +0x374) and writes the
    // cursor to +0x384/+0x388 and +0x38C/+0x390. Hooked so replay can supply the position.
    constexpr uintptr_t kRvaCursorUpdate = 0xE2A7E0;
    constexpr size_t kCursorUpdateStolen = 15; // push rbx; sub rsp,0C0h; mov rax,[rcx]; mov rbx,rcx
    constexpr size_t kPressStolen = 17;        // mov [rsp+18h],rbx; push rbp,rsi,rdi,r14,r15; lea rbp,[rsp-37h]
    constexpr size_t kReleaseStolen = 19;      // push rbp,rbx,rsi,rdi,r15; lea rbp,[rsp-50h]; sub rsp,150h
    // UPuzzleGrid::Undo / Redo (UPuzzleUIWidget::BP_Undo/BP_Redo at 0xD98720/0xD97EF0 just
    // forward PuzzleGrid at +0x370 here). One time-ordered history across board moves and
    // drawing strokes. Both start: mov rax,rsp; push rdi; sub rsp,0A0h; mov [rax-10h],rbx.
    constexpr uintptr_t kRvaGridUndo = 0xE22DB0;
    constexpr uintptr_t kRvaGridRedo = 0xDF0870;
    constexpr size_t kUndoRedoStolen = 15;
    // UPuzzleGrid refresh: rebuilds derived region data and visuals from the board arrays. Called
    // at the end of every move and of undo. Writing the four board arrays (edges H, edges V, cell
    // colours, region ids) and calling this reproduces a board exactly (verified 2026-11-29).
    constexpr uintptr_t kRvaGridRefresh = 0xDBF3F0;
    // APuzzleCube "enter": opens the puzzle (sets GeriMapCamera.PuzzleActor, shows the UI). Takes
    // only the cube. Returns without doing anything if the cube's unlocked byte (+0x588) is 0.
    // Found 2026-11-29 from writes to GeriMapCamera+0x4C0.
    constexpr uintptr_t kRvaCubeEnter = 0xDCE510;
    constexpr size_t kCubeUnlocked = 0x588;
    constexpr size_t kCubeDisplay = 0x5A8;  // set while the map loads; see cube_ready
    // Found from the UI's input bindings (0xDB6BB0): TertiaryClick (middle mouse, 0xDE67B0)
    // runs an input frame and, when the mouse is idle and not in the puzzle editor, calls
    // OutlineRegion(grid, cell under cursor = widget+0x408) = border around that shape.
    // FloodPaint (0xDC01A0) calls FloodPaint(gridWidget, selected colour), which runs its own
    // input frame and fills at the cursor.
    constexpr uintptr_t kRvaOutlineRegion = 0xDE6490;
    constexpr size_t kOutlineStolen = 19; // push rbp,rbx,rdi; lea rbp,[rsp-1F0h]; sub rsp,2F0h
    constexpr uintptr_t kRvaFloodPaint = 0xDBFF80;
    constexpr size_t kFloodStolen = 16;   // push rbp,rbx,rsi; lea rbp,[rsp-47h]; sub rsp,0A0h
    constexpr size_t kHoverCell = 0x408;  // in the grid widget: cell coord {vtbl, X, Y}
    // UI input handlers (take the UPuzzleUIWidget), called by the bridge's inputaction.
    constexpr uintptr_t kRvaUiTertiaryClick = 0xDE67B0;
    constexpr uintptr_t kRvaUiFloodPaint = 0xDC01A0;
    // UPuzzleGrid +0x28: float state of the auto-colour picker (0xDE7430 adds a constant and uses
    // the fraction; called by press, release and FloodPaint for colour 0 / -1). Found 2026-11-30.
    constexpr size_t kGridColorSeed = 0x28;

    inline void* grid_of(void* grid_widget)
    {
        void* grid = nullptr;
        if (grid_widget) std::memcpy(&grid, reinterpret_cast<const uint8_t*>(grid_widget) + widget_off::kGrid, 8);
        return grid;
    }
    inline uint32_t color_seed(void* grid)
    {
        uint32_t s = 0;
        if (grid) std::memcpy(&s, reinterpret_cast<const uint8_t*>(grid) + kGridColorSeed, 4);
        return s;
    }
    inline void set_color_seed(void* grid, uint32_t s)
    {
        if (grid) std::memcpy(reinterpret_cast<uint8_t*>(grid) + kGridColorSeed, &s, 4);
    }

    struct Sig
    {
        uintptr_t rva;
        uint8_t bytes[16];
    };
    inline constexpr Sig kSigs[] = {
        {kRvaPlaceBorder, {0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8B, 0xFA, 0x45, 0x33, 0xC0}},
        {kRvaSetEdge, {0x40, 0x53, 0x55, 0x56, 0x57, 0x48, 0x83, 0xEC, 0x38, 0x80, 0xB9, 0xE0, 0x03, 0x00, 0x00, 0x00}},
        {kRvaSetCellColor, {0x40, 0x53, 0x57, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x30, 0x80, 0xB9, 0xE0, 0x03, 0x00, 0x00, 0x00}},
        {kRvaSetCellRegion, {0x40, 0x53, 0x57, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x30, 0x80, 0xB9, 0xE0, 0x03, 0x00, 0x00, 0x00}},
        {kRvaGetEdgeState, {0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x80, 0x7A, 0x10, 0xFF, 0x48, 0x8B}},
        {kRvaEdgeInBounds, {0x44, 0x8B, 0x42, 0x0C, 0x48, 0x8B, 0x01, 0x8B, 0x52, 0x08, 0x48, 0xFF, 0x60, 0x18, 0xCC, 0xCC}},
        {kRvaPointerPress, {0x48, 0x89, 0x5C, 0x24, 0x18, 0x55, 0x56, 0x57, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0x6C, 0x24}},
        {kRvaPointerRelease, {0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x57, 0x48, 0x8D, 0x6C, 0x24, 0xB0, 0x48, 0x81, 0xEC, 0x50}},
        {kRvaInputFrame, {0x40, 0x55, 0x53, 0x48, 0x8B, 0xEC, 0x48, 0x83, 0xEC, 0x78, 0x48, 0x8B, 0x05, 0x9F, 0xA2, 0xA0}},
        {kRvaCursorUpdate, {0x40, 0x53, 0x48, 0x81, 0xEC, 0xC0, 0x00, 0x00, 0x00, 0x48, 0x8B, 0x01, 0x48, 0x8B, 0xD9, 0xFF}},
        {kRvaGridUndo, {0x48, 0x8B, 0xC4, 0x57, 0x48, 0x81, 0xEC, 0xA0, 0x00, 0x00, 0x00, 0x48, 0x89, 0x58, 0xF0, 0x45}},
        {kRvaGridRedo, {0x48, 0x8B, 0xC4, 0x57, 0x48, 0x81, 0xEC, 0xA0, 0x00, 0x00, 0x00, 0x48, 0x89, 0x58, 0xF0, 0x45}},
        {kRvaGridRefresh, {0x4C, 0x8B, 0xDC, 0x53, 0x56, 0x48, 0x81, 0xEC, 0x58, 0x02, 0x00, 0x00, 0x48, 0x8B, 0x05, 0xFD}},
        {kRvaCubeEnter, {0x4C, 0x8B, 0xDC, 0x55, 0x53, 0x49, 0x8D, 0x6B, 0xA1, 0x48, 0x81, 0xEC, 0xC8, 0x00, 0x00, 0x00}},
        {kRvaOutlineRegion, {0x40, 0x55, 0x53, 0x57, 0x48, 0x8D, 0xAC, 0x24, 0x10, 0xFE, 0xFF, 0xFF, 0x48, 0x81, 0xEC, 0xF0}},
        {kRvaFloodPaint, {0x40, 0x55, 0x53, 0x56, 0x48, 0x8D, 0x6C, 0x24, 0xB9, 0x48, 0x81, 0xEC, 0xA0, 0x00, 0x00, 0x00}},
    };

    inline uintptr_t g_base = 0;
    inline bool g_ok = false;
    inline uintptr_t g_bad_rva = 0;

    // Returns true if every signature matches this game build.
    inline bool init()
    {
        g_base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        for (const auto& s : kSigs)
        {
            if (std::memcmp(reinterpret_cast<const void*>(g_base + s.rva), s.bytes, sizeof(s.bytes)) != 0)
            {
                g_bad_rva = s.rva;
                return g_ok = false;
            }
        }
        const auto* vtbl = reinterpret_cast<const uintptr_t*>(g_base + kRvaEdgeVtbl);
        if (vtbl[4] != g_base + kRvaEdgeInBounds)
        {
            g_bad_rva = kRvaEdgeVtbl;
            return g_ok = false;
        }
        return g_ok = true;
    }

    inline FEdgeCoordinate edge(int32_t x, int32_t y, uint8_t type)
    {
        FEdgeCoordinate e{};
        e.vtbl = reinterpret_cast<const void*>(g_base + kRvaEdgeVtbl);
        e.X = x;
        e.Y = y;
        e.Type = type;
        return e;
    }

    // 0..4 = EEdgeState, 0x65 = out of bounds, 0x66 = invalid type.
    inline uint8_t get_edge_state(void* grid, int32_t x, int32_t y, uint8_t type)
    {
        using Fn = uint8_t(__fastcall*)(void*, const FEdgeCoordinate*);
        auto e = edge(x, y, type);
        return reinterpret_cast<Fn>(g_base + kRvaGetEdgeState)(grid, &e);
    }

    // The game's own "place border" (what a click on an edge does): undo group, state 2,
    // region update, refresh. No-op if the edge is already a border or given.
    inline void place_border(void* grid, int32_t x, int32_t y, uint8_t type)
    {
        using Fn = void(__fastcall*)(void*, FEdgeCoordinate*);
        auto e = edge(x, y, type);
        reinterpret_cast<Fn>(g_base + kRvaPlaceBorder)(grid, &e);
    }

    // Calls go through the (possibly hooked) function entry, so detours see replays too.
    inline void pointer_press(void* grid_widget, int32_t color, uint8_t input_mode, uint8_t left)
    {
        using Fn = void(__fastcall*)(void*, uint8_t, int32_t, uint8_t);
        reinterpret_cast<Fn>(g_base + kRvaPointerPress)(grid_widget, left, color, input_mode);
    }

    inline void pointer_release(void* grid_widget, uint8_t left)
    {
        using Fn = void(__fastcall*)(void*, uint8_t);
        reinterpret_cast<Fn>(g_base + kRvaPointerRelease)(grid_widget, left);
    }

    inline void set_cursor(void* grid_widget, float x, float y)
    {
        const auto w = reinterpret_cast<uintptr_t>(grid_widget);
        std::memcpy(reinterpret_cast<void*>(w + widget_off::kCursorX), &x, 4);
        std::memcpy(reinterpret_cast<void*>(w + widget_off::kCursorY), &y, 4);
    }

    // CubeEnter follows cube+0x5A8 -> +0x208 without checking it. The game fills it in while the map
    // loads, so opening a puzzle before then crashes the game (seen live 2026-12-24).
    inline bool cube_ready(void* cube)
    {
        const auto ptr_at = [](uintptr_t a) { return *reinterpret_cast<const uintptr_t*>(a); };
        const auto display = ptr_at(reinterpret_cast<uintptr_t>(cube) + kCubeDisplay);
        const auto inner = display ? ptr_at(display + 0x208) : 0;
        return inner && ptr_at(inner + 0x250) && ptr_at(inner + 0x248);
    }

    // Opens a puzzle directly. force_unlock sets the cube's unlocked byte first (for a guest who
    // hasn't unlocked the host's puzzle yet). Returns false if natives are unavailable.
    // *forced is set when the byte was changed (the mod locks it again on exit unless solved).
    inline bool enter_cube(void* cube, bool force_unlock, bool* forced = nullptr)
    {
        if (!g_ok || !cube || !cube_ready(cube)) return false;
        auto* unlocked = reinterpret_cast<uint8_t*>(reinterpret_cast<uintptr_t>(cube) + kCubeUnlocked);
        if (*unlocked == 0)
        {
            if (!force_unlock) return false;
            *unlocked = 1;
            if (forced) *forced = true;
        }
        reinterpret_cast<void(__fastcall*)(void*)>(g_base + kRvaCubeEnter)(cube);
        return true;
    }

    inline void input_frame(void* grid_widget)
    {
        using Fn = void(__fastcall*)(void*);
        reinterpret_cast<Fn>(g_base + kRvaInputFrame)(grid_widget);
    }

    // ---- hooks (game thread only) ----
    // Cursor override: while set for a widget, the hooked cursor update writes this grid
    // position instead of reading the real mouse. Used to replay remote input synchronously.
    inline void* g_override_widget = nullptr;
    inline float g_override_x = 0, g_override_y = 0;
    // Trampolines to the original functions (null until hooked).
    inline void* g_cursor_update_original = nullptr;
    inline void* g_press_original = nullptr;
    inline void* g_release_original = nullptr;
    inline void* g_undo_original = nullptr;
    inline void* g_redo_original = nullptr;
    inline void* g_outline_original = nullptr;
    inline void* g_flood_original = nullptr;
    // Local action capture. Replays (override set) are not recorded unless g_simulate_local
    // is on (test tooling: treat replayed input as if the local player did it).
    inline actions::Recorder* g_recorder = nullptr;
    inline bool g_simulate_local = false;
    // Set while applying a remote non-gesture action (undo, restart...) so it isn't recorded.
    inline bool g_applying_remote = false;

    // Undo floor: on the synced grid, undo never goes below the depth at which the co-op board
    // was synced (so nobody undoes into their own private history). Same floor on every machine
    // relative to the shared history, so a blocked undo is blocked everywhere.
    inline void* g_undo_floor_grid = nullptr;
    inline int32_t g_undo_floor_depth = 0;
    // On a client: the local player's undo and redo are only sent; they happen when the host's
    // order comes back. What "the latest move" is, is the host's to say, and its history can go
    // further back than ours (after a late join or a fresh copy of its board).
    inline bool g_undo_via_host = false;

    // The puzzle editor's changes (cells, clues, connections) aren't co-op moves.
    inline bool editing(const void* grid_widget)
    {
        return grid_widget && reinterpret_cast<const uint8_t*>(grid_widget)[widget_off::kEditMode] != 0;
    }
    inline bool editing_grid(const void* grid)
    {
        void* w = nullptr;
        if (grid) std::memcpy(&w, reinterpret_cast<const uint8_t*>(grid) + grid_off::kGridWidget, 8);
        return editing(w);
    }

    inline bool capturing_local()
    {
        return g_recorder && !g_applying_remote && (g_override_widget == nullptr || g_simulate_local);
    }

    inline bool undo_is_hosts(const void* grid)
    {
        return g_undo_via_host && grid && grid == g_undo_floor_grid && capturing_local() && !editing_grid(grid);
    }

    // Length of the grid's shared undo history (board moves and drawing strokes).
    constexpr size_t kGridHistoryDepth = 0x3C8;

    inline int32_t history_depth(void* grid)
    {
        if (!grid) return -1;
        int32_t d;
        std::memcpy(&d, reinterpret_cast<const void*>(reinterpret_cast<uintptr_t>(grid) + kGridHistoryDepth), 4);
        return d;
    }

    inline int32_t history_depth_of_widget(void* widget)
    {
        void* grid;
        std::memcpy(&grid, reinterpret_cast<const void*>(reinterpret_cast<uintptr_t>(widget) + widget_off::kGrid), 8);
        return history_depth(grid);
    }

    inline std::pair<float, float> cursor_of(void* widget)
    {
        const auto w = reinterpret_cast<uintptr_t>(widget);
        float x, y;
        std::memcpy(&x, reinterpret_cast<const void*>(w + widget_off::kCursorX), 4);
        std::memcpy(&y, reinterpret_cast<const void*>(w + widget_off::kCursorY), 4);
        return {x, y};
    }

    inline void __fastcall cursor_update_detour(void* widget)
    {
        if (widget && widget == g_override_widget)
        {
            // Two coordinate systems: +0x374..+0x388 is a 3-entry history of the cursor in widget
            // pixels (the drawing brush reads it), +0x38C/+0x390 is the cursor in grid units.
            // pixel = offset (+0x368/+0x36C) + grid * scale (+0x370), as set by the resize handler.
            const auto w = reinterpret_cast<uintptr_t>(widget);
            float ox, oy, scale;
            std::memcpy(&ox, reinterpret_cast<const void*>(w + 0x368), 4);
            std::memcpy(&oy, reinterpret_cast<const void*>(w + 0x36C), 4);
            std::memcpy(&scale, reinterpret_cast<const void*>(w + 0x370), 4);
            const float px = ox + g_override_x * scale;
            const float py = oy + g_override_y * scale;
            std::memmove(reinterpret_cast<void*>(w + 0x374), reinterpret_cast<void*>(w + 0x37C), 16);
            std::memcpy(reinterpret_cast<void*>(w + 0x384), &px, 4);
            std::memcpy(reinterpret_cast<void*>(w + 0x388), &py, 4);
            std::memcpy(reinterpret_cast<void*>(w + widget_off::kCursorX), &g_override_x, 4);
            std::memcpy(reinterpret_cast<void*>(w + widget_off::kCursorY), &g_override_y, 4);
        }
        else
        {
            reinterpret_cast<void(__fastcall*)(void*)>(g_cursor_update_original)(widget);
        }
        if (capturing_local() && !editing(widget) && g_recorder->active())
        {
            auto [x, y] = cursor_of(widget);
            g_recorder->add_point(widget, x, y);
        }
    }

    // `left` is 1 for the left button, 0 for the right (e.g. right-drag in Drawing mode erases).
    inline void __fastcall press_detour(void* widget, uint8_t left, int32_t color, uint8_t mode)
    {
        const uint32_t seed_before = color_seed(grid_of(widget)); // the press may pick a colour
        reinterpret_cast<void(__fastcall*)(void*, uint8_t, int32_t, uint8_t)>(g_press_original)(widget, left, color, mode);
        if (capturing_local() && !editing(widget))
        {
            auto [x, y] = cursor_of(widget);
            g_recorder->begin_gesture(widget, mode, color, left, x, y, seed_before);
        }
    }

    inline void __fastcall undo_detour(void* grid)
    {
        if (!undo_is_hosts(grid))
        {
            if (grid && grid == g_undo_floor_grid && history_depth(grid) <= g_undo_floor_depth) return; // at the floor
            reinterpret_cast<void(__fastcall*)(void*)>(g_undo_original)(grid);
        }
        if (capturing_local() && !editing_grid(grid))
        {
            actions::Action a;
            a.kind = actions::Action::Kind::Undo;
            a.depth_after = history_depth(grid);
            g_recorder->push(std::move(a));
        }
    }

    inline void __fastcall redo_detour(void* grid)
    {
        if (!undo_is_hosts(grid)) reinterpret_cast<void(__fastcall*)(void*)>(g_redo_original)(grid);
        if (capturing_local() && !editing_grid(grid))
        {
            actions::Action a;
            a.kind = actions::Action::Kind::Redo;
            a.depth_after = history_depth(grid);
            g_recorder->push(std::move(a));
        }
    }

    inline void __fastcall release_detour(void* widget, uint8_t left)
    {
        reinterpret_cast<void(__fastcall*)(void*, uint8_t)>(g_release_original)(widget, left);
        if (capturing_local())
        {
            auto [x, y] = cursor_of(widget);
            g_recorder->end_gesture(widget, x, y, history_depth_of_widget(widget));
        }
    }

    struct FCellCoordinate
    {
        const void* vtbl;
        int32_t X;
        int32_t Y;
    };
    static_assert(sizeof(FCellCoordinate) == 0x10);

    inline void __fastcall outline_detour(void* grid, FCellCoordinate* cell)
    {
        const uint32_t seed_before = color_seed(grid);
        const int32_t cx = cell ? cell->X : 0, cy = cell ? cell->Y : 0;
        reinterpret_cast<void(__fastcall*)(void*, FCellCoordinate*)>(g_outline_original)(grid, cell);
        // Not while a gesture is being recorded: then it is part of that gesture.
        if (cell && capturing_local() && !editing_grid(grid) && !g_recorder->active())
        {
            actions::Action a;
            a.kind = actions::Action::Kind::Outline;
            a.cell_x = cx;
            a.cell_y = cy;
            a.has_seed = true;
            a.seed = seed_before;
            a.depth_after = history_depth(grid);
            g_recorder->push(std::move(a));
        }
    }

    inline void __fastcall flood_detour(void* widget, int32_t color)
    {
        const uint32_t seed_before = color_seed(grid_of(widget));
        reinterpret_cast<void(__fastcall*)(void*, int32_t)>(g_flood_original)(widget, color);
        if (capturing_local() && !editing(widget) && !g_recorder->active())
        {
            actions::Action a;
            a.kind = actions::Action::Kind::Fill;
            a.color = color;
            a.has_seed = true;
            a.seed = seed_before;
            a.points.push_back(cursor_of(widget));
            a.depth_after = history_depth_of_widget(widget);
            g_recorder->push(std::move(a));
        }
    }

    // Replays put the remote player's position into the widget's cursor fields. Put the local
    // player's back afterwards, or their cursor (and a drag in progress) jumps to where the
    // other player drew until they move the mouse.
    struct CursorSave
    {
        static constexpr size_t kFrom = 0x374, kTo = 0x394; // pixel history + grid cursor
        uint8_t bytes[kTo - kFrom];
        void* widget;
        explicit CursorSave(void* w) : widget(w) { std::memcpy(bytes, reinterpret_cast<const uint8_t*>(w) + kFrom, sizeof(bytes)); }
        ~CursorSave() { std::memcpy(reinterpret_cast<uint8_t*>(widget) + kFrom, bytes, sizeof(bytes)); }
    };

    // Applies a remote OUTLINE on the grid shown by grid_widget.
    inline bool replay_outline(void* grid_widget, int32_t x, int32_t y)
    {
        if (!g_ok || !grid_widget) return false;
        void* grid;
        std::memcpy(&grid, reinterpret_cast<const uint8_t*>(grid_widget) + widget_off::kGrid, 8);
        if (!grid) return false;
        FCellCoordinate cell{};
        std::memcpy(&cell.vtbl, reinterpret_cast<const uint8_t*>(grid_widget) + kHoverCell, 8); // same coordinate type
        cell.X = x;
        cell.Y = y;
        g_applying_remote = true;
        reinterpret_cast<void(__fastcall*)(void*, FCellCoordinate*)>(g_base + kRvaOutlineRegion)(grid, &cell);
        g_applying_remote = false;
        return true;
    }

    // Applies a remote FILL: flood paint with `color` at grid point (x, y).
    inline bool replay_fill(void* grid_widget, int32_t color, float x, float y)
    {
        if (!g_ok || !g_cursor_update_original || !grid_widget) return false;
        CursorSave keep(grid_widget);
        g_override_widget = grid_widget;
        g_override_x = x;
        g_override_y = y;
        reinterpret_cast<void(__fastcall*)(void*, int32_t)>(g_base + kRvaFloodPaint)(grid_widget, color);
        g_override_widget = nullptr;
        return true;
    }

    // Replays one pointer gesture in grid space within the current game-thread step:
    // press at points[0], one input frame per point, release at the last point.
    // Returns false if natives are unavailable.
    inline bool replay_gesture(void* grid_widget, const std::vector<std::pair<float, float>>& points, int32_t color, uint8_t mode,
                               uint8_t left = 1)
    {
        if (!g_ok || !g_cursor_update_original || points.empty()) return false;
        CursorSave keep(grid_widget);
        g_override_widget = grid_widget;
        g_override_x = points.front().first;
        g_override_y = points.front().second;
        input_frame(grid_widget);
        pointer_press(grid_widget, color, mode, left);
        for (const auto& [x, y] : points)
        {
            g_override_x = x;
            g_override_y = y;
            input_frame(grid_widget);
        }
        pointer_release(grid_widget, left);
        g_override_widget = nullptr;
        return true;
    }

    // ---- raw reads ----
    template<typename T>
    T read(uintptr_t addr)
    {
        T v;
        std::memcpy(&v, reinterpret_cast<const void*>(addr), sizeof(T));
        return v;
    }

    // ---- Save data: ULocalSaveData.PuzzleData (TMap<FString, FPuzzleSaveData>) ----
    // UPuzzleManager +0xE8 = ULocalSaveData* ActiveSaveData; its PuzzleData TMap is at +0x28.
    // TMap layout (UE 4.27): TSparseArray { TArray Data @0, TBitArray AllocationFlags @0x10
    // (inline uint32[4] @0x10, SecondaryData* @0x20, NumBits @0x28, MaxBits @0x2C), FirstFree
    // @0x30, NumFree @0x34 }, then the hash. Element = TSetElement<TPair<FString, FPuzzleSaveData>>
    // = key FString (0x10) + value (0x48) + HashNextId + HashIndex = 0x60 bytes.
    // FPuzzleSaveData: PuzzleID FString @0, PuzzleVersion @0x10, HasBeenSolved @0x14,
    // HasBeenOpened @0x15, CellColors TArray<int32> @0x18, StableComponentIDs TArray<int32> @0x28,
    // EdgeStates TArray<uint8> @0x38.
    namespace save_off
    {
        constexpr size_t kActiveSaveData = 0xE8;   // in UPuzzleManager
        constexpr size_t kPuzzleData = 0x28;       // in ULocalSaveData
        constexpr size_t kElementSize = 0x60;
        constexpr size_t kValue = 0x10;            // FPuzzleSaveData inside the element
        constexpr size_t kSolved = 0x14;
        constexpr size_t kOpened = 0x15;
        constexpr size_t kCellColors = 0x18;
        constexpr size_t kComponentIds = 0x28;
        constexpr size_t kEdgeStates = 0x38;
    } // namespace save_off

    // Calls fn(key, value_ptr) for every allocated entry of a TMap<FString, V> with 0x60-byte
    // elements; stops early if fn returns true.
    template<typename Fn>
    void for_each_save_entry(const void* map, Fn fn)
    {
        const auto m = reinterpret_cast<uintptr_t>(map);
        const auto data = read<uintptr_t>(m + 0x00);
        const auto num = read<int32_t>(m + 0x08);
        const auto secondary = read<uintptr_t>(m + 0x20);
        const auto num_bits = read<int32_t>(m + 0x28);
        if (!data || num <= 0 || num > 100000) return;
        const uintptr_t bits = secondary ? secondary : m + 0x10;
        for (int32_t i = 0; i < num && i < num_bits; ++i)
        {
            const uint32_t word = read<uint32_t>(bits + (i / 32) * 4);
            if (!((word >> (i % 32)) & 1)) continue;
            const uintptr_t elem = data + static_cast<uintptr_t>(i) * save_off::kElementSize;
            if (fn(elem, elem + save_off::kValue)) return;
        }
    }

    // ---- Board snapshots: edges H | edges V | cell colours (int32) | region ids (int32) ----
    // Binary layout: 4 x int32 counts, then the four arrays' raw bytes.
    inline std::vector<uint8_t> board_snapshot(const void* grid)
    {
        const size_t offs[] = {grid_off::kEdgesH, grid_off::kEdgesV, grid_off::kCellColors, grid_off::kCellRegions};
        const size_t elem[] = {1, 1, 4, 4};
        std::vector<uint8_t> out(16);
        const auto g = reinterpret_cast<uintptr_t>(grid);
        for (int i = 0; i < 4; ++i)
        {
            const auto data = read<uintptr_t>(g + offs[i]);
            const auto num = read<int32_t>(g + offs[i] + 8);
            std::memcpy(out.data() + i * 4, &num, 4);
            if (data && num > 0)
            {
                const size_t n = static_cast<size_t>(num) * elem[i];
                const size_t at = out.size();
                out.resize(at + n);
                std::memcpy(out.data() + at, reinterpret_cast<const void*>(data), n);
            }
        }
        return out;
    }

    // The refresh only redraws what is queued in the grid's change lists (+0x3E8..+0x448), so
    // arrays written directly leave the old picture on screen. Whole boards are therefore loaded
    // through the game's own setters, which write the array and queue the change. (The byte at
    // +0x450 used to force a full rebuild; since the 2026-12-24 game update it does the opposite
    // and the queued changes are not drawn.)
    inline void refresh(void* grid)
    {
        reinterpret_cast<void(__fastcall*)(void*)>(g_base + kRvaGridRefresh)(grid);
    }

    // The four board arrays, in the order used by snapshots.
    inline constexpr size_t kBoardOffs[4] = {grid_off::kEdgesH, grid_off::kEdgesV, grid_off::kCellColors, grid_off::kCellRegions};
    inline constexpr size_t kBoardElem[4] = {1, 1, 4, 4};
    inline constexpr size_t kBoardStride[4] = {grid_off::kEdgesHStride, grid_off::kEdgesVStride, grid_off::kCellColorsStride, grid_off::kCellRegionsStride};

    // Makes the live board equal to `src` (four arrays with the grid's own sizes) and queues every
    // difference for redrawing. Does not refresh.
    inline void set_board(void* grid, const uint8_t* const src[4])
    {
        const auto g = reinterpret_cast<uintptr_t>(grid);
        // The setters do nothing on an inactive grid.
        auto* active = reinterpret_cast<uint8_t*>(g + grid_off::kActive);
        const uint8_t was_active = *active;
        *active = 1;
        for (int i = 0; i < 4; ++i)
        {
            const auto data = read<uintptr_t>(g + kBoardOffs[i]);
            const auto num = read<int32_t>(g + kBoardOffs[i] + 8);
            const auto stride = read<int32_t>(g + kBoardStride[i]);
            if (!data || num <= 0) continue;
            for (int32_t k = 0; stride > 0 && k < num; ++k)
            {
                const void* now = reinterpret_cast<const void*>(data + k * kBoardElem[i]);
                const uint8_t* want = src[i] + k * kBoardElem[i];
                if (std::memcmp(now, want, kBoardElem[i]) == 0) continue;
                if (i < 2)
                {
                    auto e = edge(k % stride, k / stride, static_cast<uint8_t>(i));
                    // last argument: draw order, -1 = next
                    reinterpret_cast<void(__fastcall*)(void*, FEdgeCoordinate*, uint8_t, int32_t)>(g_base + kRvaSetEdge)(grid, &e, *want, -1);
                }
                else
                {
                    FCellCoordinate c{};
                    c.vtbl = reinterpret_cast<const void*>(g_base + kRvaCellVtbl);
                    c.X = k % stride;
                    c.Y = k / stride;
                    int32_t v;
                    std::memcpy(&v, want, 4);
                    reinterpret_cast<void(__fastcall*)(void*, FCellCoordinate*, int32_t)>(
                        g_base + (i == 2 ? kRvaSetCellColor : kRvaSetCellRegion))(grid, &c, v);
                }
            }
            // The setters skip cells outside the shape; keep the arrays exactly equal anyway.
            std::memcpy(reinterpret_cast<void*>(data), src[i], static_cast<size_t>(num) * kBoardElem[i]);
        }
        *active = was_active;
    }

    // Writes a snapshot into the live grid and redraws it. Fails (false) if sizes differ.
    inline bool load_board_snapshot(void* grid, const std::vector<uint8_t>& snap)
    {
        if (!g_ok || !grid || snap.size() < 16) return false;
        const auto g = reinterpret_cast<uintptr_t>(grid);
        const uint8_t* src[4];
        size_t at = 16;
        for (int i = 0; i < 4; ++i)
        {
            int32_t want;
            std::memcpy(&want, snap.data() + i * 4, 4);
            const auto num = read<int32_t>(g + kBoardOffs[i] + 8);
            const size_t n = static_cast<size_t>(want) * kBoardElem[i];
            if (want != num || at + n > snap.size()) return false;
            src[i] = snap.data() + at;
            at += n;
        }
        set_board(grid, src);
        refresh(grid);
        return true;
    }

    // Copies a TArray<T> located at obj+offset.
    template<typename T>
    std::vector<T> read_tarray(const void* obj, size_t offset)
    {
        const auto base = reinterpret_cast<uintptr_t>(obj) + offset;
        const auto data = read<uintptr_t>(base);
        const auto num = read<int32_t>(base + 8);
        std::vector<T> out;
        if (!data || num <= 0 || num > 1'000'000) return out;
        out.resize(num);
        std::memcpy(out.data(), reinterpret_cast<const void*>(data), num * sizeof(T));
        return out;
    }
} // namespace game
