// Bambu cloud: sign-in, the printer list, and the MQTT subscription that feeds the Printer
// screen. The threading contract is written at the top of bambu.h; read that first.
#include "bambu.h"
#include "config.h"
#include <string.h>
#include <stdio.h>
#include <new>

// ---------------------------------------------------------------------------------------
// Shared by both builds: the setup readout's JSON escaping.
// ---------------------------------------------------------------------------------------
namespace {
// Printer names are whatever the owner typed into Bambu Handy, so they are escaped before
// they go into the page's JSON. Control characters are dropped rather than encoded.
size_t json_str(char *out, size_t cap, const char *s) {
    size_t o = 0;
    auto put = [&](char c) { if (o + 1 < cap) out[o++] = c; };
    put('"');
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; ++p) {
        if (*p == '"' || *p == '\\') { put('\\'); put((char)*p); }
        else if (*p >= 0x20)         put((char)*p);
    }
    put('"');
    if (cap) out[o < cap ? o : cap - 1] = '\0';
    return o;
}
}

#ifdef ARDUINO
// =======================================================================================
// Device
// =======================================================================================
#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <ArduinoJson.h>
#include <esp_heap_caps.h>
#include <esp_crt_bundle.h>
#include <mqtt_client.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

// The SDK's root CA bundle, the same one the aircraft client links against.
extern const uint8_t bambuRootStart[] asm("_binary_x509_crt_bundle_start");
extern const uint8_t bambuRootEnd[]   asm("_binary_x509_crt_bundle_end");

namespace {

// ---- what is saved ---------------------------------------------------------------------
// A namespace of its own rather than a corner of `capsuleradar`, so "sign out" can clear
// it wholesale without any chance of touching WiFi or anything else.
constexpr const char *NVS_NS = "bambu";

struct Saved {
    char token[2048] = "";   // Bambu access tokens are long, and their length is not documented
    char uid[24]     = "";
    char serial[24]  = "";
    char name[bambu::NAME_BYTES] = "";
    char model[24]   = "";
    bool china       = false;
};
Saved *s_saved = nullptr;    // PSRAM: 1.3 KB has no business in internal RAM

// ---- status, shared with the MQTT task -------------------------------------------------
SemaphoreHandle_t s_lock = nullptr;
bambu::Status     s_status;
volatile bool     s_dirty = false;

struct Lock {
    Lock()  { if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY); }
    ~Lock() { if (s_lock) xSemaphoreGive(s_lock); }
};

void set_link(bambu::Link l) {
    Lock g;
    if (s_status.link != l) { s_status.link = l; s_dirty = true; }
}
bambu::Link get_link() { Lock g; return s_status.link; }

// ---- connection state ------------------------------------------------------------------
esp_mqtt_client_handle_t s_mqtt = nullptr;
volatile bool     s_want        = false;   // the Printer screen is up
volatile uint32_t s_leftAt      = 0;       // when it was last left
volatile bool     s_refreshReq  = false;
volatile bool     s_authFailed  = false;   // broker refused the token; stop until re-setup
volatile bool     s_connected   = false;
volatile uint32_t s_askedAt     = 0;       // last pushall
char s_topicReport[48] = "";
char s_topicRequest[48] = "";
char s_user[32] = "";
char s_clientId[32] = "";
char s_uri[64] = "";

// Reassembly. esp-mqtt hands over a report larger than its buffer in pieces, each with its
// offset into the whole; the pieces are copied here and parsed once the last one lands.
// Written and freed only by the MQTT task while it runs, and by the network task only
// after esp_mqtt_client_destroy() has returned, when that task no longer exists.
char  *s_rx    = nullptr;
size_t s_rxCap = 0;

// ---- setup conversation ----------------------------------------------------------------
enum ReqKind : uint8_t { REQ_NONE = 0, REQ_SIGNIN, REQ_CODE, REQ_TOKEN, REQ_CHOOSE, REQ_LIST, REQ_SIGNOUT };
struct Req {
    volatile ReqKind kind = REQ_NONE;
    char email[96]   = "";
    char secret[2048] = "";   // the password, the emailed code, or a pasted token
    char serial[24]  = "";
    bool china       = false;
};
Req *s_req = nullptr;

struct Dev { char serial[24]; char name[bambu::NAME_BYTES]; char model[24]; bool online; };
constexpr int MAX_DEVS = 8;
// Everything the setup page needs and the Printer screen does not: about a kilobyte that
// matters for the minute someone spends signing in, so it lives in PSRAM with Saved and Req
// rather than in static internal RAM for the life of the device.
struct SetupState {
    Dev  devs[MAX_DEVS];
    int  devN = 0;
    char msg[160] = "";
    char pendingEmail[96] = "";   // between "send me a code" and typing it in
    bool pendingChina = false;
};
SetupState *s_set = nullptr;
volatile bambu::SetupPhase s_phase = bambu::SETUP_IDLE;

void wipe(char *s, size_t n) { volatile char *p = s; while (n--) *p++ = 0; }

void setup_fail(const char *msg) {
    snprintf(s_set->msg, sizeof(s_set->msg), "%s", msg);
    s_phase = bambu::SETUP_ERROR;
    Serial.printf("[bambu] setup: %s\n", msg);
}

// ---- NVS -------------------------------------------------------------------------------
void load_saved() {
    Preferences p;
    if (!p.begin(NVS_NS, true)) return;   // namespace absent on a fresh Orb: nothing saved
    p.getString("tok",   s_saved->token,  sizeof(s_saved->token));
    p.getString("uid",   s_saved->uid,    sizeof(s_saved->uid));
    p.getString("sn",    s_saved->serial, sizeof(s_saved->serial));
    p.getString("name",  s_saved->name,   sizeof(s_saved->name));
    p.getString("model", s_saved->model,  sizeof(s_saved->model));
    s_saved->china = p.getBool("cn", false);
    p.end();
}

void store_saved() {
    Preferences p;
    if (!p.begin(NVS_NS, false)) { Serial.println("[bambu] NVS open failed"); return; }
    p.putString("tok",   s_saved->token);
    p.putString("uid",   s_saved->uid);
    p.putString("sn",    s_saved->serial);
    p.putString("name",  s_saved->name);
    p.putString("model", s_saved->model);
    p.putBool("cn", s_saved->china);
    p.end();
}

void clear_saved() {
    Preferences p;
    if (p.begin(NVS_NS, false)) { p.clear(); p.end(); }
    wipe(s_saved->token, sizeof(s_saved->token));
    *s_saved = Saved{};
}

// ---- HTTPS to Bambu's account API ------------------------------------------------------
struct PsramAlloc : ArduinoJson::Allocator {
    void *allocate(size_t n) override  { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }
    void  deallocate(void *p) override { heap_caps_free(p); }
    void *reallocate(void *p, size_t n) override { return heap_caps_realloc(p, n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }
};
PsramAlloc s_alloc;

// One request, answered as JSON. Returns the HTTP status, or a negative number when the
// request never got an answer. Verified TLS: these requests carry a password or a token.
int api(bool china, const char *method, const char *path, const char *body,
        const char *bearer, JsonDocument &out) {
    char url[160];
    snprintf(url, sizeof(url), "https://%s%s", china ? BAMBU_API_CN : BAMBU_API_US, path);
    WiFiClientSecure client;
    client.setCACertBundle(bambuRootStart, (size_t)(bambuRootEnd - bambuRootStart));
    client.setHandshakeTimeout(10);
    HTTPClient http;
    http.setReuse(false);
    http.setConnectTimeout(ADSB_CONNECT_MS);
    http.setTimeout(15000);
    if (!http.begin(client, url)) return -1;
    // Our own name, as Bambu asked of third-party clients on 2026-11-12, so anything this
    // sends can be told apart from a slicer's traffic.
    http.setUserAgent(ORB_USER_AGENT);
    http.addHeader("X-BBL-Client-Name", BAMBU_CLIENT_NAME);
    http.addHeader("X-BBL-Client-Version", FW_VERSION);
    http.addHeader("Accept", "application/json");
    if (body) http.addHeader("Content-Type", "application/json");
    if (bearer && bearer[0]) {
        // "Bearer " + a token over a kilobyte: built in PSRAM, not as an Arduino String
        // concatenation in internal RAM.
        const size_t n = strlen(bearer) + 8;
        char *h = (char *)heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
        if (!h) { http.end(); return -1; }
        snprintf(h, n, "Bearer %s", bearer);
        http.addHeader("Authorization", h);
        heap_caps_free(h);
    }
    const int code = body ? http.sendRequest(method, (uint8_t *)body, strlen(body))
                          : http.sendRequest(method);
    if (code > 0) {
        const String s = http.getString();
        out.clear();
        if (s.length()) deserializeJson(out, s);
    }
    Serial.printf("[bambu] %s %s -> %d\n", method, path, code);
    http.end();
    client.stop();
    return code;
}

// Bambu's error replies carry the reason in one of a few fields depending on the endpoint.
void reason(JsonDocument &d, const char *fallback, char *out, size_t cap) {
    const char *r = nullptr;
    for (const char *k : { "error", "message", "msg" })
        if (d[k].is<const char *>() && d[k].as<const char *>()[0]) { r = d[k].as<const char *>(); break; }
    snprintf(out, cap, "%s", r ? r : fallback);
}

// With a token in hand: who is this, and which printers are theirs.
bool fetch_account_and_devices() {
    JsonDocument d(&s_alloc);
    int code = api(s_saved->china, "GET", "/v1/design-user-service/my/preference", nullptr,
                   s_saved->token, d);
    if (code == 401 || code == 403) { setup_fail("Bambu did not accept that sign-in. Try again."); return false; }
    if (code != 200 || d["uid"].isNull()) {
        char m[120]; reason(d, "Could not read your Bambu account.", m, sizeof(m)); setup_fail(m);
        return false;
    }
    // uid is a number in this reply; MQTT wants it as text after "u_".
    if (d["uid"].is<const char *>()) snprintf(s_saved->uid, sizeof(s_saved->uid), "%s", d["uid"].as<const char *>());
    else snprintf(s_saved->uid, sizeof(s_saved->uid), "%llu", (unsigned long long)d["uid"].as<uint64_t>());

    code = api(s_saved->china, "GET", "/v1/iot-service/api/user/bind", nullptr, s_saved->token, d);
    if (code != 200) {
        char m[120]; reason(d, "Could not read your printer list.", m, sizeof(m)); setup_fail(m);
        return false;
    }
    s_set->devN = 0;
    for (JsonObjectConst o : d["devices"].as<JsonArrayConst>()) {
        if (s_set->devN >= MAX_DEVS) break;
        Dev &v = s_set->devs[s_set->devN];
        snprintf(v.serial, sizeof(v.serial), "%s", o["dev_id"] | "");
        snprintf(v.name,   sizeof(v.name),   "%s", o["name"] | "");
        // dev_product_name is the friendly one ("X1 Carbon", "A1 mini"); the other is a code.
        const char *m = o["dev_product_name"] | "";
        if (!m[0]) m = o["dev_model_name"] | "";
        snprintf(v.model, sizeof(v.model), "%s", m);
        v.online = o["online"] | false;
        if (v.serial[0]) ++s_set->devN;
    }
    if (s_set->devN == 0) { setup_fail("Signed in, but there are no printers on this Bambu account."); return false; }
    store_saved();   // the token is good; keep it even before a printer is picked
    snprintf(s_set->msg, sizeof(s_set->msg), "Signed in. Choose the printer to watch.");
    s_phase = bambu::SETUP_CHOOSE;
    return true;
}

bool take_token(JsonDocument &d) {
    const char *t = d["accessToken"] | "";
    if (!t[0]) return false;
    snprintf(s_saved->token, sizeof(s_saved->token), "%s", t);
    s_saved->china = s_set->pendingChina;
    s_authFailed = false;
    return true;
}

void run_signin() {
    s_set->pendingChina = s_req->china;
    snprintf(s_set->pendingEmail, sizeof(s_set->pendingEmail), "%s", s_req->email);
    JsonDocument body(&s_alloc);
    body["account"]  = s_req->email;
    body["password"] = s_req->secret;
    char buf[512];
    serializeJson(body, buf, sizeof(buf));
    wipe(s_req->secret, sizeof(s_req->secret));
    body.clear();

    JsonDocument d(&s_alloc);
    const int code = api(s_set->pendingChina, "POST", "/v1/user-service/user/login", buf, nullptr, d);
    wipe(buf, sizeof(buf));
    if (code < 0) { setup_fail("Could not reach Bambu's sign-in server. Check the Orb's WiFi."); return; }
    if (take_token(d)) { fetch_account_and_devices(); return; }

    const char *type = d["loginType"] | "";
    if (!strcmp(type, "verifyCode")) {
        // Bambu wants a code it emails. Ask it to send one.
        JsonDocument rq(&s_alloc);
        rq["email"] = s_set->pendingEmail;
        rq["type"]  = "codeLogin";
        char b2[200];
        serializeJson(rq, b2, sizeof(b2));
        JsonDocument d2(&s_alloc);
        const int c2 = api(s_set->pendingChina, "POST", "/v1/user-service/user/sendemail/code", b2, nullptr, d2);
        if (c2 != 200) { char m[120]; reason(d2, "Bambu would not send a sign-in code.", m, sizeof(m)); setup_fail(m); return; }
        snprintf(s_set->msg, sizeof(s_set->msg), "Bambu has emailed a code to %s. Type it in below.", s_set->pendingEmail);
        s_phase = bambu::SETUP_NEED_CODE;
        return;
    }
    if (!strcmp(type, "tfa")) {
        setup_fail("This account uses an authenticator app for two-step sign-in, which the Orb "
                   "cannot do. Use 'Paste a token' instead.");
        return;
    }
    char m[120];
    reason(d, code == 403 ? "Bambu refused the sign-in request (it may be blocking non-app clients). "
                            "Use 'Paste a token' instead."
                          : "Bambu did not accept that email and password.", m, sizeof(m));
    setup_fail(m);
}

void run_code() {
    JsonDocument body(&s_alloc);
    body["account"] = s_set->pendingEmail;
    body["code"]    = s_req->secret;
    char buf[200];
    serializeJson(body, buf, sizeof(buf));
    wipe(s_req->secret, sizeof(s_req->secret));
    JsonDocument d(&s_alloc);
    const int code = api(s_set->pendingChina, "POST", "/v1/user-service/user/login", buf, nullptr, d);
    wipe(buf, sizeof(buf));
    if (take_token(d)) { fetch_account_and_devices(); return; }
    char m[120];
    reason(d, code < 0 ? "Could not reach Bambu's sign-in server." : "That code was not accepted. "
                         "Codes expire after a few minutes; sign in again for a new one.", m, sizeof(m));
    setup_fail(m);
}

void run_token() {
    // Trim whitespace a copy-paste tends to bring with it.
    char *t = s_req->secret;
    while (*t == ' ' || *t == '\n' || *t == '\r' || *t == '\t' || *t == '"') ++t;
    size_t n = strlen(t);
    while (n && (t[n-1] == ' ' || t[n-1] == '\n' || t[n-1] == '\r' || t[n-1] == '\t' || t[n-1] == '"')) t[--n] = 0;
    if (n < 20) { wipe(s_req->secret, sizeof(s_req->secret)); setup_fail("That does not look like a Bambu token."); return; }
    snprintf(s_saved->token, sizeof(s_saved->token), "%s", t);
    s_saved->china = s_req->china;
    s_authFailed = false;
    wipe(s_req->secret, sizeof(s_req->secret));
    fetch_account_and_devices();
}

void stop_mqtt();   // below

void run_choose() {
    for (int i = 0; i < s_set->devN; ++i) {
        if (strcmp(s_set->devs[i].serial, s_req->serial)) continue;
        snprintf(s_saved->serial, sizeof(s_saved->serial), "%s", s_set->devs[i].serial);
        snprintf(s_saved->name,   sizeof(s_saved->name),   "%s", s_set->devs[i].name);
        snprintf(s_saved->model,  sizeof(s_saved->model),  "%s", s_set->devs[i].model);
        store_saved();
        stop_mqtt();                 // a different printer means a different topic
        { Lock g; s_status = bambu::Status{}; s_dirty = true; }
        snprintf(s_set->msg, sizeof(s_set->msg), "Watching %s. Turn the Orb's knob to the Printer screen.",
                 s_saved->name[0] ? s_saved->name : s_saved->serial);
        s_phase = bambu::SETUP_DONE;
        return;
    }
    setup_fail("That printer is not on the list any more. Sign in again.");
}

// ---- MQTT ------------------------------------------------------------------------------
void pushall() {
    if (!s_mqtt || !s_connected) return;
    // The one request this client ever publishes: "send me everything". Read-only.
    static const char *const msg =
        "{\"pushing\":{\"sequence_id\":\"0\",\"command\":\"pushall\",\"version\":1,\"push_target\":1}}";
    esp_mqtt_client_publish(s_mqtt, s_topicRequest, msg, 0, 0, 0);
    s_askedAt = millis();
    Serial.println("[bambu] pushall");
}

void handle_data(esp_mqtt_event_handle_t e) {
    const size_t total = (size_t)e->total_data_len;
    const size_t off   = (size_t)e->current_data_offset;
    if (total == 0 || total > BAMBU_RX_MAX) return;   // too big to be a status report we want
    if (off == 0) {
        if (s_rxCap < total + 1) {
            heap_caps_free(s_rx);
            s_rx = (char *)heap_caps_malloc(total + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            s_rxCap = s_rx ? total + 1 : 0;
        }
    }
    if (!s_rx || off + (size_t)e->data_len > total) return;
    memcpy(s_rx + off, e->data, e->data_len);
    if (off + (size_t)e->data_len < total) return;    // more pieces to come
    s_rx[total] = '\0';

    // Merge into a copy outside the lock, so the UI thread never waits on a parse.
    bambu::Status st;
    { Lock g; st = s_status; }
    if (!bambu::mergeReport(s_rx, total, st)) return;
    st.lastMs = millis();
    st.link   = bambu::LINK_LIVE;
    { Lock g; s_status = st; s_dirty = true; }
}

void on_mqtt(void *, esp_event_base_t, int32_t id, void *data) {
    esp_mqtt_event_handle_t e = (esp_mqtt_event_handle_t)data;
    switch ((esp_mqtt_event_id_t)id) {
        case MQTT_EVENT_BEFORE_CONNECT:
            if (get_link() != bambu::LINK_AUTH_FAILED) set_link(bambu::LINK_CONNECTING);
            break;
        case MQTT_EVENT_CONNECTED:
            s_connected = true;
            Serial.println("[bambu] connected");
            esp_mqtt_client_subscribe(s_mqtt, s_topicReport, 0);
            set_link(bambu::LINK_WAITING);
            pushall();
            break;
        case MQTT_EVENT_DATA:
            handle_data(e);
            break;
        case MQTT_EVENT_ERROR:
            if (e->error_handle->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED) {
                const auto rc = e->error_handle->connect_return_code;
                Serial.printf("[bambu] broker refused: %d\n", (int)rc);
                if (rc == MQTT_CONNECTION_REFUSE_BAD_USERNAME || rc == MQTT_CONNECTION_REFUSE_NOT_AUTHORIZED) {
                    s_authFailed = true;          // the network task stops the client
                    set_link(bambu::LINK_AUTH_FAILED);
                } else {
                    set_link(bambu::LINK_CLOUD_DOWN);
                }
            } else if (e->error_handle->error_type == MQTT_ERROR_TYPE_TCP_TRANSPORT) {
                Serial.printf("[bambu] transport error tls=0x%x stack=0x%x sock=%d\n",
                              e->error_handle->esp_tls_last_esp_err, e->error_handle->esp_tls_stack_err,
                              e->error_handle->esp_transport_sock_errno);
                if (get_link() != bambu::LINK_AUTH_FAILED) set_link(bambu::LINK_CLOUD_DOWN);
            }
            break;
        case MQTT_EVENT_DISCONNECTED: {
            s_connected = false;
            Serial.println("[bambu] disconnected");
            const bambu::Link l = get_link();
            // An error above already said why; only a drop from a working connection is
            // "reconnecting". esp-mqtt retries on its own after reconnect_timeout_ms.
            if (l == bambu::LINK_LIVE || l == bambu::LINK_WAITING || l == bambu::LINK_PRINTER_SILENT)
                set_link(bambu::LINK_CONNECTING);
            break;
        }
        default: break;
    }
}

void start_mqtt() {
    snprintf(s_uri, sizeof(s_uri), "mqtts://%s:8883", s_saved->china ? BAMBU_MQTT_CN : BAMBU_MQTT_US);
    snprintf(s_user, sizeof(s_user), "u_%s", s_saved->uid);
    snprintf(s_topicReport,  sizeof(s_topicReport),  "device/%s/report",  s_saved->serial);
    snprintf(s_topicRequest, sizeof(s_topicRequest), "device/%s/request", s_saved->serial);
    uint8_t mac[6]; WiFi.macAddress(mac);
    snprintf(s_clientId, sizeof(s_clientId), "theorb-%02x%02x%02x%02x", mac[2], mac[3], mac[4], mac[5]);

    esp_crt_bundle_set(bambuRootStart, (size_t)(bambuRootEnd - bambuRootStart));
    esp_mqtt_client_config_t cfg = {};
    cfg.broker.address.uri                      = s_uri;
    cfg.broker.verification.crt_bundle_attach   = esp_crt_bundle_attach;
    cfg.credentials.username                    = s_user;
    cfg.credentials.client_id                   = s_clientId;
    cfg.credentials.authentication.password     = s_saved->token;
    cfg.session.keepalive                       = 60;
    cfg.network.reconnect_timeout_ms            = 15000;
    cfg.network.timeout_ms                      = 15000;
    cfg.buffer.size                             = 4096;   // larger reports arrive in pieces
    cfg.buffer.out_size                         = 512;
    cfg.task.stack_size                         = 6144;
    s_mqtt = esp_mqtt_client_init(&cfg);
    if (!s_mqtt) { set_link(bambu::LINK_CLOUD_DOWN); return; }
    esp_mqtt_client_register_event(s_mqtt, MQTT_EVENT_ANY, on_mqtt, nullptr);
    s_connected = false;
    s_askedAt = 0;
    // `have` is left alone: coming back to the screen shows the last status with
    // "Reconnecting..." under it rather than blanking a print that is still running.
    { Lock g; s_status.link = bambu::LINK_CONNECTING; s_dirty = true; }
    esp_mqtt_client_start(s_mqtt);
    Serial.printf("[bambu] connecting to %s as %s for %s\n", s_uri, s_user, s_saved->serial);
}

void stop_mqtt() {
    if (!s_mqtt) return;
    // destroy() stops the client and waits for its task to end, so after this returns
    // nothing else can be writing into s_rx and it is safe to free here.
    esp_mqtt_client_destroy(s_mqtt);
    s_mqtt = nullptr;
    s_connected = false;
    heap_caps_free(s_rx); s_rx = nullptr; s_rxCap = 0;
    Serial.println("[bambu] closed");
}

} // namespace

// ---- public ----------------------------------------------------------------------------
void bambu::begin() {
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    if (!s_saved) s_saved = new (heap_caps_malloc(sizeof(Saved), MALLOC_CAP_SPIRAM)) Saved();
    if (!s_req)   s_req   = new (heap_caps_malloc(sizeof(Req),   MALLOC_CAP_SPIRAM)) Req();
    if (!s_set)   s_set   = new (heap_caps_malloc(sizeof(SetupState), MALLOC_CAP_SPIRAM)) SetupState();
    load_saved();
    Lock g;
    snprintf(s_status.printer, sizeof(s_status.printer), "%s", s_saved->name);
    snprintf(s_status.model,   sizeof(s_status.model),   "%s", s_saved->model);
    s_status.link = configured() ? LINK_IDLE : LINK_NOT_SET_UP;
    if (configured()) s_phase = SETUP_DONE;
    Serial.printf("[bambu] %s\n", configured() ? s_saved->name : "not set up");
}

bool bambu::configured() {
    return s_saved && s_saved->token[0] && s_saved->uid[0] && s_saved->serial[0];
}

void bambu::wantLive(bool on) {
    if (!on && s_want) s_leftAt = millis();
    s_want = on;
}

void bambu::refresh() { s_refreshReq = true; }

void bambu::snapshot(Status &out) { Lock g; out = s_status; }

bool bambu::takeDirty() {
    if (!s_dirty) return false;
    s_dirty = false;
    return true;
}

void bambu::step() {
    if (!s_saved || !s_req || !s_set) return;
    const uint32_t now = millis();

    // 1. The setup page's request, if one is waiting. One per pass.
    const ReqKind k = s_req->kind;
    if (k != REQ_NONE) {
        if (WiFi.status() != WL_CONNECTED && k != REQ_SIGNOUT) setup_fail("The Orb is not on WiFi.");
        else switch (k) {
            case REQ_SIGNIN:  run_signin(); break;
            case REQ_CODE:    run_code();   break;
            case REQ_TOKEN:   run_token();  break;
            case REQ_CHOOSE:  run_choose(); break;
            case REQ_LIST:
                if (s_saved->token[0]) fetch_account_and_devices();
                else setup_fail("Not signed in.");
                break;
            case REQ_SIGNOUT:
                stop_mqtt();
                clear_saved();
                s_set->devN = 0;
                s_authFailed = false;
                { Lock g; s_status = Status{}; s_dirty = true; }
                snprintf(s_set->msg, sizeof(s_set->msg), "Signed out. The Orb has forgotten the token.");
                s_phase = SETUP_IDLE;
                break;
            default: break;
        }
        s_req->kind = REQ_NONE;
        if (configured()) {
            Lock g;
            snprintf(s_status.printer, sizeof(s_status.printer), "%s", s_saved->name);
            snprintf(s_status.model,   sizeof(s_status.model),   "%s", s_saved->model);
        }
    }

    // 2. The connection: held while the screen is up, and for a grace period after.
    if (!configured()) { stop_mqtt(); set_link(LINK_NOT_SET_UP); return; }
    if (s_authFailed)  { stop_mqtt(); set_link(LINK_AUTH_FAILED); return; }
    const bool wifi = WiFi.status() == WL_CONNECTED;
    const bool keep = s_want || (s_leftAt && now - s_leftAt < BAMBU_GRACE_MS);
    if (!wifi) { stop_mqtt(); set_link(LINK_NO_WIFI); return; }
    if (!keep) { if (s_mqtt) stop_mqtt(); set_link(LINK_IDLE); return; }
    if (!s_mqtt) start_mqtt();

    // 3. A knob press asks for everything again, but not more than once a minute.
    if (s_refreshReq) {
        s_refreshReq = false;
        if (s_connected && now - s_askedAt >= BAMBU_PUSHALL_MIN_MS) pushall();
    }

    // 4. Connected and asked, but the printer has said nothing: it is off, or offline.
    if (s_connected && s_askedAt && get_link() == LINK_WAITING && now - s_askedAt > BAMBU_SILENT_MS)
        set_link(LINK_PRINTER_SILENT);
}

// ---- setup entry points (UI thread: the web handlers) ----------------------------------
// Each leaves a request for the network task and returns. A request already in flight is
// not overwritten: the page shows "busy" until it finishes.
namespace {
bool claim(ReqKind k) {
    if (!s_req || !s_set || s_req->kind != REQ_NONE || s_phase == bambu::SETUP_BUSY) return false;
    s_phase = bambu::SETUP_BUSY;
    snprintf(s_set->msg, sizeof(s_set->msg), "Talking to Bambu...");
    (void)k;
    return true;
}
}

void bambu::setupSignIn(const char *email, const char *password, bool china) {
    if (!claim(REQ_SIGNIN)) return;
    snprintf(s_req->email,  sizeof(s_req->email),  "%s", email ? email : "");
    snprintf(s_req->secret, sizeof(s_req->secret), "%s", password ? password : "");
    s_req->china = china;
    s_req->kind  = REQ_SIGNIN;
}
void bambu::setupCode(const char *code) {
    if (!claim(REQ_CODE)) return;
    snprintf(s_req->secret, sizeof(s_req->secret), "%s", code ? code : "");
    s_req->kind = REQ_CODE;
}
void bambu::setupToken(const char *token, bool china) {
    if (!claim(REQ_TOKEN)) return;
    snprintf(s_req->secret, sizeof(s_req->secret), "%s", token ? token : "");
    s_req->china = china;
    s_req->kind  = REQ_TOKEN;
}
void bambu::setupChoose(const char *serial) {
    if (!claim(REQ_CHOOSE)) return;
    snprintf(s_req->serial, sizeof(s_req->serial), "%s", serial ? serial : "");
    s_req->kind = REQ_CHOOSE;
}
void bambu::setupList() {
    if (!claim(REQ_LIST)) return;
    s_req->kind = REQ_LIST;
}
void bambu::setupSignOut() {
    if (!claim(REQ_SIGNOUT)) return;
    s_req->kind = REQ_SIGNOUT;
}

size_t bambu::setupJson(char *out, size_t cap) {
    static const char *const names[] = { "idle", "busy", "code", "choose", "done", "error" };
    if (!s_set) return (size_t)snprintf(out, cap, "{\"phase\":\"idle\"}");
    Status st; snapshot(st);
    static const char *const links[] = { "not_set_up", "no_wifi", "idle", "connecting", "auth_failed",
                                         "cloud_down", "waiting", "printer_silent", "live" };
    size_t o = snprintf(out, cap, "{\"phase\":\"%s\",\"link\":\"%s\",\"signedIn\":%s,\"msg\":",
                        names[s_phase], links[st.link],
                        (s_saved && s_saved->token[0]) ? "true" : "false");
    if (o >= cap) return cap;
    o += json_str(out + o, cap - o, s_set->msg);
    if (o < cap) o += snprintf(out + o, cap - o, ",\"printer\":");
    if (o < cap) o += json_str(out + o, cap - o, configured() ? s_saved->name : "");
    if (o < cap) o += snprintf(out + o, cap - o, ",\"devices\":[");
    for (int i = 0; i < s_set->devN && o < cap; ++i) {
        o += snprintf(out + o, cap - o, "%s{\"serial\":", i ? "," : "");
        if (o < cap) o += json_str(out + o, cap - o, s_set->devs[i].serial);
        if (o < cap) o += snprintf(out + o, cap - o, ",\"name\":");
        if (o < cap) o += json_str(out + o, cap - o, s_set->devs[i].name);
        if (o < cap) o += snprintf(out + o, cap - o, ",\"model\":");
        if (o < cap) o += json_str(out + o, cap - o, s_set->devs[i].model);
        if (o < cap) o += snprintf(out + o, cap - o, ",\"online\":%s}", s_set->devs[i].online ? "true" : "false");
    }
    if (o < cap) o += snprintf(out + o, cap - o, "]}");
    return o < cap ? o : cap - 1;
}

#else
// =======================================================================================
// Simulator: no MQTT, no sign-in. The status is whatever simDemo() last put there, so a
// headless capture can photograph each state the device can be in.
// =======================================================================================
namespace { bambu::Status s_status; bool s_dirty = true; }

void bambu::begin() {}
bool bambu::configured()        { return true; }
void bambu::wantLive(bool)      {}
void bambu::refresh()           {}
void bambu::snapshot(Status &o) { o = s_status; }
bool bambu::takeDirty()         { bool d = s_dirty; s_dirty = false; return d; }
void bambu::step()              {}
void bambu::setupSignIn(const char *, const char *, bool) {}
void bambu::setupCode(const char *) {}
void bambu::setupToken(const char *, bool) {}
void bambu::setupChoose(const char *) {}
void bambu::setupList() {}
void bambu::setupSignOut() {}
size_t bambu::setupJson(char *out, size_t cap) { return (size_t)snprintf(out, cap, "{\"phase\":\"done\"}"); }

// Reports shaped like the real ones, fed through the real parser.
bool bambu::simDemo(int which) {
    Status st;
    auto feed = [&](const char *j) { mergeReport(j, strlen(j), st); st.link = LINK_LIVE; };
    switch (which) {
    case 0:   // an X1 Carbon, a quarter of the way through: the full report it sends
        snprintf(st.printer, sizeof(st.printer), "Workshop X1C");
        snprintf(st.model, sizeof(st.model), "X1 Carbon");
        feed("{\"print\":{\"gcode_state\":\"RUNNING\",\"mc_percent\":25,\"mc_remaining_time\":83,"
             "\"layer_num\":31,\"total_layer_num\":124,\"nozzle_temper\":219.4,\"nozzle_target_temper\":220,"
             "\"bed_temper\":55.1,\"bed_target_temper\":55,\"chamber_temper\":31,\"stg_cur\":0,"
             "\"subtask_name\":\"Waveshare_Amoled_175_Stand_v33.gcode.3mf\",\"ams\":{\"ams\":[]}}}");
        break;
    case 1:   // an A1 mini: a pushall, then the partial updates it sends after
        snprintf(st.printer, sizeof(st.printer), "Classroom A1 mini");
        snprintf(st.model, sizeof(st.model), "A1 mini");
        feed("{\"print\":{\"gcode_state\":\"PREPARE\",\"mc_percent\":0,\"mc_remaining_time\":46,"
             "\"layer_num\":0,\"total_layer_num\":210,\"nozzle_temper\":24,\"nozzle_target_temper\":0,"
             "\"bed_temper\":24,\"bed_target_temper\":0,\"stg_cur\":2,\"subtask_name\":\"switch_cap_x12\"}}");
        feed("{\"print\":{\"bed_temper\":48.6,\"bed_target_temper\":65}}");   // only what changed
        feed("{\"print\":{\"nozzle_temper\":151.2}}");
        break;
    case 2:   // paused for filament
        snprintf(st.printer, sizeof(st.printer), "Classroom A1 mini");
        feed("{\"print\":{\"gcode_state\":\"PAUSE\",\"mc_percent\":62,\"mc_remaining_time\":18,\"layer_num\":130,"
             "\"total_layer_num\":210,\"nozzle_temper\":205,\"nozzle_target_temper\":220,\"bed_temper\":65,"
             "\"bed_target_temper\":65,\"stg_cur\":6,\"subtask_name\":\"switch_cap_x12\"}}");
        break;
    case 3:   // done
        snprintf(st.printer, sizeof(st.printer), "Workshop X1C");
        feed("{\"print\":{\"gcode_state\":\"FINISH\",\"mc_percent\":100,\"mc_remaining_time\":0,\"layer_num\":124,"
             "\"total_layer_num\":124,\"nozzle_temper\":61,\"nozzle_target_temper\":0,\"bed_temper\":44,"
             "\"bed_target_temper\":0,\"subtask_name\":\"Waveshare_Amoled_175_Stand_v33.gcode.3mf\"}}");
        break;
    case 4:   // idle
        snprintf(st.printer, sizeof(st.printer), "Workshop X1C");
        feed("{\"print\":{\"gcode_state\":\"IDLE\",\"mc_percent\":0,\"nozzle_temper\":27,\"nozzle_target_temper\":0,"
             "\"bed_temper\":26,\"bed_target_temper\":0,\"subtask_name\":\"\"}}");
        break;
    case 5:   // failed
        snprintf(st.printer, sizeof(st.printer), "Workshop X1C");
        feed("{\"print\":{\"gcode_state\":\"FAILED\",\"mc_percent\":41,\"layer_num\":51,\"total_layer_num\":124,"
             "\"nozzle_temper\":180,\"bed_temper\":50,\"stg_cur\":35,\"print_error\":117473287,"
             "\"subtask_name\":\"bracket_left\"}}");
        break;
    case 6:  st = Status{}; st.link = LINK_NOT_SET_UP; break;
    case 7:  st = Status{}; snprintf(st.printer, sizeof(st.printer), "Workshop X1C"); st.link = LINK_AUTH_FAILED; break;
    case 8:  st = Status{}; snprintf(st.printer, sizeof(st.printer), "Workshop X1C"); st.link = LINK_PRINTER_SILENT; break;
    default: return false;
    }
    st.lastMs = 0;
    s_status = st;
    s_dirty = true;
    return true;
}
#endif
