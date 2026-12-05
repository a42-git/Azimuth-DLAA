Azimuth-DLAA 0.3.0 alpha - unified FH2/FH3/FM6 public-test build

SUPPORTED
  Forza Horizon 2                         Azimuth 1.0.3 / 1.0.4
  Storm Island                            Azimuth 1.0.3 / 1.0.4
  Forza Horizon 2 Presents Fast & Furious Azimuth 1.0.3 / 1.0.4
  Forza Horizon 3                         Azimuth 1.0.4
  Forza Motorsport 6                      Azimuth 1.0.4

Forza Motorsport 5 is in development and not supported by this build yet.

The game is detected automatically from its shaders (nothing to configure).

INSTALLATION
1. Copy dxgi.dll and azimuth_ngx.dll next to azimuth.exe.
2. Provide nvngx_dlss.dll (310.5.0.0 or newer for preset M support) from an official NVIDIA DLSS SDK/runtime source.
3. Turn anti-aliasing off in Azimuth.
4. Launch a supported game.

If you previously forced a DLSS preset for azimuth.exe through NVIDIA Profile Inspector or the
NVIDIA App, remove that override. Presets are now selected in-game and a forced driver preset
overrides the hotkey.

CONTROL
  F11               toggle DLAA on/off
  Ctrl+Shift+F7     cycle the DLAA render preset
                    FH2/FH3: DEFAULT (K), C, D, E, F, J, K, L, M
                    FM6:     E (default), F, M

PRESETS
FH2 / FH3
  Recommended at 4K: E (CNN) or K (transformer gen 1).
  M (transformer gen 2) is heavier with little visible difference.
  K is the default preset when nvngx_dlss.dll is 310.1.0.0 or newer.
  Other presets are available for testing. Older presets need an older nvngx_dlss.dll;
  with a newer one they fall back to the current default preset.

FM6 (presets handpicked after thorough testing)
  E  default, the best balance. CNN and transformer gen 1 models leave ghosting trails behind
     cars, so FM6 renders cars in a separate pass. This leaves a small outline around cars,
     a known limitation.
  F  like E with a softer look.
  M  the best image quality. It needs no separate car pass, but is very demanding in DLAA
     mode, especially at 4K.

PHOTO MODE
DLAA is supported in photo mode. When the game stops producing its normal velocity pass,
Azimuth-DLAA uses zero motion vectors with a history reset. If a completely stationary
photo frame does not visibly update after F11, move the camera slightly to force a redraw.

LOG
  azimuth_dlaa.log  (Separate FM6 log: off by default; create an empty fm6_dlaa_debug.txt next to dxgi.dll to get fm6_dlaa.log)

If reporting an issue, include the log plus your Azimuth version, GPU, NVIDIA driver,
resolution, game/DLC and where the issue happened.

FILES
  dxgi.dll        shared D3D12/game integration
  azimuth_ngx.dll NVIDIA NGX bridge

nvngx_dlss.dll is intentionally not included in the GitHub release package.

AI DISCLOSURE
Developed with AI assistance: ChatGPT (GPT 5.6 to 6.2) and later Claude Opus/Sonnet 5.5, used
in chat mode. All changes were built and tested by the maintainer.

CREDITS
Azimuth-DLAA is based on FH2-FSR4 by aranhoso / Guilherme Fernandes Medeiros:
https://github.com/aranhoso/FH2-FSR4

Designed for Azimuth by Almost There Games:
https://almost-there-games.itch.io/azimuth

Unofficial mod. Not affiliated with NVIDIA, Microsoft, Xbox, Playground Games,
Turn 10 Studios or Almost There Games.
