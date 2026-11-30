// Main menu: "Engine Fix <version>" in the top right, under the game's own version text. The panel (fgpanel.c) draws
// it on the frames on which this file says the game's front end (its menus) is up.
//
// In the game: the front end keeps a pointer to its one object (UIDLL::FRONT_END_UI::s_ui). Its constructor stores it
// and its destructor sets it to 0; nothing else in the game writes it. The pointer's address is taken from the main
// menu's own code (MainMenuCallbackComponent::OnCreate), which loads it to reach the game's version text. Nothing in
// the game is changed. (Sol Invictus's 64-bit Attila finds its menus the same way.)
//@ menuver_s_ui 0x13C5D00 0x2C   two pushes and a call; mov ecx,[s_ui] at +0xD; mov ecx,[ecx+16Ch]; mov ecx,[ecx+48h]; add ecx,48h; push; push; call
#include "base.h"
#include "menuver.sites.h"
#include "version.h"

extern int (*g_fgp_menu_label)(void);   // fgpanel.c: asked on every frame, 1 while the menus are up
static void *const volatile *g_s_ui;

static int menus_up(void) { return *g_s_ui != NULL; }

int menuver_install(void) {
    uint8_t *at = site(&S_menuver_s_ui);
    if (!at) return 0;
    memcpy(&g_s_ui, at + 0xF, 4);
    g_fgp_menu_label = menus_up;
    say("main menu: \"Engine Fix " MOD_VERSION_STR "\" in the top right while the menus are up");
    return 1;
}
