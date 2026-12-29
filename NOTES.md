# GlimmithCoop — research notes

## Co-op design (decided 2026-11-28)
- 2-4 players, Steam networking; host clicks "Host co-op" menu button, friends join via Steam invite.
- Follow the host: host opens a puzzle -> everyone is pulled into it. Map camera stays free; all
  players' cursors are visible on the map and in puzzles.
- Progress: the shared board is written into every player's save; a solve counts for everyone.
- Sync every puzzle action (borders, no-border marks, erase, cell paint, undo/redo, restart) and
  hand-drawn notes (shared; anyone can erase anyone's).
- Per-puzzle icon showing which players have completed it.
- Internal test tools: fake peer + move replay so features can be tested without a second PC.

Co-op mod for The Artisan of Glimmith (Steam app 4160210): two players solve the same puzzle together.

## Game facts
- Unreal Engine 4.27.2 (CL-17735300), internal project name `Geri`, shipping build, paks unencrypted (pak v11).
- OnlineSubsystemSteam compiled in; game itself is single-player only.
- The game's Steam Workshop is for level-editor puzzles only; it can't distribute code mods.
- Modding framework: UE4SS v4.0.0 in `Geri\Binaries\Win64` (`dwmapi.dll` + `ue4ss\`).

## Puzzle state (from CXX header dump)
- `APuzzleCube` (BP: `/Game/AGeri/Puzzles/PuzzleCube.PuzzleCube_C`) owns `UPuzzleGrid* PuzzleGrid` at 0x500.
- `UPuzzleGrid` live state is native and not reflected (object size 0x7C0, only rule arrays exposed).
  `SaveToString()` returns `TArray<FString>`.
- Saved state per puzzle: `FPuzzleSaveData { PuzzleID, PuzzleVersion, HasBeenSolved, HasBeenOpened,
  TArray<int32> CellColors, TArray<int32> StableComponentIDs, TArray<EEdgeState> EdgeStates }`,
  kept in `UPuzzleManager.ActiveSaveData.PuzzleData` (TMap<FString, FPuzzleSaveData>).
- `EEdgeState`: 0 Unknown, 1 GivenBorder, 2 Border, 3 NoBorder, 4 Null.
- Change notifications (no parameters): `BPI_OnBorderPlaced/Unplaced/Erased/Unerased`,
  `BPI_OnCellColorChanged`, `BPI_OnUndo`, `BPI_OnRestart`, `BPI_OnEnter/Exit`, `BPI_OnPuzzleSolved`.
- Current puzzle: `PuzzleUIWidget.CurrentPuzzleCube` or `GeriMapCamera.PuzzleActor`.
- `AGeriPlayerController::SimulateLeftMouseDown/Up` exist (fallback for replaying input).

## Probe run 1 (2026-11-28), puzzle Zone2/3-all-regions-same/0763.puz
- All 10 BP event hooks fire as expected.
- `ActiveSaveData.PuzzleData[<puzzle path>]` is only written on exit, not per move.
- 16x16 puzzle: 256 CellColors, 544 EdgeStates (= 2*16*17). CellColors -1 = outside the shape.
- `SaveToString()` returns 73 entries; the probe didn't unwrap them (fixed for run 2).

## Probe run 2 (2026-11-28)
- `SaveToString()` = the .puz file text (VERSION, DIFFICULTY, rules, DIMENSIONS, ASCII PUZZLE grid and
  full SOLUTION). Static; never reflects player moves. Not usable for sync.
- Two borders drawn -> EdgeStates[314], [315] went 0 -> 2 on exit (adjacent indices = adjacent edges).
- F8 wrote EdgeStates[278] = 2 and read back 2, but on re-entry and exit it was 0 again.
  Either `v:get()` in TMap:ForEach hands back a copy, or the game keeps the grid in memory and
  overwrites save data from it. Either way, save-data writes don't apply moves.

## Conclusion so far
Live puzzle state lives only in native `UPuzzleGrid` memory (unreflected, 0x110..0x7B8), which Lua
can't read or write. Real-time co-op needs a native (C++) component.
Tooling on this PC: Visual Studio 2022 + 2026 Community, git. No cmake/xmake.

## C++ side (cpp/)
- RE-UE4SS cloned at tag v4.0.0 (30afe5f, same as installed build) with submodules; GitHub SSH
  account already has UEPseudo access. CMake 4.4.4 installed via winget. MSVC 14.44, Rust 1.93.
- Build: `cmake -B build -G "Visual Studio 17 2022" -A x64` then
  `cmake --build build --config Game__Shipping__Win64 --target GlimmithCoopNative`
  (add `C:\Program Files\CMake\bin` to PATH). First configure ~2 min.
- `deploy.ps1` installs the DLL as `ue4ss\Mods\GlimmithCoopNative\dlls\main.dll` + `enabled.txt`.
- Probe v0.1: on each puzzle event, snapshots UPuzzleGrid (0x7C0 bytes) and every TArray-shaped
  field (ptr, Num, Max) and logs byte diffs with prefix [GCoopN]. F9 = manual snapshot.

## Memory probe run (2026-11-28), 16x16 puzzle 0763 — UPuzzleGrid live layout
Note: v0.1 captured max*16 bytes per array, so diffs also show neighbouring heap buffers; int32
arrays with Max 292 are 1168 (0x490) bytes apart, uint8 arrays with Max 288 are 288 apart.
- +0x0B0, +0x0C8: TArray<uint8 EEdgeState>, Num 272 (=16*17) each -> one per edge orientation.
  Border 1 placed: +0x0C8[212] 0->2. Border 2: +0x0B0[83] 0->2. (Which is H vs V: TBD.)
- +0x080: TArray<int32> CellColors (256). Recolour: [147] 0->3; undo restored 0.
- +0x098: TArray<int32> region/component id per cell (256). Same recolour: [147] 103->196.
- +0x178, +0x190: TArray<int32> per edge (272), set to the move number when an edge is placed
  (+0x190[212]=1, +0x178[83]=2). Pairs with +0x0B0/+0x0C8 respectively.
- +0x1A8: int32 move counter (1->2->3).
- +0x2F8: TArray, Num grows 1 per move, shrinks on undo -> undo stack.
- +0x110 (256), +0x128/+0x140/+0x158 (272/272/289): unchanged by moves; probably puzzle definition
  (givens / solution / vertices). 289 = 17*17 vertices.
- Writing bytes alone won't redraw or recompute regions -> need the native move function.

## Native move functions (Geri-Win64-Shipping.exe built 2026-09-30, image base 0x140000000)
Found with a hardware write watchpoint on grid+0x1A8, then dumpbin /disasm. RVAs:
- 0xDE06B0 SetEdgeState(grid, FEdgeCoordinate*, uint8 state, int32 -1): bails if grid+0x318 == 0 or
  edge.Type == 0xFF or !edge.IsInBounds(grid+0x38). Writes arrays[type][X + Y*stride], bumps +0x1A8
  move counter, writes +0x178/+0x190 move number, pushes undo entry (0x28 bytes) onto +0x328.
- 0xDE0110 PlaceBorder(grid, edge): DEE8D0(grid,0,0) [begin undo group]; s = GetEdgeState;
  if s in {0 Unknown, 3 NoBorder}: SetEdgeState(edge, 2, -1) then DEE400(grid, edge); tail-jmp DAC4B0(grid).
- 0xDDABA0 EraseBorder-ish(grid, vertex?, edge): checks cell mask +0x68, SetEdgeState(edge, 0, -1),
  then region/colour bookkeeping. Not yet understood.
- 0xDB2A80 GetEdgeState(grid, edge) -> uint8 (0x66 if Type==0xFF, 0x65 if out of bounds).
- FEdgeCoordinate (0x18): vtbl @0 = 0x37C7338 (slot 3 = IsInBounds 0xDBC680), X @8, Y @0xC, Type @0x10.
- Edge arrays: type 0 -> TArray @+0xB0, stride int @+0xC4; type 1 -> @+0xC8, stride @+0xDC.
- Caller: input handler 0xDB6964 (UPuzzleGridWidget method; widget+0x318 = PuzzleGrid). Before
  PlaceBorder it sets grid+0x31E = 3 and widget+0x3CC = 4.
- Watchpoint hits: place -> 0xDE0151 (inside PlaceBorder), erase -> 0xDDAC22 (inside 0xDDABA0).
- Mod verifies 16 signature bytes at each RVA before calling (kSigs in dllmain.cpp).

## Apply test (2026-11-28) — WORKS
F6 -> PlaceBorder(grid, {vtbl, X=10, Y=8, Type=0}) on the game thread (run from the ProcessEvent
post-callback). Signatures verified; a horizontal border appeared just right of and above centre;
the game fired BPI_OnBorderPlaced itself (sound/visuals); in-game undo removed it.
Type 0 = horizontal confirmed. Horizontal stride 16 (17 rows x 16), index = X + Y*16.
Still needed: erase (state 0), NoBorder marks (state 3), cell colours, and networking.

## Input pipeline (for logical input replay)
- 0xDC71B8 (per-frame widget update): reads mouse pos, updates grid-space cursor floats at
  widget+0x38C/+0x390 (via 0xDD1970 when moved), picks hovered element with 0xDAF0A0, then calls
  0xDB6930 -> 0xDB6964 state machine with (widget, vertexCoord{vtbl 0x37C72F8}, element).
- 0xDB6964 switches on widget+0x3CC (EMouseState, 7-entry jump table at 0xDB7950):
  0 Idle, 1 ClickingCell, 2 ClickingEdge, 3 ClickingVertex, 4 DraggingAlongEdges,
  5 DraggingAcrossEdges, 6 DrawingNotes (per enum order; to confirm).
- Calls seen in it: 0xDE0110 PlaceBorder, 0xDE0E60 (cross-edge drag action?), 0xDDABA0 (erase),
  0xDF59D0, 0xDC0190, 0xDE22D0, 0xDE14D0, 0xDA68E0, 0xDAA2E0, 0xDB2A10 (component id of a cell).
- Coordinate vtables: 0x37C72F8 (vertex/cell coord, 0x10 bytes), 0x37C7318 (?), 0x37C7338 edge.
- Plan: replay remote input in grid space (mouse down/move/up on element + mode) so the game's own
  logic performs every action type; grid-space cursor also drives remote cursor display.

## Logical input replay + capture (2026-11-29) — WORKS for all board actions
- Press: 0xDC3DA0(gridWidget, bool pressed, int32 color, uint8 mode); release: 0xDC4260(gridWidget,
  bool). Called by PuzzleUI left-mouse handlers 0xDC4970/0xDC4A90 with UI SelectedColor (+0x2D0)
  and SelectedInputMode (+0x328). One input frame = 0xDC71A0(gridWidget).
- Cursor: 0xDFA1E0 asks PlayerController::GetMousePosition (0x2A9F740) every frame and writes
  grid-space cursor (+0x384/+0x388, +0x38C/+0x390, history at +0x374..). Grid units: cell c spans
  c..c+1; widget+0x408 = cell under cursor (vtbl 0x37C72F8), +0x418 = nearest vertex (0x37C7318).
- Inline hooks (hook.hpp, absolute-jump + trampoline): 0xDFA1E0 (15 bytes) supplies an override
  cursor during replay; 0xDC3DA0 (17) and 0xDC4260 (19) capture local gestures.
- Replay = override cursor, input frame, press, input frame per point, release -- all in one
  game-thread step, so the local player's real mouse is untouched.
- Verified (tools/test-roundtrip.ps1): Borders-mode tap toggles a border (place/unplace); Borders
  and Hybrid drags along a line place borders; Merge drag across cells sets NoBorder (3) and the
  region takes the gesture colour; Hybrid tap paints a cell. Captured gestures re-applied as remote
  reproduce the board exactly, and remote applies are not re-captured (no echo).
- Undo works in undo groups, not gestures (a merge drag = colour change + erasures). Sync UNDO as
  its own action; both sides' stacks match because they performed the same gestures.
- Drawings (2026-11-29) WORK: the brush (state 6 -> 0xDA68E0(widget,dl); erase state 7 ->
  0xDAA2E0(widget)) reads the PIXEL cursor history +0x374..+0x388, not the grid cursor.
  pixel = offset(+0x368/+0x36C) + grid * scale(+0x370) (1080 px widget: offset 110, scale 53.75).
  The override now writes both. Press arg 2 is the BUTTON (1 left, 0 right): in Drawing mode
  (mode 3) press calls 0xDCB2A0 (drawing undo snapshot), left -> draw, right -> erase.
  Action text is now `G <mode> <color> <button> pts...`. Drawings render on the UI layer (use
  `console "shot showui"`), stored on the grid widget (DrawingTexture +0x3A0, undo/redo stacks
  +0x3A8/+0x3B8), so recording in grid units makes them resolution-independent.
- Undo/redo: UI BP_Undo/BP_Redo (exec thunks 0xE09E80/0xE09A40 -> 0xD92920/0xD92140) forward to
  grid Undo 0xDF3FF0 / Redo 0xDD0C10 = one time-ordered history over board moves AND strokes
  (undo in Hybrid mode undid a stroke). Both hooked (16 bytes) for capture; Restart 0xD92220 and
  ClearNotes 0xD8FE80 captured via BPI_OnRestart / BPI_ClearNotesSFX events.
- tools/test-drawing.ps1: strokes + right-drag erase + local undo/redo captured (5 actions),
  re-applied as remote: S1 vs S2 0.003% board pixels differ (identical); no echo. imgdiff
  false positives come from tooltips under the real mouse (e.g. "Use Auto Palette").
- Restart NOT yet tested (would wipe progress on 0763; test on an unstarted puzzle).
- PowerShell gotcha: `powershell -File x.ps1 -Arr "a","b"` passes "a,b" as one string.

## Session protocol (2026-11-29) — core WORKS over local TCP
- Shared undo: one history per puzzle; undo removes the latest action by anyone (user agreed).
- Grid +0x300 = shared undo-history depth. Deltas: stroke +1, erase +1, merge drag +4, Clear Notes
  +1, Restart +1 (restart is undoable), undo -1, redo +1. Captured actions carry depth_after.
- Host orders everything (session.cpp). Clients apply locally first, SUBMIT, and on a remote ORDER
  ahead of their pending actions: undo/redo each pending action's delta (newest first), apply the
  remote one, re-apply theirs (re-measuring deltas). Clients send HASH (FNV-1a of edges + cell
  colours) after each confirmed seq; host replies DESYNC on mismatch. Protocol text in session.hpp.
- Transports (net.hpp): local TCP (net_tcp.cpp) for dev; Steam next.
- Bridge: `net host-dev [port]`, `net join-dev [port]`, `net leave`, `net status`.
- tools/fakepeer.ps1 = scriptable fake player (host or client) over TCP; scripts in tools/tests:
  t1 host ordering (fake client SUBMIT applied + game's local action broadcast) PASS;
  t2 rollback with commuting merges PASS (rollbacks=1); t3 rollback with NON-commuting pair (border
  tap vs merge across it): game ends in host order (edge=3), no-rollback order would give edge=2
  PASS; t4 wrong HASH -> host DESYNC PASS.
- Not yet: automatic resync after DESYNC (detect only), Steam transport/lobbies/invites,
  follow-host puzzle entry, initial board sync (host's board -> clients' saves), cursors.
- PowerShell gotcha: $pid is a read-only automatic variable.

## Steam layer (2026-11-29) — single-PC checks pass; two-PC test pending
- steam.cpp: flat API (SDK v1.51) from the game's steam_api64.dll via GetProcAddress;
  binary-compatible CCallbackBase (no virtual dtor) for call results (LobbyCreated_t 513,
  LobbyEnter_t 504) and the GameLobbyJoinRequested_t (333) invite callback. We call
  SteamAPI_RunCallbacks ourselves from the throttled net tick (every 10 ms); it works.
- Lobby: friends-only, 4 members, data gcoop=1, host=<persona>. Owner = session host.
  Transport: ISteamNetworkingMessages channel 0, reliable|auto-restart, one line per message;
  host AcceptSessionWithUser for lobby members (clients implicitly accept by sending HELLO).
- Joining: accepting a Steam invite (game running) -> callback -> JoinLobby -> session.join;
  game not running -> Steam launches with +connect_lobby <id>, joined 5 s after start.
- Bridge: `net host`, `net invite`, `net join <lobby>`, `net leave`, `net status`.
- Verified alone: Steam loads (our persona), lobby created (state owner, 1 member), session
  hosts over it, invite overlay opens, leave cleans up. Two-PC message exchange: needs the mate.
- tools/package.ps1 -> dist/GlimmithCoop-<ver>.zip (dwmapi.dll + ue4ss with consoles off + mod).

## First two-PC test (2026-11-29, host + guest, Steam)
- Steam invite -> auto-join worked once the guest installed into Geri\Binaries\Win64.
- 100 moves; in sync (incl. a co-op solve of 0049) until the host switched puzzles; mismatches
  after that were from different puzzles (no follow-host yet), not a sync bug.
- Feedback: changes appear only on release; no cursors; host must pull everyone into its puzzle.

## Follow the host (2026-11-29) — WORKS (tests t5, t6)
- Entering a puzzle does NOT reload its save record: grids load once at map load and stay live.
- Save record (TMap walk, game.hpp for_each_save_entry): cells = live colours, components = live
  regions, EdgeStates = H edges then V edges. Save on exit goes through 0xDDCB80 (TMap Add 0xD7D670).
- Writing the 4 live arrays (H, V, colours, regions) + calling refresh 0xDAC4B0(grid) reproduces a
  board exactly; later moves behave identically (A/B experiment). Refresh fires BPI_OnRestart ->
  load runs with g_applying_remote so it isn't captured.
- Protocol 2: ENTER <epoch> <seq> <puzzle> <base64 snapshot>, EXIT <epoch>, SYNC. Host epoch++ on
  each local enter; guests close/open/load, buffer ORDERs meanwhile; ORDER/SUBMIT of other epochs
  dropped. Undo floor = depth at sync (undo_detour skips at floor; same on every machine).
- Open puzzle tracked from BPI_OnEnter/BPI_OnExit (g_open_cube), not PuzzleUIWidget.
- Gaps: guest opening a puzzle locked on their save (click does nothing -> gives up after 30 s);
  puzzle paths with spaces would break ENTER parsing.
- Build 0.6-follow-host packaged; download page https://claude.ai/artifact/LRAqBbX4Awxq1y6MYctari

## Pause-menu buttons (2026-11-29, build 0.7-menu)
- WBP_EscapeMenu_C: ResumeButton -> ScaleBox_0 -> SizeBox_2 -> VerticalBox_99 (4 SizeBoxes:
  Resume, Settings, Main Menu, Quit). Created once by the camera; BP_EscapeMenuOpened fires on open.
- We create 3 WBP_MenuButton_C (class taken from ResumeButton) via WidgetBlueprintLibrary.Create
  and AddChildToVerticalBox (slot centred). Clicks: ProcessEvent of the button's
  BndEvt__WBP_MenuButton_Button_109_..._OnButtonClickedEvent with context == our widget.
- Labels: NEVER construct/destroy FText ourselves (UE4SS FText + destructor -> heap corruption
  0xc0000374, game died silently). Make it with KismetTextLibrary.Conv_StringToText, copy bitwise
  into SetText params and into the button's Label (PreConstruct rebuilds text from Label).
- Visibility: Host when not in co-op; Invite + "End co-op" for host; "Leave co-op" for guests;
  refreshed on lobby ready/fail and whenever session state changes (net tick).
- Host co-op opens the Steam invite dialog once the lobby is ready.
- Verified via bridge (`menu inject|show|click|hide`): labels, layout screenshot, host/invite/leave.
  Not yet verified with real Esc + mouse. Cosmetic: our buttons are a bit larger than the game's
  (they lack the ScaleBox/SizeBox wrappers).

## Cursors + live trails (2026-11-29) — IN PROGRESS, not working yet
- Protocol: CUR <epoch> <P gx gy pressed | M x y z | N> (C->H), CURS <pid> <epoch> ... (relay);
  session stores remote cursors + trails (session.cpp store_cursor/expire_cursors). Relay verified:
  host's own cursor reached the fake client (test t7).
- Drawing: hud.hpp (ParamCall + HudPainter: AHUD DrawLine/DrawRect/DrawText), called from the
  ProcessEvent post-callback on ReceiveDrawHUD (dllmain draw_overlay). HUD exists (native AHUD,
  bShowHUD bit set at +0x228). Grid->screen via local-mouse calibration, fallback = widget
  scaled to viewport height, centred.
- PROBLEM: t7 screenshot shows NO remote cursor/trail. Next to check: does the ProcessEvent hook
  ever see ReceiveDrawHUD (log a counter); are UMG widgets covering the HUD layer; is
  draw_overlay returning early (cursors empty / shared_board false / epoch mismatch).
- Map cursors written (GetHitResultUnderCursorByChannel / ProjectWorldLocationToScreen), untested.

## Test bridge (v0.4) — internal test loop, no clicking needed
`tools/gcoop.ps1 <command>` talks to the mod over \\.\pipe\GlimmithCoopTest; commands run on the
game thread. Old Lua probe disabled (enabled.txt removed). Save backup taken before testing:
`save-backups/2026-11-28_before-bridge-tests` (copy of %LOCALAPPDATA%\Geri\Saved\SaveGames).
- `tools/run-game.ps1` deploys, launches via steam://rungameid/4160210, waits for the bridge,
  presses Play + slot button (MainMenu.LoadGame alone only loads data), waits for puzzle cubes.
  `run-game.ps1 -Quit` exits via KismetSystemLibrary.QuitGame (needed before rebuilding: DLL lock).
- Commands: ping, state (full board JSON), edge, place, call <obj> <Fn> [typed args], console
  (via KismetSystemLibrary.ExecuteConsoleCommand; `console shot` -> %LOCALAPPDATA%\Geri\Saved\
  Screenshots\WindowsNoEditor\*.png, 3D view only, no UI), props, find, puzzles, enter, events,
  peek, snapshot/diff, watch/hits, help.
- Object refs: ClassName (FindFirstOf, exact class) | /Path.Object | 0xaddr. FindAllOf/FindFirstOf
  miss BP subclasses -> use ForEachUObject + IsA (all_instances_of).
- `enter <path>`: holds GeriMapCamera.FocusedObject (+DownClickObject) on the cube for ~1 s and
  calls GeriPlayerController.SimulateLeftMouseDown/Up 100/300 ms in. Works.
- Undo: `call PuzzleUIWidget BP_Undo`. Verified place -> BPI_OnBorderPlaced, undo -> BPI_OnUndo.
- Lesson: the game-thread pump runs inside the ProcessEvent hook; anything it calls re-enters the
  hook. Guarded with m_pumping (a recursion stack-overflowed the game once, 2026-11-28 23:27).

## Cursors + live trails — DONE (2026-11-29, build 0.8-cursors)
- Puzzle entry: native cube Enter 0xDB6040(cube) (signature-checked). Returns early if byte
  cube+0x4F8 == 0 (not unlocked); follow-host sets it to 1 first (untested on a locked puzzle).
  Bridge `enter` and api.open_puzzle use it; the simulated click is only the fallback.
- AHUD::ReceiveDrawHUD never fires in this game. Puzzle overlay = grid widget OnPaint (set
  bHasScriptImplementedPaint) + WidgetBlueprintLibrary.DrawLine / DrawTextFormatted in widget-local
  px (offset + grid*scale). Map overlay = our own bare UUserWidget (CLASS_Abstract flag lifted for
  WidgetBlueprintLibrary.Create), AddToViewport z50, HitTestInvisible; cursors projected with
  WidgetLayoutLibrary.ProjectWorldLocationToWidgetPosition.
- Labels: DrawTextFormatted with font UI_ReadableFonts (distance-field fonts draw nothing; plain
  DrawText draws nothing either). FText from Conv_StringToText, cached per name, never freed.
- Map hit trace: channel 0 (Visibility) never hits the map; channel 1 (Camera) does.
- Line thickness renders at about half the value given; defaults trail 8, cursor 8, font 24 (map +6).
  Bridge `overlay-style` tunes them live.
- Tests: tools/tests/run-t7.ps1 (puzzle trail + label, screenshot), run-t8.ps1 (map cursor), shot.ps1.

## Build 0.9 (2026-11-29): version check, locked puzzles, late join, completion badges, menu polish
- **Protocol 3.** HELLO and WELCOME carry the mod version (`session::kModVersion`, also the
  UE4SS ModVersion and `ping`). If the protocol differs, the host answers `BYE version <proto> <ver>`
  and both sides see why. A 0.8 host answers `BYE protocol mismatch (host 2)`, and a 0.9 guest
  recognises that too. If only the version string differs, the join is allowed with a warning.
  When a host never answers HELLO, the guest gets a notice after 15 s. A guest that gets BYE or
  loses the host now leaves the session and the Steam lobby. Before, it stayed in a dead session.
- **On-screen notices.** These are drawn by the map overlay widget for 9 s, at most 3 at a time:
  joined/left, version problems, the host ended co-op, and couldn't open the host's puzzle.
  `FPaintContext` holds `const FGeometry&` (a pointer) as its first member, and FGeometry starts with
  its local size. The bridge command `notice ["text"]` adds a notice or lists the current ones.
- **Overlay widget GC bug (fixed).** Nothing the GC sees referenced the overlay UUserWidget: the
  viewport holds only its Slate side. It was collected after about a minute, which left a dangling
  pointer and nothing painted. Fixed with `SetRootSet()`; the old widget is un-rooted and removed
  when the world changes. Map cursors only looked fine before because the tests were short.
- **Locked puzzles.** `enter_cube(cube, true, &forced)` reports when it had to set the unlocked
  byte (+0x4F8). The mod locks the puzzle again on BPI_OnExit unless the guest's save now marks it
  solved, so co-op never changes which puzzles a save can reach. A locked, never-opened puzzle has no
  save record until it's opened. Test t10 (0503 in Zone2/7-1SPR, locked on SaveFile1): forced open →
  synced → EXIT closes → relocked. PASS.
- **Late join.** t11: the host is in 0763 with seq 1, then a guest joins and gets WELCOME at seq 1
  plus ENTER with the current board; its own move is ordered as seq 2, with no desyncs. PASS.
- **Completion badges.** `DONE <stems>` / `DONES <pid> <stems>`. Stems are puzzle file names
  without `.puz`, and every 2 s the mod rebuilds the list from the save records' solved byte
  (+0x14). The host relays the lists and sends all of them to a newcomer.
  - Map: one square per player in their colour, 58 px above each solved cube. Positions come from
    K2_GetActorLocation, cached per world (1232 cubes); drawing takes about 0.8–1.2 ms a frame with
    ~600 solved spots.
  - In a puzzle: "Solved by: …" on a dark bar above the grid. Plain text on the parchment came out
    washed out, even in dark ink.
  - Badges and cursors are hidden while the pause menu is in the viewport.
  - Tuning: `overlay-style lift=px badge=px`. Test t12 PASS.
- **Pause-menu buttons now match the game's.** Each game button sits in SizeBox
  (HeightOverride 100) → ScaleBox (Stretch=UserSpecified, scale 0.9) → WBP_MenuButton, and the button
  has a render translation of +50 px. Ours get the same wrapper, built with StaticConstructObject
  (outer = the menu's WidgetTree), with the settings copied through their setters (`copy_via_setter`,
  `copy_slot`). The "plain font" was a false alarm: it's the same font, and "Host co-op" simply has
  no u. Opening the menu without a key press: `call WBP_EscapeMenu_C AddToViewport 10`, then
  `BP_EscapeMenuOpened`. Clicks are still only tested through ProcessEvent, not a real mouse.
- **Screenshots without stealing focus:** `tools/gameshot.ps1` uses the game's own `shot showui`
  (written under %LOCALAPPDATA%\Geri\Saved\Screenshots). `shot.ps1` brings the window to the front,
  so use it only when nobody is using the PC (run-t8 still does, because it parks the mouse).
- New bridge commands: `getprop <obj> <props...>` (raw values), `notice`. The `puzzles` listing is
  still capped at 60 per filter.

## Build 0.9.1 (2026-11-30): desync fixes from the first real session, menu crash
First two-player Steam session on 0.9 showed 289 desyncs on 0791. Causes found and fixed:
- **Auto colour is seeded per grid.** 0xDC9A10 (called by press 0xDC41BF, release 0xDC4672/
  0xDC4885, FloodPaint, and 0xDC9850) adds a constant (0.618) to the float at UPuzzleGrid +0x28
  and uses the fraction to pick a colour. Each machine's value differs, so a tap/fill with colour
  0 or -1 painted different colours. Gestures, OUTLINE and FILL now carry the local player's
  value before the action (`s<hex>`), and replays set it first. Merge drags were deterministic.
- **Middle click / OutlineRegion / FloodPaint weren't captured.** Found from the UI input
  bindings at 0xDA4F40.. (FName strings in .rdata): PrimaryClick 0xDC4970/0xDC4A90,
  SecondaryClick 0xDC65B0/0xDC66A0, TertiaryClick 0xDC3D40, OutlineRegion 0xDC8C40, FloodPaint
  0xDAD2D0, AreaCounter 0xDE2890/0xDB7BC0, Undo 0xDC74E0/0xDC7710, Redo 0xDC6300/0xDC6520,
  Restart 0xD92220. Tertiary and OutlineRegion call OutlineRegion(grid, widget+0x408 cell)
  0xDC88E0; FloodPaint calls 0xDAD0C0(gridWidget, colour). Both hooked -> OUTLINE / FILL actions.
- **Colour wheel.** UPuzzleUIWidget.CustomPalette (TSet<int32> +0x2D8, 12-byte elements) is the
  wheel; BP_SetPaletteColor(c, include) (native 0xD92630) mirrors it into UPuzzleGrid +0x298,
  which auto colour draws from. Synced as `PALETTE c,c,..`: the host's on entering a puzzle and
  when the player count changes, anyone's when it changes (polled each tick).
- **Remote replays moved the local cursor.** Replay wrote the widget's cursor fields
  (+0x374..+0x393) and left them; now saved and restored around every replay.
- **Crash joining (0.9):** update_menu_buttons touched freed menu widgets from a Steam lobby
  callback (crash dump resolved with dbghelp against GlimmithCoopNative.pdb). Buttons are now
  checked through FWeakObjectPtr before use.
- Protocol 4 / 0.9.1. tools/tests/run-t13.ps1 covers outline, fill, auto-colour taps, cursor and
  palette (ALL PASS); t9, t10, t11 re-run and pass. Bridge: `inputaction`, `palette`.

## In-game updater (after 0.9.1)
- `updater.hpp`: about 8 s after start (and again when the pause menu opens, if it has been 30 min
  or more) it asks api.github.com/repos/tyler-marr/GlimmithCoop/releases/latest for the tag and
  the .zip asset (plus its `digest` sha256 when GitHub gives one). If the tag is newer, it shows a
  notice and an **Update to X** pause-menu button. The button downloads the zip with WinHTTP,
  checks the SHA-256, unpacks it with System32\tar.exe, and copies each changed file from `mod\`
  into Geri\Binaries\Win64. UE4SS-settings.ini is skipped so players keep their own settings.
- Loaded DLLs can't be overwritten but can be renamed, so a file in use is moved to
  `<name>.gcoop-old` and the new file is copied in its place. The next start deletes the
  `.gcoop-old` files. After installing, the button reads **Quit to update** and calls
  KismetSystemLibrary.QuitGame.
- `check` is an Unreal macro, so the method is called `start_check`.
- Tested with a fake 9.9.9 release from a local HttpListener (`update check <url>`):
  - Install while running: OK.
  - Wrong digest: refused, and the button shows **Retry update**.
  - Quit button: the game exits.
  - Restart: the new DLL loads and the leftover is removed.
  - Against real GitHub on 0.9.1: up to date.
- Bridge: `update [check [url] | install | menu]`, and `menu click update`.

## Stale picture after a board copy (2026-11-30, 0.9.2, two players)
- Symptom: a guest following into 0675 (locked on their save) saw an almost empty board. Its
  grid arrays matched the host exactly (so no DESYNC); only the picture was old.
- Cause: refresh 0xDAC4B0 only notifies the visuals (delegate at grid +0x690) about the edits
  queued in the grid's change lists (+0x320..+0x360; counts at +0x330/+0x340/+0x350/+0x360).
  Writing the arrays directly queues nothing, so the notification was skipped. The byte at
  grid +0x368 makes it broadcast a full rebuild (delegate +0x678) instead. The game's whole-board
  loads (0xDD0F05, 0xDF42E5) set it from an argument right before calling the refresh.
- Fix: game::full_refresh sets +0x368 = 1, refreshes, then restores it. It's used for every
  snapshot load and by grid-snap. Verified live: rejoining the host's lobby redrew 0675 to match the host's
  screenshot. t9, t10, t11 and t13 pass. Bridge: `redraw`, and `grid-snap load <n> partial` for
  the old behaviour.
- Earlier tests missed it: they compared grid arrays, never the picture.
## Smooth remote cursors (2026-11-30)
- Cursors arrive about every 50 ms. Each remote cursor keeps a short timeline of samples
  (RemoteCursor::add_sample). Samples arriving in a bunch are spread at least 20 ms apart, but no
  more than 150 ms behind real time. After a pause, a copy of the resting point is added so
  movement starts from there. Drawing uses the position 100 ms in the past (kCursorDelayMs),
  between the two samples around that time, and trail points only appear once the cursor
  reaches them. Puzzle overlay, HUD fallback and map overlay all use cursor_pos().
- No protocol change: only the receiving side differs.
- tools/tests/run-t14.ps1: a fake guest drags in 0.25-unit steps every 50 ms while the bridge
  samples the drawn position (overlay-debug now shows it). 81 of 130 readings fell between the
  sent points, none went backwards, and it ended on the last point. t9, t11 and t13 still pass.
## Drawing at the same time (2026-11-30, 0.9.4, two players)
- Symptom: both drawing at once -> 225 DESYNCs in 0795, from seq 9 to the end. Nothing ever put
  the boards back in step.
- Cause: a move from the other player was replayed (press, move, release on the same grid
  widget) while the local player still held the mouse. On the guest that broke the held stroke,
  so its board differed from the host's order. Reproduced by run-t15 -Defer off (guest case fails).
- Fix 1, deferral: Session::local_busy() (the recorder is mid-gesture; capped at 15 s). While
  busy, the host queues SUBMITs (m_deferred_submits) and the guest queues ORDERs
  (m_deferred_orders). flush_deferred() runs after the tick's local actions: the host orders its
  finished stroke first, then the queued ones; the guest's stroke becomes pending and the queued
  ORDERs go through the normal rollback. HASH waits until the queue is empty.
- Fix 2, self-heal: on DESYNC, a guest with nothing pending sends SYNC (at most every 3 s). The
  host answers with ENTER, and the guest reloads the board. Stats: resyncs, deferred.
- Fix 3: api.apply sets g_applying_remote for every action. Re-applied moves in a rollback were
  captured as new local moves whenever the cursor override didn't mark them (simlocal in tests).
- Tests:
  - run-t15 (game as host and as guest, holding a stroke while a crossing one arrives): with
    -Defer off the guest fails; with deferral on, both pass twice.
  - run-t16 (DESYNC -> SYNC -> fresh board): pass.
  - t9, t10, t11 and t14 pass.
  - t13's flood and cursor checks fail while the real mouse is over the game window, because the
    game reads it. Run t13 with the mouse off the game.
- Bridge: `hold <x> <y> [mode color button] | hold move <x> <y> | hold release`, `defer on|off`.
  run-t14 takes its screenshot only with -Shot, since an in-game shot stalls a background game.
## Game update of 2026-12-24 (Steam build 27636403) and the DLC (0.9.6)
- 0.9.5 on the updated game: signature mismatch at 0xDE0110, native moves off, so no co-op board
  features (no crash). Every address above this section is for the OLD build; the current ones are
  in game.hpp. Edge/cell vtable in-bounds check is now slot 4 (+0x20).
- Moved: all functions; UPuzzleGrid fields; cube "unlocked" byte 0x4F8 -> 0x588 (missed at first:
  t10 read the same stale offset and passed anyway); UPuzzleManager.ActiveSaveData 0xF8 -> 0xE8.
  Unchanged: UI and grid-widget offsets used here, cube puzzle path (0x308/0x318), save records.
- New in the grid: +0x88 shaded ("etched") cells, +0xA0 corner connections. Both belong to the
  puzzle and only change in the puzzle editor (widget +0x430), so they are not synced. The hooks
  don't record while the editor is active (this guard is untested).
- **Redrawing changed.** The refresh now draws only what is queued in the change lists
  (+0x3F0 edges, +0x400 colours, +0x410 regions; also mask, connections, shading). The full-refresh
  byte (+0x450, was +0x368) no longer rebuilds the picture: with it set, queued changes are not
  drawn either. Snapshots are now loaded with the game's setters (SetEdge 0xE05320, SetCellColor
  0xE04AA0, SetCellRegion 0xE04BD0) and an ordinary refresh: game::set_board + game::refresh.
  Before that, a guest had the right data and an old picture. `redraw` and `grid-snap partial` are gone.
- **DLC** ("Lunar Lights Expansion") = separate campaign: own map (DLC_Overworld), own three save
  slots (DLC1_SaveFile<n>.sav), 813 puzzles under AGeri/Puzzles/DLC1/. Players in different
  campaigns can stay connected, but a guest can't follow: it gets "Can't follow the host: load the
  same campaign (base game or DLC)." and follows again once the host opens a puzzle on its map.
- Tests: `run-game.ps1 -Dlc -SaveSlot SaveFile3`; t17 (every kind of move in DLC puzzles, local vs
  replayed), t18 (compares PICTURES of the guest's board with the host's), t15/t16 take -Dy for
  smaller boards. `enter` can't open puzzles the save hasn't unlocked; t17 -KeepOpen can.
- Not tested: a real second player over Steam on the new game build, Workshop puzzles.

### Porting to the next game update
1. Disassemble the new exe (tools/disasm is git-ignored; it holds this build's exe and listing).
2. `node match.js old.asm new.asm 0xRVA...` finds moved functions; `node offs.js old.asm new.asm
   OLD:NEW ...` lists field offsets that changed between two matched functions. Run offs.js on EVERY
   function whose fields we use, including CubeEnter.
3. Update game.hpp (addresses, signatures, offsets), then run all tests, t18 included.

## Hash after every move (0.9.6)
- The host kept one board hash per tick, so when several moves landed in one tick most guest hashes
  had nothing to be compared with and drift went unnoticed. It now stores one per seq (for several
  local moves in one tick only the last is right, so the others are skipped). Each order is logged on
  both sides. What caused the drift between two players on 0.9.5 is still unknown.

## Joining before the save is loaded (0.9.7)
- Seen live 2026-12-24: an invite started the game, so it joined from the main menu. The host's
  ENTER arrived with no map loaded and following gave up for good; then the map overlay (cursors,
  badges, messages) was created while the map was loading, failed, and was never retried.
- Fix: the overlay is retried every 250 ms until it exists; a guest whose map lacks the host's
  puzzle checks every 1.5 s and sends SYNC once it is there. Test: t19 (game closed at the start).

## Crash when the host opens a puzzle during loading (0.9.8)
- Live crash 2026-12-24 on 0.9.7 (null read at CubeEnter+0x24D): cube+0x5A8 -> +0x208 is filled in
  while the map loads and CubeEnter doesn't check it. The ENTER arrived in between. Now
  game::cube_ready checks it, and a puzzle counts as openable only once the overlay has existed on
  this map for 1 s (GameApi::puzzle_on_map: No / Loading / Ready).
- Second crash, found by the test: reopening a puzzle while it is still animating open or closed
  crashes inside the game. A client now leaves 1 s (kSettleMs) between opening and closing.
- Test t20 opens and closes a puzzle 160 times across a load. 0.9.7 crashed in it (tried once).

- Third crash (0.9.13, found by t20; older versions have it too): the mod's work ran after any
  ProcessEvent call. The game's save loader (0xDE7790) calls cube events while looping over the save's
  puzzle map; opening the host's puzzle there added an entry and the loop ran past its end. The pump
  now runs after the engine tick, so never inside the game's own work.

## Menu open when the host opens a puzzle (0.9.14)
- The Esc menu stayed on top of the puzzle, both taking clicks. open_puzzle now calls close_menu first:
  Settings' Back button event (ResumeButton_1) if on that page, then the menu's BP_Close. The game's Esc
  handler (0xDE5AE0) just does AddToViewport(0) and BP_EscapeMenuOpened, and doesn't reset the page.
- Test: tools/menufollow.js <copy>.

## Update button in Settings (0.9.8)
- No automatic checks any more: GitHub is asked only when the player presses "Check for updates" on
  the settings screen (main menu and pause menu both embed a WBP_SettingsMenu; ours is added on its
  Construct, just above Back). The same button then says Update to X / Updating / Quit to update.
- Back is ResumeButton_1. ptr_prop ignores FName numbers ("_1") and returns ResumeButton; use
  find_prop for such names. ResumeButton_3 sits below Back and is only shown sometimes. Test: t21.

## Undo desync (0.9.9)
- Live log 2026-12-28 (from the guest, DLC "Pedantic" puzzles, all 8 colours in the
  wheel): a resync raised the guest's undo floor to that moment while the host's stayed at the
  puzzle's start, so the host's UNDOs were refused on the guest (depth stuck at 1037, DESYNC on
  every one), and the guest couldn't undo past it either. The resyncs themselves came mostly from
  host moves with automatic colour (-1) that replayed differently on the guest.
- Now the host sends BOARD (exact changes + its history depth) before each ORDER. Guests put their
  board right in the same tick, map host depths to their own for undo, and leave their own
  undo/redo to the host (one round trip). Protocol stays 4: older versions ignore BOARD, but both
  players need the new version for the fix.
- tools/test-session.ps1: simulation without the game (delays, 2-4 players, replays that differ on
  purpose). Known gap: a redo of a drawing can be lost on a guest after a corrected move.
- Auto colour counts through the CustomPalette TSet in its own order (the order the colours were
  switched on), so equal wheels could pick different colours. apply_palette now always refills the
  set in ascending order. Two real copies, wheels filled in different orders: 15 corrected moves in
  226 before, 1 in 409 after; no desyncs, boards equal in both. Undo past a late join works.

## Shared map view and open walls (0.9.9)
- Host sends VIEW (map, position, yaw, zoom; up to 20/s) and WALLS (fog walls open in its save).
  Older versions ignore both. Guests jump to the host on joining and after a shared puzzle, and can
  follow with the Esc menu button; any movement of their own stops that (drift without input is 0).
- Map camera: GeriMapCamera. The wanted zoom is a private float 8 bytes before PuzzleActor; the
  spring arm length alone is overwritten every frame.
- Regions are closed by BP_FogOfWar_C actors: Sphere visible with collision 3, Cylinder hidden with
  collision 1; both hidden with 0 once open. Guests switch the host's open ones off and restore them
  on leaving. Never call their Unlock (the game's own way, may touch saves and achievements); if the
  game calls it, the mod stops tracking that wall. Window gates (plinths) are the same in all saves.
- The save stores the camera, even behind a wall that was only open in co-op. The position from
  before co-op is noted in main.dll.walls-<map>-<slot> and restored if a closed wall is in between;
  the note is deleted only after the game has saved again with the walls closed (or a crash before
  that save would load the player into the fog).
- The fog does not stop the camera, only hides the region: walking through it worked the same with
  walls closed, opened by co-op and open in the save (15 lines each way, three walls).
- A shared puzzle adds a record for itself to the guest's save (as before); solved counts and hints
  don't change.
- tools/viewtest.js after `pair.ps1 -MapOnly -Base -GuestSlot SaveFile2` (an empty save); bridge
  command: view.

## Puzzle progress in the Esc menu (0.9.9)
- Areas are the map's PuzzleCounter actors (BP_StainedGlassPlinth_C): AreaName and prerequisites (its
  puzzles; same totals as GetTotalPuzzleCount). The two finales count windows, so they are left out.
  28 areas in the base game, 15 in the DLC. Solved puzzles per player are the DONE lists, so no new
  messages; players on the other campaign show 0. Total counts each puzzle once.
- Drawn on an own widget above the menu, only while open. A thick line's ends stick out by half its
  thickness, so filled boxes are stacks of thin lines.
- (0.9.10) Line positions are in UI units but thickness is in pixels, so 0.9.9 showed
  stripes above 1080p. Thickness is now multiplied by the geometry's Scale and the strips overlap.
  Check drawing at several sizes in a copy: `console "r.SetRes 2560x1440w"` (-ResX is ignored).
- (0.9.12) Settings is page 1 of the Esc menu's own WidgetSwitcher, so the menu still counts as open
  there; the panel now also needs the page with the Resume button to be active. tools/progresspage.js <copy>.
- (0.9.13) Columns per difficulty (cube GetPuzzleDifficulty, 1-7), and only open puzzles are counted;
  the rest are shown as (+n). Phases are the cube's UnlockCategory: 0 main path, 1 AreaCompletion, 2
  GameCompletion. Seen in both saves: category 1 is locked at 25 solved with second goal
  (silverObjective) 30 and open at 16 with 13, so it opens there; a few open early (unlocked byte).
  Category 2 stays locked past every goal; from its name it opens after the campaign (not seen).
  Bridge: areas (goals and puzzles), menu progress (detail).
- tools/progresstest.js <copy>: every count against the game's GetSolvedPuzzleCount.

## Joining (0.9.10)
- Status line (join_status in dllmain.cpp): one bar above the notices, worked out every tick from the
  lobby and session state, shown until it no longer applies. Steam failures are notices too now.
- Join buttons (two at most): ISteamFriends GetFriendGamePlayed gives the lobby of friends in this game;
  asked every 2 s with the Esc menu open, else every 10 s. A new lobby gives one notice.
  NOT tested against real Steam yet: bridge `net friends` lists what Steam reports.
- Steam hands a lobby to a guest when the host crashes: the guest's transport now reports that as a
  disconnect, and joining a lobby whose host just left fails with a message. Also untested on Steam.
- The overlay widget is above the Esc menu (z 900), whose haze hid the messages.
- `net steam-probe` (test copies): what real Steam answers, read-only (no lobby, no callbacks).
- t19, t20 and t21 run in a copy too ($env:GCOOP_TEST = "a", copy stopped), beside a normal game.
- tools/jointest.js menu|other|button (copies; `net friend-dev <name> <port>` makes up friends).

## Zip only, ready for a wider audience (0.9.11)
- No Setup exe any more: players extract the zip by hand once, then use the in-game updater.
  **The files must stay under `mod\` in the zip:** updaters from 0.9.2 on look for them there.
- The zip has only UE4SS and GlimmithCoopNative (started by its enabled.txt). UE4SS's own console and
  cheat mods, and mods.txt, are left out. The updater never deletes files, so older installs keep them.
- Entries use forward slashes (Compress-Archive in PowerShell 5.1 writes backslashes, which only
  Windows tools accept).
- The test bridge only starts in a test copy (GCOOP_TEST) or if `test-bridge.txt` is in the mod's
  folder; deploy.ps1 creates it. Released builds have no open pipe.
- A message that can't be parsed is logged and skipped instead of crashing the game.
- /PDBALTPATH keeps the build machine's paths out of the DLL; package.ps1 refuses a DLL that has any.

## Test copies beside a normal game
- tools/sandbox.ps1 a|b: copies in ..\\GlimmithSandbox (game, game-b), own saves with -UserDir, no
  window (-RenderOffScreen), GCOOP_TEST gives the bridge its own pipe and keeps the mod off Steam.
- tools/pair.ps1 [puzzle]: restarts both, loads the DLC save, connects them, opens a puzzle.
  tools/soak.js [seconds] [undo share] [seed]: random simultaneous moves, then compares boards.
  tools/gc.js <a|b|-> <command>: fast bridge client.
- Steam counts the copies as the game running (steam_appid.txt): quit them (pair.ps1 -Quit) when
  done. The game itself may still reach achievements, so do not solve new puzzles in a copy.
