/* Mouse look with the keyboard and mouse, through the engine's own input.
 *
 * Every pad axis goes through UGameViewportClient::InputAxis (image+0x114cc0):
 *
 *   UBOOL InputAxis(this, FViewport*, INT ControllerId, FName Key, FLOAT Delta, FLOAT DeltaTime,
 *                   UBOOL bGamepad)                    ; rdi, rsi, edx, rcx, xmm0, xmm1, r8d
 *
 * Its entry jumps to hook() below. The game's cooked input settings bind no MouseX / MouseY (they
 * were tried: the engine took them and nothing turned), so the mouse goes in as the right stick's
 * own axes, XboxTypeS_RightX / RightY (the engine's name globals at image+0x2625680 / +0x2625684),
 * but by distance, not as a push: each frame's pixels / DeltaTime, so the camera turns as far as
 * the mouse moved however fast, with no cap at a full push (the value is not clamped to 1). It is
 * added to the pad's own value; a frame without a right-stick call gets one of its own.
 * runtime_pad.c leaves the right stick alone while this runs; BB_MOUSE_LOOK=stick turns it off
 * (the mouse as a pushed stick instead). */
#include "runtime.h"
#include "gpu/bbgpu.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif

enum { SITE=0x114cc0, PROLOGUE=17, NAME_RIGHT_X=0x2625680, NAME_RIGHT_Y=0x2625684 };
static const unsigned char prologue[PROLOGUE]={0x55,0x48,0x89,0xe5,0x41,0x57,0x41,0x56,0x41,0x55,0x41,0x54,0x53,0x48,0x83,0xec,0x18};
/* After the prologue: the arguments kept (r8d, xmm1, xmm0, ecx, edx, rdi). */
static const unsigned char body[]={0x44,0x89,0x45,0xd4,0xc5,0xfa,0x11,0x4d,0xd0,0xc5,0xfa,0x11,0x45,0xcc,0x41,0x89,0xcc,0x89,0x55,0xc8,0x49,0x89,0xfd};

typedef ABI uint32_t (*InputAxisFn)(void *self, void *viewport, int32_t controller, uint64_t key, float delta,
                                    float delta_time, int32_t gamepad);
static InputAxisFn original;
static unsigned char *image_base;
static void *volatile viewport_client; /* the last InputAxis this (runtime_camscan.c) */
void *runtime_mouse_viewport_client(void) { return viewport_client; }
static volatile int installed;
static float scale=1.0f;
static int invert;

static uint64_t now_us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC,&t); return (uint64_t)t.tv_sec*1000000u+(uint64_t)t.tv_nsec/1000u; }

/* The camera's rotation: the camera scan (runtime_camscan.c, F10) found the int (pitch, yaw, roll) it
 * follows at +0x1b8 of an object whose vtable is image+0x1ff9dd0 (the player's controller, it seems).
 * A thread looks for that object in the game's memory whenever it is not known (a new level), and
 * the mouse then adds to it directly: real mouse look, no stick curve. */
enum { CONTROLLER_VTABLE=0x1ff9dd0, ROTATION=0x1b8 };
size_t runtime_memory_cpu_ranges(uintptr_t *starts, uintptr_t *ends, size_t max, int gpu);
static volatile uintptr_t controller; /* the object; 0 while looking */
uintptr_t runtime_mouse_controller(void) { return controller; } /* the cheat finder logs offsets from it */
static volatile int looking;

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
static int plausible(uintptr_t object) {
    uint64_t v; int32_t r[3];
    if (!safe_read(&v,object,8) || v!=(uint64_t)(uintptr_t)(image_base+CONTROLLER_VTABLE)) return 0;
    if (!safe_read(r,object+ROTATION,12)) return 0;
    (void)r; /* the pitch can be kept 0..65535 (looking down: near 65535): only the vtable says */
    return 1;
}
/* The objects like it: an earlier one (the main menu's) can outlive a level load, so the one in use
 * is told apart by watching: while unconfirmed the mouse goes in as the right stick, and the object
 * whose yaw follows it is the one. A map loading (runtime_fps.c) starts over. */
enum { MAX_CANDS=8 };
static pthread_mutex_t cand_lock=PTHREAD_MUTEX_INITIALIZER;
static uintptr_t cands[MAX_CANDS];
static int32_t cand_yaw[MAX_CANDS];
static int cand_count;
static volatile int generation; /* bumped by a map load */

static int add_found(uintptr_t *found, int count, uintptr_t object) {
    for (int i=0;i<count;++i) if (found[i]==object) return count;
    if (count<MAX_CANDS) found[count++]=object;
    return count;
}
/* Cheap first: the scan's pointer paths all ended [X + 0x2e0] -> the object, X two steps from the
 * viewport client (the InputAxis this). */
static int via_viewport_client(uintptr_t *found, int count) {
    const uintptr_t vc=(uintptr_t)viewport_client;
    enum { SPAN=0x800, LAST=0x2e0 };
    static uintptr_t l0[SPAN/8], l1[SPAN/8];
    if (!vc || !safe_read(l0,vc,SPAN)) return count;
    for (unsigned a=0;a<SPAN/8;++a) {
        const uintptr_t p1=l0[a];
        if (!p1 || (p1&7) || !safe_read(l1,p1,SPAN)) continue;
        for (unsigned b=0;b<SPAN/8;++b) {
            const uintptr_t p2=l1[b];
            uintptr_t object;
            if (!p2 || (p2&7) || !safe_read(&object,p2+LAST,8) || !object || (object&7)) continue;
            if (plausible(object)) count=add_found(found,count,object);
        }
    }
    return count;
}
static int whole_heap(uintptr_t *found, int count) {
    enum { MAX_RANGES=4096, CHUNK=1<<16 };
    static uintptr_t starts[MAX_RANGES], ends[MAX_RANGES];
    static uint64_t chunk[CHUNK/8];
    const uint64_t want=(uint64_t)(uintptr_t)(image_base+CONTROLLER_VTABLE);
    size_t n=runtime_memory_cpu_ranges(starts,ends,MAX_RANGES,0);
    if (n>MAX_RANGES) n=MAX_RANGES;
    size_t more=runtime_memory_cpu_ranges(starts+n,ends+n,MAX_RANGES-n,1);
    n+=more<MAX_RANGES-n ? more : MAX_RANGES-n;
    for (size_t r=0;r<n;++r)
        for (uintptr_t at=starts[r];at<ends[r];at+=CHUNK) {
            const size_t m=ends[r]-at<CHUNK ? ends[r]-at : CHUNK;
            if (!safe_read(chunk,at,m)) continue;
            for (size_t q=0;q<m/8;++q)
                if (chunk[q]==want && plausible(at+q*8)) count=add_found(found,count,at+q*8);
        }
    return count;
}
static volatile uint64_t last_full; /* the last whole-heap search; a menu <-> gameplay switch resets it */
static volatile uint64_t level_at;  /* when the level changed: searched every second for 20 s after */
static uintptr_t before[MAX_CANDS*2]; /* the objects there before the level changed */
static int before_count;
static void *look_for_controller(void *arg) {
    (void)arg;
    const int gen=generation;
    uintptr_t found[MAX_CANDS];
    int count=via_viewport_client(found,0);
    const int fresh=level_at && now_us()-level_at<20000000;
    if (!count && (!last_full || now_us()-last_full>(fresh ? 1000000u : 15000000u))) { /* the whole heap: every 15 s, every second just after a level change */
        last_full=now_us();
        count=whole_heap(found,count);
        printf("Mouse look: the whole heap searched (%.1f s): %d found\n",(double)(now_us()-last_full)/1e6,count);
    }
    (void)gen; /* the menu's object may be among them: confirm() tells */
    pthread_mutex_lock(&cand_lock);
    {
        for (int i=0;i<count;++i) {
            int known=0;
            for (int j=0;j<cand_count;++j) if (cands[j]==found[i]) known=1;
            if (!known && cand_count<MAX_CANDS) { cands[cand_count]=found[i]; safe_read(&cand_yaw[cand_count],found[i]+ROTATION+4,4); ++cand_count; }
        }
    }
    const int total=cand_count;
    /* Exactly one object that wasn't there before the level changed: the level's own, taken at once. */
    if (!controller && level_at) {
        uintptr_t added=0; int news=0;
        for (int i=0;i<cand_count;++i) {
            int old=0;
            for (int j=0;j<before_count;++j) if (before[j]==cands[i]) old=1;
            if (!old) { added=cands[i]; ++news; }
        }
        if (news==1 && plausible(added)) {
            controller=added;
            printf("Mouse look: the camera's rotation at %#llx (new with the level): it is turned directly now\n",(unsigned long long)(added+ROTATION));
        }
    }
    pthread_mutex_unlock(&cand_lock);
    static int reported;
    if (count && reported++<8) printf("Mouse look: %d object(s) like the player's controller (%d new); the one that follows the mouse is taken\n",total,count);
    else if (!count && reported++<8) printf("Mouse look: no object like the player's controller found yet\n");
    fflush(stdout);
    looking=0;
    return NULL;
}
void runtime_mouse_level_changed(void) {
    runtime_camscan_forget();
    pthread_mutex_lock(&cand_lock);
    ++generation;
    before_count=0;
    for (int i=0;i<cand_count && before_count<MAX_CANDS*2;++i) before[before_count++]=cands[i];
    if (controller && before_count<MAX_CANDS*2) before[before_count++]=controller;
    level_at=now_us();
    cand_count=0;
    last_full=0; /* the whole heap at the next try */
    controller=0;
    pthread_mutex_unlock(&cand_lock);
}
/* Called each frame: the camera's yaw (pitch before it), or 0 while it is looked for. */
static uintptr_t camera_yaw(void) {
    static uint64_t last_try;
    const uintptr_t c=controller;
    if (c && plausible(c)) return c+ROTATION+4;
    controller=0;
    const uint64_t now=now_us();
    const uint64_t wait=level_at && now-level_at<20000000 ? 500000 : 2000000; /* every 2 s, 0.5 s just after a level change */
    if (!looking && now-last_try>wait) {
        last_try=now;
        looking=1;
        pthread_t t;
        if (pthread_create(&t,NULL,look_for_controller,NULL)) looking=0; else pthread_detach(t);
    }
    return 0;
}
/* The player's controller for the cheats (runtime_cheats.c), looked for as for mouse look. */
uintptr_t runtime_player_controller(void) { return camera_yaw() ? controller : 0; }
/* While unconfirmed, each frame: the candidates' yaws against the mouse sent as the stick (sign of the
 * frames before). The one alone that moved with it is the camera's. */
static void confirm(int sign) {
    pthread_mutex_lock(&cand_lock);
    int moved=-1, others=0;
    for (int i=0;i<cand_count;++i) {
        int32_t y;
        if (!safe_read(&y,cands[i]+ROTATION+4,4)) continue;
        const int32_t d=y-cand_yaw[i];
        cand_yaw[i]=y;
        if (sign && d!=0 && (d>0)==(sign>0) && d>-8000 && d<8000) { if (moved<0) moved=i; else others=1; }
    }
    static int noted;
    if (sign && cand_count && (moved<0 || others) && noted++<6)
        printf("Mouse look: %d candidate(s), %s moved with the mouse\n",cand_count,moved<0 ? "none" : "more than one");
    if (moved>=0 && !others && plausible(cands[moved])) {
        controller=cands[moved];
        printf("Mouse look: the camera's rotation at %#llx follows the mouse: it is turned directly now\n",(unsigned long long)(cands[moved]+ROTATION));
        fflush(stdout);
    }
    pthread_mutex_unlock(&cand_lock);
}

static float pending_x, pending_y; /* this frame's mouse, in stick units */
static int seen_x, seen_y;         /* the pad sent its own right-stick axis this frame */

static ABI uint32_t hook(void *self, void *viewport, int32_t controller, uint64_t key, float delta, float delta_time,
                         int32_t gamepad) {
    static uint64_t last;
    static unsigned sent;
    viewport_client=self;
    if (!gamepad || !runtime_mouse_wanted()) return original(self,viewport,controller,key,delta,delta_time,gamepad);
    uint32_t right_x, right_y;
    memcpy(&right_x,image_base+NAME_RIGHT_X,4);
    memcpy(&right_y,image_base+NAME_RIGHT_Y,4);
    const uint64_t now=now_us();
    uintptr_t steer=runtime_camscan_steer();
    if (!steer && now-last>=2000) steer=camera_yaw();
    if (steer && now-last>=2000) {
        /* The yaw the camera follows: the mouse turns it directly. */
        last=now;
        float dx=0, dy=0;
        bbgpu_mouse_take_delta(&dx,&dy);
        int32_t rot[3];
        if (!safe_read(rot,steer-4,12)) {
            runtime_camscan_forget(); /* not a rotation any more */
            controller=0;
        } else if (dx!=0 || dy!=0) {
            const float units=27.0f*scale;       /* 0.15 degree a pixel at 100% */
            rot[1]+=(int32_t)lrintf(dx*units);
            /* The pitch as a signed angle (it may be kept 0..65535), held within +-77 degrees, written
             * back the way it was kept. */
            int32_t pitch=rot[0]&0xffff;
            if (pitch>32767) pitch-=65536;
            pitch+=(int32_t)lrintf((invert ? dy : -dy)*units);
            if (pitch>14000) pitch=14000;
            if (pitch<-14000) pitch=-14000;
            rot[0]=rot[0]>32767 && pitch<0 ? pitch+65536 : pitch;
            memcpy((void *)(steer-4),rot,8);
        }
    } else if (!steer && now-last>=2000) { /* a new frame: the pad's axes come together */
        last=now;
        /* Last frame's mouse the pad gave no right-stick call to carry: its own call. */
        if (!seen_x && pending_x!=0) original(self,viewport,controller,right_x,pending_x,delta_time,1);
        if (!seen_y && pending_y!=0) original(self,viewport,controller,right_y,pending_y,delta_time,1);
        seen_x=seen_y=0;
        float dx=0, dy=0;
        bbgpu_mouse_take_delta(&dx,&dy);
        /* Pixels per second over 1600 is a full push (100%); as a distance this frame. */
        const float dt=delta_time>0.001f ? delta_time : 0.001f, k=scale/1600.0f/dt;
        static int last_sign;
        if (!controller) confirm(last_sign); /* the frames before sent last_sign as the stick */
        last_sign=dx>0 ? 1 : dx<0 ? -1 : 0;
        pending_x=dx*k;
        pending_y=(invert ? -dy : dy)*k; /* the game's RightY: positive looks down (tested) */
        if ((dx!=0 || dy!=0) && sent++==0) printf("Mouse look: the mouse sent as the right stick's axes (names %u, %u)\n",right_x,right_y);
    }
    if (right_x && key==right_x) { seen_x=1; delta+=pending_x; pending_x=0; }
    else if (right_y && key==right_y) { seen_y=1; delta+=pending_y; pending_y=0; }
    return original(self,viewport,controller,key,delta,delta_time,gamepad);
}

int runtime_mouse_native(void) { return installed; }

void runtime_mouse_config(int sensitivity, int invert_y) {
    scale=(float)sensitivity/100.0f;
    invert=invert_y;
}

static unsigned char *exec_page(size_t n) {
#ifdef _WIN32
    return VirtualAlloc(NULL,n,MEM_RESERVE|MEM_COMMIT,PAGE_EXECUTE_READWRITE);
#else
    void *p=mmap(NULL,n,PROT_READ|PROT_WRITE|PROT_EXEC,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    return p==MAP_FAILED ? NULL : p;
#endif
}

static void absolute_jmp(unsigned char *at, const void *to) {
    at[0]=0xff; at[1]=0x25; memset(at+2,0,4); /* jmp [rip+0] */
    const uint64_t a=(uint64_t)(uintptr_t)to;
    memcpy(at+6,&a,8);
}

/* After the patches, before the game runs (the image is still writable). */
void runtime_mouse_init(unsigned char *image, uint64_t size) {
    const char *e=getenv("BB_MOUSE_LOOK");
    if (e && !strcmp(e,"stick")) { printf("Mouse look: as the right stick (BB_MOUSE_LOOK=stick)\n"); return; }
    if (size<NAME_RIGHT_Y+4 || memcmp(image+SITE,prologue,PROLOGUE) || memcmp(image+SITE+PROLOGUE,body,sizeof(body))) {
        printf("Mouse look: UGameViewportClient::InputAxis not found; the mouse is the right stick\n");
        return;
    }
    unsigned char *page=exec_page(4096);
    if (!page) { printf("Mouse look: no memory for the hook; the mouse is the right stick\n"); return; }
    /* The original: its prologue, then on at the instruction after it. */
    memcpy(page,image+SITE,PROLOGUE);
    absolute_jmp(page+PROLOGUE,image+SITE+PROLOGUE);
    original=(InputAxisFn)(void *)page;
    image_base=image;
    absolute_jmp(image+SITE,(const void *)hook);
    memset(image+SITE+14,0x90,PROLOGUE-14);
    installed=1;
    printf("Mouse look: by distance, through InputAxis at image+0x%x\n",SITE);
}
