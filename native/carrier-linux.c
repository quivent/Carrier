// Carrier's native side on Linux: GTK 4 windows, WebKitGTK 6.0 views, the carrier: scheme and page messages, and the
// shell's own JavaScriptCore context, as CONTRACT.md names them. Everything with logic is the shell's JavaScript
// (shell/), unchanged from the Mac; this file only gives it the contract's primitives.
//
//   carrier [SHELL.js] [URL...]     (default: shell.js beside the program; URLs reach the shell's carrierOpenURL)
//   CARRIER_ENV   JSON the shell reads as carrierEnv
//   CARRIER_ID    the application id (default org.carrier.app): a second launch with URLs hands them to the
//                 running Carrier over the session bus, as macOS hands links to a running app
// SIGUSR1 calls the shell's carrierSignal(), as on the Mac.
//
// Build (GTK 4.14+, WebKitGTK 6.0 2.50+):
//   cc -O2 -Wall -o OUT/carrier native/carrier-linux.c $(pkg-config --cflags --libs webkitgtk-6.0 javascriptcoregtk-6.0) -ldl -lm
#include <gtk/gtk.h>
#include <webkit/webkit.h>
#include <jsc/jsc.h>
#include <glib-unix.h>
#include <sys/inotify.h>
#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// ---- State -----------------------------------------------------------------------------------------------------------

typedef struct {
    int id;
    GtkWidget *window, *menubar, *stack;
} Window;

typedef struct {
    int id;
    WebKitWebView *web;
    WebKitUserContentManager *content;
    Window *window;
    double top, height;
    gboolean docked;
    // The page's colours as its colour script last reported them (theme from its meta tag, base its background).
    gboolean has_theme, has_base;
    GdkRGBA theme, base;
    // A native slot: the library's stop() and canClose(), and the widgets it placed beside the view.
    void (*stop)(void);
    gboolean (*can_close)(void);
    GPtrArray *beside;
} View;

typedef struct {
    int id, fd;
    guint source;
    char *target, *watched;     // the path asked for; the folder whose events reach it
    gboolean folder;
    GHashTable *dirs;           // inotify watch descriptor -> the folder it watches
    JSCValue *callback;
} Watch;

static GtkApplication *app;
static JSCContext *js;
static char *shell_path;
static gboolean started;
static GHashTable *windows, *views, *watches;
static GPtrArray *accelerated;  // the detailed action names carrierMenu gave keys to
static GMenuModel *menu_model;       // the menu bar carrierMenu gave, shown at the top of every window
static int next_id;

static Window *find_window(int id) { return g_hash_table_lookup(windows, GINT_TO_POINTER(id)); }
static View *find_view(int id) { return g_hash_table_lookup(views, GINT_TO_POINTER(id)); }
static View *view_of(WebKitWebView *web) { return web ? g_object_get_data(G_OBJECT(web), "carrier-view") : NULL; }

// ---- The stack: a window's views, each placed by its frame ---------------------------------------------------------
// A frame is { top, height }: with a height the view is docked at that distance from the top and spans the width;
// without one it fills the window below top. Later children are in front.

#define CARRIER_TYPE_STACK (carrier_stack_get_type())
G_DECLARE_FINAL_TYPE(CarrierStack, carrier_stack, CARRIER, STACK, GtkWidget)
struct _CarrierStack { GtkWidget parent; };
G_DEFINE_FINAL_TYPE(CarrierStack, carrier_stack, GTK_TYPE_WIDGET)

static void stack_measure(GtkWidget *widget, GtkOrientation orientation, int for_size, int *minimum, int *natural,
                          int *minimum_baseline, int *natural_baseline) {
    *minimum = 0;
    *natural = orientation == GTK_ORIENTATION_HORIZONTAL ? 1200 : 800;
    *minimum_baseline = *natural_baseline = -1;
}

static void stack_allocate(GtkWidget *stack, int width, int height, int baseline) {
    for (GtkWidget *child = gtk_widget_get_first_child(stack); child; child = gtk_widget_get_next_sibling(child)) {
        if (!gtk_widget_should_layout(child)) continue;
        View *v = g_object_get_data(G_OBJECT(child), "carrier-view");
        if (!v) v = g_object_get_data(G_OBJECT(child), "carrier-beside");
        int top = v ? (int)lround(v->top) : 0;
        int h = v && v->docked ? (int)lround(v->height) : height - top;
        int minimum_width, minimum_height;
        gtk_widget_measure(child, GTK_ORIENTATION_HORIZONTAL, -1, &minimum_width, NULL, NULL, NULL);
        gtk_widget_measure(child, GTK_ORIENTATION_VERTICAL, width, &minimum_height, NULL, NULL, NULL);
        gtk_widget_size_allocate(child, &(GtkAllocation){ 0, top, MAX(width, minimum_width), MAX(MAX(h, 0), minimum_height) }, -1);
    }
}

static void stack_dispose(GObject *object) {
    GtkWidget *child;
    while ((child = gtk_widget_get_first_child(GTK_WIDGET(object)))) gtk_widget_unparent(child);
    G_OBJECT_CLASS(carrier_stack_parent_class)->dispose(object);
}

static void carrier_stack_class_init(CarrierStackClass *class) {
    GTK_WIDGET_CLASS(class)->measure = stack_measure;
    GTK_WIDGET_CLASS(class)->size_allocate = stack_allocate;
    G_OBJECT_CLASS(class)->dispose = stack_dispose;
}
static void carrier_stack_init(CarrierStack *stack) { gtk_widget_set_overflow(GTK_WIDGET(stack), GTK_OVERFLOW_HIDDEN); }

// ---- JavaScript values -----------------------------------------------------------------------------------------------

static JSCValue *undefined(void) { return jsc_value_new_undefined(js); }
static JSCValue *number(double value) { return jsc_value_new_number(js, value); }
static JSCValue *string(const char *text) { return jsc_value_new_string(js, text ? text : ""); }
static JSCValue *arg(GPtrArray *args, guint i) { return i < args->len ? args->pdata[i] : NULL; }
static int arg_int(GPtrArray *args, guint i) { JSCValue *v = arg(args, i); return v && jsc_value_is_number(v) ? jsc_value_to_int32(v) : 0; }
static char *arg_string(GPtrArray *args, guint i) { JSCValue *v = arg(args, i); return v && jsc_value_is_string(v) ? jsc_value_to_string(v) : NULL; }
static gboolean is_given(JSCValue *v) { return v && !jsc_value_is_undefined(v) && !jsc_value_is_null(v); }

static JSCValue *member(JSCValue *object, const char *name) {
    return object && jsc_value_is_object(object) ? jsc_value_object_get_property(object, name) : NULL;
}
static double member_number(JSCValue *object, const char *name, double fallback, gboolean *found) {
    JSCValue *m = member(object, name);
    gboolean ok = m && jsc_value_is_number(m);
    double value = ok ? jsc_value_to_double(m) : fallback;
    if (found) *found = ok;
    g_clear_object(&m);
    return value;
}
static char *member_string(JSCValue *object, const char *name) {
    JSCValue *m = member(object, name);
    char *value = m && jsc_value_is_string(m) ? jsc_value_to_string(m) : NULL;
    g_clear_object(&m);
    return value;
}

// Calls the shell's global `name` if it defines it (params are consumed); the result, or NULL when it has none.
static JSCValue *call_shell(const char *name, guint n, JSCValue **params) {
    JSCValue *function = jsc_context_get_value(js, name), *result = NULL;
    if (jsc_value_is_function(function)) result = jsc_value_function_callv(function, n, params);
    g_object_unref(function);
    for (guint i = 0; i < n; i++) g_object_unref(params[i]);
    return result;
}
#define SHELL(name, ...) call_shell(name, sizeof((JSCValue *[]){ __VA_ARGS__ }) / sizeof(JSCValue *), (JSCValue *[]){ __VA_ARGS__ })
static void tell_shell(JSCValue *result) { g_clear_object(&result); }

static void exception(JSCContext *context, JSCException *error, gpointer data) {
    char *report = jsc_exception_report(error);
    fprintf(stderr, "carrier: %s\n", report);
    fflush(stderr);
    g_free(report);
}

// A JSON string literal, for handing text to a page's script.
static void quote(GString *out, const char *text) {
    g_string_append_c(out, '"');
    for (const unsigned char *c = (const unsigned char *)text; *c; c++) {
        if (*c == '"' || *c == '\\') { g_string_append_c(out, '\\'); g_string_append_c(out, *c); }
        else if (*c == '\n') g_string_append(out, "\\n");
        else if (*c == '\r') g_string_append(out, "\\r");
        else if (*c == '\t') g_string_append(out, "\\t");
        else if (*c < 0x20) g_string_append_printf(out, "\\u%04x", *c);
        else g_string_append_c(out, *c);
    }
    g_string_append_c(out, '"');
}

// ---- carrier: requests, answered by the shell's carrierRequest in this process ----------------------------------------

typedef struct { WebKitURISchemeRequest *request; gboolean answered; } Asked;

static gboolean unref_value(gpointer value) { g_object_unref(value); return G_SOURCE_REMOVE; }
// A body handed to WebKit without a copy keeps its JavaScript value alive until WebKit lets go of the bytes; JSC
// values belong to the main thread, so letting go of it happens there.
static void release_value(gpointer value) { g_main_context_invoke(NULL, unref_value, value); }

static void answer(Asked *asked, JSCValue *result) {
    if (asked->answered) return;
    asked->answered = TRUE;
    int status = (int)member_number(result, "status", 200, NULL);
    SoupMessageHeaders *headers = soup_message_headers_new(SOUP_MESSAGE_HEADERS_RESPONSE);
    char *type = NULL;
    JSCValue *given = member(result, "headers");
    if (given && jsc_value_is_object(given)) {
        char **names = jsc_value_object_enumerate_properties(given);
        for (char **name = names; name && *name; name++) {
            JSCValue *value = jsc_value_object_get_property(given, *name);
            char *text = jsc_value_to_string(value);
            soup_message_headers_append(headers, *name, text);
            if (!g_ascii_strcasecmp(*name, "content-type")) { g_free(type); type = g_strdup(text); }
            g_free(text);
            g_object_unref(value);
        }
        g_strfreev(names);
    }
    g_clear_object(&given);
    GBytes *bytes;
    JSCValue *body = member(result, "body");
    if (!is_given(body)) bytes = g_bytes_new(NULL, 0);
    else if (jsc_value_is_typed_array(body) && jsc_value_typed_array_get_type(body) == JSC_TYPED_ARRAY_UINT8) {
        gsize length = 0;
        gpointer data = jsc_value_typed_array_get_data(body, &length);
        bytes = g_bytes_new_with_free_func(data, length, release_value, g_object_ref(body));
    } else {
        char *text = jsc_value_to_string(body);
        bytes = g_bytes_new_take(text, strlen(text));
    }
    g_clear_object(&body);
    GInputStream *stream = g_memory_input_stream_new_from_bytes(bytes);
    WebKitURISchemeResponse *response = webkit_uri_scheme_response_new(stream, (gint64)g_bytes_get_size(bytes));
    webkit_uri_scheme_response_set_status(response, status, NULL);
    if (type) webkit_uri_scheme_response_set_content_type(response, type);
    webkit_uri_scheme_response_set_http_headers(response, headers);
    webkit_uri_scheme_request_finish_with_response(asked->request, response);
    g_object_unref(response);
    g_object_unref(stream);
    g_bytes_unref(bytes);
    g_free(type);
}

static void asked_clear(gpointer data) { g_object_unref(((Asked *)data)->request); }
static void asked_release(gpointer data) { g_rc_box_release_full(data, asked_clear); }
static void fulfilled(JSCValue *value, gpointer data) { answer(data, value); }
static void rejected(JSCValue *error, gpointer data) {
    JSCValue *failure = jsc_value_new_object(js, NULL, NULL);
    char *message = error ? jsc_value_to_string(error) : NULL;
    JSCValue *status = number(500), *text = string(message ? message : "Error");
    g_free(message);
    jsc_value_object_set_property(failure, "status", status);
    jsc_value_object_set_property(failure, "body", text);
    answer(data, failure);
    g_object_unref(status);
    g_object_unref(text);
    g_object_unref(failure);
}

static void scheme_request(WebKitURISchemeRequest *request, gpointer data) {
    View *v = view_of(webkit_uri_scheme_request_get_web_view(request));
    JSCValue *input = jsc_value_new_object(js, NULL, NULL), *value;
    jsc_value_object_set_property(input, "view", value = number(v ? v->id : 0)); g_object_unref(value);
    const char *method = webkit_uri_scheme_request_get_http_method(request);
    jsc_value_object_set_property(input, "method", value = string(method ? method : "GET")); g_object_unref(value);
    jsc_value_object_set_property(input, "url", value = string(webkit_uri_scheme_request_get_uri(request))); g_object_unref(value);
    JSCValue *headers = jsc_value_new_object(js, NULL, NULL);
    SoupMessageHeaders *given = webkit_uri_scheme_request_get_http_headers(request);
    if (given) {
        SoupMessageHeadersIter iter;
        const char *name, *text;
        soup_message_headers_iter_init(&iter, given);
        while (soup_message_headers_iter_next(&iter, &name, &text)) {
            jsc_value_object_set_property(headers, name, value = string(text));
            g_object_unref(value);
        }
    }
    jsc_value_object_set_property(input, "headers", headers);
    g_object_unref(headers);
    // The body, when there is one, as text (as the Mac's handler gives it).
    GInputStream *stream = webkit_uri_scheme_request_get_http_body(request);
    GByteArray *body = g_byte_array_new();
    if (stream) {
        guint8 buffer[16384];
        gssize got;
        while ((got = g_input_stream_read(stream, buffer, sizeof buffer, NULL, NULL)) > 0) g_byte_array_append(body, buffer, (guint)got);
        g_object_unref(stream);
    }
    if (body->len) {
        GBytes *bytes = g_bytes_new(body->data, body->len);
        jsc_value_object_set_property(input, "body", value = jsc_value_new_string_from_bytes(js, bytes));
        g_object_unref(value);
        g_bytes_unref(bytes);
    } else {
        jsc_value_object_set_property(input, "body", value = undefined());
        g_object_unref(value);
    }
    g_byte_array_unref(body);

    Asked *asked = g_rc_box_new0(Asked);
    asked->request = g_object_ref(request);
    JSCValue *result = SHELL("carrierRequest", input);
    JSCValue *then = member(result, "then");
    if (then && jsc_value_is_function(then)) {
        JSCValue *ok = jsc_value_new_function(js, NULL, G_CALLBACK(fulfilled), g_rc_box_acquire(asked), asked_release,
                                              G_TYPE_NONE, 1, JSC_TYPE_VALUE);
        JSCValue *fail = jsc_value_new_function(js, NULL, G_CALLBACK(rejected), g_rc_box_acquire(asked), asked_release,
                                                G_TYPE_NONE, 1, JSC_TYPE_VALUE);
        JSCValue *params[] = { ok, fail };
        g_clear_object(&then);
        then = jsc_value_object_invoke_methodv(result, "then", 2, params);
        g_object_unref(ok);
        g_object_unref(fail);
    } else if (result) answer(asked, result);
    else {
        JSCValue *failure = jsc_value_new_object(js, NULL, NULL), *status = number(500);
        jsc_value_object_set_property(failure, "status", status);
        answer(asked, failure);
        g_object_unref(status);
        g_object_unref(failure);
    }
    g_clear_object(&then);
    g_clear_object(&result);
    asked_release(asked);
}

// ---- A page's colour: its theme colour composited over its background, as one 24-bit RGB -----------------------------
// WebKitGTK gives the theme colour (webkit_web_view_get_theme_color, notify::theme-color); it has no under-page
// background, so a script in Carrier's own script world (the page cannot see or spoof it) reports the page's
// background, and its theme-color meta tag for builds without the property.

static const char colour_script[] =
"(() => {\n"
"  const paint = new OffscreenCanvas(1, 1).getContext('2d', { willReadFrequently: true })\n"
"  const rgba = text => {\n"
"    if (!text) return null\n"
"    paint.clearRect(0, 0, 1, 1)\n"
"    paint.fillStyle = '#00000000'\n"
"    paint.fillStyle = text\n"
"    paint.fillRect(0, 0, 1, 1)\n"
"    const [r, g, b, a] = paint.getImageData(0, 0, 1, 1).data\n"
"    return a ? [r, g, b, a / 255] : null\n"
"  }\n"
"  const theme = () => {\n"
"    for (const meta of document.querySelectorAll('meta[name=\"theme-color\" i]')) {\n"
"      const media = meta.getAttribute('media')\n"
"      if (media && !matchMedia(media).matches) continue\n"
"      const colour = rgba(meta.getAttribute('content')?.trim())\n"
"      if (colour) return colour\n"
"    }\n"
"    return null\n"
"  }\n"
"  const base = () => {\n"
"    for (const element of [document.documentElement, document.body]) {\n"
"      const colour = element && rgba(getComputedStyle(element).backgroundColor)\n"
"      if (colour) return colour\n"
"    }\n"
"    return null\n"
"  }\n"
"  let last\n"
"  const report = () => {\n"
"    const text = [theme(), base()].map(colour => colour ? colour.join(' ') : '-').join('/')\n"
"    if (text === last) return\n"
"    last = text\n"
"    webkit.messageHandlers.carrierColor.postMessage(text)\n"
"  }\n"
"  const watch = () => {\n"
"    report()\n"
"    const observer = new MutationObserver(report)\n"
"    if (document.head) observer.observe(document.head, { subtree: true, childList: true, attributes: true,\n"
"      attributeFilter: ['name', 'content', 'media'] })\n"
"    for (const element of [document.documentElement, document.body])\n"
"      if (element) observer.observe(element, { attributes: true, attributeFilter: ['style', 'class'] })\n"
"    matchMedia('(prefers-color-scheme: dark)').addEventListener('change', report)\n"
"    document.addEventListener('load', report, true)\n"
"    addEventListener('load', report)\n"
"  }\n"
"  if (document.readyState === 'loading') addEventListener('DOMContentLoaded', watch, { once: true }); else watch()\n"
"})();\n";

static gboolean theme_property;   // this WebKitGTK has WebKitWebView:theme-color

static gboolean parse_colour(const char *text, GdkRGBA *colour) {
    double r, g, b, a;
    if (sscanf(text, "%lf %lf %lf %lf", &r, &g, &b, &a) != 4) return FALSE;
    *colour = (GdkRGBA){ (float)(r / 255), (float)(g / 255), (float)(b / 255), (float)a };
    return TRUE;
}

static void report_colour(View *v) {
    if (!v->has_base && !v->has_theme && !theme_property) return;   // nothing measured yet
    GdkRGBA base, theme;
    // Without a background of its own the page shows the view's (WebKit's under-page colour: white by default).
    if (v->has_base) base = v->base; else webkit_web_view_get_background_color(v->web, &base);
    gboolean has_theme = theme_property ? webkit_web_view_get_theme_color(v->web, &theme) : FALSE;
    if (!has_theme && v->has_theme) { theme = v->theme; has_theme = TRUE; }
    if (!has_theme) theme = base;
    float fg[] = { theme.red, theme.green, theme.blue }, bg[] = { base.red, base.green, base.blue };
    unsigned rgb = 0;
    for (int i = 0; i < 3; i++) {
        double component = fg[i] * theme.alpha + bg[i] * (1 - theme.alpha);
        rgb = (rgb << 8) | (unsigned)lround(255 * fmin(1, fmax(0, component)));
    }
    tell_shell(SHELL("carrierColored", number(v->id), number(rgb)));
}

static void colour_message(WebKitUserContentManager *content, JSCValue *message, View *v) {
    char *text = jsc_value_to_string(message), *slash = text ? strchr(text, '/') : NULL;
    if (slash) {
        *slash = 0;
        v->has_theme = parse_colour(text, &v->theme);
        v->has_base = parse_colour(slash + 1, &v->base);
        report_colour(v);
    }
    g_free(text);
}

static void theme_changed(WebKitWebView *web, GParamSpec *spec, View *v) { report_colour(v); }

// ---- The page's side: messages, address and title, windows it opens -----------------------------------------------

static void page_message(WebKitUserContentManager *content, JSCValue *message, View *v) {
    char *text = jsc_value_to_string(message);
    tell_shell(SHELL("carrierMessage", number(v->id), string(text)));
    g_free(text);
}

static void navigated(WebKitWebView *web, GParamSpec *spec, View *v) {
    tell_shell(SHELL("carrierNavigated", number(v->id), string(webkit_web_view_get_uri(web)), string(webkit_web_view_get_title(web))));
}

// A view's own page that did not load: carrierFailed(viewId, url, status, reason). Its server answered 400 or more, or
// nothing answered (unreachable; insecure for a certificate fault; failed). A load the page cancelled is not one.
static gboolean load_failed(WebKitWebView *web, WebKitLoadEvent event, const char *uri, GError *error, View *v) {
    if (g_error_matches(error, WEBKIT_NETWORK_ERROR, WEBKIT_NETWORK_ERROR_CANCELLED) ||
        g_error_matches(error, WEBKIT_POLICY_ERROR, WEBKIT_POLICY_ERROR_FRAME_LOAD_INTERRUPTED_BY_POLICY_CHANGE)) return FALSE;
    const char *reason = error && (error->domain == G_RESOLVER_ERROR || error->domain == G_IO_ERROR) ? "unreachable" : "failed";
    tell_shell(SHELL("carrierFailed", number(v->id), string(uri), number(0), string(reason)));
    return FALSE;
}
static gboolean load_failed_tls(WebKitWebView *web, const char *uri, GTlsCertificate *certificate, GTlsCertificateFlags errors, View *v) {
    tell_shell(SHELL("carrierFailed", number(v->id), string(uri), number(0), string("insecure")));
    return FALSE;
}
static gboolean decide_policy(WebKitWebView *web, WebKitPolicyDecision *decision, WebKitPolicyDecisionType type, View *v) {
    if (type != WEBKIT_POLICY_DECISION_TYPE_RESPONSE) return FALSE;
    WebKitResponsePolicyDecision *answer = WEBKIT_RESPONSE_POLICY_DECISION(decision);
    WebKitURIResponse *response = webkit_response_policy_decision_get_response(answer);
    guint status = response ? webkit_uri_response_get_status_code(response) : 0;
    if (status >= 400 && webkit_response_policy_decision_is_main_frame_main_resource(answer))
        tell_shell(SHELL("carrierFailed", number(v->id), string(webkit_uri_response_get_uri(response)), number(status), string("answered")));
    return FALSE;   // the engine decides as it would have
}

// A page opening a window (target=_blank, window.open) gets a tab instead: carrierPopup(viewId, url).
static GtkWidget *popup(WebKitWebView *web, WebKitNavigationAction *action, View *v) {
    WebKitURIRequest *request = webkit_navigation_action_get_request(action);
    const char *url = request ? webkit_uri_request_get_uri(request) : NULL;
    if (url && *url) tell_shell(SHELL("carrierPopup", number(v->id), string(url)));
    return NULL;
}

// ---- The page's dialogs and file picker: GTK's own, modal to the window ---------------------------------------------

typedef struct { WebKitScriptDialog *dialog; GtkWidget *window, *entry; } Dialog;

static void dialog_answer(Dialog *d, gboolean ok) {
    WebKitScriptDialogType type = webkit_script_dialog_get_dialog_type(d->dialog);
    if (type == WEBKIT_SCRIPT_DIALOG_PROMPT && ok) webkit_script_dialog_prompt_set_text(d->dialog, gtk_editable_get_text(GTK_EDITABLE(d->entry)));
    else if (type == WEBKIT_SCRIPT_DIALOG_CONFIRM || type == WEBKIT_SCRIPT_DIALOG_BEFORE_UNLOAD_CONFIRM)
        webkit_script_dialog_confirm_set_confirmed(d->dialog, ok);
    webkit_script_dialog_close(d->dialog);
    webkit_script_dialog_unref(d->dialog);
    GtkWidget *window = d->window;
    g_free(d);
    g_object_set_data(G_OBJECT(window), "carrier-dialog", NULL);
    gtk_window_destroy(GTK_WINDOW(window));
}
static void dialog_ok(GtkWidget *widget, Dialog *d) { dialog_answer(d, TRUE); }
static void dialog_cancel(GtkWidget *widget, Dialog *d) { dialog_answer(d, FALSE); }
static gboolean dialog_escape(GtkWidget *window, GVariant *args, gpointer data) { dialog_answer(data, FALSE); return TRUE; }
static gboolean dialog_closed(GtkWindow *window, gpointer data) {
    Dialog *d = g_object_get_data(G_OBJECT(window), "carrier-dialog");
    if (d) { dialog_answer(d, FALSE); return TRUE; }
    return FALSE;
}

static gboolean script_dialog(WebKitWebView *web, WebKitScriptDialog *dialog, View *v) {
    WebKitScriptDialogType type = webkit_script_dialog_get_dialog_type(dialog);
    Dialog *d = g_new0(Dialog, 1);
    d->dialog = webkit_script_dialog_ref(dialog);
    // Titled by the page's host, as the Mac's sheet is.
    GUri *uri = g_uri_parse(webkit_web_view_get_uri(web) ? webkit_web_view_get_uri(web) : "", G_URI_FLAGS_NONE, NULL);
    const char *host = uri && g_uri_get_host(uri) ? g_uri_get_host(uri) : "";
    d->window = gtk_window_new();
    gtk_window_set_title(GTK_WINDOW(d->window), host);
    gtk_window_set_transient_for(GTK_WINDOW(d->window), GTK_WINDOW(gtk_widget_get_root(GTK_WIDGET(web))));
    gtk_window_set_modal(GTK_WINDOW(d->window), TRUE);
    gtk_window_set_resizable(GTK_WINDOW(d->window), FALSE);
    gtk_window_set_default_size(GTK_WINDOW(d->window), 380, -1);
    g_object_set_data(G_OBJECT(d->window), "carrier-dialog", d);
    g_signal_connect(d->window, "close-request", G_CALLBACK(dialog_closed), NULL);
    GtkEventController *keys = gtk_shortcut_controller_new();   // Escape cancels, as on the Mac
    gtk_shortcut_controller_add_shortcut(GTK_SHORTCUT_CONTROLLER(keys), gtk_shortcut_new(gtk_keyval_trigger_new(GDK_KEY_Escape, 0),
        gtk_callback_action_new(dialog_escape, d, NULL)));
    gtk_widget_add_controller(d->window, keys);
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_widget_set_margin_top(box, 18); gtk_widget_set_margin_bottom(box, 18);
    gtk_widget_set_margin_start(box, 18); gtk_widget_set_margin_end(box, 18);
    GtkWidget *title = gtk_label_new(host);
    gtk_widget_add_css_class(title, "title-4");
    gtk_label_set_xalign(GTK_LABEL(title), 0);
    if (*host) gtk_box_append(GTK_BOX(box), title);
    GtkWidget *text = gtk_label_new(webkit_script_dialog_get_message(dialog));
    gtk_label_set_wrap(GTK_LABEL(text), TRUE);
    gtk_label_set_xalign(GTK_LABEL(text), 0);
    gtk_label_set_max_width_chars(GTK_LABEL(text), 60);
    gtk_box_append(GTK_BOX(box), text);
    if (type == WEBKIT_SCRIPT_DIALOG_PROMPT) {
        d->entry = gtk_entry_new();
        gtk_editable_set_text(GTK_EDITABLE(d->entry), webkit_script_dialog_prompt_get_default_text(dialog));
        g_signal_connect(d->entry, "activate", G_CALLBACK(dialog_ok), d);
        gtk_box_append(GTK_BOX(box), d->entry);
    }
    GtkWidget *buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_halign(buttons, GTK_ALIGN_END);
    if (type != WEBKIT_SCRIPT_DIALOG_ALERT) {
        GtkWidget *cancel = gtk_button_new_with_label("Cancel");
        g_signal_connect(cancel, "clicked", G_CALLBACK(dialog_cancel), d);
        gtk_box_append(GTK_BOX(buttons), cancel);
    }
    GtkWidget *ok = gtk_button_new_with_label("OK");
    gtk_widget_add_css_class(ok, "suggested-action");
    g_signal_connect(ok, "clicked", G_CALLBACK(dialog_ok), d);
    gtk_box_append(GTK_BOX(buttons), ok);
    gtk_box_append(GTK_BOX(box), buttons);
    gtk_window_set_child(GTK_WINDOW(d->window), box);
    gtk_window_set_default_widget(GTK_WINDOW(d->window), ok);
    gtk_window_present(GTK_WINDOW(d->window));
    if (d->entry) gtk_widget_grab_focus(d->entry); else gtk_widget_grab_focus(ok);
    if (uri) g_uri_unref(uri);
    return TRUE;
}

static void chosen(GObject *source, GAsyncResult *result, gpointer data) {
    WebKitFileChooserRequest *request = data;
    GPtrArray *paths = g_ptr_array_new_with_free_func(g_free);
    if (webkit_file_chooser_request_get_select_multiple(request)) {
        GListModel *files = gtk_file_dialog_open_multiple_finish(GTK_FILE_DIALOG(source), result, NULL);
        for (guint i = 0; files && i < g_list_model_get_n_items(files); i++) {
            GFile *file = g_list_model_get_item(files, i);
            char *path = g_file_get_path(file);
            if (path) g_ptr_array_add(paths, path);
            g_object_unref(file);
        }
        g_clear_object(&files);
    } else {
        GFile *file = gtk_file_dialog_open_finish(GTK_FILE_DIALOG(source), result, NULL);
        char *path = file ? g_file_get_path(file) : NULL;
        if (path) g_ptr_array_add(paths, path);
        g_clear_object(&file);
    }
    if (paths->len) {
        g_ptr_array_add(paths, NULL);
        webkit_file_chooser_request_select_files(request, (const char *const *)paths->pdata);
    } else webkit_file_chooser_request_cancel(request);
    g_ptr_array_unref(paths);
    g_object_unref(request);
    g_object_unref(source);
}

static gboolean choose_files(WebKitWebView *web, WebKitFileChooserRequest *request, View *v) {
    GtkFileDialog *dialog = gtk_file_dialog_new();
    gtk_file_dialog_set_modal(dialog, TRUE);
    GtkFileFilter *filter = webkit_file_chooser_request_get_mime_types_filter(request);
    if (filter) gtk_file_dialog_set_default_filter(dialog, filter);
    GtkWindow *parent = GTK_WINDOW(gtk_widget_get_root(GTK_WIDGET(web)));
    g_object_ref(request);
    if (webkit_file_chooser_request_get_select_multiple(request)) gtk_file_dialog_open_multiple(dialog, parent, NULL, chosen, request);
    else gtk_file_dialog_open(dialog, parent, NULL, chosen, request);
    return TRUE;
}

// ---- Quitting asks the shell first (carrierQuitting): a native slot may have unsaved work to ask about -------------------

static gboolean may_quit(void) {
    JSCValue *answer = SHELL("carrierQuitting");
    gboolean yes = !answer || jsc_value_to_boolean(answer);
    g_clear_object(&answer);
    return yes;
}
static void quit_asked(void) { if (may_quit()) g_application_quit(G_APPLICATION(app)); }

static void close_view(View *v);

// The last window closing quits Carrier (as on the Mac), when the shell agrees; another window just closes.
static gboolean window_closing(GtkWindow *gtk, Window *w) {
    if (g_hash_table_size(windows) <= 1) {
        if (may_quit()) g_application_quit(G_APPLICATION(app));
        return TRUE;
    }
    GHashTableIter iter;
    gpointer key, value;
    GPtrArray *closing = g_ptr_array_new();
    g_hash_table_iter_init(&iter, views);
    while (g_hash_table_iter_next(&iter, &key, &value)) if (((View *)value)->window == w) g_ptr_array_add(closing, value);
    for (guint i = 0; i < closing->len; i++) close_view(closing->pdata[i]);
    g_ptr_array_unref(closing);
    g_hash_table_remove(windows, GINT_TO_POINTER(w->id));
    return FALSE;
}

// ---- Primitives ----------------------------------------------------------------------------------------------------------

static JSCValue *p_log(GPtrArray *args, gpointer data) {
    char *text = arg(args, 0) ? jsc_value_to_string(arg(args, 0)) : g_strdup("undefined");
    fprintf(stdout, "%s\n", text);
    fflush(stdout);
    g_free(text);
    return undefined();
}

static JSCValue *p_quit(GPtrArray *args, gpointer data) { exit(arg_int(args, 0)); }

// A file's bytes, handed to JavaScript without a copy: the file is mapped (privately, so a write in JavaScript stays
// in this process) and the mapping let go when JavaScript drops the array.
static JSCValue *p_read(GPtrArray *args, gpointer data) {
    char *path = arg_string(args, 0);
    GMappedFile *mapped = path ? g_mapped_file_new(path, TRUE, NULL) : NULL;
    g_free(path);
    if (!mapped) return undefined();
    gsize length = g_mapped_file_get_length(mapped);
    if (!length) { g_mapped_file_unref(mapped); return jsc_value_new_typed_array(js, JSC_TYPED_ARRAY_UINT8, 0); }
    JSCValue *buffer = jsc_value_new_array_buffer(js, g_mapped_file_get_contents(mapped), length,
                                                  (GDestroyNotify)g_mapped_file_unref, mapped);
    JSCValue *array = jsc_value_new_typed_array_with_buffer(buffer, JSC_TYPED_ARRAY_UINT8, 0, -1);
    g_object_unref(buffer);
    return array;
}

static JSCValue *p_read_text(GPtrArray *args, gpointer data) {
    char *path = arg_string(args, 0), *text = NULL;
    gsize length = 0;
    gboolean ok = path && g_file_get_contents(path, &text, &length, NULL) && g_utf8_validate(text, (gssize)length, NULL);
    g_free(path);
    if (!ok) { g_free(text); return undefined(); }
    GBytes *bytes = g_bytes_new_take(text, length);
    JSCValue *value = jsc_value_new_string_from_bytes(js, bytes);
    g_bytes_unref(bytes);
    return value;
}

static JSCValue *p_window(GPtrArray *args, gpointer data) {
    JSCValue *options = arg(args, 0);
    char *title = member_string(options, "title");
    Window *w = g_new0(Window, 1);
    w->id = ++next_id;
    w->window = gtk_application_window_new(app);
    gtk_window_set_title(GTK_WINDOW(w->window), title ? title : "Carrier");
    gtk_window_set_default_size(GTK_WINDOW(w->window), (int)member_number(options, "width", 1200, NULL),
                                (int)member_number(options, "height", 800, NULL));
    // The menu bar is the window's own (GtkPopoverMenuBar over the application's menu model), so it follows every
    // carrierMenu; the views are below it.
    gtk_application_window_set_show_menubar(GTK_APPLICATION_WINDOW(w->window), FALSE);
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    w->menubar = gtk_popover_menu_bar_new_from_model(menu_model);
    gtk_widget_set_visible(w->menubar, menu_model != NULL);
    gtk_box_append(GTK_BOX(box), w->menubar);
    w->stack = g_object_new(CARRIER_TYPE_STACK, NULL);
    gtk_widget_set_vexpand(w->stack, TRUE);
    gtk_box_append(GTK_BOX(box), w->stack);
    gtk_window_set_child(GTK_WINDOW(w->window), box);
    g_signal_connect(w->window, "close-request", G_CALLBACK(window_closing), w);
    g_hash_table_insert(windows, GINT_TO_POINTER(w->id), w);
    gtk_window_present(GTK_WINDOW(w->window));
    g_free(title);
    return number(w->id);
}

static void set_frame(View *v, JSCValue *frame) {
    v->top = member_number(frame, "top", 0, NULL);
    v->height = member_number(frame, "height", 0, &v->docked);
}

static WebKitSettings *page_settings(void) {
    WebKitSettings *settings = webkit_settings_new();
    webkit_settings_set_enable_developer_extras(settings, TRUE);
    // As WKWebView on macOS: a page's window.open is answered (it becomes a tab), not blocked.
    webkit_settings_set_javascript_can_open_windows_automatically(settings, TRUE);
    // Every page gets WebGPU (navigator.gpu) where this WebKitGTK has it: its feature switch ("WebGPU" here,
    // "WebGPUEnabled" in macOS's WebKit), as on the Mac.
    WebKitFeatureList *features = webkit_settings_get_all_features();
    for (gsize i = 0; i < webkit_feature_list_get_length(features); i++) {
        WebKitFeature *feature = webkit_feature_list_get(features, i);
        const char *name = webkit_feature_get_identifier(feature);
        if (!g_strcmp0(name, "WebGPU") || !g_strcmp0(name, "WebGPUEnabled")) webkit_settings_set_feature_enabled(settings, feature, TRUE);
    }
    webkit_feature_list_unref(features);
    return settings;
}

static JSCValue *p_view(GPtrArray *args, gpointer data) {
    Window *w = find_window(arg_int(args, 0));
    char *url = arg_string(args, 1);
    if (!w || !url) { g_free(url); return undefined(); }
    View *v = g_new0(View, 1);
    v->id = ++next_id;
    v->window = w;
    set_frame(v, arg(args, 2));
    v->content = webkit_user_content_manager_new();
    webkit_user_content_manager_register_script_message_handler(v->content, "carrier", NULL);
    webkit_user_content_manager_register_script_message_handler(v->content, "carrierColor", "carrier");
    g_signal_connect(v->content, "script-message-received::carrier", G_CALLBACK(page_message), v);
    g_signal_connect(v->content, "script-message-received::carrierColor", G_CALLBACK(colour_message), v);
    // The page's side of the contract: window.carrier.post(message) and 'carrier' events. Pages never name WebKit.
    GString *script = g_string_new(NULL);
    g_string_printf(script, "window.carrierView=%d;window.carrier=Object.freeze({view:%d,"
        "post:message=>window.webkit.messageHandlers.carrier.postMessage(String(message))});", v->id, v->id);
    // A page may be given a script of the shell's at document start (pages get their bridge this way).
    char *extra = member_string(arg(args, 3), "script");
    if (extra) g_string_append(script, extra);
    g_free(extra);
    WebKitUserScript *user = webkit_user_script_new(script->str, WEBKIT_USER_CONTENT_INJECT_TOP_FRAME,
                                                    WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, NULL, NULL);
    webkit_user_content_manager_add_script(v->content, user);
    webkit_user_script_unref(user);
    g_string_free(script, TRUE);
    user = webkit_user_script_new_for_world(colour_script, WEBKIT_USER_CONTENT_INJECT_TOP_FRAME,
                                            WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, "carrier", NULL, NULL);
    webkit_user_content_manager_add_script(v->content, user);
    webkit_user_script_unref(user);
    WebKitSettings *settings = page_settings();
    v->web = g_object_new(WEBKIT_TYPE_WEB_VIEW, "user-content-manager", v->content, "settings", settings, NULL);
    g_object_unref(settings);
    g_object_set_data(G_OBJECT(v->web), "carrier-view", v);
    g_signal_connect(v->web, "notify::uri", G_CALLBACK(navigated), v);
    g_signal_connect(v->web, "notify::title", G_CALLBACK(navigated), v);
    g_signal_connect(v->web, "load-failed", G_CALLBACK(load_failed), v);
    g_signal_connect(v->web, "load-failed-with-tls-errors", G_CALLBACK(load_failed_tls), v);
    g_signal_connect(v->web, "decide-policy", G_CALLBACK(decide_policy), v);
    if (theme_property) g_signal_connect(v->web, "notify::theme-color", G_CALLBACK(theme_changed), v);
    g_signal_connect(v->web, "create", G_CALLBACK(popup), v);
    g_signal_connect(v->web, "script-dialog", G_CALLBACK(script_dialog), v);
    g_signal_connect(v->web, "run-file-chooser", G_CALLBACK(choose_files), v);
    gtk_widget_set_parent(GTK_WIDGET(v->web), w->stack);
    g_hash_table_insert(views, GINT_TO_POINTER(v->id), v);
    webkit_web_view_load_uri(v->web, url);
    g_free(url);
    return number(v->id);
}

static JSCValue *p_load(GPtrArray *args, gpointer data) {
    View *v = find_view(arg_int(args, 0));
    char *url = arg_string(args, 1);
    if (v && url) webkit_web_view_load_uri(v->web, url);
    g_free(url);
    return undefined();
}

static JSCValue *p_frame(GPtrArray *args, gpointer data) {
    View *v = find_view(arg_int(args, 0));
    if (!v) return undefined();
    set_frame(v, arg(args, 1));
    gtk_widget_queue_allocate(v->window->stack);
    return undefined();
}

static JSCValue *p_show(GPtrArray *args, gpointer data) {
    View *v = find_view(arg_int(args, 0));
    gboolean shown = arg(args, 1) && jsc_value_to_boolean(arg(args, 1));
    if (!v) return undefined();
    gtk_widget_set_visible(GTK_WIDGET(v->web), shown);
    for (guint i = 0; v->beside && i < v->beside->len; i++) gtk_widget_set_visible(v->beside->pdata[i], shown);
    return undefined();
}

static JSCValue *p_front(GPtrArray *args, gpointer data) {
    View *v = find_view(arg_int(args, 0));
    if (!v) return undefined();
    gtk_widget_insert_before(GTK_WIDGET(v->web), v->window->stack, NULL);
    for (guint i = 0; v->beside && i < v->beside->len; i++)
        if (gtk_widget_get_parent(v->beside->pdata[i]) == v->window->stack) gtk_widget_insert_before(v->beside->pdata[i], v->window->stack, NULL);
    gtk_widget_grab_focus(GTK_WIDGET(v->web));
    return undefined();
}

static void close_view(View *v) {
    // A native slot's library is told first, so it can let go of its view and stop its work.
    if (v->stop) v->stop();
    g_signal_handlers_disconnect_by_data(v->web, v);
    g_signal_handlers_disconnect_by_data(v->content, v);
    g_object_set_data(G_OBJECT(v->web), "carrier-view", NULL);
    g_hash_table_remove(views, GINT_TO_POINTER(v->id));
    if (gtk_widget_get_parent(GTK_WIDGET(v->web))) gtk_widget_unparent(GTK_WIDGET(v->web));
    g_object_unref(v->content);
    if (v->beside) g_ptr_array_unref(v->beside);
    g_free(v);
}

static JSCValue *p_close(GPtrArray *args, gpointer data) {
    View *v = find_view(arg_int(args, 0));
    if (v) close_view(v);
    return undefined();
}

static JSCValue *p_go(GPtrArray *args, gpointer data) {
    View *v = find_view(arg_int(args, 0));
    char *where = arg_string(args, 1);
    if (v && where) {
        if (!strcmp(where, "back")) webkit_web_view_go_back(v->web);
        else if (!strcmp(where, "forward")) webkit_web_view_go_forward(v->web);
        else if (!strcmp(where, "reload")) webkit_web_view_reload(v->web);
        else if (!strcmp(where, "reloadFromOrigin")) webkit_web_view_reload_bypass_cache(v->web);
    }
    g_free(where);
    return undefined();
}

static JSCValue *p_maximize(GPtrArray *args, gpointer data) {
    Window *w = find_window(arg_int(args, 0));
    if (w) {
        if (gtk_window_is_maximized(GTK_WINDOW(w->window))) gtk_window_unmaximize(GTK_WINDOW(w->window));
        else gtk_window_maximize(GTK_WINDOW(w->window));
    }
    return undefined();
}

static JSCValue *p_send(GPtrArray *args, gpointer data) {
    View *v = find_view(arg_int(args, 0));
    char *message = arg(args, 1) ? jsc_value_to_string(arg(args, 1)) : NULL;
    if (v && message) {
        GString *script = g_string_new("window.dispatchEvent(new MessageEvent('carrier',{data:");
        quote(script, message);
        g_string_append(script, "}))");
        webkit_web_view_evaluate_javascript(v->web, script->str, (gssize)script->len, NULL, NULL, NULL, NULL, NULL);
        g_string_free(script, TRUE);
    }
    g_free(message);
    return undefined();
}

// A native slot: a library's own widget placed with a view. The library exports
// attach(GtkWidget *view) (it places its widget in the view's parent, beside the page), stop(), and optionally
// canClose() -> bool. A library this system cannot load is not attached: the answer is false.
static JSCValue *p_native(GPtrArray *args, gpointer data) {
    View *v = find_view(arg_int(args, 0));
    JSCValue *spec = arg(args, 1);
    char *library = member_string(spec, "library"), *attach_name = member_string(spec, "attach");
    char *stop_name = member_string(spec, "stop"), *close_name = member_string(spec, "canClose");
    gboolean attached = FALSE;
    void *handle = v && library && attach_name ? dlopen(library, RTLD_NOW | RTLD_LOCAL) : NULL;
    if (v && library && !handle) fprintf(stderr, "carrier: %s\n", dlerror());
    void (*attach)(GtkWidget *) = handle ? (void (*)(GtkWidget *))dlsym(handle, attach_name) : NULL;
    if (handle && !attach) fprintf(stderr, "carrier: %s has no %s\n", library, attach_name);
    if (attach) {
        GtkWidget *stack = v->window->stack;
        GPtrArray *before = g_ptr_array_new();
        for (GtkWidget *child = gtk_widget_get_first_child(stack); child; child = gtk_widget_get_next_sibling(child)) g_ptr_array_add(before, child);
        attach(GTK_WIDGET(v->web));
        // Widgets it placed beside the page stay with it: shown, hidden, brought front and captured with it.
        v->beside = g_ptr_array_new_with_free_func(g_object_unref);
        for (GtkWidget *child = gtk_widget_get_first_child(stack); child; child = gtk_widget_get_next_sibling(child))
            if (!g_ptr_array_find(before, child, NULL)) {
                g_object_set_data(G_OBJECT(child), "carrier-beside", v);
                g_ptr_array_add(v->beside, g_object_ref(child));
            }
        g_ptr_array_unref(before);
        v->stop = stop_name ? (void (*)(void))dlsym(handle, stop_name) : NULL;
        v->can_close = close_name ? (gboolean (*)(void))dlsym(handle, close_name) : NULL;
        attached = TRUE;
    }
    g_free(library); g_free(attach_name); g_free(stop_name); g_free(close_name);
    return jsc_value_new_boolean(js, attached);
}

static JSCValue *p_can_close(GPtrArray *args, gpointer data) {
    View *v = find_view(arg_int(args, 0));
    return jsc_value_new_boolean(js, v && v->can_close ? v->can_close() : TRUE);
}

// ---- carrierCookie(url, name, value, { httpOnly, secure, sameSite }) ---------------------------------------------------
// A cookie every view sends, in the network session they share: host-only for the url's host, path /, a year. Secure
// unless told otherwise; WebKit stores it as its network process answers (a failure is reported on standard error).

static void cookie_added(GObject *source, GAsyncResult *result, gpointer name) {
    GError *error = NULL;
    if (!webkit_cookie_manager_add_cookie_finish(WEBKIT_COOKIE_MANAGER(source), result, &error)) {
        fprintf(stderr, "carrier: cookie %s: %s\n", (char *)name, error->message);
        g_error_free(error);
    }
    g_free(name);
}

static JSCValue *p_cookie(GPtrArray *args, gpointer data) {
    char *url = arg_string(args, 0), *name = arg_string(args, 1), *value = arg_string(args, 2);
    JSCValue *options = arg(args, 3);
    GUri *uri = url ? g_uri_parse(url, G_URI_FLAGS_NONE, NULL) : NULL;
    const char *host = uri ? g_uri_get_host(uri) : NULL;
    gboolean ok = host && *host && name && *name && value;
    if (ok) {
        SoupCookie *cookie = soup_cookie_new(name, value, host, "/", SOUP_COOKIE_MAX_AGE_ONE_YEAR);
        JSCValue *flag = member(options, "httpOnly");
        soup_cookie_set_http_only(cookie, flag && jsc_value_is_boolean(flag) && jsc_value_to_boolean(flag));
        g_clear_object(&flag);
        flag = member(options, "secure");
        soup_cookie_set_secure(cookie, !(flag && jsc_value_is_boolean(flag)) || jsc_value_to_boolean(flag));
        g_clear_object(&flag);
        char *same = member_string(options, "sameSite");
        if (same) soup_cookie_set_same_site_policy(cookie, !g_ascii_strcasecmp(same, "none") ? SOUP_SAME_SITE_POLICY_NONE
            : !g_ascii_strcasecmp(same, "strict") ? SOUP_SAME_SITE_POLICY_STRICT : SOUP_SAME_SITE_POLICY_LAX);
        g_free(same);
        webkit_cookie_manager_add_cookie(webkit_network_session_get_cookie_manager(webkit_network_session_get_default()),
                                         cookie, NULL, cookie_added, g_strdup(name));
        soup_cookie_free(cookie);
    }
    if (uri) g_uri_unref(uri);
    g_free(url); g_free(name); g_free(value);
    return jsc_value_new_boolean(js, ok);
}

// ---- carrierCapture: the window as a PNG, each visible view's snapshot drawn at its place ---------------------------

typedef struct { int pending; cairo_surface_t *whole; char *path; GPtrArray *pieces; } Capture;
typedef struct { Capture *capture; graphene_rect_t at; GdkTexture *texture; } Piece;

static void draw_texture(cairo_t *cr, GdkTexture *texture, graphene_rect_t at) {
    int width = gdk_texture_get_width(texture), height = gdk_texture_get_height(texture);
    cairo_surface_t *image = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
    cairo_surface_flush(image);
    gdk_texture_download(texture, cairo_image_surface_get_data(image), (gsize)cairo_image_surface_get_stride(image));
    cairo_surface_mark_dirty(image);
    cairo_save(cr);
    cairo_rectangle(cr, at.origin.x, at.origin.y, at.size.width, at.size.height);
    cairo_clip(cr);
    cairo_translate(cr, at.origin.x, at.origin.y);
    cairo_scale(cr, at.size.width / width, at.size.height / height);
    cairo_set_source_surface(cr, image, 0, 0);
    cairo_paint(cr);
    cairo_restore(cr);
    cairo_surface_destroy(image);
}

static void capture_finish(Capture *capture) {
    cairo_t *cr = cairo_create(capture->whole);
    for (guint i = 0; i < capture->pieces->len; i++) {
        Piece *piece = capture->pieces->pdata[i];
        if (piece->texture) { draw_texture(cr, piece->texture, piece->at); g_object_unref(piece->texture); }
        g_free(piece);
    }
    cairo_destroy(cr);
    cairo_surface_write_to_png(capture->whole, capture->path);
    cairo_surface_destroy(capture->whole);
    g_ptr_array_unref(capture->pieces);
    g_free(capture->path);
    g_free(capture);
}

static void snapshot_done(GObject *source, GAsyncResult *result, gpointer data) {
    Piece *piece = data;
    piece->texture = webkit_web_view_get_snapshot_finish(WEBKIT_WEB_VIEW(source), result, NULL);
    if (--piece->capture->pending == 0) capture_finish(piece->capture);
}

static JSCValue *p_capture(GPtrArray *args, gpointer data) {
    Window *w = find_window(arg_int(args, 0));
    char *path = arg_string(args, 1);
    if (!w || !path) { g_free(path); return undefined(); }
    Capture *capture = g_new0(Capture, 1);
    capture->path = path;
    capture->pieces = g_ptr_array_new();
    int width = gtk_widget_get_width(w->stack), height = gtk_widget_get_height(w->stack);
    capture->whole = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, MAX(width, 1), MAX(height, 1));
    cairo_t *cr = cairo_create(capture->whole);
    cairo_set_source_rgb(cr, 1, 1, 1);
    cairo_paint(cr);
    cairo_destroy(cr);
    capture->pending = 1;
    for (GtkWidget *child = gtk_widget_get_first_child(w->stack); child; child = gtk_widget_get_next_sibling(child)) {
        if (!gtk_widget_get_visible(child)) continue;
        Piece *piece = g_new0(Piece, 1);
        piece->capture = capture;
        if (!gtk_widget_compute_bounds(child, w->stack, &piece->at)) { g_free(piece); continue; }
        g_ptr_array_add(capture->pieces, piece);
        if (WEBKIT_IS_WEB_VIEW(child)) {
            capture->pending++;
            webkit_web_view_get_snapshot(WEBKIT_WEB_VIEW(child), WEBKIT_SNAPSHOT_REGION_VISIBLE, WEBKIT_SNAPSHOT_OPTIONS_NONE,
                                         NULL, snapshot_done, piece);
        } else {
            // A native slot's own widget, drawn by GTK's renderer as it appears.
            GdkPaintable *paintable = gtk_widget_paintable_new(child);
            GtkSnapshot *snapshot = gtk_snapshot_new();
            gdk_paintable_snapshot(paintable, snapshot, piece->at.size.width, piece->at.size.height);
            GskRenderNode *node = gtk_snapshot_free_to_node(snapshot);
            GskRenderer *renderer = gtk_native_get_renderer(gtk_widget_get_native(child));
            if (node && renderer)
                piece->texture = gsk_renderer_render_texture(renderer, node, &GRAPHENE_RECT_INIT(0, 0, piece->at.size.width, piece->at.size.height));
            if (node) gsk_render_node_unref(node);
            g_object_unref(paintable);
        }
    }
    if (--capture->pending == 0) capture_finish(capture);
    return undefined();
}

// ---- carrierWatch: inotify, read on the main loop as the kernel reports changes --------------------------------------
// A file is watched through its folder (so it may be created, replaced or renamed into place); a folder and every
// folder under it. A folder that does not exist yet is waited for through its nearest existing parent. Nothing is
// checked on a clock: the kernel says when something changed. Each watch has its own inotify descriptor, so two
// watches of one folder never share (or remove) each other's kernel watch.

#define CONTENT_EVENTS (IN_MODIFY | IN_ATTRIB | IN_CLOSE_WRITE | IN_MOVED_FROM | IN_MOVED_TO | IN_CREATE | IN_DELETE | \
                        IN_DELETE_SELF | IN_MOVE_SELF | IN_ONLYDIR)
#define WAITING_EVENTS (IN_CREATE | IN_MOVED_TO | IN_DELETE_SELF | IN_MOVE_SELF | IN_ONLYDIR)

static void watch_tree(Watch *watch, const char *dir, gboolean below) {
    int wd = inotify_add_watch(watch->fd, dir, CONTENT_EVENTS);
    if (wd < 0) return;
    g_hash_table_insert(watch->dirs, GINT_TO_POINTER(wd), g_strdup(dir));
    if (!below) return;
    GDir *listing = g_dir_open(dir, 0, NULL);
    const char *name;
    while (listing && (name = g_dir_read_name(listing))) {
        char *child = g_build_filename(dir, name, NULL);
        if (g_file_test(child, G_FILE_TEST_IS_DIR) && !g_file_test(child, G_FILE_TEST_IS_SYMLINK)) watch_tree(watch, child, TRUE);
        g_free(child);
    }
    if (listing) g_dir_close(listing);
}

// (Re)places the kernel's watches: on the watched folder when it exists, else on its nearest existing parent.
// Answers whether the watched folder is there.
static gboolean watch_arm(Watch *watch) {
    GHashTableIter iter;
    gpointer key;
    g_hash_table_iter_init(&iter, watch->dirs);
    while (g_hash_table_iter_next(&iter, &key, NULL)) inotify_rm_watch(watch->fd, GPOINTER_TO_INT(key));
    g_hash_table_remove_all(watch->dirs);
    if (g_file_test(watch->watched, G_FILE_TEST_IS_DIR)) {
        watch_tree(watch, watch->watched, watch->folder);
        return TRUE;
    }
    char *parent = g_path_get_dirname(watch->watched);
    while (!g_file_test(parent, G_FILE_TEST_IS_DIR) && strcmp(parent, "/")) {
        char *up = g_path_get_dirname(parent);
        g_free(parent);
        parent = up;
    }
    int wd = inotify_add_watch(watch->fd, parent, WAITING_EVENTS);
    if (wd >= 0) g_hash_table_insert(watch->dirs, GINT_TO_POINTER(wd), parent); else g_free(parent);
    return FALSE;
}

static gboolean inside(const char *path, const char *root) {
    size_t n = strlen(root);
    return !strcmp(path, root) || (!strncmp(path, root, n) && (path[n] == '/' || !strcmp(root, "/")));
}

static gboolean watch_events(int fd, GIOCondition condition, gpointer data) {
    Watch *watch = data;
    char buffer[65536] __attribute__((aligned(__alignof__(struct inotify_event))));
    ssize_t got = read(fd, buffer, sizeof buffer);
    if (got <= 0) return G_SOURCE_CONTINUE;
    // One read is one batch from the kernel: each changed path reaches the callback once per batch.
    GPtrArray *changed = g_ptr_array_new_with_free_func(g_free);
    gboolean rearm = FALSE;
    for (char *at = buffer; at < buffer + got;) {
        struct inotify_event *event = (struct inotify_event *)at;
        at += sizeof(struct inotify_event) + event->len;
        const char *dir = g_hash_table_lookup(watch->dirs, GINT_TO_POINTER(event->wd));
        if (!dir) continue;
        char *path = event->len && *event->name ? g_build_filename(dir, event->name, NULL) : g_strdup(dir);
        if (!inside(dir, watch->watched)) {
            // Waiting in a parent: a folder on the way to the watched one appeared, or the parent went away.
            if ((event->mask & (IN_DELETE_SELF | IN_MOVE_SELF | IN_IGNORED)) || inside(watch->watched, path)) rearm = TRUE;
            g_free(path);
            continue;
        }
        if (event->mask & IN_IGNORED) {
            g_hash_table_remove(watch->dirs, GINT_TO_POINTER(event->wd));
            if (!strcmp(dir, watch->watched)) rearm = TRUE;
            g_free(path);
            continue;
        }
        if ((event->mask & (IN_DELETE_SELF | IN_MOVE_SELF)) && !strcmp(dir, watch->watched)) rearm = TRUE;
        if (watch->folder && (event->mask & IN_ISDIR) && (event->mask & (IN_CREATE | IN_MOVED_TO))) watch_tree(watch, path, TRUE);
        gboolean wanted = watch->folder ? inside(path, watch->target) : !strcmp(path, watch->target);
        gboolean seen = FALSE;
        for (guint i = 0; i < changed->len && !seen; i++) seen = !strcmp(changed->pdata[i], path);
        if (wanted && !seen) g_ptr_array_add(changed, path); else g_free(path);
    }
    // The watched folder appeared (or came back): what is in it now is a change too.
    if (rearm && watch_arm(watch) && (watch->folder || g_file_test(watch->target, G_FILE_TEST_EXISTS))) {
        gboolean seen = FALSE;
        for (guint i = 0; i < changed->len && !seen; i++) seen = !strcmp(changed->pdata[i], watch->target);
        if (!seen) g_ptr_array_add(changed, g_strdup(watch->target));
    }
    int id = watch->id;
    JSCValue *callback = g_object_ref(watch->callback);
    // The callback may unwatch this very watch: it is looked up again after each call.
    for (guint i = 0; i < changed->len && g_hash_table_lookup(watches, GINT_TO_POINTER(id)); i++) {
        JSCValue *params[] = { string(changed->pdata[i]) };
        JSCValue *result = jsc_value_function_callv(callback, 1, params);
        g_object_unref(params[0]);
        g_clear_object(&result);
    }
    g_object_unref(callback);
    g_ptr_array_unref(changed);
    return G_SOURCE_CONTINUE;
}

static void watch_free(gpointer data) {
    Watch *watch = data;
    g_source_remove(watch->source);
    close(watch->fd);
    g_hash_table_unref(watch->dirs);
    g_object_unref(watch->callback);
    g_free(watch->target);
    g_free(watch->watched);
    g_free(watch);
}

static JSCValue *p_watch(GPtrArray *args, gpointer data) {
    char *path = arg_string(args, 0);
    JSCValue *callback = arg(args, 1);
    if (!path || !callback || !jsc_value_is_function(callback)) { g_free(path); return undefined(); }
    int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (fd < 0) { fprintf(stderr, "carrier: inotify: %s\n", g_strerror(errno)); g_free(path); return undefined(); }
    Watch *watch = g_new0(Watch, 1);
    watch->id = ++next_id;
    watch->fd = fd;
    char *expanded = !strncmp(path, "~/", 2) ? g_build_filename(g_get_home_dir(), path + 2, NULL) : g_strdup(path);
    watch->target = g_canonicalize_filename(expanded, NULL);
    g_free(expanded);
    g_free(path);
    watch->folder = g_file_test(watch->target, G_FILE_TEST_IS_DIR);
    watch->watched = watch->folder ? g_strdup(watch->target) : g_path_get_dirname(watch->target);
    watch->dirs = g_hash_table_new_full(NULL, NULL, NULL, g_free);
    watch->callback = g_object_ref(callback);
    watch_arm(watch);
    watch->source = g_unix_fd_add(fd, G_IO_IN, watch_events, watch);
    g_hash_table_insert(watches, GINT_TO_POINTER(watch->id), watch);
    return number(watch->id);
}

static JSCValue *p_unwatch(GPtrArray *args, gpointer data) {
    g_hash_table_remove(watches, GINT_TO_POINTER(arg_int(args, 0)));
    return undefined();
}

// ---- carrierMenu: the application's menu bar (GMenu, shown in each window) and its keys (application accelerators) ---
// A command item calls the shell's carrierCommand(command); a role is GTK's own action on whatever has focus. Keys read
// "Cmd+Shift+R"; Cmd (and CmdOrCtrl) is Ctrl here.

static const struct { const char *role, *title, *key; } roles[] = {
    { "undo", "Undo", "Cmd+Z" }, { "redo", "Redo", "Cmd+Shift+Z" }, { "cut", "Cut", "Cmd+X" }, { "copy", "Copy", "Cmd+C" },
    { "paste", "Paste", "Cmd+V" }, { "selectAll", "Select All", "Cmd+A" }, { "quit", "Quit", "Cmd+Q" },
    { "minimize", "Minimize", "Cmd+M" }, { "hide", "Hide", "Cmd+H" }, { "close", "Close", NULL },
};

static char *accelerator(const char *key) {
    char **parts = g_strsplit(key, "+", -1);
    guint n = g_strv_length(parts);
    GString *out = g_string_new(NULL);
    const char *last = n ? parts[n - 1] : "";
    if (n >= 2 && !*last) { last = "+"; n--; }   // "Cmd++"
    for (guint k = 0; k + 1 < n; k++) {
        char *part = g_ascii_strdown(parts[k], -1);
        if (!strcmp(part, "cmd") || !strcmp(part, "cmdorctrl") || !strcmp(part, "ctrl") || !strcmp(part, "control")) g_string_append(out, "<Control>");
        else if (!strcmp(part, "shift")) g_string_append(out, "<Shift>");
        else if (!strcmp(part, "alt") || !strcmp(part, "option")) g_string_append(out, "<Alt>");
        else if (!strcmp(part, "super") || !strcmp(part, "meta")) g_string_append(out, "<Super>");
        g_free(part);
    }
    static const char *names[][2] = { { "enter", "Return" }, { "return", "Return" }, { "esc", "Escape" }, { "escape", "Escape" },
        { "space", "space" }, { "tab", "Tab" }, { "backspace", "BackSpace" }, { "delete", "Delete" }, { "up", "Up" },
        { "down", "Down" }, { "left", "Left" }, { "right", "Right" }, { "home", "Home" }, { "end", "End" },
        { "pageup", "Page_Up" }, { "pagedown", "Page_Down" }, { "plus", "plus" }, { "minus", "minus" } };
    if (g_utf8_strlen(last, -1) == 1) {
        guint keyval = gdk_unicode_to_keyval(g_unichar_tolower(g_utf8_get_char(last)));
        const char *name = gdk_keyval_name(keyval);
        if (name) g_string_append(out, name);
    } else {
        const char *name = last;
        for (size_t i = 0; i < G_N_ELEMENTS(names); i++) if (!g_ascii_strcasecmp(last, names[i][0])) name = names[i][1];
        g_string_append(out, name);
    }
    g_strfreev(parts);
    guint keyval;
    GdkModifierType mods;
    if (!gtk_accelerator_parse(out->str, &keyval, &mods)) {
        fprintf(stderr, "carrier: no key %s\n", key);
        g_string_free(out, TRUE);
        return NULL;
    }
    return g_string_free(out, FALSE);
}

static void command_activated(GSimpleAction *action, GVariant *parameter, gpointer data) {
    tell_shell(SHELL("carrierCommand", string(g_variant_get_string(parameter, NULL))));
}

static void role_activated(GSimpleAction *action, GVariant *parameter, gpointer data) {
    const char *role = g_variant_get_string(parameter, NULL);
    GtkWindow *window = gtk_application_get_active_window(app);
    if (!strcmp(role, "quit")) { quit_asked(); return; }
    if (!window) return;
    if (!strcmp(role, "minimize")) { gtk_window_minimize(window); return; }
    // Linux has no hiding an application: its windows are minimized.
    if (!strcmp(role, "hide")) {
        for (GList *each = gtk_application_get_windows(app); each; each = each->next) gtk_window_minimize(each->data);
        return;
    }
    if (!strcmp(role, "close")) { gtk_window_close(window); return; }
    static const char *editing[][3] = { { "undo", WEBKIT_EDITING_COMMAND_UNDO, "text.undo" },
        { "redo", WEBKIT_EDITING_COMMAND_REDO, "text.redo" }, { "cut", WEBKIT_EDITING_COMMAND_CUT, "clipboard.cut" },
        { "copy", WEBKIT_EDITING_COMMAND_COPY, "clipboard.copy" }, { "paste", WEBKIT_EDITING_COMMAND_PASTE, "clipboard.paste" },
        { "selectAll", WEBKIT_EDITING_COMMAND_SELECT_ALL, "selection.select-all" } };
    GtkWidget *focus = gtk_root_get_focus(GTK_ROOT(window));
    GtkWidget *web = focus;
    while (web && !WEBKIT_IS_WEB_VIEW(web)) web = gtk_widget_get_parent(web);
    for (size_t i = 0; i < G_N_ELEMENTS(editing); i++) {
        if (strcmp(role, editing[i][0])) continue;
        if (web) webkit_web_view_execute_editing_command(WEBKIT_WEB_VIEW(web), editing[i][1]);
        else if (focus) gtk_widget_activate_action(focus, editing[i][2], NULL);
    }
}

static JSCValue *p_menu(GPtrArray *args, gpointer data) {
    JSCValue *menus = arg(args, 0);
    for (guint i = 0; i < accelerated->len; i++)
        gtk_application_set_accels_for_action(app, accelerated->pdata[i], (const char *const[]){ NULL });
    g_ptr_array_set_size(accelerated, 0);
    GMenu *bar = g_menu_new();
    int count = (int)member_number(menus, "length", 0, NULL);
    for (int m = 0; m < count; m++) {
        JSCValue *menu = jsc_value_object_get_property_at_index(menus, (guint)m);
        char *title = member_string(menu, "title");
        JSCValue *items = member(menu, "items");
        int n = (int)member_number(items, "length", 0, NULL);
        GMenu *submenu = g_menu_new(), *section = g_menu_new();
        for (int i = 0; i < n; i++) {
            JSCValue *entry = jsc_value_object_get_property_at_index(items, (guint)i);
            if (jsc_value_is_string(entry)) {   // '-': a separator, which GMenu draws between sections
                g_menu_append_section(submenu, NULL, G_MENU_MODEL(section));
                g_object_unref(section);
                section = g_menu_new();
                g_object_unref(entry);
                continue;
            }
            char *role = member_string(entry, "role"), *label = member_string(entry, "title");
            char *key = member_string(entry, "key"), *command = member_string(entry, "command");
            const char *role_title = NULL, *role_key = NULL;
            gboolean known = FALSE;
            for (size_t r = 0; role && r < G_N_ELEMENTS(roles); r++)
                if (!strcmp(role, roles[r].role)) { role_title = roles[r].title; role_key = roles[r].key; known = TRUE; }
            char *detailed = NULL;
            if (known) detailed = g_action_print_detailed_name("app.role", g_variant_new_string(role));
            else if (command) detailed = g_action_print_detailed_name("app.command", g_variant_new_string(command));
            GMenuItem *item = g_menu_item_new(label ? label : role_title ? role_title : "", detailed);
            g_menu_append_item(section, item);
            g_object_unref(item);
            const char *keys = key ? key : role_key;
            char *accel = detailed && keys ? accelerator(keys) : NULL;
            if (accel) {
                gtk_application_set_accels_for_action(app, detailed, (const char *const[]){ accel, NULL });
                g_ptr_array_add(accelerated, g_strdup(detailed));
            }
            g_free(accel); g_free(detailed); g_free(role); g_free(label); g_free(key); g_free(command);
            g_object_unref(entry);
        }
        g_menu_append_section(submenu, NULL, G_MENU_MODEL(section));
        g_object_unref(section);
        g_menu_append_submenu(bar, title ? title : "", G_MENU_MODEL(submenu));
        g_object_unref(submenu);
        g_free(title);
        g_clear_object(&items);
        g_object_unref(menu);
    }
    gtk_application_set_menubar(app, G_MENU_MODEL(bar));
    g_clear_object(&menu_model);
    menu_model = G_MENU_MODEL(bar);
    GHashTableIter iter;
    gpointer key, value;
    g_hash_table_iter_init(&iter, windows);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        gtk_popover_menu_bar_set_menu_model(GTK_POPOVER_MENU_BAR(((Window *)value)->menubar), menu_model);
        gtk_widget_set_visible(((Window *)value)->menubar, TRUE);
    }
    return undefined();
}

// ---- Starting ------------------------------------------------------------------------------------------------------------

static void define(const char *name, JSCValue *(*primitive)(GPtrArray *, gpointer)) {
    JSCValue *function = jsc_value_new_function_variadic(js, name, G_CALLBACK(primitive), NULL, NULL, JSC_TYPE_VALUE);
    jsc_context_set_value(js, name, function);
    g_object_unref(function);
}

static gboolean signalled(gpointer data) {
    tell_shell(SHELL("carrierSignal"));
    return G_SOURCE_CONTINUE;
}

static void start(void) {
    if (started) return;
    started = TRUE;
    g_application_hold(G_APPLICATION(app));   // Carrier runs until it quits, whatever windows the shell opens
    theme_property = g_object_class_find_property(g_type_class_ref(WEBKIT_TYPE_WEB_VIEW), "theme-color") != NULL;
    WebKitWebContext *context = webkit_web_context_get_default();
    webkit_web_context_register_uri_scheme(context, "carrier", scheme_request, NULL, NULL);
    WebKitSecurityManager *security = webkit_web_context_get_security_manager(context);
    webkit_security_manager_register_uri_scheme_as_secure(security, "carrier");
    webkit_security_manager_register_uri_scheme_as_cors_enabled(security, "carrier");
    GSimpleAction *command = g_simple_action_new("command", G_VARIANT_TYPE_STRING);
    g_signal_connect(command, "activate", G_CALLBACK(command_activated), NULL);
    g_action_map_add_action(G_ACTION_MAP(app), G_ACTION(command));
    g_object_unref(command);
    GSimpleAction *role = g_simple_action_new("role", G_VARIANT_TYPE_STRING);
    g_signal_connect(role, "activate", G_CALLBACK(role_activated), NULL);
    g_action_map_add_action(G_ACTION_MAP(app), G_ACTION(role));
    g_object_unref(role);

    // The shell's own JavaScript context: JavaScriptCore, apart from every page.
    js = jsc_context_new();
    jsc_context_push_exception_handler(js, exception, NULL, NULL);
    define("carrierLog", p_log);
    define("carrierQuit", p_quit);
    define("carrierRead", p_read);
    define("carrierReadText", p_read_text);
    define("carrierWindow", p_window);
    define("carrierView", p_view);
    define("carrierLoad", p_load);
    define("carrierFrame", p_frame);
    define("carrierShow", p_show);
    define("carrierFront", p_front);
    define("carrierClose", p_close);
    define("carrierGo", p_go);
    define("carrierMenu", p_menu);
    define("carrierSend", p_send);
    define("carrierMaximize", p_maximize);
    define("carrierCapture", p_capture);
    define("carrierNative", p_native);
    define("carrierCanClose", p_can_close);
    define("carrierWatch", p_watch);
    define("carrierUnwatch", p_unwatch);
    define("carrierCookie", p_cookie);
    const char *environment = getenv("CARRIER_ENV");
    JSCValue *value = string(environment ? environment : "{}");
    jsc_context_set_value(js, "carrierEnv", value);
    g_object_unref(value);
    value = string(g_get_home_dir());
    jsc_context_set_value(js, "carrierHome", value);
    g_object_unref(value);

    char *source = NULL;
    gsize length = 0;
    GError *error = NULL;
    if (!g_file_get_contents(shell_path, &source, &length, &error)) {
        fprintf(stderr, "carrier: %s\n", error->message);
        exit(1);
    }
    char *uri = g_filename_to_uri(shell_path, NULL, NULL);
    JSCValue *result = jsc_context_evaluate_with_source_uri(js, source, (gssize)length, uri, 1);
    g_clear_object(&result);
    g_free(uri);
    g_free(source);
    // SIGUSR1 asks the shell for carrierSignal(): a way to reach a running Carrier from outside, for checks.
    g_unix_signal_add(SIGUSR1, signalled, NULL);
}

static void activated(GApplication *application, gpointer data) {
    if (started) {   // launched again without addresses: the window comes forward
        GtkWindow *window = gtk_application_get_active_window(app);
        if (window) gtk_window_present(window);
        return;
    }
    start();
}

// Addresses handed over on the command line, or by another launch to this running Carrier: carrierOpenURL(url) each,
// once the shell is running.
static void opened(GApplication *application, GFile **files, int count, const char *hint, gpointer data) {
    start();
    for (int i = 0; i < count; i++) {
        char *url = g_file_get_uri(files[i]);
        tell_shell(SHELL("carrierOpenURL", string(url)));
        g_free(url);
    }
}

int main(int argc, char **argv) {
    // SIGUSR1 is Carrier's (carrierSignal), but JavaScriptCore on Linux suspends threads for its collector with SIGUSR1
    // unless told otherwise: with both on one signal the collector never hears back and the process stops. It is
    // given SIGUSR2 before WebKit starts (its web and network processes inherit the setting).
    char gc_signal[8];
    snprintf(gc_signal, sizeof gc_signal, "%d", SIGUSR2);
    setenv("JSC_SIGNAL_FOR_GC", gc_signal, 0);
    // The shell is the first argument when it names a .js file, else shell.js beside the program.
    int first = 1;
    if (argc >= 2 && g_str_has_suffix(argv[1], ".js")) { shell_path = g_canonicalize_filename(argv[1], NULL); first = 2; }
    else {
        char *program = g_file_read_link("/proc/self/exe", NULL);
        char *folder = program ? g_path_get_dirname(program) : g_get_current_dir();
        shell_path = g_build_filename(folder, "shell.js", NULL);
        g_free(folder);
        g_free(program);
    }
    windows = g_hash_table_new(NULL, NULL);
    views = g_hash_table_new(NULL, NULL);
    watches = g_hash_table_new_full(NULL, NULL, NULL, watch_free);
    accelerated = g_ptr_array_new_with_free_func(g_free);
    const char *id = getenv("CARRIER_ID");
    app = gtk_application_new(id && *id ? id : "org.carrier.app", G_APPLICATION_HANDLES_OPEN);
    g_signal_connect(app, "activate", G_CALLBACK(activated), NULL);
    g_signal_connect(app, "open", G_CALLBACK(opened), NULL);
    char **rest = g_new0(char *, argc + 1);
    int n = 0;
    rest[n++] = argv[0];
    for (int i = first; i < argc; i++) rest[n++] = argv[i];
    int status = g_application_run(G_APPLICATION(app), n, rest);
    g_free(rest);
    return status;
}
