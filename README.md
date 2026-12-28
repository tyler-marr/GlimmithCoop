# GlimmithCoop

Co-op multiplayer for **The Artisan of Glimmith**. Up to four players solve the same puzzle together over Steam.

> Fan-made test build. It isn't affiliated with or endorsed by the game's developers. Back up your saves (the installer does this for you).

## Download

Get **`GlimmithCoop-…-Setup.exe`** from the [latest release](../../releases/latest).

1. Quit the game.
2. Run the Setup exe. It finds the game through Steam, copies your saves to a dated backup folder, and installs the mod. Windows may say *"Windows protected your PC"*, because the exe isn't code-signed. If it does, choose **More info → Run anyway**.
3. Start the game from Steam as usual.

The release also has a `.zip` with the same files. Extract it and double-click `Install.cmd`, or copy the contents of its `mod` folder into `Geri\Binaries\Win64`.

To uninstall, run the Setup exe with `/Uninstall`, or delete `dwmapi.dll` and the `ue4ss` folder from `Geri\Binaries\Win64`.

## Playing together

- **Host:** press **Esc → Host co-op** and pick friends in the Steam invite list. **Invite friends** opens the list again, and **End co-op** ends the session.
- **Join:** when a Steam friend is in co-op, press **Esc → Join (their name)**. Or accept the host's Steam invite; if the game is closed, Steam starts it and it joins on its own. Messages at the top of the screen say what's happening and what to do next, for example which save to load.
- When the host opens a puzzle, everyone is taken into it with the host's board. Borders, merges, paint, notes, erasing, undo, redo, restart and clear notes stay in step for everyone. Undo is shared: it removes the latest action by anyone.
- You see everyone's cursor with their name, on the puzzle and on the map. While someone drags, a live trail follows their stroke.
- On the map you start where the host is, both when you join and after a puzzle, and can then move freely. **Esc → Follow host's view** keeps your view with the host's until you move it yourself.
- Regions the host has opened are open for you too while you're connected. When you leave, they close again, and if you were in one your view goes back to where it was before you joined.
- On the map, small squares in each player's colour sit above the puzzles they've solved. Inside a puzzle, a "Solved by" line names them.
- **Esc → Puzzle progress** shows how many puzzles each player has solved in every area. It works on your own too.
- If the host opens a puzzle you haven't unlocked yet, you're taken in anyway. Afterwards it's locked again on your save, unless you solved it together.
- Middle-click outlines, flood fills and auto colours come out the same for everyone, and everyone shares the host's colour wheel. Changing the wheel changes it for everyone.
- To update, open the game's **Settings** and press **Check for updates**. If there is a new version, press the button again (**Update to …**), then **Quit to update**, and start the game again. The mod never checks by itself. Only the first install needs the Setup exe.
- Everyone needs the same GlimmithCoop version. If versions differ, a message at the top of the screen says so. Joins, leaves and other co-op events show there too.

## How it works

- Loader: [UE4SS](https://github.com/UE4SS-RE/RE-UE4SS) 4.0.0 (MIT), injected through a `dwmapi.dll` proxy.
- `cpp/GlimmithCoopNative`: a C++ UE4SS mod. It hooks the game's puzzle input, then records and replays actions. The host sets the order of all actions, and clients that predicted wrongly roll back. Networking uses Steam lobbies and ISteamNetworkingMessages from the game's own `steam_api64.dll`.
- The mod checks the game functions it hooks against byte signatures at startup. If the game updates and they no longer match, co-op switches itself off instead of crashing.
- `NOTES.md` is the research log (offsets, findings, test results).
- `tools/` has the test bridge client (`gcoop.ps1`), the scriptable fake peer (`fakepeer.ps1`) and its tests, the game launcher and packaging scripts.

## Building

Requires Visual Studio 2022 (MSVC), CMake 3.22+ and Rust (for UE4SS's patternsleuth). UE4SS's Unreal submodule is only available to GitHub accounts linked to an Epic Games account.

```powershell
git clone --recurse-submodules <this repo>
cd cpp
cmake -S . -B build -G "Visual Studio 17 2022"
cmake --build build --config Game__Shipping__Win64 --target GlimmithCoopNative
..\tools\package.ps1 -Version <version>   # dist\GlimmithCoop-<version>.zip and -Setup.exe
```
