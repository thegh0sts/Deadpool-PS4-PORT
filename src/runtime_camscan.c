/* deadpool-port: a one-off diagnostic for mouse look. F10 in the game (keyboard and mouse on) turns
 * the camera itself through the right stick (right, left, right, left, then up and down) and
 * watches the game's heap for the values that follow it: the camera's yaw and pitch. The result
 * goes to the log ("Camera scan:" lines): each candidate's address, its values, its neighbours,
 * and pointer paths to it from the GameViewportClient the input hook sees (runtime_mouse.c), so
 * mouse look can find it again in every level. Hold nothing while it runs (about 8 s).
 *
 * Yaw as UE3 keeps it: an int (65536 a turn, often left unwrapped), or a float in degrees or
 * radians; both kinds are followed. */
#include "runtime.h"
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#endif

size_t runtime_memory_cpu_ranges(uintptr_t *starts, uintptr_t *ends, size_t max, int gpu);
void *runtime_mouse_viewport_client(void);
extern unsigned char *runtime_guest_image;

static volatile int turn_x, turn_y; /* -1, 0, 1: the stick the scan holds */
static volatile int running;

int runtime_camscan_stick(int *x, int *y) {
    if (!running) return 0;
    *x=turn_x; *y=turn_y;
    return 1;
}

static void sleep_ms(int ms) {
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    struct timespec t={ms/1000,(long)(ms%1000)*1000000L};
    nanosleep(&t,NULL);
#endif
}

enum { MAX_RANGES=4096, MAX_CANDIDATES=1<<20, CHUNK=1<<16 };
static uintptr_t starts[MAX_RANGES], ends[MAX_RANGES];
static size_t ranges;
typedef struct { uintptr_t at; int32_t i; float f; uint8_t kind; /* 1 int, 2 float */ } Candidate;
static Candidate *cands;
static size_t cand_count;

static int readable(uintptr_t at, size_t n) { return runtime_memory_writable((const void *)at,n); }
/* A read that fails instead of faulting: the game and the GPU side change protections all the time
 * (the last run died reading a page that went away between the check and the read). */
static int safe_read(void *to, uintptr_t from, size_t n) {
#ifdef _WIN32
    SIZE_T got=0;
    return ReadProcessMemory(GetCurrentProcess(),(LPCVOID)from,to,n,&got) && got==n;
#else
    if (!readable(from,n)) return 0;
    memcpy(to,(const void *)from,n);
    return 1;
#endif
}

/* The stick held for ms, then let go and left to settle. */
static void hold(int x, int y, int ms) {
    turn_x=x; turn_y=y; sleep_ms(ms);
    turn_x=turn_y=0; sleep_ms(350);
}

/* An int that moved by a turn's part in the stick's direction (sign), mod 65536 too. */
static int int_moved(int32_t before, int32_t after, int sign) {
    int64_t d=(int64_t)after-before;
    int64_t w=((d%65536)+65536)%65536;
    if (w>32768) w-=65536;
    if (sign>0) return (d>=300 && d<=40000) || (w>=300 && w<=30000);
    return (d<=-300 && d>=-40000) || (w<=-300 && w>=-30000);
}
static int float_moved(float before, float after, int sign) {
    if (!isfinite(before) || !isfinite(after)) return 0;
    float d=(after-before)*(float)sign;
    if (d>180.0f) d-=360.0f;
    if (d<-180.0f) d+=360.0f;
    return (d>=2.0f && d<=220.0f) || (d>=0.035f && d<=3.9f && fabsf(before)<7.0f && fabsf(after)<7.0f);
}

static void first_pass(int sign) {
    /* The whole heap before and after one turn: candidates. */
    size_t total=0;
    for (size_t r=0;r<ranges;++r) total+=ends[r]-starts[r];
    const size_t cap=(size_t)5<<30;
    if (total>cap) printf("Camera scan: %zu MB of heap, the first %zu MB are watched\n",total>>20,cap>>20);
    if (total>cap) total=cap;
    unsigned char *copy=malloc(total);
    if (!copy) { printf("Camera scan: no memory for a %zu MB copy\n",total>>20); return; }
    size_t at=0;
    for (size_t r=0;r<ranges && at<total;++r) {
        size_t n=ends[r]-starts[r];
        if (n>total-at) n=total-at;
        for (size_t o=0;o<n;o+=CHUNK) { /* by chunks: a range can be partly protected (the image's code) */
            const size_t m=n-o<CHUNK ? n-o : CHUNK;
            if (!safe_read(copy+at+o,starts[r]+o,m)) memset(copy+at+o,0,m);
        }
        at+=n;
    }
    printf("Camera scan: %zu MB copied, turning\n",total>>20);
    fflush(stdout);
    hold(sign,0,700);
    at=0;
    for (size_t r=0;r<ranges && at<total;++r) {
        size_t n=ends[r]-starts[r];
        if (n>total-at) n=total-at;
        static unsigned char chunk[CHUNK];
        int ok=0;
        for (size_t o=0;o+4<=n && cand_count<MAX_CANDIDATES;o+=4) {
            if (!(o%CHUNK)) {
                const size_t m=n-o<CHUNK ? n-o : CHUNK;
                ok=safe_read(chunk,starts[r]+o,m) && memcmp(copy+at+o,chunk,m)!=0; /* most of it never changed */
            }
            if (!ok) { o+=CHUNK-4; continue; }
            int32_t a, b; memcpy(&a,copy+at+o,4); memcpy(&b,chunk+o%CHUNK,4);
            if (a==b) continue;
            float fa, fb; memcpy(&fa,&a,4); memcpy(&fb,&b,4);
            uint8_t kind=int_moved(a,b,sign) ? 1 : float_moved(fa,fb,sign) ? 2 : 0;
            if (kind) cands[cand_count++]=(Candidate){starts[r]+o,b,fb,kind};
        }
        at+=n;
    }
    free(copy);
    printf("Camera scan: %zu MB watched, %zu candidates after the first turn\n",total>>20,cand_count);
    fflush(stdout);
}

/* Keep the candidates that moved with the stick (sign) or, with sign 0, held still. */
static void narrow(int sign, const char *what) {
    size_t kept=0;
    for (size_t c=0;c<cand_count;++c) {
        Candidate v=cands[c];
        int32_t now;
        if (!safe_read(&now,v.at,4)) continue;
        float fnow; memcpy(&fnow,&now,4);
        int ok=sign==0 ? now==v.i : v.kind==1 ? int_moved(v.i,now,sign) : float_moved(v.f,fnow,sign);
        if (ok) { v.i=now; v.f=fnow; cands[kept++]=v; }
    }
    cand_count=kept;
    printf("Camera scan: %zu candidates after %s\n",cand_count,what);
    fflush(stdout);
}

static void pointer_paths(uintptr_t target) {
    uintptr_t root=(uintptr_t)runtime_mouse_viewport_client();
    if (!root) { printf("Camera scan:   (no viewport client seen yet)\n"); return; }
    int found=0;
    enum { SPAN=0x800 };
    for (unsigned o1=0;o1<SPAN && found<6;o1+=8) {
        uintptr_t p1; if (!safe_read(&p1,root+o1,8)) break;
        if (target>=p1 && target-p1<0x2000) { printf("Camera scan:   path [vc+0x%x] + 0x%llx\n",o1,(unsigned long long)(target-p1)); ++found; }
        static uintptr_t l1[SPAN/8], l2[SPAN/8];
        if (!p1 || (p1&7) || !safe_read(l1,p1,SPAN)) continue;
        for (unsigned o2=0;o2<SPAN && found<6;o2+=8) {
            uintptr_t p2=l1[o2/8];
            if (target>=p2 && target-p2<0x2000) { printf("Camera scan:   path [[vc+0x%x]+0x%x] + 0x%llx\n",o1,o2,(unsigned long long)(target-p2)); ++found; }
            if (!p2 || (p2&7) || p2==p1 || !safe_read(l2,p2,SPAN)) continue;
            for (unsigned o3=0;o3<SPAN && found<6;o3+=8) {
                uintptr_t p3=l2[o3/8];
                if (target>=p3 && target-p3<0x2000) {
                    printf("Camera scan:   path [[[vc+0x%x]+0x%x]+0x%x] + 0x%llx\n",o1,o2,o3,(unsigned long long)(target-p3)); ++found;
                }
            }
        }
    }
    if (!found) printf("Camera scan:   no path from the viewport client within 3 steps\n");
}

static void *scan(void *arg) {
    (void)arg;
    printf("Camera scan: started (hold nothing)\n");
    fflush(stdout);
    /* The CPU-only heap first, then memory the GPU may share (the first scan found only 43 MB of the
     * former: the game's heap is mapped GPU-visible too). */
    ranges=runtime_memory_cpu_ranges(starts,ends,MAX_RANGES,0);
    if (ranges>MAX_RANGES) ranges=MAX_RANGES;
    const size_t cpu_only=ranges;
    size_t more=runtime_memory_cpu_ranges(starts+ranges,ends+ranges,MAX_RANGES-ranges,1);
    ranges+=more<MAX_RANGES-ranges ? more : MAX_RANGES-ranges;
    for (size_t r=0;r<ranges;++r)
        if (ends[r]-starts[r]>=(1u<<20))
            printf("Camera scan: range %#llx +%llu MB%s\n",(unsigned long long)starts[r],(unsigned long long)((ends[r]-starts[r])>>20),r<cpu_only ? "" : " (GPU-visible)");
    /* The image's own data too (globals). */
    if (runtime_guest_image && ranges<MAX_RANGES) {
        uint64_t size=0; uintptr_t image=runtime_probe_image(&size);
        if (image && size) { starts[ranges]=image; ends[ranges]=image+size; ++ranges; }
    }
    cands=malloc(sizeof(*cands)*MAX_CANDIDATES);
    cand_count=0;
    if (!cands) { running=0; return NULL; }
    sleep_ms(400);
    first_pass(1);
    hold(0,0,500); narrow(0,"holding still");
    hold(-1,0,700); narrow(-1,"turning left");
    hold(0,0,500); narrow(0,"holding still");
    hold(1,0,700); narrow(1,"turning right");
    hold(-1,0,700); narrow(-1,"turning left");
    hold(0,0,500); narrow(0,"holding still");
    printf("Camera scan: yaw candidates: %zu\n",cand_count);
    const size_t show=cand_count<24 ? cand_count : 24;
    for (size_t c=0;c<show;++c) {
        const Candidate v=cands[c];
        int32_t around[6]={0};
        safe_read(around,v.at-8,24);
        float faround[6]; memcpy(faround,around,sizeof(around));
        printf("Camera scan: #%zu at %#llx (%s) = %d / %g; around it: %d %d [%d] %d %d | %g %g [%g] %g %g\n",c,(unsigned long long)v.at,
               v.kind==1 ? "int" : "float",v.i,(double)v.f,around[0],around[1],around[2],around[3],around[4],
               (double)faround[0],(double)faround[1],(double)faround[2],(double)faround[3],(double)faround[4]);
    }
    /* Pitch: the same with the stick up and down, among the words beside each yaw candidate. */
    int32_t before[24][32]; uintptr_t base[24];
    for (size_t c=0;c<show;++c) {
        base[c]=cands[c].at-64;
        if (!safe_read(before[c],base[c],128)) memset(before[c],0,128);
    }
    hold(0,1,500);
    for (size_t c=0;c<show;++c) {
        int32_t after[32];
        if (!safe_read(after,base[c],128)) continue;
        for (int w=0;w<32;++w) if (after[w]!=before[c][w]) {
            float fb, fa; memcpy(&fb,&before[c][w],4); memcpy(&fa,&after[w],4);
            printf("Camera scan: #%zu stick down: word %+d changed %d -> %d (%g -> %g)\n",c,(w-16)*4,before[c][w],after[w],(double)fb,(double)fa);
        }
    }
    hold(0,-1,500);
    for (size_t c=0;c<show;++c) {
        printf("Camera scan: #%zu pointer paths:\n",c);
        pointer_paths(cands[c].at);
    }
    printf("Camera scan: done\n");
    fflush(stdout);
    free(cands); cands=NULL;
    running=0;
    return NULL;
}

void runtime_camscan_start(void) {
    if (running) return;
    running=1;
    pthread_t t;
    if (pthread_create(&t,NULL,scan,NULL)) { running=0; return; }
    pthread_detach(t);
}
