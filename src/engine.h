/* One dxgi.dll, three render engines:
     ENGINE_FH  = Forza Horizon 2 / 3 (profile based: hooks.c + dlss.c)
     ENGINE_FM6 = Forza Motorsport 6   (src/games/fm6, three files)
     ENGINE_FM5 = Forza Motorsport 5   (src/games/fm5, derived from the FM6 engine)
   Games are told apart by shader hash, like the FH profiles: the first game shader seen claims the process
   (engine_claim). Until then both engines observe; afterwards the other one is dormant. hooks.c still owns the
   exported DXGI factory functions and the D3D12CreateDevice import patch and gives the device and swap chain to
   both engines. */
#pragma once
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_2.h>

enum { ENGINE_UNKNOWN = -1, ENGINE_FH = 0, ENGINE_FM6 = 1, ENGINE_FM5 = 2 };

void engine_init(HINSTANCE module);
int engine_claim(int engine);   /* returns 1 if the process now belongs to (or already belonged to) that engine */
int engine_state(void);         /* ENGINE_UNKNOWN until a game shader is recognised */

/* games/fm6/fm6_engine.c */
void fm6_engine_init(HINSTANCE module);
void fm6_device_created(void *device_out);
void fm6_swapchain_created(IUnknown *device, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1 *desc, IDXGISwapChain1 *sc);

/* games/fm5/fm5_engine.c */
void fm5_engine_init(HINSTANCE module);
void fm5_device_created(void *device_out);
void fm5_swapchain_created(IUnknown *device, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1 *desc, IDXGISwapChain1 *sc);
