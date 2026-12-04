// The parser for a Bambu printer's status reports. Shared by the device and the simulator,
// so the screen in a simulator capture is drawn from exactly what the device would merge.
#include "bambu.h"
#include <ArduinoJson.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#ifdef ARDUINO
#include <esp_heap_caps.h>
#endif

namespace {

#ifdef ARDUINO
// An X1 sends its whole state, AMS trays and all, in one report: well over ten kilobytes
// of JSON. The filter below keeps the document small, but the parser still allocates as it
// goes, and none of that should come out of internal RAM (docs/memory.md).
struct PsramAlloc : ArduinoJson::Allocator {
    void *allocate(size_t n) override   { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }
    void  deallocate(void *p) override  { heap_caps_free(p); }
    void *reallocate(void *p, size_t n) override {
        return heap_caps_realloc(p, n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
};
PsramAlloc s_alloc;
#define BAMBU_JSON_ALLOC (&s_alloc)
#else
#define BAMBU_JSON_ALLOC ArduinoJson::detail::DefaultAllocator::instance()
#endif

// The font has no fallback glyphs, so anything that is not printable ASCII would draw as
// an empty box (docs/adding-a-screen.md). A file name is whatever the owner typed into the
// slicer, so it is folded here, once, on the way in. The bytes of a multi-byte UTF-8
// character are dropped rather than replaced: a '?' in the middle of a file name reads as
// a fault, and a missing accent does not.
void fold_ascii(const char *in, char *out, size_t cap) {
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p && o + 1 < cap; ++p) {
        if (*p >= 0x20 && *p < 0x7F) out[o++] = (char)*p;
        // continuation and lead bytes of a multi-byte character are skipped
    }
    out[o] = '\0';
}

// Bambu Studio names the job after the .3mf, and that name usually ends in ".gcode.3mf"
// or ".3mf". The extension tells the person at the desk nothing, so it goes.
void strip_extension(char *s) {
    static const char *const ends[] = { ".gcode.3mf", ".3mf", ".gcode" };
    const size_t n = strlen(s);
    for (const char *e : ends) {
        const size_t m = strlen(e);
        if (n > m && strcasecmp(s + n - m, e) == 0) { s[n - m] = '\0'; return; }
    }
}

// A field that is absent leaves the old value alone: that is the whole of the
// partial-update handling. Bambu sends some numbers as strings on some models, so both
// are accepted.
template <typename T>
void take_num(JsonVariantConst v, T &dst) {
    if (v.isNull()) return;
    if (v.is<const char *>()) { dst = (T)atof(v.as<const char *>()); return; }
    if (v.is<float>() || v.is<int>() || v.is<long>()) dst = v.as<T>();
}

} // namespace

bambu::Job bambu::jobFromState(const char *s) {
    if (!s || !s[0])                   return JOB_UNKNOWN;
    if (!strcmp(s, "IDLE"))            return JOB_IDLE;
    if (!strcmp(s, "RUNNING"))         return JOB_PRINTING;
    if (!strcmp(s, "PAUSE"))           return JOB_PAUSED;
    if (!strcmp(s, "FINISH"))          return JOB_FINISHED;
    if (!strcmp(s, "FAILED"))          return JOB_FAILED;
    if (!strcmp(s, "PREPARE") || !strcmp(s, "SLICING") || !strcmp(s, "INIT"))
        return JOB_PREPARE;
    return JOB_UNKNOWN;
}

bool bambu::mergeReport(const char *json, size_t len, Status &st) {
    // Keep only the fields this screen draws. Everything else in an X1 report (AMS,
    // lights, xcam, upgrade state, ...) is skipped by the parser without being stored.
    JsonDocument filter(BAMBU_JSON_ALLOC);
    static const char *const keys[] = {
        "gcode_state", "mc_percent", "mc_remaining_time", "layer_num", "total_layer_num",
        "nozzle_temper", "nozzle_target_temper", "bed_temper", "bed_target_temper",
        "chamber_temper", "subtask_name", "stg_cur", "print_error",
    };
    for (const char *k : keys) filter["print"][k] = true;

    JsonDocument doc(BAMBU_JSON_ALLOC);
    const DeserializationError err =
        deserializeJson(doc, json, len, DeserializationOption::Filter(filter));
    if (err) return false;
    JsonObjectConst p = doc["print"].as<JsonObjectConst>();
    if (p.isNull()) return false;   // a reply to some other command; nothing for us

    if (p["gcode_state"].is<const char *>()) {
        snprintf(st.gcodeState, sizeof(st.gcodeState), "%s", p["gcode_state"].as<const char *>());
        st.job = jobFromState(st.gcodeState);
    }
    take_num(p["mc_percent"],           st.percent);
    take_num(p["mc_remaining_time"],    st.remainMin);
    take_num(p["layer_num"],            st.layer);
    take_num(p["total_layer_num"],      st.layers);
    take_num(p["nozzle_temper"],        st.nozzle);
    take_num(p["nozzle_target_temper"], st.nozzleTarget);
    take_num(p["bed_temper"],           st.bed);
    take_num(p["bed_target_temper"],    st.bedTarget);
    take_num(p["chamber_temper"],       st.chamber);
    take_num(p["stg_cur"],              st.stage);
    take_num(p["print_error"],          st.printError);
    if (p["subtask_name"].is<const char *>()) {
        fold_ascii(p["subtask_name"].as<const char *>(), st.jobName, sizeof(st.jobName));
        strip_extension(st.jobName);
    }
    if (st.percent > 100) st.percent = 100;
    st.have = true;
    return true;
}

// stg_cur in words. Only the stages worth putting on a dial are named; anything else
// returns nullptr and the screen falls back to the plain job state ("Preparing", "Paused").
// The numbers are the ones Bambu's printers report, as catalogued by the ha-bambulab
// integration. 0 is "printing" and 255 / -1 is "nothing", neither of which needs saying.
const char *bambu::stageText(int stage) {
    switch (stage) {
        case 1:  return "Bed leveling";
        case 2:  return "Heating bed";
        case 3:  return "Vibration compensation";
        case 4:  return "Changing filament";
        case 5:  return "Paused (M400)";
        case 6:  return "Filament ran out";
        case 7:  return "Heating nozzle";
        case 8:  return "Calibrating extrusion";
        case 9:  return "Scanning bed";
        case 10: return "Checking first layer";
        case 11: return "Identifying plate";
        case 12: return "Calibrating lidar";
        case 13: return "Homing";
        case 14: return "Cleaning nozzle";
        case 15: return "Checking temperature";
        case 16: return "Paused";
        case 17: return "Front cover fell";
        case 18: return "Calibrating lidar";
        case 19: return "Calibrating flow";
        case 20: return "Nozzle temperature fault";
        case 21: return "Bed temperature fault";
        case 22: return "Unloading filament";
        case 23: return "Skipped step";
        case 24: return "Loading filament";
        case 25: return "Calibrating motors";
        case 26: return "AMS lost";
        case 27: return "Heatbreak fan slow";
        case 28: return "Chamber temperature fault";
        case 29: return "Cooling chamber";
        case 30: return "Paused by G-code";
        case 32: return "Nozzle covered";
        case 33: return "Cutter error";
        case 34: return "First layer error";
        case 35: return "Nozzle clog";
        default: return nullptr;
    }
}
