/* Field of view (bbport.ini fov=<percent>, the in-game menu and the launcher).
 *
 * ULocalPlayer::CalcSceneView builds the player's projection from the camera's FOV in degrees:
 *
 *   vmovss  0x80(%rsp),%xmm0      ; FOV
 *   vmulss  <pi/360>(%rip),%xmm0  ; half the angle, in radians (image+0x2dc4fb)
 *   vmovss  %xmm0,0x80(%rsp)      ; -> tan -> M00 = k/tan, M11 = (W/H)/tan
 *
 * The constant is shared with other code, so that one load is pointed at a float of the port's
 * own (a page after the image, within rel32 reach), written before the game starts: pi/360 times
 * the percentage. Changing the float later changes the view at the next frame; an aligned
 * 4-byte store is never seen half-written. Every camera on that path is scaled (gameplay, the
 * menu's; cutscenes with a constrained aspect ratio only when the screen is wider than 16:9,
 * where patches.py sends them down the same path). */
#include "runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const unsigned char signature[]={0xc5,0xfa,0x10,0x84,0x24,0x80,0x00,0x00,0x00, 0xc5,0xfa,0x59,0x05};
enum { KNOWN=0x2dc4f2, REL32=13, AFTER=4, AFTER_BYTES=9, FOV_MIN=50, FOV_MAX=150 };
static const unsigned char after[]={0xc5,0xfa,0x11,0x84,0x24,0x80,0x00,0x00,0x00};
static volatile float *value;  /* the port's copy of pi/360, scaled; NULL: not found */
static float original;
static volatile int percent=100;

static int match(const unsigned char *p) {
    return !memcmp(p,signature,sizeof(signature)) && !memcmp(p+REL32+AFTER,after,sizeof(after));
}

int runtime_fov_clamp(int p) { return p<FOV_MIN ? FOV_MIN : p>FOV_MAX ? FOV_MAX : p; }

/* After the patches, before the game runs (the image is still writable). page: 16 bytes the
 * port owns, within 2 GB of the image. */
void runtime_fov_init(unsigned char *image, uint64_t size, unsigned char *page) {
    unsigned char *found=NULL;
    int matches=0;
    const uint64_t need=sizeof(signature)+AFTER+sizeof(after);
    if (size>KNOWN+need && match(image+KNOWN)) { found=image+KNOWN; matches=1; }
    /* Another build: the code segment comes first in the image; search the first 64 MB. */
    for (uint64_t i=0; !found && size>need && i<size-need && i<(64u<<20); ++i)
        if (image[i]==signature[0] && match(image+i)) { if (!found) found=image+i; ++matches; }
    if (matches!=1) { printf("FOV: the camera's FOV load was not found (%d matches); the game's own FOV stays\n",matches); return; }
    int32_t rel;
    memcpy(&rel,found+REL32,4);
    unsigned char *next=found+REL32+4;
    const float *constant=(const float *)(next+rel);
    if ((const unsigned char *)constant<image || (const unsigned char *)constant>=image+size) {
        printf("FOV: the FOV constant is outside the image; the game's own FOV stays\n");
        return;
    }
    original=*constant;
    if (!(original>0.0087f && original<0.00875f)) { printf("FOV: unexpected constant %g; the game's own FOV stays\n",(double)original); return; }
    const int64_t distance=(int64_t)(page-next);
    if (distance>INT32_MAX || distance<INT32_MIN) { printf("FOV: the port's page is out of reach; the game's own FOV stays\n"); return; }
    value=(volatile float *)page;
    const char *e=getenv("BB_FOV");
    if (e && *e) percent=runtime_fov_clamp(atoi(e));
    *value=original*(float)percent/100.0f;
    rel=(int32_t)distance;
    memcpy(found+REL32,&rel,4);
    printf("FOV: camera FOV at image+0x%llx, %d%%\n",(unsigned long long)(found+9-image),percent);
}

/* The in-game menu: the game's FOV times percent/100, from the next frame. */
void runtime_fov_set(int p) {
    p=runtime_fov_clamp(p);
    if (!value || p==percent) return;
    percent=p;
    *value=original*(float)p/100.0f;
}
int runtime_fov_get(void) { return percent; }
