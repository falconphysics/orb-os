#pragma once
#include <lvgl.h>

// The Printer screen: one Bambu Lab printer, read at a glance from across the room.
//
// A progress ring around the bezel, the percentage and what the printer is doing in the
// middle, nozzle / layer / bed across the waist, then the job name and the time left. When
// there is no print to show it says WHICH thing is missing, in a sentence, because "not
// signed in", "sign-in expired", "Bambu is not answering" and "the printer is off" each
// have a different fix.
//
// Data comes from bambu.h. Nothing here touches the network; entering and leaving the
// screen is what tells the client to hold a connection open (see bambu::wantLive).
namespace printerview {
    // Residency, for app_shell::addLazy(). See the note in app_shell.h.
    lv_obj_t *build();
    void      destroy();
    lv_obj_t *screen();      // nullptr while not built

    void onEnter();          // ask the client to connect, draw what it already has
    void onExit();           // let the connection go (after bambu.h's grace period)
    void onPress();          // ask the printer for a full status now (rate-limited)

    // Redraw from the current status. Called by the screen's own timer when the client
    // reports a change; public so the simulator can draw a canned status on demand.
    void render();
}
