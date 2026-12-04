# tv_greenscreen — green-screen TVs for CoD4 multiplayer

![The TV and monitor screens on Broadcast turning green and back with the tv_greenscreen console command](docs/greenscreen.gif)

[![Support me on Ko-fi](https://img.shields.io/badge/Donate-Ko--fi-FF5E5B?logo=kofi&logoColor=white)](https://ko-fi.com/cris2k47)

One DLL that turns the screens of the TVs and monitors in the stock multiplayer maps into a flat
chroma-key green (pure `#00FF00`), switched on and off with one console command. Only the glass
turns green: the TV casing keeps its normal look.

Works with `iw3mp.exe` 1.7 (including demo playback, and with CoD4X running). In `iw3sp.exe` the DLL
does nothing.

## Install

Download `d3d9.dll` from the [latest release](https://github.com/cris2k47/cod4-tv-greenscreen/releases/latest)
(or build it, see below) and put it in the game folder, next to `iw3mp.exe`.

To uninstall, delete that `d3d9.dll`. CoD4 does not ship a `d3d9.dll` of its own, so nothing is
overwritten; the mod passes every Direct3D call on to the real `d3d9.dll` in Windows. If you already
have another `d3d9.dll` in the game folder (ReShade, for example), load this one under another name
with an ASI loader or DLL injector instead.

## Use

Open the console (`~`) and type:

| Command | Effect |
|---|---|
| `/tv_greenscreen` | toggle |
| `/tv_greenscreen on` / `off` (or `1` / `0`) | switch on / off |

Start the line with `/`. In a match, the console sends anything without the slash to chat
instead of running it. If opening the console leaves a character in the input line (`º` on a
Spanish keyboard), delete it so the line starts with the slash.

To toggle with a key: `/bind F7 tv_greenscreen`.

The setting stays on across map changes: screens on the next map turn green as it loads.

The command exists once the game has reached the main menu, so it cannot be called from a config
that runs before the renderer starts.

## Which screens

| Material | Where | Green area |
|---|---|---|
| `mc/mtl_television1` | CRT TV (Crash, Crash Snow, Crossfire, Cargoship) | glass only |
| `mc/mtl_television2` | CRT TV (Crossfire, Farm, Showdown) | glass only |
| `mc/mtl_widescreen_monitor` | flat-panel monitors (Vacant, Broadcast) | panel only |
| `mc/mtl_video_monitor` | studio video monitors (Broadcast) | glass only |
| `mc/mtl_computer2` | CRT computer monitors (Broadcast, Carentan, Cargoship, Vacant) | glass only |
| `mc/mtl_tv_testpattern` | test-pattern screens (Broadcast, Carentan) | whole surface |
| `mc/mtl_news_ticker_video_screen` | Broadcast video wall | whole surface |
| `mc/mtl_desktop_wallpaper` | switched-on monitors (Broadcast) | whole surface |
| `mc/mtl_cs_monitorscreen1`, `mc/mtl_cs_radarscreen01/02` | Cargoship bridge screens | whole surface |

The "glass only" rectangles were measured from the screen vertices of the stock models. Shot-out
TVs swap to a damaged model with a broken screen, which stays as it is.

## Getting a clean key

The green itself is not fogged, lit or blended. The full-screen post effects of a map's vision set
still apply on top, so for a perfectly flat `#00FF00` also turn those off (on a private server or
`devmap` these may need `sv_cheats 1`):

```
/r_filmUseTweaks 1; r_filmTweakEnable 0; r_glowUseTweaks 1; r_glowTweakEnable 0
```

## Online play

The DLL changes game code and memory at runtime. Anti-cheat (PunkBuster, CoD4X's own checks) may
treat that like a cheat and kick or ban you. Use it offline: private/local matches, your own server
without anti-cheat, or demo playback.

## Troubleshooting

If the command does nothing in a match and your text shows up in chat, the line did not start
with `/` (see [Use](#use)).

`tv_greenscreen.log` (created in the game folder at start-up) says whether the DLL found the
expected game version and installed its hooks, and which screen materials it changed (or why it
left one unchanged).

## Build

Needs [llvm-mingw](https://github.com/mstorsjo/llvm-mingw/releases) (any recent `msvcrt-x86_64` build):

```
.\build.ps1 -LlvmMingw C:\path\to\llvm-mingw-<version>-msvcrt-x86_64
```

`src\greenscreen.cpp` holds the hooks, the console command, and the material table (`kTargets`,
where you can add or remove screens). `src\psgen.h` generates the green pixel shaders.
`src\proxy.cpp` with `src\exports.def` is the `d3d9.dll` pass-through.

## License

MIT, see [LICENSE](LICENSE).
