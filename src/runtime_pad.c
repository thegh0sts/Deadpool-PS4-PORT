/* libScePad on SDL3 gamepads and the keyboard. SDL events are pumped by the window thread
 * (gpu/shim/window.cpp); here state is only sampled.
 *
 * Keyboard layout (also with a gamepad connected: both drive the game):
 *   WASD left stick, arrow keys right stick, Space Cross, LShift Circle,
 *   E Square, Q Triangle, 1 L1, 3 R1, R L2, F R2, Z L3, C R3,
 *   Enter Options, Tab left touchpad, Backspace right touchpad,
 *   IJKL d-pad (I up, K down, J left, L right).
 *
 * Stick neutral and travel (bbport 0.5, PR 71): SDL exposes no way to read a pad's calibration
 * and some clones report a biased neutral (a Switch-style pad was seen returning both sticks at a
 * constant ~ +/-16380) and use only part of SDL's -32768..32767 span. The neutral of each axis is
 * taken from a quiet window after the pad opens (SDL returns zero until the first report arrives,
 * so those samples are skipped) and subtracted when all four axes are biased; otherwise (a genuine
 * pad, perhaps opened with a stick held) the neutral is 0. A biased axis is scaled by its own
 * travel, refined by the largest push seen per direction. The stick is then converted as shadPS4
 * does, with an inner/outer dead zone (BB_PAD_DEADZONE, default 5; BB_PAD_DEADZONE_OUTER, default
 * 127). BB_PAD_CENTER=lx,ly,rx,ry overrides the neutral, BB_PAD_CENTER_CAL=0 disables the
 * measurement. SacredFire keeps one calibration per controller port (split screen). */
#define _GNU_SOURCE
#include "runtime.h"
#include "gpu/bbgpu.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include <math.h>
#include <SDL3/SDL.h>
#include <sys/stat.h>
#ifdef _WIN32
#define strcasestr SDL_strcasestr /* not in the MinGW C library */
#endif

#define ERR_INVALID_ARG ((int32_t)0x80920001)
#define ERR_INVALID_HANDLE ((int32_t)0x80920003)
#define ERR_ALREADY_OPENED ((int32_t)0x80920004)
#define ERR_NOT_INITIALIZED ((int32_t)0x80920005)
#define PAD_HANDLE 1

enum {
    BTN_L3=0x2, BTN_R3=0x4, BTN_OPTIONS=0x8, BTN_UP=0x10, BTN_RIGHT=0x20, BTN_DOWN=0x40, BTN_LEFT=0x80,
    BTN_L2=0x100, BTN_R2=0x200, BTN_L1=0x400, BTN_R1=0x800, BTN_TRIANGLE=0x1000, BTN_CIRCLE=0x2000,
    BTN_CROSS=0x4000, BTN_SQUARE=0x8000, BTN_TOUCHPAD=0x100000,
};
typedef struct { uint16_t x, y; uint8_t id, reserve[3]; } PadTouch;
typedef struct {
    uint32_t buttons;
    uint8_t left_x, left_y, right_x, right_y;
    uint8_t l2, r2, analog_padding[2];
    float orientation[4], acceleration[3], angular_velocity[3];
    uint8_t touch_count, touch_reserve[3];
    uint32_t touch_held_time;
    PadTouch touches[2];
    uint8_t connected, pad0[3];
    uint64_t timestamp;
    uint8_t extension[16];
    uint8_t connected_count, reserve[2], unique_length, unique[12];
} PadData;
typedef struct {
    float pixel_density; uint16_t resolution_x, resolution_y;
    uint8_t dead_zone_left, dead_zone_right, connection_type, connected_count;
    uint8_t connected, pad[3];
    int32_t device_class;
    uint8_t reserve[8];
} ControllerInfo;
_Static_assert(sizeof(PadData)==120,"OrbisPadData layout");
_Static_assert(sizeof(PadTouch)==8,"OrbisPadTouch layout");
_Static_assert(__builtin_offsetof(PadData,touches)==60,"OrbisPadData touch offset");
_Static_assert(__builtin_offsetof(PadData,timestamp)==80,"OrbisPadData timestamp offset");
_Static_assert(sizeof(ControllerInfo)==28,"OrbisPadControllerInformation layout");

static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;
static int initialized, opened, sdl_ready;
static SDL_Gamepad *gamepad;
/* SacredFire: ports 2..4 for split screen: the gamepad named in bbport.ini (port.N=), opened while
 * connected; the game sees user N logged in while the port has its gamepad. Port 1 is `gamepad`. */
#define PORTS 4
typedef struct { char want[64]; SDL_Gamepad *pad; int opened, present; } Port;
static Port ports[PORTS]; /* ports[0].want overrides BB_GAMEPAD for port 1 */
static unsigned pad_rescan_attempts; /* misses in a row looking for a bound controller (current_gamepad) */
static struct timespec config_mtime; static uint64_t config_checked;
static void load_ports(void) {
    const char *path=getenv("BB_CONFIG");
    FILE *f=path ? fopen(path,"r") : NULL;
    char fresh[PORTS][64]; memset(fresh,0,sizeof fresh);
    if (f) {
        char line[512];
        while (fgets(line,sizeof line,f)) {
            if (strncmp(line,"port.",5) || line[5]<'1' || line[5]>'4' || line[6]!='=') continue;
            char *v=line+7; v[strcspn(v,"\r\n")]=0;
            while (*v==' ' || *v=='\t') ++v;
            snprintf(fresh[line[5]-'1'],sizeof fresh[0],"%.63s",v);
        }
        fclose(f);
    }
    for (int p=0;p<PORTS;++p) {
        if (strcmp(fresh[p],ports[p].want)) {
            pad_rescan_attempts=0; /* a new binding is looked for afresh */
            snprintf(ports[p].want,sizeof ports[p].want,"%.63s",fresh[p]);
            if (p && ports[p].pad) { SDL_CloseGamepad(ports[p].pad); ports[p].pad=NULL; }
            if (p) printf("Runtime: controller port %d -> %s\n",p+1,fresh[p][0] ? fresh[p] : "(none)");
        }
    }
}
/* bbport.ini re-read when it changes (the in-game menu writes it); called under lock. */
static void refresh_ports(uint64_t now) {
    if (now-config_checked<1000000) return;
    config_checked=now;
    const char *path=getenv("BB_CONFIG");
    struct stat st;
    if (!path || stat(path,&st)) return;
#ifdef _WIN32
    /* No nanoseconds in the CRT's stat: the size tells two writes within a second apart. */
    if (st.st_mtime==config_mtime.tv_sec && (long)st.st_size==config_mtime.tv_nsec) return;
    config_mtime.tv_sec=st.st_mtime; config_mtime.tv_nsec=(long)st.st_size;
#else
    if (st.st_mtim.tv_sec==config_mtime.tv_sec && st.st_mtim.tv_nsec==config_mtime.tv_nsec) return;
    config_mtime=st.st_mtim;
#endif
    load_ports();
}
/* 1 when the gamepad id is claimed by a port other than `except` (ports 2..4 with a name). */
static int is_preferred(SDL_JoystickID id, const char *want);
static int claimed_by_other_port(SDL_JoystickID id, int except) {
    for (int p=1;p<PORTS;++p) if (p!=except && ports[p].want[0] && is_preferred(id,ports[p].want)) return 1;
    return 0;
}
/* Per-port stick calibration (the functions follow the axis helpers below). */
typedef struct PadCal {
    int have_center, started, quiet_count;
    int center[4], prev[4];
    int base[4];                       /* 0: normal pad; else |neutral| of a biased axis */
    int max[4][2];                     /* largest push seen per direction on a biased axis */
    uint64_t since;
} PadCal;
static PadCal cals[PORTS];             /* cals[0]: port 1 (`gamepad`), cals[p]: ports[p].pad */
static void cal_reset(PadCal *c);
/* The gamepad of port p (1..3), opened when its named controller is connected; NULL otherwise. */
static SDL_Gamepad *port_gamepad(int p) {
    Port *port=&ports[p];
    if (!port->want[0]) { if (port->pad) { SDL_CloseGamepad(port->pad); port->pad=NULL; } return NULL; }
    if (port->pad && !SDL_GamepadConnected(port->pad)) { SDL_CloseGamepad(port->pad); port->pad=NULL; }
    if (port->pad) return port->pad;
    int count=0;
    SDL_JoystickID *ids=SDL_GetGamepads(&count);
    for (int i=0; ids && i<count && !port->pad; ++i) {
        if (!is_preferred(ids[i],port->want)) continue;
        if (gamepad && SDL_GetGamepadID(gamepad)==ids[i]) continue; /* port 1 has it */
        if (claimed_by_other_port(ids[i],p)) continue;
        port->pad=SDL_OpenGamepad(ids[i]);
        if (port->pad) cal_reset(&cals[p]);
        if (port->pad) printf("Runtime: controller port %d: %s connected\n",p+1,SDL_GetGamepadName(port->pad));
    }
    SDL_free(ids);
    return port->pad;
}
/* Logins/logouts of users 2..4 follow their port's gamepad; called under lock once a second. */
/* Weak: tests/test_pad.c links this module without runtime_services.c. */
__attribute__((weak)) void runtime_services_user_change(int user, int login);
static void update_port_presence(void) {
    for (int p=1;p<PORTS;++p) {
        const int present=port_gamepad(p)!=NULL;
        if (present!=ports[p].present) { ports[p].present=present; if (runtime_services_user_change) runtime_services_user_change(p+1,present); }
    }
}
int runtime_pad_user_present(int user) {
    if (user==1) return 1;
    if (user<2 || user>PORTS) return 0;
    pthread_mutex_lock(&lock);
    const int present=ports[user-1].present;
    pthread_mutex_unlock(&lock);
    return present;
}
static size_t reads;
static uint8_t connected_count;

static uint64_t now_us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC,&t); return (uint64_t)t.tv_sec*1000000u+(uint64_t)t.tv_nsec/1000u; }
/* Per-port stick calibration (see the file header). */
#define PAD_CAL_QUIET 512              /* an axis is quiet when it moved no more than this */
#define PAD_CAL_QUIET_SAMPLES 8
#define PAD_CAL_TIMEOUT_US 3000000u    /* after this, an all-zero reading is accepted as the neutral */
#define PAD_CAL_BIAS 8192              /* |neutral| past this: a biased neutral and a reduced travel */
#define PAD_CAL_REFINE 90              /* % of the base travel a push must reach to count as the full scale */
static int cal_enabled=-1, pad_deadzone=-1, pad_deadzone_outer=-1, cal_manual, cal_manual_center[4];
static void cal_load(void) {
    static int loaded;
    if (loaded) return;
    loaded=1;
    const char *v=getenv("BB_PAD_CENTER_CAL"); cal_enabled=!(v && *v=='0');
    /* Inner/outer dead zone, as shadPS4's analog_deadzone: [inner, outer] maps linearly to the
     * full deflection, so an axis with a reduced travel (outer below 127) reaches full. */
    v=getenv("BB_PAD_DEADZONE"); pad_deadzone=v && *v ? atoi(v) : 5;
    if (pad_deadzone<0) pad_deadzone=0; else if (pad_deadzone>126) pad_deadzone=126;
    v=getenv("BB_PAD_DEADZONE_OUTER"); pad_deadzone_outer=v && *v ? atoi(v) : 127;
    if (pad_deadzone_outer<=pad_deadzone) pad_deadzone_outer=pad_deadzone<127 ? pad_deadzone+1 : 127;
    v=getenv("BB_PAD_CENTER");
    if (v && *v && sscanf(v,"%d,%d,%d,%d",&cal_manual_center[0],&cal_manual_center[1],
                          &cal_manual_center[2],&cal_manual_center[3])==4) {
        cal_manual=1;
        printf("Runtime: pad center (BB_PAD_CENTER): lx=%d ly=%d rx=%d ry=%d\n",
               cal_manual_center[0],cal_manual_center[1],cal_manual_center[2],cal_manual_center[3]);
    }
}
static void cal_set_base(PadCal *c) {
    int biased=0;
    for (int i=0;i<4;++i) {
        const int a=abs(c->center[i]);
        c->base[i]=a>=PAD_CAL_BIAS ? a : 0;   /* a biased axis spans one half of the int16 range */
        c->max[i][0]=c->max[i][1]=0;
        biased|=c->base[i]!=0;
    }
    if (biased)
        printf("Runtime: pad travel (biased neutral, per-axis scaling): lx=%d ly=%d rx=%d ry=%d\n",
               c->base[0]?c->base[0]:32768,c->base[1]?c->base[1]:32768,
               c->base[2]?c->base[2]:32768,c->base[3]?c->base[3]:32768);
}
/* Full-scale travel of one direction. A biased axis starts from its neutral's magnitude and is
 * refined by the largest push seen (once that push is close to the base travel). */
static int cal_travel(const PadCal *c,int axis,int dir) {
    const int base=c->base[axis] ? c->base[axis] : 32768;
    return c->base[axis] && c->max[axis][dir]*100>=base*PAD_CAL_REFINE ? c->max[axis][dir] : base;
}
/* A newly opened pad has its own neutral. */
static void cal_reset(PadCal *c) {
    cal_load();
    memset(c,0,sizeof *c);
    if (cal_manual) { memcpy(c->center,cal_manual_center,sizeof c->center); c->have_center=1; }
    else if (!cal_enabled) c->have_center=1;
    if (c->have_center) cal_set_base(c);
}
/* The value each axis holds while the sticks are untouched (SDL's pre-report zeros are skipped);
 * once it is known, the largest push seen per direction on a biased axis (see cal_travel). */
static void cal_sample(PadCal *c,const int16_t raw[4]) {
    if (c->have_center) {
        for (int i=0;i<4;++i) {
            if (!c->base[i]) continue;
            const int d=raw[i]-c->center[i], dir=d>=0, travel=dir ? d : -d;
            if (travel>c->max[i][dir]) c->max[i][dir]=travel;
        }
        return;
    }
    int allzero=1; for (int i=0;i<4;++i) if (raw[i]) allzero=0;
    int quiet=1; for (int i=0;i<4;++i) if (c->started && abs(raw[i]-c->prev[i])>PAD_CAL_QUIET) quiet=0;
    const uint64_t now=now_us();
    if (!c->started) { c->started=1; c->since=now; }
    if (allzero && now-c->since<PAD_CAL_TIMEOUT_US) quiet=0;
    if (quiet) {
        if (++c->quiet_count>=PAD_CAL_QUIET_SAMPLES) {
            /* Only the clone pattern (all four axes biased) is taken as the neutral: a genuine pad
             * opened with a stick held steady would otherwise keep that push as its neutral. */
            int biased=0;
            for (int i=0;i<4;++i) biased+=abs(raw[i])>=PAD_CAL_BIAS;
            for (int i=0;i<4;++i) c->center[i]=biased==4 ? raw[i] : 0;
            c->have_center=1;
            if (biased==4)
                printf("Runtime: pad neutral: lx=%d ly=%d rx=%d ry=%d\n",c->center[0],c->center[1],c->center[2],c->center[3]);
            else if (biased)
                printf("Runtime: pad neutral 0 (%d of 4 axes off-center at open: a stick held, not a biased pad)\n",biased);
            cal_set_base(c);
        }
    } else c->quiet_count=0;
    for (int i=0;i<4;++i) c->prev[i]=raw[i];
}
/* One stick axis in the PS4 0..255 scale: neutral subtracted, the axis' own travel read as
 * -128..127, then the inner/outer dead zone mapped to the full deflection, as shadPS4 does. */
static uint8_t stick_axis(const PadCal *c,int axis,int16_t raw) {
    const int d=raw-c->center[axis];
    const int travel=cal_travel(c,axis,d>=0 ? 1 : 0);
    int v=travel>0 ? (int)((long long)d*128/travel) : 0;
    if (v>127) v=127; else if (v<-128) v=-128;
    const int mag=abs(v);
    if (mag<=pad_deadzone || pad_deadzone>=pad_deadzone_outer) v=0;
    else {
        int scaled=(int)(128.0*(mag-pad_deadzone)/(float)(pad_deadzone_outer-pad_deadzone));
        if (scaled>128) scaled=128;
        v = v>=0 ? scaled : -scaled;
    }
    int x=v+128;
    return (uint8_t)(x<0 ? 0 : x>255 ? 255 : x);
}
static uint8_t trigger(int16_t v) { int x=v>>7; return (uint8_t)(x<0 ? 0 : x>255 ? 255 : x); }
static uint16_t touch_axis(float v, int max) {
    return (uint16_t)(v<=0.0f ? 0 : v>=1.0f ? max : (int)(v*max+0.5f));
}
static void touch_click(PadData *d, int right) {
    d->buttons|=BTN_TOUCHPAD;
    d->touch_count=1;
    d->touches[0]=(PadTouch){.x=right ? 1440 : 480,.y=471,.id=0};
}

/* BB_GAMEPAD (the launcher's controller choice): its SDL GUID, or part of its name. Issue #15:
 * wheels and other controllers connected for good came first. */
static const char *preferred_gamepad(void) {
    static const char *want; static int read;
    if (!read) { want=getenv("BB_GAMEPAD"); if (want && !*want) want=NULL; read=1; }
    return ports[0].want[0] ? ports[0].want : want;
}
static int is_preferred(SDL_JoystickID id, const char *want) {
    char guid[33];
    SDL_GUIDToString(SDL_GetGamepadGUIDForID(id),guid,sizeof guid);
    const char *name=SDL_GetGamepadNameForID(id);
    return !strcasecmp(guid,want) || (name && strcasestr(name,want));
}
/* Any button, trigger or stick input on a gamepad right now. */
static int gamepad_active(SDL_Gamepad *g) {
    for (int b=0;b<SDL_GAMEPAD_BUTTON_COUNT;++b) if (SDL_GetGamepadButton(g,(SDL_GamepadButton)b)) return 1;
    static const SDL_GamepadAxis axes[]={SDL_GAMEPAD_AXIS_LEFTX,SDL_GAMEPAD_AXIS_LEFTY,SDL_GAMEPAD_AXIS_RIGHTX,SDL_GAMEPAD_AXIS_RIGHTY};
    for (size_t a=0;a<sizeof(axes)/sizeof(*axes);++a) { int v=SDL_GetGamepadAxis(g,axes[a]); if (v>12000 || v<-12000) return 1; }
    return SDL_GetGamepadAxis(g,SDL_GAMEPAD_AXIS_LEFT_TRIGGER)>8000 || SDL_GetGamepadAxis(g,SDL_GAMEPAD_AXIS_RIGHT_TRIGGER)>8000;
}
/* deadpool-port: the input settings (bbport.ini, load_bindings). */
enum { DEVICE_AUTO, DEVICE_KEYBOARD, DEVICE_PLAYSTATION, DEVICE_XBOX };
static int keyboard_mouse_setting=1, device_setting=DEVICE_AUTO, vibration_setting=1, mouse_sensitivity=100, mouse_invert_y;
static int bindings_ready;
static void load_bindings(void);
/* deadpool-port: input_device=playstation / xbox: player 1 takes only that kind of controller. */
static int pad_type_is_xbox(SDL_GamepadType t) { return t==SDL_GAMEPAD_TYPE_XBOX360 || t==SDL_GAMEPAD_TYPE_XBOXONE; }
static int pad_type_is_playstation(SDL_GamepadType t) {
    return t==SDL_GAMEPAD_TYPE_PS3 || t==SDL_GAMEPAD_TYPE_PS4 || t==SDL_GAMEPAD_TYPE_PS5;
}
static int pad_allowed(SDL_JoystickID id) {
    const SDL_GamepadType t=SDL_GetGamepadTypeForID(id);
    return device_setting==DEVICE_PLAYSTATION ? pad_type_is_playstation(t) : device_setting==DEVICE_XBOX ? pad_type_is_xbox(t) :
           device_setting!=DEVICE_KEYBOARD;
}
/* The chosen gamepad, else the first while it is not connected (checked again every second, it
 * is taken as soon as it connects); the controller used last takes over (below); called under lock. */
static SDL_Gamepad *current_gamepad(void) {
    static int on_preferred; static uint64_t last_scan;
    if (!sdl_ready) sdl_ready = SDL_WasInit(SDL_INIT_GAMEPAD) ? 1 : SDL_InitSubSystem(SDL_INIT_GAMEPAD) ? 1 : -1;
    if (sdl_ready<0) return NULL;
    if (gamepad && !SDL_GamepadConnected(gamepad)) { SDL_CloseGamepad(gamepad); gamepad=NULL; }
    if (!bindings_ready) { load_bindings(); bindings_ready=1; }
    if (gamepad && !pad_allowed(SDL_GetGamepadID(gamepad))) { SDL_CloseGamepad(gamepad); gamepad=NULL; }
    const uint64_t now=now_us();
    refresh_ports(now);
    const char *want=preferred_gamepad();
    /* SacredFire: in a container SDL gets no hot-plug notification (no udev), and the Steam Deck
     * sometimes shows a controller connected after launch only to a fresh enumeration. While the
     * chosen gamepad is missing, port 1 has no pad at all or a named port 2..4 is unfulfilled, the
     * gamepad subsystem is restarted every 5 s, which enumerates devices afresh (open handles are
     * dropped and reopened by the scans below); the in-game menu's "Rescan controllers" button does
     * it at once. */
    static uint64_t last_reinit; static unsigned reinits;
#define attempts pad_rescan_attempts
    /* Only ports with a controller bound to them are looked for (ports 2..4 without one are not
     * in use); port 1 always is, so it is looked for while it has no pad at all. After
     * PAD_RESCAN_ATTEMPTS misses in a row the bound controller counts as disconnected and the
     * rescans stop until the button, a binding change or a connected pad starts them again. */
    enum { PAD_RESCAN_ATTEMPTS=6 };
    int port_missing=0;
    for (int p=1;p<PORTS;++p) if (ports[p].want[0] && !ports[p].pad) port_missing=1;
    const int requested=bbgpu_pad_rescan_take();
    if (requested) attempts=0;
    const int rescan_due=now-last_reinit>5000000 && attempts<PAD_RESCAN_ATTEMPTS;
    if (!gamepad || requested || (port_missing && rescan_due) || (want && !on_preferred && now-last_scan>1000000)) {
        last_scan=now;
        int count=0, pick=-1;
        SDL_JoystickID *ids=SDL_GetGamepads(&count);
        for (int i=0; want && ids && i<count && pick<0; ++i) if (is_preferred(ids[i],want) && pad_allowed(ids[i]) && !claimed_by_other_port(ids[i],0)) pick=i;
        if (requested || (((want ? pick<0 : count==0) || port_missing) && rescan_due)) { /* the plain scan found nothing usable */
            last_reinit=now;
            SDL_free(ids); ids=NULL;
            if (gamepad) { SDL_CloseGamepad(gamepad); gamepad=NULL; }
            SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
            if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) { sdl_ready=-1; return NULL; }
            ids=SDL_GetGamepads(&count);
            if (requested) printf("Runtime: controllers re-enumerated on request: %d found\n",count);
            else if (reinits++<3) printf("Runtime: %s; devices re-enumerated: %d found\n",want && pick<0 ? "chosen gamepad not seen" : "no gamepad or a port's controller missing",count);
            for (int i=0; want && ids && i<count && pick<0; ++i) if (is_preferred(ids[i],want) && pad_allowed(ids[i])) pick=i;
            /* Found what was missing: attempts start over; else one more miss, the last one reported. */
            int still_missing=(want ? pick<0 : count==0);
            for (int p=1;p<PORTS && !still_missing;++p) if (ports[p].want[0] && !ports[p].pad) {
                still_missing=1;
                for (int i=0; ids && i<count; ++i) if (is_preferred(ids[i],ports[p].want)) still_missing=0;
            }
            if (!still_missing) attempts=0;
            else if (++attempts==PAD_RESCAN_ATTEMPTS)
                printf("Runtime: a bound controller was not found in %d rescans: treated as disconnected (the in-game menu's Rescan controllers tries again)\n",PAD_RESCAN_ATTEMPTS);
        }
        if (pick<0 && !gamepad && ids) for (int i=0;i<count && pick<0;++i) if (pad_allowed(ids[i]) && !claimed_by_other_port(ids[i],0)) pick=i;
        if (pick>=0 && (!gamepad || SDL_GetGamepadID(gamepad)!=ids[pick])) {
            if (gamepad) SDL_CloseGamepad(gamepad);
            gamepad=SDL_OpenGamepad(ids[pick]);
            cal_reset(&cals[0]); /* a new pad has its own neutral */
            on_preferred=want && gamepad && is_preferred(ids[pick],want);
            if (gamepad) {
                ++connected_count;
                printf("Runtime: gamepad connected: %s%s\n",SDL_GetGamepadName(gamepad),
                       !want ? "" : on_preferred ? " (the chosen one)" : " (the chosen one is not connected)");
            }
        }
        SDL_free(ids);
    }
    /* SacredFire: the controller touched last is the active one. Every other connected gamepad is
     * kept open and polled ten times a second; one that produces input while the active one is idle
     * takes over (and ends the search for the BB_GAMEPAD choice). Pick up any pad and press a button. */
    static uint64_t last_switch_scan;
    if (now-last_switch_scan>100000) {
        last_switch_scan=now;
        static SDL_Gamepad *others[8]; static int other_count;
        int count=0;
        SDL_JoystickID *ids=SDL_GetGamepads(&count);
        for (int i=0;i<other_count;++i) if (others[i] && !SDL_GamepadConnected(others[i])) { others[i]=NULL; }
        for (int i=0; ids && i<count; ++i) {
            if (gamepad && SDL_GetGamepadID(gamepad)==ids[i]) continue;
            if (claimed_by_other_port(ids[i],0) || !pad_allowed(ids[i])) continue;
            int known=0;
            for (int j=0;j<other_count;++j) if (others[j] && SDL_GetGamepadID(others[j])==ids[i]) known=1;
            if (!known) {
                int slot=-1;
                for (int j=0;j<other_count;++j) if (!others[j]) { slot=j; break; }
                if (slot<0 && other_count<8) slot=other_count++;
                if (slot>=0) others[slot]=SDL_OpenGamepad(ids[i]);
            }
        }
        SDL_free(ids);
        if (gamepad && !gamepad_active(gamepad)) {
            for (int j=0;j<other_count;++j) {
                if (!others[j] || !gamepad_active(others[j])) continue;
                SDL_Gamepad *previous=gamepad;
                gamepad=others[j]; others[j]=previous; on_preferred=1;
                printf("Runtime: gamepad switched to %s (it was used)\n",SDL_GetGamepadName(gamepad));
                break;
            }
        }
    }
    static uint64_t last_presence;
    if (now-last_presence>1000000) { last_presence=now; update_port_presence(); }
    return gamepad;
}
#undef attempts
/* Controls: what each PS4 input is bound to. Defaults below; bbport.ini (BB_CONFIG) lines
 * key.<input>=<SDL key names> and pad.<input>=<SDL gamepad button names>, comma-separated,
 * replace an input's binding (empty: unbound). Inputs: the buttons (cross ... right, touchpad =
 * a left-side click, touchpad_right), and on the keyboard the sticks: move_* (left), look_*
 * (right). Gamepad names as SDL's: a b x y back start leftstick rightstick leftshoulder
 * rightshoulder dpup dpdown dpleft dpright touchpad misc1 paddle1-4, plus lefttrigger and
 * righttrigger. The keyboard works next to a gamepad (the Steam Deck always has one): its buttons
 * add to the gamepad's, a held move/look key moves the stick all the way.
 * deadpool-port: key names also take the mouse: Mouse Left, Mouse Right, Mouse Middle, Mouse 4,
 * Mouse 5, Wheel Up, Wheel Down (a wheel notch is a short press). The mouse's movement is the right
 * stick while the game window holds it. input_device=auto (any, the prompts follow the one used
 * last), keyboard (player 1 ignores controllers), playstation or xbox (that kind of controller
 * only, no keyboard and mouse); vibration=0 turns rumble off;
 * mouse_sensitivity=<percent> (100) and mouse_invert_y=1 shape the look. */
enum {
    IN_CROSS, IN_CIRCLE, IN_SQUARE, IN_TRIANGLE, IN_L1, IN_R1, IN_L2, IN_R2, IN_L3, IN_R3,
    IN_OPTIONS, IN_TOUCHPAD, IN_TOUCHPAD_RIGHT, IN_UP, IN_DOWN, IN_LEFT, IN_RIGHT,
    IN_MOVE_UP, IN_MOVE_DOWN, IN_MOVE_LEFT, IN_MOVE_RIGHT, IN_LOOK_UP, IN_LOOK_DOWN, IN_LOOK_LEFT,
    IN_LOOK_RIGHT, IN_COUNT
};
static const char *const input_names[IN_COUNT]={
    "cross","circle","square","triangle","l1","r1","l2","r2","l3","r3","options","touchpad",
    "touchpad_right","up","down","left","right","move_up","move_down","move_left","move_right",
    "look_up","look_down","look_left","look_right",
};
static const uint32_t input_buttons[IN_COUNT]={
    BTN_CROSS,BTN_CIRCLE,BTN_SQUARE,BTN_TRIANGLE,BTN_L1,BTN_R1,BTN_L2,BTN_R2,BTN_L3,BTN_R3,
    BTN_OPTIONS,BTN_TOUCHPAD,0,BTN_UP,BTN_DOWN,BTN_LEFT,BTN_RIGHT,
};
#define MAX_BIND 4
enum { PAD_LEFT_TRIGGER=SDL_GAMEPAD_BUTTON_COUNT, PAD_RIGHT_TRIGGER }; /* triggers as buttons */
/* Mouse inputs, stored with the keys' scancodes. */
enum { KEY_MOUSE_LEFT=SDL_SCANCODE_COUNT, KEY_MOUSE_RIGHT, KEY_MOUSE_MIDDLE, KEY_MOUSE_4, KEY_MOUSE_5,
       KEY_WHEEL_UP, KEY_WHEEL_DOWN, KEY_END };
static const char *const mouse_names[KEY_END-KEY_MOUSE_LEFT]={
    "Mouse Left","Mouse Right","Mouse Middle","Mouse 4","Mouse 5","Wheel Up","Wheel Down",
};
typedef struct { int key_count, pad_count; int keys[MAX_BIND]; int pad[MAX_BIND]; } Binding;
static Binding bindings[IN_COUNT];
static int bindings_ready;

static void bind_defaults(void) {
    /* deadpool-port: Deadpool's actions (the launcher's Keyboard tab shows the same defaults). The
     * mouse turns the camera; menus take Return / Backspace and the arrows too. */
    static const struct { int input; int key; } keys[]={
        {IN_CROSS,SDL_SCANCODE_SPACE}, {IN_CROSS,SDL_SCANCODE_RETURN},
        {IN_CIRCLE,SDL_SCANCODE_LSHIFT}, {IN_CIRCLE,SDL_SCANCODE_BACKSPACE},
        {IN_SQUARE,SDL_SCANCODE_Q}, {IN_TRIANGLE,SDL_SCANCODE_E},
        {IN_L1,SDL_SCANCODE_R}, {IN_R1,SDL_SCANCODE_G},
        {IN_L2,KEY_MOUSE_LEFT}, {IN_R2,KEY_MOUSE_RIGHT}, /* the owner's own binds, made the defaults */
        {IN_R3,KEY_MOUSE_MIDDLE},
        {IN_OPTIONS,SDL_SCANCODE_ESCAPE}, {IN_TOUCHPAD,SDL_SCANCODE_TAB},
        {IN_UP,SDL_SCANCODE_T}, {IN_UP,SDL_SCANCODE_UP},
        {IN_DOWN,SDL_SCANCODE_3}, {IN_DOWN,SDL_SCANCODE_DOWN},
        {IN_LEFT,SDL_SCANCODE_1}, {IN_LEFT,SDL_SCANCODE_LEFT}, {IN_LEFT,KEY_WHEEL_DOWN},
        {IN_RIGHT,SDL_SCANCODE_2}, {IN_RIGHT,SDL_SCANCODE_RIGHT}, {IN_RIGHT,KEY_WHEEL_UP},
        {IN_MOVE_UP,SDL_SCANCODE_W}, {IN_MOVE_DOWN,SDL_SCANCODE_S}, {IN_MOVE_LEFT,SDL_SCANCODE_A},
        {IN_MOVE_RIGHT,SDL_SCANCODE_D},
    };
    static const struct { int input, button; } pads[]={
        {IN_CROSS,SDL_GAMEPAD_BUTTON_SOUTH}, {IN_CIRCLE,SDL_GAMEPAD_BUTTON_EAST},
        {IN_SQUARE,SDL_GAMEPAD_BUTTON_WEST}, {IN_TRIANGLE,SDL_GAMEPAD_BUTTON_NORTH},
        {IN_L1,SDL_GAMEPAD_BUTTON_LEFT_SHOULDER}, {IN_R1,SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER},
        {IN_L2,PAD_LEFT_TRIGGER}, {IN_R2,PAD_RIGHT_TRIGGER},
        {IN_L3,SDL_GAMEPAD_BUTTON_LEFT_STICK}, {IN_R3,SDL_GAMEPAD_BUTTON_RIGHT_STICK},
        {IN_OPTIONS,SDL_GAMEPAD_BUTTON_START},
        {IN_TOUCHPAD,SDL_GAMEPAD_BUTTON_BACK}, {IN_TOUCHPAD,SDL_GAMEPAD_BUTTON_TOUCHPAD},
        {IN_UP,SDL_GAMEPAD_BUTTON_DPAD_UP}, {IN_DOWN,SDL_GAMEPAD_BUTTON_DPAD_DOWN},
        {IN_LEFT,SDL_GAMEPAD_BUTTON_DPAD_LEFT}, {IN_RIGHT,SDL_GAMEPAD_BUTTON_DPAD_RIGHT},
    };
    memset(bindings,0,sizeof bindings);
    for (size_t i=0;i<sizeof(keys)/sizeof(*keys);++i) {
        Binding *b=&bindings[keys[i].input]; b->keys[b->key_count++]=keys[i].key;
    }
    for (size_t i=0;i<sizeof(pads)/sizeof(*pads);++i) {
        Binding *b=&bindings[pads[i].input]; b->pad[b->pad_count++]=pads[i].button;
    }
}
static int pad_button_from_name(const char *name) {
    if (!SDL_strcasecmp(name,"lefttrigger")) return PAD_LEFT_TRIGGER;
    if (!SDL_strcasecmp(name,"righttrigger")) return PAD_RIGHT_TRIGGER;
    const SDL_GamepadButton b=SDL_GetGamepadButtonFromString(name);
    return b==SDL_GAMEPAD_BUTTON_INVALID ? -1 : (int)b;
}
/* key.<input>= / pad.<input>= lines of the settings file. */
static void load_bindings(void) {
    bind_defaults();
    load_ports();
    const char *path=getenv("BB_CONFIG");
    FILE *f=path ? fopen(path,"r") : NULL;
    if (!f) return;
    char line[512];
    while (fgets(line,sizeof line,f)) {
        if (!strncmp(line,"keyboard_mouse=",15)) { keyboard_mouse_setting=atoi(line+15)!=0; continue; } /* before input_device */
        if (!strncmp(line,"cheat_infinite_dp=",18)) { if (atoi(line+18)) runtime_cheat_infinite_dp(1); continue; } /* the launcher's Cheats tab */
        if (!strncmp(line,"cheat_infinite_ammo=",20)) { if (atoi(line+20)) runtime_cheat_infinite_ammo(1); continue; }
        if (!strncmp(line,"input_device=",13)) {
            const char *v=line+13;
            device_setting=!strncmp(v,"keyboard",8) ? DEVICE_KEYBOARD : !strncmp(v,"playstation",11) ? DEVICE_PLAYSTATION :
                           !strncmp(v,"xbox",4) ? DEVICE_XBOX : DEVICE_AUTO;
            continue;
        }
        if (!strncmp(line,"vibration=",10)) { vibration_setting=atoi(line+10)!=0; continue; }
        if (!strncmp(line,"mouse_sensitivity=",18)) {
            const int v=atoi(line+18); if (v>=5 && v<=1000) mouse_sensitivity=v; continue;
        }
        if (!strncmp(line,"mouse_invert_y=",15)) { mouse_invert_y=atoi(line+15)!=0; continue; }
        const int keyboard=!strncmp(line,"key.",4), pad=!strncmp(line,"pad.",4);
        char *eq=strchr(line,'=');
        if ((!keyboard && !pad) || !eq) continue;
        *eq=0;
        int input=-1;
        for (int i=0;i<IN_COUNT;++i) if (!strcmp(line+4,input_names[i])) input=i;
        if (input<0 || (pad && input>=IN_MOVE_UP)) { printf("Runtime: controls: unknown input %s\n",line); continue; }
        Binding *b=&bindings[input];
        if (keyboard) b->key_count=0; else b->pad_count=0;
        for (char *name=strtok(eq+1,",\r\n"); name; name=strtok(NULL,",\r\n")) {
            while (*name==' ') ++name;
            for (char *end=name+strlen(name); end>name && end[-1]==' ';) *--end=0;
            if (!*name) continue;
            if (keyboard) {
                int s=SDL_GetScancodeFromName(name);
                for (int m=0;m<KEY_END-KEY_MOUSE_LEFT;++m) if (!SDL_strcasecmp(name,mouse_names[m])) s=KEY_MOUSE_LEFT+m;
                if (s==SDL_SCANCODE_UNKNOWN) printf("Runtime: controls: unknown key \"%s\" for %s\n",name,line+4);
                else if (b->key_count<MAX_BIND) b->keys[b->key_count++]=s;
            } else {
                const int button=pad_button_from_name(name);
                if (button<0) printf("Runtime: controls: unknown gamepad button \"%s\" for %s\n",name,line+4);
                else if (b->pad_count<MAX_BIND) b->pad[b->pad_count++]=button;
            }
        }
    }
    fclose(f);
    runtime_mouse_config(mouse_sensitivity,mouse_invert_y);
}
/* The mouse's buttons (while the game holds the mouse) and the wheel's notches as short presses. */
static SDL_MouseButtonFlags mouse_buttons;
static int wheel_pending[2], wheel_down[2]; /* [0] up, [1] down */
static uint64_t wheel_until[2];
static void sample_mouse_buttons(void) {
    mouse_buttons=bbgpu_mouse_captured() ? SDL_GetMouseState(NULL,NULL) : 0;
    const int notches=bbgpu_mouse_take_wheel();
    if (notches>0) wheel_pending[0]=SDL_min(4,wheel_pending[0]+notches);
    if (notches<0) wheel_pending[1]=SDL_min(4,wheel_pending[1]-notches);
    const uint64_t now=now_us();
    for (int i=0;i<2;++i) {
        if (now<wheel_until[i]) continue;
        if (wheel_down[i]) { wheel_down[i]=0; wheel_until[i]=now+40000; }          /* released 40 ms */
        else if (wheel_pending[i]>0) { --wheel_pending[i]; wheel_down[i]=1; wheel_until[i]=now+60000; } /* held 60 ms */
    }
}
static int mouse_input_down(int c) {
    static const int buttons[]={SDL_BUTTON_LEFT,SDL_BUTTON_RIGHT,SDL_BUTTON_MIDDLE,SDL_BUTTON_X1,SDL_BUTTON_X2};
    if (c==KEY_WHEEL_UP) return wheel_down[0];
    if (c==KEY_WHEEL_DOWN) return wheel_down[1];
    return (mouse_buttons & SDL_BUTTON_MASK(buttons[c-KEY_MOUSE_LEFT]))!=0;
}
static int key_down(const bool *k, int input) {
    for (int i=0;i<bindings[input].key_count;++i) {
        const int c=bindings[input].keys[i];
        if (c<SDL_SCANCODE_COUNT ? k[c] : mouse_input_down(c)) return 1;
    }
    return 0;
}
/* The mouse as the right stick: its speed over the last 20 ms, scaled by mouse_sensitivity
 * (100: 1600 px/s is a full push), with any movement starting past the game's own dead zone. */
static void apply_mouse_look(PadData *d) {
    if (runtime_mouse_native()) return; /* runtime_mouse.c sends the engine MouseX/MouseY */
    float vx=0, vy=0;
    bbgpu_mouse_velocity(0.020,&vx,&vy);
    if (vx==0 && vy==0) return;
    if (mouse_invert_y) vy=-vy;
    const float k=(float)mouse_sensitivity/100.0f/1600.0f, dead=0.22f;
    const float sx=vx*k, sy=vy*k, mag=sqrtf(sx*sx+sy*sy);
    if (mag<1e-4f) return;
    const float out=dead+(1.0f-dead)*SDL_min(mag,1.0f);
    const float ox=sx/mag*out, oy=sy/mag*out;
    d->right_x=(uint8_t)SDL_clamp(128.0f+ox*127.0f,0.0f,255.0f);
    d->right_y=(uint8_t)SDL_clamp(128.0f+oy*127.0f,0.0f,255.0f);
}
/* The bound gamepad buttons' state; triggers as their analog value. */
static int pad_value(SDL_Gamepad *g, int input) {
    int value=0;
    for (int i=0;i<bindings[input].pad_count;++i) {
        const int b=bindings[input].pad[i];
        const int v=b==PAD_LEFT_TRIGGER ? trigger(SDL_GetGamepadAxis(g,SDL_GAMEPAD_AXIS_LEFT_TRIGGER))
                  : b==PAD_RIGHT_TRIGGER ? trigger(SDL_GetGamepadAxis(g,SDL_GAMEPAD_AXIS_RIGHT_TRIGGER))
                  : SDL_GetGamepadButton(g,(SDL_GamepadButton)b) ? 255 : 0;
        if (v>value) value=v;
    }
    return value;
}

/* key held for the negative / positive direction: the stick all the way, else the gamepad's. */
static uint8_t key_axis(uint8_t value, int negative, int positive) {
    return negative || positive ? (uint8_t)(128-(negative ? 128 : 0)+(positive ? 127 : 0)) : value;
}
static void apply_keyboard(PadData *d, const bool *k) {
    sample_mouse_buttons();
    apply_mouse_look(d);
    /* deadpool-port: in menus (the main menu, or one over the game: pause, upgrades) the pause key
     * (Escape) is Back (Circle), as menus on PC are... */
    const int main_menu=!runtime_in_gameplay(), menu=main_menu || bbgpu_menu_open();
    for (int i=IN_CROSS;i<=IN_RIGHT;++i)
        if (i!=IN_TOUCHPAD && i!=IN_TOUCHPAD_RIGHT && key_down(k,i))
            d->buttons|=input_buttons[menu && i==IN_OPTIONS ? IN_CIRCLE : i];
    /* ...and the start screen's "press Start" takes Enter: a short Start once Enter is let go (with
     * OK and Start at once, dialogs took neither). */
    static int enter_was;
    static uint64_t start_until;
    const int enter=k[SDL_SCANCODE_RETURN] || k[SDL_SCANCODE_KP_ENTER];
    if (main_menu && enter_was && !enter) start_until=now_us()+80000;
    enter_was=enter;
    if (main_menu && now_us()<start_until) d->buttons|=input_buttons[IN_OPTIONS];
    if (key_down(k,IN_TOUCHPAD)) touch_click(d,0);
    if (key_down(k,IN_TOUCHPAD_RIGHT)) touch_click(d,1);
    if (key_down(k,IN_L2)) d->l2=255;
    if (key_down(k,IN_R2)) d->r2=255;
    d->left_x=key_axis(d->left_x,key_down(k,IN_MOVE_LEFT),key_down(k,IN_MOVE_RIGHT));
    d->left_y=key_axis(d->left_y,key_down(k,IN_MOVE_UP),key_down(k,IN_MOVE_DOWN));
    d->right_x=key_axis(d->right_x,key_down(k,IN_LOOK_LEFT),key_down(k,IN_LOOK_RIGHT));
    d->right_y=key_axis(d->right_y,key_down(k,IN_LOOK_UP),key_down(k,IN_LOOK_DOWN));
}

/* deadpool-port: the input used last (Auto's button prompts): 0 PlayStation, 1 Xbox, 2 keyboard and mouse. */
static volatile int last_style=-1;
static void note_active_device(SDL_Gamepad *g, const bool *k) {
    if (g && gamepad_active(g)) { last_style=pad_type_is_xbox(SDL_GetGamepadType(g)) ? 1 : 0; return; }
    if (!k) return;
    int n=0;
    const bool *all=SDL_GetKeyboardState(&n);
    int used=mouse_buttons!=0;
    for (int i=0;i<n && !used;++i) used=all[i];
    if (!used) { float vx=0, vy=0; bbgpu_mouse_velocity(0.020,&vx,&vy); used=vx*vx+vy*vy>400.0f*400.0f; }
    if (used) last_style=2;
}
static void sample_host_from(PadData *d, SDL_Gamepad *g, int keyboard, PadCal *cal) {
    memset(d,0,sizeof(*d));
    d->left_x=d->left_y=d->right_x=d->right_y=128;
    d->orientation[3]=1.0f;
    d->connected=1; d->connected_count=connected_count ? connected_count : 1;
    d->timestamp=now_us();
    if (!bindings_ready) { load_bindings(); bindings_ready=1; }
    if (bbgpu_overlay_captures_input()) return; /* settings menu open: neutral input */
    const bool *k=keyboard && SDL_WasInit(SDL_INIT_VIDEO) ? SDL_GetKeyboardState(NULL) : NULL;
    if (g) {
        int touch_right=0;
        for (int i=IN_CROSS;i<=IN_RIGHT;++i) {
            const int v=pad_value(g,i);
            if (i==IN_L2) d->l2=(uint8_t)v;
            if (i==IN_R2) d->r2=(uint8_t)v;
            if (i==IN_TOUCHPAD_RIGHT) touch_right=v>30;
            else if (v>30) d->buttons|=input_buttons[i];
        }
        static const SDL_GamepadAxis stick_axes[4]={SDL_GAMEPAD_AXIS_LEFTX,SDL_GAMEPAD_AXIS_LEFTY,
                                                    SDL_GAMEPAD_AXIS_RIGHTX,SDL_GAMEPAD_AXIS_RIGHTY};
        int16_t raw[4];
        for (int i=0;i<4;++i) raw[i]=(int16_t)SDL_GetGamepadAxis(g,stick_axes[i]);
        cal_load();
        cal_sample(cal,raw);
        uint8_t *axis_out[4]={&d->left_x,&d->left_y,&d->right_x,&d->right_y};
        for (int i=0;i<4;++i) *axis_out[i]=stick_axis(cal,i,raw[i]); /* center 0 until the neutral is known */
        if (SDL_GetNumGamepadTouchpads(g)>0) {
            const int fingers=SDL_GetNumGamepadTouchpadFingers(g,0);
            for (int finger=0;finger<fingers && d->touch_count<2;++finger) {
                bool down=false;
                float x=0, y=0;
                if (SDL_GetGamepadTouchpadFinger(g,0,finger,&down,&x,&y,NULL) && down) {
                    d->touches[d->touch_count++]=(PadTouch){.x=touch_axis(x,1919),
                        .y=touch_axis(y,942),.id=(uint8_t)finger};
                }
            }
        }
        // Back/Select on pads without a touch surface is a left-side click.
        if ((d->buttons & BTN_TOUCHPAD) && !d->touch_count) touch_click(d,0);
        if (touch_right) touch_click(d,1);
    }
    if (k) apply_keyboard(d,k);
    if (keyboard) { note_active_device(g,k); runtime_cheats_tick(); }
    /* deadpool-port: F10 starts the camera scan (runtime_camscan.c), which then holds the right stick. */
    static int camscan=-1;
    if (camscan<0) { const char *e=getenv("BB_CAMSCAN"); camscan=e && e[0]=='1'; } /* a diagnostic: off unless asked */
    if (k && camscan) {
        static int f10;
        if (k[SDL_SCANCODE_F10] && !f10) runtime_camscan_start();
        f10=k[SDL_SCANCODE_F10];
    }
    int sx, sy;
    if (keyboard && runtime_camscan_stick(&sx,&sy)) {
        d->right_x=(uint8_t)(128+sx*127-(sx<0));
        d->right_y=(uint8_t)(128+sy*127-(sy<0));
    }
}
/* deadpool-port: keyboard and mouse are on unless input_device=controller (bbport.ini); BB_KEYBOARD=0/1
 * overrides it. */
static int keyboard_enabled(void) {
    static int on=-1;
    if (on<0) {
        if (!bindings_ready) { load_bindings(); bindings_ready=1; }
        const char *e=getenv("BB_KEYBOARD");
        on=e && e[0] ? e[0]=='1' : keyboard_mouse_setting && (device_setting==DEVICE_AUTO || device_setting==DEVICE_KEYBOARD);
        printf("Runtime: keyboard and mouse %s (mouse sensitivity %d%%%s)\n",on ? "on" : "off",mouse_sensitivity,
               mouse_invert_y ? ", inverted" : "");
    }
    return on;
}
/* For the window: hold the mouse (relative mode) while playing with keyboard and mouse. */
int runtime_mouse_wanted(void) { return keyboard_enabled(); }
static void sample_host(PadData *d) {
    SDL_Gamepad *g=current_gamepad();
    if (device_setting==DEVICE_KEYBOARD) g=NULL;
    sample_host_from(d,g,keyboard_enabled(),&cals[0]);
}
/* Ports 2..4: their own gamepad only, no keyboard, no scripted input. */
static void sample_port(PadData *d, int p) {
    current_gamepad(); /* keeps the port table fresh */
    sample_host_from(d,port_gamepad(p),0,&cals[p]);
}

/* BB_PAD_FILE=<file>: scripted input for automated runs. The file holds whitespace-separated
 * tokens, re-read when it changes: button names (cross circle square triangle l1 r1 l2 r2 l3 r3
 * options touchpad touchpad_left touchpad_right up down left right) are held while listed;
 * touchpad defaults to a left-side click; lx= ly= rx= ry= (0..255) override
 * the sticks. An empty file releases everything. */
static struct { uint32_t buttons; int stick[4]; int touch_side; } injected={0,{-1,-1,-1,-1},-1};
static int replay_armed;      /* 1 while a BB_PAD_REPLAY recording plays, 2 once it ended */
static uint64_t replay_start; /* 0: (re)start at the next sample */
static void read_inject(void) {
    static const char *path; static int checked; static uint64_t last_check; static struct timespec mtime;
    if (!checked) { path=getenv("BB_PAD_FILE"); checked=1; }
    if (!path || !*path) return;
    uint64_t now=now_us();
    if (now-last_check<20000) return;
    last_check=now;
    struct stat st;
    if (stat(path,&st)!=0) return;
#ifdef _WIN32
    /* Whole-second mtimes: the size tells two edits within a second apart. */
    if (st.st_mtime==mtime.tv_sec && st.st_size==mtime.tv_nsec) return;
    mtime=(struct timespec){st.st_mtime,(long)st.st_size};
#else
    if (st.st_mtim.tv_sec==mtime.tv_sec && st.st_mtim.tv_nsec==mtime.tv_nsec) return;
    mtime=st.st_mtim;
#endif
    FILE *f=fopen(path,"r");
    if (!f) return;
    static const struct { const char *name; uint32_t ps; } names[]={
        {"cross",BTN_CROSS}, {"circle",BTN_CIRCLE}, {"square",BTN_SQUARE}, {"triangle",BTN_TRIANGLE},
        {"l1",BTN_L1}, {"r1",BTN_R1}, {"l2",BTN_L2}, {"r2",BTN_R2}, {"l3",BTN_L3}, {"r3",BTN_R3},
        {"options",BTN_OPTIONS}, {"touchpad",BTN_TOUCHPAD},
        {"up",BTN_UP}, {"down",BTN_DOWN}, {"left",BTN_LEFT}, {"right",BTN_RIGHT},
    };
    static const char *sticks[]={"lx=","ly=","rx=","ry="};
    injected.buttons=0;
    injected.touch_side=-1;
    for (int i=0;i<4;++i) injected.stick[i]=-1;
    char token[64];
    while (fscanf(f,"%63s",token)==1) {
        if (!strcmp(token,"replay") && replay_armed!=1) { replay_armed=1; replay_start=0; } /* BB_PAD_REPLAY */
        if (!strcmp(token,"touchpad_left") || !strcmp(token,"touchpad_right")) {
            injected.buttons|=BTN_TOUCHPAD;
            injected.touch_side=!strcmp(token,"touchpad_right");
        }
        for (size_t i=0;i<sizeof(names)/sizeof(*names);++i) if (!strcmp(token,names[i].name)) injected.buttons|=names[i].ps;
        for (int i=0;i<4;++i) if (!strncmp(token,sticks[i],3)) { int v=atoi(token+3); injected.stick[i]=v<0 ? 0 : v>255 ? 255 : v; }
    }
    fclose(f);
    printf("Runtime: pad file: buttons 0x%x sticks %d %d %d %d\n",injected.buttons,
           injected.stick[0],injected.stick[1],injected.stick[2],injected.stick[3]);
}
/* BB_PAD_RECORD=<file>: F9 starts and stops recording the pad state (gamepad or keyboard) with
 * the time since F9; BB_PAD_REPLAY=<file> plays such a recording back, started by the token
 * "replay" in BB_PAD_FILE (scripted tests repeat a route the player ran once). Lines: ms buttons
 * lx ly rx ry l2 r2, written when the state changes. */
typedef struct { uint32_t ms, buttons; uint8_t axes[4], l2, r2; } PadSample;
static FILE *record_file;
static uint64_t record_start;
static PadSample record_last;
static void record_sample(const PadData *d) {
    static const char *path; static int checked, f9_was_down;
    if (!checked) { path=getenv("BB_PAD_RECORD"); checked=1; }
    if (!path || !*path || !sdl_ready) return;
    const bool *k=SDL_GetKeyboardState(NULL);
    const int f9=k && k[SDL_SCANCODE_F9];
    if (f9 && !f9_was_down) {
        if (record_file) {
            fclose(record_file); record_file=NULL;
            printf("Runtime: pad recording stopped (%s)\n",path);
        } else if ((record_file=fopen(path,"w"))) {
            record_start=now_us();
            memset(&record_last,0xff,sizeof(record_last));
            printf("Runtime: pad recording started (%s, F9 stops)\n",path);
        }
    }
    f9_was_down=f9;
    if (!record_file) return;
    PadSample s={(uint32_t)((now_us()-record_start)/1000),d->buttons,
                 {d->left_x,d->left_y,d->right_x,d->right_y},d->l2,d->r2};
    if (s.buttons==record_last.buttons && !memcmp(s.axes,record_last.axes,4) &&
        s.l2==record_last.l2 && s.r2==record_last.r2) return;
    record_last=s;
    fprintf(record_file,"%u %u %u %u %u %u %u %u\n",s.ms,s.buttons,s.axes[0],s.axes[1],s.axes[2],
            s.axes[3],s.l2,s.r2);
    fflush(record_file);
}
static PadSample *replay; static size_t replay_count, replay_next;
static void replay_sample(PadData *d) {
    if (!replay_armed) return;
    if (!replay_start) {
        static int loaded;
        if (!loaded) {
            loaded=1;
            const char *path=getenv("BB_PAD_REPLAY");
            FILE *f=path ? fopen(path,"r") : NULL;
            PadSample s; unsigned v[8]; size_t cap=0;
            while (f && fscanf(f,"%u %u %u %u %u %u %u %u",&v[0],&v[1],&v[2],&v[3],&v[4],&v[5],&v[6],&v[7])==8) {
                s=(PadSample){v[0],v[1],{(uint8_t)v[2],(uint8_t)v[3],(uint8_t)v[4],(uint8_t)v[5]},(uint8_t)v[6],(uint8_t)v[7]};
                if (replay_count==cap && !(replay=realloc(replay,(cap=cap ? cap*2 : 1024)*sizeof(*replay)))) break;
                replay[replay_count++]=s;
            }
            if (f) fclose(f);
            printf("Runtime: pad replay of %zu samples from %s\n",replay_count,path ? path : "(unset)");
        }
        replay_start=now_us();
        replay_next=0;
    }
    const uint32_t ms=(uint32_t)((now_us()-replay_start)/1000);
    while (replay_next<replay_count && replay[replay_next].ms<=ms) ++replay_next;
    if (!replay_next) return;
    if (replay_next==replay_count && ms>replay[replay_count-1].ms+500) {
        if (replay_armed==1) { puts("Runtime: pad replay finished"); replay_armed=2; }
        return;
    }
    const PadSample *s=&replay[replay_next-1];
    d->buttons=s->buttons;
    d->left_x=s->axes[0]; d->left_y=s->axes[1]; d->right_x=s->axes[2]; d->right_y=s->axes[3];
    d->l2=s->l2; d->r2=s->r2;
}
/* Touches as the DualShock 4 reports them: every finger that goes down gets a new id (1..127, kept
 * while it stays down) and the time since the first one went down. With id 0 and no hold time
 * the game ignored touchpad presses: no gesture menu from the touchpad, Back or Tab. */
static void touch_ids(PadData *d) {
    static uint8_t next_id=1, ids[2]; static int down[2]; static uint64_t since;
    for (int i=0;i<2;++i) {
        const int now=i<d->touch_count;
        if (now && !down[i]) { ids[i]=next_id; next_id=next_id==127 ? 1 : next_id+1; }
        down[i]=now;
        if (now) d->touches[i].id=ids[i];
    }
    if (!d->touch_count) since=0;
    else if (!since) since=d->timestamp;
    d->touch_held_time=d->touch_count ? (uint32_t)(d->timestamp-since) : 0;
}
static void sample(PadData *d) {
    sample_host(d);
    if (bbgpu_overlay_captures_input()) return;
    record_sample(d);
    read_inject();
    replay_sample(d);
    d->buttons|=injected.buttons;
    if (injected.touch_side>=0) touch_click(d,injected.touch_side);
    else if ((d->buttons & BTN_TOUCHPAD) && !d->touch_count) touch_click(d,0);
    if (injected.buttons & BTN_L2) d->l2=255;
    if (injected.buttons & BTN_R2) d->r2=255;
    uint8_t *axes[4]={&d->left_x,&d->left_y,&d->right_x,&d->right_y};
    for (int i=0;i<4;++i) if (injected.stick[i]>=0) *axes[i]=(uint8_t)injected.stick[i];
    touch_ids(d);
}

/* deadpool-port: whether player 1's controller is an Xbox one (the GPU side's button prompts, Auto):
 * 1 Xbox 360 / Xbox One / Series, 0 another kind, -1 none connected. */
int runtime_pad_is_xbox(void) {
    pthread_mutex_lock(&lock);
    int result=-1;
    if (gamepad && SDL_GamepadConnected(gamepad)) {
        const SDL_GamepadType t=SDL_GetGamepadType(gamepad);
        result=t==SDL_GAMEPAD_TYPE_XBOX360 || t==SDL_GAMEPAD_TYPE_XBOXONE;
    }
    pthread_mutex_unlock(&lock);
    return result;
}
/* deadpool-port: the key the in-game prompt picture prompt (gpu/shim/bbport_button_art.h's names) shows:
 * the first key bound to its input, as the binding names it (SDL's name, or Mouse Left and so on;
 * gpu/shim/bbport_key_art.h has a picture for each), or NULL for the drawn default (the WASD and mouse
 * pictures). In menus (menu=1) OK shows Enter when Enter is OK, Back the pause key (Escape is Back
 * there) and Start Enter (the start screen). */
static const char *key_name(int code) {
    if (code>=KEY_MOUSE_LEFT && code<KEY_END) return mouse_names[code-KEY_MOUSE_LEFT];
    const char *n=SDL_GetScancodeName((SDL_Scancode)code);
    return n && n[0] ? n : NULL;
}
static const char *first_key(int input) { return bindings[input].key_count ? key_name(bindings[input].keys[0]) : NULL; }
const char *runtime_key_for_prompt(const char *prompt, int menu) {
    if (!bindings_ready) return NULL;
    if (!strncmp(prompt,"cross",5)) {
        if (menu) for (int i=0;i<bindings[IN_CROSS].key_count;++i) if (bindings[IN_CROSS].keys[i]==SDL_SCANCODE_RETURN) return "Return";
        return first_key(IN_CROSS);
    }
    if (!strncmp(prompt,"circle",6)) return menu && bindings[IN_OPTIONS].key_count ? first_key(IN_OPTIONS) : first_key(IN_CIRCLE);
    if (!strcmp(prompt,"options")) return menu ? "Return" : first_key(IN_OPTIONS);
    static const struct { const char *prompt; int input; } map[]={
        {"square",IN_SQUARE}, {"triangle",IN_TRIANGLE}, {"l1",IN_L1}, {"r1",IN_R1}, {"l2",IN_L2}, {"r2",IN_R2},
        {"r3",IN_R3}, {"l3",IN_L3}, {"dpad_up",IN_UP}, {"dpad_down",IN_DOWN}, {"dpad_left",IN_LEFT},
        {"dpad_right",IN_RIGHT}, {"touchpad",IN_TOUCHPAD},
    };
    for (size_t i=0;i<sizeof(map)/sizeof(map[0]);++i) if (!strcmp(prompt,map[i].prompt)) return first_key(map[i].input);
    if (!strcmp(prompt,"lstick")) { /* WASD as drawn, unless moving is on other keys: then the forward key */
        const int wasd=bindings[IN_MOVE_UP].key_count && bindings[IN_MOVE_UP].keys[0]==SDL_SCANCODE_W &&
                       bindings[IN_MOVE_LEFT].key_count && bindings[IN_MOVE_LEFT].keys[0]==SDL_SCANCODE_A &&
                       bindings[IN_MOVE_DOWN].key_count && bindings[IN_MOVE_DOWN].keys[0]==SDL_SCANCODE_S &&
                       bindings[IN_MOVE_RIGHT].key_count && bindings[IN_MOVE_RIGHT].keys[0]==SDL_SCANCODE_D;
        return wasd ? NULL : first_key(IN_MOVE_UP);
    }
    return NULL; /* rstick: the mouse, drawn */
}
/* deadpool-port: menus (the main menu, or one over the game): OK shows Enter and Back Escape. */
static int runtime_menu_keys(void) { return !runtime_in_gameplay() || bbgpu_menu_open(); }
/* deadpool-port: the game's button prompts: 0 PlayStation, 1 Xbox, 2 keyboard and mouse, 3 keyboard and
 * mouse in a menu (OK is Enter, Back is Escape). A fixed input
 * device gives its own; Auto the input used last (before any, the controller's kind, else the keyboard). */
int runtime_prompt_style(void) {
    if (!bindings_ready) { pthread_mutex_lock(&lock); if (!bindings_ready) { load_bindings(); bindings_ready=1; } pthread_mutex_unlock(&lock); }
    if (device_setting==DEVICE_KEYBOARD) return runtime_menu_keys() ? 3 : 2;
    if (device_setting==DEVICE_PLAYSTATION) return 0;
    if (device_setting==DEVICE_XBOX) return 1;
    if (last_style>=0) return last_style==2 && runtime_menu_keys() ? 3 : last_style;
    const int xbox=runtime_pad_is_xbox();
    return xbox<0 ? (keyboard_enabled() ? (runtime_menu_keys() ? 3 : 2) : 0) : xbox;
}
static ABI int32_t pad_init(void) { pthread_mutex_lock(&lock); initialized=1; pthread_mutex_unlock(&lock); return 0; }
/* Handles are the user ids: 1 is the player's port, 2..4 the split-screen ports while assigned. */
static int handle_open(int32_t handle) {
    if (handle==PAD_HANDLE) return opened;
    return handle>=2 && handle<=PORTS && ports[handle-1].opened;
}
static ABI int32_t pad_open(int32_t user, int32_t type, int32_t index, const void *param) {
    (void)param;
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (user<1 || user>PORTS) return ERR_INVALID_ARG;
    if (type!=0 && type!=2) return ERR_INVALID_ARG; /* standard / special port */
    if (index) return ERR_INVALID_ARG;
    pthread_mutex_lock(&lock);
    int already, assigned=1;
    if (user==1) { already=opened; opened=1; }
    else { assigned=ports[user-1].want[0]!=0; already=ports[user-1].opened; if (assigned) ports[user-1].opened=1; }
    pthread_mutex_unlock(&lock);
    if (!assigned) return ERR_INVALID_ARG;
    if (already) return ERR_ALREADY_OPENED;
    printf("Runtime: pad opened for user %d (%s)\n",user,user==1 ? "SDL gamepad or keyboard" : ports[user-1].want);
    return user;
}
static ABI int32_t pad_close(int32_t handle) {
    if (!handle_open(handle)) return ERR_INVALID_HANDLE;
    if (handle==PAD_HANDLE) opened=0; else ports[handle-1].opened=0;
    return 0;
}
static ABI int32_t pad_read_state(int32_t handle, PadData *data) {
    if (!handle_open(handle)) return ERR_INVALID_HANDLE;
    if (!data) return ERR_INVALID_ARG;
    pthread_mutex_lock(&lock);
    if (handle==PAD_HANDLE) sample(data); else sample_port(data,handle-1);
    ++reads;
    pthread_mutex_unlock(&lock);
    return 0;
}
/* Buffered read: the port samples once per call, so one entry is returned. */
static ABI int32_t pad_read(int32_t handle, PadData *data, int32_t count) {
    if (!handle_open(handle)) return ERR_INVALID_HANDLE;
    if (!data || count<1 || count>64) return ERR_INVALID_ARG;
    pad_read_state(handle,data);
    return 1;
}
static ABI int32_t pad_info(int32_t handle, ControllerInfo *info) {
    if (!handle_open(handle)) return ERR_INVALID_HANDLE;
    if (!info) return ERR_INVALID_ARG;
    memset(info,0,sizeof(*info));
    info->pixel_density=44.86f; info->resolution_x=1920; info->resolution_y=943;
    info->dead_zone_left=info->dead_zone_right=2;
    info->connection_type=0; info->connected=1; info->device_class=0;
    pthread_mutex_lock(&lock);
    current_gamepad();
    info->connected_count=connected_count ? connected_count : 1;
    pthread_mutex_unlock(&lock);
    return 0;
}
static ABI int32_t pad_vibration(int32_t handle, const uint8_t *param) {
    if (!handle_open(handle)) return ERR_INVALID_HANDLE;
    if (!param) return ERR_INVALID_ARG;
    pthread_mutex_lock(&lock);
    SDL_Gamepad *g=handle==PAD_HANDLE ? current_gamepad() : port_gamepad(handle-1);
    if (g && vibration_setting) SDL_RumbleGamepad(g,(uint16_t)(param[0]*257),(uint16_t)(param[1]*257),1000);
    pthread_mutex_unlock(&lock);
    return 0;
}
static ABI int32_t pad_ok_handle(int32_t handle) { return handle_open(handle) ? 0 : ERR_INVALID_HANDLE; }
static ABI int32_t pad_ok_handle_flag(int32_t handle, uint8_t flag) { (void)flag; return pad_ok_handle(handle); }
/* SacredFire: the DualShock light bar: no host equivalent; a valid handle accepts any colour. */
static ABI int32_t pad_set_light_bar(int32_t handle, const void *color) { if (!color) return ERR_INVALID_ARG; return pad_ok_handle(handle); }

static const RuntimeExport exports[]={
    {"scePadInit",pad_init}, {"scePadOpen",pad_open}, {"scePadClose",pad_close},
    {"scePadReadState",pad_read_state}, {"scePadRead",pad_read},
    {"scePadGetControllerInformation",pad_info}, {"scePadSetVibration",pad_vibration},
    {"scePadResetOrientation",pad_ok_handle},
    {"scePadSetAngularVelocityDeadbandState",pad_ok_handle_flag}, {"scePadSetTiltCorrectionState",pad_ok_handle_flag},
    {"scePadSetMotionSensorState",pad_ok_handle_flag},
    {"scePadSetLightBar",pad_set_light_bar}, {"scePadResetLightBar",pad_ok_handle},
};
uintptr_t runtime_pad_resolve(const char *name) { return RUNTIME_LOOKUP(exports,name); }
void runtime_pad_report(void) { printf("Runtime: pad reads=%zu, gamepad=%s\n",reads,gamepad ? SDL_GetGamepadName(gamepad) : "none"); }
