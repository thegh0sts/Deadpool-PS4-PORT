/* deadpool-port: the cheat finder, for working out where the game keeps a number it shows (DP
 * points, ammo). The in-game menu's General > Cheat finder: "New search" lists every int in the
 * game's memory equal to the value typed, "Next search" keeps those now equal to the new value,
 * "Set" writes a value to all of them. Each step is logged; with 16 or fewer left, each address is
 * logged with the image pointers before it (the object's vtable) and its offset from the player's
 * controller (runtime_mouse.c), so a cheat can find it again in every level.
 *
 * Searches run on their own thread (the whole heap is about 3 GB). */
#include "runtime.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#endif

size_t runtime_memory_cpu_ranges(uintptr_t *starts, uintptr_t *ends, size_t max, int gpu);
uintptr_t runtime_mouse_controller(void);

enum { MAX_RANGES=4096, CHUNK=1<<16, MAX_FOUND=1<<23 };
static int safe_read(void *to, uintptr_t from, size_t n);
/* Each address keeps its kind in the low bits it never needs (all are 4-aligned): 0 int32, 1 float,
 * 2 int64, 3 double (8-aligned ones). The last set didn't stick for DP points as an int32, so every
 * kind is searched. */
enum { K_INT, K_FLOAT, K_INT64, K_DOUBLE };
static uintptr_t *found;
static size_t found_count;
static volatile int busy, searched;
static int32_t want;
static int matches(uintptr_t at, int kind) {
    unsigned char b[8];
    const size_t n=kind>=K_INT64 ? 8 : 4;
    if (!safe_read(b,at,n)) return 0;
    if (kind==K_INT) { int32_t v; memcpy(&v,b,4); return v==want; }
    if (kind==K_FLOAT) { float v; memcpy(&v,b,4); return v==(float)want; }
    if (kind==K_INT64) { int64_t v; memcpy(&v,b,8); return v==(int64_t)want; }
    double v; memcpy(&v,b,8); return v==(double)want;
}
static const char *const kind_names[]={"int","float","int64","double"};
static int next_step;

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
static int safe_write(uintptr_t at, int32_t v) {
#ifdef _WIN32
    SIZE_T done=0;
    return WriteProcessMemory(GetCurrentProcess(),(LPVOID)at,&v,4,&done) && done==4;
#else
    if (!runtime_memory_writable((const void *)at,4)) return 0;
    memcpy((void *)at,&v,4);
    return 1;
#endif
}

static void describe(uintptr_t tagged) {
    const uintptr_t at=tagged&~(uintptr_t)3;
    uint64_t image_size=0;
    const uintptr_t image=runtime_probe_image(&image_size);
    printf("Cheat finder:   %#llx (%s)",(unsigned long long)at,kind_names[tagged&3]);
    const uintptr_t controller=runtime_mouse_controller();
    if (controller && at>=controller && at-controller<0x4000) printf("  = controller+0x%llx",(unsigned long long)(at-controller));
    printf("\n");
    static uint64_t back[0x800/8];
    const uintptr_t from=(at-0x800)&~(uintptr_t)7;
    if (image && safe_read(back,from,sizeof(back))) {
        int shown=0;
        for (int q=(int)(sizeof(back)/8)-1;q>=0 && shown<4;--q) {
            if (back[q]<image || back[q]>=image+image_size) continue;
            printf("Cheat finder:     -0x%llx: image+0x%llx\n",(unsigned long long)(at-(from+(uintptr_t)q*8)),
                   (unsigned long long)(back[q]-image));
            ++shown;
        }
    }
    /* Pointer paths from the controller: [controller+a] + b, two steps. */
    if (controller) {
        static uintptr_t l0[0x1000/8];
        int paths=0;
        if (safe_read(l0,controller,sizeof(l0)))
            for (unsigned a=0;a<sizeof(l0)/8 && paths<4;++a) {
                const uintptr_t p=l0[a];
                if (p && !(p&7) && at>=p && at-p<0x2000) {
                    printf("Cheat finder:     path [controller+0x%x] + 0x%llx\n",a*8,(unsigned long long)(at-p));
                    ++paths;
                }
            }
    }
}

static void *first_search(void *arg) {
    (void)arg;
    static uintptr_t starts[MAX_RANGES], ends[MAX_RANGES];
    static unsigned char chunk[CHUNK];
    size_t n=runtime_memory_cpu_ranges(starts,ends,MAX_RANGES,0);
    if (n>MAX_RANGES) n=MAX_RANGES;
    size_t more=runtime_memory_cpu_ranges(starts+n,ends+n,MAX_RANGES-n,1);
    n+=more<MAX_RANGES-n ? more : MAX_RANGES-n;
    /* The image's data too: globals (a profile or save object can be one). */
    uint64_t image_size=0;
    const uintptr_t image=runtime_probe_image(&image_size);
    if (image && n<MAX_RANGES) { starts[n]=image; ends[n]=image+image_size; ++n; }
    const float wf=(float)want; const int64_t wl=want; const double wd=want;
    found_count=0;
    size_t kinds[4]={0};
    for (size_t r=0;r<n && found_count<MAX_FOUND;++r)
        for (uintptr_t at=starts[r];at<ends[r] && found_count<MAX_FOUND;at+=CHUNK) {
            const size_t m=ends[r]-at<CHUNK ? ends[r]-at : CHUNK;
            if (!safe_read(chunk,at,m)) continue;
            for (size_t q=0;q+4<=m && found_count<MAX_FOUND;q+=4) {
                int32_t i; float f; memcpy(&i,chunk+q,4); memcpy(&f,chunk+q,4);
                int kind=-1;
                if (i==want) kind=K_INT;
                else if (f==wf) kind=K_FLOAT;
                else if (!(q&7) && q+8<=m) {
                    int64_t l; double d; memcpy(&l,chunk+q,8); memcpy(&d,chunk+q,8);
                    if (l==wl && want!=0) kind=K_INT64; else if (d==wd) kind=K_DOUBLE;
                }
                if (kind>=0) { found[found_count++]=(at+q)|(uintptr_t)kind; ++kinds[kind]; }
            }
        }
    printf("Cheat finder: new search for %d: %zu found (%zu int, %zu float, %zu int64, %zu double)%s\n",want,found_count,
           kinds[0],kinds[1],kinds[2],kinds[3],found_count==MAX_FOUND ? " (the list is full)" : "");
    return NULL;
}
static void *next_search(void *arg) {
    (void)arg;
    size_t kept=0;
    for (size_t i=0;i<found_count;++i) {
        if (matches(found[i]&~(uintptr_t)3,(int)(found[i]&3))) found[kept++]=found[i];
    }
    found_count=kept;
    printf("Cheat finder: next search for %d: %zu left\n",want,found_count);
    return NULL;
}
static void *run(void *arg) {
    if (next_step) next_search(arg); else first_search(arg);
    if (found_count && found_count<=16)
        for (size_t i=0;i<found_count;++i) describe(found[i]);
    fflush(stdout);
    searched=1;
    busy=0;
    return NULL;
}

/* 0 when started, -1 while a search runs. next: keep the earlier ones that now hold value. */
int runtime_cheat_search(int32_t value, int next) {
    if (busy) return -1;
    if (!found && !(found=malloc(sizeof(*found)*MAX_FOUND))) return -1;
    if (next && !searched) next=0;
    want=value; next_step=next; busy=1;
    pthread_t t;
    if (pthread_create(&t,NULL,run,NULL)) { busy=0; return -1; }
    pthread_detach(t);
    return 0;
}
int runtime_cheat_busy(void) { return busy; }
/* How many the last search left (-1 before any). */
long runtime_cheat_count(void) { return searched ? (long)found_count : -1; }
/* Writes value to every address left (only with 64 or fewer: a list that long is not one number yet). */
int runtime_cheat_set(int32_t value) {
    if (busy || !searched || !found_count || found_count>64) return 0;
    int done=0;
    for (size_t i=0;i<found_count;++i) {
        const uintptr_t at=found[i]&~(uintptr_t)3;
        switch (found[i]&3) {
        case K_INT: done+=safe_write(at,value); break;
        case K_FLOAT: { float f=(float)value; int32_t w; memcpy(&w,&f,4); done+=safe_write(at,w); break; }
        case K_INT64: { int64_t l=value; int32_t w[2]; memcpy(w,&l,8); done+=safe_write(at,w[0]) && safe_write(at+4,w[1]); break; }
        default: { double d=value; int32_t w[2]; memcpy(w,&d,8); done+=safe_write(at,w[0]) && safe_write(at+4,w[1]); break; }
        }
    }
    printf("Cheat finder: %d set to %d\n",done,value);
    fflush(stdout);
    return done;
}
