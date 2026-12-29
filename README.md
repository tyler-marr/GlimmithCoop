# GlimmithCoop

Online co-op for **The Artisan of Glimmith**. Solve the same puzzle with up to three friends over Steam.

- **One shared board:** borders, merges, paint, notes, undo and redo stay in step for everyone.
- **See each other:** everyone's cursor and strokes appear live, on the map and in puzzles.
- **Easy to join:** join a friend from the Esc menu, or accept a Steam invite.
- **Progress counts:** a puzzle you solve together is solved on everyone's save.
- **Base game and Lunar Lights DLC.**

> [!NOTE]
> This is a fan-made mod in beta, not affiliated with the game's developers. [Back up your saves](#back-up-your-saves) before you install it.

## Install

You need the Steam version of the game on Windows 10 or 11. Everyone who plays needs the mod. Linux and Steam Deck haven't been tested.

1. Quit the game.
2. Download `GlimmithCoop-<version>.zip` from the [latest release](https://github.com/tyler-marr/GlimmithCoop/releases/latest) and extract it.
3. In Steam, right-click the game and choose **Manage → Browse local files**. Open `Geri`, then `Binaries`, then `Win64`.
4. From the zip's `mod` folder, copy `dwmapi.dll` and the `ue4ss` folder into `Win64`.
5. Start the game from Steam. If the mod is running, the game's **Settings** have a **Check for updates** button.

When it's in place, the folder looks like this:

```
Win64\
├─ Geri-Win64-Shipping.exe   (already there)
├─ dwmapi.dll
└─ ue4ss\
```

If you already use UE4SS 4.0.0 for other mods, copy only `mod\ue4ss\Mods\GlimmithCoopNative` into your `ue4ss\Mods` folder.

### Back up your saves

Copy this folder somewhere safe. You can paste the path into File Explorer's address bar:

```
%LOCALAPPDATA%\Geri\Saved\SaveGames
```

### Update

1. Open the game's **Settings** and press **Check for updates**.
2. If there's a new version, press **Update to …**, then **Quit to update**.
3. Start the game again.

The mod only goes online to check when you press the button. On 0.9.1 or older, install the new zip by hand.

### Uninstall

Quit the game, then delete `dwmapi.dll` and the `ue4ss` folder from `Win64`. If you use other UE4SS mods, delete only `ue4ss\Mods\GlimmithCoopNative`.

## Play

**To host,** load your save, press **Esc → Host co-op**, and pick friends in the Steam invite list. **Invite friends** opens the list again.

**To join,** load your save and press **Esc → Join (friend's name)**, or accept their Steam invite. Messages at the top of the screen tell you what to do next. Everyone needs to be in the same campaign, base game or DLC.

Once you're connected:

- **Puzzles:** when the host opens a puzzle, everyone goes in with the host's board. When the host leaves it, everyone leaves.
- **Undo is shared:** it takes back the latest move, whoever made it.
- **Colours are shared:** changing the colour wheel changes it for everyone.
- **Map:** you start where the host is and can then move freely. **Esc → Follow host's view** keeps you with them.
- **Progress:** squares above a puzzle show who has solved it. **Esc → Puzzle progress** counts solved puzzles by area for each player, and yours by difficulty. A number like (+22) is how many more open later.
- **Locked areas and puzzles:** whatever the host has open is open to you while you're connected. Afterwards it's locked again on your save, except puzzles you solved together.

## Troubleshooting

| Problem | Try this |
| --- | --- |
| No **Check for updates** button in Settings | Check that `dwmapi.dll` and `ue4ss` are directly inside `Win64`, not inside a `mod` folder. Your antivirus may also have removed a file. |
| Co-op stopped working after a game update | The mod turns co-op off when it doesn't recognise the game version. Check for a mod update. |
| The Steam invite list doesn't open | Turn on the Steam overlay for the game, or invite friends from the Steam friends list. |
| No **Join** button | Your friend has to be a Steam friend and already hosting. Ask for an invite if it still doesn't appear. |
| Versions don't match | Everyone should update to the latest version. |

**Known issue:** redoing a pen drawing can occasionally go missing on a guest's screen. The board itself stays correct.

To report a bug, [open an issue](https://github.com/tyler-marr/GlimmithCoop/issues) and say what happened, which version you have, and whether you were hosting. Attach `Win64\ue4ss\UE4SS.log`, copied before you start the game again. The log contains your Steam name and ID, and can include your friends' names and folder paths from your PC, so remove anything you don't want public.

## For developers

GlimmithCoop is a C++ mod for [UE4SS](https://github.com/UE4SS-RE/RE-UE4SS) 4.0.0. It hooks the game's puzzle input, then sends each action to the other players and replays it there. The host decides the order, and a guest that guessed wrong rolls back. Networking uses friends-only Steam lobbies through the game's own Steam library.

- `cpp/GlimmithCoopNative`: the mod.
- `tools`: packaging, test scripts and a scriptable fake player.
- [`NOTES.md`](NOTES.md): research log, covering how the game works inside, test results and how to port to a new game version.

To build it you need Visual Studio 2022, CMake 3.22 or later, Rust, and a GitHub account [linked to Epic Games](https://www.unrealengine.com/en-US/ue-on-github), because UE4SS uses a submodule that only those accounts can open.

```powershell
git clone --recurse-submodules https://github.com/tyler-marr/GlimmithCoop.git
cd GlimmithCoop\cpp
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Game__Shipping__Win64 --target GlimmithCoopNative
```

With UE4SS 4.0.0 installed in the game, `deploy.ps1` installs your build and `tools\package.ps1 -Version <version>` makes the release zip.

## Licence and credits

GlimmithCoop is available under the [MIT licence](LICENSE). It's built on [UE4SS](https://github.com/UE4SS-RE/RE-UE4SS), also MIT (its licence is included in the zip).
