// Carrier's native side on Windows: Win32 windows, WebView2 views, the carrier: scheme and page messages, as
// CONTRACT.md names them. Everything with logic is the shell's JavaScript (shell/), unchanged from the Mac.
//
// The shell runs in a hidden WebView2 page of its own at https://carrier-shell.localhost/, not in an embedded engine:
// its primitives (carrierWindow, carrierView, …) are synchronous XHR calls this process answers on the UI thread, and
// what Carrier calls in the shell (carrierRequest, carrierMessage, carrierNavigated, carrierCommand, carrierSignal)
// reaches it as web messages. A carrier: request from a view is held (a deferral) until the shell's answer comes back.
//
//   carrier.exe [SHELL.js]          (default: shell.js beside carrier.exe)
//   CARRIER_ENV            JSON the shell reads as carrierEnv
//   CARRIER_WEBVIEW2_DATA  the WebView2 profile folder (default %LOCALAPPDATA%\Carrier\WebView2)
// A named event, Local\CarrierSignal, set from outside calls the shell's carrierSignal() (the Mac's SIGUSR1).
#include "valence-webview2.h"   // Valence's Windows host helpers: text, JSON, UTF-8 and base64 (util.c)
#include <wincodec.h>
#include <wininet.h>
#include <shlobj.h>
#include <time.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SHELL_ORIGIN L"https://carrier-shell.localhost/"

static const char shell_bridge[] =
"(() => {\n"
"  'use strict'\n"
"  const call = (n, ...a) => {\n"
"    const x = new XMLHttpRequest()\n"
"    x.open('POST', '/call', false)\n"
"    x.send(JSON.stringify({ n, a }))\n"
"    if (x.status !== 200) throw new Error(n + ': ' + x.responseText)\n"
"    return JSON.parse(x.responseText).v\n"
"  }\n"
"  const read = (path, text) => {\n"
"    const x = new XMLHttpRequest()\n"
"    x.open('POST', text ? '/read-text' : '/read', false)\n"
"    if (!text) x.overrideMimeType('text/plain; charset=x-user-defined')\n"
"    x.send(String(path))\n"
"    if (x.status !== 200) return undefined\n"
"    if (text) return x.responseText\n"
"    const s = x.responseText, bytes = new Uint8Array(s.length)\n"
"    for (let i = 0; i < s.length; i++) bytes[i] = s.charCodeAt(i) & 0xff\n"
"    return bytes\n"
"  }\n"
"  for (const n of ['carrierWindow', 'carrierView', 'carrierLoad', 'carrierFrame', 'carrierShow', 'carrierFront',\n"
"      'carrierClose', 'carrierGo', 'carrierMenu', 'carrierSend', 'carrierMaximize', 'carrierCapture', 'carrierLog',\n"
"      'carrierQuit', 'carrierNative', 'carrierCanClose', 'carrierUnwatch', 'carrierCookie']) globalThis[n] = (...a) => call(n, ...a)\n"
"  const watchers = new Map()\n"
"  globalThis.carrierWatch = (path, callback) => {\n"
"    const id = call('carrierWatch', path)\n"
"    if (id) watchers.set(id, callback)\n"
"    return id\n"
"  }\n"
"  const unwatch = globalThis.carrierUnwatch\n"
"  globalThis.carrierUnwatch = id => { watchers.delete(id); unwatch(id) }\n"
"  globalThis.carrierRead = path => read(path, false)\n"
"  globalThis.carrierReadText = path => read(path, true)\n"
"  const report = error => call('carrierError', 'carrier: ' + String(error?.stack ?? error))\n"
"  addEventListener('error', event => report(event.error ?? event.message))\n"
"  addEventListener('unhandledrejection', event => report(event.reason))\n"
"  const bytes = body => body == null ? new Uint8Array() : typeof body === 'string' ? new TextEncoder().encode(body)\n"
"    : body instanceof Uint8Array ? body : ArrayBuffer.isView(body) ? new Uint8Array(body.buffer, body.byteOffset, body.byteLength)\n"
"    : body instanceof ArrayBuffer ? new Uint8Array(body) : new TextEncoder().encode(String(body))\n"
"  const answer = (id, result) => fetch('/answer/' + id, { method: 'POST', headers: { 'x-carrier-head':\n"
"    encodeURIComponent(JSON.stringify({ status: result?.status ?? 200, headers: result?.headers ?? {} })) },\n"
"    body: bytes(result?.body) }).catch(report)\n"
"  chrome.webview.addEventListener('message', ({ data: e }) => {\n"
"    try {\n"
"      if (e.t === 'request') {\n"
"        let result\n"
"        try { result = globalThis.carrierRequest({ view: e.view, method: e.method, url: e.url, headers: e.headers, body: e.body ?? undefined }) }\n"
"        catch (error) { result = { status: 500, body: String(error?.message ?? error) } }\n"
"        Promise.resolve(result).then(value => answer(e.id, value ?? { status: 500 }),\n"
"          error => answer(e.id, { status: 500, body: String(error?.message ?? error) }))\n"
"      } else if (e.t === 'message') globalThis.carrierMessage?.(e.view, e.message)\n"
"      else if (e.t === 'navigated') globalThis.carrierNavigated?.(e.view, e.url, e.title)\n"
"      else if (e.t === 'failed') globalThis.carrierFailed?.(e.view, e.url, e.status, e.reason)\n"
"      else if (e.t === 'command') globalThis.carrierCommand?.(e.name)\n"
"      else if (e.t === 'signal') globalThis.carrierSignal?.()\n"
"      else if (e.t === 'watch') watchers.get(e.id)?.(e.path)\n"
"    } catch (error) { report(error) }\n"
"  })\n"
"})();\n";

// ---- State -----------------------------------------------------------------------------------------------------------

typedef struct view view;
typedef struct { const void *lpVtbl; view *owner; } bound;    // a COM handler that knows its view

struct view {
    int id;
    HWND parent, container;
    ICoreWebView2Controller *controller;
    ICoreWebView2 *webview;
    double top, height;
    bool docked, shown, focus, closed;
    struct service *waiting;    // its address's app is starting: loaded once it answers
    bool loaded;                // it has been given its address (WebView2 fails capturing a view before that)
    wchar_t *url;           // to load once the view exists
    wchar_t *script;        // its document-start script
    wchar_t **queued;       // messages sent before the view existed
    size_t queued_count;
    void (*stop)(void);
    bool (*can_close)(void);
    bound created, resource, message, source, title, completed, accelerator, popup;
    view *next;
};

typedef struct window { int id; HWND hwnd; struct window *next; } window;

typedef struct key { UINT vk; bool ctrl, shift, alt; char *command, *role; } key;

typedef struct held { uint64_t id; ICoreWebView2WebResourceRequestedEventArgs *args; ICoreWebView2Deferral *deferral; struct held *next; } held;

static ICoreWebView2Environment *environment;
static ICoreWebView2Controller *shell_controller;
static ICoreWebView2 *shell;
static HWND shell_window;
static wchar_t *shell_path;
static char *carrier_env, *carrier_home;
static view *views;
static window *windows;
static key *keys;
static size_t key_count;
static held *holding;
static uint64_t next_request;
static int next_id;
static HANDLE signal_event;
static DWORD ui_thread;

static void fail(const char *message) {
    fprintf(stderr, "carrier: %s\n", message);
    fflush(stderr);
    ExitProcess(1);
}

static view *find_view(int id) { view *v = views; while (v && v->id != id) v = v->next; return v; }
static window *find_window(int id) { window *w = windows; while (w && w->id != id) w = w->next; return w; }

// A handler is what it says it is, IUnknown and agile (called on the UI thread, never marshalled), and nothing else:
// answering every interface with itself would let WebView2 call methods the handler does not have.
static HRESULT query_as(void *self, REFIID riid, void **out, const IID *own) {
    if (IsEqualIID(riid, own) || IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &IID_IAgileObject)) { *out = self; return S_OK; }
    *out = NULL;
    return E_NOINTERFACE;
}
#define QUERY(Type) static HRESULT STDMETHODCALLTYPE query_##Type(Type *self, REFIID riid, void **out) { \
    return query_as(self, riid, out, &IID_##Type); }
QUERY(ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler)
QUERY(ICoreWebView2CallDevToolsProtocolMethodCompletedHandler)
QUERY(ICoreWebView2WebResourceRequestedEventHandler)
QUERY(ICoreWebView2WebMessageReceivedEventHandler)
QUERY(ICoreWebView2SourceChangedEventHandler)
QUERY(ICoreWebView2DocumentTitleChangedEventHandler)
QUERY(ICoreWebView2NavigationCompletedEventHandler)
QUERY(ICoreWebView2AcceleratorKeyPressedEventHandler)
QUERY(ICoreWebView2NewWindowRequestedEventHandler)
QUERY(ICoreWebView2CreateCoreWebView2ControllerCompletedHandler)
QUERY(ICoreWebView2CapturePreviewCompletedHandler)
QUERY(ICoreWebView2ProcessFailedEventHandler)
QUERY(ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler)
QUERY(ICoreWebView2CustomSchemeRegistration)
static ULONG STDMETHODCALLTYPE keep(void *self) { (void)self; return 1; }
#define VTABLE(Type, invoke) { query_##Type, \
    (ULONG (STDMETHODCALLTYPE *)(Type *))keep, (ULONG (STDMETHODCALLTYPE *)(Type *))keep, invoke }
#define OWNER(handler) (((bound *)(handler))->owner)

static wchar_t *co_string(const wchar_t *text) {
    size_t n = (wcslen(text) + 1) * sizeof(wchar_t);
    wchar_t *copy = CoTaskMemAlloc(n);
    memcpy(copy, text, n);
    return copy;
}

// ---- To the shell --------------------------------------------------------------------------------------------------------

static void to_shell(const char *json) {
    if (!shell) return;
    wchar_t *wide = vw_wide(json);
    ICoreWebView2_PostWebMessageAsJson(shell, wide);
    free(wide);
}

static void navigated(view *v) {
    if (!v->webview) return;
    LPWSTR url = NULL, title = NULL;
    ICoreWebView2_get_Source(v->webview, &url);
    ICoreWebView2_get_DocumentTitle(v->webview, &title);
    char *u = vw_utf8(url ? url : L""), *t = vw_utf8(title ? title : L"");
    vw_text json = {0};
    vw_addf(&json, "{\"t\":\"navigated\",\"view\":%d,\"url\":", v->id);
    vw_add_json(&json, u, strlen(u));
    vw_add(&json, ",\"title\":");
    vw_add_json(&json, t, strlen(t));
    vw_add(&json, "}");
    to_shell(json.p);
    vw_text_free(&json);
    free(u);
    free(t);
    CoTaskMemFree(url);
    CoTaskMemFree(title);
}

static void command(const char *name) {
    vw_text json = {0};
    vw_add(&json, "{\"t\":\"command\",\"name\":");
    vw_add_json(&json, name, strlen(name));
    vw_add(&json, "}");
    to_shell(json.p);
    vw_text_free(&json);
}

// ---- Layout --------------------------------------------------------------------------------------------------------

// A frame is { top, height } in logical pixels from the top of the window's content: with a height the view is docked
// and spans the width; without one it fills the window below top.
static void layout(view *v) {
    RECT client;
    GetClientRect(v->parent, &client);
    double scale = GetDpiForWindow(v->parent) / 96.0;
    int top = (int)lround(v->top * scale);
    int height = v->docked ? (int)lround(v->height * scale) : client.bottom - top;
    if (height < 0) height = 0;
    MoveWindow(v->container, 0, top, client.right, height, TRUE);
}

static void read_frame(view *v, const vw_json *frame) {
    vw_json *top = frame && frame->type == VW_OBJECT ? vw_member(frame, "top") : NULL;
    vw_json *height = frame && frame->type == VW_OBJECT ? vw_member(frame, "height") : NULL;
    v->top = top && top->type == VW_NUMBER ? top->number : 0;
    v->docked = height && height->type == VW_NUMBER;
    v->height = v->docked ? height->number : 0;
}

// ---- Keys: the shell's menu as accelerators (Cmd means Ctrl here) ----------------------------------------------------

static bool parse_key(const char *text, key *out) {
    memset(out, 0, sizeof *out);
    char copy[64];
    snprintf(copy, sizeof copy, "%s", text);
    char *last = copy, *plus;
    while ((plus = strchr(last, '+')) && plus[1]) {
        *plus = 0;
        if (!_stricmp(last, "cmd") || !_stricmp(last, "cmdorctrl") || !_stricmp(last, "ctrl")) out->ctrl = true;
        else if (!_stricmp(last, "shift")) out->shift = true;
        else if (!_stricmp(last, "alt") || !_stricmp(last, "option")) out->alt = true;
        last = plus + 1;
    }
    if (strlen(last) == 1) {
        char c = last[0];
        if (c >= 'a' && c <= 'z') out->vk = (UINT)(c - 32);
        else if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) out->vk = (UINT)c;
        else if (c == '[' || c == '{') { out->vk = VK_OEM_4; out->shift |= c == '{'; }
        else if (c == ']' || c == '}') { out->vk = VK_OEM_6; out->shift |= c == '}'; }
        else if (c == '=' || c == '+') out->vk = VK_OEM_PLUS;
        else if (c == '-') out->vk = VK_OEM_MINUS;
        else if (c == ',') out->vk = VK_OEM_COMMA;
        else if (c == '.') out->vk = VK_OEM_PERIOD;
        else if (c == '/') out->vk = VK_OEM_2;
        else return false;
    } else if ((last[0] == 'F' || last[0] == 'f') && atoi(last + 1) >= 1 && atoi(last + 1) <= 24) out->vk = VK_F1 + atoi(last + 1) - 1;
    else if (!_stricmp(last, "left")) out->vk = VK_LEFT;
    else if (!_stricmp(last, "right")) out->vk = VK_RIGHT;
    else if (!_stricmp(last, "up")) out->vk = VK_UP;
    else if (!_stricmp(last, "down")) out->vk = VK_DOWN;
    else if (!_stricmp(last, "tab")) out->vk = VK_TAB;
    else return false;
    return true;
}

static void set_menu(const vw_json *menus) {
    for (size_t i = 0; i < key_count; i++) { free(keys[i].command); free(keys[i].role); }
    free(keys);
    keys = NULL;
    key_count = 0;
    static const char *const role_keys[][2] = { { "quit", "Ctrl+Q" }, { "minimize", "Ctrl+M" }, { "hide", "Ctrl+H" } };
    if (!menus || menus->type != VW_ARRAY) return;
    for (size_t m = 0; m < menus->length; m++) {
        vw_json *items = vw_member(menus->items[m], "items");
        if (!items || items->type != VW_ARRAY) continue;
        for (size_t i = 0; i < items->length; i++) {
            vw_json *item = items->items[i];
            if (item->type != VW_OBJECT) continue;
            const char *role = vw_member_string(item, "role"), *name = vw_member_string(item, "command");
            const char *text = vw_member_string(item, "key");
            // Editing roles (undo, cut, copy, paste, select all) are WebView2's own keys in every page.
            if (role && !text) for (size_t r = 0; r < 3; r++) if (!strcmp(role, role_keys[r][0])) text = role_keys[r][1];
            key parsed;
            if (!text || (!name && !role) || !parse_key(text, &parsed)) continue;
            if (role && strcmp(role, "quit") && strcmp(role, "minimize") && strcmp(role, "hide") && strcmp(role, "close")) continue;
            parsed.command = name ? _strdup(name) : NULL;
            parsed.role = role ? _strdup(role) : NULL;
            keys = realloc(keys, (key_count + 1) * sizeof *keys);
            keys[key_count++] = parsed;
        }
    }
}

static HWND top_window(void) {
    HWND foreground = GetForegroundWindow();
    for (window *w = windows; w; w = w->next) if (w->hwnd == foreground) return foreground;
    return windows ? windows->hwnd : NULL;
}

// True when the key is one of the shell's: its command goes to the shell, its role is done here.
static bool press(UINT vk) {
    bool ctrl = GetKeyState(VK_CONTROL) < 0, shift = GetKeyState(VK_SHIFT) < 0, alt = GetKeyState(VK_MENU) < 0;
    for (size_t i = 0; i < key_count; i++) {
        key *k = &keys[i];
        if (k->vk != vk || k->ctrl != ctrl || k->shift != shift || k->alt != alt) continue;
        if (k->command) command(k->command);
        else if (!strcmp(k->role, "quit")) PostQuitMessage(0);
        else if (!strcmp(k->role, "close")) { HWND w = top_window(); if (w) PostMessageW(w, WM_CLOSE, 0, 0); }
        else { HWND w = top_window(); if (w) ShowWindow(w, SW_MINIMIZE); }
        return true;
    }
    return false;
}

// ---- carrier: requests from views ---------------------------------------------------------------------------------

static void respond(ICoreWebView2WebResourceRequestedEventArgs *args, int status, const char *headers, const void *data, size_t n) {
    IStream *stream = SHCreateMemStream(n ? data : (const BYTE *)"", (UINT)n);
    wchar_t *wide = vw_wide(headers ? headers : "");
    ICoreWebView2WebResourceResponse *response = NULL;
    if (SUCCEEDED(ICoreWebView2Environment_CreateWebResourceResponse(environment, stream, status, L"OK", wide, &response))) {
        ICoreWebView2WebResourceRequestedEventArgs_put_Response(args, response);
        ICoreWebView2WebResourceResponse_Release(response);
    }
    if (stream) IStream_Release(stream);
    free(wide);
}

static uint8_t *request_body(ICoreWebView2WebResourceRequest *request, size_t *length) {
    IStream *stream = NULL;
    *length = 0;
    if (FAILED(ICoreWebView2WebResourceRequest_get_Content(request, &stream)) || !stream) return NULL;
    vw_text bytes = {0};
    uint8_t buffer[16384];
    ULONG got;
    while (SUCCEEDED(stream->lpVtbl->Read(stream, buffer, sizeof buffer, &got)) && got) vw_addn(&bytes, buffer, got);
    IStream_Release(stream);
    *length = bytes.n;
    return (uint8_t *)bytes.p;
}

static HRESULT STDMETHODCALLTYPE view_request(ICoreWebView2WebResourceRequestedEventHandler *self, ICoreWebView2 *sender,
                                              ICoreWebView2WebResourceRequestedEventArgs *args) {
    (void)sender;
    view *v = OWNER(self);
    ICoreWebView2WebResourceRequest *request = NULL;
    ICoreWebView2WebResourceRequestedEventArgs_get_Request(args, &request);
    LPWSTR uri = NULL, method = NULL;
    ICoreWebView2WebResourceRequest_get_Uri(request, &uri);
    ICoreWebView2WebResourceRequest_get_Method(request, &method);
    char *url = vw_utf8(uri), *verb = vw_utf8(method);
    size_t length = 0;
    uint8_t *body = request_body(request, &length);
    held *h = calloc(1, sizeof *h);
    h->id = ++next_request;
    h->args = args;
    ICoreWebView2WebResourceRequestedEventArgs_AddRef(args);
    ICoreWebView2WebResourceRequestedEventArgs_GetDeferral(args, &h->deferral);
    h->next = holding;
    holding = h;
    vw_text json = {0};
    vw_addf(&json, "{\"t\":\"request\",\"id\":%llu,\"view\":%d,\"method\":", (unsigned long long)h->id, v->id);
    vw_add_json(&json, verb, strlen(verb));
    vw_add(&json, ",\"url\":");
    vw_add_json(&json, url, strlen(url));
    vw_add(&json, ",\"headers\":{");
    ICoreWebView2HttpRequestHeaders *headers = NULL;
    ICoreWebView2HttpHeadersCollectionIterator *each = NULL;
    if (SUCCEEDED(ICoreWebView2WebResourceRequest_get_Headers(request, &headers)) &&
        SUCCEEDED(ICoreWebView2HttpRequestHeaders_GetIterator(headers, &each))) {
        BOOL more = FALSE;
        bool first = true;
        while (SUCCEEDED(ICoreWebView2HttpHeadersCollectionIterator_get_HasCurrentHeader(each, &more)) && more) {
            LPWSTR name = NULL, value = NULL;
            ICoreWebView2HttpHeadersCollectionIterator_GetCurrentHeader(each, &name, &value);
            char *n = vw_utf8(name), *val = vw_utf8(value);
            if (!first) vw_add(&json, ",");
            first = false;
            vw_add_json(&json, n, strlen(n));
            vw_add(&json, ":");
            vw_add_json(&json, val, strlen(val));
            free(n);
            free(val);
            CoTaskMemFree(name);
            CoTaskMemFree(value);
            ICoreWebView2HttpHeadersCollectionIterator_MoveNext(each, &more);
        }
        ICoreWebView2HttpHeadersCollectionIterator_Release(each);
    }
    if (headers) ICoreWebView2HttpRequestHeaders_Release(headers);
    vw_add(&json, "},\"body\":");
    if (length) vw_add_json(&json, (const char *)body, length);
    else vw_add(&json, "null");
    vw_add(&json, "}");
    to_shell(json.p);
    vw_text_free(&json);
    free(body);
    free(url);
    free(verb);
    CoTaskMemFree(uri);
    CoTaskMemFree(method);
    ICoreWebView2WebResourceRequest_Release(request);
    return S_OK;
}

// The shell's answer to a held request: its head in x-carrier-head, its bytes as the body.
static void answer(uint64_t id, const char *head, const uint8_t *body, size_t length) {
    held **at = &holding;
    while (*at && (*at)->id != id) at = &(*at)->next;
    held *h = *at;
    if (!h) return;
    *at = h->next;
    vw_json *parsed = head ? vw_parse(head, strlen(head)) : NULL;
    vw_json *status = parsed ? vw_member(parsed, "status") : NULL;
    vw_json *fields = parsed ? vw_member(parsed, "headers") : NULL;
    vw_text lines = {0};
    if (fields && fields->type == VW_OBJECT) {
        for (size_t i = 0; i < fields->length; i++) {
            if (fields->items[i]->type != VW_STRING) continue;
            if (lines.n) vw_add(&lines, "\r\n");
            vw_addf(&lines, "%s: ", fields->keys[i]);
            vw_addn(&lines, fields->items[i]->string, fields->items[i]->length);
        }
    }
    respond(h->args, status && status->type == VW_NUMBER ? (int)status->number : 200, lines.p, body, length);
    ICoreWebView2Deferral_Complete(h->deferral);
    ICoreWebView2Deferral_Release(h->deferral);
    ICoreWebView2WebResourceRequestedEventArgs_Release(h->args);
    free(h);
    vw_text_free(&lines);
    vw_json_free(parsed);
}

// ---- View events ------------------------------------------------------------------------------------------------------

static HRESULT STDMETHODCALLTYPE view_message(ICoreWebView2WebMessageReceivedEventHandler *self, ICoreWebView2 *sender,
                                              ICoreWebView2WebMessageReceivedEventArgs *args) {
    (void)sender;
    LPWSTR text = NULL;
    if (FAILED(ICoreWebView2WebMessageReceivedEventArgs_TryGetWebMessageAsString(args, &text)) || !text) return S_OK;
    char *message = vw_utf8(text);
    vw_text json = {0};
    vw_addf(&json, "{\"t\":\"message\",\"view\":%d,\"message\":", OWNER(self)->id);
    vw_add_json(&json, message, strlen(message));
    vw_add(&json, "}");
    to_shell(json.p);
    vw_text_free(&json);
    free(message);
    CoTaskMemFree(text);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE view_source(ICoreWebView2SourceChangedEventHandler *self, ICoreWebView2 *sender,
                                             ICoreWebView2SourceChangedEventArgs *args) {
    (void)sender; (void)args;
    navigated(OWNER(self));
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE view_title(ICoreWebView2DocumentTitleChangedEventHandler *self, ICoreWebView2 *sender, IUnknown *args) {
    (void)sender; (void)args;
    navigated(OWNER(self));
    return S_OK;
}

// A view's own page that did not load: carrierFailed(viewId, url, status, reason). Its server answered 400 or more, or
// nothing answered (unreachable; insecure for a certificate fault; failed). A load the page cancelled is not one.
static HRESULT STDMETHODCALLTYPE view_completed(ICoreWebView2NavigationCompletedEventHandler *self, ICoreWebView2 *sender,
                                                ICoreWebView2NavigationCompletedEventArgs *args) {
    (void)sender;
    view *v = OWNER(self);
    if (!v->webview || !args) return S_OK;
    BOOL success = TRUE;
    COREWEBVIEW2_WEB_ERROR_STATUS fault = COREWEBVIEW2_WEB_ERROR_STATUS_UNKNOWN;
    int status = 0;
    ICoreWebView2NavigationCompletedEventArgs_get_IsSuccess(args, &success);
    ICoreWebView2NavigationCompletedEventArgs_get_WebErrorStatus(args, &fault);
    ICoreWebView2NavigationCompletedEventArgs2 *more = NULL;
    if (SUCCEEDED(ICoreWebView2NavigationCompletedEventArgs_QueryInterface(args, &IID_ICoreWebView2NavigationCompletedEventArgs2, (void **)&more)) && more) {
        ICoreWebView2NavigationCompletedEventArgs2_get_HttpStatusCode(more, &status);
        ICoreWebView2NavigationCompletedEventArgs2_Release(more);
    }
    if (fault == COREWEBVIEW2_WEB_ERROR_STATUS_OPERATION_CANCELED) return S_OK;
    if (success && status < 400) return S_OK;
    const char *reason = status >= 400 ? "answered" : "failed";
    if (status < 400) switch (fault) {
        case COREWEBVIEW2_WEB_ERROR_STATUS_CERTIFICATE_COMMON_NAME_IS_INCORRECT: case COREWEBVIEW2_WEB_ERROR_STATUS_CERTIFICATE_EXPIRED:
        case COREWEBVIEW2_WEB_ERROR_STATUS_CLIENT_CERTIFICATE_CONTAINS_ERRORS: case COREWEBVIEW2_WEB_ERROR_STATUS_CERTIFICATE_REVOKED:
        case COREWEBVIEW2_WEB_ERROR_STATUS_CERTIFICATE_IS_INVALID:
            reason = "insecure"; break;
        case COREWEBVIEW2_WEB_ERROR_STATUS_SERVER_UNREACHABLE: case COREWEBVIEW2_WEB_ERROR_STATUS_TIMEOUT:
        case COREWEBVIEW2_WEB_ERROR_STATUS_CONNECTION_ABORTED: case COREWEBVIEW2_WEB_ERROR_STATUS_CONNECTION_RESET:
        case COREWEBVIEW2_WEB_ERROR_STATUS_DISCONNECTED: case COREWEBVIEW2_WEB_ERROR_STATUS_CANNOT_CONNECT:
        case COREWEBVIEW2_WEB_ERROR_STATUS_HOST_NAME_NOT_RESOLVED:
            reason = "unreachable"; break;
        default: break;
    }
    LPWSTR url = NULL;
    ICoreWebView2_get_Source(v->webview, &url);
    char *u = vw_utf8(url ? url : L"");
    vw_text json = {0};
    vw_addf(&json, "{\"t\":\"failed\",\"view\":%d,\"status\":%d,\"reason\":\"%s\",\"url\":", v->id, status < 400 ? 0 : status, reason);
    vw_add_json(&json, u, strlen(u));
    vw_add(&json, "}");
    to_shell(json.p);
    vw_text_free(&json);
    free(u);
    CoTaskMemFree(url);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE view_key(ICoreWebView2AcceleratorKeyPressedEventHandler *self, ICoreWebView2Controller *sender,
                                          ICoreWebView2AcceleratorKeyPressedEventArgs *args) {
    (void)self; (void)sender;
    COREWEBVIEW2_KEY_EVENT_KIND kind;
    UINT vk = 0;
    ICoreWebView2AcceleratorKeyPressedEventArgs_get_KeyEventKind(args, &kind);
    ICoreWebView2AcceleratorKeyPressedEventArgs_get_VirtualKey(args, &vk);
    if ((kind == COREWEBVIEW2_KEY_EVENT_KIND_KEY_DOWN || kind == COREWEBVIEW2_KEY_EVENT_KIND_SYSTEM_KEY_DOWN) && press(vk))
        ICoreWebView2AcceleratorKeyPressedEventArgs_put_Handled(args, TRUE);
    return S_OK;
}

// A page that opens a window (target=_blank, window.open) loads the address in its own view.
static HRESULT STDMETHODCALLTYPE view_popup(ICoreWebView2NewWindowRequestedEventHandler *self, ICoreWebView2 *sender,
                                            ICoreWebView2NewWindowRequestedEventArgs *args) {
    (void)self;
    LPWSTR uri = NULL;
    ICoreWebView2NewWindowRequestedEventArgs_get_Uri(args, &uri);
    ICoreWebView2NewWindowRequestedEventArgs_put_Handled(args, TRUE);
    if (uri) { ICoreWebView2_Navigate(sender, uri); CoTaskMemFree(uri); }
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE ignore_result(void *self, HRESULT error, LPCWSTR result) { (void)self; (void)error; (void)result; return S_OK; }
static ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandlerVtbl script_vtbl = VTABLE(
    ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler,
    (HRESULT (STDMETHODCALLTYPE *)(ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler *, HRESULT, LPCWSTR))ignore_result);
static ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler script_done = { &script_vtbl };
static ICoreWebView2CallDevToolsProtocolMethodCompletedHandlerVtbl devtools_vtbl = VTABLE(
    ICoreWebView2CallDevToolsProtocolMethodCompletedHandler,
    (HRESULT (STDMETHODCALLTYPE *)(ICoreWebView2CallDevToolsProtocolMethodCompletedHandler *, HRESULT, LPCWSTR))ignore_result);
static ICoreWebView2CallDevToolsProtocolMethodCompletedHandler devtools_done = { &devtools_vtbl };

static ICoreWebView2WebResourceRequestedEventHandlerVtbl request_vtbl = VTABLE(ICoreWebView2WebResourceRequestedEventHandler, view_request);
static ICoreWebView2WebMessageReceivedEventHandlerVtbl message_vtbl = VTABLE(ICoreWebView2WebMessageReceivedEventHandler, view_message);
static ICoreWebView2SourceChangedEventHandlerVtbl source_vtbl = VTABLE(ICoreWebView2SourceChangedEventHandler, view_source);
static ICoreWebView2DocumentTitleChangedEventHandlerVtbl title_vtbl = VTABLE(ICoreWebView2DocumentTitleChangedEventHandler, view_title);
static ICoreWebView2NavigationCompletedEventHandlerVtbl completed_vtbl = VTABLE(ICoreWebView2NavigationCompletedEventHandler, view_completed);
static ICoreWebView2AcceleratorKeyPressedEventHandlerVtbl key_vtbl = VTABLE(ICoreWebView2AcceleratorKeyPressedEventHandler, view_key);
static ICoreWebView2NewWindowRequestedEventHandlerVtbl popup_vtbl = VTABLE(ICoreWebView2NewWindowRequestedEventHandler, view_popup);

static HRESULT STDMETHODCALLTYPE view_created(ICoreWebView2CreateCoreWebView2ControllerCompletedHandler *self, HRESULT error,
                                              ICoreWebView2Controller *controller) {
    view *v = OWNER(self);
    if (FAILED(error) || !controller) { fprintf(stderr, "carrier: could not create view %d\n", v->id); return S_OK; }
    if (v->closed) { ICoreWebView2Controller_Close(controller); return S_OK; }
    ICoreWebView2Controller_AddRef(controller);
    v->controller = controller;
    ICoreWebView2Controller_get_CoreWebView2(controller, &v->webview);
    RECT bounds;
    GetClientRect(v->container, &bounds);
    ICoreWebView2Controller_put_Bounds(controller, bounds);
    ICoreWebView2Controller_put_IsVisible(controller, v->shown);
    EventRegistrationToken token;
    ICoreWebView2_AddWebResourceRequestedFilter(v->webview, L"carrier:*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
    ICoreWebView2_add_WebResourceRequested(v->webview, (ICoreWebView2WebResourceRequestedEventHandler *)&v->resource, &token);
    ICoreWebView2_add_WebMessageReceived(v->webview, (ICoreWebView2WebMessageReceivedEventHandler *)&v->message, &token);
    ICoreWebView2_add_SourceChanged(v->webview, (ICoreWebView2SourceChangedEventHandler *)&v->source, &token);
    ICoreWebView2_add_DocumentTitleChanged(v->webview, (ICoreWebView2DocumentTitleChangedEventHandler *)&v->title, &token);
    ICoreWebView2_add_NavigationCompleted(v->webview, (ICoreWebView2NavigationCompletedEventHandler *)&v->completed, &token);
    ICoreWebView2_add_NewWindowRequested(v->webview, (ICoreWebView2NewWindowRequestedEventHandler *)&v->popup, &token);
    ICoreWebView2Controller_add_AcceleratorKeyPressed(controller, (ICoreWebView2AcceleratorKeyPressedEventHandler *)&v->accelerator, &token);
    ICoreWebView2_AddScriptToExecuteOnDocumentCreated(v->webview, v->script, &script_done);
    if (v->url) { ICoreWebView2_Navigate(v->webview, v->url); v->loaded = true; }
    for (size_t i = 0; i < v->queued_count; i++) { ICoreWebView2_PostWebMessageAsString(v->webview, v->queued[i]); free(v->queued[i]); }
    free(v->queued);
    v->queued = NULL;
    v->queued_count = 0;
    if (v->focus) ICoreWebView2Controller_MoveFocus(controller, COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
    return S_OK;
}
static ICoreWebView2CreateCoreWebView2ControllerCompletedHandlerVtbl created_vtbl =
    VTABLE(ICoreWebView2CreateCoreWebView2ControllerCompletedHandler, view_created);

// ---- Capture: the window's visible views as one PNG (checking by use) ------------------------------------------------

typedef struct shot { RECT at; IStream *stream; bool good; } shot;
typedef struct capture { HWND hwnd; wchar_t *path; shot *shots; int count, pending; } capture;
typedef struct { const void *lpVtbl; capture *c; int index; volatile LONG references; } shot_handler;

static void compose(capture *c) {
    RECT client;
    GetClientRect(c->hwnd, &client);
    UINT width = (UINT)client.right, height = (UINT)client.bottom;
    uint32_t *canvas = malloc((size_t)width * height * 4);
    for (size_t i = 0; i < (size_t)width * height; i++) canvas[i] = 0xFFF3F3F3;
    IWICImagingFactory *wic = NULL;
    if (SUCCEEDED(CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, &IID_IWICImagingFactory, (void **)&wic))) {
        // Shots are listed front to back; drawn back to front.
        for (int i = c->count - 1; i >= 0; i--) {
            shot *s = &c->shots[i];
            if (!s->good) continue;
            LARGE_INTEGER zero = {0};
            IStream_Seek(s->stream, zero, STREAM_SEEK_SET, NULL);
            IWICBitmapDecoder *decoder = NULL;
            IWICBitmapFrameDecode *frame = NULL;
            IWICFormatConverter *converter = NULL;
            UINT w = 0, h = 0;
            STATSTG stat = {0};
            IStream_Stat(s->stream, &stat, STATFLAG_NONAME);
            HRESULT decoded = IWICImagingFactory_CreateDecoderFromStream(wic, s->stream, NULL, WICDecodeMetadataCacheOnDemand, &decoder);
            if (FAILED(decoded)) fprintf(stderr, "carrier: a capture of %llu bytes could not be read (0x%08lx)\n",
                (unsigned long long)stat.cbSize.QuadPart, (unsigned long)decoded);
            if (SUCCEEDED(decoded) &&
                SUCCEEDED(IWICBitmapDecoder_GetFrame(decoder, 0, &frame)) &&
                SUCCEEDED(IWICImagingFactory_CreateFormatConverter(wic, &converter)) &&
                SUCCEEDED(IWICFormatConverter_Initialize(converter, (IWICBitmapSource *)frame, &GUID_WICPixelFormat32bppBGRA,
                    WICBitmapDitherTypeNone, NULL, 0, WICBitmapPaletteTypeCustom)) &&
                SUCCEEDED(IWICFormatConverter_GetSize(converter, &w, &h))) {
                uint32_t *pixels = malloc((size_t)w * h * 4);
                if (SUCCEEDED(IWICFormatConverter_CopyPixels(converter, NULL, w * 4, w * h * 4, (BYTE *)pixels))) {
                    for (UINT y = 0; y < h; y++) {
                        int ty = s->at.top + (int)y;
                        if (ty < 0 || ty >= (int)height) continue;
                        for (UINT x = 0; x < w; x++) {
                            int tx = s->at.left + (int)x;
                            if (tx >= 0 && tx < (int)width) canvas[(size_t)ty * width + tx] = pixels[(size_t)y * w + x] | 0xFF000000;
                        }
                    }
                }
                free(pixels);
            }
            if (converter) IWICFormatConverter_Release(converter);
            if (frame) IWICBitmapFrameDecode_Release(frame);
            if (decoder) IWICBitmapDecoder_Release(decoder);
        }
        IWICStream *out = NULL;
        IWICBitmapEncoder *encoder = NULL;
        IWICBitmapFrameEncode *frame = NULL;
        WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
        if (SUCCEEDED(IWICImagingFactory_CreateStream(wic, &out)) &&
            SUCCEEDED(IWICStream_InitializeFromFilename(out, c->path, GENERIC_WRITE)) &&
            SUCCEEDED(IWICImagingFactory_CreateEncoder(wic, &GUID_ContainerFormatPng, NULL, &encoder)) &&
            SUCCEEDED(IWICBitmapEncoder_Initialize(encoder, (IStream *)out, WICBitmapEncoderNoCache)) &&
            SUCCEEDED(IWICBitmapEncoder_CreateNewFrame(encoder, &frame, NULL)) &&
            SUCCEEDED(IWICBitmapFrameEncode_Initialize(frame, NULL)) &&
            SUCCEEDED(IWICBitmapFrameEncode_SetSize(frame, width, height)) &&
            SUCCEEDED(IWICBitmapFrameEncode_SetPixelFormat(frame, &format)) &&
            SUCCEEDED(IWICBitmapFrameEncode_WritePixels(frame, height, width * 4, width * height * 4, (BYTE *)canvas))) {
            IWICBitmapFrameEncode_Commit(frame);
            IWICBitmapEncoder_Commit(encoder);
        } else fprintf(stderr, "carrier: could not write the capture\n");
        if (frame) IWICBitmapFrameEncode_Release(frame);
        if (encoder) IWICBitmapEncoder_Release(encoder);
        if (out) IWICStream_Release(out);
        IWICImagingFactory_Release(wic);
    }
    free(canvas);
    for (int i = 0; i < c->count; i++) if (c->shots[i].stream) IStream_Release(c->shots[i].stream);
    free(c->shots);
    free(c->path);
    free(c);
}

// Each shot's handler is counted: WebView2 holds it past Invoke and releases it after, so it is freed only then.
static HRESULT STDMETHODCALLTYPE shot_taken(ICoreWebView2CapturePreviewCompletedHandler *self, HRESULT error) {
    shot_handler *handler = (shot_handler *)self;
    capture *c = handler->c;
    c->shots[handler->index].good = SUCCEEDED(error);
    if (FAILED(error)) fprintf(stderr, "carrier: a view could not be captured (0x%08lx)\n", (unsigned long)error);
    if (--c->pending == 0) compose(c);
    return S_OK;
}
static ULONG STDMETHODCALLTYPE shot_hold(ICoreWebView2CapturePreviewCompletedHandler *self) {
    return (ULONG)InterlockedIncrement(&((shot_handler *)self)->references);
}
static ULONG STDMETHODCALLTYPE shot_release(ICoreWebView2CapturePreviewCompletedHandler *self) {
    LONG left = InterlockedDecrement(&((shot_handler *)self)->references);
    if (!left) free(self);
    return (ULONG)left;
}
static ICoreWebView2CapturePreviewCompletedHandlerVtbl shot_vtbl = {
    query_ICoreWebView2CapturePreviewCompletedHandler, shot_hold, shot_release, shot_taken };

static void capture_window(HWND hwnd, const char *path) {
    capture *c = calloc(1, sizeof *c);
    c->hwnd = hwnd;
    c->path = vw_wide(path);
    for (HWND child = GetWindow(hwnd, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT)) {
        view *v = views;
        while (v && v->container != child) v = v->next;
        if (!v || !v->webview || !v->shown || !v->loaded) continue;
        c->shots = realloc(c->shots, (c->count + 1) * sizeof *c->shots);
        shot *s = &c->shots[c->count];
        memset(s, 0, sizeof *s);
        GetWindowRect(child, &s->at);
        MapWindowPoints(NULL, hwnd, (POINT *)&s->at, 2);
        s->stream = SHCreateMemStream(NULL, 0);
        c->count++;
    }
    if (!c->count) { fprintf(stderr, "carrier: no visible view to capture\n"); compose(c); return; }
    c->pending = c->count;
    int index = 0;
    for (HWND child = GetWindow(hwnd, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT)) {
        view *v = views;
        while (v && v->container != child) v = v->next;
        if (!v || !v->webview || !v->shown || !v->loaded) continue;
        shot_handler *handler = malloc(sizeof *handler);
        handler->lpVtbl = &shot_vtbl;
        handler->c = c;
        handler->index = index;
        handler->references = 1;    // this function's, let go below
        ICoreWebView2CapturePreviewCompletedHandler *as = (ICoreWebView2CapturePreviewCompletedHandler *)handler;
        if (FAILED(ICoreWebView2_CapturePreview(v->webview, COREWEBVIEW2_CAPTURE_PREVIEW_IMAGE_FORMAT_PNG, c->shots[index].stream, as)))
            shot_taken(as, E_FAIL);
        shot_release(as);
        index++;
    }
}

// ---- Services: an app's host started when a view first opens its address -------------------------------------------
// On the Mac launchd keeps each Foundry app running. Here an app starts when a view first opens its address, which keeps
// apps nobody opened from costing memory. CARRIER_ENV's "services" names a JSON file listing them:
//   [{ "origin": "http://127.0.0.1:4707", "program": "{here}/valence-webview2/valence-webview2.exe", "args": [...],
//      "env": { "VALENCE_PORT": "4707", ... }, "data": "migrate" }]
// In its strings {here} is the folder of that file, {data} the app's own data folder (%LOCALAPPDATA%\Carrier\<data>,
// made when the app starts), {appData} the folder above it (%LOCALAPPDATA%\Carrier) and {home} the user's folder, all
// with forward slashes. A view waits until the host prints its origin (it is mounted),
// then loads. The host's errors go to {data}\host.log. An app that ends is started again by the next view to open it.
// Every app is in one job object, so none outlives Carrier.
#define CARRIER_READY (WM_APP + 1)
#define CARRIER_ENDED (WM_APP + 2)
typedef struct service {
    char *origin;
    wchar_t *program, *command_line, *environment, *data, *log;
    wchar_t **folders;          // made before the app starts (its declared writable folder, say)
    size_t folder_count;
    HANDLE process;
    bool running, ready;
    struct service *next;
} service;
static service *services;
static HANDLE service_job;
static char *app_data_dir;   // %LOCALAPPDATA%/Carrier

static void say(const char *format, const char *a, const char *b) { fprintf(stderr, format, a, b); }

static char *expand(const char *text, const char *here, const char *data) {
    vw_text out = {0};
    for (const char *at = text; *at;) {
        if (!strncmp(at, "{here}", 6)) { vw_add(&out, here); at += 6; }
        else if (!strncmp(at, "{data}", 6)) { vw_add(&out, data); at += 6; }
        else if (!strncmp(at, "{home}", 6)) { vw_add(&out, carrier_home); at += 6; }
        else if (!strncmp(at, "{appData}", 9)) { vw_add(&out, app_data_dir); at += 9; }
        else vw_addn(&out, at++, 1);
    }
    if (!out.p) vw_add(&out, "");
    return out.p;
}

// One argument as CommandLineToArgvW reads it back.
static void add_argument(vw_text *line, const char *arg) {
    if (line->n) vw_add(line, " ");
    if (*arg && !strpbrk(arg, " \t\n\v\"")) { vw_add(line, arg); return; }
    vw_add(line, "\"");
    for (const char *p = arg;; p++) {
        size_t slashes = 0;
        while (*p == '\\') { slashes++; p++; }
        if (!*p) { for (size_t i = 0; i < slashes * 2; i++) vw_add(line, "\\"); break; }
        for (size_t i = 0; i < (*p == '"' ? slashes * 2 + 1 : slashes); i++) vw_add(line, "\\");
        vw_addn(line, p, 1);
    }
    vw_add(line, "\"");
}

static void read_services(const char *path) {
    wchar_t *wide = vw_wide(path);
    size_t length = 0;
    uint8_t *bytes = NULL;
    HANDLE file = CreateFileW(wide, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (file != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER size;
        GetFileSizeEx(file, &size);
        bytes = malloc((size_t)size.QuadPart + 1);
        DWORD got = 0;
        ReadFile(file, bytes, (DWORD)size.QuadPart, &got, NULL);
        length = got;
        CloseHandle(file);
    }
    free(wide);
    vw_json *list = bytes ? vw_parse((const char *)bytes, length) : NULL;
    free(bytes);
    if (!list || list->type != VW_ARRAY) { say("carrier: no services list at %s%s\n", path, ""); vw_json_free(list); return; }
    char *here = _strdup(path);
    for (char *c = here; *c; c++) if (*c == '\\') *c = '/';
    char *slash = strrchr(here, '/');
    if (slash) *slash = 0;
    wchar_t local[MAX_PATH] = L"";
    GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
    char *local_utf8 = vw_utf8(local);
    vw_text app_dir = {0};
    const char *app_name = getenv("CARRIER_NAME");
    vw_addf(&app_dir, "%s/%s", local_utf8, (app_name && *app_name) ? app_name : "Carrier");
    for (char *c = app_dir.p; *c; c++) if (*c == '\\') *c = '/';
    app_data_dir = app_dir.p;
    CreateDirectoryW(local, NULL);
    wchar_t *app_dir_wide = vw_wide(app_data_dir);
    CreateDirectoryW(app_dir_wide, NULL);
    free(app_dir_wide);
    for (size_t i = 0; i < list->length; i++) {
        vw_json *entry = list->items[i];
        const char *origin = vw_member_string(entry, "origin"), *program = vw_member_string(entry, "program");
        const char *name = vw_member_string(entry, "data");
        if (!origin || !program || !name) continue;
        service *svc = calloc(1, sizeof *svc);
        svc->origin = _strdup(origin);
        vw_text folder = {0};
        vw_addf(&folder, "%s/%s", app_data_dir, name);
        for (char *c = folder.p; *c; c++) if (*c == '\\') *c = '/';
        char *expanded = expand(program, here, folder.p);
        svc->program = vw_wide(expanded);
        vw_text line = {0};
        add_argument(&line, expanded);
        free(expanded);
        vw_json *args = vw_member(entry, "args");
        for (size_t a = 0; args && args->type == VW_ARRAY && a < args->length; a++) {
            if (args->items[a]->type != VW_STRING) continue;
            char *arg = expand(args->items[a]->string, here, folder.p);
            add_argument(&line, arg);
            free(arg);
        }
        svc->command_line = vw_wide(line.p);
        vw_text_free(&line);
        // The environment: Carrier's own, with the entry's variables in place of any of the same name.
        vw_json *env = vw_member(entry, "env");
        vw_text block = {0};
        wchar_t *inherited = GetEnvironmentStringsW();
        for (wchar_t *at = inherited; *at; at += wcslen(at) + 1) {
            char *pair = vw_utf8(at);
            char *equals = strchr(pair + 1, '=');
            bool replaced = false;
            for (size_t k = 0; equals && env && env->type == VW_OBJECT && k < env->length; k++)
                if (strlen(env->keys[k]) == (size_t)(equals - pair) && !_strnicmp(pair, env->keys[k], (size_t)(equals - pair))) replaced = true;
            if (!replaced) { vw_add(&block, pair); vw_addn(&block, "", 1); }
            free(pair);
        }
        FreeEnvironmentStringsW(inherited);
        for (size_t k = 0; env && env->type == VW_OBJECT && k < env->length; k++) {
            if (env->items[k]->type != VW_STRING) continue;
            char *value = expand(env->items[k]->string, here, folder.p);
            vw_addf(&block, "%s=%s", env->keys[k], value);
            vw_addn(&block, "", 1);
            free(value);
        }
        vw_addn(&block, "", 1);
        // The block holds NULs: widen it piece by piece.
        size_t wide_length = 0;
        wchar_t *wide_block = malloc((block.n + 1) * sizeof(wchar_t) * 2);
        for (size_t at = 0; at < block.n;) {
            size_t n = strlen(block.p + at);
            int count = MultiByteToWideChar(CP_UTF8, 0, block.p + at, (int)n, wide_block + wide_length, (int)(block.n * 2));
            wide_length += (size_t)count;
            wide_block[wide_length++] = 0;
            at += n + 1;
            if (!n) break;
        }
        svc->environment = wide_block;
        vw_text_free(&block);
        // "folders": folders the app needs before it starts, made if missing ({home}/hive for Quantum Hive).
        vw_json *folders = vw_member(entry, "folders");
        for (size_t f = 0; folders && folders->type == VW_ARRAY && f < folders->length; f++) {
            if (folders->items[f]->type != VW_STRING) continue;
            char *made = expand(folders->items[f]->string, here, folder.p);
            for (char *c = made; *c; c++) if (*c == '/') *c = '\\';
            svc->folders = realloc(svc->folders, (svc->folder_count + 1) * sizeof *svc->folders);
            svc->folders[svc->folder_count++] = vw_wide(made);
            free(made);
        }
        svc->data = vw_wide(folder.p);
        vw_text log = {0};
        vw_addf(&log, "%s/host.log", folder.p);
        svc->log = vw_wide(log.p);
        vw_text_free(&log);
        vw_text_free(&folder);
        svc->next = services;
        services = svc;
    }
    free(local_utf8);
    free(here);
    vw_json_free(list);
}

static service *service_for(const wchar_t *url) {
    char *text = vw_utf8(url);
    service *found = NULL;
    for (service *svc = services; svc && !found; svc = svc->next) {
        size_t n = strlen(svc->origin);
        if (!strncmp(text, svc->origin, n) && (!text[n] || text[n] == '/' || text[n] == '?' || text[n] == '#')) found = svc;
    }
    free(text);
    return found;
}

typedef struct { service *svc; HANDLE output; } watcher;

// Reads the host's first line (its origin, printed once the app is mounted), then waits for it to end.
static DWORD WINAPI watch_service(void *data) {
    watcher *w = data;
    char line[256];
    size_t used = 0;
    bool told = false;
    char byte;
    DWORD got;
    while (ReadFile(w->output, &byte, 1, &got, NULL) && got) {
        if (told) continue;
        if (byte == '\n' || used == sizeof line - 1) { told = true; PostMessageW(shell_window, CARRIER_READY, 0, (LPARAM)w->svc); }
        else line[used++] = byte;
    }
    WaitForSingleObject(w->svc->process, INFINITE);
    CloseHandle(w->output);
    PostMessageW(shell_window, CARRIER_ENDED, 0, (LPARAM)w->svc);
    free(w);
    return 0;
}

static void start_service(service *svc) {
    if (svc->running) return;
    for (size_t f = 0; f < svc->folder_count; f++) SHCreateDirectoryExW(NULL, svc->folders[f], NULL);
    CreateDirectoryW(svc->data, NULL);
    // %LOCALAPPDATA%\Carrier may not exist yet: make the parent, then the folder.
    if (GetFileAttributesW(svc->data) == INVALID_FILE_ATTRIBUTES) {
        wchar_t *parent = _wcsdup(svc->data);
        PathRemoveFileSpecW(parent);
        CreateDirectoryW(parent, NULL);
        free(parent);
        CreateDirectoryW(svc->data, NULL);
    }
    SECURITY_ATTRIBUTES inherit = { sizeof inherit, NULL, TRUE };
    HANDLE read_end = NULL, write_end = NULL;
    CreatePipe(&read_end, &write_end, &inherit, 0);
    SetHandleInformation(read_end, HANDLE_FLAG_INHERIT, 0);
    HANDLE log = CreateFileW(svc->log, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_ALWAYS, 0, NULL);
    HANDLE nothing = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, NULL);
    HANDLE inherited[3] = { nothing, write_end, log };
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(NULL, 1, 0, &size);
    LPPROC_THREAD_ATTRIBUTE_LIST attributes = malloc(size);
    InitializeProcThreadAttributeList(attributes, 1, 0, &size);
    UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited, sizeof inherited, NULL, NULL);
    STARTUPINFOEXW startup = {0};
    startup.StartupInfo.cb = sizeof startup;
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = nothing;
    startup.StartupInfo.hStdOutput = write_end;
    startup.StartupInfo.hStdError = log;
    startup.lpAttributeList = attributes;
    PROCESS_INFORMATION started = {0};
    BOOL ok = CreateProcessW(svc->program, svc->command_line, NULL, NULL, TRUE,
        CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT | CREATE_SUSPENDED, svc->environment, svc->data,
        &startup.StartupInfo, &started);
    DeleteProcThreadAttributeList(attributes);
    free(attributes);
    CloseHandle(write_end);
    if (log != INVALID_HANDLE_VALUE) CloseHandle(log);
    CloseHandle(nothing);
    if (!ok) {
        char *program = vw_utf8(svc->program);
        say("carrier: could not start %s for %s\n", program, svc->origin);
        free(program);
        CloseHandle(read_end);
        // The view loads anyway and shows the browser's own error.
        svc->ready = true;
        return;
    }
    AssignProcessToJobObject(service_job, started.hProcess);
    ResumeThread(started.hThread);
    CloseHandle(started.hThread);
    svc->process = started.hProcess;
    svc->running = true;
    say("carrier: starting %s%s\n", svc->origin, "");
    watcher *w = malloc(sizeof *w);
    w->svc = svc;
    w->output = read_end;
    CloseHandle(CreateThread(NULL, 0, watch_service, w, 0, NULL));
}

// The service a view must wait for before loading url, started if it is not running; NULL when it may load now.
static service *activate(const wchar_t *url) {
    service *svc = url ? service_for(url) : NULL;
    if (!svc || svc->ready) return NULL;
    start_service(svc);
    return svc->ready ? NULL : svc;
}

static void service_ready(service *svc) {
    if (svc->running) say("carrier: %s answers%s\n", svc->origin, "");
    svc->ready = true;
    for (view *v = views; v; v = v->next) {
        if (v->waiting != svc) continue;
        v->waiting = NULL;
        if (v->webview && v->url) { ICoreWebView2_Navigate(v->webview, v->url); v->loaded = true; }
        else if (!v->controller) ICoreWebView2Environment_CreateCoreWebView2Controller(environment, v->container,
            (ICoreWebView2CreateCoreWebView2ControllerCompletedHandler *)&v->created);
    }
}

static void service_ended(service *svc) {
    DWORD code = 0;
    if (svc->process) GetExitCodeProcess(svc->process, &code);
    char text[32];
    snprintf(text, sizeof text, " (exit code %lu)", (unsigned long)code);
    say("carrier: %s ended%s\n", svc->origin, text);
    if (svc->process) CloseHandle(svc->process);
    svc->process = NULL;
    svc->running = false;
    // A host that ended before it answered: its views load anyway and show why.
    if (!svc->ready) service_ready(svc);
    svc->ready = false;
}

// ---- Watches: carrierWatch(path, callback) ---------------------------------------------------------------------------
// The OS's change events for a file or a folder and what is under it, never a clock (ReadDirectoryChangesW). A folder
// is watched with everything under it; a file, in its folder. A path not there yet is watched at its nearest folder
// that exists, that folder alone, one level deeper each time the next level appears, so a missing path never means
// watching a whole profile. Each change at or under the path reaches the shell as {"t":"watch","id","path"}.
#define CARRIER_WATCHED (WM_APP + 3)
typedef struct watch { int id; wchar_t *target; HANDLE stop, thread; struct watch *next; } watch;
static watch *watches;

// The folder to watch for target now, and whether everything under it counts.
static bool watch_place(const wchar_t *target, wchar_t *folder, bool *recursive) {
    DWORD attributes = GetFileAttributesW(target);
    wcscpy(folder, target);
    *recursive = attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY);
    if (*recursive) return true;
    do {
        if (!PathRemoveFileSpecW(folder) || !*folder) return false;
        attributes = GetFileAttributesW(folder);
    } while (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY));
    return true;
}

static void tell_watch(watch *w, const wchar_t *changed) {
    wchar_t *copy = _wcsdup(changed);
    for (wchar_t *c = copy; *c; c++) if (*c == L'\\') *c = L'/';
    char *path = vw_utf8(copy);
    free(copy);
    vw_text json = {0};
    vw_addf(&json, "{\"t\":\"watch\",\"id\":%d,\"path\":", w->id);
    vw_add_json(&json, path, strlen(path));
    vw_add(&json, "}");
    free(path);
    if (!PostMessageW(shell_window, CARRIER_WATCHED, 0, (LPARAM)json.p)) free(json.p);
}

static DWORD WINAPI watching(void *data) {
    watch *w = data;
    DWORD buffer[8192];
    OVERLAPPED overlapped = {0};
    overlapped.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    wchar_t folder[MAX_PATH * 2];
    bool recursive;
    while (WaitForSingleObject(w->stop, 0) != WAIT_OBJECT_0 && watch_place(w->target, folder, &recursive)) {
        HANDLE handle = CreateFileW(folder, FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
            OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, NULL);
        if (handle == INVALID_HANDLE_VALUE) break;
        bool moved = false;
        while (!moved) {
            ResetEvent(overlapped.hEvent);
            if (!ReadDirectoryChangesW(handle, buffer, sizeof buffer, recursive, FILE_NOTIFY_CHANGE_FILE_NAME |
                    FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE, NULL, &overlapped, NULL)) break;
            HANDLE waits[2] = { overlapped.hEvent, w->stop };
            DWORD got = 0;
            if (WaitForMultipleObjects(2, waits, FALSE, INFINITE) != WAIT_OBJECT_0) {
                CancelIoEx(handle, &overlapped);
                GetOverlappedResult(handle, &overlapped, &got, TRUE);
                break;
            }
            if (!GetOverlappedResult(handle, &overlapped, &got, FALSE)) break;
            size_t t = wcslen(w->target);
            for (FILE_NOTIFY_INFORMATION *entry = (FILE_NOTIFY_INFORMATION *)buffer; got;
                 entry = (FILE_NOTIFY_INFORMATION *)((char *)entry + entry->NextEntryOffset)) {
                size_t n = entry->FileNameLength / sizeof(wchar_t), total = wcslen(folder) + 1 + n + 1;
                wchar_t *full = malloc(total * sizeof(wchar_t));
                swprintf(full, total, L"%s\\%.*s", folder, (int)n, entry->FileName);
                if (!_wcsnicmp(full, w->target, t) && (!full[t] || full[t] == L'\\')) tell_watch(w, full);
                // A level of a path not there yet appeared: watch from deeper.
                else if (!_wcsnicmp(w->target, full, wcslen(full)) && w->target[wcslen(full)] == L'\\') moved = true;
                free(full);
                if (!entry->NextEntryOffset) break;
            }
            // The path itself may have just appeared as a folder: watch it with everything under it.
            if (!recursive) { DWORD a = GetFileAttributesW(w->target); if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) moved = true; }
        }
        CloseHandle(handle);
        if (!moved) break;
    }
    CloseHandle(overlapped.hEvent);
    return 0;
}

static int start_watch(const char *path) {
    wchar_t *wide = vw_wide(path);
    for (wchar_t *c = wide; *c; c++) if (*c == L'/') *c = L'\\';
    wchar_t full[MAX_PATH * 2];
    DWORD got = GetFullPathNameW(wide, MAX_PATH * 2, full, NULL);
    free(wide);
    if (!got) return 0;
    size_t n = wcslen(full);
    while (n > 3 && full[n - 1] == L'\\') full[--n] = 0;
    wchar_t folder[MAX_PATH * 2];
    bool recursive;
    if (!watch_place(full, folder, &recursive)) return 0;
    watch *w = calloc(1, sizeof *w);
    w->target = _wcsdup(full);
    w->id = ++next_id;
    w->stop = CreateEventW(NULL, TRUE, FALSE, NULL);
    w->thread = CreateThread(NULL, 0, watching, w, 0, NULL);
    w->next = watches;
    watches = w;
    return w->id;
}

static void stop_watch(int id) {
    for (watch **at = &watches; *at; at = &(*at)->next) {
        watch *w = *at;
        if (w->id != id) continue;
        *at = w->next;
        SetEvent(w->stop);
        WaitForSingleObject(w->thread, 2000);
        CloseHandle(w->thread);
        CloseHandle(w->stop);
        free(w->target);
        free(w);
        return;
    }
}

// ---- carrierCookie(url, name, value, { httpOnly, secure, sameSite }) ----------------------------------------------------
// A cookie for every view, set in the one WebView2 profile they share: host-only for the url's host, path /, a year.
static bool set_cookie(const char *url_text, const char *name, const char *value, const vw_json *options) {
    if (!shell || !url_text || !name || !value) return false;
    wchar_t *url = vw_wide(url_text);
    URL_COMPONENTS parts = { sizeof parts };
    wchar_t host[256];
    parts.lpszHostName = host;
    parts.dwHostNameLength = 256;
    bool ok = InternetCrackUrlW(url, 0, 0, &parts);
    free(url);
    if (!ok || !*host) return false;
    ICoreWebView2_2 *webview2 = NULL;
    ICoreWebView2CookieManager *cookies = NULL;
    ICoreWebView2Cookie *cookie = NULL;
    if (FAILED(ICoreWebView2_QueryInterface(shell, &IID_ICoreWebView2_2, (void **)&webview2)) ||
        FAILED(ICoreWebView2_2_get_CookieManager(webview2, &cookies))) { if (webview2) ICoreWebView2_2_Release(webview2); return false; }
    wchar_t *wide_name = vw_wide(name), *wide_value = vw_wide(value);
    ok = SUCCEEDED(ICoreWebView2CookieManager_CreateCookie(cookies, wide_name, wide_value, host, L"/", &cookie));
    if (ok) {
        vw_json *http_only = options ? vw_member(options, "httpOnly") : NULL, *secure = options ? vw_member(options, "secure") : NULL;
        const char *same_site = options ? vw_member_string(options, "sameSite") : NULL;
        ICoreWebView2Cookie_put_IsHttpOnly(cookie, http_only && http_only->type == VW_BOOL && http_only->boolean);
        ICoreWebView2Cookie_put_IsSecure(cookie, !secure || secure->type != VW_BOOL || secure->boolean);
        if (same_site && !strcmp(same_site, "none")) ICoreWebView2Cookie_put_SameSite(cookie, COREWEBVIEW2_COOKIE_SAME_SITE_KIND_NONE);
        ICoreWebView2Cookie_put_Expires(cookie, (double)time(NULL) + 365.0 * 24 * 3600);
        ok = SUCCEEDED(ICoreWebView2CookieManager_AddOrUpdateCookie(cookies, cookie));
        ICoreWebView2Cookie_Release(cookie);
    }
    free(wide_name);
    free(wide_value);
    ICoreWebView2CookieManager_Release(cookies);
    ICoreWebView2_2_Release(webview2);
    return ok;
}

// ---- The primitives ---------------------------------------------------------------------------------------------------

static int arg_int(const vw_json *args, size_t i) {
    return args->length > i && args->items[i]->type == VW_NUMBER ? (int)args->items[i]->number : 0;
}
static const char *arg_string(const vw_json *args, size_t i) {
    return args->length > i && args->items[i]->type == VW_STRING ? args->items[i]->string : NULL;
}
static const vw_json *arg(const vw_json *args, size_t i) { return args->length > i ? args->items[i] : NULL; }

static void close_view(view *v) {
    if (v->stop) v->stop();
    v->closed = true;
    if (v->controller) { ICoreWebView2Controller_Close(v->controller); ICoreWebView2Controller_Release(v->controller); }
    if (v->webview) ICoreWebView2_Release(v->webview);
    v->controller = NULL;
    v->webview = NULL;
    DestroyWindow(v->container);
    for (view **at = &views; *at; at = &(*at)->next) if (*at == v) { *at = v->next; break; }
    // The controller's creation may still be on its way (it is closed on arrival): the view stays allocated.
    free(v->url);
    v->url = NULL;
}

static int open_window(const vw_json *options) {
    vw_json *width = options && options->type == VW_OBJECT ? vw_member(options, "width") : NULL;
    vw_json *height = options && options->type == VW_OBJECT ? vw_member(options, "height") : NULL;
    const char *title = options && options->type == VW_OBJECT ? vw_member_string(options, "title") : NULL;
    double scale = GetDpiForSystem() / 96.0;
    RECT frame = { 0, 0, (LONG)lround((width && width->type == VW_NUMBER ? width->number : 1200) * scale),
                   (LONG)lround((height && height->type == VW_NUMBER ? height->number : 800) * scale) };
    AdjustWindowRectExForDpi(&frame, WS_OVERLAPPEDWINDOW, FALSE, 0, GetDpiForSystem());
    wchar_t *caption = vw_wide(title ? title : "Carrier");
    HWND hwnd = CreateWindowExW(0, L"CarrierWindow", caption, WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT, CW_USEDEFAULT,
        frame.right - frame.left, frame.bottom - frame.top, NULL, NULL, GetModuleHandleW(NULL), NULL);
    free(caption);
    if (!hwnd) return 0;
    window *w = calloc(1, sizeof *w);
    w->id = ++next_id;
    w->hwnd = hwnd;
    w->next = windows;
    windows = w;
    ShowWindow(hwnd, SW_SHOW);
    SetForegroundWindow(hwnd);
    return w->id;
}

static int open_view(int window_id, const char *url, const vw_json *frame, const vw_json *options) {
    window *w = find_window(window_id);
    if (!w || !url) return 0;
    view *v = calloc(1, sizeof *v);
    v->id = ++next_id;
    v->parent = w->hwnd;
    v->shown = true;
    v->url = vw_wide(url);
    v->waiting = activate(v->url);
    read_frame(v, frame);
    v->created = (bound){ &created_vtbl, v };
    v->resource = (bound){ &request_vtbl, v };
    v->message = (bound){ &message_vtbl, v };
    v->source = (bound){ &source_vtbl, v };
    v->completed = (bound){ &completed_vtbl, v };
    v->title = (bound){ &title_vtbl, v };
    v->accelerator = (bound){ &key_vtbl, v };
    v->popup = (bound){ &popup_vtbl, v };
    // The page's side of the contract: window.carrier.post(message) and 'carrier' events; pages never name WebView2.
    vw_text script = {0};
    vw_addf(&script, "if(window===window.top){window.carrierView=%d;window.carrier=Object.freeze({view:%d,"
        "post:message=>chrome.webview.postMessage(String(message))});chrome.webview.addEventListener('message',"
        "event=>window.dispatchEvent(new MessageEvent('carrier',{data:event.data})));", v->id, v->id);
    const char *extra = options && options->type == VW_OBJECT ? vw_member_string(options, "script") : NULL;
    if (extra) vw_add(&script, extra);
    vw_add(&script, "}");
    v->script = vw_wide(script.p);
    vw_text_free(&script);
    v->container = CreateWindowExW(0, L"CarrierView", L"", WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS, 0, 0, 0, 0, w->hwnd, NULL,
        GetModuleHandleW(NULL), NULL);
    SetWindowLongPtrW(v->container, GWLP_USERDATA, (LONG_PTR)v);
    v->next = views;
    views = v;
    layout(v);
    SetWindowPos(v->container, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    // A view whose app is starting gets its page once the app answers (service_ready).
    if (!v->waiting) ICoreWebView2Environment_CreateCoreWebView2Controller(environment, v->container,
        (ICoreWebView2CreateCoreWebView2ControllerCompletedHandler *)&v->created);
    return v->id;
}

// A native slot: a library's own window placed in a view. It exports attach(HWND parent), stop() and canClose().
static bool attach_native(view *v, const vw_json *spec) {
    const char *library = vw_member_string(spec, "library"), *attach = vw_member_string(spec, "attach");
    if (!library || !attach) return false;
    wchar_t *path = vw_wide(library);
    HMODULE module = LoadLibraryW(path);
    free(path);
    if (!module) { fprintf(stderr, "carrier: could not load %s\n", library); return false; }
    void (*start)(HWND) = (void (*)(HWND))GetProcAddress(module, attach);
    if (!start) { fprintf(stderr, "carrier: %s has no %s\n", library, attach); return false; }
    const char *stop = vw_member_string(spec, "stop"), *can_close = vw_member_string(spec, "canClose");
    v->stop = stop ? (void (*)(void))GetProcAddress(module, stop) : NULL;
    v->can_close = can_close ? (bool (*)(void))GetProcAddress(module, can_close) : NULL;
    start(v->container);
    return true;
}

static char *primitive(const char *name, const vw_json *args) {
    // CARRIER_TRACE: each primitive the shell calls, with its first argument and the time.
    static int trace = -1;
    if (trace < 0) trace = GetEnvironmentVariableW(L"CARRIER_TRACE", NULL, 0) > 0;
    if (trace) fprintf(stderr, "trace %lu: %s %s\n", (unsigned long)GetTickCount(), name,
        args->length && args->items[0]->type == VW_STRING ? args->items[0]->string : "");
    vw_text out = {0};
    vw_add(&out, "{\"v\":");
    view *v = NULL;
    if (!strcmp(name, "carrierWindow")) vw_addf(&out, "%d", open_window(arg(args, 0)));
    else if (!strcmp(name, "carrierView")) vw_addf(&out, "%d", open_view(arg_int(args, 0), arg_string(args, 1), arg(args, 2), arg(args, 3)));
    else if (!strcmp(name, "carrierLog") || !strcmp(name, "carrierError")) {
        FILE *to = name[7] == 'L' ? stdout : stderr;
        fprintf(to, "%s\n", arg_string(args, 0) ? arg_string(args, 0) : "");
        fflush(to);
        vw_add(&out, "null");
    } else if (!strcmp(name, "carrierQuit")) { fflush(stdout); fflush(stderr); ExitProcess((UINT)arg_int(args, 0)); }
    else if (!strcmp(name, "carrierMenu")) { set_menu(arg(args, 0)); vw_add(&out, "null"); }
    else if (!strcmp(name, "carrierWatch")) {
        int id = arg_string(args, 0) ? start_watch(arg_string(args, 0)) : 0;
        if (id) vw_addf(&out, "%d", id); else vw_add(&out, "null");
    } else if (!strcmp(name, "carrierUnwatch")) { stop_watch(arg_int(args, 0)); vw_add(&out, "null"); }
    else if (!strcmp(name, "carrierCookie"))
        vw_add(&out, set_cookie(arg_string(args, 0), arg_string(args, 1), arg_string(args, 2), arg(args, 3)) ? "true" : "false");
    else if (!strcmp(name, "carrierMaximize") || !strcmp(name, "carrierCapture")) {
        window *w = find_window(arg_int(args, 0));
        if (w && name[7] == 'M') ShowWindow(w->hwnd, IsZoomed(w->hwnd) ? SW_RESTORE : SW_MAXIMIZE);
        else if (w && arg_string(args, 1)) capture_window(w->hwnd, arg_string(args, 1));
        vw_add(&out, "null");
    } else if ((v = find_view(arg_int(args, 0)))) {
        if (!strcmp(name, "carrierLoad")) {
            wchar_t *url = vw_wide(arg_string(args, 1) ? arg_string(args, 1) : "about:blank");
            v->waiting = activate(url);
            if (v->webview && !v->waiting) { ICoreWebView2_Navigate(v->webview, url); v->loaded = true; free(url); }
            else { free(v->url); v->url = url; }
            vw_add(&out, "null");
        } else if (!strcmp(name, "carrierFrame")) { read_frame(v, arg(args, 1)); layout(v); vw_add(&out, "null"); }
        else if (!strcmp(name, "carrierShow")) {
            v->shown = args->length > 1 && args->items[1]->type == VW_BOOL && args->items[1]->boolean;
            // Keyboard focus never stays inside a hidden view: it goes to the window until another view takes it.
            HWND focused = GetFocus();
            if (!v->shown && focused && (focused == v->container || IsChild(v->container, focused))) SetFocus(v->parent);
            ShowWindow(v->container, v->shown ? SW_SHOWNA : SW_HIDE);
            if (v->controller) ICoreWebView2Controller_put_IsVisible(v->controller, v->shown);
            vw_add(&out, "null");
        } else if (!strcmp(name, "carrierFront")) {
            SetWindowPos(v->container, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            for (view *other = views; other; other = other->next) other->focus = false;
            v->focus = true;
            if (v->controller) ICoreWebView2Controller_MoveFocus(v->controller, COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
            else SetFocus(v->container);   // a view still waiting for its app holds the keyboard until its page comes
            vw_add(&out, "null");
        } else if (!strcmp(name, "carrierClose")) { close_view(v); vw_add(&out, "null"); }
        else if (!strcmp(name, "carrierGo")) {
            const char *where = arg_string(args, 1);
            if (v->webview && where) {
                if (!strcmp(where, "back")) ICoreWebView2_GoBack(v->webview);
                else if (!strcmp(where, "forward")) ICoreWebView2_GoForward(v->webview);
                else if (!strcmp(where, "reload")) {
                    // A reload of an app whose host has ended starts it again first.
                    LPWSTR source = NULL;
                    ICoreWebView2_get_Source(v->webview, &source);
                    service *svc = activate(source);
                    if (svc) { free(v->url); v->url = _wcsdup(source); v->waiting = svc; }
                    else ICoreWebView2_Reload(v->webview);
                    CoTaskMemFree(source);
                }
                // From the server, past every cache.
                else if (!strcmp(where, "reloadFromOrigin"))
                    ICoreWebView2_CallDevToolsProtocolMethod(v->webview, L"Page.reload", L"{\"ignoreCache\":true}", &devtools_done);
            }
            vw_add(&out, "null");
        } else if (!strcmp(name, "carrierSend")) {
            wchar_t *message = vw_wide(arg_string(args, 1) ? arg_string(args, 1) : "");
            if (v->webview) { ICoreWebView2_PostWebMessageAsString(v->webview, message); free(message); }
            else {
                v->queued = realloc(v->queued, (v->queued_count + 1) * sizeof *v->queued);
                v->queued[v->queued_count++] = message;
            }
            vw_add(&out, "null");
        } else if (!strcmp(name, "carrierNative")) vw_add(&out, arg(args, 1) && attach_native(v, arg(args, 1)) ? "true" : "false");
        else if (!strcmp(name, "carrierCanClose")) vw_add(&out, !v->can_close || v->can_close() ? "true" : "false");
        else { vw_text_free(&out); return NULL; }
    } else if (!strcmp(name, "carrierNative") || !strcmp(name, "carrierCanClose")) vw_add(&out, name[7] == 'N' ? "false" : "true");
    else if (!strncmp(name, "carrier", 7)) vw_add(&out, "null");
    else { vw_text_free(&out); return NULL; }
    vw_add(&out, "}");
    return out.p;
}

// ---- The shell's page ------------------------------------------------------------------------------------------------------

static uint8_t *read_file(const wchar_t *path, size_t *length) {
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    if (file == INVALID_HANDLE_VALUE) return NULL;
    LARGE_INTEGER size;
    if (!GetFileSizeEx(file, &size) || (GetFileAttributesW(path) & FILE_ATTRIBUTE_DIRECTORY)) { CloseHandle(file); return NULL; }
    uint8_t *bytes = malloc((size_t)size.QuadPart + 1);
    DWORD got = 0;
    BOOL ok = ReadFile(file, bytes, (DWORD)size.QuadPart, &got, NULL);
    CloseHandle(file);
    if (!ok) { free(bytes); return NULL; }
    *length = got;
    return bytes;
}

static void shell_request(ICoreWebView2WebResourceRequestedEventArgs *args) {
    ICoreWebView2WebResourceRequest *request = NULL;
    ICoreWebView2WebResourceRequestedEventArgs_get_Request(args, &request);
    LPWSTR uri = NULL;
    ICoreWebView2WebResourceRequest_get_Uri(request, &uri);
    char *url = vw_utf8(uri);
    const char *path = url + wcslen(SHELL_ORIGIN);
    size_t length = 0;
    uint8_t *body = request_body(request, &length);
    const char *json = "Content-Type: application/json; charset=utf-8\r\nCache-Control: no-store";
    if (!strcmp(path, "shell.html")) {
        vw_text page = {0};
        vw_add(&page, "<!doctype html><meta charset=utf-8><script>globalThis.carrierEnv=");
        vw_add_json(&page, carrier_env, strlen(carrier_env));
        vw_add(&page, ";globalThis.carrierHome=");
        vw_add_json(&page, carrier_home, strlen(carrier_home));
        vw_add(&page, "</script><script src=\"/bridge.js\"></script><script src=\"/shell.js\"></script>");
        respond(args, 200, "Content-Type: text/html; charset=utf-8\r\nCache-Control: no-store", page.p, page.n);
        vw_text_free(&page);
    } else if (!strcmp(path, "bridge.js")) {
        respond(args, 200, "Content-Type: text/javascript; charset=utf-8", shell_bridge, sizeof shell_bridge - 1);
    } else if (!strcmp(path, "shell.js")) {
        size_t n = 0;
        uint8_t *source = read_file(shell_path, &n);
        if (!source) fail("Could not read the shell");
        respond(args, 200, "Content-Type: text/javascript; charset=utf-8\r\nCache-Control: no-store", source, n);
        free(source);
    } else if (!strcmp(path, "call")) {
        vw_json *call = vw_parse((const char *)body, length);
        const char *name = call ? vw_member_string(call, "n") : NULL;
        vw_json *list = call ? vw_member(call, "a") : NULL;
        char *reply = name && list && list->type == VW_ARRAY ? primitive(name, list) : NULL;
        if (reply) { respond(args, 200, json, reply, strlen(reply)); free(reply); }
        else respond(args, 400, "Content-Type: text/plain", "Unknown primitive", 17);
        vw_json_free(call);
    } else if (!strcmp(path, "read") || !strcmp(path, "read-text")) {
        // The shell decides which files a page may have; paths may use / or \.
        char *name = malloc(length + 1);
        memcpy(name, body ? (const char *)body : "", length);
        name[length] = 0;
        wchar_t *wide = vw_wide(name);
        size_t n = 0;
        uint8_t *bytes = read_file(wide, &n);
        if (bytes) {
            respond(args, 200, path[4] ? "Content-Type: text/plain; charset=utf-8\r\nCache-Control: no-store"
                : "Content-Type: application/octet-stream\r\nCache-Control: no-store", bytes, n);
            free(bytes);
        } else respond(args, 404, "Content-Type: text/plain", "", 0);
        free(wide);
        free(name);
    } else if (!strncmp(path, "answer/", 7)) {
        ICoreWebView2HttpRequestHeaders *headers = NULL;
        LPWSTR head = NULL;
        ICoreWebView2WebResourceRequest_get_Headers(request, &headers);
        if (headers) ICoreWebView2HttpRequestHeaders_GetHeader(headers, L"x-carrier-head", &head);
        char *encoded = head ? vw_utf8(head) : NULL;
        char *decoded = encoded ? vw_percent_decode(encoded, strlen(encoded)) : NULL;
        answer(_strtoui64(path + 7, NULL, 10), decoded, body, length);
        free(decoded);
        free(encoded);
        CoTaskMemFree(head);
        if (headers) ICoreWebView2HttpRequestHeaders_Release(headers);
        respond(args, 204, NULL, NULL, 0);
    } else respond(args, 404, "Content-Type: text/plain", "", 0);
    free(body);
    free(url);
    CoTaskMemFree(uri);
    ICoreWebView2WebResourceRequest_Release(request);
}

static HRESULT STDMETHODCALLTYPE shell_resource(ICoreWebView2WebResourceRequestedEventHandler *self, ICoreWebView2 *sender,
                                                ICoreWebView2WebResourceRequestedEventArgs *args) {
    (void)self; (void)sender;
    shell_request(args);
    return S_OK;
}
static ICoreWebView2WebResourceRequestedEventHandlerVtbl shell_resource_vtbl = VTABLE(ICoreWebView2WebResourceRequestedEventHandler, shell_resource);
static ICoreWebView2WebResourceRequestedEventHandler shell_resource_handler = { &shell_resource_vtbl };

static HRESULT STDMETHODCALLTYPE process_failed(ICoreWebView2ProcessFailedEventHandler *self, ICoreWebView2 *sender,
                                                ICoreWebView2ProcessFailedEventArgs *args) {
    (void)self; (void)sender;
    COREWEBVIEW2_PROCESS_FAILED_KIND kind = 0;
    ICoreWebView2ProcessFailedEventArgs_get_ProcessFailedKind(args, &kind);
    fprintf(stderr, "carrier: the shell's WebView2 process failed (kind %d)\n", (int)kind);
    fflush(stderr);
    ExitProcess(2);
}
static ICoreWebView2ProcessFailedEventHandlerVtbl failed_vtbl = VTABLE(ICoreWebView2ProcessFailedEventHandler, process_failed);
static ICoreWebView2ProcessFailedEventHandler failed_handler = { &failed_vtbl };

static HRESULT STDMETHODCALLTYPE shell_created(ICoreWebView2CreateCoreWebView2ControllerCompletedHandler *self, HRESULT error,
                                               ICoreWebView2Controller *controller) {
    (void)self;
    if (FAILED(error) || !controller) {
        fprintf(stderr, "carrier: WebView2 answered 0x%08lx creating the shell's page\n", (unsigned long)error);
        fail("Could not create the shell's page");
    }
    ICoreWebView2Controller_AddRef(controller);
    shell_controller = controller;
    ICoreWebView2Controller_get_CoreWebView2(controller, &shell);
    RECT bounds = { 0, 0, 320, 240 };
    ICoreWebView2Controller_put_Bounds(controller, bounds);
    EventRegistrationToken token;
    ICoreWebView2_AddWebResourceRequestedFilter(shell, SHELL_ORIGIN L"*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
    ICoreWebView2_add_WebResourceRequested(shell, &shell_resource_handler, &token);
    ICoreWebView2_add_ProcessFailed(shell, &failed_handler, &token);
    ICoreWebView2_Navigate(shell, SHELL_ORIGIN L"shell.html");
    return S_OK;
}
static ICoreWebView2CreateCoreWebView2ControllerCompletedHandlerVtbl shell_created_vtbl =
    VTABLE(ICoreWebView2CreateCoreWebView2ControllerCompletedHandler, shell_created);
static ICoreWebView2CreateCoreWebView2ControllerCompletedHandler shell_created_handler = { &shell_created_vtbl };

// ---- The environment, with carrier: registered as a secure scheme with an authority ------------------------------------

static HRESULT STDMETHODCALLTYPE scheme_name(ICoreWebView2CustomSchemeRegistration *self, LPWSTR *name) { (void)self; *name = co_string(L"carrier"); return S_OK; }
static HRESULT STDMETHODCALLTYPE scheme_true(ICoreWebView2CustomSchemeRegistration *self, BOOL *value) { (void)self; *value = TRUE; return S_OK; }
static HRESULT STDMETHODCALLTYPE scheme_set(ICoreWebView2CustomSchemeRegistration *self, BOOL value) { (void)self; (void)value; return S_OK; }
static HRESULT STDMETHODCALLTYPE scheme_origins(ICoreWebView2CustomSchemeRegistration *self, UINT32 *count, LPWSTR **origins) {
    (void)self;
    *count = 1;
    *origins = CoTaskMemAlloc(sizeof(LPWSTR));
    (*origins)[0] = co_string(L"*");
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE scheme_set_origins(ICoreWebView2CustomSchemeRegistration *self, UINT32 count, LPCWSTR *origins) {
    (void)self; (void)count; (void)origins; return S_OK;
}
static ICoreWebView2CustomSchemeRegistrationVtbl scheme_vtbl = {
    query_ICoreWebView2CustomSchemeRegistration,
    (ULONG (STDMETHODCALLTYPE *)(ICoreWebView2CustomSchemeRegistration *))keep,
    (ULONG (STDMETHODCALLTYPE *)(ICoreWebView2CustomSchemeRegistration *))keep,
    scheme_name, scheme_true, scheme_set, scheme_origins, scheme_set_origins, scheme_true, scheme_set,
};
static ICoreWebView2CustomSchemeRegistration scheme = { &scheme_vtbl };

static ICoreWebView2EnvironmentOptions options;
static ICoreWebView2EnvironmentOptions4 options4;
static HRESULT STDMETHODCALLTYPE options_query(void *self, REFIID riid, void **out) {
    (void)self;
    if (IsEqualIID(riid, &IID_ICoreWebView2EnvironmentOptions4)) *out = &options4;
    else if (IsEqualIID(riid, &IID_ICoreWebView2EnvironmentOptions) || IsEqualIID(riid, &IID_IUnknown)) *out = &options;
    else { *out = NULL; return E_NOINTERFACE; }
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE options_empty(ICoreWebView2EnvironmentOptions *self, LPWSTR *value) { (void)self; *value = co_string(L""); return S_OK; }
static HRESULT STDMETHODCALLTYPE options_ignore(ICoreWebView2EnvironmentOptions *self, LPCWSTR value) { (void)self; (void)value; return S_OK; }
// Custom schemes need a WebView2 Runtime of 101 or later; the evergreen Runtime on Windows 11 is far newer.
static HRESULT STDMETHODCALLTYPE options_version(ICoreWebView2EnvironmentOptions *self, LPWSTR *value) { (void)self; *value = co_string(L"101.0.1210.39"); return S_OK; }
static HRESULT STDMETHODCALLTYPE options_false(ICoreWebView2EnvironmentOptions *self, BOOL *value) { (void)self; *value = FALSE; return S_OK; }
static HRESULT STDMETHODCALLTYPE options_set_bool(ICoreWebView2EnvironmentOptions *self, BOOL value) { (void)self; (void)value; return S_OK; }
static ICoreWebView2EnvironmentOptionsVtbl options_vtbl = {
    (HRESULT (STDMETHODCALLTYPE *)(ICoreWebView2EnvironmentOptions *, REFIID, void **))options_query,
    (ULONG (STDMETHODCALLTYPE *)(ICoreWebView2EnvironmentOptions *))keep,
    (ULONG (STDMETHODCALLTYPE *)(ICoreWebView2EnvironmentOptions *))keep,
    options_empty, options_ignore, options_empty, options_ignore, options_version, options_ignore, options_false, options_set_bool,
};
static HRESULT STDMETHODCALLTYPE schemes_get(ICoreWebView2EnvironmentOptions4 *self, UINT32 *count, ICoreWebView2CustomSchemeRegistration ***list) {
    (void)self;
    *count = 1;
    *list = CoTaskMemAlloc(sizeof(ICoreWebView2CustomSchemeRegistration *));
    (*list)[0] = &scheme;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE schemes_set(ICoreWebView2EnvironmentOptions4 *self, UINT32 count, ICoreWebView2CustomSchemeRegistration **list) {
    (void)self; (void)count; (void)list; return S_OK;
}
static ICoreWebView2EnvironmentOptions4Vtbl options4_vtbl = {
    (HRESULT (STDMETHODCALLTYPE *)(ICoreWebView2EnvironmentOptions4 *, REFIID, void **))options_query,
    (ULONG (STDMETHODCALLTYPE *)(ICoreWebView2EnvironmentOptions4 *))keep,
    (ULONG (STDMETHODCALLTYPE *)(ICoreWebView2EnvironmentOptions4 *))keep,
    schemes_get, schemes_set,
};
static ICoreWebView2EnvironmentOptions options = { &options_vtbl };
static ICoreWebView2EnvironmentOptions4 options4 = { &options4_vtbl };

static HRESULT STDMETHODCALLTYPE environment_created(ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *self, HRESULT error,
                                                     ICoreWebView2Environment *created) {
    (void)self;
    if (FAILED(error) || !created) fail("Could not start WebView2 (is the WebView2 Runtime installed?)");
    environment = created;
    ICoreWebView2Environment_AddRef(created);
    ICoreWebView2Environment_CreateCoreWebView2Controller(created, shell_window, &shell_created_handler);
    return S_OK;
}
static ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandlerVtbl environment_vtbl =
    VTABLE(ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler, environment_created);
static ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler environment_handler = { &environment_vtbl };

// ---- Windows --------------------------------------------------------------------------------------------------------------

static LRESULT CALLBACK window_procedure(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
        case WM_SIZE:
            for (view *v = views; v; v = v->next) if (v->parent == hwnd) layout(v);
            return 0;
        case WM_DPICHANGED: {
            RECT *suggested = (RECT *)lparam;
            SetWindowPos(hwnd, NULL, suggested->left, suggested->top, suggested->right - suggested->left,
                suggested->bottom - suggested->top, SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }
        case WM_ERASEBKGND: {
            RECT client;
            GetClientRect(hwnd, &client);
            FillRect((HDC)wparam, &client, (HBRUSH)GetStockObject(WHITE_BRUSH));
            return 1;
        }
        case WM_DESTROY: {
            for (view *v = views, *next; v; v = next) { next = v->next; if (v->parent == hwnd) close_view(v); }
            for (window **at = &windows; *at; at = &(*at)->next) {
                if ((*at)->hwnd == hwnd) { window *gone = *at; *at = gone->next; free(gone); break; }
            }
            // The last window closed ends Carrier, as on the Mac.
            if (!windows) PostQuitMessage(0);
            return 0;
        }
    }
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

static LRESULT CALLBACK view_procedure(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == CARRIER_READY) { service_ready((service *)lparam); return 0; }
    if (message == CARRIER_ENDED) { service_ended((service *)lparam); return 0; }
    if (message == CARRIER_WATCHED) { to_shell((const char *)lparam); free((void *)lparam); return 0; }
    if (message == WM_SIZE) {
        view *v = (view *)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
        if (v && v->controller) {
            RECT bounds = { 0, 0, LOWORD(lparam), HIWORD(lparam) };
            ICoreWebView2Controller_put_Bounds(v->controller, bounds);
        }
        return 0;
    }
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

static char *environment_text(const wchar_t *name) {
    DWORD n = GetEnvironmentVariableW(name, NULL, 0);
    if (!n) return NULL;
    wchar_t *value = malloc(n * sizeof(wchar_t));
    GetEnvironmentVariableW(name, value, n);
    char *text = vw_utf8(value);
    free(value);
    return text;
}

// A crash says where it happened (an offset in carrier.exe), so it can be found in the linker's map.
static LONG WINAPI crashed(EXCEPTION_POINTERS *info) {
    void *at = info->ExceptionRecord->ExceptionAddress;
    HMODULE module = NULL;
    wchar_t name[MAX_PATH] = L"?";
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)at, &module);
    if (module) GetModuleFileNameW(module, name, MAX_PATH);
    char *file = vw_utf8(name);
    fprintf(stderr, "carrier: exception 0x%08lx at %s+0x%llx\n", (unsigned long)info->ExceptionRecord->ExceptionCode, file,
        (unsigned long long)((uintptr_t)at - (uintptr_t)module));
    free(file);
    if (info->ExceptionRecord->NumberParameters >= 2)
        fprintf(stderr, "  %s address 0x%llx, on the %s thread\n", info->ExceptionRecord->ExceptionInformation[0] ? "writing" : "reading",
            (unsigned long long)info->ExceptionRecord->ExceptionInformation[1], GetCurrentThreadId() == ui_thread ? "UI" : "another");
    // Return addresses into carrier.exe on the stack, nearest first.
    uintptr_t base = (uintptr_t)GetModuleHandleW(NULL);
    IMAGE_NT_HEADERS *headers = (IMAGE_NT_HEADERS *)(base + ((IMAGE_DOS_HEADER *)base)->e_lfanew);
    uintptr_t end = base + headers->OptionalHeader.SizeOfImage;
    uintptr_t *stack = (uintptr_t *)info->ContextRecord->Rsp;
    int shown = 0;
    for (int i = 0; i < 2048 && shown < 12; i++) {
        MEMORY_BASIC_INFORMATION page;
        if (!VirtualQuery(stack + i, &page, sizeof page) || page.State != MEM_COMMIT) break;
        if (stack[i] > base && stack[i] < end) { fprintf(stderr, "  carrier.exe+0x%llx\n", (unsigned long long)(stack[i] - base)); shown++; }
    }
    fflush(stderr);
    return EXCEPTION_CONTINUE_SEARCH;
}

int wmain(int argc, wchar_t **argv) {
    SetUnhandledExceptionFilter(crashed);
    ui_thread = GetCurrentThreadId();
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    setvbuf(stderr, NULL, _IONBF, 0);
    if (argc >= 2) shell_path = _wcsdup(argv[1]);
    else {
        wchar_t self[MAX_PATH];
        GetModuleFileNameW(NULL, self, MAX_PATH);
        PathRemoveFileSpecW(self);
        PathAppendW(self, L"shell.js");
        shell_path = _wcsdup(self);
    }
    if (GetFileAttributesW(shell_path) == INVALID_FILE_ATTRIBUTES) fail("Usage: carrier.exe [SHELL.js] (no shell.js beside carrier.exe)");
    carrier_env = environment_text(L"CARRIER_ENV");
    // Installed, Carrier is started from a shortcut, which sets no environment: carrier-env.json beside it says where
    // things are instead, with {here} (its folder) and {localappdata} written in.
    wchar_t *profile_declared = NULL;
    if (!carrier_env) {
        wchar_t beside[MAX_PATH];
        GetModuleFileNameW(NULL, beside, MAX_PATH);
        PathRemoveFileSpecW(beside);
        char *here = vw_utf8(beside);
        for (char *c = here; *c; c++) if (*c == '\\') *c = '/';
        PathAppendW(beside, L"carrier-env.json");
        size_t n = 0;
        uint8_t *declared_env = read_file(beside, &n);
        if (declared_env) {
            wchar_t local_wide[MAX_PATH] = L"";
            GetEnvironmentVariableW(L"LOCALAPPDATA", local_wide, MAX_PATH);
            char *local = vw_utf8(local_wide);
            for (char *c = local; *c; c++) if (*c == '\\') *c = '/';
            vw_text text = {0};
            for (size_t i = 0; i < n;) {
                if (n - i >= 6 && !memcmp(declared_env + i, "{here}", 6)) { vw_add(&text, here); i += 6; }
                else if (n - i >= 14 && !memcmp(declared_env + i, "{localappdata}", 14)) { vw_add(&text, local); i += 14; }
                else vw_addn(&text, declared_env + i++, 1);
            }
            carrier_env = text.p;
            vw_json *parsed = vw_parse(carrier_env, strlen(carrier_env));
            const char *webview2 = parsed ? vw_member_string(parsed, "webview2Data") : NULL;
            if (webview2) profile_declared = vw_wide(webview2);
            vw_json_free(parsed);
            free(local);
            free(declared_env);
        }
        free(here);
    }
    if (!carrier_env) carrier_env = _strdup("{}");
    // The home folder with forward slashes, so the shell joins paths as it does on the Mac.
    carrier_home = environment_text(L"USERPROFILE");
    if (!carrier_home) carrier_home = _strdup("C:/");
    for (char *c = carrier_home; *c; c++) if (*c == '\\') *c = '/';
    if (FAILED(CoInitializeEx(NULL, COINIT_APARTMENTTHREADED))) fail("Could not initialize COM");
    HINSTANCE instance = GetModuleHandleW(NULL);
    WNDCLASSW kind = {0};
    kind.lpfnWndProc = window_procedure;
    kind.hInstance = instance;
    kind.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    kind.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(1));
    kind.lpszClassName = L"CarrierWindow";
    RegisterClassW(&kind);
    WNDCLASSW view_kind = {0};
    view_kind.lpfnWndProc = view_procedure;
    view_kind.hInstance = instance;
    view_kind.lpszClassName = L"CarrierView";
    RegisterClassW(&view_kind);
    // The shell's page lives in a window that is never shown.
    shell_window = CreateWindowExW(0, L"CarrierView", L"Carrier shell", WS_OVERLAPPED, 0, 0, 320, 240, NULL, NULL, instance, NULL);
    signal_event = CreateEventW(NULL, FALSE, FALSE, L"Local\\CarrierSignal");
    service_job = CreateJobObjectW(NULL, NULL);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {0};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(service_job, JobObjectExtendedLimitInformation, &limits, sizeof limits);
    vw_json *declared_env = vw_parse(carrier_env, strlen(carrier_env));
    const char *services_path = declared_env ? vw_member_string(declared_env, "services") : NULL;
    if (services_path) read_services(services_path);
    vw_json_free(declared_env);
    // The shell's page is never shown: its timers keep their pace.
    SetEnvironmentVariableW(L"WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS", L"--disable-background-timer-throttling");
    wchar_t *profile;
    char *declared = environment_text(L"CARRIER_WEBVIEW2_DATA");
    if (declared) { profile = vw_wide(declared); free(declared); }
    else if (profile_declared) profile = profile_declared;
    else {
        wchar_t local[MAX_PATH] = L"";
        GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
        profile = malloc((wcslen(local) + 32) * sizeof(wchar_t));
        swprintf(profile, wcslen(local) + 32, L"%s\\Carrier\\WebView2", local);
    }
    HRESULT started = CreateCoreWebView2EnvironmentWithOptions(NULL, profile, &options, &environment_handler);
    free(profile);
    if (FAILED(started)) fail("Could not start WebView2 (is the WebView2 Runtime installed?)");
    for (;;) {
        DWORD woke = MsgWaitForMultipleObjectsEx(1, &signal_event, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (woke == WAIT_OBJECT_0) to_shell("{\"t\":\"signal\"}");
        MSG message;
        while (PeekMessageW(&message, NULL, 0, 0, PM_REMOVE)) {
            if (message.message == WM_QUIT) { fflush(stdout); return (int)message.wParam; }
            // Keys pressed while a window, not a page, has focus.
            if ((message.message == WM_KEYDOWN || message.message == WM_SYSKEYDOWN) && press((UINT)message.wParam)) continue;
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }
}
