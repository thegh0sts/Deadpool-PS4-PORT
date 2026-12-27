/* deadpool-port: cheats (the in-game menu's General > Cheats).
 *
 * DP points: the cheat finder (runtime_cheatscan.c) found them as a float at +0x6e4 of the object
 * the player's controller points to at +0x118 (Deadpool's pawn, vtable image+0x1ff9dd0's neighbour
 * image+0x1eb1440), found by "changed by" (+500, then -5000) and set from the menu (it stuck). The
 * controller is the one mouse look finds (runtime_mouse.c). The numbers matching the DP shown were
 * copies the HUD refills from this one.
 *
 * Trophies: while cheats are used in a session, unlocks aren't saved (runtime_services.c). */
#include "runtime.h"
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#endif

enum { PAWN=0x118, PAWN_VTABLE=0x1eb1440, DP=0x6e4 };
uintptr_t runtime_player_controller(void); /* runtime_mouse.c */

static volatile int infinite_dp, used;
static volatile float pending_dp=-1.0f;

static int safe_read(void *to, uintptr_t from, size_t n) {
#ifdef _WIN32
    SIZE_T got=0;
    return ReadProcessMemory(GetCurrentProcess(),(LPCVOID)from,to,n,&got) && got==n;
#else
    if (!runtime_memory_writable((const void *)from,n)) return 0;
    memcpy(to,(const void *)from,n);
    return 1;
#endif
}
static int safe_write(uintptr_t at, const void *from, size_t n) {
#ifdef _WIN32
    SIZE_T done=0;
    return WriteProcessMemory(GetCurrentProcess(),(LPVOID)at,from,n,&done) && done==n;
#else
    if (!runtime_memory_writable((const void *)at,n)) return 0;
    memcpy((void *)at,from,n);
    return 1;
#endif
}

/* Deadpool's pawn, or 0 (no level, or not found yet). */
static uintptr_t pawn(void) {
    const uintptr_t c=runtime_player_controller();
    uint64_t image_size=0;
    const uintptr_t image=runtime_probe_image(&image_size);
    uintptr_t p=0; uint64_t vtable=0;
    if (!c || !image || !safe_read(&p,c+PAWN,8) || !p || (p&7) || !safe_read(&vtable,p,8)) return 0;
    return vtable==(uint64_t)(image+PAWN_VTABLE) ? p : 0;
}

/* Each frame (the pad's sampling, the game's thread). */
void runtime_cheats_tick(void) {
    if (!infinite_dp && pending_dp<0) return;
    const uintptr_t p=pawn();
    if (!p) return;
    float dp=0;
    if (!safe_read(&dp,p+DP,4)) return;
    float want=dp;
    if (pending_dp>=0) { want=pending_dp; pending_dp=-1.0f; }
    if (infinite_dp && want<999999.0f) want=999999.0f;
    if (want!=dp) {
        safe_write(p+DP,&want,4);
        static int noted;
        if (noted++<4) printf("Cheats: DP points %.0f -> %.0f\n",(double)dp,(double)want);
    }
}

int runtime_cheats_used(void) { return used; }
void runtime_cheat_infinite_dp(int on) { infinite_dp=on; if (on) used=1; }
int runtime_cheat_infinite_dp_on(void) { return infinite_dp; }
void runtime_cheat_add_dp(int amount) {
    const uintptr_t p=pawn();
    float dp=0;
    if (!p || !safe_read(&dp,p+DP,4)) { printf("Cheats: DP points not found yet (in a level, move or wait a moment)\n"); return; }
    pending_dp=dp+(float)amount;
    used=1;
}
/* The DP points now, or -1 when the pawn isn't found. */
int runtime_cheat_dp(void) {
    const uintptr_t p=pawn();
    float dp=0;
    return p && safe_read(&dp,p+DP,4) ? (int)dp : -1;
}
