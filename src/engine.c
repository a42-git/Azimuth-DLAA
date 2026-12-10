#include "engine.h"
#include <string.h>

/* The game is not known when the dll loads (all games start through the Azimuth launcher). The engines work like the
   FH2/FH3 profiles do: the first pixel shader whose hash belongs to a game claims the process for that game's engine.
   Until then both engines observe (the FM6 engine only records state); after the claim the other engine passes every
   call straight through. A claim is final for the process. */
static volatile LONG state = ENGINE_UNKNOWN;

static void forced_choice(HINSTANCE module) {
    wchar_t env[32];
    DWORD n = GetEnvironmentVariableW(L"AZIMUTH_DLAA_GAME", env, 32);
    int pick = -1;
    if (n > 0 && n < 32) {
        int fm = (env[0] == L'f' || env[0] == L'F') && (env[1] == L'm' || env[1] == L'M');
        pick = fm ? (env[2] == L'5' ? ENGINE_FM5 : ENGINE_FM6) : ENGINE_FH;
    } else {
        wchar_t file[MAX_PATH + 32];
        DWORD dn = GetModuleFileNameW(module, file, MAX_PATH);
        if (!dn || dn >= MAX_PATH) return;
        while (dn && file[dn - 1] != L'\\') --dn;
        lstrcpyW(file + dn, L"azimuth_dlaa_game.txt");
        HANDLE h = CreateFileW(file, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (h == INVALID_HANDLE_VALUE) return;
        char text[32] = {0};
        DWORD got = 0;
        ReadFile(h, text, sizeof(text) - 1, &got, NULL);
        CloseHandle(h);
        for (DWORD i = 0; i < got; ++i) if (text[i] >= 'A' && text[i] <= 'Z') text[i] += 32;
        if (strstr(text, "fm5")) pick = ENGINE_FM5;
        else if (strstr(text, "fm6")) pick = ENGINE_FM6;
        else if (strstr(text, "fh")) pick = ENGINE_FH;
    }
    if (pick >= 0) InterlockedCompareExchange(&state, pick, ENGINE_UNKNOWN);
}

/* DllMain. Optional manual override only (AZIMUTH_DLAA_GAME=fm6|fm5|fh, or azimuth_dlaa_game.txt); normally unknown. */
void engine_init(HINSTANCE module) {
    forced_choice(module);
}

int engine_claim(int engine) {
    LONG prev = InterlockedCompareExchange(&state, engine, ENGINE_UNKNOWN);
    return prev == ENGINE_UNKNOWN || prev == engine;
}

int engine_state(void) {
    return (int)InterlockedCompareExchange(&state, ENGINE_UNKNOWN, ENGINE_UNKNOWN);
}
