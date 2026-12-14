// The exchange: POST <url>/api/exchange, header X-Vent-Key, JSON both ways.
//   out: {"v":1,"state":{the WebSocket's state},"done":[{"id","err"}],       the commands run since the last call
//         "settings":{},"ui":{},                                            if asked for
//         "hist":"", "fine":"", "hour":""}                                  base64 of HistRec and ArchRec
//   in:  {"next":seconds until the next call,"cmds":[{"id","cmd",...}],
//         "want":{"settings":bool,"hist":t,"fine":t,"hour":t}}              the newest record it has of each
// A command is never asked for twice: after a failure the next call is a new one, so it runs once at most.
#include "Remote.h"
#include <Preferences.h>
#include <esp_crt_bundle.h>
#include <esp_http_client.h>
#include <mbedtls/base64.h>
#include "App.h"
#include "Archive.h"
#include "History.h"
#include "Log.h"
#include "Net.h"
#include "Settings.h"
#if __has_include("RemoteTestCa.h")
#include "RemoteTestCa.h"               // not in the repository: REMOTE_TEST_CA, the authority of a test server (PEM)
#endif

#define TASK_STACK   10240
#define TIMEOUT_MS   10000              // of each step of a call
#define RETRY_S      30                 // after a failure
#define NEXT_MAX_S   300
#define KEEP_S       4                  // the next call comes sooner than this: the connection stays open
#define LATE_MS      30000              // an answer that took longer: its command is not run
#define STATE_OLD_MS 10000              // the loop gives no state any more: nothing to say
#define STATE_MAX    4096
#define HIST_SEND    600                // records per call
#define ARCH_SEND    250
#define ANSWER_MAX   2048

static WebCommandFn      s_onCommand;
static SemaphoreHandle_t s_lock;        // over what follows
static char*             s_state;       // the last state (STATE_MAX)
static volatile uint32_t s_stateAt;     // its millis()
static String            s_url, s_key;
static volatile bool     s_on;
static volatile uint32_t s_rev;         // counts the changes of address and key
static RemoteInfo        s_info;
static uint32_t          s_okAt;
static bool              s_everOk;

static void lock()   { xSemaphoreTake(s_lock, portMAX_DELAY); }
static void unlock() { xSemaphoreGive(s_lock); }

bool RemoteOn() { return s_on; }

void RemoteState(const char* js)
{
    size_t n = strlen(js);
    if (!s_state || n >= STATE_MAX)
        return;
    lock();
    memcpy(s_state, js, n + 1);
    s_stateAt = millis();
    unlock();
}

bool RemoteSet(const char* url, const char* key)
{
    Preferences p;
    if (!p.begin("vent", false))
        return false;
    bool ok = true;
    if (url)
        ok = p.putString("rurl", url) == strlen(url) && p.putString("rkey", key) == strlen(key);
    else
    {
        p.remove("rurl");
        p.remove("rkey");
    }
    p.end();
    lock();
    s_url = url ? url : "";
    s_key = url ? key : "";
    s_on = s_url.length() && s_key.length();
    s_rev = s_rev + 1;
    s_everOk = false;
    memset(&s_info, 0, sizeof(s_info));
    unlock();
    return ok;
}

void RemoteGet(RemoteInfo* out)
{
    lock();
    *out = s_info;
    out->on = s_on;
    out->agoS = s_everOk ? (millis() - s_okAt) / 1000 : UINT32_MAX;
    strlcpy(out->url, s_url.c_str(), sizeof(out->url));
    unlock();
}

// --- what a call sends -----------------------------------------------------------------------------------------

struct Want
{
    bool     known;                     // the server has said what it has
    bool     settings;
    uint32_t hist, fine, hour;
};

static void addBase64(String* s, const void* data, size_t len)
{
    size_t n = 0, size = (len + 2) / 3 * 4 + 1;
    char*  b = (char*)ps_malloc(size);
    if (!b)
        return;
    if (mbedtls_base64_encode((unsigned char*)b, size, &n, (const unsigned char*)data, len) == 0)
        s->concat(b, n);
    free(b);
}

// The history's records after `since` (its clock).
static void addHist(String* s, uint32_t since)
{
    uint32_t lo = 0, hi = HistCount(), end = hi;
    HistRec  r;
    while (lo < hi)                     // the first one after it
    {
        uint32_t mid = (lo + hi) / 2;
        HistCopy(mid, 1, &r);
        if (r.t > since) hi = mid;
        else             lo = mid + 1;
    }
    uint32_t n = min(end - lo, (uint32_t)HIST_SEND);
    HistRec* b = n ? (HistRec*)ps_malloc(n * sizeof(HistRec)) : nullptr;
    if (!b)
        return;
    HistCopy(lo, n, b);                 // a record gone from the ring meanwhile only shifts them by one
    addBase64(s, b, n * sizeof(HistRec));
    free(b);
}

// The long record's records after `since` (UTC).
static void addArchive(String* s, ArchRing ring, uint32_t since)
{
    uint32_t oldest, newest, first, end;
    ArchiveSpan(ring, &oldest, &newest);
    if (!newest || newest <= since)
        return;
    ArchRec* b = (ArchRec*)ps_malloc((ARCH_SEND + ARCH_PER_SECTOR) * sizeof(ArchRec));
    if (!b)
        return;
    ArchiveSectors(ring, &first, &end);
    uint32_t k = end;                   // from the last sector back to the one that holds `since`
    while (k > first && since >= oldest && !ArchiveRead(ring, k - 1, 0, since, b))
        k--;
    int n = 0;
    for (k = since >= oldest && k > first ? k - 1 : first; k < end && n < ARCH_SEND; k++)
        n += ArchiveRead(ring, k, since + 1, UINT32_MAX - 1, b + n);
    addBase64(s, b, min(n, ARCH_SEND) * sizeof(ArchRec));
    free(b);
}

static String makeBody(const Want& w, JsonDocument& done)
{
    String s;
    s.reserve(w.known ? 8192 : STATE_MAX);
    s = "{\"v\":1,\"state\":";
    lock();
    s += s_state;
    unlock();
    s += ",\"done\":";
    if (done.is<JsonArray>())
    {
        String d;
        serializeJson(done, d);
        s += d;
    }
    else
        s += "[]";
    if (!w.known)
        return s + "}";
    if (w.settings)
    {
        JsonDocument doc;
        WebLock();
        SettingsToJson(g_set, doc.to<JsonObject>());
        WebUnlock();
        String js;
        serializeJson(doc, js);
        s += ",\"settings\":" + js;
        Preferences p;
        if (p.begin("vent", true))
        {
            s += ",\"ui\":" + p.getString("ui", "{}");      // it was checked as JSON when it was saved
            p.end();
        }
    }
    s += ",\"hist\":\"";
    addHist(&s, w.hist);
    s += "\",\"fine\":\"";
    addArchive(&s, ARCH_FINE, w.fine);
    s += "\",\"hour\":\"";
    addArchive(&s, ARCH_HOUR, w.hour);
    s += "\"}";
    return s;
}

// --- a call ----------------------------------------------------------------------------------------------------

static esp_http_client_handle_t s_http;
static bool                     s_open;     // the connection was left open by the last call

static void httpEnd()
{
    if (s_http)
        esp_http_client_cleanup(s_http);
    s_http = nullptr;
    s_open = false;
}

static bool httpBegin(const String& url, const String& key)
{
    esp_http_client_config_t c = {};
    String u = url + "/api/exchange";
    c.url = u.c_str();
    c.method = HTTP_METHOD_POST;
    c.timeout_ms = TIMEOUT_MS;
    c.disable_auto_redirect = true;         // the key goes to this address only
    c.keep_alive_enable = true;
#ifdef REMOTE_TEST_CA
    c.cert_pem = REMOTE_TEST_CA;
#else
    c.crt_bundle_attach = esp_crt_bundle_attach;    // the public authorities, as in a browser
#endif
    s_http = esp_http_client_init(&c);
    if (!s_http)
        return false;
    esp_http_client_set_header(s_http, "Content-Type", "application/json");
    esp_http_client_set_header(s_http, "X-Vent-Key", key.c_str());
    return true;
}

// Sends a body and gets the answer; nullptr, or why not.
static const char* post(const String& url, const String& key, const String& body, char* answer, char* err, size_t errSize)
{
    for (int go = 0; ; go++)
    {
        bool reused = s_open;
        if (!s_http && !httpBegin(url, key))
            return "no memory";
        esp_err_t e = esp_http_client_open(s_http, body.length());
        size_t    sent = 0;
        while (e == ESP_OK && sent < body.length())
        {
            int n = esp_http_client_write(s_http, body.c_str() + sent, body.length() - sent);
            if (n <= 0)
                e = ESP_ERR_HTTP_WRITE_DATA;
            else
                sent += n;
        }
        if (e == ESP_OK && esp_http_client_fetch_headers(s_http) < 0)
            e = ESP_ERR_HTTP_FETCH_HEADER;
        if (e != ESP_OK)
        {
            httpEnd();
            if (reused && !go)              // the server had closed the kept connection: once more, on a new one
                continue;
            strlcpy(err, esp_err_to_name(e), errSize);
            return err;
        }
        int n = 0, r;
        while (n < ANSWER_MAX - 1 && (r = esp_http_client_read(s_http, answer + n, ANSWER_MAX - 1 - n)) > 0)
            n += r;
        answer[n] = 0;
        int status = esp_http_client_get_status_code(s_http);
        s_open = true;
        if (status == 200)
            return nullptr;
        httpEnd();
        snprintf(err, errSize, "the server answered %d", status);
        return err;
    }
}

// The server's command, if it is one of the two allowed; its result goes to the next call.
static void run(JsonObjectConst c, JsonDocument* done)
{
    const char*  cmd = c["cmd"] | "";
    const char*  err = "not allowed from there";
    JsonDocument in;
    if (!strcmp(cmd, "mode"))
    {
        in["cmd"] = "mode";
        in["mode"] = c["mode"];
    }
    else if (!strcmp(cmd, "manual") && c["open"].is<bool>() && c["pct"].is<int>())
    {
        in["cmd"] = "manual";
        in["open"] = c["open"];
        in["pct"] = c["pct"];
    }
    if (!in.isNull())
    {
        WebLock();
        err = s_onCommand(in.as<JsonObjectConst>());
        WebUnlock();
    }
    Log("Remote page: %s%s%s", !strcmp(cmd, "mode") ? "mode " : "", !strcmp(cmd, "mode") ? (c["mode"] | "?") : cmd,
        err ? ", refused" : "");
    JsonObject d = done->add<JsonObject>();
    d["id"] = c["id"];
    d["err"] = err;
}

static void task(void*)
{
    char*        answer = (char*)ps_malloc(ANSWER_MAX);
    Want         want = {};
    JsonDocument done;
    uint32_t     rev = s_rev - 1, due = millis();       // the saved address and key count as new ones
    bool         wasOk = true;              // so that a first failure is logged too
    String       url, key;

    for (;;)
    {
        delay(200);
        if (rev != s_rev)                   // another server, or none
        {
            httpEnd();
            lock();
            rev = s_rev;
            url = s_url;
            key = s_key;
            unlock();
            want = {};
            done.clear();
            wasOk = true;
            due = millis();
        }
        // a certificate can't be checked without the time
        if (!s_on || !answer || !NetStaOn() || !NetUtc() || (int32_t)(millis() - due) < 0
            || !s_stateAt || millis() - s_stateAt > STATE_OLD_MS)
            continue;

        uint32_t     t0 = millis();
        char         err[sizeof(s_info.error)];
        const char*  why = post(url, key, makeBody(want, done), answer, err, sizeof(err));
        JsonDocument in;
        if (!why && (deserializeJson(in, answer) || !in["next"].is<int>() || !in["want"].is<JsonObject>()))
            why = "not the answer expected";
        uint32_t took = millis() - t0, next = why ? RETRY_S : constrain(in["next"].as<int>(), 1, NEXT_MAX_S);
        if (why || next > KEEP_S)
            httpEnd();

        lock();
        bool same = rev == s_rev;           // not changed meanwhile
        if (same)
        {
            s_info.ok = !why;
            s_info.calls++;
            s_info.lastMs = took;
            if (why)
            {
                s_info.errors++;
                strlcpy(s_info.error, why, sizeof(s_info.error));
            }
            else
            {
                s_okAt = millis();
                s_everOk = true;
            }
        }
        unlock();
        if (!same)
            continue;
        if (wasOk != !why || (!why && !want.known))
            Log(why ? "Remote page: no exchange (%s)" : "Remote page: connected", why);
        wasOk = !why;
        due = millis() + next * 1000;
        if (why)
            continue;

        done.clear();
        want.known = true;
        want.settings = in["want"]["settings"] | false;
        want.hist = in["want"]["hist"] | 0u;
        want.fine = in["want"]["fine"] | 0u;
        want.hour = in["want"]["hour"] | 0u;
        JsonObjectConst c = in["cmds"][0];
        if (c && took < LATE_MS)
        {
            run(c, &done);
            due = millis() + 1500;          // with a state from after the command
        }
    }
}

void RemoteBegin(WebCommandFn onCommand)
{
    s_onCommand = onCommand;
    s_lock = xSemaphoreCreateMutex();
    s_state = (char*)ps_malloc(STATE_MAX);
    if (s_state)
        s_state[0] = 0;
    Preferences p;
    if (p.begin("vent", true))
    {
        s_url = p.getString("rurl", "");
        s_key = p.getString("rkey", "");
        p.end();
    }
    s_on = s_url.length() && s_key.length();
    xTaskCreatePinnedToCore(task, "remote", TASK_STACK, nullptr, 1, nullptr, 0);     // the loop is on core 1
}
