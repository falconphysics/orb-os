#include "printer_view.h"
#include "bambu.h"
#include "config.h"
#ifdef ARDUINO
#include <Arduino.h>
#include <WiFi.h>
#else
#include <chrono>
static uint32_t millis() {
    using namespace std::chrono;
    return (uint32_t)duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}
#endif
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <initializer_list>

// Layout, in px from the centre of the 466 px dial. A circle is narrow at the top and the
// bottom, so the widest line (nozzle / layer / bed) sits at the waist and the rows above and
// below it get shorter as they go. Every row was checked against the glass in a simulator
// capture, not against expectation.
namespace {

constexpr int RING_SIZE   = SCREEN_W - 16;   // ring sits just inside the bezel
constexpr int RING_W      = 14;
constexpr int NAME_Y      = -150;
constexpr int PCT_Y       = -98;
constexpr int STATE_Y     = -50;
constexpr int STAT_Y      = 10;              // values; captions sit above them
constexpr int STAT_COL    = 128;             // nozzle at -COL, layer at 0, bed at +COL
constexpr int JOB_Y       = 78;
constexpr int REMAIN_Y    = 118;
constexpr int FOOT_Y      = 162;
constexpr int JOB_W       = 300;
constexpr int MSG_W       = 320;

// Colours. True black behind everything: this is an AMOLED, and black pixels are off.
constexpr uint32_t C_BG       = 0x000000;
constexpr uint32_t C_TRACK    = 0x1C2026;
constexpr uint32_t C_TEXT     = 0xF2F4F7;
constexpr uint32_t C_DIM      = 0x8A919C;
constexpr uint32_t C_CAPTION  = 0x6B7280;
constexpr uint32_t C_PRINTING = 0x3DDC84;
constexpr uint32_t C_PREPARE  = 0x4FC3F7;
constexpr uint32_t C_PAUSED   = 0xFFB300;
constexpr uint32_t C_FAILED   = 0xFF5252;
constexpr uint32_t C_IDLE     = 0x9AA3AF;
constexpr uint32_t C_STALE    = 0xC9A227;

lv_obj_t   *s_screen = nullptr;
lv_obj_t   *s_ring = nullptr;
lv_obj_t   *s_name = nullptr, *s_pct = nullptr, *s_state = nullptr;
lv_obj_t   *s_capNoz = nullptr, *s_capLay = nullptr, *s_capBed = nullptr;
lv_obj_t   *s_valNoz = nullptr, *s_valLay = nullptr, *s_valBed = nullptr;
lv_obj_t   *s_tgtNoz = nullptr, *s_tgtBed = nullptr;
lv_obj_t   *s_job = nullptr, *s_remain = nullptr, *s_foot = nullptr;
lv_obj_t   *s_msgTitle = nullptr, *s_msgBody = nullptr;
lv_timer_t *s_timer = nullptr;
uint32_t    s_lastAgeMin = UINT32_MAX;   // redraw the footer when the minute changes

lv_obj_t *label(lv_obj_t *parent, const lv_font_t *font, uint32_t color, int y, int x = 0) {
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(l, "");
    lv_obj_align(l, LV_ALIGN_CENTER, x, y);
    return l;
}

// One line, cut with an ellipsis. LV_LABEL_LONG_DOT only cuts when the label's HEIGHT is
// fixed too; with height left to content it wraps first, which is how a long file name in
// the first simulator capture took two lines and pushed into the time below it.
void one_line(lv_obj_t *l, int width) {
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    lv_obj_set_width(l, width);
    lv_obj_set_height(l, lv_font_get_line_height(lv_obj_get_style_text_font(l, 0)));
}

void show(lv_obj_t *o, bool on) {
    if (!o) return;
    if (on) lv_obj_clear_flag(o, LV_OBJ_FLAG_HIDDEN);
    else    lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
}

// lv_label_set_text re-lays-out the label even when nothing changed. The status ticks
// once a second, so only write what differs.
void set_text(lv_obj_t *l, const char *t) {
    if (!l) return;
    const char *cur = lv_label_get_text(l);
    if (!cur || strcmp(cur, t)) lv_label_set_text(l, t);
}

uint32_t job_color(bambu::Job j) {
    switch (j) {
        case bambu::JOB_PRINTING: return C_PRINTING;
        case bambu::JOB_FINISHED: return C_PRINTING;
        case bambu::JOB_PREPARE:  return C_PREPARE;
        case bambu::JOB_PAUSED:   return C_PAUSED;
        case bambu::JOB_FAILED:   return C_FAILED;
        default:                  return C_IDLE;
    }
}

// What the printer is doing, in as few words as will say it. stg_cur is more specific than
// gcode_state ("Heating bed" rather than "Preparing"), so it wins whenever it has something
// to say, except during an ordinary print, where it would only ever say "printing".
void state_text(const bambu::Status &st, char *out, size_t cap) {
    const char *stage = bambu::stageText(st.stage);
    switch (st.job) {
        case bambu::JOB_PRINTING: snprintf(out, cap, "%s", stage ? stage : "Printing"); break;
        case bambu::JOB_PREPARE:  snprintf(out, cap, "%s", stage ? stage : "Preparing"); break;
        case bambu::JOB_PAUSED:
            if (stage && strcmp(stage, "Paused")) snprintf(out, cap, "Paused \xE2\x80\xA2 %s", stage);
            else                                  snprintf(out, cap, "Paused");
            break;
        case bambu::JOB_FINISHED: snprintf(out, cap, "Finished"); break;
        case bambu::JOB_FAILED:   snprintf(out, cap, "%s", stage ? stage : "Print failed"); break;
        case bambu::JOB_IDLE:     snprintf(out, cap, "Idle"); break;
        default:                  snprintf(out, cap, "%s", st.gcodeState[0] ? st.gcodeState : "Waiting"); break;
    }
}

void temp_text(float t, char *out, size_t cap) {
    if (t <= -999) snprintf(out, cap, "--");
    else           snprintf(out, cap, "%d\xC2\xB0", (int)lroundf(t));
}

// "of 220°" under a temperature only while it is still climbing toward its target. At
// temperature, or with the heater off, the number alone says everything.
void target_text(float cur, float tgt, char *out, size_t cap) {
    if (tgt <= 0 || cur <= -999 || fabsf(tgt - cur) < 3.0f) { out[0] = 0; return; }
    snprintf(out, cap, "of %d\xC2\xB0", (int)lroundf(tgt));
}

void remain_text(int min, char *out, size_t cap) {
    if (min < 0)        { out[0] = 0; return; }
    if (min == 0)       { snprintf(out, cap, "Almost done"); return; }
    if (min < 60)       snprintf(out, cap, "%dm left", min);
    else                snprintf(out, cap, "%dh %02dm left", min / 60, min % 60);
}

// The sentence for each reason there is nothing to show. Title says what is wrong; body
// says what to do about it, and where.
void link_message(const bambu::Status &st, const char **title, char *body, size_t cap) {
#ifdef ARDUINO
    const String ip = WiFi.localIP().toString();
    const char *addr = ip.c_str();
#else
    const char *addr = "192.168.1.50";   // a stand-in: the simulator has no address of its own
#endif
    switch (st.link) {
        case bambu::LINK_NOT_SET_UP:
            *title = "No printer yet";
            snprintf(body, cap, "Sign in to Bambu at\n" ORB_MDNS_ADDR "\nor %s", addr);
            break;
        case bambu::LINK_NO_WIFI:
            *title = "No WiFi";
            snprintf(body, cap, "The printer is watched through Bambu's cloud, which needs the Orb online.");
            break;
        case bambu::LINK_AUTH_FAILED:
            *title = "Sign in again";
            snprintf(body, cap, "Bambu sign-ins last about three months. Renew it at " ORB_MDNS_ADDR ".");
            break;
        case bambu::LINK_CLOUD_DOWN:
            *title = "Bambu not answering";
            snprintf(body, cap, "Could not reach Bambu's cloud. Trying again.");
            break;
        case bambu::LINK_PRINTER_SILENT:
            *title = "Printer not answering";
            snprintf(body, cap, "%s did not reply. It may be off, or offline.",
                     st.printer[0] ? st.printer : "The printer");
            break;
        case bambu::LINK_WAITING:
            *title = "Asking the printer";
            snprintf(body, cap, "%s", st.printer);
            break;
        case bambu::LINK_IDLE:
        case bambu::LINK_CONNECTING:
        default:
            *title = "Connecting";
            snprintf(body, cap, "%s", st.printer[0] ? st.printer : "Bambu cloud");
            break;
    }
}

void render_now() {
    if (!s_screen) return;
    bambu::Status st;
    bambu::snapshot(st);
    char buf[160];

    // Data, if any has arrived since connecting. A connection that drops keeps the last
    // status on the dial with the footer saying so, rather than blanking a print that is
    // almost certainly still running.
    const bool data = st.have;
    for (lv_obj_t *o : { s_pct, s_state, s_capNoz, s_capLay, s_capBed, s_valNoz, s_valLay,
                         s_valBed, s_tgtNoz, s_tgtBed, s_job, s_remain })
        show(o, data);
    show(s_msgTitle, !data);
    show(s_msgBody, !data);
    set_text(s_name, st.printer);

    if (!data) {
        const char *title = "";
        link_message(st, &title, buf, sizeof(buf));
        set_text(s_msgTitle, title);
        set_text(s_msgBody, buf);
        const bool bad = st.link == bambu::LINK_AUTH_FAILED || st.link == bambu::LINK_CLOUD_DOWN
                      || st.link == bambu::LINK_PRINTER_SILENT;
        lv_obj_set_style_text_color(s_msgTitle, lv_color_hex(bad ? C_PAUSED : C_TEXT), 0);
        lv_arc_set_value(s_ring, 0);
        set_text(s_foot, "");
        return;
    }

    const uint32_t accent = job_color(st.job);
    const bool active = st.job == bambu::JOB_PRINTING || st.job == bambu::JOB_PREPARE
                     || st.job == bambu::JOB_PAUSED   || st.job == bambu::JOB_FAILED;

    // Ring and percentage
    int pct = st.percent < 0 ? 0 : st.percent;
    if (st.job == bambu::JOB_FINISHED) pct = 100;
    if (st.job == bambu::JOB_IDLE)     pct = 0;
    lv_arc_set_value(s_ring, pct);
    lv_obj_set_style_arc_color(s_ring, lv_color_hex(accent), LV_PART_INDICATOR);
    if (st.job == bambu::JOB_IDLE) snprintf(buf, sizeof(buf), "Ready");
    else                           snprintf(buf, sizeof(buf), "%d%%", pct);
    set_text(s_pct, buf);
    lv_obj_set_style_text_color(s_pct, lv_color_hex(accent), 0);

    state_text(st, buf, sizeof(buf));
    set_text(s_state, buf);
    lv_obj_set_style_text_color(s_state, lv_color_hex(st.job == bambu::JOB_IDLE ? C_DIM : accent), 0);

    // The waist: nozzle, layer, bed
    temp_text(st.nozzle, buf, sizeof(buf)); set_text(s_valNoz, buf);
    temp_text(st.bed,    buf, sizeof(buf)); set_text(s_valBed, buf);
    target_text(st.nozzle, st.nozzleTarget, buf, sizeof(buf)); set_text(s_tgtNoz, buf);
    target_text(st.bed,    st.bedTarget,    buf, sizeof(buf)); set_text(s_tgtBed, buf);
    const bool layers = active && st.layers > 0;
    show(s_capLay, layers);
    show(s_valLay, layers);
    if (layers) {
        snprintf(buf, sizeof(buf), "%d/%d", st.layer < 0 ? 0 : st.layer, st.layers);
        set_text(s_valLay, buf);
    }

    // Job name and time left. Idle has neither; finished keeps the name of what finished.
    show(s_job, st.jobName[0] && st.job != bambu::JOB_IDLE);
    set_text(s_job, st.jobName);
    if (st.job == bambu::JOB_PRINTING || st.job == bambu::JOB_PREPARE || st.job == bambu::JOB_PAUSED)
        remain_text(st.remainMin, buf, sizeof(buf));
    else if (st.job == bambu::JOB_FINISHED) snprintf(buf, sizeof(buf), "Done");
    else buf[0] = 0;
    show(s_remain, buf[0] != 0);
    set_text(s_remain, buf);

    // Footer: freshness, or why it is not fresh. Says nothing when everything is current,
    // so a healthy screen carries no mark nobody asked for.
    const uint32_t now = millis();
    const uint32_t age = st.lastMs ? now - st.lastMs : 0;
    uint32_t col = C_STALE;
    if (st.link == bambu::LINK_CONNECTING)        snprintf(buf, sizeof(buf), "Reconnecting...");
    else if (st.link == bambu::LINK_CLOUD_DOWN)   snprintf(buf, sizeof(buf), "Bambu not answering");
    else if (st.link == bambu::LINK_AUTH_FAILED)  snprintf(buf, sizeof(buf), "Sign in again at " ORB_MDNS_ADDR);
    else if (st.link == bambu::LINK_NO_WIFI)      snprintf(buf, sizeof(buf), "No WiFi");
    else if (st.link == bambu::LINK_PRINTER_SILENT) snprintf(buf, sizeof(buf), "Printer not answering");
    else if (age > BAMBU_STALE_MS && active)      snprintf(buf, sizeof(buf), "updated %u min ago", (unsigned)(age / 60000));
    else { buf[0] = 0; col = C_DIM; }
    lv_obj_set_style_text_color(s_foot, lv_color_hex(col), 0);
    set_text(s_foot, buf);
    s_lastAgeMin = age / 60000;
}

void tick_cb(lv_timer_t *) {
    if (!s_screen) return;
    bambu::Status st;
    bambu::snapshot(st);
    const uint32_t ageMin = st.lastMs ? (millis() - st.lastMs) / 60000 : 0;
    if (bambu::takeDirty() || ageMin != s_lastAgeMin) render_now();
}

lv_obj_t *stat_caption(const char *text, int x) {
    lv_obj_t *l = label(s_screen, &lv_font_montserrat_12, C_CAPTION, STAT_Y - 30, x);
    lv_obj_set_style_text_letter_space(l, 2, 0);
    lv_label_set_text(l, text);
    return l;
}

} // namespace

lv_obj_t *printerview::screen() { return s_screen; }

lv_obj_t *printerview::build() {
    if (s_screen) return s_screen;
    s_screen = lv_obj_create(nullptr);
    lv_obj_set_style_bg_color(s_screen, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(s_screen, LV_OPA_COVER, 0);
    lv_obj_clear_flag(s_screen, LV_OBJ_FLAG_SCROLLABLE);

    // The ring: a full-circle track with the progress drawn from twelve o'clock, clockwise.
    s_ring = lv_arc_create(s_screen);
    lv_obj_set_size(s_ring, RING_SIZE, RING_SIZE);
    lv_obj_center(s_ring);
    lv_arc_set_rotation(s_ring, 270);
    lv_arc_set_bg_angles(s_ring, 0, 360);
    lv_arc_set_range(s_ring, 0, 100);
    lv_arc_set_value(s_ring, 0);
    lv_obj_remove_style(s_ring, nullptr, LV_PART_KNOB);
    lv_obj_clear_flag(s_ring, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_arc_width(s_ring, RING_W, LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_ring, RING_W, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(s_ring, lv_color_hex(C_TRACK), LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_ring, lv_color_hex(C_PRINTING), LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(s_ring, true, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(s_ring, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(s_ring, 0, 0);

    s_name  = label(s_screen, &lv_font_montserrat_16, C_DIM, NAME_Y);
    one_line(s_name, 240);
    s_pct   = label(s_screen, &lv_font_montserrat_48, C_PRINTING, PCT_Y);
    s_state = label(s_screen, &lv_font_montserrat_22, C_PRINTING, STATE_Y);
    one_line(s_state, 340);

    s_capNoz = stat_caption("NOZZLE", -STAT_COL);
    s_capLay = stat_caption("LAYER", 0);
    s_capBed = stat_caption("BED", STAT_COL);
    s_valNoz = label(s_screen, &lv_font_montserrat_32, C_TEXT, STAT_Y, -STAT_COL);
    s_valLay = label(s_screen, &lv_font_montserrat_24, C_TEXT, STAT_Y, 0);
    s_valBed = label(s_screen, &lv_font_montserrat_32, C_TEXT, STAT_Y, STAT_COL);
    s_tgtNoz = label(s_screen, &lv_font_montserrat_14, C_DIM, STAT_Y + 28, -STAT_COL);
    s_tgtBed = label(s_screen, &lv_font_montserrat_14, C_DIM, STAT_Y + 28, STAT_COL);

    s_job    = label(s_screen, &lv_font_montserrat_18, C_DIM, JOB_Y);
    one_line(s_job, JOB_W);
    s_remain = label(s_screen, &lv_font_montserrat_28, C_TEXT, REMAIN_Y);
    s_foot   = label(s_screen, &lv_font_montserrat_14, C_STALE, FOOT_Y);

    s_msgTitle = label(s_screen, &lv_font_montserrat_28, C_TEXT, -24);
    s_msgBody  = label(s_screen, &lv_font_montserrat_18, C_DIM, 40);
    lv_label_set_long_mode(s_msgBody, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_msgBody, MSG_W);

    if (!s_timer) s_timer = lv_timer_create(tick_cb, 1000, nullptr);
    s_lastAgeMin = UINT32_MAX;
    render_now();
    return s_screen;
}

// Timer first: a one-second tick still firing after the widgets are freed would walk
// dangling pointers on the UI thread, the "wedged display thread" in docs/memory.md.
void printerview::destroy() {
    if (s_timer) { lv_timer_del(s_timer); s_timer = nullptr; }
    if (s_screen) { lv_obj_del(s_screen); s_screen = nullptr; }
    s_ring = s_name = s_pct = s_state = nullptr;
    s_capNoz = s_capLay = s_capBed = nullptr;
    s_valNoz = s_valLay = s_valBed = nullptr;
    s_tgtNoz = s_tgtBed = nullptr;
    s_job = s_remain = s_foot = nullptr;
    s_msgTitle = s_msgBody = nullptr;
}

void printerview::onEnter() {
    bambu::wantLive(true);
    render_now();
}

void printerview::onExit() { bambu::wantLive(false); }

void printerview::onPress() { bambu::refresh(); }

void printerview::render() { render_now(); }
