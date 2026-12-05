# Adding another Azimuth game

Do not clone `hooks.c` or `dlss.c` for a new game. Keep discovery/diagnostic code on a separate development branch and only promote validated constants/behavior into a new game profile.

## Discovery workflow

1. Start from a scan/trace branch, not the public build.
2. Identify the game's motion-vector/velocity pass and real full-resolution scene resolve.
3. Verify execution order, viewport size, RTV/DSV formats and cadence at runtime.
4. Reconstruct full-resolution motion vectors and validate that replay independently.
5. Enable DLAA only after MV replay and resolve timing are stable.
6. Test gameplay, menus/transitions, photo/pause states and resolution changes.
7. Remove scanners/dumps again before merging support into the main branch.

## Stable-profile workflow

Create `src/games/<game>.c` containing:

- exact motion-vector shader hash(es),
- exact resolve shader hash(es),
- the game's MV reconstruction HLSL,
- MV output resolution scale,
- expected resolve color/depth formats,
- depth formats that identify jitterable scene rendering,
- any small compatibility flags already represented by `GameProfile`.

Then add one `extern` and one entry to `src/game_profiles.c`, and add the source file to `build.sh`.

If a new game needs behavior that cannot be expressed by `GameProfile`, add the smallest generic capability to the profile interface rather than putting `if (game == ...)` checks throughout `hooks.c`.

## Rules for keeping the source clean

- `src/hooks.c`: shared interception/render orchestration only.
- `src/dlss.c`: shared NGX/DLAA behavior only.
- `src/games/*.c`: game hashes, reconstruction shader and game-specific flags only.
- No shader dumping/scanning in the stable branch.
- Never change an already-validated profile while porting a new game unless testing proves it is required.
- Prefer exact shader hashes over structural fallbacks in public builds.
- Keep the one-process profile lock: a process can select one game profile and never switch later.

## Engines (since 0.3.0)

A game normally needs only a `GameProfile` (above). Forza Motorsport 6 needs behaviour a profile cannot express (car pass, mirror
handling, own presets), so it is a separate engine in `src/games/fm6/`. All games start through the Azimuth launcher, so the
engine is chosen the same way profiles are: the first pixel shader whose hash belongs to a game claims the process
(`engine_claim` in `src/engine.c`; FH profile lock -> FH, an FM6 hash -> FM6). Until then both engines observe; afterwards the
other engine is dormant (every hook passes straight through). `hooks.c` keeps the DXGI exports and the D3D12CreateDevice patch
and hands device and swap chain to both engines. The FM6 sources use `fm6_names.h` to rename their global symbols so both link
into one dxgi.dll. Neither engine hooks Present (Steam overlay). Manual override: `AZIMUTH_DLAA_GAME=fm6|fh` or
`azimuth_dlaa_game.txt` next to dxgi.dll.
