# Azimuth-DLAA

NVIDIA DLAA support for Forza games running through [Azimuth](https://almost-there-games.itch.io/azimuth).

One `dxgi.dll` serves all supported games. The game is detected automatically from its known render-pass shaders, so there are no separate per-game DLLs and nothing to configure.

## Supported games

| Game | Status | Validated Azimuth |
| --- | --- | --- |
| Forza Horizon 2 | Supported | 1.0.3, 1.0.4 |
| Storm Island | Supported | 1.0.3, 1.0.4 |
| Forza Horizon 2 Presents Fast & Furious | Supported | 1.0.3, 1.0.4 |
| Forza Horizon 3 | Supported | 1.0.4 |
| Forza Motorsport 5 | In development | - |
| Forza Motorsport 6 | Supported | 1.0.4 |

## Installation

1. Install Azimuth and make sure the game launches normally first.
2. Copy `dxgi.dll` and `azimuth_ngx.dll` next to `azimuth.exe`.
3. Provide `nvngx_dlss.dll` from an official NVIDIA DLSS SDK/runtime source if it is not included in the package you are using (310.5.0.0 or newer for preset M).
4. Set anti-aliasing to **Off** in Azimuth.
5. Launch a supported game.

If you previously forced a DLSS preset through NVIDIA Profile Inspector or the NVIDIA App for `azimuth.exe`, remove that override. Presets are now selected in-game with the hotkey below, and a forced driver preset overrides it.

## Controls

- **F11** - toggle DLAA on/off.
- **Ctrl+Shift+F7** - cycle the DLAA render preset.
  - FH2 / FH3: Default (K), C, D, E, F, J, K, L, M.
  - FM6: E (default), F, M.

F11 works during gameplay and photo mode. If a photo-mode frame is completely stationary, the visible result may not update until the game redraws; moving the photo camera slightly forces a redraw.

## Presets

Switch with **Ctrl+Shift+F7**. Results vary with resolution and GPU.

**FH2 / FH3**
- Recommended at 4K: **E** (CNN) or **K** (transformer gen 1).
- **M** (transformer gen 2) is heavier with little visible difference.
- **K** is the default preset when `nvngx_dlss.dll` is version 310.1.0.0 or newer.
- The other presets are available for testing. Older presets need an older `nvngx_dlss.dll`; with a newer one they fall back to the current default preset.

**FM6** (presets handpicked after thorough testing)
- **E** - default, the best balance. CNN and transformer gen 1 models leave ghosting trails behind cars, so FM6 renders cars in a separate pass. This leaves a small outline around cars, a known limitation.
- **F** - like E with a softer look.
- **M** - the best image quality. It needs no separate car pass, but is very demanding in DLAA mode, especially at 4K.

## Performance

On my system (RTX 4070 Ti Super + Ryzen 5600) forcing Resizable BAR / ReBAR for the `azimuth.exe` profile in NVIDIA Profile Inspector gave a substantial performance improvement.

## Architecture

```text
src/
  hooks.c              D3D12/DXGI interception, FH motion-vector replay and resolve dispatch
  dlss.c               DLAA/temporal state and NGX bridge client (FH2/FH3)
  engine.c/.h          picks the active game path (first recognised game shader claims the process)
  game_profile.h       per-game contract
  game_profiles.c      profile registry and runtime selection
  games/
    fh2.c, fh3.c       hashes, motion-vector reconstruction and flags per game
    fm6/               Forza Motorsport 6 integration (its own render path)
bridge/
  ngx_bridge.cpp       NVIDIA NGX/DLSS bridge (azimuth_ngx.dll), shared by all games
```

- **Profile games (FH2, FH3):** a `GameProfile` holds only what is game-specific: exact shader hashes, the motion-vector reconstruction shader, resolve/depth formats, resolution scale and small compatibility flags.
- **FM6:** needs extra passes (car pass, mirror handling), so it has its own path in `src/games/fm6/`. Its global symbols are prefixed `fm6_` so both paths link into one DLL.
- **Selection:** games are never identified by executable name. The first exact known shader locks the process to that game and the other path stays idle. Neither path hooks `Present`, which keeps the Steam overlay working.
- **New games:** see `docs/ADDING_A_GAME.md`.

## How it works

For each supported game Azimuth-DLAA:

- identifies the scene color/depth resolve,
- replays the game's velocity pass into full-resolution `R16G16_FLOAT` motion vectors,
- applies temporal camera jitter to scene rendering,
- evaluates NVIDIA DLAA on the HDR scene image,
- restores the game's D3D12 state,
- and falls back to zero motion vectors with a history reset when the velocity pass stops (pause/photo mode).

## Logging

- FH2 / FH3: `azimuth_dlaa.log` next to the DLLs.
- FM6: logging is off by default. Create an empty `fm6_dlaa_debug.txt` next to `dxgi.dll` to get `fm6_dlaa.log`.

When reporting an issue include the log, Azimuth version, GPU, NVIDIA driver, resolution, game/DLC and where the problem occurred.

## Building from source

Outputs: `dxgi.dll` (hooks and game integration) and `azimuth_ngx.dll` (NGX bridge). The bridge is built with MSVC, the DXGI proxy with Zig.

1. Get the NVIDIA DLSS SDK separately and place it in `third_party/DLSS`, or set `DLSS_SDK`.
2. From an x64 Visual Studio tools prompt run `bridge\build_bridge.bat`.
3. Run `./build.sh` to build `dxgi.dll`.
4. Run `./build.sh release` to create the release ZIP (it does **not** bundle `nvngx_dlss.dll`).

## AI disclosure

This project was developed with AI assistance: ChatGPT (GPT 5.6 to 6.2) and later Claude Opus/Sonnet 5.5, used in chat mode. All changes were built and tested by the maintainer.

## Credits

Azimuth-DLAA is based on [FH2-FSR4](https://github.com/aranhoso/FH2-FSR4) by **aranhoso / Guilherme Fernandes Medeiros**, which provided the original foundation for the Azimuth/D3D12 hooking, scene integration, motion-vector reconstruction and temporal anti-aliasing path used by the FH2 implementation.

Designed for [Azimuth](https://almost-there-games.itch.io/azimuth), an independent project by **Almost There Games**.

## Licenses

The Azimuth-DLAA source code is distributed under the MIT License (`LICENSE`). NVIDIA DLSS/NGX SDK components are governed by NVIDIA's own license (`LICENSE-NVIDIA-DLSS.txt`) and are not part of the MIT-licensed source.

Azimuth-DLAA is an unofficial community mod and is not affiliated with NVIDIA, Microsoft, Xbox, Playground Games, Turn 10 Studios, or Almost There Games.
