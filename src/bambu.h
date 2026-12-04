#pragma once
#include <stdint.h>
#include <stddef.h>

// A Bambu Lab printer, watched through Bambu's cloud.
//
// What the Printer screen shows comes from here, and nothing here touches LVGL. Three
// threads meet in this module, so who may call what is written next to each call:
//
//   UI thread (core 1)   wantLive(), refresh(), snapshot(), takeDirty(), the setup_* calls
//                        made by the web page, and the setup readout.
//   network task (core 0) step(): every HTTPS request and every start and stop of the
//                        MQTT client happens there, never on the UI thread. The web page
//                        only leaves a request for it and polls for the answer, so a slow
//                        Bambu server never stalls the screen or theorb.local.
//   MQTT task             owned by esp-mqtt. It assembles reports and merges them into the
//                        status under the lock. It never starts or stops anything.
//
// The connection is held only while the Printer screen is up (plus a short grace period,
// so turning past it and back does not cost a new TLS handshake). That is the screen
// contract in docs/memory.md applied to a socket: a TLS session is PSRAM nobody else gets
// while it is open, and Bambu asks third-party clients to keep their use reasonable.
//
// What Bambu allows: on 2026-11-12 Bambu Lab said third-party software may read print
// status and progress through the cloud "within reasonable usage limits", and should not
// start prints, bind printers or pull video. This module only ever subscribes to the
// printer's report topic and asks for one full status ("pushall") when it connects, or
// when the knob is pressed and the last one is more than a minute old. It sends nothing
// that changes the printer.
namespace bambu {

// Why the screen is not showing a print, most specific first. The view turns each of
// these into a different sentence: "not signed in", "sign-in expired" and "Bambu is not
// answering" are three different problems with three different fixes.
enum Link : uint8_t {
    LINK_NOT_SET_UP = 0,   // no token, or no printer chosen
    LINK_NO_WIFI,
    LINK_IDLE,             // set up, but the screen is not up so nothing is connected
    LINK_CONNECTING,       // TLS + MQTT CONNECT in flight
    LINK_AUTH_FAILED,      // broker refused the token: it expired (they last ~3 months)
    LINK_CLOUD_DOWN,       // could not reach or handshake with the broker
    LINK_WAITING,          // connected and subscribed, no report from the printer yet
    LINK_PRINTER_SILENT,   // connected, asked, and the printer has not answered
    LINK_LIVE,             // reports are arriving
};

// gcode_state, folded into the handful of things the screen draws differently.
enum Job : uint8_t {
    JOB_UNKNOWN = 0,
    JOB_IDLE,
    JOB_PREPARE,     // PREPARE / SLICING / INIT: heating, levelling, etc.
    JOB_PRINTING,    // RUNNING
    JOB_PAUSED,      // PAUSE
    JOB_FINISHED,    // FINISH
    JOB_FAILED,      // FAILED
};

constexpr int NAME_BYTES = 40;
constexpr int JOB_BYTES  = 64;

struct Status {
    Link     link        = LINK_NOT_SET_UP;
    bool     have        = false;   // at least one report has been merged since connecting
    uint32_t lastMs      = 0;       // millis() of the last report merged
    Job      job         = JOB_UNKNOWN;
    char     gcodeState[12] = "";   // raw, for diagnostics
    int      percent     = -1;      // mc_percent, 0..100
    int      remainMin   = -1;      // mc_remaining_time
    int      layer       = -1;      // layer_num
    int      layers      = -1;      // total_layer_num
    float    nozzle      = -1000, nozzleTarget = -1000;
    float    bed         = -1000, bedTarget    = -1000;
    float    chamber     = -1000;   // X1 only; A1 has no chamber sensor
    int      stage       = -1;      // stg_cur: what PREPARE / PAUSE is actually doing
    int      printError  = 0;
    char     jobName[JOB_BYTES]  = "";   // subtask_name, ASCII-folded
    char     printer[NAME_BYTES] = "";   // the name the owner gave it in Bambu Handy
    char     model[24]           = "";   // e.g. "X1 Carbon", "A1 mini"
};

// ---- UI thread -------------------------------------------------------------------------
void begin();                     // load saved sign-in from NVS; call once at boot
bool configured();                // a token AND a chosen printer are saved
void wantLive(bool on);           // Printer screen entered (true) / left (false)
void refresh();                   // knob press: ask for a full status, rate-limited
void snapshot(Status &out);       // copy of the current status, safe from any thread
bool takeDirty();                 // true once per change since the last call
const char *stageText(int stage); // stg_cur in words, or nullptr for "nothing to say"

// ---- network task ----------------------------------------------------------------------
// Owns its own timing; returns at once when there is nothing to do, which is almost every
// pass. Never called on the UI thread.
void step();

// ---- setup, from the page at theorb.local ------------------------------------------------
//
// Sign-in is a short conversation with Bambu's account server, and every turn of it is a
// request the network task makes on the page's behalf. The page posts, then polls
// setupJson() until the phase moves on.
//
// The password and the emailed code are held only until the request that needs them has
// been made, then wiped. What is kept, in NVS, is the access token Bambu hands back
// (good for about three months), the account id, and which printer to watch.
enum SetupPhase : uint8_t {
    SETUP_IDLE = 0,
    SETUP_BUSY,          // a request is queued or in flight
    SETUP_NEED_CODE,     // Bambu emailed a 6-digit code; waiting for the owner to type it
    SETUP_CHOOSE,        // signed in; the printer list is ready to pick from
    SETUP_DONE,          // a printer is chosen and saved
    SETUP_ERROR,         // message() says what went wrong, in a sentence
};

void setupSignIn(const char *email, const char *password, bool china);
void setupCode(const char *code);
void setupToken(const char *token, bool china);   // paste a token got some other way
void setupList();                                 // re-read the printer list with the saved token
void setupChoose(const char *serial);
void setupSignOut();                              // forget everything, close the connection

// The setup state as a small JSON object for the page to poll. Writes at most `cap` bytes.
size_t setupJson(char *out, size_t cap);

// ---- shared, pure ------------------------------------------------------------------------
// Merge one report from the printer's MQTT topic into `st`. Only keys present in the
// report are changed: the P1 and A1 series send just what changed, the X1 sends the lot,
// and merging handles both without knowing which it is talking to. Returns true when the
// report carried a "print" object at all. Defined in bambu_report.cpp so the simulator
// runs the exact parser the device does.
bool mergeReport(const char *json, size_t len, Status &st);
Job  jobFromState(const char *gcodeState);

#if !defined(ARDUINO)
// Simulator only: put the status into one of a few canned states for --printershot.
// Returns false past the last one.
bool simDemo(int which);
#endif
}
