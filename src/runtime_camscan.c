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
static volatile uintptr_t steer_yaw; /* the yaw the camera follows (pitch before it), once found */
uintptr_t runtime_camscan_steer(void) { return steer_yaw; }
void runtime_camscan_forget(void) { if (steer_yaw) printf("Camera scan: the camera's yaw went away (a new level?): press F10 again\n"); steer_yaw=0; }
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

enum { MAX_RANGES=4096, MAX_CANDIDATES=1<<22, CHUNK=1<<16 };
static uintptr_t starts[MAX_RANGES], ends[MAX_RANGES];
static size_t ranges;
typedef struct { uintptr_t at; int32_t i; float f; uint8_t kind; /* 1 int, 2 float */ } Candidate;
static Candidate *cands;
static size_t cand_count;

/* A read that fails instead of faulting: the game and the GPU side change protections all the time
 * (the last run died reading a page that went away between the check and the read). */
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
            (void)fa; (void)fb;
            uint8_t kind=int_moved(a,b,sign) ? 1 : 0; /* the run with floats found only noise */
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

/* All 8-byte (pitch, yaw) pairs equal to the camera's, mod 65536: where the camera's rotation comes from. */
enum { MAX_SOURCES=64 };
static uintptr_t sources[MAX_SOURCES];
static size_t source_count;
static void find_sources(int32_t pitch, int32_t yaw, uintptr_t pov) {
    static unsigned char chunk[CHUNK+8];
    source_count=0;
    for (size_t r=0;r<ranges && source_count<MAX_SOURCES;++r) {
        for (uintptr_t at=starts[r];at<ends[r] && source_count<MAX_SOURCES;at+=CHUNK) {
            const size_t m=ends[r]-at<CHUNK+8 ? ends[r]-at : CHUNK+8;
            if (m<8 || !safe_read(chunk,at,m)) continue;
            for (size_t o=0;o+8<=m && o<CHUNK;o+=4) {
                int32_t p, y; memcpy(&p,chunk+o,4); memcpy(&y,chunk+o+4,4);
                if (((p-pitch)&0xffff) || ((y-yaw)&0xffff)) continue;
                if (at+o+4==pov) continue;
                sources[source_count++]=at+o+4; /* the yaw's address */
                if (source_count==MAX_SOURCES) break;
            }
        }
    }
}

static int32_t read_int(uintptr_t at) { int32_t v=0; safe_read(&v,at,4); return v; }
static void write_int(uintptr_t at, int32_t v) {
#ifdef _WIN32
    SIZE_T done=0; WriteProcessMemory(GetCurrentProcess(),(LPVOID)at,&v,4,&done);
#else
    memcpy((void *)at,&v,4);
#endif
}

static void *scan(void *arg) {
    (void)arg;
    printf("Camera scan: started (hold nothing)\n");
    fflush(stdout);
    ranges=runtime_memory_cpu_ranges(starts,ends,MAX_RANGES,0);
    if (ranges>MAX_RANGES) ranges=MAX_RANGES;
    size_t more=runtime_memory_cpu_ranges(starts+ranges,ends+ranges,MAX_RANGES-ranges,1);
    ranges+=more<MAX_RANGES-ranges ? more : MAX_RANGES-ranges;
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
    /* The camera's view (the last run: Location, then Pitch, Yaw, Roll as ints, then the FOV):
     * a yaw candidate with a roll of 0 after it and an FOV of 20..170 after that. */
    size_t povs=0;
    uintptr_t pov[16];
    for (size_t c=0;c<cand_count && povs<16;++c) {
        int32_t w[3];
        if (!safe_read(w,cands[c].at-4,12)) continue;
        float fov; memcpy(&fov,&w[2],4);
        (void)fov;
        int32_t roll=read_int(cands[c].at+4); float f; int32_t fi=read_int(cands[c].at+8); memcpy(&f,&fi,4);
        if (roll==0 && f>=20.0f && f<=170.0f) pov[povs++]=cands[c].at;
    }
    printf("Camera scan: %zu yaw candidates, %zu look like the camera's view (yaw, roll 0, FOV)\n",cand_count,povs);
    for (size_t v=0;v<povs;++v) {
        const int32_t pitch=read_int(pov[v]-4), yaw=read_int(pov[v]);
        int32_t fi=read_int(pov[v]+8); float fov; memcpy(&fov,&fi,4);
        printf("Camera scan: view %zu at %#llx: pitch %d yaw %d FOV %g\n",v,(unsigned long long)pov[v],pitch,yaw,(double)fov);
    }
    if (!povs) { printf("Camera scan: done (no camera view found)\n"); fflush(stdout); free(cands); cands=NULL; running=0; return NULL; }
    /* Where the view's rotation comes from: the same (pitch, yaw) elsewhere; each one moved by an eighth
     * of a turn, and the view watched. */
    const int32_t pitch=read_int(pov[0]-4), yaw=read_int(pov[0]);
    find_sources(pitch,yaw,pov[0]);
    printf("Camera scan: %zu copies of the view's (pitch, yaw)\n",source_count);
    fflush(stdout);
    int steering=0;
    for (size_t i=0;i<source_count;++i) {
        const int32_t was=read_int(sources[i]), view_before=read_int(pov[0]);
        write_int(sources[i],was+8192);
        sleep_ms(300);
        const int32_t view_after=read_int(pov[0]), now=read_int(sources[i]);
        int32_t moved=(int32_t)(((view_after-view_before)%65536+65536)%65536); if (moved>32768) moved-=65536;
        const int steers=moved>4000 && moved<12000;
        printf("Camera scan: copy %zu at %#llx: view moved %d, the copy now %d%s\n",i,(unsigned long long)sources[i],moved,now-was,
               steers ? "  <- STEERS THE CAMERA" : "");
        if (steers) {
            ++steering;
            printf("Camera scan:   pitch beside it: %d (view %d)\n",read_int(sources[i]-4),read_int(pov[0]-4));
            pointer_paths(sources[i]);
            /* The object it is in: the qwords before it that point into the image (a vtable is one). */
            uint64_t image_size=0; const uintptr_t image=runtime_probe_image(&image_size);
            static uint64_t back[0x3000/8];
            const uintptr_t from=(sources[i]-0x3000)&~(uintptr_t)7;
            if (image && safe_read(back,from,sizeof(back))) {
                int shown=0;
                for (int q=(int)(sizeof(back)/8)-1;q>=0 && shown<24;--q) {
                    if (back[q]<image || back[q]>=image+image_size) continue;
                    const uintptr_t at=from+(uintptr_t)q*8;
                    printf("Camera scan:   -0x%llx: image+0x%llx\n",(unsigned long long)(sources[i]-at),(unsigned long long)(back[q]-image));
                    ++shown;
                }
            }
            write_int(sources[i],read_int(sources[i])-8192);
            sleep_ms(300);
            if (!steer_yaw) { steer_yaw=sources[i]; printf("Camera scan: mouse look now turns it directly (until the level changes)\n"); }
        } else if (now-was==8192) {
            write_int(sources[i],was); /* not it: put back */
        }
        fflush(stdout);
    }
    printf("Camera scan: done (%d steering the camera)\n",steering);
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
