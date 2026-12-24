// The game this launcher starts (launcher/imgui/port_launcher.cpp, from the NHL 19 port's
// launcher/imgui/nhl_launcher.cpp). What differs from the NHL ports is here or behind GAME_DEADPOOL.
#pragma once

#define GAME_DEADPOOL 1
#define GAME_NAME "Deadpool"             // shown in the window and the messages
#define GAME_TITLE_ID "CUSA03528"        // the PS4 dumps the port supports: the European edition
#define GAME_REGION "Europe"
#define GAME_TITLE_ID_2 "CUSA03245"      // and the North American one (the same executable)
#define GAME_REGION_2 "North America"
#define GAME_UPDATE "01.00"              // its version (APP_VER in sce_sys/param.sfo): no update needed
#define GAME_UPDATE_SHORT "1.00"
#define GAME_HAS_UPDATE 0                // no update folder to merge
#define GAME_REPO_URL "https://github.com/thegh0sts/Deadpool-PS4-PORT"
#define GAME_RELEASES_URL "https://github.com/thegh0sts/Deadpool-PS4-PORT/releases/latest"
#define GAME_STARTER_WINDOWS "Deadpool-PS4-PORT.exe"  // started with --play (launcher/windows/launcher.cpp)
#define GAME_STARTER_LINUX "run.sh"
#define GAME_TITLES "the European edition CUSA03528 or the North American edition CUSA03245"
#define GAME_HAS_ONLINE 0
// The game's languages and the PS4's number of each (the European edition's five; the North
// American edition has English, French and Spanish, and shows English for the other two).
#define GAME_LANGUAGES "English", "French", "Spanish", "German", "Italian"
#define GAME_LANGUAGE_IDS "1", "2", "3", "4", "5"
// The one theme: the Deadpool launcher's black, red and white (dark only).
#define GAME_THEME_COLOURS                                                                                       \
    {0x000000, 0x141414, 0x0A0A0A, 0xD7262E, 0x0A0A0A, 0xD7262E, 0xFFFFFF, 0xD7262E, 0xFFFFFF, 0xF2C4C6,         \
     0xD7262E, 0xE8434A, 0xD7262E, 0xFFFFFF, 0xFFFFFF, 0xD0D0D0, 0x9A9A9A, 0x5A5A5A, 0x8FE08A, 0xFF8A8A, 0xFFFFFF, \
     0xFFFFFF, {0xD5E2F2, 0xE8C15A, 0xB3BECB, 0xCF8F5E}}
#define GAME_THEME {"deadpool", "Deadpool", "Black, red and white", GAME_THEME_COLOURS, GAME_THEME_COLOURS}
