#include "webhandler.h"

#include <esp_heap_caps.h>
#include <esp_ota_ops.h>
#include <esp_timer.h>
#include "rtchandler.h"
#include "course_store.h"
#include "course_param.h"
#include <new>
#include "config.h"
#include "sysstate.h"
#include "schedule.h"
#include "deviceerror.h"
#include "mp3handler.h"
#include "relayhandler.h"
#include "authreset.h"
#include "timesync.h"
#include "wifihandler.h"
#include "device.h"
#include <LittleFS.h>
#include <WiFi.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include "mbedtls/md.h"
#include "mbedtls/pkcs5.h"
#include "mbedtls/base64.h"
#include <esp_system.h>
#include <lwip/sockets.h>

// Arduino-ESP32 WebServer::arg returns String by value. Parsing.cpp appends
// plain last. Transfer its buffer once, instead of copying and retaining it
// in _currentArgs until the next request. Reject truncated bodies.
class GongServer : public WebServer {
public:
    GongServer() : WebServer(80) {}
    String takeBody() {
        if (!_currentArgs || !_currentArgCount) return String();
        auto& body = _currentArgs[_currentArgCount-1];
        if (body.key != "plain") return String();
        String data = std::move(body.value);
        if (_clientContentLength <= 0 || data.length() != size_t(_clientContentLength)) return String();
        return data;
    }
};
static GongServer server;

// The UI is compiled INTO the firmware (platformio.ini: board_build.embed_files).
// It used to live on LittleFS, so every UI change needed `uploadfs` — which
// rewrites the whole partition and wiped settings, schedule edits and course
// progress with it. The pages are gzip-compressed at build time
// (scripts/gzip_web.py) and sent as-is with Content-Encoding: gzip.
extern const uint8_t index_html_start[] asm("_binary_web_gz_index_html_gz_start");
extern const uint8_t index_html_end[]   asm("_binary_web_gz_index_html_gz_end");
extern const uint8_t info_html_start[]  asm("_binary_web_gz_info_html_gz_start");
extern const uint8_t info_html_end[]    asm("_binary_web_gz_info_html_gz_end");
extern const uint8_t guide_html_start[] asm("_binary_web_gz_guide_html_gz_start");
extern const uint8_t guide_html_end[]   asm("_binary_web_gz_guide_html_gz_end");

// -------------------------------------------------------
// Response plumbing. Handlers run under sys_lock() (they touch the schedule,
// WiFi state that controlTask also uses) but must NOT send while
// holding it: a slow client would then stall the scheduler for as long as
// the TCP write blocks. So handlers only stage the response here, and
// dispatch() sends it after unlocking.
// -------------------------------------------------------
static int         respCode = 0;
static const char* respType = "text/plain";
static String      respBody;
static const uint8_t* respPage    = nullptr;   // встроенная страница (index/info/guide) или nullptr
static const uint8_t* respPageEnd = nullptr;

static void reply(int code, const char* type, const String& body) {
    respCode = code;
    respType = type;
    respBody = body;
}
static void sendJSON(int code, const String& body) { reply(code, "application/json", body); }

static void sendOK() { sendJSON(200, "{\"ok\":true}"); }
static void sendErr(const char* msg) {
    String s = "{\"ok\":false,\"err\":\"";
    s += msg;
    s += "\"}";
    sendJSON(400, s);
}

// -------------------------------------------------------
// Course import memory guard. The device has no PSRAM, so the HTTP body is the
// dominant allocation (moved from the WebServer request arguments) and the
// bounded importer adds one day at a time. Refusing early with a JSON error is
// always better than letting operator new() throw and hit abort().
// -------------------------------------------------------
struct HeapSnapshot {
    uint32_t freeHeap;
    uint32_t largestBlock;
};

static HeapSnapshot heapSnapshot() {
    HeapSnapshot snapshot;
    snapshot.freeHeap = (uint32_t)ESP.getFreeHeap();
    snapshot.largestBlock = (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    return snapshot;
}

static void logHeap(const char* stage, const HeapSnapshot& before,
                    const HeapSnapshot& after) {
    logPrintf("[WEB] %s heap free %u->%u, largest %u->%u, stack hw %u\n",
              stage,
              (unsigned)before.freeHeap, (unsigned)after.freeHeap,
              (unsigned)before.largestBlock, (unsigned)after.largestBlock,
              (unsigned)uxTaskGetStackHighWaterMark(nullptr));
}

// HTTP transport still buffers the input before dispatch. Keep the existing
// conservative free-heap and contiguous-block admission checks.
static const size_t COURSE_JSON_MAX_BYTES = 49152;
static bool courseMemoryOk(size_t bodyLength, const char* what) {
    const HeapSnapshot now = heapSnapshot();
    const size_t need = bodyLength * 2 + 24 * 1024;
    if (now.freeHeap < need || now.largestBlock < bodyLength + 8 * 1024) {
        char msg[112];
        snprintf(msg, sizeof(msg), "Мало памяти: %s (%u байт, блок %u)",
                 what, (unsigned)now.freeHeap, (unsigned)now.largestBlock);
        sendErr(msg);
        return false;
    }
    return true;
}

// -------------------------------------------------------
// Auth (H-10) — PBKDF2-SHA256, salted, constant-time compare. Stored in NVS
// (namespace "auth"; was /auth.conf) so uploadfs doesn't drop it.
// -------------------------------------------------------
static bool     authEnabled  = false;
static String   authSaltHex  = "";
static String   authHashHex  = "";
static uint32_t authIter     = 20000;

// 20000 PBKDF2 rounds cost the ESP32 on the order of a second — and Basic
// auth re-sends the password on EVERY request, so with the UI polling every
// 5 s the loop spent much of its time hashing. A successful check now caches
// SHA-256 of the exact Authorization header; later requests compare against
// that (one fast hash). Failed attempts are throttled so a flood of wrong
// passwords can't keep the CPU busy either.
static uint8_t  authCache[32];
static bool     authCacheValid = false;
static uint32_t lastAuthFailMs = 0;
#define AUTH_FAIL_GAP_MS 3000UL

static void bytesToHex(const uint8_t* b, size_t n, String& out) {
    out = "";
    char h[3];
    for (size_t i = 0; i < n; i++) { snprintf(h, sizeof(h), "%02x", b[i]); out += h; }
}

static bool hexToBytes(const String& hex, uint8_t* out, size_t outLen) {
    if (hex.length() != outLen * 2) return false;
    for (size_t i = 0; i < outLen; i++) {
        char byteStr[3] = { hex[i * 2], hex[i * 2 + 1], 0 };
        out[i] = (uint8_t)strtoul(byteStr, nullptr, 16);
    }
    return true;
}

static bool pbkdf2(const String& pwd, const uint8_t* salt, size_t saltLen, uint32_t iter, uint8_t out[32]) {
    mbedtls_md_context_t ctx;
    mbedtls_md_init(&ctx);
    if (mbedtls_md_setup(&ctx, mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), 1) != 0) {
        mbedtls_md_free(&ctx);
        return false;
    }
    int rc = mbedtls_pkcs5_pbkdf2_hmac(&ctx, (const uint8_t*)pwd.c_str(), pwd.length(),
                                        salt, saltLen, iter, 32, out);
    mbedtls_md_free(&ctx);
    return rc == 0;
}

static void sha256(const String& s, uint8_t out[32]) {
    mbedtls_md(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256),
               (const uint8_t*)s.c_str(), s.length(), out);
}

static void setPassword(const String& pwd) {
    uint8_t salt[16];
    esp_fill_random(salt, sizeof(salt));
    uint8_t hash[32];
    pbkdf2(pwd, salt, sizeof(salt), authIter, hash);
    bytesToHex(salt, sizeof(salt), authSaltHex);
    bytesToHex(hash, sizeof(hash), authHashHex);
}

static void saveAuth() {
    Preferences p;
    p.begin(AUTH_NVS_NAMESPACE, false);
    p.putBool("enabled", authEnabled);
    p.putString("salt", authSaltHex);
    p.putString("hash", authHashHex);
    p.putUInt("iter", authIter);
    p.end();
    authCacheValid = false;   // password changed/disabled — old header no longer proves anything
}

// One-time import of the pre-6.2 /auth.conf (hashed or even older plaintext).
static void importLegacyAuthFile() {
    File f = LittleFS.open(AUTH_CONFIG_FILE, "r");
    if (!f) return;
    DynamicJsonDocument doc(384);
    bool ok = !deserializeJson(doc, f);
    f.close();
    if (!ok) { logPrintf("[AUTH] %s corrupt — not imported\n", AUTH_CONFIG_FILE); return; }

    authEnabled = doc["enabled"] | false;
    if (doc.containsKey("hash")) {
        authSaltHex = String((const char*)(doc["salt"] | ""));
        authHashHex = String((const char*)(doc["hash"] | ""));
        authIter    = doc["iter"] | 20000;
    } else if (doc.containsKey("password")) {
        setPassword(String((const char*)(doc["password"] | "")));
    }
    saveAuth();
    LittleFS.remove(AUTH_CONFIG_FILE);
    logPrintf("[AUTH] Imported %s into NVS\n", AUTH_CONFIG_FILE);
}

static void loadAuth() {
    Preferences p;
    p.begin(AUTH_NVS_NAMESPACE, true);
    bool have = p.isKey("enabled");
    if (have) {
        authEnabled = p.getBool("enabled", false);
        authSaltHex = p.getString("salt", "");
        authHashHex = p.getString("hash", "");
        authIter    = p.getUInt("iter", 20000);
    }
    p.end();
    if (!have) importLegacyAuthFile();
    logPrintf("[AUTH] %s\n", authEnabled ? "enabled" : "disabled");
}

bool web_resetAuth() {
    // Стирается только состояние авторизации (NVS "auth" + /auth.conf);
    // WiFi, курсы, расписания, RTC и громкость не затрагиваются — см. authreset.h.
    const bool erased = authreset_eraseCredentials();
    authEnabled  = false;
    authSaltHex  = "";
    authHashHex  = "";
    authCacheValid = false;
    logPrintf("[AUTH] Admin password %s — web UI is open until a new one is set\n",
              erased ? "RESET" : "RESET FAILED (credentials may survive)");
    return erased;
}

static bool constTimeEqual(const uint8_t* a, const uint8_t* b, size_t n) {
    uint8_t diff = 0;
    for (size_t i = 0; i < n; i++) diff |= a[i] ^ b[i];
    return diff == 0;
}

static bool verifyBasic(const String& authHeader) {
    String b64 = authHeader.substring(6);
    uint8_t decoded[128];
    size_t  outLen = 0;
    if (mbedtls_base64_decode(decoded, sizeof(decoded) - 1, &outLen,
                              (const uint8_t*)b64.c_str(), b64.length()) != 0) return false;
    decoded[outLen] = 0;
    String userPass((const char*)decoded);
    int colon = userPass.indexOf(':');
    if (colon < 0 || userPass.substring(0, colon) != "admin") return false;
    uint8_t salt[16], want[32], got[32];
    if (!hexToBytes(authSaltHex, salt, sizeof(salt))) return false;
    if (!hexToBytes(authHashHex, want, sizeof(want))) return false;
    if (!pbkdf2(userPass.substring(colon + 1), salt, sizeof(salt), authIter, got)) return false;
    return constTimeEqual(got, want, sizeof(want));
}

static bool checkAuth() {
    if (!authEnabled || authHashHex.length() == 0) return true;

    String hdr = server.header("Authorization");
    if (hdr.startsWith("Basic ")) {
        uint8_t h[32];
        sha256(hdr, h);
        if (authCacheValid && constTimeEqual(h, authCache, sizeof(h))) return true;
        bool throttled = lastAuthFailMs && millis() - lastAuthFailMs < AUTH_FAIL_GAP_MS;
        if (!throttled) {
            if (verifyBasic(hdr)) {
                memcpy(authCache, h, sizeof(h));
                authCacheValid = true;
                return true;
            }
            lastAuthFailMs = millis();
            logPrintf("[AUTH] Wrong password from %s\n", server.client().remoteIP().toString().c_str());
        }
    }

    server.sendHeader("WWW-Authenticate", String("Basic realm=\"") + AUTH_REALM + "\"");
    reply(401, "text/plain", "Unauthorized");
    return false;
}

// H-9: this device's whole API is same-origin (the web UI is served BY this
// same ESP32) — CORS was never needed. Cheap CSRF guard: state-changing
// requests must carry a custom header, which a plain cross-origin form/fetch
// (without a CORS preflight, since we don't answer one) cannot set.
static bool checkOrigin() {
    if (server.header("X-Gong-Request") != "1") {
        reply(403, "text/plain", "Forbidden");
        return false;
    }
    return true;
}

// DNS rebinding: an internet page can re-point its own hostname at this
// device's IP and then talk to it as "same origin" — X-Gong-Request doesn't
// help there. The Host header still carries the attacker's name, so only
// names that are actually this device are accepted: the IPs, its host name
// ("gong2") and "gong2.<one label>" (gong2.local via mDNS, gong2.lan /
// gong2.home via a router's DHCP DNS). Registering a whole top-level domain is out of reach.
static bool hostAllowed() {
    String h = server.hostHeader();
    h.toLowerCase();
    int colon = h.indexOf(':');
    if (colon >= 0) h.remove(colon);
    if (h.endsWith(".")) h.remove(h.length() - 1);
    if (h.isEmpty()) return true;   // HTTP/1.0 client without Host — no name to rebind
    if (h == WiFi.softAPIP().toString()) return true;
    if (WiFi.status() == WL_CONNECTED && h == WiFi.localIP().toString()) return true;
    const String& name = device_host();
    if (h == name) return true;
    if (h.startsWith(name + ".")) return h.indexOf('.', name.length() + 1) < 0;
    return false;
}

// R_NOLOCK: the handler does long LittleFS work and takes sys_lock itself
// around the short RAM updates. R_STREAM: the handler owns the response and
// sends it directly (streaming export), so dispatch must not buffer it.
enum : uint8_t {
    R_OPEN = 0,
    R_AUTH = 1,
    R_CSRF = 2,
    R_WRITE = R_AUTH | R_CSRF,
    R_NOLOCK = 4,
    R_STREAM = 8
};

// send_P()/send() hand the whole body to one WiFiClient::write(), and
// WiFiClient closes the socket on any send() error except EAGAIN — including
// ENOMEM, which lwIP returns when its send buffers are momentarily full
// (typical in AP+STA). The browser then got part of the page: an uncompressed
// page broke half-way, a gzip one rendered as garbage or not at all. So the
// socket is written directly: EAGAIN and ENOMEM mean "wait and retry", give
// up only after 5 s without progress.
static void sendLarge(int code, const char* type, const uint8_t* p, size_t n) {
    server.setContentLength(n);
    server.send(code, type, "");          // headers only
    int fd = server.client().fd();
    if (fd < 0) { logPrintf("[WEB] Send aborted — socket closed while sending headers\n"); return; }
    uint32_t progressAt = millis();
    while (n) {
        int w = ::send(fd, p, n < 1024 ? n : 1024, MSG_DONTWAIT);
        if (w > 0) { p += w; n -= w; progressAt = millis(); continue; }
        int e = errno;
        if ((w < 0 && e != EAGAIN && e != EWOULDBLOCK && e != ENOMEM) ||
            millis() - progressAt > 5000) {
            logPrintf("[WEB] Send aborted (errno %d), %u bytes left\n", w < 0 ? e : 0, (unsigned)n);
            break;
        }
        delay(5);
    }
}

static void flushResponse() {
    if (respPage) {
        server.sendHeader("Cache-Control", "no-cache");
        server.sendHeader("Content-Encoding", "gzip");
        sendLarge(200, "text/html; charset=utf-8", respPage, (size_t)(respPageEnd - respPage));
    } else if (respCode) {
        if (respBody.length() > 2048)     // /api/course is ~23 KB
            sendLarge(respCode, respType, (const uint8_t*)respBody.c_str(), respBody.length());
        else
            server.send(respCode, respType, respBody);
    }
    respBody = String();
}

static bool storageChanged = true;
static void dispatch(void (*fn)(), uint8_t flags) {
    respCode = 0;
    respPage = nullptr;
    if (!hostAllowed()) { server.send(403, "text/plain", "Forbidden host"); return; }
    // Auth runs OUTSIDE sys_lock: a PBKDF2 check takes ~1 s and auth state is
    // only ever touched from this (loopTask) side.
    if ((flags & R_AUTH) && !checkAuth())   { flushResponse(); return; }
    if ((flags & R_CSRF) && !checkOrigin()) { flushResponse(); return; }
    if ((flags & R_CSRF) && server.uri().startsWith("/api/course/")) storageChanged = true;
    if (flags & R_STREAM) {
        // A partial download must not appear complete on allocation failure.
        try { fn(); } catch (...) { server.client().stop(); }
        return;
    }
    if (flags & R_NOLOCK) {
        try { fn(); } catch (...) { sendErr("Ошибка обработки запроса"); }
        flushResponse();
        return;
    }
    try {
        sys_lock();
        struct Unlock { ~Unlock() { sys_unlock(); } } unlock;
        fn();
    } catch (...) { sendErr("Ошибка обработки запроса"); }
    flushResponse();
}

static void route(const char* uri, HTTPMethod method, void (*fn)(), uint8_t flags) {
    server.on(uri, method, [fn, flags]() { dispatch(fn, flags); });
}

// -------------------------------------------------------
// Input helpers
// -------------------------------------------------------
// Cut to at most maxBytes without splitting a UTF-8 sequence.
static void truncUtf8(String& s, size_t maxBytes) {
    if (s.length() <= maxBytes) return;
    size_t n = maxBytes;
    while (n > 0 && ((uint8_t)s[n] & 0xC0) == 0x80) n--;
    s.remove(n);
}

// Parse the request body; the pool is sized to the body so a long field is
// "too large", not a silent NoMemory.
static bool parseBody(DynamicJsonDocument& doc, size_t maxLen = 2048) {
    const String& body = server.arg("plain");
    if (body.length() > maxLen) { sendErr("Превышен размер запроса"); return false; }
    if (deserializeJson(doc, body)) { sendErr("bad json"); return false; }
    return true;
}

struct EntryArgs {
    int    hour, min, track, loop, vol;
    bool   en;
    String desc;
};

// Fields used to be read straight into uint8_t with `| 0` defaults: a request
// without "hour" silently created a 00:00 gong, and hour=256 wrapped to 0.
static bool parseEntry(EntryArgs& e) {
    DynamicJsonDocument doc(1024 + server.arg("plain").length());
    if (!parseBody(doc)) return false;
    if (!doc["hour"].is<int>() || !doc["min"].is<int>()) { sendErr("hour and min are required"); return false; }
    e.hour  = doc["hour"];
    e.min   = doc["min"];
    e.track = doc["track"] | DEFAULT_TRACK;
    e.loop  = doc["loop"]  | 1;
    e.vol   = doc["vol"]   | DEFAULT_VOLUME;
    e.en    = doc["en"]    | true;
    e.desc  = String((const char*)(doc["desc"] | ""));
    if (e.hour < 0 || e.hour > 23 || e.min < 0 || e.min > 59) { sendErr("hour 0-23, min 0-59"); return false; }
    if (e.track < 1 || e.track > 99) { sendErr("track 1-99"); return false; }
    if (!mp3_trackExists((uint8_t)e.track)) { sendErr("track file not found on device"); return false; }
    e.loop = constrain(e.loop, 1, LOOP_MAX);
    e.vol  = constrain(e.vol, 0, 30);
    e.desc.trim();
    truncUtf8(e.desc, DESC_MAX_BYTES);
    return true;
}

static int daysInMonth(int y, int mo) {
    static const uint8_t dm[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    bool leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
    return (mo == 2 && leap) ? 29 : dm[mo - 1];
}

// -------------------------------------------------------
// Handlers — auth/CSRF/host are checked by dispatch() (see route flags in
// web_setup), so a handler only does its own job.
// -------------------------------------------------------
static void handleRoot() { respPage = index_html_start; respPageEnd = index_html_end; }
// /info — схема подключения (server/web/info.html)
static void handleInfo() { respPage = info_html_start;  respPageEnd = info_html_end; }
// /guide — инструкция: кнопка, предупреждения (server/web/guide.html)
static void handleGuide() { respPage = guide_html_start; respPageEnd = guide_html_end; }

// /api/schedule — GET only. The UI uses the day-scoped /api/day/entry.
static void handleScheduleGET() {
    String json = sched_toJSON();
    if (json.length() == 0) { sendErr("schedule JSON overflow or out of memory — see logs"); return; }
    sendJSON(200, json);
}

// -------------------------------------------------------
// /api/time — manual set: the fallback when there is neither internet for
// NTP nor a DS3231 holding valid time (see timesync.h). The course's day
// auto-advance runs on the calendar DATE, so keep whatever valid date the
// device already has unless the caller supplies year/month/day.
// -------------------------------------------------------
static void handleTimeSet() {
    DynamicJsonDocument doc(256);
    if (!parseBody(doc)) return;
    int h = doc["hour"] | -1;
    int m = doc["min"]  | -1;
    if (h < 0 || h > 23 || m < 0 || m > 59) { sendErr("invalid time"); return; }

    struct tm cur;
    bool haveCur = localNow(cur) && cur.tm_year >= 124;
    // No date in the request and no valid date on the device: refuse instead
    // of inventing 2024-01-01 (that turned into a ~1000-day course "jump"
    // once the real date was set).
    if (!haveCur && !doc.containsKey("year")) { sendErr("date required"); return; }
    int y  = doc["year"]  | (haveCur ? cur.tm_year + 1900 : 2024);
    int mo = doc["month"] | (haveCur ? cur.tm_mon + 1     : 1);
    int d  = doc["day"]   | (haveCur ? cur.tm_mday        : 1);
    // 31.02 used to be accepted and silently normalised by mktime() into 3 March.
    if (y < 2024 || y > 2099 || mo < 1 || mo > 12 || d < 1 || d > daysInMonth(y, mo)) {
        sendErr("invalid date"); return;
    }
    if (!time_setManual(y, mo, d, h, m)) { sendErr("invalid date"); return; }

    sendOK();
    logPrintf("[TIME] Manual time set: %04d-%02d-%02d %02d:%02d\n", y, mo, d, h, m);
}

// -------------------------------------------------------
// /api/status — see also /api/state (M-10), which bundles this with
// schedule/days/wifi/auth into one response for the UI's poll loop.
// -------------------------------------------------------
static String statusJSON() {
    // 1536: a 1152-byte pool silently dropped fields once the relay object was
    // added (ArduinoJson returns null on overflow instead of failing loudly).
    DynamicJsonDocument doc(1536);
    doc["mode"]   = WiFi.status() == WL_CONNECTED ? "AP+STA" : "AP";
    doc["ip"]     = wifi_apIP();
    doc["ssid"]   = device_ssid();
    doc["device_num"]  = device_num();
    doc["device_name"] = device_name();
    if (WiFi.status() == WL_CONNECTED) doc["sta_ip"] = WiFi.localIP().toString();
    doc["heap"]   = (int)ESP.getFreeHeap();
    doc["heap_max"] = (int)ESP.getMaxAllocHeap();   // largest block: what a big allocation can actually get
    doc["uptime"] = (uint32_t)(millis() / 1000);
    doc["fw"]     = FW_VERSION;

    struct tm ti;
    if (localNow(ti) && ti.tm_year >= 124) {
        char tbuf[9];
        snprintf(tbuf, sizeof(tbuf), "%02d:%02d:%02d",
                 ti.tm_hour, ti.tm_min, ti.tm_sec);
        doc["time"] = tbuf;
        doc["next_in_s"] = sched_peekNextSec();
        char dbuf[11];
        snprintf(dbuf, sizeof(dbuf), "%04d-%02d-%02d",
                 ti.tm_year + 1900, ti.tm_mon + 1, ti.tm_mday);
        doc["date"] = dbuf;
    }
    doc["time_source"] = time_sourceName();   // ntp | rtc | manual | none — chosen automatically
    doc["ntp_age"]     = time_ntpAgeSec();    // s since last NTP sync, -1 = never
    doc["active_day"]  = sched_getActiveDay();
    doc["day_count"]   = sched_dayCount();
    // Which engine actually executes: a published JSON course, a legacy
    // installation, or nothing at all (fresh device waiting for a JSON course).
    doc["run_mode"]         = sched_runMode();
    doc["waiting_for_course"] = sched_waitingForCourse();
    doc["course_active"]  = sched_courseEnabled();
    // Health — anything here that is false/true-bad means gongs may not ring.
    doc["fs_ok"]        = sys_fsOk();
    doc["sched_error"]  = sched_hasError();
    doc["device_error"] = sys_deviceError();
    doc["reset_reason"] = sys_resetReason();
    doc["crash_count"]  = sys_crashCount();
    doc["ap_default_pw"] = strcmp(AP_PASSWORD, "vipassana") == 0;
    // Relay state is a pre-built JSON object: one place owns the field list.
    doc["relay"] = serialized(relay_toJSON());

    if (doc.overflowed())
        logPrintf("[WEB] status JSON overflow — some fields are missing\n");
    String s;
    serializeJson(doc, s);
    return s;
}

static uint32_t imageBytes;

static void diagTime(JsonObject root, const char* key, time_t value) {
    struct tm tm;
    char text[24];
    if (value > 0 && localtime_r(&value, &tm) && tm.tm_year >= 124 &&
        strftime(text,sizeof(text),"%d.%m.%Y %H:%M:%S",&tm)) root[key] = text;
    else root.remove(key);
}

static void handleDiagnostics() {
    DynamicJsonDocument doc(2048);
    JsonObject root = doc.to<JsonObject>();
    bool idle;
    {
        sys_lock();
        struct Unlock { ~Unlock() { sys_unlock(); } } unlock;
        sched_diagnostics(root);
        root["rtc"] = !rtc_isPresent() ? 0 : rtc_hasValidTime() ? 2 : 1;
        root["audio"] = mp3_errorActive() ? 0 : relay_isBusy() ? 2 : 1;
        idle = !relay_isBusy() && (!root["next"].is<uint32_t>() ||
               root["next"].as<uint32_t>() > uint32_t(time(nullptr)) + 30);
    }
    diagTime(root,"now",time(nullptr));
    for (auto key : {"last","next"}) diagTime(root,key,root[key].as<uint32_t>());
    root["fw"] = FW_VERSION;
#ifdef GONG_REV
    root["git"] = GONG_REV;
#endif
    root["reset"] = sys_resetReason();
    root["up"] = uint32_t(esp_timer_get_time()/1000000);
    root["wifi"] = int(WiFi.getMode());
    root["connected"] = WiFi.status()==WL_CONNECTED;
    root["heap"] = ESP.getHeapSize();
    root["free"] = ESP.getFreeHeap();
    root["min"] = ESP.getMinFreeHeap();
    root["block"] = ESP.getMaxAllocHeap();
    root["flash"] = ESP.getFlashChipSize();
    const auto part = esp_ota_get_running_partition();
    if (part) root["app"] = part->size;
    if (imageBytes) root["image"] = imageBytes;
    // Only loopTask updates the snapshot. Never walk directories on light polls.
    static uint32_t sampled, total, used, active, draft;
    static int generations = -1;
    static bool known;
    static String title, draftTitle;
    const uint32_t id = root["active"] | 0u;
    root["mounted"] = sys_fsOk();
    if (storageChanged) sampled = 0;
    if (sys_fsOk() && idle && (server.hasArg("storage") || !sampled) &&
        (!sampled || millis()-sampled >= 15000)) {
        course_store::CourseStore store;
        course_store::CourseMeta meta;
        std::string error;
        title = id && store.loadMeta(id,meta,error) ? meta.name.c_str() : "";
        active = id;
        course_store::CalendarState cal;
        bool present;
        draft = 0;
        known = store.calendarStatus(cal,present,error) && cal.active_generation == id;
        if (known && !present) known = store.bootstrapStatus(draft,error);
        if (known && present && cal.draft_generation != id) draft = cal.draft_generation;
        draftTitle = known && draft && store.loadMeta(draft,meta,error) ? meta.name.c_str() : "";
        storageChanged = false;
        total = LittleFS.totalBytes();
        used = LittleFS.usedBytes();
        generations = store.generationCount();
        sampled = millis();
    }
    if (sampled && sys_fsOk()) {
        root["age"] = (millis()-sampled)/1000;
        if (active==id && title.length()) root["course"] = title;
        if (total && used<=total) { root["fs"] = total; root["used"] = used; }
        if (known && active==id) {
            root["draft"] = draft;
            if (draftTitle.length()) root["draftName"] = draftTitle;
            if (generations>=0) root["cleanup"] = generations > int(!!active)+int(!!draft);
        }
    }
    String body;
    if (!root || doc.overflowed() || !body.reserve(measureJson(doc)+1)) {
        sendErr("Недостаточно памяти"); return;
    }
    serializeJson(doc,body);
    server.sendHeader("Cache-Control","no-store");
    sendJSON(200,body);
}

static void handleStatus() { sendJSON(200, statusJSON()); }

// -------------------------------------------------------
// /api/auth/*
// -------------------------------------------------------
static String authJSON() {
    DynamicJsonDocument doc(64);
    doc["enabled"] = authEnabled;
    String s;
    serializeJson(doc, s);
    return s;
}

static void handleAuthStatus() { sendJSON(200, authJSON()); }   // open: UI shows lock state before login

static void handleAuthSave() {
    DynamicJsonDocument doc(512);
    if (!parseBody(doc)) return;
    String pwd = doc["password"] | "";
    if (pwd.length() < AUTH_MIN_PASSWORD) { sendErr("password too short (min 8)"); return; }
    if (pwd.length() > 64)                { sendErr("password too long (max 64)"); return; }
    setPassword(pwd);
    authEnabled = true;
    saveAuth();
    sendOK();
    logPrintf("[AUTH] Password updated, auth enabled\n");
}

static void handleAuthDisable() {
    authEnabled = false;
    authSaltHex = "";
    authHashHex = "";
    saveAuth();
    sendOK();
    logPrintf("[AUTH] Auth disabled\n");
}

// -------------------------------------------------------
// /api/days  /api/day  /api/day/activate
// -------------------------------------------------------
static String daysJSON() {
    DynamicJsonDocument doc(64);
    doc["active"] = sched_getActiveDay();
    doc["count"]  = sched_dayCount();
    doc["ended"]  = sched_courseEnded();
    String s; serializeJson(doc, s);
    return s;
}

static void handleDaysStatus() { sendJSON(200, daysJSON()); }

static bool courseDayParam(int& day, const char* key = "i") {
    const String raw = server.arg(key);
    uint32_t value;
    if (raw.length() > 3 || !course_http::decimal(raw.c_str(),raw.length(),value) || value > 255) {
        sendErr("Недопустимый день");
        return false;
    }
    day = static_cast<int>(value);
    return true;
}

static bool entryIdParam(uint32_t& id) {
    const String raw = server.arg("id");
    if (course_http::decimal(raw.c_str(),raw.length(),id) && id) return true;
    sendErr("Недопустимый номер события");
    return false;
}

static void handleDayGet() {
    int n;
    if (!courseDayParam(n,"n")) return;
    if (n < 0 || n >= sched_dayCount()) { sendErr("Недопустимый день"); return; }
    sendJSON(200, sched_dayJSON((uint8_t)n));
}

// Both activation routes run under sys_lock. A legacy day needs no course id.
static bool matchesActive() {
    if (!sched_courseEnabled()) return true;
    course_store::CalendarState state;
    std::string error;
    if (server.hasArg("active") && course_store::CourseStore().loadCalendar(state,error) &&
        state.active_generation && server.arg("active") == String(state.active_generation)) return true;
    sendJSON(409, "{\"ok\":false,\"err\":\"Курс изменён. Обновите страницу.\"}");
    return false;
}

static void handleDayActivate() {
    if (!matchesActive()) return;
    int n;
    if (!courseDayParam(n,"n")) return;
    if (n < 0 || n >= sched_dayCount()) { sendErr("Недопустимый день"); return; }
    if (sched_activateDay((uint8_t)n)) sendOK();
    else sendErr("day file missing or unreadable");
}

// Manual recovery of a SUSPENDED course. There is no alternative schedule:
// this re-validates the published course and rebinds the current day.
static void handleCourseRetry() {
    if (sched_courseRetry()) sendOK();
    else sendErr("course still unavailable — check the event log");
}

static void handleTracksGet() { sendJSON(200, mp3_listTracksJSON()); }

// -------------------------------------------------------
// /api/day/entry — add/edit/delete a single entry in a specific day's
// template (?day=N), without activating it. If N is the active day, these
// transparently edit the live schedule (see sched_addToDay & co).
// -------------------------------------------------------
static void handleDayEntryPOST() {
    if (!matchesActive()) return;
    int day;
    if (!courseDayParam(day,"day")) return;
    if (day < 0 || day >= sched_dayCount()) { sendErr("Недопустимый день"); return; }
    EntryArgs e;
    if (!parseEntry(e)) return;
    if (sched_addToDay((uint8_t)day, e.hour, e.min, e.desc, e.track, e.loop, e.vol)) sendOK();
    else sendErr("failed (day full, day file unreadable, or that time slot is already used)");
}

static void handleDayEntryPUT() {
    if (!matchesActive()) return;
    int day;
    if (!courseDayParam(day,"day")) return;
    uint32_t id;
    if (!entryIdParam(id)) return;
    if (day < 0 || day >= sched_dayCount()) { sendErr("Недопустимый день"); return; }
    EntryArgs e;
    if (!parseEntry(e)) return;
    if (sched_editInDay((uint8_t)day, id, e.hour, e.min, e.desc, e.track, e.loop, e.en, e.vol)) sendOK();
    else sendErr("not found, day file unreadable, or that time slot is already used");
}

static void handleDayEntryDELETE() {
    if (!matchesActive()) return;
    int day;
    if (!courseDayParam(day,"day")) return;
    uint32_t id;
    if (!entryIdParam(id)) return;
    if (day < 0 || day >= sched_dayCount()) { sendErr("Недопустимый день"); return; }
    if (sched_delFromDay((uint8_t)day, id)) sendOK();
    else sendErr("not found or day file unreadable");
}

// -------------------------------------------------------
// /api/course — whole-course export/import (Course card). The browser
// expands the file's templates and PUTs one day at a time into staging;
// /api/course/commit swaps them all in at once (see sched_stageDay).
// -------------------------------------------------------
static void handleCourseGET() {
    String s = sched_courseJSON();
    if (s.length() == 0) { sendErr("out of memory"); return; }
    // ~23 KB: moved, not copied by reply().
    respCode = 200;
    respType = "application/json";
    respBody = std::move(s);
}

static void handleCourseDayPUT() {
    // 32 entries with 96-byte descriptions are ~5 KB of JSON.
    const size_t maxLen = 6144;
    const size_t len = server.arg("plain").length();
    if (len > maxLen) { sendErr("Превышен размер запроса"); return; }
    DynamicJsonDocument doc(2048 + 2 * len);
    if (!parseBody(doc, maxLen)) return;
    if (!doc["day"].is<int>()) { sendErr("day is required"); return; }
    int day = doc["day"];
    if (day < 0 || day >= sched_dayCount()) { sendErr("Недопустимый день"); return; }
    String err;
    if (!sched_stageDay((uint8_t)day, doc["entries"].as<JsonArrayConst>(), err)) {
        char pre[16];
        snprintf(pre, sizeof(pre), "day %02d: ", day);
        sendErr((pre + err).c_str());
        return;
    }
    sendOK();
}

static void handleCourseCommit() {
    String err;
    if (sched_commitCourse(err)) sendOK();
    else sendErr(err.c_str());
}

// -------------------------------------------------------
// /api/course — draft course editor (stage 5). Structural edits happen on the
// draft generation only; the active course stays untouched until Apply.
// -------------------------------------------------------
static void handleCourseMeta() {
    String json;
    if (!sched_courseInfoJSON(json)) { sendErr(sched_courseError().c_str()); return; }
    sendJSON(200, json);
}

static void handleCourseDraftDayGET() {
    int day = 0;
    if (!courseDayParam(day)) return;
    String json;
    if (!sched_courseDraftDayJSON(static_cast<uint8_t>(day), json)) {
        sendErr(sched_courseError().c_str());
        return;
    }
    sendJSON(200, json);
}

// Serialized WebServer: compare immediately before the mutation, without
// holding the control mutex over the potentially long LittleFS operation.
static bool matchesDraft(bool allowFirstEdit) {
    if (server.hasArg("revision") && course_store::CourseStore().matchesRevision(
            server.arg("revision").c_str(),allowFirstEdit)) return true;
    sendJSON(409, "{\"ok\":false,\"err\":\"Черновик изменён. Обновите страницу.\"}");
    return false;
}

static void handleCourseDraftDayPUT() {
    if (!matchesDraft(true)) return;
    int day = 0;
    if (!courseDayParam(day)) return;
    const String& body = server.arg("plain");
    if (body.length() == 0) { sendErr("Нет данных в запросе"); return; }
    if (body.length() > 8192) { sendErr("Превышен размер запроса"); return; }
    if (!sched_courseDraftSaveDay(static_cast<uint8_t>(day), body)) {
        sendErr(sched_courseError().c_str());
        return;
    }
    sendOK();
}

static void handleCourseDraftDayDELETE() {
    if (!matchesDraft(true)) return;
    int day = 0;
    if (!courseDayParam(day)) return;
    if (!sched_courseDeleteDay(static_cast<uint8_t>(day))) {
        sendErr(sched_courseError().c_str());
        return;
    }
    sendOK();
}

static void handleCourseInsert() {
    if (!matchesDraft(true)) return;
    int day = 0;
    if (!courseDayParam(day)) return;
    // "empty" is the spec's name for an insert without events; "before" is the
    // same position, kept because the GUI has always sent it.
    const String mode = server.hasArg("mode") ? server.arg("mode") : String("before");
    int position = day;
    bool copy = false;
    if (mode == "before" || mode == "empty") {
        position = day;
    } else if (mode == "after") {
        position = day + 1;
    } else if (mode == "copy") {
        position = day;
        copy = true;
    } else {
        sendErr("mode must be before, after or copy");
        return;
    }
    if (position < 0 || position > 255) { sendErr("invalid day index"); return; }
    if (!sched_courseInsertDay(static_cast<uint8_t>(position), copy)) {
        sendErr(sched_courseError().c_str());
        return;
    }
    sendOK();
}

static void handleCourseClear() {
    if (!matchesDraft(true)) return;
    int day = 0;
    if (!courseDayParam(day)) return;
    if (!sched_courseDraftClearDay(static_cast<uint8_t>(day))) {
        sendErr(sched_courseError().c_str());
        return;
    }
    sendOK();
}

static void handleCoursePreset() {
    if (!matchesDraft(true)) return;
    if (!server.hasArg("days")) { sendErr("missing days"); return; }
    const String raw = server.arg("days");
    if (raw.length() == 0 || raw.length() > 2) { sendErr("invalid days"); return; }
    for (size_t i = 0; i < raw.length(); ++i) {
        if (raw[i] < '0' || raw[i] > '9') { sendErr("invalid days"); return; }
    }
    const long days = raw.toInt();
    if (days < 1 || days > 47) { sendErr("days must be 1..47"); return; }
    if (!sched_coursePreset(static_cast<uint8_t>(days))) {
        sendErr(sched_courseError().c_str());
        return;
    }
    sendOK();
}

static void handleCourseRename() {
    if (!matchesDraft(true)) return;
    DynamicJsonDocument doc(256);
    if (!parseBody(doc)) return;
    const char* name = doc["name"] | "";
    if (!name || !*name) { sendErr("name is required"); return; }
    if (strlen(name) > 64) { sendErr("name too long"); return; }
    if (!sched_courseRename(String(name))) { sendErr(sched_courseError().c_str()); return; }
    sendOK();
}

// Runs one course operation with the heap diagnostics and a hard guarantee
// that a bad_alloc from any std::string/vector ends as a JSON error instead of
// std::terminate()/abort().
static void handleCourseApply() {
    if (!matchesDraft(false)) return;
    // WebServer serializes handlers, so no draft writer can enter between
    // the durable revision comparison and Apply. No anonymous Apply.
    const HeapSnapshot before = heapSnapshot();
    bool ok = false;
    try {
        ok = sched_courseApply();
    } catch (const std::bad_alloc&) {
        logHeap("apply failed", before, heapSnapshot());
        sendErr("Мало памяти для публикации");
        return;
    } catch (...) {
        sendErr("Не удалось опубликовать курс");
        return;
    }
    logHeap("apply", before, heapSnapshot());
    if (!ok) { sendErr(sched_courseError().c_str()); return; }
    sendOK();
}

static void handleCourseDiscard() {
    if (!matchesDraft(false)) return;
    if (!sched_courseDiscardDraft()) { sendErr(sched_courseError().c_str()); return; }
    sendOK();
}

static void handleCourseActivate() {
    int day = 0;
    if (!courseDayParam(day)) return;
    // Before the first Apply there is no course: activating here would fall
    // through to the legacy day files, which is not what the editor offers.
    if (!sched_courseEnabled()) { sendErr("Сначала опубликуйте курс"); return; }
    if (!matchesActive()) return;
    if (day >= sched_dayCount()) { sendErr("Недопустимый день"); return; }
    if (sched_activateDay(static_cast<uint8_t>(day))) sendOK();
    else sendErr("Не удалось активировать день");
}

static void handleCourseImport() {
    if (!matchesDraft(true)) return;
    String body = server.takeBody();
    if (body.length() == 0) { sendErr("Нет данных в запросе"); return; }
    if (body.length() > COURSE_JSON_MAX_BYTES) { sendErr("Превышен размер запроса"); return; }
    if (!courseMemoryOk(body.length(), "import")) return;
    const HeapSnapshot before = heapSnapshot();
    bool ok = false;
    try {
        // Pointer + length: sched_courseImport passes it straight through, so
        // no std::string copy of the whole document is made.
        ok = sched_courseImport(body);
    } catch (const std::bad_alloc&) {
        logHeap("Ошибка импорта", before, heapSnapshot());
        sendErr("Мало памяти для импорта");
        return;
    } catch (...) {
        sendErr("Ошибка импорта");
        return;
    }
    logHeap("import", before, heapSnapshot());
    if (!ok) { sendErr(sched_courseError().c_str()); return; }
    std::string revision,error;
    if (!course_store::CourseStore().draftRevision(revision,error)) {
        sendErr("Не удалось подтвердить ревизию"); return;
    }
    sendJSON(200, String("{\"ok\":true,\"revision\":\"") + revision.c_str() + "\"}");
}

// Validation only: parses and checks a v1/v2 course JSON and reports its shape.
// Nothing is written to LittleFS or NVS, so this is safe while a course runs.
static void handleCourseValidate() {
    String body = server.takeBody();
    if (body.length() == 0) { sendErr("Нет данных в запросе"); return; }
    if (body.length() > COURSE_JSON_MAX_BYTES) { sendErr("Превышен размер запроса"); return; }
    if (!courseMemoryOk(body.length(), "validate")) return;
    const HeapSnapshot before = heapSnapshot();
    uint8_t days = 0;
    uint16_t events = 0;
    uint8_t version = 0;
    String name;
    bool ok = false;
    try {
        // Bounded scan: the document is never parsed into one tree, so a large
        // file cannot exhaust the heap here.
        ok = sched_courseInspect(body, days, events, version, name);
    } catch (const std::bad_alloc&) {
        logHeap("validate failed", before, heapSnapshot());
        sendErr("Мало памяти для проверки");
        return;
    } catch (...) {
        sendErr("Ошибка проверки");
        return;
    }
    const HeapSnapshot after = heapSnapshot();
    logHeap("validate", before, after);
    if (!ok) { sendErr(sched_courseError().c_str()); return; }

    DynamicJsonDocument doc(448 + name.length());
    doc["ok"] = true;
    doc["name"] = name;
    doc["days"] = days;
    doc["events"] = events;
    doc["version"] = version;
    doc["heap_free"] = after.freeHeap;
    doc["heap_largest"] = after.largestBlock;
    String out;
    serializeJson(doc, out);
    sendJSON(200, out);
}

// Streaming export. The handler owns the socket: setContentLength(UNKNOWN)
// turns the reply into chunked transfer, so only one day is in RAM at a time.
// ?source=active (default) exports the published course; ?source=draft exports
// a course that has been validated/imported but not applied yet.
static void handleCourseExport() {
    struct Release { ~Release() { course_store::CourseStore::releaseExport(); } } release;
    const bool activeOnly = !(server.hasArg("source") && server.arg("source") == "draft");
    if (!sched_courseExportBegin(activeOnly)) { sendErr(sched_courseError().c_str()); flushResponse(); return; }
    server.setContentLength(CONTENT_LENGTH_UNKNOWN);
    server.sendHeader("Cache-Control", "no-cache");
    server.send(200, "application/json", "");
    bool done = false;
    while (!done) {
        String chunk;
        if (!sched_courseExportNext(chunk, done)) {
            logPrintf("[WEB] course export failed: %s\n", sched_courseError().c_str());
            break;
        }
        if (chunk.length()) {
            server.sendContent(chunk);
            if (!server.client().connected()) {
                logPrintf("[WEB] course export aborted by client\n");
                break;
            }
        }
        delay(1);   // feed the watchdog between days
    }
    if (done) server.sendContent("");
    else server.client().stop();
}

// -------------------------------------------------------
// /api/play  /api/stop — manual control.
// -------------------------------------------------------
static void handlePlay() {
    DynamicJsonDocument doc(256);
    if (!parseBody(doc)) return;
    int track = doc["track"] | DEFAULT_TRACK;
    int vol   = doc["vol"]   | DEFAULT_VOLUME;
    int loop  = doc["loop"]  | 1;
    // Проверка диапазона и ограничения живут в mp3_manualPlay(): тот же путь
    // вызывает физическая кнопка, поэтому правила не могут разойтись.
    if (!mp3_manualPlay(track, vol, loop)) { sendErr("Проверьте номер трека (1–99) и аудиофайл"); return; }
    sendOK();
}

// -------------------------------------------------------
// /api/device — GET {"num","name","ssid","host"}; POST {"num":0-99,"name":"..."}.
// A new number renames the AP — the device restarts after replying.
// -------------------------------------------------------
static void handleDeviceGET() { sendJSON(200, device_toJSON()); }

static void handleDevicePOST() {
    DynamicJsonDocument doc(256);
    if (!parseBody(doc)) return;
    long n = doc["num"] | (long)device_num();
    String name = doc.containsKey("name") ? String((const char*)(doc["name"] | "")) : device_name();
    bool reboot = false;
    if (n < 0 || !device_set((uint8_t)constrain(n, 0, 255), name, &reboot)) {
        sendErr("num 0-99 (0 = name from MAC)"); return;
    }
    sendJSON(200, device_toJSON());
}

static void handleStop() {
    // relay_stop(), not mp3_stop(): an armed warm-up must be cancelled too, or
    // the stopped gong would start by itself once the warm-up expires.
    relay_stop();
    sendOK();
}

// -------------------------------------------------------
// /api/relay — GET state; POST {"mode":"auto|on|off"} and/or {"pre":ms,"hold":ms}
// -------------------------------------------------------
static void handleRelayGET() { sendJSON(200, relay_toJSON()); }

static void handleRelayPOST() {
    if (!relay_isEnabled()) { sendErr("relay not fitted (RELAY_PIN = -1)"); return; }
    DynamicJsonDocument doc(256);
    if (!parseBody(doc)) return;

    // Validate the whole request BEFORE applying anything: a partial update of a
    // rejected request must not leave the device in a half-changed state.
    const bool hasMode = doc.containsKey("mode");
    const bool hasPre  = doc.containsKey("pre");
    const bool hasHold = doc.containsKey("hold");

    RelayMode m = RelayMode::AUTO;
    if (hasMode) {
        if (!doc["mode"].is<const char*>() ||
            !relay_parseMode(String((const char*)doc["mode"]), m)) {
            sendErr("mode: auto|on|off");
            return;
        }
    }

    long pre  = (long)relay_preMs();
    long hold = (long)relay_holdMs();
    if (hasPre) {
        if (!doc["pre"].is<long>()) { sendErr("warm-up: integer ms 500-20000"); return; }
        pre = doc["pre"].as<long>();
    }
    if (hasHold) {
        if (!doc["hold"].is<long>()) { sendErr("hold: integer ms 500-20000"); return; }
        hold = doc["hold"].as<long>();
    }
    if (hasPre || hasHold) {
        if (pre < (long)RELAY_MIN_PRE_MS || hold < (long)RELAY_MIN_HOLD_MS ||
        pre > (long)RELAY_MAX_PRE_MS || hold > (long)RELAY_MAX_HOLD_MS) {
            sendErr("warm-up 500-20000 ms, hold 500-20000 ms");
            return;
        }
    }

    // Apply: mode and timings go through ONE NVS record, so a combined request
    // can never be half-applied.
    if (!hasMode) m = relay_currentMode();
    if (!relay_setConfig(m, (uint32_t)pre, (uint32_t)hold)) {
        sendErr("relay settings not saved (NVS)");
        return;
    }
    sendJSON(200, relay_toJSON());
}

// -------------------------------------------------------
// /api/wifi — STA (connect to an existing network). The password is
// write-only: it is never sent back by any endpoint.
// -------------------------------------------------------
static void handleWifiGET() { sendJSON(200, wifi_statusJSON()); }

static void handleWifiPOST() {
    DynamicJsonDocument doc(512);
    if (!parseBody(doc)) return;
    String ssid = doc["ssid"] | "";
    String pass = doc["pass"] | "";
    ssid.trim();
    if (!wifi_setCredentials(ssid, pass)) { sendErr("SSID 1-32 chars, password empty (open) or 8-63 chars"); return; }
    sendOK();
}

static void handleWifiForget() {
    wifi_forget();
    sendOK();
}

static void handleWifiScanPOST() {
    if (wifi_startScan()) sendOK();
    else sendErr("scan failed to start");
}

static void handleWifiScanGET() { sendJSON(200, wifi_scanJSON()); }

static void handleFavicon() { reply(204, "text/plain", ""); }

// /api/logs — live debug log from ring buffer
static void handleLogs() {
    int n = server.arg("n").toInt();
    if (n < 1 || n > 64) n = 40;
    sendJSON(200, logbuffer_toJSON(n));
}

// -------------------------------------------------------
// M-10: one bundled response for the UI's periodic poll — see index.html's
// refreshAll().
// -------------------------------------------------------
static void handleState() {
    // OOM marker → null, not "[]": an empty array made the page show "no
    // schedules" while the gongs still rang. The UI shows a banner and falls
    // back to /api/day (the active day's file).
    String schedule = sched_toJSON();
    if (schedule.length() == 0) schedule = "null";
    String s = "{";
    s += "\"status\":";   s += statusJSON();
    s += ",\"schedule\":"; s += schedule;
    s += ",\"days\":";     s += daysJSON();
    s += ",\"device\":";   s += device_toJSON();
    s += ",\"wifi\":";     s += wifi_statusJSON();
    s += ",\"auth\":";     s += authJSON();
    s += "}";
    sendJSON(200, s);
}

static void handleNotFound() { reply(404, "text/plain", "Not found"); }

// -------------------------------------------------------
// Public setup / loop
// -------------------------------------------------------
void web_setup() {
    imageBytes = ESP.getSketchSize();
    loadAuth();

    // Authorization is always collected once collectHeaders() has been called
    // (WebServer adds it itself); X-Gong-Request backs checkOrigin().
    const char* hdrs[] = { "X-Gong-Request" };
    server.collectHeaders(hdrs, 1);

    route("/favicon.ico",       HTTP_GET,    handleFavicon,        R_OPEN);
    route("/",                  HTTP_GET,    handleRoot,           R_AUTH);
    route("/index.html",        HTTP_GET,    handleRoot,           R_AUTH);
    route("/info",              HTTP_GET,    handleInfo,           R_AUTH);
    route("/guide",             HTTP_GET,    handleGuide,          R_AUTH);
    route("/api/schedule",      HTTP_GET,    handleScheduleGET,    R_AUTH);
    route("/api/state",         HTTP_GET,    handleState,          R_AUTH);

    route("/api/time",          HTTP_POST,   handleTimeSet,        R_WRITE);
    route("/api/logs",          HTTP_GET,    handleLogs,           R_AUTH);
    route("/api/diagnostics", HTTP_GET, handleDiagnostics, R_AUTH | R_NOLOCK);
    route("/api/status",        HTTP_GET,    handleStatus,         R_AUTH);

    route("/api/auth/status",   HTTP_GET,    handleAuthStatus,     R_OPEN);
    route("/api/auth/save",     HTTP_POST,   handleAuthSave,       R_WRITE);
    route("/api/auth/disable",  HTTP_POST,   handleAuthDisable,    R_WRITE);

    route("/api/days",          HTTP_GET,    handleDaysStatus,     R_AUTH);
    route("/api/day",           HTTP_GET,    handleDayGet,         R_AUTH);
    route("/api/day/activate",  HTTP_POST,   handleDayActivate,    R_WRITE);
    route("/api/course/retry", HTTP_POST, handleCourseRetry, R_WRITE | R_NOLOCK);
    route("/api/day/entry",     HTTP_POST,   handleDayEntryPOST,   R_WRITE);
    route("/api/day/entry",     HTTP_PUT,    handleDayEntryPUT,    R_WRITE);
    route("/api/day/entry",     HTTP_DELETE, handleDayEntryDELETE, R_WRITE);
    route("/api/tracks",        HTTP_GET,    handleTracksGet,      R_AUTH);

    route("/api/play",          HTTP_POST,   handlePlay,           R_WRITE);
    route("/api/stop",          HTTP_POST,   handleStop,           R_WRITE);
    route("/api/relay",         HTTP_GET,    handleRelayGET,       R_AUTH);
    route("/api/relay",         HTTP_POST,   handleRelayPOST,      R_WRITE);


    route("/api/course",        HTTP_GET,    handleCourseGET,      R_AUTH);
    route("/api/course/day",    HTTP_PUT,    handleCourseDayPUT,   R_WRITE);
    route("/api/course/commit", HTTP_POST,   handleCourseCommit,   R_WRITE);

    // Draft course editor (stage 5). Structural edits touch the draft only;
    // /api/course/apply publishes it and resets the calendar binding.
    route("/api/course/meta",    HTTP_GET,    handleCourseMeta,        R_AUTH);
    // Alias: status is the same snapshot (state, day, generation).
    route("/api/course/status",  HTTP_GET,    handleCourseMeta,        R_AUTH);
    // Spec 11 names the draft-day routes /api/course/day. PUT on that path is
    // already the stage-2 whole-day save for the active course, so the draft
    // write lives on /api/course/draft and only read/delete keep the alias.
    route("/api/course/day",     HTTP_GET,    handleCourseDraftDayGET, R_AUTH);
    route("/api/course/day",     HTTP_DELETE, handleCourseDraftDayDELETE, R_WRITE | R_NOLOCK);
    route("/api/course/draft",   HTTP_GET,    handleCourseDraftDayGET, R_AUTH);
    // Structural edits rebuild whole generations on LittleFS, so they run
    // outside sys_lock (spec 10) and publish to RAM under a short lock inside
    // the sched_course* wrappers.
    route("/api/course/draft",   HTTP_PUT,    handleCourseDraftDayPUT, R_WRITE | R_NOLOCK);
    route("/api/course/draft",   HTTP_DELETE, handleCourseDraftDayDELETE, R_WRITE | R_NOLOCK);
    route("/api/course/insert",  HTTP_POST,   handleCourseInsert,      R_WRITE | R_NOLOCK);
    route("/api/course/clear",   HTTP_POST,   handleCourseClear,       R_WRITE | R_NOLOCK);
    route("/api/course/preset",  HTTP_POST,   handleCoursePreset,      R_WRITE | R_NOLOCK);
    route("/api/course/rename",  HTTP_POST,   handleCourseRename,      R_WRITE | R_NOLOCK);
    route("/api/course/apply",   HTTP_POST,   handleCourseApply,       R_WRITE | R_NOLOCK);
    route("/api/course/discard", HTTP_POST,   handleCourseDiscard,     R_WRITE | R_NOLOCK);
    route("/api/course/activate",HTTP_POST,   handleCourseActivate,    R_WRITE);
    route("/api/course/import",  HTTP_POST,   handleCourseImport,      R_WRITE | R_NOLOCK);
    // Validation touches neither LittleFS nor NVS, so it needs no sys_lock.
    route("/api/course/validate", HTTP_POST,  handleCourseValidate,    R_AUTH | R_NOLOCK);
    route("/api/course/export",  HTTP_GET,    handleCourseExport,      R_AUTH | R_STREAM);
    route("/api/device",        HTTP_GET,    handleDeviceGET,      R_AUTH);
    route("/api/device",        HTTP_POST,   handleDevicePOST,     R_WRITE);
    route("/api/wifi",          HTTP_GET,    handleWifiGET,        R_AUTH);
    route("/api/wifi",          HTTP_POST,   handleWifiPOST,       R_WRITE);
    route("/api/wifi/forget",   HTTP_POST,   handleWifiForget,     R_WRITE);
    route("/api/wifi/scan",     HTTP_POST,   handleWifiScanPOST,   R_WRITE);
    route("/api/wifi/scan",     HTTP_GET,    handleWifiScanGET,    R_AUTH);

    server.onNotFound([]() { dispatch(handleNotFound, R_OPEN); });
    server.begin();
    logPrintf("[WEB] HTTP server listening on port 80\n");
}

void web_loop() {
    server.handleClient();
}
