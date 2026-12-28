# Deadpool PS4 port: handoff notes (2026-11-15)

Folder: `C:\Users\kshla\source\repos\Deadpool-PS4`. It holds the port's code: a clone of
[CTR-NitroFueled-PC](https://github.com/GetLostIn/CTR-NitroFueled-PC) (base commit `0cf8def`, a
Windows fork of SacredFire) set up in place with `git init` + `git fetch` + `git reset --hard
origin/main`, then `git submodule update --init --recursive`, with the Deadpool changes below on
top. Repository: https://github.com/thegh0sts/Deadpool-PS4-PORT (`origin`; GetLostIn's is
`upstream`).

## The dump (my own)
| Folder | Title ID | Content ID | App ver | Firmware |
|---|---|---|---|---|
| `Deadpool.PS4-EU` | CUSA03528 | EP0002-CUSA03528_00-DEADPOOLPS400000 | 01.00 | 2.70 |

- `eboot.bin` (58,181,818 bytes), loaded-image SHA-256
  `a5ec3f24a2951e75f2dafb741b8ebd2c80200e5fd1bd8a26addc78ba0ff3e30d` (the hash `game_check.py`
  keys on). Entry 0xb75010, image 42,768,944 bytes, 547 imported symbols, 37 required modules.
- `sce_module`: libc, libSceFace, libSceFios2, libSceHand, libSceS3DConversion, libSceSmart. The
  executable needs only **libc and libSceFios2** (its DT_NEEDED list); the other four (camera,
  stereo 3D) ship unused. So the profile's `modules` is `libc.prx, libSceFios2.prx`, not all six.
- Languages: English, French, Spanish, German, Italian. `TransGame\` is Unreal Engine 3 data.

**The EU dump is the one we work with.** The US folder (CUSA03245) was a community repack, not a
console dump: its `sce_sys/changeinfo/changeinfo.xml` lists a 60fps patch (illusion0001),
Coalesced.ini edits (Wasterlander121) and PSN/network calls disabled (CyB1K, the 32 `xor eax,eax;
ret` stubs), and it was rebuilt in 2021 for firmware 4.50. Its Coalesced.ini and Coalesced.int/
FRA/ESN were edited too, and it lacks German and Italian. It is no longer in the folder. A US profile
needs a clean dump; `game_check.py` refuses any folder with a changeinfo.xml as `modified`.

## Why this base
The SacredFire ports named before (NHL 19/20/21, Madden 17, UFC 3) are EA Ignite engine games;
Deadpool is UE3. CTR-NitroFueled-PC has the Windows layer (loader, memory, TLS, exceptions,
files, timers), the launcher and the shadPS4-derived Vulkan renderer.

## Done (2026-11-15, commit b824519)
- `scripts/game_check.py`: the Crash Team Racing profiles replaced by Deadpool EU (`name`
  `deadpool`). Problems reported: `modified` (repack / patched eboot), `unsupported_edition` (US,
  until a clean dump), `other_title`, `unreadable`, `split_layout`. The CTR-only checks (1.21
  update, 6.72+ variant, IGA archive damage) are gone. `tests/test_game_check.py` rewritten; the
  whole Python test suite passes.
- `run.sh`, `run.py`: default profile name `deadpool` instead of `ctr`.
- `tools/module_imports.py GAME_DIR`: prepares and links the dump, names the imports
  (needs `out/aerolib.inl` from shadPS4, fetched once, or `--aerolib`) and lists those the
  runtime's sources don't serve. A static estimate: the built probe's `--list-imports` is exact.
- `.gitignore`: the dump folders, `eboot.bin`, `*.prx`, `*.sprx`, `boot*.bin` (plus the existing
  `out/`, `user/`).

## CTR stripped (2026-11-15, branch `strip-ctr`)
Removed: the CTR patch files and the patch keys and render-scale patches in `scripts/patches.py`;
the ultrawide scripts, data and shaders; `tools/merge_update.py` and `tools/igz_merge.py` (CTR's
update merge and Alchemy archives); `src/ctr_trophies.h`; the CTR logo and icon (replaced by a
plain abstract icon, `packaging/windows/icons/port.ico`); the merge `.bat` and the Spanish
`LEEME.txt` of the portable package.
Changed: `run.py`/`run.sh` take the title, version and modules from `game_check.py`
(`--info`, `--modules`), default to `orig/CUSA03528`, no ultrawide, render-res or 60 FPS-vblank
logic. The Windows launcher is `Deadpool-PS4-PORT.exe` (target `port-launcher`): one game folder
(no base + update), Deadpool's five languages, 16:9 outputs, upscaling off or FSR 1, no trophy
list built in. The Linux launcher, in-game menu title, DLSS bridge name, portable package,
README, CONTRIBUTING and the issue template say Deadpool.
Kept on purpose:
- The CTR-tuned renderer features (FSR 3/4 and DLSS temporal upscaling, frame generation, the
  internal-resolution setting; `vk_ctr_fsr3`, `vk_ctr_framegen`): off, hidden from the launcher
  and the in-game menu unless `BB_UPSCALER_MENU=1`. They find CTR's G-buffer, depth and motion
  vectors by a CTR heuristic: retarget to UE3 or remove later.
- GPU-shim diagnostics with CTR addresses (`bbport_guest_hooks`, `bbport_heap_sites`,
  `bbport_free_check`, the Gnm census): opt-in, and each site is checked byte for byte, so they
  do nothing on Deadpool's executable. Retarget or remove when needed.
- `docs/` (SacredFire's and bbport's notes about CTR and Bloodborne) as history; `scripts/mods.py`
  and a few `tools/*.sh` still carry Bloodborne defaults (CUSA03173).
Verified here: all Python tests pass; run.sh's Python steps run on the EU dump up to
`patches.bin`; the changed GPU-shim files and the Windows launcher pass a compile (syntax)
check with the real headers (MinGW-w64 + libc++ for the launcher). Not verified: a full build.

## First boot (2026-11-15, branch `first-boot`)
Run here with the headless build (`tools/headless/build.sh`: the real loader and runtime, stand-ins
for the GPU library, SDL3 and the Vulkan check; `--cpu-only`), on the EU dump:
- Fixed: the runtime read the libc param at SceProcParam +0x30 (the stack size for this SDK) and
  crashed before the game's entry; it now follows shadPS4's layout (+0x38) and checks the block.
- Deadpool then runs its C++ static initialisation (1,125 handlers), starts 11 threads (8 pool
  threads, Fios), loads its system modules, logs user 1 in, allocates 3.4 GB of direct memory
  and stops at its first graphics call, `sceGnmDrawInitDefaultHardwareState200`, which the real
  GPU library provides.
- Implemented (all checked against the Windows headers too): POSIX semaphores (`sem_*`, with a
  test: `sema-test --posix`), `scePthreadGet/Setschedparam`, `msync`/`sceKernelMsync`,
  `sceKernelUtimes`/`utimes`, `select` offline (the classic sleep), AppContent add-on
  mount/unmount, the error dialog, `sceInvitationDialogOpen`, `sceImeDialogGetPanelSize`, the
  display safe area, live-streaming status, video-recording SetInfo, voice resource info, and the
  older PSN/HTTP request calls Deadpool uses (signed out / unplugged, as the rest).
- Loader report (`--list-imports`): 391 runtime, 178 native, 65 unresolved: 62 graphics
  (GnmDriver, VideoOut, `sceKernelCreateEqueue`: the GPU library's) and `sigreturn`,
  `__Ux86_64_setcontext` (exception unwinding only; shadPS4 has neither).
- The runtime's C tests did not link against `runtime_net.c` any more (it calls the loader's image
  accessors); `tools/headless/stub_probe.c` provides them for test builds.

## Next
- Build on Windows (`bash build.sh` in MSYS2 CLANG64) and start the game: the next stops are
  graphics (shadPS4's GnmDriver/VideoOut on UE3's command buffers) and the game data
  (`TransGame/`, read through Fios).
- Headless, to go further without a GPU: a null GPU in `tools/headless` (Gnm calls accepted,
  VideoOut flips completed, kernel event queues) would let the CPU side run into loading.

## Rules
- Only my own dumps. Never commit or publish game files or anything derived from them
  (dump folders, `out\`, `user\`, `boot-linked.bin`).
- Commits use `17183580+thegh0sts@users.noreply.github.com`, not my email.

## Title-screen corruption (2026-11-15)

Black wedges and grey slabs on alternating frames. The frame capture showed UE3 clearing stencil
with a compute shader (b4539088c3c6baca) that writes zeros over the stencil plane of the
960x540 and 1920x1080 D32S8 depth targets. The texture cache never applied that write to the
depth images' stencil aspect, so the light-volume stencil was never cleared and shadow
projections darkened everything outside each light. Fix: `TextureCache::RefreshStencil`
(texture_cache.cpp) copies the GPU-written stencil bytes into the depth image when it is next
bound (`Runtime::UploadStencil`). The log says "Stencil sync: ..." the first 4 times it fires.
The copy is linear (no detiling): exact for fills, not for patterned stencil data.

The "Guest write check: EOS fence" lines are expected for UE3 and are now reported 4 times only.

Update: the wedges were not the stencil (that fix stays: it is correct, but changed nothing
visible). Live bisection with `BB_TOGGLE_FILE` found them: bit 4096 (PreparedResources) or 8192
(DrawPreparation) off removes them. The draw-preparation workers read each draw's vertex V#s
through the user-data pointer from guest memory ahead of the GPU thread, and that read is not
covered by the flattened-user-data check. UE3 writes the V# tables into command buffers it
reuses every other frame, so the workers read a stale table: meshes drawn from the wrong
streams. `ResolveVertexBuffers` now compares the worker's V#s with the in-order ones and falls
back on any difference ("Draw preparation: stale vertex V#s ..." in the log).

Title-screen UI (logo, brush stroke, button icon missing): the Scaleform UI's vertex shader
9f40cdb7 fetches 16-bit SINT positions whose V# selects w = SEL_1. The recompiler filled that
with the bits of 1.0f, which the shader then converts as an integer (1065353216.0), so every
such quad collapsed. `ApplySwizzle` now takes `integer` (vertex fetch of SINT/UINT formats
without conversion) and uses integer 1. `Shader::Profile::port_recompiler_revision` was added
so pipeline caches from older builds are rebuilt (bump it when the recompiler output changes).
Not changed yet: the same float-one default in buffer-format loads (lower_buffer_format_to_raw)
and storage image reads.

Occlusion queries (first level: huge light coronas/lens flares everywhere): ZPASS_DONE events
were answered by a stand-in counter (always "millions visible"); answering "nothing visible"
instead (toggle-file experiment bit 1) culled almost the whole level, so UE3 uses the queries
for visibility culling as well as corona fading. `vk_occlusion.{h,cpp}` implements them with
Vulkan occlusion queries: the event at A begins a query, the one at A+8 ends it; the scheduler's
CarriedScope ends and restarts the Vulkan query at render pass / command buffer boundaries, and
the summed count is written to render backend 0's end word after the GPU finishes
(SignalAfterGpu). BB_OCCLUSION=0 restores the stand-in.

## Ultrawide 21:9 (resumed 2026-12-23: 2D kept 16:9, first build untested)

Both launchers: "Screen ratio" (launcher.ini aspect=16:9|21:9; before it, screen_size=2560x1080 meant
21:9). The game's size follows it (21:9: screen_size=2560x1080 -> BB_SCREEN_SIZE), and Display size /
Output lists only that ratio's sizes (16:9: Auto, 720p, 1080p, 1440p, 4K; 21:9: Auto, 2560x1080,
3440x1440, 3840x1600); changing the ratio resets it to Auto, and a game start drops an output of the
other ratio.

The captures at 2560x1080 (out/capture/frame_17980133*.txt): every frame ends with one pass into the
display buffer. Its first draw (ps 2be2e1c1, an opaque full-screen quad) is the 3D picture; everything
after it is 2D sized to the whole buffer: Scaleform's menus and HUD (ps bfc64f5f, 3e47761a, fdd09395...,
blended) and Bink's videos (ps ec4e86c5, opaque full-screen quad; the splash has no 3D picture before it).
vk_rasterizer.cpp (DrawRecord, UpdateViewportScissorState): on a display buffer wider than 16:9, every
draw but ps 2be2e1c1 has its viewport and scissor squeezed into the centred 16:9 rectangle; an opaque
full-screen one clears the two side bars to black first. BB_UI_16_9=0: off.

## Ultrawide 21:9 (parked 2026-12-23)

Parked by the owner: the 21:9 sizes are out of both launchers' lists (a saved one goes back to 1080p and
the window's size); BB_SCREEN_SIZE and output_size still take them. Works: the 3D view at 2560x1080 (Hor+), Output / FSR 1 up to 3440x1440 and
3840x1600. Not done: menus, HUD and splash videos are stretched across 21:9. Next step when it's picked
up again: frame captures at 2560x1080 (`BB_CAPTURE_TRIGGER=out/capture_trigger BB_CAPTURE_DIR=out/capture`,
`touch out/capture_trigger`) of a splash video, the main menu and gameplay with the HUD, to tell the
final 3D pass from the 2D draws, then draw the 2D ones into a centred 16:9 rectangle (renderer) or
switch Scaleform to showAll (vtable +0xe0 sets the scale mode: noScale 0, showAll 1, exactFit 2,
noBorder 3; Stage.scaleMode at image+0xd672f9).

Earlier notes:

Launcher: Settings > Display > "Game resolution" (launcher.ini `screen_size`) sets
`BB_SCREEN_SIZE` (run.py / run.sh -> scripts/patches.py `--builtin screen_size=WxH`). Offered:
1920x1080 (original) and 2560x1080; any WxH works through the variable. "Output" (bbport.ini
`output_size`, Auto / 16:9 / 2560x1080, 3440x1440, 3840x1600) is the frame the presenter's
display pass draws (FSR 1 when on), then fitted to the window (vk_presenter.cpp,
SetExpectedGameSize); Auto keeps the window's size. So 21:9 at 3440x1440 = game 2560x1080 +
output 3440x1440 + FSR 1. bbport.ini `output_res` is still only the (off) temporal upscaler's.

- Screen size: the game's GScreenWidth/GScreenHeight (0x24e0578 / 0x24e057c) are set once, to
  1920x1080, by the function at image+0x758bb0; nothing else hard-codes 1080p. The RHI init
  (image+0x741950) sizes the back buffers from them (0x24e0904 / 0x24e0908), so the display
  buffers follow and the port's presenter fits the frame to the window by its aspect.
- Hor+: the player's view (image+0x2dc4b1, ULocalPlayer::CalcSceneView's FPerspectiveMatrix)
  keeps the horizontal FOV: M00 = 1.0 / tan(FOV/2), M11 from the view's width and height. The
  load of that 1.0 (image+0x2dc57b, "vmovss <1.0>(%rip),%xmm1"; the constant is shared) is pointed
  at a read-only float equal to 16H/(9W) (exact for 2560x1080; within 0.03% for the others),
  searched for in the literals after the PLT. The vertical FOV stays that of 16:9.
- The constrained-aspect branch (0x278 flag 2, aspect at 0x280: cutscene cameras) is left as it
  is: those cameras should come out pillarboxed.
- Unknown until tested: the HUD and menus (Scaleform: centred at 16:9 or stretched), Bink videos
  (likely stretched), GPU memory at 3840x1600 (render targets ~3x those of 1080p), other
  projections that may need the same change (0x2dd2b3: fixed 45-degree FOV; 0x2e8c02; 0x3bc3a1).

## Keyboard and mouse

Controls tab, laid out like the Xbox 360 ports': Input (Input device = bbport.ini
input_device=auto|keyboard|playstation|xbox), Controller (player 1 controller, dead zones, centre
calibration, vibration=0; hidden for keyboard), Keyboard and mouse (sensitivity, invert Y; shown for
auto and keyboard). Game language is on Advanced; no Player 1 controller choice (a saved one is dropped). auto: everything at once; keyboard: player 1 ignores
controllers; playstation / xbox: player 1 takes only that kind of controller (SDL gamepad type), no
keyboard or mouse. There is no Button prompts setting any more: runtime_prompt_style() (0 PS, 1 Xbox,
2 keyboard and mouse, 3 the same in a menu: the main menu, or one over the game that
bbgpu_menu_open sees: full-screen 2D after the 3D picture in every frame for 0.25 s) follows the device, and in auto the input used
last (note_active_device). In menus Escape is Back (Circle) instead of Options, and the keyboard
pictures there are ESC for Circle, ENTER for Cross and (start screen) Start (Prompt::kbm_menu); in gameplay Escape pauses and
Back stays Left Shift / Backspace. In the main menu letting go of Enter sends a short Options (80 ms), for the start
screen's "press Start". The
texture cache remembers every prompt texture it has seen and marks them CpuDirty when the style
changes (TextureCache::RefreshPromptStyle, from FindImage), so they swap live. Keyboard prompts are
drawn by tools/make_xbox_prompts.py for the default keys (a key.* line in bbport.ini doesn't change
them). BB_KEYBOARD=0/1 overrides keyboard on/off. Deadpool's own
default keys are in src/runtime_pad.c bind_defaults and, the same, in the launcher (kKeyActions, shown on
the Buttons tab; Controls has the on/off switch, mouse sensitivity and invert Y; no rebinding in the
launcher, the user asked for it to go): WASD move, mouse look, Space/Return jump, Q light, E heavy,
Left Shift/Backspace counter, Mouse Left aim, Mouse Right fire (the owner's binds, 2026-12-29), R reload-interact, G gadget, Mouse Middle swap
shoulder, T/Up look at, 1/2/3 and the arrows the d-pad (wheel: next gun / next melee), Tab weapons
and upgrades, Escape pause. These are the port's choice: Deadpool PC's 2013 defaults were not found
in a citable form (players called them awkward). Key names are SDL scancode names plus Mouse Left,
Mouse Right, Mouse Middle, Mouse 4, Mouse 5, Wheel Up, Wheel Down; the launcher writes a key.<input>
line written by hand in bbport.ini still replaces an action's keys.

Mouse look (src/runtime_mouse.c): UGameViewportClient::InputAxis is at image+0x114cc0 (this,
FViewport*, ControllerId, FName Key in rcx, Delta xmm0, DeltaTime xmm1, bGamepad r8d); its entry is
an absolute jmp to hook(). First try (f7dc2dd): MouseX/MouseY sent (NAME_MouseX image+0x26254c8,
the no-mouse jne at +0x114cfd made a jmp): the engine took them (log "sent") and nothing turned:
the cooked Coalesced.ini (encrypted) binds no mouse axes. Now: the mouse is added to the pad's own
XboxTypeS_RightX / RightY calls (name globals image+0x2625680 / +0x2625684) as distance:
pixels/DeltaTime/1600 * sensitivity, not clamped to 1, so no turn cap; a frame without a right-stick
call gets its own. Untested in the game: if the camera turns but caps at a full push, the game
clamps the value after InputAxis. BB_MOUSE_LOOK=stick falls back to window.cpp's motion as a pushed
right stick (speed over 20 ms, 100% = 1600 px/s full push, 22% start).
Result of that: works, but feels like a stick (the game's camera applies its own acceleration and
turn-speed cap to the stick value). Next: find the camera's yaw/pitch in memory and write it.
src/runtime_camscan.c (diagnostic, F10 in game with keyboard on): holds the right stick
right/left/still in turns, diffs the game's CPU-only heap (runtime_memory_cpu_ranges) and the
image's data for ints (65536 a turn) or floats (degrees/radians) that follow, logs "Camera scan:"
candidates, pitch words beside them (stick down) and pointer paths from the GameViewportClient
(the InputAxis this) up to 3 steps.
Found (two F10 runs): the camera follows the int rotation (pitch, yaw, roll) at +0x1b8 of an object
whose vtable is image+0x1ff9dd0 (pointer paths [[[vc+0x2e0]+0x358]+0x2e0]+0x1bc and others, all
ending [X+0x2e0]). runtime_mouse.c now looks for such objects in a thread whenever none is confirmed
(two steps from the viewport client first, the whole heap every 30 s at most); the main menu's
outlives a level load, so the one in use is the one whose yaw follows the mouse sent as the stick;
a map package opening (runtime_fps_note_open) starts over and the mouse adds to
its yaw/pitch directly: 27 units (0.15 degree) a pixel at 100%, pitch within +-14000. While it isn't
found, the mouse goes in as the right stick's axes as before. Works (user: "started out as stick like but then changed to direct mouse"): the whole heap is
searched every second for 20 s after menu <-> gameplay or a new <level>_base_m package (0.4-0.7 s
a search) until an object appears that wasn't there before the change: that one is taken at once.
Otherwise the first mouse movement left/right picks the object that turns. One run reported the frame rate under 20
after an F10 scan (its 3.3 GB copy?): F10 now needs BB_CAMSCAN=1.

## Frame rate by level (BB_FPS=auto, default)
Skipping UE3's FEngineLoop::Tick wait (`unlock_fps`) stretches and skews the main menu's
animations. `src/runtime_fps.c` switches that wait live instead: the `jbe` after GetMaxTickRate
(image+0x78848f, located by signature) becomes `jno` (always taken after ucomiss, so no wait) in
gameplay and goes back to `jbe` in the main menu. The level comes from the map packages the game
opens (`<name>_m.xxx`): `UI_FrontEnd_m`, `UI_FrontEnd_xtra_m` and the menu's backdrops `UI_Apartment_ART_m` /
`UI_Centerpiec_ART_m` are the menu; other `UI_` maps (death, challenge screens) change nothing; any
other map is gameplay. The log says `FPS auto: ...` on each switch. The pause menu is fine unlocked (tested). Untested: the in-game frame pacing of cutscenes. Other modes: `uncap` (always
unlocked), `60` (illusion's flip-rate patch), `30`.

## Launcher and FPS counter from NHL 19 (2026-12-23, not built on Windows yet)

The NHL 19 port's launcher (`launcher/imgui/nhl_launcher.cpp`, v0.4.5: tabs across the top, Play bar,
profiles, Trophies, Saves) is `launcher/imgui/port_launcher.cpp` here, with `game.h` and its fonts. One
theme: the old launcher's black, red #D7262E and white, always dark (no theme picker, no light mode,
no Appearance tab). No Online, no player name, no update folder, no Add to Steam.

- `bin\DeadpoolLauncher.exe` (target `deadpool-launcher`, SDL3 + ImGui, links bin\SDL3.dll).
  `Deadpool-PS4-PORT.exe` with no arguments opens it (the old window if it's missing or won't start);
  `--classic` (and `--tab`) is the old window; `--play` is the new launcher's Play: the old launcher's
  StartGame without a window, exit code = the game's. Buttons, keys, the DLC list and patches stay in
  the old window ("Open the old launcher").
- Settings: launcher.ini (game_dir, screen_size, display, present_mode, gamepad, gamepad_name, language,
  pad_deadzone*, pad_center_cal, save_log, dlc) and bbport.ini (`kPortKeys`: output_size, temporal,
  fps_limit, fullscreen, async_pipelines; port.1 mirrors gamepad), read into one Ini and written back
  per file, other lines kept. Custom dead zones from the old launcher are kept until a slider moves.
  Its own file: launcher-ui.ini (profile=); profiles in `profiles\<name>.ini`.
- Trophies: unlocks from `user\trophies\CUSA03528\unlocked.txt`; the key from bbport.ini, launcher.ini
  (`trophy_key`), keys.json. It doesn't write trophies.tsv (the old launcher does, for the in-game names).
- Checked on Linux: compiles with -Wall -Wextra against SDL 3.2.26, offscreen screenshots of every page,
  and the save round trip (`BB_LAUNCHER_SAVE=1`). The old launcher's `--play` / `--classic` change is
  Win32 code not compiled here.

FPS counter: `gpu/shim/bbport_counter.{h,cpp}` and `FpsCounter` in `bbport_overlay.cpp`, as NHL 19's,
accent red. `fps_box` (0-100, default 80) in bbport.ini, slider in the in-game menu and the launcher.
Render height = the picture's height (Deadpool draws at its screen size); `FSR 1.0` / `BILINEAR` from
`fsr_pass.cpp`.

### Ultrawide: 2D backgrounds that run off the screen's side

The main menu's red splatter (first thought to be the pause menu's) is one Scaleform quad (ps bfc64f5f, BC3 1024x512) whose corners land at
x -1.04..0.56, y -0.16..1.26 in NDC: on 16:9 it bleeds off the left edge. Squeezed into the centred
16:9 rectangle it stopped at that edge, with the 3D scene beside it. `Rasterizer::UiBackground`
works out each 2D draw's NDC box from its first vertex stream (R16G16 Sint, or float) through vs
constant buffer 0 (x' = x*c0 + y*c4 + c12, y' = x*c1 + y*c5 + c13); a draw that runs past the left
or right edge and covers a quarter of the screen or more is drawn unsqueezed across the whole buffer
(black sides were tried first: they hid the main menu's 3D picture at the sides). Checked on
the four 2560x1080 captures: only the splatter qualifies; the HUD's images are small and inside.

### Ultrawide: which full-screen 2D is stretched (2026-12-23 captures)

Captures at 2560x1080 (each 2D draw has a `ui:` line with its NDC box and the choice):
- main menu: the 3D picture, then two full-screen (box exactly ±1) backgrounds (BC1 and BC3
  1024x512), then the text;
- loading screen: no 3D picture in the display pass; a full-screen background and a spinner
  at the bottom right;
- main menu (the first capture, frame_1798018882, was this, not the pause menu): the 3D picture,
  then the red splatter (box x -1.04..0.56, runs off the left side), then the text.

Rules (DrawRecord): a blended full-screen 2D draw is stretched across the buffer (menu and
loading backgrounds, fades), and so is a big one that runs off a side (the main menu's splatter);
an opaque full-screen one (Bink videos) stays 16:9 with black sides. Everything else (text, HUD)
stays squeezed into the centred 16:9 rectangle. `ui_pass` (the current target, and whether its pass
has the 3D picture) is noted in the capture as scene-pass.

The main menu's 3D picture was pillarboxed by the game itself: its camera constrains the aspect
(CalcSceneView, image +0x2dc38e `testb $0x2,0x278(camera)`, aspect at 0x280). With screen_size
wider than 16:9, patches.py turns that `je` (+0x2dc395) into `jmp`, so every camera fills the
screen (Hor+), cutscenes included. BB_CONSTRAINED_ASPECT=1 keeps the game's pillarboxing.

## Skip the intro logos (2026-12-23)

The startup movies are TransGame/Movies/TF_InitialStartup(_DEU/_ESN/_FRA/_ITA).bik (the legal
notice, Bink 2, 5 s) and Logo_HighMoon, Logo_Activision, Logo_IronGalaxy, Logo_Marvel (.bik); the
game asks for Logo_X_PS4_int.bik first (not in the dump) and goes on without it. The list itself is
in the cooked Coalesced.ini, which is encrypted. `BB_SKIP_LOGOS=1` (launcher.ini `skip_logos`, both
launchers: Advanced > Skip intro logos, off by default) makes src/runtime_file.c's translate()
report those movies missing (ENOENT), so the game skips them; the log says `Runtime: startup movie
... skipped`. Handing out Movies/Blank.bik instead (the first version) cost 2 s of black per movie.
What stays black after them is the main menu loading, which the logos used to cover.

## Field of view (2026-12-23)

bbport.ini `fov=<percent>` (70-130 in steps of 5; the new launcher's Graphics > Camera > Field
of view, and the port's in-game menu, General > Display, live). CalcSceneView's unconstrained path
turns the camera's FOV (degrees) into half the angle in radians with `vmulss <pi/360>(%rip)` at
image+0x2dc4fb (signature at +0x2dc4f2, unique); that constant is shared, so src/runtime_fov.c
points this one load at a float of the port's own in a page probe.c now allocates after the image
(and the ISA stubs), written before the game runs: pi/360 x percent/100. The overlay calls
runtime_fov_set(BbSettings fov) every present; an aligned 4-byte store, so the game thread never
reads half of it. Both M00 and M11 come from that tan, so the view widens in both directions
(Hor+ unchanged). Cameras with a constrained aspect ratio take their own branch at 16:9 (not
scaled); wider than 16:9 they share this path (patches.py's jmp), so cutscenes follow it there.
The log says `FOV: camera FOV at image+0x2dc4fb, N%`. Not built on Windows here: untested.

## The game's effects, switched live (2026-12-23)

UE3's GSystemSettings is at image+0x2620638 (the console's SCALE handler FSystemSettings::Exec at
image+0x1bc900 is called with it, image+0x10c2ac). FSystemSettings::LoadFromIni (image+0x1ba330)
names each setting with the address of its 4-byte UBOOL (FSystemSettingsData at object+8):
DynamicShadows +0x24, MotionBlur +0x34, DepthOfField +0x38, AmbientOcclusion +0x3c,
AmbientOcclusionHistory +0x40, FXAA +0x44, Bloom +0x50, QualityBloom +0x54, Distortion +0x58,
LensFlares +0x60, FogVolumes +0x64, CascadedShadows +0x68 (object offsets). The renderer checks them
as it builds each frame's post-process, so BbSettings::Effects (bbport.ini effect_motion_blur,
effect_dof, effect_ssao, effect_game_aa, effect_bloom, effect_distortion, effect_lens_flares; the old
CTR list is gone) are written there by bbport_overlay.cpp ApplyGameEffects every present: off = 0,
on again = the game's last value. The code at image+0x10c2ac and +0x1ba41c is checked first (this
build only). Menus: the port's in-game menu, Game > Effects; the new launcher, Graphics > Effects.
Untested on Windows. In the 2560x1080 gameplay capture the post chain is: #38 copy, #39 1280x540
downsample, #40/#46 640x270 (DOF with depth, bloom), separable blurs, #52 DOF gather, #53 the final
tonemap into the LDR target.

## Game resolution (2026-12-23)

The new launcher's Graphics > Picture > Game resolution (launcher.ini screen_size -> BB_SCREEN_SIZE ->
patches.py screen_size=WxH) offers, per Screen ratio, 16:9: 1080p (the PS4's), 1440p (2560x1440),
4K (3840x2160); 21:9: 2560x1080, 3440x1440, 3840x1600. The game sizes its back buffers and render
targets from GScreenWidth/Height, so a larger one draws natively at that size; Hor+ covers the 21:9
ones (16H/9W, a literal within 0.03%). The Windows launcher's start (GameSize) keeps a screen_size
of the chosen ratio's list, else the ratio's first. Not tested above 2560x1080: the game's GPU
memory for 4K render targets (4x 1080p) is unknown. The save note ("Saves to <profile> as you
change it") is now at the top of the fixed side panel.

## Trophy pop-ups (2026-12-23)

Already in the base: the game imports sceNpTrophyCreateContext / CreateHandle / RegisterContext /
UnlockTrophy / GetTrophyUnlockState / Destroy*, answered by src/runtime_services.c. An unlock is
saved to user/trophies/CUSA03528/unlocked.txt and shown by the overlay (bbgpu_notify ->
BbOverlay::Notify -> NoticeBox, 7 s at the top: the trophy's picture from sce_sys/trophy/trophy00.trp,
its grade, and its name and text when the launcher has written trophies.tsv with the player's trophy
key, else "Trophy #N"). The notice now uses the launcher's black and red, and the port's in-game
menu (General > Other) has "Show a test trophy" to see it. Not yet seen in a real unlock: a
main-menu-only run logs no "Runtime: trophies:" line (RegisterContext comes later, or not at all).
Settings (bbport.ini): `trophy_popups=1|0` (off: no notice; the unlock is still saved and logged)
and `trophy_position=top|top_left|top_right|bottom|bottom_left|bottom_right` (an edge's middle or a
corner; the notice slides in from that edge). In the port's in-game menu (General > Other: Trophy
pop-ups, Pop-up position) and the new launcher (Advanced). The test button shows a notice even with
pop-ups off (Notify's `always`).
Why no trophy unlocked before (2026-12-23): Deadpool's online setup (image+0x76a890: sysmodules
0x19/0x9d/0xa8/0xb2/0x1e, sceCommonDialogInitialize, sceNpSetContentRestriction, then
sceNpInGameMessageInitialize) returns early when sceNpInGameMessageInitialize is negative, and only
its end calls the trophy setup (image+0x76afa0: sysmodule 0xad, sceNpTrophyCreateContext /
CreateHandle / RegisterContext). The runtime answered it NP_SIGNED_OUT; it now returns a context id
(np_ingame_init, logged). Look for `Runtime: system module 0xad loaded` and `Runtime: trophies:` in
the log after the main menu.
Trophy names in the notice: the runtime reads user/trophies/CUSA03528/trophies.tsv when the game
registers. Only the Windows launcher wrote it; the new launcher now writes it too (WriteTrophyNames,
same format) whenever it decrypts the names (the Trophies page, and at every Play), only when it
changes. Checked with the player's own trophy00.trp and key: 51 names (0 P "Okay, you can sell the
game now", 1 B "The first one's free!").

## Open at the end of 2026-12-23

- Xbox button prompts: waiting for the owner's texture dump (`BB_DUMP_TEXTURES=out/textures`, then
  `python -m zipfile -c out/textures.zip out/textures/`). Plan: find the PlayStation button
  pictures by content hash, upload the port's own Xbox drawings in their place after the game's
  upload (Runtime::UploadImage with the port's buffer), setting Auto / PlayStation / Xbox. The dump is
  game art: never committed.
- FSR 3.1: investigated, not started. Findings in the project doc claude/fsr31-deadpool.md (the
  frame, the 96-byte camera block, what's missing). Suggested first step: FSR 3.1 as AA at the
  same size (trigger before post, Deadpool camera reader, scene-only jitter), to judge ghosting.

## Two editions: EU CUSA03528 and North America CUSA03245 (2026-12-24)

Both are 01.00 with the same executable: a North American repack's loaded image differs from the
European one in exactly the repack's 100 changed bytes (31 PSN/net imports stubbed with
`xor eax,eax; ret` / `mov eax,-1; ret`, and sceVideoOutSetFlipRate's rate 1 -> 0 at image+0x741aa1),
so a clean CUSA03245 dump has image a5ec3f24... too. game_check.py: IMAGES (the image's needs) x
EDITIONS (title -> content id, languages; NA: English, French, Spanish); the title comes from
param.sfo. Refused as 'modified': another image with either title, and any folder with
sce_sys/changeinfo/changeinfo.xml (also data-only repacks). The new launcher (game.h
GAME_TITLE_ID_2) accepts both, refuses a changeinfo folder on sight, and uses the dump's own title
for user/trophies/<title> and user/cache/<title> (TitleOf); the Windows launcher already followed
the folder's title (saves, cache, DLC, patches). The runtime takes its title from param.sfo. Not run
with a real CUSA03245 dump (none here); checked with the EU files under a US param.sfo.
Also: patches.py's constrained-aspect site is optional (a missing site is reported; the widescreen
writes stay), which fixed two ScreenSize tests failing since 2026-12-23.

## Xbox button prompts (2026-12-27)

From the owner's dump (BB_DUMP_TEXTURES, 1022 textures, all tile mode 13 = Thin1DThin: 8x8-block
micro tiles, blocks in x0 y0 x1 y1 x2 y2 order), the game's PlayStation button pictures are BC3
Unorm, one mip: Cross 64 and 32 px, Circle 64 and 32, Square, Triangle, L1, R2, the left stick,
the touchpad and Options (32 px). tools/make_xbox_prompts.py draws the port's own Xbox ones (A, B,
X, Y, LB, RT, LS, View, Menu; shapes and Barlow Condensed, OFL) and writes gpu/shim/
bbport_button_art.h (BC3 blocks in rows, and the XXH3 of each PlayStation picture's guest bytes).
TextureCache::RefreshImage (XboxPrompt) uploads that picture from the stream buffer in place of the
game's when bbport.ini button_prompts=xbox, or auto (the default) with an Xbox controller as player
1 (runtime_pad_is_xbox, SDL_GetGamepadType). Read at upload: a change shows on the next menu or
level. Log: "Button prompts: <name> -> Xbox". Added: the highlighted 64 px Circle (glow ring) -> a plain full-size B, to match A beside it (owner, 2026-12-27). Face buttons: the "brighter" style (light ring, dark disc, coloured letter). Second dump: L2 -> LT, the right stick (R) and R3 -> RS, the d-pad (up, down, right; 64 px, the pad set off for its arrow) -> a solid Xbox plus with the arm lit; View mirrored (back window top left). Not seen yet: R1, d-pad left,
the d-pad, Share; dump again on screens that show them and add their hashes to the tool.
The dump is game art: never committed (out/ is ignored).
Open (owner, 2026-12-27, "leave it for now"): the right stick (R) and R3 both show "RS", as Xbox
names both; Xbox's own glyphs tell them apart (arrows around the ring for moving it, a press mark
for clicking). Do the same for LS when L3 turns up. R1 and d-pad left never appeared in a dump.

## Buttons tab in the new launcher (2026-12-27)

Settings > Buttons (tab 6, after Controls): each of Deadpool's actions with both controllers' buttons (no text; Button prompts picks which comes first) and its first two keyboard/mouse keys (keycaps and a mouse drawn in KeyCap/MouseGlyph, from the default keys or bbport.ini key.* lines), drawn by the
launcher (not the game's art), as Xbox or PlayStation glyphs by Controls > Button prompts (Auto: the
first connected controller's SDL type). Nothing to change (no reset, not counted in Show changed);
rows are found by the search. Remapping stays in the old launcher. The layout, PS4: LS move, RS look,
R3 swap gun side, Cross jump, Square light, Triangle heavy, Circle counter/evade (teleport), L2
target lock / fine aim, R2 fire gun, L1 reload / interact / momentum, R1 throw gadget, d-pad up
look at, down switch gadget, left switch melee, right switch ranged, touchpad weapon select /
upgrades, Options pause. Sources: the game's manual (the actions), a PS3 guide (d-pad, face buttons;
its shoulders are the PS3's L1/R1 layout), and the game's own PS4 prompts (L1, L2, R2, R3 in the
texture dumps, R1 never), which match the Xbox-style shoulders. Not checked against the game's own
Settings > Controls screen yet.

## Hide HUD (2026-12-28, works: crosshair kept, pause menu shows, HUD stays hidden after it. First try returned early from DrawRecord and crashed: a C++ exception on bb:DrawRec)

The in-game menu's General > Other > Hide HUD or the launcher's Advanced > Hide HUD turns it on and
off (F1 did too, removed at the owner's wish); only in gameplay (runtime_in_gameplay, runtime_fps.c's
menu/gameplay state: the main menu hid too); saved as bbport.ini hide_hud (BbSettings::hide_hud).
vk_rasterizer.cpp records with no instances every draw into a display buffer after the 3D picture's copy (ps 2be2e1c1)
in the same pass: Scaleform's HUD, prompts and menus, except the crosshair (a 2D draw whose box is
small and centred: under 0.3 x 0.45 NDC, centre within 0.12 / 0.15). Menus over the 3D picture go too (the pause
menu, the main menu over its 3D backdrop) stay when they start with a full-screen 2D draw (ui_pass.menu:
from that draw to the end of the pass); pausing no longer turns Hide HUD off. The port's own overlay (trophy pop-ups,
FPS counter) is ImGui and stays.

## 720p game resolution (parked 2026-12-28)

Tried (60a9055, reverted): Game resolution 720p (1280x720; 21:9 1720x720) through screen_size. The
HUD and menus drew, but the 3D picture was black everywhere (main menu and gameplay); the log had no
warning (stencil sync saw the 1280x720 and 640x360 depth targets). 1440p and 4K work. Next step if
picked up: frame captures at 720p and 1080p in the same spot (BB_CAPTURE_TRIGGER=out/capture_trigger
BB_CAPTURE_DIR=out/capture, touch the trigger) to see which pass stops producing the picture.


## Cheats (2026-12-28, started)

First step: the cheat finder (src/runtime_cheatscan.c; in-game menu Cheats tab > Cheat finder (test)):
search the heap (CPU-only and GPU-visible ranges) and the image's data for a value as int, float, int64
or double (the first try, ints only, found DP points 5 times but Set changed nothing in the game), narrow with the next
value, set them (64 or fewer). With 16 or fewer left the log gives each address, the image pointers
before it (vtable) and pointer paths from the player's controller (runtime_mouse_controller). Plan:
DP points and ammo found this way, then cheats that find them again each level (in-game Cheats
section), trophies left alone while a cheat is on; then health, game speed.

DP points (found 2026-12-28): a float at +0x6e4 of [controller+0x118] (vtable image+0x1eb1440,
Deadpool's pawn): "changed by" +500 then -5000 left it and one other float (vtable at -0x30
image+0x20d5a80, not tied to the controller); Set stuck. The ints equal to the DP shown were copies.
src/runtime_cheats.c: Infinite DP points (kept at 999999) and Add 100,000 DP in the in-game menu's
the Cheats tab, applied in the pad's sampling (runtime_cheats_tick) through the controller mouse look
finds (runtime_player_controller: also for controller players, by the level's new object). The
in-game toggle isn't saved; the launcher's Cheats tab (tab 7) turns it on from the start
(bbport.ini cheat_infinite_dp=1, read by runtime_pad.c load_bindings).
While cheats were used in a session, trophy unlocks aren't saved (the game is told they worked).
Next: ammo (the finder's equal search on a gun's ammo), health, game speed.

[controller+0x118] isn't the pawn actor after all: a dump of its first 0x1000 bytes (Cheats tab > Log
Deadpool's data) across damage, momentum and shooting changed only +0x0cc, +0x318 (3 -> 4, a
counter), +0x6e4 (DP) and +0x700 (0 -> 65.55): a progress/stats object, not where health is. Next:
the finder's direction searches (Snapshot, then Went down / Went up / Unchanged, added for this)
for health and momentum.

Ammo (2026-12-28): "changed by -1" ends on ints that Set sticks to (999999 -> 999998 on the next
shot), but each search on the same gun ended at other addresses (0x100d710c48 / ca8, 0x60 apart, an
array of 0x30-byte records with 0x100000e at -0x20; later 0x1001eb90d8, 0x100d1b0a28). So the cheat
won't find it by address: the finder's "Watch what changes it" (a hardware write breakpoint, DR0, on
every thread; Windows) logs the instruction that writes it, to patch the decrement itself.
Watch works (2026-12-29: no freeze, 68 threads, writers logged). The first watched search had ended on
a float (-50.49, written ~600 times in a few seconds by image+0x508a1b) whose bits fell by 1 twice:
int searches now skip values outside -100000..10000000 (int_like), so floats can't pass as ints.
Found (2026-12-29): two shots in a row never kept the address, so: Snapshot, one shot, Changed by -1,
then Next search for the HUD's number (20): 4 left; watching the first logged one writer, image+0xaeccf6,
4 times for 4 shots. It's the end of a setter, image+0xaeccf0: mov [rdi+0x3a4],esi; jmp image+0xaecd00
(getter image+0xaecce0: mov eax,[rdi+0x3a4]). Infinite ammo (runtime_cheats_init, from probe.c after the
mouse hook): the setter's 16 bytes (checked) jump to a stub that keeps the old count when the new one is lower
and the flag is on; in-game Cheats > Guns, launcher Cheats tab (bbport.ini cheat_infinite_ammo=1). Untested.
Enemies' guns share the setter. EU eboot offsets; the NA one is only hooked if its bytes match there.
Gadgets (2026-12-29): grenades go through the ammo setter: with Infinite ammo on the count stays (owner's
test), so the cheat is "Infinite ammo and grenades". Before that test: a grenade search (Snapshot, throw, Changed by -1, Next search 4) left a
float (the HUD's copy; image+0x9730a0 is a Scaleform value setter) and two ints; one, 0x1008e670e4, sits in
an object laid out as the guns' (+0x3a4, same pointers at -0x364/-0x36c/-0x3a4/-0x3c4), so it may already
go through the ammo setter. Watch now covers the first 4 results (DR0-DR3) and logs which one each
writer wrote; cheat toggles are logged ("Cheats: infinite ammo on").
Launcher Cheats tab layout (the owner's rule, 2026-12-29): one switch row per cheat, no section headings.
Every future cheat follows it: a SwitchRow writing bbport.ini cheat_<name>=1, reset in Reset(7).

## Bindable keys (2026-12-28, untested in the game)

The launcher's Controls tab, Keyboard and mouse section, has the key rows again (Keys: moving,
fighting, guns and gadgets, look and switch, menus, camera; the old Keyboard tab's code): click a
box and press a key or mouse button, right-click clears, up to three per action, a key moves off its
old action. bbport.ini key.<action>= lines, only for actions that differ from the defaults.
In-game prompts follow them: tools/make_xbox_prompts.py also writes gpu/shim/bbport_key_art.h, a
picture for each of 108 keys (SDL scancode names) and 7 mouse inputs at 32 and 64 px (226, ~0.5 MB
of BC3). texture_cache.cpp asks runtime_key_for_prompt (runtime_pad.c) for the prompt's first key
(menus: Enter for OK when bound, the pause key for Back, Enter for Start) and uses its picture; no
picture or NULL (WASD unchanged, the mouse look) keeps the drawn default. Keys are read at start.


## Texture filtering and sharpness (2026-12-29, untested in the game)

Graphics > Textures: Texture filtering (bbport.ini anisotropy: 0 the game's own, 1 off, 2/4/8/16x) and
Texture sharpness (texture_sharpness: mip bias in tenths, -10 sharpest .. +10 softest). sampler.cpp
applies both to "world" samplers only: not depth compares, linear min filter, MaxLod > 0 (UI and
look-up textures keep theirs). Read when each sampler is made: a change needs a restart.
Next: shadow quality through GSystemSettings (image+0x2620638: MaxShadowResolution,
ShadowFilterQualityBias, DetailMode; offsets not known yet: dump the struct at run time and match
the defaults).

## Quality presets (2026-12-29, untested on Windows)
- Graphics tab settings (anisotropy, texture_sharpness, effect_*) are per-profile: in Settings, kProfileKeys and
  kPortKeys (mirrored into bbport.ini on Save). An existing bbport.ini's values land in the active profile on start.
- The Graphics tab opens with leaning preset tiles (PresetTiles, after the Vodka launcher's look): Low / Medium /
  High / Ultra / Custom. A tile sets the profile in use (ApplyPreset); the lit one is PresetOf(settings_), Custom
  for any other mix. The side card shows what the tile under the mouse (or the one in use) sets; the page title is
  "<Preset> preset" / "Your own mix" (+ " on your <graphics card>" when known).
  - Low: 1080p, 60 FPS, filtering Off, Softer, only FXAA and bloom on
  - Medium: 1080p, 60 FPS, 4x, game's sharpness, motion blur and lens flares off
  - High: 1440p, 60 FPS, 8x, game's sharpness, all effects on
  - Ultra: 4K, 120 FPS, 16x, Sharper, all effects on
  Sizes are the ratio's list index (21:9: 2560x1080 / 3440x1440 / 3840x1600).
- A first try (3c9b8e9) made these as profiles in <data>/profiles; replaced by the tiles, no longer made.
