/* deadpool-port: the cheat finder, for working out where the game keeps a number it shows (DP
 * points, ammo). The in-game menu's Cheats tab > Cheat finder: "New search" lists every int in the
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
static uint32_t *last;       /* each one's raw value at the last search (int and float: for "changed by") */
static size_t found_count;
static unsigned char *snapshot; /* "Snapshot": the whole heap as it was, for a first "changed by" */
static size_t snapshot_size;
static int32_t delta;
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
static int next_step; /* 0 new, 1 next, 2 snapshot, 3 changed by */
static uintptr_t starts[MAX_RANGES], ends[MAX_RANGES];
static size_t range_count;
static void list_ranges(void) {
    size_t n=runtime_memory_cpu_ranges(starts,ends,MAX_RANGES,0);
    if (n>MAX_RANGES) n=MAX_RANGES;
    size_t more=runtime_memory_cpu_ranges(starts+n,ends+n,MAX_RANGES-n,1);
    n+=more<MAX_RANGES-n ? more : MAX_RANGES-n;
    uint64_t image_size=0;
    const uintptr_t image=runtime_probe_image(&image_size);
    if (image && n<MAX_RANGES) { starts[n]=image; ends[n]=image+image_size; ++n; }
    range_count=n;
}
/* A raw word read as a float that looks like a game number (not an int's bits). */
static int float_like(uint32_t raw) {
    float f; memcpy(&f,&raw,4);
    const float a=f<0 ? -f : f;
    return f==f && (raw==0 || (a>1e-4f && a<1e8f));
}
static int int_like(uint32_t raw) { const int32_t v=(int32_t)raw; return v>-100000 && v<10000000; }
/* delta's meaning: an amount, or with direction searches DELTA_DOWN / DELTA_UP / DELTA_SAME. */
enum { DELTA_DOWN=-2147483647-1, DELTA_UP=2147483647, DELTA_SAME=2147483646 };
static int direction(void) { return delta==DELTA_DOWN || delta==DELTA_UP || delta==DELTA_SAME; }
/* raw went from before to now by delta (or in its direction), as an int or as a float. */
static int moved_by(uint32_t before, uint32_t now, int kind) {
    if (direction()) {
        if (delta==DELTA_SAME) return before==now;
        if (kind==K_INT) {
            if (!int_like(before) || !int_like(now)) return 0;
            const int32_t d=(int32_t)(now-before);
            return delta==DELTA_UP ? d>0 : d<0;
        }
        float a, b; memcpy(&a,&before,4); memcpy(&b,&now,4);
        if (!float_like(before) || !float_like(now)) return 0;
        return delta==DELTA_UP ? b>a : b<a;
    }
    /* A game number (ammo, a count) is small: a float's bits stepping by one ulp aren't one
     * (the first ammo search ended on -50.49, a float that crept down by 1 twice). */
    if (kind==K_INT) return (int32_t)(now-before)==delta && int_like(before) && int_like(now);
    float a, b; memcpy(&a,&before,4); memcpy(&b,&now,4);
    const float d=b-a;
    return a==a && b==b && d>(float)delta-0.01f && d<(float)delta+0.01f;
}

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
    uint32_t raw=0; float f=0;
    safe_read(&raw,at,4); memcpy(&f,&raw,4);
    printf("Cheat finder:   %#llx (%s) = %d / %g",(unsigned long long)at,kind_names[tagged&3],(int32_t)raw,(double)f);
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
    static unsigned char chunk[CHUNK];
    list_ranges(); /* the heap and the image's data (globals: a profile or save object can be one) */
    const size_t n=range_count;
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
                if (kind>=0) { last[found_count]=(uint32_t)i; found[found_count++]=(at+q)|(uintptr_t)kind; ++kinds[kind]; }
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
        if (matches(found[i]&~(uintptr_t)3,(int)(found[i]&3))) {
            uint32_t raw=0; safe_read(&raw,found[i]&~(uintptr_t)3,4);
            last[kept]=raw; found[kept++]=found[i];
        }
    }
    found_count=kept;
    printf("Cheat finder: next search for %d: %zu left\n",want,found_count);
    return NULL;
}
/* Snapshot: the whole heap kept as it is now (about 3 GB of memory), to look for a value that changes
 * by a known amount when the shown number isn't stored as it is shown (DP points). */
static void *take_snapshot(void *arg) {
    (void)arg;
    list_ranges();
    size_t total=0;
    for (size_t r=0;r<range_count;++r) total+=ends[r]-starts[r];
    free(snapshot); snapshot=NULL;
    if (!(snapshot=malloc(total))) { printf("Cheat finder: no memory for a %zu MB snapshot\n",total>>20); return NULL; }
    snapshot_size=total;
    size_t at=0;
    for (size_t r=0;r<range_count;++r)
        for (uintptr_t a=starts[r];a<ends[r];a+=CHUNK) {
            const size_t m=ends[r]-a<CHUNK ? ends[r]-a : CHUNK;
            if (!safe_read(snapshot+at,a,m)) memset(snapshot+at,0,m);
            at+=m;
        }
    found_count=0;
    printf("Cheat finder: snapshot of %zu MB taken\n",total>>20);
    return NULL;
}
static void *changed_by(void *arg) {
    (void)arg;
    if (snapshot) { /* the first: against the snapshot */
        static unsigned char chunk[CHUNK];
        size_t at=0;
        found_count=0;
        for (size_t r=0;r<range_count;++r)
            for (uintptr_t a=starts[r];a<ends[r];a+=CHUNK) {
                const size_t m=ends[r]-a<CHUNK ? ends[r]-a : CHUNK;
                if (safe_read(chunk,a,m) && memcmp(chunk,snapshot+at,m))
                    for (size_t q=0;q+4<=m && found_count<MAX_FOUND;q+=4) {
                        uint32_t b, n; memcpy(&b,snapshot+at+q,4); memcpy(&n,chunk+q,4);
                        if (b==n) continue;
                        int kind;
                        if (direction()) kind=float_like(b) && float_like(n) ? (moved_by(b,n,K_FLOAT) ? K_FLOAT : -1)
                                                                             : (moved_by(b,n,K_INT) ? K_INT : -1);
                        else kind=moved_by(b,n,K_INT) ? K_INT : moved_by(b,n,K_FLOAT) ? K_FLOAT : -1;
                        if (kind>=0) { last[found_count]=n; found[found_count++]=(a+q)|(uintptr_t)kind; }
                    }
                at+=m;
            }
        free(snapshot); snapshot=NULL;
        printf("Cheat finder: %s since the snapshot: %zu found\n",direction() ? (delta==DELTA_UP ? "went up" : "went down") : "changed by",found_count);
        return NULL;
    }
    size_t kept=0;
    for (size_t i=0;i<found_count;++i) {
        const int kind=(int)(found[i]&3);
        uint32_t n;
        if (kind>K_FLOAT || !safe_read(&n,found[i]&~(uintptr_t)3,4) || !moved_by(last[i],n,kind)) continue;
        last[kept]=n; found[kept++]=found[i];
    }
    found_count=kept;
    if (direction()) printf("Cheat finder: %s: %zu left\n",delta==DELTA_UP ? "went up" : delta==DELTA_DOWN ? "went down" : "unchanged",found_count);
    else printf("Cheat finder: changed by %d: %zu left\n",delta,found_count);
    return NULL;
}
static void *run(void *arg) {
    if (next_step==1) next_search(arg); else if (next_step==2) take_snapshot(arg); else if (next_step==3) changed_by(arg); else first_search(arg);
    /* Each one described once the list is short; the image pointers and paths only when very short. */
    if (found_count && found_count<=40)
        for (size_t i=0;i<found_count;++i) describe(found[i]);
    fflush(stdout);
    searched=1;
    busy=0;
    return NULL;
}

/* 0 when started, -1 while a search runs. next: 0 a new search for value, 1 keep the earlier ones that
 * now hold value, 2 a snapshot (value unused), 3 keep those that changed by value since the snapshot or
 * the last search. */
int runtime_cheat_search(int32_t value, int next) {
    if (busy) return -1;
    if (!found && !(found=malloc(sizeof(*found)*MAX_FOUND))) return -1;
    if (!last && !(last=malloc(sizeof(*last)*MAX_FOUND))) return -1;
    if (next==1 && !searched) next=0;
    if (next==3 && !snapshot && !searched) return -1;
    if (next==3 && snapshot && value==DELTA_SAME) return -1; /* everything stayed the same: too many */
    if (next==3) delta=value; else want=value;
    next_step=next; busy=1;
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
/* A snapshot waits for its first "changed by". */
int runtime_cheat_has_snapshot(void) { return snapshot!=NULL; }
/* Direction searches, after a snapshot or a search: 1 went up, -1 went down, 0 unchanged. */
int runtime_cheat_direction(int which) {
    return runtime_cheat_search(which>0 ? DELTA_UP : which<0 ? DELTA_DOWN : DELTA_SAME,3);
}

/* Watch: which instructions write the first 4 addresses left (hardware write breakpoints DR0-DR3 on every
 * thread). For a number like ammo, the instruction that takes one off can then be patched for every
 * gun at once. "Stop watching" logs each instruction (image offset of the one after the write), which
 * address it wrote and how often. Windows only. */
#ifdef _WIN32
#include <tlhelp32.h>
enum { MAX_WRITERS=32, MAX_WATCH=4 };
static volatile uintptr_t watch_at;          /* the first watched, 0 when not watching */
static uintptr_t watch_addr[MAX_WATCH];
static int watch_n;
static volatile LONG writer_count;
static uintptr_t writer_rip[MAX_WRITERS];
static int writer_slot[MAX_WRITERS];
static volatile LONG writer_hits[MAX_WRITERS];
static PVOID watch_handler;
static LONG CALLBACK watch_fault(EXCEPTION_POINTERS *info) {
    const DWORD64 hit=info->ContextRecord->Dr6&0xf;
    if (info->ExceptionRecord->ExceptionCode!=EXCEPTION_SINGLE_STEP || !hit || !watch_at) return EXCEPTION_CONTINUE_SEARCH;
    const uintptr_t rip=(uintptr_t)info->ContextRecord->Rip;
    for (int slot=0;slot<MAX_WATCH;++slot) {
        if (!(hit&(1u<<slot))) continue;
        LONG n=writer_count;
        int i=0;
        for (;i<n;++i) if (writer_rip[i]==rip && writer_slot[i]==slot) break;
        if (i==n && n<MAX_WRITERS) { writer_rip[n]=rip; writer_slot[n]=slot; InterlockedIncrement(&writer_count); }
        if (i<MAX_WRITERS) InterlockedIncrement(&writer_hits[i]);
    }
    info->ContextRecord->Dr6=0;
    return EXCEPTION_CONTINUE_EXECUTION;
}
static int set_debug_registers(const uintptr_t *at, int n) {
    HANDLE snap=CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD,0);
    if (snap==INVALID_HANDLE_VALUE) return 0;
    THREADENTRY32 te; te.dwSize=sizeof(te);
    const DWORD pid=GetCurrentProcessId(), self=GetCurrentThreadId();
    int done=0;
    for (BOOL ok=Thread32First(snap,&te);ok;ok=Thread32Next(snap,&te)) {
        if (te.th32OwnerProcessID!=pid || te.th32ThreadID==self) continue;
        HANDLE t=OpenThread(THREAD_GET_CONTEXT|THREAD_SET_CONTEXT|THREAD_SUSPEND_RESUME,FALSE,te.th32ThreadID);
        if (!t) continue;
        if (SuspendThread(t)!=(DWORD)-1) {
            CONTEXT c; memset(&c,0,sizeof(c)); c.ContextFlags=CONTEXT_DEBUG_REGISTERS;
            if (GetThreadContext(t,&c)) {
                DWORD64 *dr[MAX_WATCH]={&c.Dr0,&c.Dr1,&c.Dr2,&c.Dr3};
                /* Each slot: L<i> (bit 2i), write only (RW=01), 4 bytes (LEN=11) at bits 16+4i; off: all clear. */
                c.Dr7&=~(DWORD64)0xffff00ff;
                for (int i=0;i<MAX_WATCH;++i) {
                    *dr[i]=i<n ? at[i] : 0;
                    if (i<n) c.Dr7|=(1ull<<(2*i))|(0xdull<<(16+4*i));
                }
                c.Dr6=0;
                done+=SetThreadContext(t,&c)!=0;
            }
            ResumeThread(t);
        }
        CloseHandle(t);
    }
    CloseHandle(snap);
    return done;
}
int runtime_cheat_watch(int on) {
    if (on) {
        if (busy || !searched || !found_count) return 0;
        writer_count=0;
        memset((void *)writer_hits,0,sizeof(writer_hits));
        if (!watch_handler) watch_handler=AddVectoredExceptionHandler(1,watch_fault);
        watch_n=found_count<MAX_WATCH ? (int)found_count : MAX_WATCH;
        for (int i=0;i<watch_n;++i) watch_addr[i]=found[i]&~(uintptr_t)3;
        watch_at=watch_addr[0];
        const int threads=set_debug_registers(watch_addr,watch_n);
        for (int i=0;i<watch_n;++i) printf("Cheat finder: watching writes to %#llx\n",(unsigned long long)watch_addr[i]);
        printf("Cheat finder: %d watched on %d threads\n",watch_n,threads);
    } else {
        set_debug_registers(NULL,0);
        uint64_t image_size=0;
        const uintptr_t image=runtime_probe_image(&image_size);
        printf("Cheat finder: writes to the %d watched: %ld instruction(s)\n",watch_n,(long)writer_count);
        for (LONG i=0;i<writer_count;++i) {
            const uintptr_t r=writer_rip[i];
            const unsigned long long a=(unsigned long long)watch_addr[writer_slot[i]];
            if (image && r>=image && r<image+image_size)
                printf("Cheat finder:   %#llx after image+0x%llx: %ld times\n",a,(unsigned long long)(r-image),(long)writer_hits[i]);
            else
                printf("Cheat finder:   %#llx after %#llx (outside the game): %ld times\n",a,(unsigned long long)r,(long)writer_hits[i]);
        }
        watch_at=0;
    }
    fflush(stdout);
    return 1;
}
int runtime_cheat_watching(void) { return watch_at!=0; }
#else
int runtime_cheat_watch(int on) { (void)on; printf("Cheat finder: watching needs Windows\n"); return 0; }
int runtime_cheat_watching(void) { return 0; }
#endif
