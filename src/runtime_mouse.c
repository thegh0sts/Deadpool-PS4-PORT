/* Mouse look with the keyboard and mouse: the mouse as the engine's own MouseX / MouseY axes.
 *
 * The PS4 build keeps UE3's PC mouse path (UPlayerInput's mouse smoothing, High Moon's
 * HmPlayerInput.MouseCameraSensitivityX/Y), but nothing on the console sends mouse input. Every
 * axis goes through UGameViewportClient::InputAxis (image+0x114cc0):
 *
 *   UBOOL InputAxis(this, FViewport*, INT ControllerId, FName Key, FLOAT Delta, FLOAT DeltaTime,
 *                   UBOOL bGamepad)                    ; rdi, rsi, edx, rcx, xmm0, xmm1, r8d
 *
 * which drops MouseX / MouseY while a flag of the engine says there is no mouse (the jne at
 * +0x114cfd, made a jmp here). Its entry jumps to hook() below: the first call of a frame (the pad
 * sends its axes every frame) also sends MouseX and MouseY with the mouse's movement since the
 * last frame, as Windows UE3 does, then the call goes on. The names are the engine's own globals
 * (image+0x26254c8 / +0x26254cc, set at start). runtime_pad.c leaves the right stick alone while
 * this runs; BB_MOUSE_LOOK=stick turns it off (the mouse as the right stick instead). */
#include "runtime.h"
#include "gpu/bbgpu.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif

enum { SITE=0x114cc0, PROLOGUE=17, MOUSE_CHECK=0x114cfd, NAME_MOUSE_X=0x26254c8, NAME_MOUSE_Y=0x26254cc };
static const unsigned char prologue[PROLOGUE]={0x55,0x48,0x89,0xe5,0x41,0x57,0x41,0x56,0x41,0x55,0x41,0x54,0x53,0x48,0x83,0xec,0x18};
/* After the prologue: the arguments kept (r8d, xmm1, xmm0, ecx, edx, rdi). */
static const unsigned char body[]={0x44,0x89,0x45,0xd4,0xc5,0xfa,0x11,0x4d,0xd0,0xc5,0xfa,0x11,0x45,0xcc,0x41,0x89,0xcc,0x89,0x55,0xc8,0x49,0x89,0xfd};
/* The no-mouse check: lea rax,[MouseX]; cmp [rax],r12d; mov eax,1; je (consumed). */
static const unsigned char check[]={0x75,0x25,0x48,0x8d,0x05};

typedef ABI uint32_t (*InputAxisFn)(void *self, void *viewport, int32_t controller, uint64_t key, float delta,
                                    float delta_time, int32_t gamepad);
static InputAxisFn original;
static unsigned char *image_base;
static volatile int installed;
static float scale=1.0f;
static int invert;

static uint64_t now_us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC,&t); return (uint64_t)t.tv_sec*1000000u+(uint64_t)t.tv_nsec/1000u; }

static ABI uint32_t hook(void *self, void *viewport, int32_t controller, uint64_t key, float delta, float delta_time,
                         int32_t gamepad) {
    static uint64_t last;
    static unsigned sent;
    if (gamepad && runtime_mouse_wanted()) {
        const uint64_t now=now_us();
        if (now-last>=2000) { /* once a frame: the pad's axes come together */
            last=now;
            float dx=0, dy=0;
            bbgpu_mouse_take_delta(&dx,&dy);
            if (dx!=0 || dy!=0) {
                uint32_t name_x, name_y;
                memcpy(&name_x,image_base+NAME_MOUSE_X,4);
                memcpy(&name_y,image_base+NAME_MOUSE_Y,4);
                if (name_x && name_y) {
                    original(self,viewport,controller,name_x,dx*scale,delta_time,0);
                    original(self,viewport,controller,name_y,(invert ? dy : -dy)*scale,delta_time,0);
                    if (sent++==0) printf("Mouse look: MouseX/MouseY sent to the game (names %u, %u)\n",name_x,name_y);
                }
            }
        }
    }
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
    if (size<NAME_MOUSE_Y+4 || memcmp(image+SITE,prologue,PROLOGUE) || memcmp(image+SITE+PROLOGUE,body,sizeof(body)) ||
        memcmp(image+MOUSE_CHECK,check,sizeof(check))) {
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
    image[MOUSE_CHECK]=0xeb; /* MouseX / MouseY are never dropped as "no mouse" */
    installed=1;
    printf("Mouse look: the mouse drives the engine's MouseX/MouseY (InputAxis at image+0x%x)\n",SITE);
}
