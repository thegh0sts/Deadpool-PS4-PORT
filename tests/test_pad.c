#define _GNU_SOURCE
#include <assert.h>
#include <unistd.h>
#include "../src/runtime_pad.c"

static int capture;
int bbgpu_overlay_captures_input(void) { return capture; }
int bbgpu_pad_rescan_take(void) { return 0; }
static float mouse_vx, mouse_vy;
void bbgpu_mouse_velocity(double window_s, float *vx, float *vy) { (void)window_s; *vx=mouse_vx; *vy=mouse_vy; }
int bbgpu_mouse_take_wheel(void) { return 0; }
int bbgpu_mouse_captured(void) { return 0; }
int runtime_mouse_native(void) { return 0; }
void runtime_camscan_start(void) {}
int runtime_in_gameplay(void) { return 1; }
int bbgpu_menu_open(void) { return 0; }
void runtime_cheats_tick(void) {}
void runtime_cheat_infinite_dp(int on) { (void)on; }
int runtime_camscan_stick(int *x, int *y) { (void)x; (void)y; return 0; }
void runtime_mouse_config(int sensitivity, int invert_y) { (void)sensitivity; (void)invert_y; }
uintptr_t runtime_lookup(const RuntimeExport *table, size_t count, const char *name) {
    (void)table; (void)count; (void)name;
    return 0;
}

static void inject(const char *path, const char *tokens) {
    FILE *f=fopen(path,"w");
    assert(f);
    fputs(tokens,f);
    fclose(f);
    usleep(25000);
}

int main(void) {
    char path[]="/tmp/bbport-pad-test-XXXXXX";
    int fd=mkstemp(path);
    assert(fd>=0);
    close(fd);
    setenv("BB_PAD_FILE",path,1);
    /* bbport.ini controls: buttons moved, a trigger as a button and a button as a trigger. */
    char config[]="/tmp/bbport-pad-config-XXXXXX";
    int config_fd=mkstemp(config);
    assert(config_fd>=0);
    const char controls[]="upscaler=fsr3\npad.cross=b\npad.circle=a\npad.r2=rightshoulder\n"
                          "pad.r1=righttrigger\nkey.cross=X, Space\npad.bogus=a\nkey.square=Mouse Left\n"
                          "key.left=1, wheel down\nmouse_sensitivity=200\nmouse_invert_y=1\n";
    assert(write(config_fd,controls,sizeof(controls)-1)==(ssize_t)(sizeof(controls)-1));
    close(config_fd);
    setenv("BB_CONFIG",config,1);
    setenv("SDL_VIDEODRIVER","dummy",1);
    /* Only the virtual test controller is a gamepad, whatever is plugged in. */
    SDL_SetHint(SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT,"0x1d50/0x6189");
    assert(SDL_Init(SDL_INIT_VIDEO|SDL_INIT_GAMEPAD));
    assert(pad_init()==0 && pad_open(1,0,0,NULL)==1);
    PadData data;
    inject(path,"cross l3 touchpad_left");
    assert(pad_read_state(1,&data)==0);
    assert((data.buttons & (BTN_CROSS|BTN_L3|BTN_TOUCHPAD))==(BTN_CROSS|BTN_L3|BTN_TOUCHPAD));
    /* A new touch gets a new id (1..127), as from a DualShock 4: the game ignores id 0. */
    assert(data.touch_count==1 && data.touches[0].x==480 && data.touches[0].y==471 && data.touches[0].id==1);
    inject(path,"touchpad_right");
    assert(pad_read_state(1,&data)==0 && data.touch_count==1 && data.touches[0].x==1440);
    inject(path,"");
    assert(pad_read_state(1,&data)==0 && data.buttons==0 && data.touch_count==0);

    SDL_VirtualJoystickTouchpadDesc touch={.nfingers=2};
    SDL_VirtualJoystickDesc desc;
    SDL_INIT_INTERFACE(&desc);
    desc.type=SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.naxes=SDL_GAMEPAD_AXIS_COUNT;
    desc.nbuttons=SDL_GAMEPAD_BUTTON_COUNT;
    desc.button_mask=(1u<<SDL_GAMEPAD_BUTTON_COUNT)-1;
    desc.axis_mask=(1u<<SDL_GAMEPAD_AXIS_COUNT)-1;
    desc.name="bbport test controller";
    desc.vendor_id=0x1d50;
    desc.product_id=0x6189;
    desc.ntouchpads=1;
    desc.touchpads=&touch;
    SDL_JoystickID id=SDL_AttachVirtualJoystick(&desc);
    assert(id!=0);
    SDL_Joystick *joystick=SDL_OpenJoystick(id);
    assert(joystick);
    assert(SDL_SetJoystickVirtualTouchpad(joystick,0,0,true,0.75f,0.5f,1.0f));
    assert(SDL_SetJoystickVirtualTouchpad(joystick,0,1,true,0.25f,1.0f,1.0f));
    assert(SDL_SetJoystickVirtualButton(joystick,SDL_GAMEPAD_BUTTON_TOUCHPAD,true));
    SDL_UpdateJoysticks();
    SDL_UpdateGamepads();
    assert(pad_read_state(1,&data)==0);
    assert(gamepad && data.touch_count==2 && (data.buttons & BTN_TOUCHPAD));
    assert(data.touches[0].x==1439 && data.touches[0].y==471 && data.touches[0].id==2);
    assert(data.touches[1].x==480 && data.touches[1].y==942 && data.touches[1].id==3);
    capture=1;
    assert(pad_read_state(1,&data)==0 && data.touch_count==0 && data.buttons==0);
    capture=0;
    assert(SDL_SetJoystickVirtualTouchpad(joystick,0,0,false,0,0,0));
    assert(SDL_SetJoystickVirtualTouchpad(joystick,0,1,false,0,0,0));
    SDL_UpdateJoysticks();
    SDL_UpdateGamepads();
    assert(pad_read_state(1,&data)==0 && data.touch_count==1 && data.touches[0].x==480);
    assert(SDL_SetJoystickVirtualButton(joystick,SDL_GAMEPAD_BUTTON_TOUCHPAD,false));
    assert(SDL_SetJoystickVirtualButton(joystick,SDL_GAMEPAD_BUTTON_EAST,true));
    assert(SDL_SetJoystickVirtualButton(joystick,SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER,true));
    assert(SDL_SetJoystickVirtualAxis(joystick,SDL_GAMEPAD_AXIS_RIGHT_TRIGGER,32767));
    SDL_UpdateJoysticks();
    SDL_UpdateGamepads();
    assert(pad_read_state(1,&data)==0);
    assert(data.buttons==(BTN_CROSS|BTN_R2|BTN_R1) && data.r2==255);
    assert(bindings[IN_CROSS].key_count==2 && bindings[IN_CROSS].keys[0]==SDL_SCANCODE_X &&
           bindings[IN_CROSS].keys[1]==SDL_SCANCODE_SPACE);
    /* deadpool-port: mouse buttons and the wheel as keys; the mouse as the right stick. */
    assert(bindings[IN_SQUARE].key_count==1 && bindings[IN_SQUARE].keys[0]==KEY_MOUSE_LEFT);
    assert(bindings[IN_LEFT].key_count==2 && bindings[IN_LEFT].keys[1]==KEY_WHEEL_DOWN);
    assert(bindings[IN_TRIANGLE].keys[0]==SDL_SCANCODE_E && bindings[IN_L2].keys[0]==KEY_MOUSE_RIGHT && mouse_sensitivity==200 && mouse_invert_y==1);
    {
        PadData m; memset(&m,0,sizeof m); m.right_x=m.right_y=128;
        apply_mouse_look(&m);
        assert(m.right_x==128 && m.right_y==128);          /* still: the controller's stick stays */
        mouse_vx=200; mouse_vy=0; apply_mouse_look(&m);
        assert(m.right_x>128+28 && m.right_x<128+60);      /* a slow move is past the game's dead zone */
        mouse_vx=0; mouse_vy=50000; apply_mouse_look(&m);
        assert(m.right_y==1);                              /* inverted, all the way */
        mouse_vx=mouse_vy=0;
    }
    SDL_CloseJoystick(joystick);
    if (gamepad) SDL_CloseGamepad(gamepad);
    gamepad=NULL;
    assert(SDL_DetachVirtualJoystick(id));
    SDL_Quit();
    unlink(path);
    unlink(config);
    /* Stick calibration (bbport 0.5, PR 71; per port here): a genuine pad reads straight through
     * the 5/127 dead zone; a clone biased to +16380 on all four axes gets that as its neutral and
     * its half-span as the travel, so a full push still reaches full deflection. */
    {
        PadCal c; cal_reset(&c);
        assert(c.have_center==0 && cal_enabled==1 && pad_deadzone==5 && pad_deadzone_outer==127);
        int16_t zero[4]={0,0,0,0};
        for (int i=0;i<PAD_CAL_QUIET_SAMPLES+1;++i) cal_sample(&c,zero);
        assert(!c.have_center); /* SDL's pre-report zeros are not a neutral yet */
        c.since-=PAD_CAL_TIMEOUT_US+1;
        for (int i=0;i<PAD_CAL_QUIET_SAMPLES;++i) cal_sample(&c,zero);
        assert(c.have_center && c.center[0]==0 && c.base[0]==0);
        assert(stick_axis(&c,0,0)==128 && stick_axis(&c,0,32767)==255 && stick_axis(&c,0,-32768)==0);
        assert(stick_axis(&c,0,600)==128);                /* inside the dead zone */
        assert(stick_axis(&c,0,16384)>128+50 && stick_axis(&c,0,16384)<128+70);
        PadCal clone; cal_reset(&clone);
        int16_t biased[4]={16380,16380,16380,16380};
        for (int i=0;i<PAD_CAL_QUIET_SAMPLES;++i) cal_sample(&clone,biased);
        assert(clone.have_center && clone.center[0]==16380 && clone.base[0]==16380);
        assert(stick_axis(&clone,0,16380)==128 && stick_axis(&clone,0,32760)==255 && stick_axis(&clone,0,0)==0);
    }
    puts("PASS: pad ABI, debug camera chord, left/right clicks, SDL touch coordinates, overlay capture, controls, stick calibration");
}
