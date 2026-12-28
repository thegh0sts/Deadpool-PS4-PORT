// SPDX-License-Identifier: GPL-2.0-or-later
#include "bbport_overlay.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <string>

#include <SDL3/SDL.h>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>
#include <miniz.h>
#include <ctime>
#include "bbport_counter.h"
#include "bbport_settings.h"
#include "core/debug_state.h"
#include "imgui.h"
#include "imgui_internal.h" // RegisterUserTexture: the trophy pictures
#include "imgui_impl_vulkan.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

// DejaVu Sans (Cyrillic), embedded (third_party/fonts, Bitstream Vera license), and the FPS counter's
// fonts, the launcher's (launcher/imgui/fonts, SIL Open Font License).
#ifdef _WIN32
#define BB_FONT_HIDDEN(name)
#else
#define BB_FONT_HIDDEN(name) ".hidden " name "\n"
#endif
#define BB_COUNTER_FONT(name, file)                                                                \
    ".balign 16\n" BB_FONT_HIDDEN(name) ".global " name "\n" name ":\n"                            \
    ".incbin \"" BB_COUNTER_FONT_DIR "/" file "\"\n" BB_FONT_HIDDEN(name "_end") ".global " name     \
    "_end\n" name "_end:\n"
#ifdef _WIN32
asm(".section .rdata,\"dr\"\n"
    ".balign 16\n"
    ".global bb_font_ttf\n"
    "bb_font_ttf:\n"
    ".incbin \"" BB_FONT_PATH "\"\n"
    ".global bb_font_ttf_end\n"
    "bb_font_ttf_end:\n"
    BB_COUNTER_FONT("bb_counter_number", "BarlowCondensed-ExtraBoldItalic.ttf")
    BB_COUNTER_FONT("bb_counter_title", "BarlowCondensed-Bold.ttf")
    BB_COUNTER_FONT("bb_counter_text", "Inter-SemiBold.ttf")
    ".text\n");
#else
asm(".section .rodata\n"
    ".balign 16\n"
    ".hidden bb_font_ttf\n"
    ".global bb_font_ttf\n"
    "bb_font_ttf:\n"
    ".incbin \"" BB_FONT_PATH "\"\n"
    ".hidden bb_font_ttf_end\n"
    ".global bb_font_ttf_end\n"
    "bb_font_ttf_end:\n"
    BB_COUNTER_FONT("bb_counter_number", "BarlowCondensed-ExtraBoldItalic.ttf")
    BB_COUNTER_FONT("bb_counter_title", "BarlowCondensed-Bold.ttf")
    BB_COUNTER_FONT("bb_counter_text", "Inter-SemiBold.ttf")
    ".previous\n");
#endif
extern "C" const unsigned char bb_font_ttf[];
extern "C" const unsigned char bb_font_ttf_end[];
extern "C" const unsigned char bb_counter_number[], bb_counter_number_end[], bb_counter_title[],
    bb_counter_title_end[], bb_counter_text[], bb_counter_text_end[];

namespace BbCounter {
float ProcessorLoad(); // bbport_counter.cpp
}

extern "C" void runtime_restart(void); // bb-probe (probe.c)
extern "C" void runtime_fov_set(int percent); // runtime_fov.c
extern "C" uintptr_t runtime_probe_image(uint64_t* size); // probe.c
extern "C" int runtime_game_entered(void);                     // probe.c
extern "C" int runtime_memory_writable(const void* p, uint64_t n); // probe.c

namespace BbOverlay {

namespace {

std::mutex imgui_mutex; // the ImGui context: window thread (input) and present thread
bool initialized = false;
std::atomic<bool> menu_open{false};
std::atomic<bool> pad_rescan_requested{false}; // SacredFire: the menu's "Rescan controllers"
bool l3_down = false, r3_down = false;
bool dirty = false; // settings changed while open: saved on close
float base_scale = 1.0f;

// The game's text dialog (ImeDialog, the character name), typed on the keyboard: drawn while it
// is open. In fullscreen the window title that showed it is not visible (issues #17, #19).
std::mutex prompt_mutex;
std::atomic<bool> prompt_active{false};
std::string prompt_title, prompt_text;

// v0.4: notices over the game (an unlocked trophy), one at a time, each for a few seconds, in the
// launcher's look: the trophy's picture, its grade, name and what it was for.
struct Notice {
    std::string title, name, detail;
    int kind = 0; // trophy grade: 1 bronze, 2 silver, 3 gold, 4 platinum, 0 unknown
    std::shared_ptr<std::vector<unsigned char>> rgba; // the picture, RGBA, icon_size x icon_size
    ImTextureData* texture = nullptr;                // made from rgba on the present thread
    std::chrono::steady_clock::time_point start{};
    unsigned id = 0; // for the log: each notice once
};
std::mutex notice_mutex;
std::deque<Notice> notices;
constexpr float kNoticeSeconds = 7.0f;
constexpr int kIconSize = 128;
std::vector<std::unique_ptr<ImTextureData>> notice_textures; // kept: a handful per session

/// An 8-bit, non-interlaced PNG (grey, RGB, grey+alpha, RGBA) to RGBA, scaled to kIconSize.
bool DecodePng(const unsigned char* png, size_t size, std::vector<unsigned char>& out) {
    if (size < 33 || std::memcmp(png, "\x89PNG\r\n\x1a\n", 8) != 0) return false;
    auto be32 = [](const unsigned char* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; };
    uint32_t w = 0, h = 0;
    int channels = 0;
    std::vector<unsigned char> idat;
    for (size_t at = 8; at + 12 <= size;) {
        const uint32_t len = be32(png + at);
        const unsigned char* type = png + at + 4;
        if (at + 12 + len > size) return false;
        const unsigned char* data = png + at + 8;
        if (!std::memcmp(type, "IHDR", 4) && len >= 13) {
            w = be32(data);
            h = be32(data + 4);
            const int depth = data[8], color = data[9], interlace = data[12];
            channels = color == 0 ? 1 : color == 2 ? 3 : color == 4 ? 2 : color == 6 ? 4 : 0;
            if (depth != 8 || interlace || !channels || !w || !h || w > 4096 || h > 4096) return false;
        } else if (!std::memcmp(type, "IDAT", 4)) {
            idat.insert(idat.end(), data, data + len);
        } else if (!std::memcmp(type, "IEND", 4)) {
            break;
        }
        at += 12 + len;
    }
    if (!channels || idat.empty()) return false;
    const size_t stride = size_t(w) * channels;
    std::vector<unsigned char> raw((stride + 1) * h);
    mz_ulong raw_size = mz_ulong(raw.size());
    if (mz_uncompress(raw.data(), &raw_size, idat.data(), mz_ulong(idat.size())) != MZ_OK || raw_size != raw.size()) return false;
    std::vector<unsigned char> pixels(stride * h);
    for (uint32_t y = 0; y < h; ++y) {
        const unsigned char filter = raw[y * (stride + 1)];
        const unsigned char* src = &raw[y * (stride + 1) + 1];
        unsigned char* row = &pixels[y * stride];
        const unsigned char* up = y ? &pixels[(y - 1) * stride] : nullptr;
        for (size_t x = 0; x < stride; ++x) {
            const int a = x >= size_t(channels) ? row[x - channels] : 0, b = up ? up[x] : 0,
                      c = up && x >= size_t(channels) ? up[x - channels] : 0;
            int v = src[x];
            switch (filter) {
            case 1: v += a; break;
            case 2: v += b; break;
            case 3: v += (a + b) / 2; break;
            case 4: {
                const int p = a + b - c, pa = std::abs(p - a), pb = std::abs(p - b), pc = std::abs(p - c);
                v += pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
                break;
            }
            default: break;
            }
            row[x] = (unsigned char)v;
        }
    }
    // Box filter down to kIconSize (trophy pictures are 240 x 240).
    out.assign(size_t(kIconSize) * kIconSize * 4, 0);
    for (int oy = 0; oy < kIconSize; ++oy) {
        for (int ox = 0; ox < kIconSize; ++ox) {
            const uint32_t x0 = ox * w / kIconSize, x1 = std::max(x0 + 1, (ox + 1) * w / kIconSize);
            const uint32_t y0 = oy * h / kIconSize, y1 = std::max(y0 + 1, (oy + 1) * h / kIconSize);
            uint32_t sum[4]{}, n = 0;
            for (uint32_t y = y0; y < y1; ++y) {
                for (uint32_t x = x0; x < x1; ++x, ++n) {
                    const unsigned char* px = &pixels[y * stride + x * channels];
                    const unsigned char r = px[0], g = channels >= 3 ? px[1] : px[0], bl = channels >= 3 ? px[2] : px[0];
                    const unsigned char al = channels == 4 ? px[3] : channels == 2 ? px[1] : 255;
                    sum[0] += r; sum[1] += g; sum[2] += bl; sum[3] += al;
                }
            }
            for (int k = 0; k < 4; ++k) out[(size_t(oy) * kIconSize + ox) * 4 + k] = (unsigned char)(sum[k] / n);
        }
    }
    return true;
}

/// The notice to draw now (its age in seconds), dropping finished ones. Present thread, with the
/// ImGui context: makes the picture's texture the first time.
Notice* CurrentNotice(float& age) {
    std::scoped_lock lock{notice_mutex};
    const auto now = std::chrono::steady_clock::now();
    while (!notices.empty()) {
        Notice& n = notices.front();
        if (n.start == std::chrono::steady_clock::time_point{}) {
            n.start = now;
        }
        age = std::chrono::duration<float>(now - n.start).count();
        if (age < kNoticeSeconds) {
            if (!n.texture && n.rgba && !n.rgba->empty()) {
                auto texture = std::make_unique<ImTextureData>();
                texture->Create(ImTextureFormat_RGBA32, kIconSize, kIconSize);
                std::memcpy(texture->GetPixels(), n.rgba->data(), n.rgba->size());
                texture->UsedRect = {0, 0, (unsigned short)kIconSize, (unsigned short)kIconSize};
                ImGui::RegisterUserTexture(texture.get());
                n.texture = texture.get();
                notice_textures.push_back(std::move(texture));
            }
            return &n;
        }
        notices.pop_front();
    }
    return nullptr;
}

// The launcher's palette (launcher/windows/launcher.cpp ApplyTheme).
const ImVec4 kMenuAccent{1.0f, 0.54f, 0.12f, 1.0f};
const ImVec4 kMenuGrey{0.58f, 0.61f, 0.70f, 1.0f};
const ImVec4 kMenuYellow{1.0f, 0.78f, 0.30f, 1.0f};
const ImVec4 kMenuText{0.92f, 0.93f, 0.96f, 1.0f};

void ApplyMenuTheme() {
    ImGuiStyle& st = ImGui::GetStyle();
    st.WindowRounding = 12.0f;
    st.ChildRounding = 8.0f;
    st.FrameRounding = 6.0f;
    st.PopupRounding = 8.0f;
    st.GrabRounding = 6.0f;
    st.TabRounding = 6.0f;
    st.ScrollbarRounding = 8.0f;
    st.WindowPadding = ImVec2(16.0f, 12.0f);
    st.FramePadding = ImVec2(10.0f, 5.0f);
    st.ItemSpacing = ImVec2(10.0f, 7.0f);
    st.WindowBorderSize = 1.0f;
    st.TabBarOverlineSize = 2.0f;
    st.SeparatorTextBorderSize = 2.0f;
    st.WindowTitleAlign = ImVec2(0.0f, 0.5f);
    ImVec4* c = st.Colors;
    const ImVec4 bg{0.067f, 0.075f, 0.102f, 0.96f}, panel{0.098f, 0.110f, 0.149f, 1.0f}, card{0.118f, 0.133f, 0.188f, 1.0f},
        frame{0.149f, 0.169f, 0.231f, 1.0f}, hover{0.184f, 0.208f, 0.314f, 1.0f}, active{0.220f, 0.251f, 0.388f, 1.0f},
        border{0.173f, 0.192f, 0.259f, 1.0f};
    c[ImGuiCol_Text] = kMenuText;
    c[ImGuiCol_TextDisabled] = ImVec4(0.45f, 0.48f, 0.56f, 1.0f);
    c[ImGuiCol_WindowBg] = bg;
    c[ImGuiCol_PopupBg] = panel;
    c[ImGuiCol_Border] = border;
    c[ImGuiCol_TitleBg] = ImVec4(0.16f, 0.11f, 0.24f, 1.0f);
    c[ImGuiCol_TitleBgActive] = ImVec4(0.16f, 0.11f, 0.24f, 1.0f);
    c[ImGuiCol_TitleBgCollapsed] = panel;
    c[ImGuiCol_FrameBg] = frame;
    c[ImGuiCol_FrameBgHovered] = hover;
    c[ImGuiCol_FrameBgActive] = active;
    c[ImGuiCol_Button] = frame;
    c[ImGuiCol_ButtonHovered] = hover;
    c[ImGuiCol_ButtonActive] = active;
    c[ImGuiCol_CheckMark] = kMenuAccent;
    c[ImGuiCol_SliderGrab] = kMenuAccent;
    c[ImGuiCol_SliderGrabActive] = ImVec4(1.0f, 0.63f, 0.26f, 1.0f);
    c[ImGuiCol_Header] = ImVec4(1.0f, 0.54f, 0.12f, 0.20f);
    c[ImGuiCol_HeaderHovered] = ImVec4(1.0f, 0.54f, 0.12f, 0.32f);
    c[ImGuiCol_HeaderActive] = ImVec4(1.0f, 0.54f, 0.12f, 0.45f);
    c[ImGuiCol_Separator] = border;
    c[ImGuiCol_Tab] = panel;
    c[ImGuiCol_TabHovered] = hover;
    c[ImGuiCol_TabSelected] = card;
    c[ImGuiCol_TabSelectedOverline] = kMenuAccent;
    c[ImGuiCol_TabDimmed] = panel;
    c[ImGuiCol_TabDimmedSelected] = card;
    c[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_ScrollbarGrab] = hover;
    c[ImGuiCol_ResizeGrip] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_NavCursor] = kMenuAccent;
    c[ImGuiCol_PlotHistogram] = kMenuAccent;
}

/// A section title in the accent colour.
void MenuSection(const char* label) {
    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Text, kMenuAccent);
    ImGui::SeparatorText(label);
    ImGui::PopStyleColor();
}

// Present rate for the FPS counter.
std::chrono::steady_clock::time_point last_present{};
float frame_ms_avg = 0.0f;
// The counter's card (bbport_counter.h): the last frame times, and the numbers read twice a second.
constexpr ImU32 CounterAccent = IM_COL32(215, 38, 46, 255); // the launcher's red (#D7262E)
std::array<float, 60> frame_times{};
std::size_t frame_time_next = 0;
BbCounter::Fonts counter_fonts{};
const Vulkan::Instance* counter_instance = nullptr;

float PixelDensity(SDL_WindowID id);

void SetOpen(bool value) {
    if (menu_open.exchange(value) == value) {
        return;
    }
    // The system cursor shows over the menu (window.cpp); ImGui learns where it is now, not at
    // the next motion: mouse motion is not passed on while the menu is closed.
    if (value) {
        if (SDL_Window* window = SDL_GetMouseFocus()) {
            float x = 0.0f, y = 0.0f;
            SDL_GetMouseState(&x, &y);
            const float density = PixelDensity(SDL_GetWindowID(window));
            ImGui::GetIO().AddMousePosEvent(x * density, y * density);
        }
    }
    if (!value && dirty) {
        dirty = false;
        BbSettings::Save();
    }
}

ImGuiKey KeyFromSdl(SDL_Keycode key) {
    switch (key) {
    case SDLK_TAB: return ImGuiKey_Tab;
    case SDLK_LEFT: return ImGuiKey_LeftArrow;
    case SDLK_RIGHT: return ImGuiKey_RightArrow;
    case SDLK_UP: return ImGuiKey_UpArrow;
    case SDLK_DOWN: return ImGuiKey_DownArrow;
    case SDLK_PAGEUP: return ImGuiKey_PageUp;
    case SDLK_PAGEDOWN: return ImGuiKey_PageDown;
    case SDLK_HOME: return ImGuiKey_Home;
    case SDLK_END: return ImGuiKey_End;
    case SDLK_DELETE: return ImGuiKey_Delete;
    case SDLK_BACKSPACE: return ImGuiKey_Backspace;
    case SDLK_SPACE: return ImGuiKey_Space;
    case SDLK_RETURN: return ImGuiKey_Enter;
    case SDLK_KP_ENTER: return ImGuiKey_KeypadEnter;
    case SDLK_ESCAPE: return ImGuiKey_Escape;
    case SDLK_LCTRL: return ImGuiKey_LeftCtrl;
    case SDLK_RCTRL: return ImGuiKey_RightCtrl;
    case SDLK_LSHIFT: return ImGuiKey_LeftShift;
    case SDLK_RSHIFT: return ImGuiKey_RightShift;
    case SDLK_LALT: return ImGuiKey_LeftAlt;
    case SDLK_RALT: return ImGuiKey_RightAlt;
    default: return ImGuiKey_None;
    }
}

ImGuiKey KeyFromGamepad(u8 button) {
    switch (button) {
    case SDL_GAMEPAD_BUTTON_SOUTH: return ImGuiKey_GamepadFaceDown;
    case SDL_GAMEPAD_BUTTON_EAST: return ImGuiKey_GamepadFaceRight;
    case SDL_GAMEPAD_BUTTON_WEST: return ImGuiKey_GamepadFaceLeft;
    case SDL_GAMEPAD_BUTTON_NORTH: return ImGuiKey_GamepadFaceUp;
    case SDL_GAMEPAD_BUTTON_DPAD_UP: return ImGuiKey_GamepadDpadUp;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return ImGuiKey_GamepadDpadDown;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return ImGuiKey_GamepadDpadLeft;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return ImGuiKey_GamepadDpadRight;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return ImGuiKey_GamepadL1;
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return ImGuiKey_GamepadR1;
    case SDL_GAMEPAD_BUTTON_START: return ImGuiKey_GamepadStart;
    case SDL_GAMEPAD_BUTTON_BACK: return ImGuiKey_GamepadBack;
    default: return ImGuiKey_None;
    }
}

float PixelDensity(SDL_WindowID id) {
    SDL_Window* window = SDL_GetWindowFromID(id);
    const float density = window ? SDL_GetWindowPixelDensity(window) : 1.0f;
    return density > 0.0f ? density : 1.0f;
}

// Marks the settings dirty when a widget changed them.
template <typename T>
void Store(std::atomic<T>& target, T value, bool changed) {
    if (changed) {
        target = value;
        dirty = true;
    }
}

// The widget runs before `v` is read: in one call, the order the arguments are evaluated in is
// unspecified (GCC went right to left; clang, the Windows build, left to right stored the old value).
// deadpool-port: the cheat finder (src/runtime_cheatscan.c), to find where the game keeps a number it
// shows (DP points, ammo): search for the value, change it in the game, search again, then set it.
extern "C" int runtime_cheat_search(int32_t value, int next);
extern "C" int runtime_cheat_busy(void);
extern "C" long runtime_cheat_count(void);
extern "C" int runtime_cheat_set(int32_t value);
extern "C" int runtime_cheat_has_snapshot(void);
extern "C" int runtime_cheat_direction(int which);
extern "C" int runtime_cheat_watch(int on);
extern "C" int runtime_cheat_watching(void);
void Hint(const char* text);
// deadpool-port: cheats (src/runtime_cheats.c). Not saved: each start begins without them.
extern "C" void runtime_cheat_infinite_dp(int on);
extern "C" int runtime_cheat_infinite_dp_on(void);
extern "C" void runtime_cheat_add_dp(int amount);
extern "C" int runtime_cheat_dp(void);
extern "C" int runtime_cheats_used(void);
extern "C" void runtime_cheat_infinite_ammo(int on);
extern "C" int runtime_cheat_infinite_ammo_on(void);
extern "C" int runtime_cheat_ammo_ready(void);
extern "C" void runtime_cheat_dump_pawn(void);
void Cheats() {
    MenuSection(BbSettings::MenuText("DP points", "Очки DP"));
    bool infinite = runtime_cheat_infinite_dp_on() != 0;
    if (ImGui::Checkbox(BbSettings::MenuText("Infinite DP points", "Бесконечные очки DP"), &infinite)) runtime_cheat_infinite_dp(infinite);
    if (ImGui::Button(BbSettings::MenuText("Add 100,000 DP", "Добавить 100 000 DP"))) runtime_cheat_add_dp(100000);
    const int dp = runtime_cheat_dp();
    ImGui::SameLine();
    if (dp >= 0) ImGui::Text(BbSettings::MenuText("DP now: %d", "Сейчас DP: %d"), dp);
    else ImGui::TextUnformatted(BbSettings::MenuText("(in a level)", "(в уровне)"));
    MenuSection(BbSettings::MenuText("Guns", "Оружие"));
    bool ammo = runtime_cheat_infinite_ammo_on() != 0;
    ImGui::BeginDisabled(!runtime_cheat_ammo_ready());
    if (ImGui::Checkbox(BbSettings::MenuText("Infinite ammo and grenades", "Бесконечные патроны и гранаты"), &ammo)) runtime_cheat_infinite_ammo(ammo);
    ImGui::EndDisabled();
    Hint(BbSettings::MenuText(runtime_cheats_used()
                                  ? "Cheats were used: trophies won't unlock until you restart the game."
                                  : "Using a cheat stops trophies unlocking until you restart the game. Not saved.",
                              runtime_cheats_used()
                                  ? "Читы использованы: трофеи не будут открываться до перезапуска игры."
                                  : "С читами трофеи не открываются до перезапуска игры. Не сохраняется."));
    MenuSection(BbSettings::MenuText("Deadpool's data (test)", "Данные Дэдпула (тест)"));
    if (ImGui::Button(BbSettings::MenuText("Log Deadpool's data", "Записать данные Дэдпула"))) runtime_cheat_dump_pawn();
    Hint(BbSettings::MenuText("For finding the next cheats: press once, then take some damage (or fill momentum, or fire), "
                              "press again. The log lists what changed in between.",
                              "Для поиска новых читов: нажмите, получите урон (или заполните шкалу, выстрелите), нажмите "
                              "снова. В журнале: что изменилось."));
}
void CheatFinder() {
    MenuSection(BbSettings::MenuText("Cheat finder (test)", "Поиск значений (тест)"));
    static int value = 0, set_to = 999999;
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 10.0f);
    ImGui::InputInt(BbSettings::MenuText("Value", "Значение"), &value, 0, 0);
    const bool busy = runtime_cheat_busy() != 0;
    const long count = runtime_cheat_count();
    ImGui::BeginDisabled(busy);
    if (ImGui::Button(BbSettings::MenuText("New search", "Новый поиск"))) runtime_cheat_search(value, 0);
    ImGui::SameLine();
    ImGui::BeginDisabled(count <= 0);
    if (ImGui::Button(BbSettings::MenuText("Next search", "Следующий поиск"))) runtime_cheat_search(value, 1);
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    // When the number shown isn't stored as shown: a snapshot, then what changed by the amount it changed.
    static int by = 500;
    const bool snap = runtime_cheat_has_snapshot() != 0;
    ImGui::BeginDisabled(busy);
    if (ImGui::Button(BbSettings::MenuText("Snapshot", "Снимок"))) runtime_cheat_search(0, 2);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 6.0f);
    ImGui::InputInt("##by", &by, 0, 0);
    ImGui::SameLine();
    ImGui::BeginDisabled(!snap && count <= 0);
    if (ImGui::Button(BbSettings::MenuText("Changed by", "Изменилось на"))) runtime_cheat_search(by, 3);
    // Not knowing the number at all (health, momentum): which way it went.
    if (ImGui::Button(BbSettings::MenuText("Went down", "Уменьшилось"))) runtime_cheat_direction(-1);
    ImGui::SameLine();
    if (ImGui::Button(BbSettings::MenuText("Went up", "Увеличилось"))) runtime_cheat_direction(1);
    ImGui::SameLine();
    ImGui::BeginDisabled(snap);
    if (ImGui::Button(BbSettings::MenuText("Unchanged", "Не изменилось"))) runtime_cheat_direction(0);
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    if (busy) {
        ImGui::TextUnformatted(BbSettings::MenuText("Searching...", "Поиск..."));
    } else if (snap) {
        ImGui::TextUnformatted(BbSettings::MenuText("Snapshot taken: change the number, then Changed by", "Снимок сделан"));
    } else if (count >= 0) {
        ImGui::Text(BbSettings::MenuText("%ld found", "Найдено: %ld"), count);
    }
    if (count > 0 && count <= 64 && !busy) {
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 10.0f);
        ImGui::InputInt(BbSettings::MenuText("Set to", "Записать"), &set_to, 0, 0);
        ImGui::SameLine();
        if (ImGui::Button(BbSettings::MenuText("Set", "Записать##set"))) runtime_cheat_set(set_to);
        // What writes it: the instruction that takes ammo off, to patch for every gun.
        const bool watching = runtime_cheat_watching() != 0;
        if (ImGui::Button(watching ? BbSettings::MenuText("Stop watching", "Остановить")
                                   : BbSettings::MenuText("Watch what changes it", "Следить за записью")))
            runtime_cheat_watch(watching ? 0 : 1);
    }
    Hint(BbSettings::MenuText("Type the number the game shows (your DP points, a gun's ammo) and press New search. Change it "
                              "in the game (spend or earn some, fire a shot), type the new number and press Next search; "
                              "repeat until a few are left. Set writes a number to them. Each step goes in the log.",
                              "Введите число из игры (очки DP, патроны) и нажмите «Новый поиск». Измените его в игре, "
                              "введите новое и нажмите «Следующий поиск», пока не останется немного. «Записать» "
                              "записывает число. Каждый шаг в журнале."));
}

void Checkbox(const char* label, std::atomic<bool>& value) {
    bool v = value;
    const bool changed = ImGui::Checkbox(label, &v);
    Store(value, v, changed);
}

void Slider(const char* label, std::atomic<float>& value, float lo, float hi) {
    float v = value;
    const bool changed = ImGui::SliderFloat(label, &v, lo, hi, "%.2f");
    Store(value, v, changed);
}

void Hint(const char* text) {
    ImGui::SameLine();
    ImGui::TextDisabled("(?)");
    if (ImGui::BeginItemTooltip()) {
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 30.0f);
        ImGui::TextUnformatted(text);
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
}

void Menu() {
    auto& s = BbSettings::Get();
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    // Where it was moved last (bbport.ini menu_pos, a fraction of the screen), kept on screen.
    ImVec2 pos(viewport->WorkPos.x + 40.0f * base_scale, viewport->WorkPos.y + 40.0f * base_scale);
    if (s.menu_x >= 0.0f && s.menu_y >= 0.0f) {
        const float margin = 80.0f * base_scale;
        pos.x = viewport->WorkPos.x +
                std::clamp(s.menu_x * viewport->WorkSize.x, 0.0f, std::max(viewport->WorkSize.x - margin, 0.0f));
        pos.y = viewport->WorkPos.y +
                std::clamp(s.menu_y * viewport->WorkSize.y, 0.0f, std::max(viewport->WorkSize.y - margin, 0.0f));
    }
    ImGui::SetNextWindowPos(pos, ImGuiCond_Appearing);
    ImGui::SetNextWindowSize(ImVec2(620.0f * base_scale, 0.0f), ImGuiCond_Appearing);
    bool keep_open = true;
    // SacredFire: the menu title.
    if (!ImGui::Begin(
            BbSettings::MenuText("Deadpool PS4 Port  ·  Insert / L3+R3###bbport_settings",
                                 "Deadpool PS4 Port  ·  Insert / L3+R3###bbport_settings"),
            &keep_open, ImGuiWindowFlags_NoCollapse)) {
        ImGui::End();
        return;
    }
    // Moved: remembered (saved with the settings when the menu closes).
    if (!ImGui::IsWindowAppearing() && viewport->WorkSize.x > 0.0f && viewport->WorkSize.y > 0.0f) {
        const ImVec2 at = ImGui::GetWindowPos();
        const float fx = (at.x - viewport->WorkPos.x) / viewport->WorkSize.x;
        const float fy = (at.y - viewport->WorkPos.y) / viewport->WorkSize.y;
        if (std::abs(at.x - pos.x) >= 1.0f || std::abs(at.y - pos.y) >= 1.0f) {
            s.menu_x = fx;
            s.menu_y = fy;
            dirty = true;
        }
    }
    ImGui::TextColored(kMenuGrey, BbSettings::MenuText("%.0f FPS  (%.1f ms)", "%.0f FPS  (%.1f мс)"),
                       frame_ms_avg > 0.0f ? 1000.0f / frame_ms_avg : 0.0f, frame_ms_avg);

    // sacredfire: bbport's temporal upscalers, reactive mask and output scaling read the scene of
    // the game bbport was built for and stay off here (bbport_settings.cpp); their sections show
    // only with BB_UPSCALER_MENU=1, for experiments.
    static const bool upscaler_menu = std::getenv("BB_UPSCALER_MENU") != nullptr;
    if (upscaler_menu) {
    ImGui::SeparatorText(BbSettings::MenuText("Temporal upscaler", "Временной апскейлер"));
    const char* upscalers[] = {
        BbSettings::MenuText("Off", "Выкл"), "FSR 3.1", "FSR 4 (INT8)", "FSR 4.1.1 (INT8)",
        BbSettings::MenuText("TAA (native anti-aliasing)", "TAA (нативное сглаживание)")};
    static const char* later[] = {"DLSS", "XeSS"};
    int upscaler = s.upscaler;
    if (ImGui::BeginCombo(BbSettings::MenuText("Upscaler", "Апскейлер"), upscalers[upscaler])) {
        for (int i = 0; i < BbSettings::UpscalerCount; ++i) {
            const bool supported = i == BbSettings::UpscalerFsr4     ? s.fsr4_supported.load()
                                   : i == BbSettings::UpscalerFsr411 ? s.fsr411_supported.load()
                                                                     : true;
            ImGui::BeginDisabled(!supported);
            if (ImGui::Selectable(upscalers[i], i == upscaler)) {
                Store(s.upscaler, i, true);
            }
            ImGui::EndDisabled();
            if (!supported) {
                ImGui::SameLine();
                ImGui::TextDisabled("%s", BbSettings::MenuText("— not supported by this GPU",
                                                         "— не поддерживается видеокартой"));
            }
        }
        for (const char* name : later) {
            ImGui::BeginDisabled();
            ImGui::Selectable(name, false);
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::TextDisabled("%s", BbSettings::MenuText("— in development", "— в работе"));
        }
        ImGui::EndCombo();
    }
    if (const char* problem = s.fsr4_problem.load()) {
        ImGui::PushTextWrapPos();
        ImGui::TextColored(ImVec4(1.0f, 0.5f, 0.3f, 1.0f),
                           BbSettings::MenuText("FSR 4 unavailable: %s", "FSR 4 недоступен: %s"),
                           problem);
        if (!BbSettings::IsFsr4(s.upscaler))
            ImGui::TextUnformatted(BbSettings::MenuText(
                "The mode selected above is active. You can select FSR 4 again.",
                "Активен режим, выбранный выше. FSR 4 можно выбрать снова."));
        ImGui::PopTextWrapPos();
    }
    if (BbSettings::IsFsr4(s.upscaler)) {
        if (s.upscaler == BbSettings::UpscalerFsr411) {
            Hint(BbSettings::MenuText(
                "FSR 4.1.1 in INT8 mode: the model from AMD's 4.1.1 DLL, reproduced in Vulkan "
                "(output matches the DLL). One model for Native through Performance and another "
                "for Ultra Performance. Assets: tools/fsr4cap/build_assets.sh (requires the DLL "
                "and Proton).",
                "FSR 4.1.1 в режиме INT8: модель из DLL AMD 4.1.1, воспроизведённая в Vulkan "
                "(результат совпадает с DLL). Одна модель для Native..Performance и отдельная "
                "для Ultra Performance. Ассеты: tools/fsr4cap/build_assets.sh (нужны DLL и "
                "Proton)."));
        } else {
            Hint(BbSettings::MenuText(
                "FSR 4 in INT8 mode (v07 model from AMD FidelityFX SDK sources). Higher quality "
                "than FSR 3.1, but the pass is more demanding. Changing the preset rebuilds the "
                "model (a brief pause). Assets: tools/fetch_fsr4_assets.sh.",
                "FSR 4 в режиме INT8 (модель v07 из исходников AMD FidelityFX SDK). Качество выше, "
                "чем у FSR 3.1, но проход тяжелее. Смена пресета пересобирает модель (короткая "
                "пауза). Ассеты: tools/fetch_fsr4_assets.sh."));
        }
        Checkbox(BbSettings::MenuText("FSR 4: auto exposure", "FSR 4: авто-экспозиция"),
                 s.fsr4_auto_exposure);
        Checkbox(BbSettings::MenuText("FSR 4: invert jitter sign", "FSR 4: обратный знак jitter"),
                 s.fsr4_invert_jitter);
        Hint(BbSettings::MenuText(
            "For diagnosing ghosting: the FSR 4 network normalizes color by exposure and uses "
            "it to decide when to discard previous frames. Changes apply immediately, without a "
            "restart.",
            "Проверка при гостинге: сеть FSR 4 нормирует цвет по экспозиции и по ней решает, "
            "когда отбросить прошлые кадры. Меняются сразу, без перезапуска."));
    }
    const bool upscaler_on = s.upscaler != BbSettings::UpscalerOff;
    const bool taa = s.upscaler == BbSettings::UpscalerTaa;
    ImGui::BeginDisabled(!upscaler_on);
    ImGui::BeginDisabled(taa);
    int preset = taa ? BbSettings::NativeAA : s.preset.load();
    char preset_label[64];
    std::snprintf(preset_label, sizeof(preset_label), "%s (x%.1f)", BbSettings::PresetName(preset),
                  BbSettings::PresetScale(preset));
    if (ImGui::BeginCombo(BbSettings::MenuText("Preset", "Пресет"), preset_label)) {
        for (int i = 0; i < BbSettings::PresetCount; ++i) {
            char label[64];
            const float scale = BbSettings::PresetScale(i);
            const int output = s.output_res;
            std::snprintf(
                label, sizeof(label),
                BbSettings::MenuText("%s (x%.1f, render %dx%d)", "%s (x%.1f, рендер %dx%d)"),
                BbSettings::PresetName(i), scale,
                int(std::lround(BbSettings::OutputWidths[output] / scale / 2) * 2),
                int(std::lround(BbSettings::OutputHeights[output] / scale / 2) * 2));
            if (ImGui::Selectable(label, i == preset)) {
                Store(s.preset, i, true);
            }
        }
        ImGui::EndCombo();
    }
    ImGui::EndDisabled();
    if (taa) {
        ImGui::TextWrapped("%s", BbSettings::MenuText(
            "TAA anti-aliases the scene at output resolution, without an FSR model or upscaling. "
            "Your saved FSR preset is restored when you select FSR.",
            "TAA сглаживает сцену в разрешении вывода, без модели FSR и апскейлинга. "
            "Сохранённый пресет FSR восстановится при выборе FSR."));
    }
    ImGui::Text(
        BbSettings::MenuText("Active scene render: %d x %d", "Активный рендер сцены: %d x %d"),
        s.active_render_width.load(), s.active_render_height.load());
    if (BbSettings::FixedRenderSession()) {
        ImGui::Text(BbSettings::MenuText("Startup preset: %s", "Пресет при запуске: %s"),
                    BbSettings::PresetName(s.startup_preset));
        if (const char* automatic = std::getenv("BB_AUTO_RENDER_RES");
            automatic && automatic[0] == '1') {
            Hint(BbSettings::MenuText(
                "When output is not 1080p, the entire game renders at the preset resolution "
                "(startup patch): "
                "this is fastest on Steam Deck and weaker GPUs. Preset or output resolution "
                "changes "
                "require a restart. Enable Live resolution changes below to change them without "
                "restarting (post-processing then stays at 1080p, which is slower).",
                "При выводе не 1080p вся игра рисуется в разрешении пресета (патч при запуске): "
                "это быстрее всего на Steam Deck и слабых GPU. Смена пресета или разрешения "
                "вывода — после перезапуска. Пункт «Смена разрешения на лету» ниже включает "
                "смену без перезапуска (постобработка тогда остаётся в 1080p, медленнее)."));
        } else {
            Hint(BbSettings::MenuText(
                "BB_RENDER_RES fixes the scene size at startup. Remove this explicit environment "
                "variable to change resolution and presets without restarting the game.",
                "BB_RENDER_RES фиксирует размер сцены при запуске. Уберите эту явную переменную "
                "для смены разрешения и пресетов без перезапуска игры."));
        }
    } else {
        Hint(BbSettings::MenuText(
            "Native AA: FSR acts as anti-aliasing. Other presets reduce the scene render "
            "resolution "
            "relative to the output. The UI renders at output resolution. "
            "The preset applies from the next frame without restarting the game.",
            "Native AA: FSR работает как сглаживание. Остальные пресеты уменьшают разрешение "
            "отрисовки сцены относительно вывода. Интерфейс рисуется в разрешении вывода. "
            "Пресет применяется со следующего кадра без перезапуска игры."));
    }
    Checkbox(BbSettings::MenuText("Sharpening (RCAS)", "Резкость (RCAS)"), s.sharpen);
    ImGui::BeginDisabled(!s.sharpen);
    Slider(BbSettings::MenuText("Sharpness", "Сила резкости"), s.sharpness, 0.0f, 2.0f);
    Hint(BbSettings::MenuText(
        "Up to 1: the upscaler's own sharpening (RCAS). Above 1 adds another RCAS pass. "
        "Ctrl+click the slider to enter an exact value.",
        "До 1 — резкость самого апскейлера (RCAS). Выше 1 добавляется ещё один проход RCAS. "
        "Ctrl+клик по ползунку — ввести точное значение."));
    ImGui::EndDisabled();
    Checkbox(BbSettings::MenuText("Subpixel jitter", "Субпиксельный сдвиг (jitter)"), s.jitter);
    Hint(BbSettings::MenuText(
        "Each frame shifts the scene by a fraction of a pixel, letting the upscaler reconstruct "
        "more detail from multiple frames. Without it, only history-based anti-aliasing remains.",
        "Каждый кадр сцена сдвигается на долю пикселя, и апскейлер собирает из нескольких "
        "кадров больше деталей. Без него получается только сглаживание по истории."));

    ImGui::SeparatorText(BbSettings::MenuText("Reactive mask", "Маска реактивности"));
    ImGui::BeginDisabled(taa);
    Checkbox(BbSettings::MenuText("Enable mask", "Включить маску"), s.reactive);
    Hint(BbSettings::IsFsr4(s.upscaler)
             ? BbSettings::MenuText(
                   "Marks transparent effects (haze, light, water, particles). FSR 4 takes no "
                   "mask itself: its output is blended with the current frame there, so the "
                   "effects do not drag previous frames along.",
                   "Помечает прозрачные эффекты (дымку, свет, воду, частицы). FSR 4 сам маску не "
                   "принимает: там его результат смешивается с текущим кадром, и эффекты не "
                   "тянут за собой прошлые кадры.")
             : BbSettings::MenuText(
                   "Marks transparent effects (particles, haze) so the upscaler relies less on "
                   "previous frames. Reduces trails behind effects, but shimmering returns "
                   "underneath them.",
                   "Помечает прозрачные эффекты (частицы, дымку), чтобы апскейлер меньше "
                   "опирался на прошлые кадры. Меньше шлейфов за эффектами, но под ними "
                   "возвращается дрожание."));
    ImGui::BeginDisabled(!s.reactive);
    Slider(BbSettings::MenuText("Scale", "Масштаб"), s.reactive_scale, 0.0f, 4.0f);
    Slider(BbSettings::MenuText("Threshold", "Порог"), s.reactive_threshold, 0.0f, 1.0f);
    Slider(BbSettings::MenuText("Maximum", "Максимум"), s.reactive_max, 0.0f, 1.0f);
    bool show_mask = s.debug_view == BbSettings::DebugReactive;
    if (ImGui::Checkbox(BbSettings::MenuText("Show mask (debug)", "Показать маску (отладка)"),
                        &show_mask)) {
        s.debug_view = show_mask ? BbSettings::DebugReactive : BbSettings::DebugNone;
    }
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    Checkbox(BbSettings::MenuText("Character motion vectors", "Векторы движения персонажей"),
             s.object_motion);
    Hint(BbSettings::MenuText(
        "Accurate vectors for animated objects: clothing and weapons break up less "
        "during movement. The static scene does not get an additional pass. "
        "Changes apply after restarting the game.",
        "Точные векторы для анимированных объектов: одежда и оружие меньше рассыпаются "
        "при движении. Статичная сцена не получает дополнительный проход. "
        "Изменение применяется после перезапуска игры."));
    bool show_motion = s.debug_view == BbSettings::DebugMotion;
    if (ImGui::Checkbox(BbSettings::MenuText("Show motion vectors (debug)",
                                             "Показать векторы движения (отладка)"),
                        &show_motion)) {
        s.debug_view = show_motion ? BbSettings::DebugMotion : BbSettings::DebugNone;
    }
    Hint(BbSettings::MenuText(
        "Red/green: horizontal/vertical motion (8 pixels = full brightness). "
        "Blue: the pixel received an accurate object vector, not just camera motion. "
        "The upscaler treats a moving object with no blue or red/green as "
        "stationary, causing trails.",
        "Красный/зелёный: движение по горизонтали/вертикали (8 пикселей = полная яркость). "
        "Синий: пиксель получил точный вектор объекта, а не только движение камеры. "
        "Движущийся предмет без синего и без красного/зелёного апскейлер считает "
        "неподвижным, отсюда шлейф."));
    ImGui::EndDisabled(); // upscaler off

    ImGui::SeparatorText(BbSettings::MenuText("Output resolution", "Разрешение вывода"));
    // v0.3 native ultrawide (by tcosi): one selector sets the aspect and the output
    // together, so they can never mismatch; run.py prepares the matching assets.
    {
        static const char* entries[] = {"16:9 — 1280 x 720", "16:9 — 1920 x 1080", "16:9 — 2560 x 1440", "16:9 — 3840 x 2160",
                                        "21:9 UltraWide — 2560 x 1080", "21:9 UltraWide — 3440 x 1440", "32:9 Super UltraWide — 5120 x 1440"};
        static const int aspects[] = {0, 0, 0, 0, 1, 1, 2};
        static_assert(sizeof(entries) / sizeof(entries[0]) == BbSettings::OutputCount, "outputs match settings");
        int current = std::clamp(s.output_res.load(), 0, BbSettings::OutputCount - 1);
        if (ImGui::BeginCombo(BbSettings::MenuText("Aspect / output (restart required)",
                                                   "Aspecto / salida (tras reiniciar)"),
                              entries[current])) {
            for (int i = 0; i < BbSettings::OutputCount; ++i) {
                if (ImGui::Selectable(entries[i], i == current)) {
                    Store(s.output_res, i, i != current);
                    Store(s.aspect_ratio, aspects[i], aspects[i] != s.aspect_ratio);
                }
            }
            ImGui::EndCombo();
        }
        Hint(BbSettings::MenuText(
            "One choice: the aspect and the output size together. 21:9 centres the HUD at "
            "2560x1080 or 3440x1440; 32:9 at 5120x1440. Upscaling is off while ultrawide is on "
            "and internal resolution is capped at 1440p. The first ultrawide launch prepares "
            "about 9 GB of patched archives; original files are kept. Applies after restarting.",
            "Una sola opción: aspecto y salida juntos. 21:9 centra el HUD a 2560x1080 o 3440x1440; "
            "32:9 a 5120x1440. Sin escalado con ultra-panorámico; interna hasta 1440p. El primer "
            "arranque prepara unos 9 ГБ архивов; originales intactos. Tras reiniciar."));
    }
    const char* live_modes[] = {BbSettings::MenuText("Auto (based on GPU)", "Авто (по видеокарте)"),
                                BbSettings::MenuText("Off (faster)", "Выключена (быстрее)"),
                                BbSettings::MenuText("On", "Включена")};
    int live = s.live_resolution + 1;
    if (ImGui::BeginCombo(
            BbSettings::MenuText("Live resolution changes", "Смена разрешения на лету"),
            live_modes[live])) {
        for (int i = 0; i < 3; ++i) {
            if (ImGui::Selectable(live_modes[i], i == live)) {
                Store(s.live_resolution, i - 1, true);
            }
        }
        ImGui::EndCombo();
    }
    Hint(BbSettings::MenuText(
        "On: output resolution and preset change without restarting, but game post-processing "
        "stays at 1080p, which is noticeably slower on Steam Deck and older GPUs. "
        "Off: everything renders at the preset resolution, and changes require a restart. Auto "
        "enables this on powerful discrete GPUs. Applies after restarting the game.",
        "Включена: разрешение вывода и пресет меняются без перезапуска, но постобработка игры "
        "остаётся в 1080p — на Steam Deck и старых видеокартах это заметно медленнее. "
        "Выключена: всё рисуется в разрешении пресета, смена — через перезапуск. Авто включает "
        "её на мощных дискретных видеокартах. Применяется после перезапуска игры."));
    }
    // Game patches (patches/*.xml, BbSettings::GamePatches): none for Deadpool yet.
    // v0.4: the menu in tabs, in the launcher's look (ApplyMenuTheme).
    if (!ImGui::BeginTabBar("menu_tabs")) {
        ImGui::End();
        return;
    }
    const bool picture_tab = ImGui::BeginTabItem(BbSettings::MenuText("Picture", "Изображение"));
    if (picture_tab) {
    MenuSection(BbSettings::MenuText("Resolution and upscaling", "Разрешение и апскейл"));
    // SacredFire: the scene resolution (render_res) worked through CTR's own render scale and
    // PS4 Pro path (patched by CTR-NitroFueled-PC's scripts/patches.py, removed with its CTR
    // profile): nothing applies it for Deadpool, so it shows only with BB_UPSCALER_MENU=1.
    const bool dlss_sized = s.temporal == BbSettings::TemporalDlss && s.dlss_quality > 0;
    if (upscaler_menu) {
        static const char* labels[] = {"854 x 480", "1280 x 720", "1920 x 1080",
                                       "2560 x 1440 (PS4 Pro)", "2880 x 1620", "3840 x 2160 (4K)"};
        const int current = s.render_res;
        const char* preview =
            dlss_sized    ? BbSettings::MenuText("(DLSS quality decides)", "(решает качество DLSS)")
            : current >= 0 ? labels[current]
                           : BbSettings::MenuText("(game patches decide)", "(решают патчи)");
        ImGui::BeginDisabled(dlss_sized);
        if (ImGui::BeginCombo(BbSettings::MenuText("Internal resolution", "Внутреннее разрешение"),
                              preview)) {
            for (int r = 0; r < BbSettings::RenderResCount; ++r) {
                if (ImGui::Selectable(labels[r], r == current)) {
                    Store(s.render_res, r, r != current);
                    std::printf("Menu: render_res = %d (applies after the restart)\n",
                                BbSettings::RenderResHeights[r]);
                }
            }
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
        Hint(BbSettings::MenuText(
            "The size the game draws its 3D scene at. Above 1080p it uses the game's PS4 Pro path "
            "and the picture is output at 4K; on a 1080p screen that smooths jagged edges. 4K needs "
            "a strong GPU.",
            "Размер, в котором игра рисует 3D-сцену. Выше 1080p используется режим PS4 Pro, кадр "
            "выводится в 4K; на экране 1080p это сглаживает края. Для 4K нужна мощная видеокарта."));
    }
    // SacredFire: one upscaler at a time (bbport.ini temporal): FSR 1 (spatial) or the temporal
    // ones, FSR 3, DLSS and FSR 4 (vk_ctr_fsr3). Live; DLSS's quality mode and output need a restart.
    // The temporal ones find CTR's G-buffer, depth and motion vectors (vk_ctr_fsr3) and are not
    // retargeted to Deadpool's renderer yet: listed only with BB_UPSCALER_MENU=1.
    {
        // Labels by setting value (BbSettings::Temporal); the list shows them in `order`.
        static constexpr const char* labels[BbSettings::TemporalCount] = {
            "Off", "AMD FSR 1", "AMD FSR 3", "NVIDIA DLSS", "AMD FSR 4 (experimental)"};
        static constexpr int order[BbSettings::TemporalCount] = {
            BbSettings::TemporalOff, BbSettings::TemporalFsr1, BbSettings::TemporalFsr3,
            BbSettings::TemporalFsr4, BbSettings::TemporalDlss};
        const int current = std::clamp(s.temporal.load(), 0, BbSettings::TemporalCount - 1);
        if (ImGui::BeginCombo(BbSettings::MenuText("Upscaling", "Апскейл"), BbSettings::Label(labels[current]))) {
            for (const int t : order) {
                if (!upscaler_menu && t != BbSettings::TemporalOff && t != BbSettings::TemporalFsr1) {
                    continue;
                }
                if (ImGui::Selectable(BbSettings::Label(labels[t]), t == current)) {
                    Store(s.temporal, t, t != current);
                }
            }
            ImGui::EndCombo();
        }
        Hint(BbSettings::MenuText(
            "FSR 1 enlarges a smaller scene with sharper edges than the game's plain stretch. "
            "FSR 3, FSR 4 and DLSS rebuild detail over several frames from the game's depth and motion, "
            "and smooth edges even at the same resolution. DLSS needs an NVIDIA RTX card (FSR 3 "
            "runs otherwise); FSR 4 needs INT8 dot-product support and its model files. Applies at once.",
            "FSR 1 увеличивает сцену чётче простого растяжения. FSR 3, FSR 4 и DLSS восстанавливают "
            "детали за несколько кадров. DLSS нужна видеокарта RTX. Применяется сразу."));
    }
    // SacredFire: frame generation (bbport.ini framegen=off|fsr3): one interpolated frame
    // between each pair of game frames, shown halfway between them. Live. Tuned on CTR: listed
    // only with BB_UPSCALER_MENU=1 until it is tried on Deadpool.
    if (upscaler_menu) {
        static constexpr const char* fg_modes[BbSettings::FrameGenCount] = {
            "Off", "AMD FSR 3 (experimental)"};
        const int fg = std::clamp(s.framegen.load(), 0, BbSettings::FrameGenCount - 1);
        if (ImGui::BeginCombo(BbSettings::MenuText("Frame generation", "Генерация кадров"),
                              BbSettings::Label(fg_modes[fg]))) {
            for (int i = 0; i < BbSettings::FrameGenCount; ++i) {
                if (ImGui::Selectable(BbSettings::Label(fg_modes[i]), i == fg)) {
                    Store(s.framegen, i, i != fg);
                }
            }
            ImGui::EndCombo();
        }
        Hint(BbSettings::MenuText(
            "Shows an interpolated frame between each pair of game frames: about twice the "
            "frames on screen (the game itself, its FPS limit and its timing do not change). "
            "Best on 120 Hz+ screens with the game at about half the refresh rate. Works with any "
            "upscaler; FSR 3/4 and DLSS also give it the game's motion. Fast HUD elements may "
            "shimmer. Applies at once.",
            "Показывает промежуточный кадр между каждой парой кадров игры: примерно вдвое больше "
            "кадров на экране (сама игра, её лимит FPS и тайминг не меняются). Лучше всего на "
            "экранах 120 Гц+. Работает с любым апскейлом. Применяется сразу."));
        if (fg != BbSettings::FrameGenOff) {
            static constexpr const char* motions[] = {"Optical flow (recommended)",
                                                      "Game motion + optical flow"};
            const int m = std::clamp(s.framegen_motion.load(), 0, 1);
            if (ImGui::BeginCombo(BbSettings::MenuText("Frame generation motion", "Движение"),
                                  BbSettings::Label(motions[m]))) {
                for (int i = 0; i < 2; ++i) {
                    if (ImGui::Selectable(BbSettings::Label(motions[i]), i == m)) {
                        Store(s.framegen_motion, i, i != m);
                    }
                }
                ImGui::EndCombo();
            }
            Hint(BbSettings::MenuText(
                "Optical flow follows what moves on screen. The game's motion needs FSR 3/4 or "
                "DLSS and can smear objects that move with the camera.",
                "Оптический поток следует за тем, что движется на экране."));
        }
    }
    if (upscaler_menu && s.temporal == BbSettings::TemporalDlss) {
        static constexpr const char* qualities[BbSettings::DlssQualityCount] = {
            "Auto (internal resolution)", "DLAA (native)", "Quality", "Balanced", "Performance",
            "Ultra Performance"};
        const int quality = std::clamp(s.dlss_quality.load(), 0, BbSettings::DlssQualityCount - 1);
        if (ImGui::BeginCombo(BbSettings::MenuText("DLSS quality", "Качество DLSS"), BbSettings::Label(qualities[quality]))) {
            for (int q = 0; q < BbSettings::DlssQualityCount; ++q) {
                if (ImGui::Selectable(BbSettings::Label(qualities[q]), q == quality)) {
                    Store(s.dlss_quality, q, q != quality);
                }
            }
            ImGui::EndCombo();
        }
        Hint(BbSettings::MenuText(
            "Auto keeps the internal resolution above. The others render at NVIDIA's share of the "
            "DLSS output: Quality 67%, Balanced 58%, Performance 50%, Ultra Performance 33%, DLAA "
            "100%. Applies after the restart.",
            "Авто: внутреннее разрешение выше. Остальные: доля от вывода DLSS. После перезапуска."));
        if (quality > 0) {
            static constexpr const char* outputs[] = {"1920 x 1080", "3840 x 2160 (4K)"};
            const int output = s.dlss_output ? 1 : 0;
            if (ImGui::BeginCombo(BbSettings::MenuText("DLSS output", "Вывод DLSS"), outputs[output])) {
                for (int o = 0; o < 2; ++o) {
                    if (ImGui::Selectable(outputs[o], o == output)) {
                        Store(s.dlss_output, o, o != output);
                    }
                }
                ImGui::EndCombo();
            }
        }
        static constexpr const char* models[] = {"Transformer (recommended)", "CNN"};
        const int model = s.dlss_model ? 1 : 0;
        if (ImGui::BeginCombo(BbSettings::MenuText("DLSS model", "Модель DLSS"), BbSettings::Label(models[model]))) {
            for (int m = 0; m < 2; ++m) {
                if (ImGui::Selectable(BbSettings::Label(models[m]), m == model)) {
                    Store(s.dlss_model, m, m != model);
                }
            }
            ImGui::EndCombo();
        }
        Hint(BbSettings::MenuText(
            "Transformer: NVIDIA's current model (DLSS 4), sharper and steadier, a little heavier. "
            "CNN: the older model (preset E), lighter; NVIDIA marks it deprecated. Applies at once.",
            "Transformer: текущая модель NVIDIA. CNN: старая, легче. Применяется сразу."));
    }
    if (upscaler_menu && (s.temporal == BbSettings::TemporalFsr3 || s.temporal == BbSettings::TemporalFsr4)) {
        Slider(BbSettings::MenuText("FSR 3 sharpness", "Резкость FSR 3"), s.fsr3_sharpness, 0.0f, 1.0f);
    }

    ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem(BbSettings::MenuText("Game", "Игра"))) {
    MenuSection(BbSettings::MenuText("Effects", "Эффекты"));
    for (int e = 0; e < BbSettings::EffectCount; ++e) {
        Checkbox(BbSettings::MenuText(BbSettings::Effects[e].label, BbSettings::Effects[e].label_ru), s.effects[e]);
    }
    Hint(BbSettings::MenuText("The game's own effects. Apply at once.", "Собственные эффекты игры. Сразу."));
    if (BbSettings::GamePatchCount > 0) {
    MenuSection(BbSettings::MenuText("Game patches (restart required)", "Патчи игры (после перезапуска)"));
    for (int g = 0; g < BbSettings::GamePatchCount; ++g) {
        const auto& patch = BbSettings::GamePatches[g];
        const bool before = s.game_patches[g];
        Checkbox(BbSettings::MenuText(patch.label, patch.label_ru), s.game_patches[g]);
        if (before != s.game_patches[g]) {
            std::printf("Menu: %s = %d (applies after the restart)\n", patch.key, int(s.game_patches[g]));
        }
    }
    Hint(BbSettings::MenuText("From patches/*.xml, applied to the executable at start.",
                              "Из patches/*.xml, применяются к исполняемому файлу при запуске."));
    }

    ImGui::EndTabItem();
    }
    // SacredFire: controller ports for split screen. Each port takes one connected gamepad; the
    // runtime logs the matching user in and reads that pad for it. Port 1 is the player.
    if (ImGui::BeginTabItem(BbSettings::MenuText("Controllers", "Контроллеры"))) {
    // deadpool-port: single-player; only port 1 (the player's controller) is offered.
    // deadpool-port: the button prompts follow the input device (the launcher's Controls, runtime_prompt_style).
    MenuSection(BbSettings::MenuText("Controller", "Контроллер"));
    {
        int count = 0;
        SDL_JoystickID* ids = SDL_GetGamepads(&count);
        std::vector<std::pair<std::string, std::string>> pads; // guid, label
        for (int i = 0; ids && i < count; ++i) {
            char guid[33];
            SDL_GUIDToString(SDL_GetGamepadGUIDForID(ids[i]), guid, sizeof guid);
            const char* name = SDL_GetGamepadNameForID(ids[i]);
            pads.emplace_back(guid, std::string(name ? name : "gamepad") + "  [" + std::string(guid).substr(0, 8) + "]");
        }
        SDL_free(ids);
        bool changed = false;
        constexpr int menu_ports = 1;
        for (int p = 0; p < menu_ports && p < BbSettings::ControllerPorts; ++p) {
            std::string current;
            {
                std::lock_guard lk{BbSettings::PortsMutex()};
                current = s.ports[size_t(p)].data();
            }
            std::string label = current.empty() ? (p == 0 ? BbSettings::MenuText("(first / last used)", "(первый / последний использованный)") : BbSettings::MenuText("(none)", "(нет)")) : current;
            for (const auto& [guid, text] : pads) {
                if (guid == current) label = text;
            }
            char title[32];
            std::snprintf(title, sizeof title, "%s", BbSettings::MenuText("Player 1", "Игрок 1"));
            if (ImGui::BeginCombo(title, label.c_str())) {
                if (ImGui::Selectable(p == 0 ? BbSettings::MenuText("(first / last used)", "(первый / последний использованный)") : BbSettings::MenuText("(none)", "(нет)"), current.empty())) {
                    std::lock_guard lk{BbSettings::PortsMutex()};
                    s.ports[size_t(p)][0] = 0;
                    changed = true;
                }
                for (const auto& [guid, text] : pads) {
                    if (ImGui::Selectable(text.c_str(), guid == current)) {
                        std::lock_guard lk{BbSettings::PortsMutex()};
                        std::snprintf(s.ports[size_t(p)].data(), s.ports[size_t(p)].size(), "%s", guid.c_str());
                        changed = true;
                    }
                }
                ImGui::EndCombo();
            }
        }
        if (changed) {
            BbSettings::Save();
        }
    }

    // SacredFire: the Steam Deck sometimes shows a controller connected after launch only to a
    // fresh enumeration; the runtime restarts SDL's gamepad subsystem on the next input sample.
    if (ImGui::Button(BbSettings::MenuText("Rescan controllers", "Переопознать контроллеры"))) {
        pad_rescan_requested.store(true, std::memory_order_relaxed);
    }
    Hint(BbSettings::MenuText("For a controller connected after the game started and not seen by it.",
                              "Для контроллера, подключённого после запуска игры и не замеченного ею."));
    ImGui::EndTabItem();
    }

    // SacredFire: performance (both apply at once).
    if (ImGui::BeginTabItem(BbSettings::MenuText("Performance", "Производительность"))) {
    MenuSection(BbSettings::MenuText("Performance", "Производительность"));
    {
        static constexpr int limits[] = {0, 30, 60, 72, 90, 120, 144, 240};
        const char* names[] = {BbSettings::MenuText("No limit", "Без ограничения"), "30", "60",
                               BbSettings::MenuText("72 (half of 144 Hz)", "72 (половина 144 Гц)"),
                               "90", "120", "144", "240"};
        const int current = s.fps_limit;
        int index = -1;
        for (int i = 0; i < int(std::size(limits)); ++i) {
            if (limits[i] == current) {
                index = i;
            }
        }
        char other[32];
        std::snprintf(other, sizeof(other), "%d", current);
        if (ImGui::BeginCombo(BbSettings::MenuText("FPS limit", "Ограничение FPS"),
                              index >= 0 ? names[index] : other)) {
            for (int i = 0; i < int(std::size(limits)); ++i) {
                if (ImGui::Selectable(names[i], i == index)) {
                    Store(s.fps_limit, limits[i], true);
                }
            }
            ImGui::EndCombo();
        }
        Hint(BbSettings::MenuText(
            "With the 60 FPS patch the game runs as fast as your PC allows. 60 is the pace it was "
            "made for; on a 144 Hz screen without G-Sync/FreeSync, 72 divides the refresh evenly "
            "(240 does the same on a 240 Hz screen). Applies at once.",
            "С патчем 60 FPS игра идёт так быстро, как позволяет ПК. 60 — темп, для которого она "
            "сделана; на экране 144 Гц без G-Sync/FreeSync 72 делит частоту ровно (240 — то же "
            "на экране 240 Гц). Сразу."));
        Checkbox(BbSettings::MenuText("Compile shaders in the background (experimental)",
                                      "Компилировать шейдеры в фоне (экспериментально)"),
                 s.async_pipelines);
        Hint(BbSettings::MenuText(
            "A shader seen for the first time no longer pauses the game: an effect may appear a "
            "frame or two late instead. Shaders seen before load at start either way. Experimental.",
            "Новый шейдер больше не останавливает игру: эффект может появиться на кадр-два позже. "
            "Уже виденные шейдеры загружаются при запуске в любом случае. Экспериментально."));
    }

    ImGui::EndTabItem();
    }

    if (ImGui::BeginTabItem(BbSettings::MenuText("General", "Общие"))) {
    MenuSection(BbSettings::MenuText("Display", "Экран"));
    {
        Checkbox(BbSettings::MenuText("Fullscreen", "Полный экран"), s.fullscreen);
        Hint(BbSettings::MenuText("Fullscreen on the game's display (BB_DISPLAY). "
                                  "Applies at once; BB_FULLSCREEN=1 at start.",
                                  "Полный экран на дисплее игры (BB_DISPLAY). "
                                  "Сразу; BB_FULLSCREEN=1 при запуске."));
    }

    {
        int fov = s.fov;
        const bool moved = ImGui::SliderInt(BbSettings::MenuText("Field of view", "Поле зрения"), &fov, 70, 130, "%d%%");
        Store(s.fov, std::clamp((fov + 2) / 5 * 5, 70, 130), moved);
        Hint(BbSettings::MenuText("The camera's view, as a share of the game's own (100%). Higher sees more around "
                                  "Deadpool. Applies at once.",
                                  "Поле зрения камеры в процентах от игрового (100%). Больше: шире обзор. Сразу."));
    }

    MenuSection(BbSettings::MenuText("Other", "Прочее"));
    {
        // deadpool-port: Hide HUD (this, or the launcher): the game's HUD is not drawn
        // (vk_rasterizer.cpp, bbgpu_hud_hidden); the crosshair and menus stay.
        Checkbox(BbSettings::MenuText("Hide HUD", "Скрыть интерфейс"), s.hide_hud);
        Hint(BbSettings::MenuText("The game's HUD is not drawn; the crosshair and the menus still are.",
                                  "Интерфейс игры не рисуется; прицел и меню остаются."));
    }
    // deadpool-port: how a trophy shows when the game unlocks one (runtime_services.c trophy_record).
    if (ImGui::Button(BbSettings::MenuText("Show a test trophy", "Показать тестовый трофей"))) {
        Notify(BbSettings::MenuText("Trophy unlocked", "Трофей получен"), BbSettings::MenuText("Test trophy", "Тестовый трофей"),
               BbSettings::MenuText("This is how a trophy shows when you unlock one. Nothing is saved.",
                                    "Так показывается полученный трофей. Ничего не сохраняется."),
               3, nullptr, 0, true);
    }
    Checkbox(BbSettings::MenuText("Trophy pop-ups", "Уведомления о трофеях"), s.trophy_popups);
    {
        int at = std::clamp(s.trophy_position.load(), 0, BbSettings::TrophyPositionCount - 1);
        const char* names[BbSettings::TrophyPositionCount];
        for (int t = 0; t < BbSettings::TrophyPositionCount; ++t)
            names[t] = BbSettings::MenuText(BbSettings::TrophyPositionNames[t], BbSettings::TrophyPositionNamesRu[t]);
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 10.0f);
        const bool moved = ImGui::Combo(BbSettings::MenuText("Pop-up position", "Положение уведомления"), &at, names,
                                        BbSettings::TrophyPositionCount);
        Store(s.trophy_position, at, moved);
    }
    Checkbox(BbSettings::MenuText("FPS counter in corner", "Счётчик FPS в углу"), s.show_fps);
    if (s.show_fps) {
        int box = s.fps_box;
        Store(s.fps_box, std::clamp(box, 0, 100),
              ImGui::SliderInt(BbSettings::MenuText("FPS box opacity", "Непрозрачность рамки FPS"), &box, 0, 100, "%d%%"));
        Hint(BbSettings::MenuText("How solid the box behind the FPS counter is. 0%: only the numbers. The counter shows at "
                                  "the top right while this menu is open.",
                                  "Насколько плотна рамка за счётчиком FPS. 0%: только цифры. Пока меню открыто, счётчик "
                                  "показан справа вверху."));
    }
    {
        // Always readable, whatever the menu's language.
        static const char* languages[] = {"English", "Русский", "Español"};
        int language = s.menu_language == BbSettings::MenuLanguage::Russian   ? 1
                       : s.menu_language == BbSettings::MenuLanguage::Spanish ? 2
                                                                              : 0;
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 10.0f);
        if (ImGui::Combo("Language / Idioma", &language, languages, 3)) {
            s.menu_language = language == 1   ? BbSettings::MenuLanguage::Russian
                              : language == 2 ? BbSettings::MenuLanguage::Spanish
                                              : BbSettings::MenuLanguage::English;
            BbSettings::Save();
        }
    }
    ImGui::EndTabItem();
    }

    // deadpool-port: the Cheats tab (src/runtime_cheats.c), and the finder that found them.
    if (ImGui::BeginTabItem(BbSettings::MenuText("Cheats", "Читы"))) {
    Cheats();
    CheatFinder();
    ImGui::EndTabItem();
    }
    ImGui::EndTabBar();

    bool restart =
        s.object_motion != s.startup_object_motion || s.model_lod != s.startup_model_lod ||
        s.live_resolution != s.startup_live_resolution || BbSettings::ResolutionNeedsRestart();
    for (int g = 0; g < BbSettings::GamePatchCount; ++g) {
        restart |= s.game_patches[g] != s.startup_game_patches[g];
    }
    restart |= BbSettings::RenderSizeNeedsRestart();
    if (restart) {
        ImGui::TextColored(kMenuYellow, "%s",
                           BbSettings::MenuText("Changes apply after restarting the game",
                                                "Изменения применятся после перезапуска игры"));
        if (ImGui::Button(
                BbSettings::MenuText("Apply and restart game", "Применить и перезапустить игру"))) {
            BbSettings::Save();
            runtime_restart();
        }
    }


    ImGui::Separator();
    ImGui::Spacing();
    if (ImGui::Button(BbSettings::MenuText("Close", "Закрыть"))) {
        keep_open = false;
    }
    // bbport 0.51 (issues 74, 116): leaving the game from the pad (this menu opens with L3+R3). A
    // second press confirms; the window thread then closes like the window's own close button.
    static bool quit_armed;
    ImGui::SameLine();
    if (ImGui::Button(quit_armed ? BbSettings::MenuText("Press again to quit", "Нажмите ещё раз для выхода")
                                 : BbSettings::MenuText("Quit game", "Выйти из игры"))) {
        if (quit_armed) {
            SDL_Event quit{};
            quit.type = SDL_EVENT_QUIT;
            SDL_PushEvent(&quit);
        }
        quit_armed = !quit_armed;
    }
    if (quit_armed && !ImGui::IsItemFocused() && !ImGui::IsItemHovered()) {
        quit_armed = false;
    }
    ImGui::SameLine();
    ImGui::TextDisabled("%s", BbSettings::MenuText("Settings are saved to bbport.ini",
                                             "Настройки сохраняются в bbport.ini"));
    ImGui::End();
    if (!keep_open) {
        SetOpen(false);
    }
}

void FpsCounter() {
    // Read twice a second: numbers that change every frame can't be read.
    static BbCounter::Data shown;
    static char clock[8] = "";
    static std::chrono::steady_clock::time_point read_at{};
    const auto now = std::chrono::steady_clock::now();
    if (now - read_at >= std::chrono::milliseconds(500)) {
        read_at = now;
        shown.ms = frame_ms_avg;
        shown.fps = frame_ms_avg > 0.0f ? 1000.0f / frame_ms_avg : 0.0f;
        const std::time_t seconds = std::time(nullptr);
        std::tm local{};
#ifdef _WIN32
        localtime_s(&local, &seconds);
#else
        localtime_r(&seconds, &local);
#endif
        std::strftime(clock, sizeof clock, "%H:%M", &local);
        shown.clock = clock;
        shown.cpu = BbCounter::ProcessorLoad();
        if (counter_instance && counter_instance->CanReportMemoryUsage()) {
            // The game's own use, of all the memory the card has.
            static const float total = [] {
                const auto memory = counter_instance->GetPhysicalDevice().getMemoryProperties();
                u64 bytes = 0;
                for (u32 i = 0; i < memory.memoryHeapCount; ++i) {
                    if (memory.memoryHeaps[i].flags & vk::MemoryHeapFlagBits::eDeviceLocal) bytes += memory.memoryHeaps[i].size;
                }
                return float(double(bytes) / double(1ull << 30));
            }();
            shown.vram_gb = float(double(counter_instance->GetDeviceMemoryUsage()) / double(1ull << 30));
            shown.vram_total_gb = total;
        }
    }
    std::array<float, 60> history;
    for (std::size_t i = 0; i < history.size(); ++i) {
        history[i] = frame_times[(frame_time_next + i) % frame_times.size()];
    }
    shown.history = history.data();
    shown.history_size = int(history.size());
    // Deadpool draws its scene at its own screen size (BB_SCREEN_SIZE, 1080p by default): the
    // picture's height is the render height.
    const int picture = int(DebugState.picture_height.load()), window = int(DebugState.shown_height.load());
    shown.render_height = picture;
    shown.output_height = window;
    shown.box = float(BbSettings::Get().fps_box.load()) / 100.0f;
    shown.scaler_accent = DebugState.is_using_fsr.load();
    shown.scaler = shown.scaler_accent ? "FSR 1.0" : picture != window ? "BILINEAR" : nullptr;
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float pad = 12.0f * base_scale;
    // Top left; at the right beside the open menu, to show what its slider does.
    const float left = menu_open ? viewport->WorkSize.x - pad - BbCounter::Width * base_scale : pad;
    BbCounter::Draw(ImGui::GetBackgroundDrawList(), ImVec2(viewport->WorkPos.x + left, viewport->WorkPos.y + pad),
                    base_scale, counter_fonts, CounterAccent, shown);
}

void NoticeBox(const Notice& n, float age) {
    // Slides in from the top, stays, fades out.
    const float in = std::min(age / 0.35f, 1.0f), out = std::clamp((kNoticeSeconds - age) / 0.6f, 0.0f, 1.0f);
    const float alpha = std::min(in, out);
    static const ImVec4 grades[] = {
        ImVec4(0.843f, 0.149f, 0.180f, 1.0f),  // unknown: Deadpool red (D7262E)
        ImVec4(0.82f, 0.54f, 0.32f, 1.0f), // bronze
        ImVec4(0.80f, 0.83f, 0.88f, 1.0f), // silver
        ImVec4(1.0f, 0.80f, 0.29f, 1.0f),  // gold
        ImVec4(0.55f, 0.83f, 1.0f, 1.0f),  // platinum
    };
    static const char* const grade_es[] = {"", "Bronce", "Plata", "Oro", "Platino"};
    static const char* const grade_en[] = {"", "Bronze", "Silver", "Gold", "Platinum"};
    const int kind = std::clamp(n.kind, 0, 4);
    const ImVec4 color = grades[kind];
    const bool spanish = BbSettings::Get().menu_language == BbSettings::MenuLanguage::Spanish ||
                         n.title.rfind("Logro", 0) == 0;
    const float s = base_scale;
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float width = 520.0f * s, icon = 84.0f * s, pad = 14.0f * s;
    // Where the player put it (BbSettings::TrophyPositionIds): an edge's middle or a corner; it slides in
    // from that edge.
    const int at = std::clamp(BbSettings::Get().trophy_position.load(), 0, BbSettings::TrophyPositionCount - 1);
    const bool bottom = at >= 3;
    const int side = at % 3;  // 0 middle, 1 left, 2 right
    const float margin = 22.0f * s, slide = (1.0f - in) * 80.0f * s;
    const float x = side == 0 ? viewport->WorkPos.x + viewport->WorkSize.x * 0.5f
                  : side == 1 ? viewport->WorkPos.x + margin
                              : viewport->WorkPos.x + viewport->WorkSize.x - margin;
    const float y = bottom ? viewport->WorkPos.y + viewport->WorkSize.y - margin + slide : viewport->WorkPos.y + margin - slide;
    ImGui::SetNextWindowPos(ImVec2(x, y), ImGuiCond_Always,
                            ImVec2(side == 0 ? 0.5f : side == 1 ? 0.0f : 1.0f, bottom ? 1.0f : 0.0f));
    ImGui::SetNextWindowSize(ImVec2(width, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 14.0f * s);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(pad, pad));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    // deadpool-port: the launcher's black and red (game.h GAME_THEME).
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 2.0f * s);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.039f, 0.039f, 0.039f, 0.96f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.843f, 0.149f, 0.180f, 1.0f));
    ImGui::Begin("##notice", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings);
    ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());  // over the port's menu too
    static unsigned logged = 0;  // once per notice: where it went
    if (logged != n.id) {
        logged = n.id;
        const ImVec2 at = ImGui::GetWindowPos();
        std::printf("Notice: \"%s\" shown at %.0f,%.0f (display %.0f x %.0f)\n", n.name.c_str(), at.x, at.y,
                    viewport->WorkSize.x, viewport->WorkSize.y);
        std::fflush(stdout);
    }
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const ImU32 c = ImGui::GetColorU32(color);
    // The picture (or a cup in the grade's colour), with a ring in that colour.
    if (n.texture) {
        dl->AddImageRounded(ImTextureRef(n.texture->GetTexRef()), p, ImVec2(p.x + icon, p.y + icon), ImVec2(0, 0),
                            ImVec2(1, 1), ImGui::GetColorU32(ImVec4(1, 1, 1, 1)), 10.0f * s);
    } else {
        dl->AddRectFilled(p, ImVec2(p.x + icon, p.y + icon), ImGui::GetColorU32(ImVec4(0.078f, 0.078f, 0.078f, 1.0f)), 10.0f * s);
        const float w = icon * 0.5f, x = p.x + icon * 0.25f, top = p.y + icon * 0.2f;
        dl->AddRectFilled(ImVec2(x + w * 0.15f, top), ImVec2(x + w * 0.85f, top + w * 0.55f), c, w * 0.3f,
                          ImDrawFlags_RoundCornersBottom);
        dl->AddRectFilled(ImVec2(x + w * 0.44f, top + w * 0.55f), ImVec2(x + w * 0.56f, top + w * 0.85f), c);
        dl->AddRectFilled(ImVec2(x + w * 0.22f, top + w * 0.85f), ImVec2(x + w * 0.78f, top + w), c, 2.0f * s);
    }
    dl->AddRect(p, ImVec2(p.x + icon, p.y + icon), c, 10.0f * s, 0, 2.0f * s);
    ImGui::Dummy(ImVec2(icon, icon));
    ImGui::SameLine(0.0f, 14.0f * s);
    ImGui::BeginGroup();
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + width - icon - pad * 2.0f - 14.0f * s);
    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 0.85f);
    std::string header = n.title;
    if (kind) header += std::string("  ·  ") + (spanish ? grade_es[kind] : grade_en[kind]);
    ImGui::TextColored(color, "%s", header.c_str());
    ImGui::PopFont();
    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.3f);
    ImGui::TextUnformatted(n.name.c_str());
    ImGui::PopFont();
    if (!n.detail.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, kMenuGrey);
        ImGui::TextUnformatted(n.detail.c_str());
        ImGui::PopStyleColor();
    }
    ImGui::PopTextWrapPos();
    ImGui::EndGroup();
    ImGui::End();
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(5);
}

void TextPrompt() {
    std::string title, text;
    {
        std::scoped_lock lock{prompt_mutex};
        title = prompt_title;
        text = prompt_text;
    }
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + viewport->WorkSize.x * 0.5f,
                                   viewport->WorkPos.y + viewport->WorkSize.y * 0.5f),
                            ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowBgAlpha(0.9f);
    ImGui::Begin("##textprompt", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoFocusOnAppearing);
    ImGui::TextUnformatted(title.c_str());
    ImGui::Separator();
    ImGui::Text("%s_", text.c_str());
    ImGui::Separator();
    ImGui::TextUnformatted("Keyboard: type, Backspace = delete, Enter = OK, Esc = cancel");
    ImGui::End();
}

} // namespace

void SetTextPrompt(bool active, const std::string& prompt, const std::string& text) {
    {
        std::scoped_lock lock{prompt_mutex};
        prompt_title = prompt;
        prompt_text = text;
    }
    prompt_active = active;
}

void Init(const Vulkan::Instance& instance, vk::Format format, u32 image_count) {
    std::scoped_lock lock{imgui_mutex};
    if (initialized) {
        return;
    }
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr; // window positions are not kept
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    io.BackendPlatformName = "bbport";

    ImGui::StyleColorsDark();
    ApplyMenuTheme();

    ImFontConfig font_config;
    font_config.FontDataOwnedByAtlas = false;
    io.Fonts->AddFontFromMemoryTTF(const_cast<unsigned char*>(bb_font_ttf),
                                   int(bb_font_ttf_end - bb_font_ttf), 18.0f, &font_config);
    const auto counter_font = [&](const unsigned char* data, const unsigned char* end) {
        return io.Fonts->AddFontFromMemoryTTF(const_cast<unsigned char*>(data), int(end - data), 18.0f, &font_config);
    };
    counter_fonts = {counter_font(bb_counter_number, bb_counter_number_end),
                     counter_font(bb_counter_title, bb_counter_title_end),
                     counter_font(bb_counter_text, bb_counter_text_end)};
    counter_instance = &instance;

    const vk::Instance vk_instance = instance.GetInstance();
    ImGui_ImplVulkan_LoadFunctions(
        instance.ApiVersion(),
        [](const char* name, void* user) {
            return VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr(
                *static_cast<const vk::Instance*>(user), name);
        },
        const_cast<vk::Instance*>(&vk_instance));

    const VkFormat color_format = static_cast<VkFormat>(format);
    ImGui_ImplVulkan_InitInfo info{};
    info.ApiVersion = instance.ApiVersion();
    info.Instance = vk_instance;
    info.PhysicalDevice = instance.GetPhysicalDevice();
    info.Device = instance.GetDevice();
    info.QueueFamily = instance.GetGraphicsQueueFamilyIndex();
    info.Queue = instance.GetGraphicsQueue();
    info.DescriptorPoolSize = 96; // the font atlas and the trophy pictures
    info.MinImageCount = std::max(image_count, 2u);
    info.ImageCount = std::max(image_count, 2u);
    info.UseDynamicRendering = true;
    info.PipelineInfoMain.PipelineRenderingCreateInfo = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR,
        .colorAttachmentCount = 1,
        .pColorAttachmentFormats = &color_format,
    };
    if (!ImGui_ImplVulkan_Init(&info)) {
        std::printf("Overlay: ImGui Vulkan backend init failed\n");
        ImGui::DestroyContext();
        return;
    }
    initialized = true;
    std::printf("Overlay: menu ready (Insert or L3+R3)\n");
}

void UpdateTextInput(SDL_Window* window) {
    bool want = false;
    {
        std::scoped_lock lock{imgui_mutex};
        want = initialized && menu_open && ImGui::GetIO().WantTextInput;
    }
    if (want != SDL_TextInputActive(window)) {
        if (want) {
            SDL_StartTextInput(window);
        } else {
            SDL_StopTextInput(window);
        }
    }
}

bool HandleEvent(const SDL_Event& event) {
    std::scoped_lock lock{imgui_mutex};
    if (!initialized) {
        return false;
    }
    ImGuiIO& io = ImGui::GetIO();
    const bool is_open = menu_open;
    switch (event.type) {
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP: {
        const bool down = event.type == SDL_EVENT_KEY_DOWN;
        if (down && !event.key.repeat &&
            (event.key.key == SDLK_INSERT || (is_open && event.key.key == SDLK_ESCAPE))) {
            SetOpen(event.key.key == SDLK_INSERT ? !is_open : false);
            return true;
        }
        if (!is_open) {
            return false;
        }
        io.AddKeyEvent(ImGuiMod_Ctrl, (event.key.mod & SDL_KMOD_CTRL) != 0);
        io.AddKeyEvent(ImGuiMod_Shift, (event.key.mod & SDL_KMOD_SHIFT) != 0);
        io.AddKeyEvent(ImGuiMod_Alt, (event.key.mod & SDL_KMOD_ALT) != 0);
        if (const ImGuiKey key = KeyFromSdl(event.key.key); key != ImGuiKey_None) {
            io.AddKeyEvent(key, down);
        }
        return true;
    }
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
    case SDL_EVENT_GAMEPAD_BUTTON_UP: {
        const bool down = event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
        const u8 button = event.gbutton.button;
        if (button == SDL_GAMEPAD_BUTTON_LEFT_STICK) {
            l3_down = down;
        } else if (button == SDL_GAMEPAD_BUTTON_RIGHT_STICK) {
            r3_down = down;
        }
        if (down && l3_down && r3_down) {
            SetOpen(!is_open);
            return true;
        }
        if (!is_open) {
            return false;
        }
        if (const ImGuiKey key = KeyFromGamepad(button); key != ImGuiKey_None) {
            io.AddKeyEvent(key, down);
        }
        return true;
    }
    case SDL_EVENT_TEXT_INPUT: {
        // Typed characters (Ctrl+click on a slider, a text field): key events alone erase but
        // do not type. SDL sends them while text input is on (UpdateTextInput).
        if (!is_open) {
            return false;
        }
        io.AddInputCharactersUTF8(event.text.text);
        return true;
    }
    case SDL_EVENT_MOUSE_MOTION: {
        if (!is_open) {
            return false;
        }
        const float density = PixelDensity(event.motion.windowID);
        io.AddMousePosEvent(event.motion.x * density, event.motion.y * density);
        return true;
    }
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP: {
        if (!is_open) {
            return false;
        }
        const int button = event.button.button == SDL_BUTTON_LEFT    ? 0
                           : event.button.button == SDL_BUTTON_RIGHT  ? 1
                           : event.button.button == SDL_BUTTON_MIDDLE ? 2
                                                                      : -1;
        if (button >= 0) {
            io.AddMouseButtonEvent(button, event.type == SDL_EVENT_MOUSE_BUTTON_DOWN);
        }
        return true;
    }
    case SDL_EVENT_MOUSE_WHEEL:
        if (!is_open) {
            return false;
        }
        io.AddMouseWheelEvent(event.wheel.x, event.wheel.y);
        return true;
    default:
        return false;
    }
}

bool Visible() {
    bool notice = false;
    {
        std::scoped_lock lock{notice_mutex};
        notice = !notices.empty();
    }
    return initialized && (menu_open || prompt_active || BbSettings::Get().show_fps || notice);
}

void Notify(const std::string& title, const std::string& name, const std::string& detail, int kind,
            const void* png, size_t png_size, bool always) {
    if (!always && !BbSettings::Get().trophy_popups) return;  // still saved and logged by the runtime
    static std::atomic<unsigned> next_id{0};
    Notice n;
    n.id = ++next_id;
    std::printf("Notice: \"%s\" queued%s\n", name.c_str(), always ? " (test)" : "");
    std::fflush(stdout);
    n.title = title;
    n.name = name;
    n.detail = detail;
    n.kind = kind;
    if (png && png_size) {
        auto rgba = std::make_shared<std::vector<unsigned char>>();
        if (DecodePng(static_cast<const unsigned char*>(png), png_size, *rgba)) n.rgba = rgba;
    }
    std::scoped_lock lock{notice_mutex};
    if (notices.size() < 16) {
        notices.push_back(std::move(n));
    }
}

bool MenuOpen() {
    return menu_open;
}

bool HudHiddenFlag() {
    return BbSettings::Get().hide_hud;
}

bool TakePadRescan() {
    return pad_rescan_requested.exchange(false, std::memory_order_relaxed);
}

bool CapturesInput() {
    // The text dialog too: keys typed into it (Backspace is the touchpad) stay out of the game.
    return menu_open || prompt_active;
}

// deadpool-port: BbSettings::Effects into UE3's GSystemSettings, every present (the game may load its
// settings again, on a level change). 01.00 only (both editions run that executable): the code that names the object and the
// first field is checked first. Off: 0. On again: the last value the game had there.
static void ApplyGameEffects() {
    constexpr uint64_t Object = 0x2620638, ExecLea = 0x10c2ac, MotionBlurLea = 0x1ba41c;
    static int state = 0;  // 0 not checked, 1 found, -1 not this build
    static unsigned char* object = nullptr;
    static uint32_t game_value[BbSettings::EffectCount];
    static bool forced[BbSettings::EffectCount];
    // Not before the game's own code runs: until then its data pages may not be mapped yet, and the
    // first presents come earlier (2026-12-27: a read of the settings object at the first present
    // faulted, "the game ended with code 3").
    if (!runtime_game_entered()) return;
    if (state == 0) {
        state = -1;
        uint64_t size = 0;
        auto* image = reinterpret_cast<unsigned char*>(runtime_probe_image(&size));
        static const unsigned char lea_rdi[] = {0x48, 0x8d, 0x3d}, motion_blur[] = {0x48, 0x8d, 0x47, 0x2c};
        int32_t disp = 0;
        if (image && size > Object + 0x100 && !std::memcmp(image + ExecLea, lea_rdi, 3) &&
            !std::memcmp(image + MotionBlurLea, motion_blur, 4)) {
            std::memcpy(&disp, image + ExecLea + 3, 4);
            if (ExecLea + 7 + int64_t(disp) == int64_t(Object)) {
                object = image + Object;
                state = 1;
                for (int e = 0; e < BbSettings::EffectCount; ++e) game_value[e] = 1;
            }
        }
        std::printf("Effects: %s\n", state == 1 ? "the game's settings found (GSystemSettings at image+0x2620638)"
                                                 : "the game's settings were not found; effect switches do nothing");
    }
    if (state != 1) return;
    constexpr uint64_t Span = 0x64;  // up to the last field written (+0x60, 4 bytes)
    if (!runtime_memory_writable(object, Span)) return;  // not now (protected or not mapped): try again next present
    auto& s = BbSettings::Get();
    for (int e = 0; e < BbSettings::EffectCount; ++e) {
        auto* field = reinterpret_cast<volatile uint32_t*>(object + BbSettings::Effects[e].offset);
        const uint32_t now = *field;
        if (!s.effects[e]) {
            if (now) {
                if (now <= 1) game_value[e] = now;
                *field = 0;
                if (!forced[e]) std::printf("Effects: %s off\n", BbSettings::Effects[e].key);
            }
            forced[e] = true;
        } else if (forced[e]) {
            *field = game_value[e];
            forced[e] = false;
            std::printf("Effects: %s back to the game's %u\n", BbSettings::Effects[e].key, game_value[e]);
        }
    }
}

void Render(vk::CommandBuffer cmdbuf, vk::ImageView view, vk::Extent2D extent) {
    // Present interval for the FPS readout (measured also while nothing is drawn).
    const auto now = std::chrono::steady_clock::now();
    const float ms = std::chrono::duration<float, std::milli>(now - last_present).count();
    last_present = now;
    if (ms > 0.0f && ms < 1000.0f) {
        frame_ms_avg = frame_ms_avg == 0.0f ? ms : frame_ms_avg * 0.95f + ms * 0.05f;
        frame_times[frame_time_next] = ms;
        frame_time_next = (frame_time_next + 1) % frame_times.size();
    }
    runtime_fov_set(BbSettings::Get().fov);  // the menu's slider, live (a store only when it changed)
    ApplyGameEffects();
    if (!Visible()) {
        return;
    }
    std::scoped_lock lock{imgui_mutex};
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(float(extent.width), float(extent.height));
    io.DeltaTime = ms > 0.0f && ms < 1000.0f ? ms / 1000.0f : 1.0f / 60.0f;
    // UI scale follows the display height (1080p = 1).
    const float scale = std::max(float(extent.height) / 1080.0f, 0.75f);
    if (std::abs(scale - base_scale) > 0.01f) {
        ImGuiStyle& style = ImGui::GetStyle();
        style.ScaleAllSizes(scale / base_scale);
        style.FontScaleMain = scale;
        base_scale = scale;
    }

    ImGui_ImplVulkan_NewFrame();
    ImGui::NewFrame();
    if (menu_open) {
        Menu();
    }
    if (BbSettings::Get().show_fps) {
        FpsCounter();
    }
    if (prompt_active && !menu_open) {
        TextPrompt();
    }
    {
        float age = 0.0f;
        if (Notice* notice = CurrentNotice(age)) {
            const Notice copy = *notice;
            NoticeBox(copy, age);
        }
    }
    ImGui::Render();

    const vk::RenderingAttachmentInfo attachment{
        .imageView = view,
        .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .loadOp = vk::AttachmentLoadOp::eLoad,
        .storeOp = vk::AttachmentStoreOp::eStore,
    };
    cmdbuf.beginRendering(vk::RenderingInfo{
        .renderArea = {{0, 0}, extent},
        .layerCount = 1,
        .colorAttachmentCount = 1,
        .pColorAttachments = &attachment,
    });
    {
        // Font atlas uploads submit to the graphics queue themselves.
        std::scoped_lock submit_lock{Vulkan::Scheduler::submit_mutex};
        ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), cmdbuf);
    }
    cmdbuf.endRendering();
}

} // namespace BbOverlay

// deadpool-port: Hide HUD, for the rasterizer.
extern "C" int runtime_in_gameplay(void); // src/runtime_fps.c
extern "C" int bbgpu_hud_hidden(void) {
    return BbOverlay::HudHiddenFlag() && runtime_in_gameplay() ? 1 : 0; // never in the main menu
}
