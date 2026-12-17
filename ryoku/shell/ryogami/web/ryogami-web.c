/*
 * ryogami-web: a small WebKitGTK layer-shell host for Wallpaper Engine Web
 * wallpapers. One process owns one output; stdin carries JSON property frames
 * that are delivered to the page through the Wallpaper Engine
 * window.wallpaperPropertyListener.applyUserProperties(properties) contract.
 */
#include <gtk/gtk.h>
#include <webkit2/webkit2.h>
#include <gtk-layer-shell.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    GtkWidget *window;
    WebKitWebView *view;
    gboolean loaded;
    gchar *pending;
    gchar *pending_audio;
    GdkMonitor *monitor;
    gchar *url;
    gchar *output;
} WebState;

static void eval_done(GObject *object, GAsyncResult *result, gpointer data);

static void apply_properties(WebState *state, const gchar *json)
{
    if (!state->loaded) {
        g_free(state->pending);
        state->pending = g_strdup(json);
        return;
    }
    if (!json || !*json)
        return;
    gchar *script = g_strdup_printf(
        "(function(f){try{var l=window.wallpaperPropertyListener;if(l&&typeof l.applyUserProperties==='function'&&f.properties)l.applyUserProperties(f.properties);if(l&&typeof l.applyGeneralProperties==='function'&&f.general)l.applyGeneralProperties(f.general);}catch(e){console.error('ryogami-web properties: '+e);}})(%s);",
        json);
    webkit_web_view_evaluate_javascript(state->view, script, -1, NULL, NULL, NULL, eval_done, NULL);
    g_free(script);
}

static void apply_audio(WebState *state, const gchar *json)
{
    if (!state->loaded) {
        g_free(state->pending_audio);
        state->pending_audio = g_strdup(json);
        return;
    }
    if (!json || !*json)
        return;
    gchar *script = g_strdup_printf(
        "(function(a){window.__ryogamiAudioFrame=a;try{if(typeof window.__ryogamiAudioListener==='function')window.__ryogamiAudioListener(a);}catch(e){console.error('ryogami-web audio: '+e);}})(%s);",
        json);
    webkit_web_view_evaluate_javascript(state->view, script, -1, NULL, NULL, NULL, eval_done, NULL);
    g_free(script);
}

typedef struct {
    WebState *state;
    gchar *line;
} StdinLine;

static gboolean deliver_stdin_line(gpointer data)
{
    StdinLine *item = data;
    gchar *line = g_strstrip(item->line);
    if (line[0] == 'P')
        apply_properties(item->state, line + 1);
    else if (line[0] == 'A')
        apply_audio(item->state, line + 1);
    else if (line[0])
        apply_properties(item->state, line);
    g_free(item->line);
    g_free(item);
    return G_SOURCE_REMOVE;
}

static gpointer stdin_reader(gpointer data)
{
    WebState *state = data;
    char *line = NULL;
    size_t cap = 0;
    ssize_t len;
    while ((len = getline(&line, &cap, stdin)) >= 0) {
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
            line[--len] = '\0';
        if (len == 0)
            continue;
        StdinLine *item = g_new0(StdinLine, 1);
        item->state = state;
        item->line = g_strdup(line);
        g_idle_add(deliver_stdin_line, item);
    }
    free(line);
    return NULL;
}

static void eval_done(GObject *object, GAsyncResult *result, gpointer data)
{
    (void)data;
    GError *error = NULL;
    JSCValue *value = webkit_web_view_evaluate_javascript_finish(WEBKIT_WEB_VIEW(object), result, &error);
    if (error) {
        g_printerr("ryogami-web: javascript: %s\n", error->message);
        g_error_free(error);
    }
    if (value)
        g_object_unref(value);
}

static void load_changed(WebKitWebView *view, WebKitLoadEvent event, gpointer data)
{
    (void)view;
    WebState *state = data;
    if (event != WEBKIT_LOAD_FINISHED)
        return;
    state->loaded = TRUE;
    if (state->pending) {
        gchar *json = state->pending;
        state->pending = NULL;
        apply_properties(state, json);
        g_free(json);
    }
    if (state->pending_audio) {
        gchar *json = state->pending_audio;
        state->pending_audio = NULL;
        apply_audio(state, json);
        g_free(json);
    }
    g_print("READY %s\n", state->output ? state->output : "");
    fflush(stdout);
}

static void web_process_terminated(WebKitWebView *view, WebKitWebProcessTerminationReason reason, gpointer data)
{
    (void)view;
    WebState *state = data;
    g_printerr("ryogami-web: web process terminated (%d) on %s\n", (int)reason, state->output ? state->output : "");
    fflush(stderr);
    exit(1);
}

static GdkMonitor *pick_monitor(GdkDisplay *display, int x, int y, int width, int height, const char *model)
{
    int count = gdk_display_get_n_monitors(display);
    GdkMonitor *best = NULL;
    if (width > 0 && height > 0) {
        for (int i = 0; i < count; i++) {
            GdkMonitor *m = gdk_display_get_monitor(display, i);
            GdkRectangle geo;
            gdk_monitor_get_geometry(m, &geo);
            if (geo.x == x && geo.y == y && geo.width == width && geo.height == height) {
                best = m;
                break;
            }
        }
    }
    if (!best && model && *model) {
        for (int i = 0; i < count; i++) {
            GdkMonitor *m = gdk_display_get_monitor(display, i);
            const char *mm = gdk_monitor_get_model(m);
            if (mm && !strcmp(model, mm)) {
                GdkRectangle geo;
                gdk_monitor_get_geometry(m, &geo);
                if (!best || (geo.width == width && geo.height == height))
                    best = m;
            }
        }
    }
    if (!best && width > 0 && height > 0) {
        for (int i = 0; i < count; i++) {
            GdkMonitor *m = gdk_display_get_monitor(display, i);
            GdkRectangle geo;
            gdk_monitor_get_geometry(m, &geo);
            if (geo.width == width && geo.height == height) {
                best = m;
                break;
            }
        }
    }
    if (!best && count > 0)
        best = gdk_display_get_monitor(display, 0);
    if (best) {
        GdkRectangle geo;
        gdk_monitor_get_geometry(best, &geo);
        const char *mm = gdk_monitor_get_model(best);
        g_printerr("ryogami-web: monitor %s %dx%d+%d+%d\n", mm ? mm : "?", geo.width, geo.height, geo.x, geo.y);
    }
    return best;
}

static gboolean window_realized(GtkWidget *widget, gpointer data)
{
    (void)data;
    GdkWindow *window = gtk_widget_get_window(widget);
    if (!window)
        return FALSE;
    cairo_region_t *empty = cairo_region_create();
    gdk_window_input_shape_combine_region(window, empty, 0, 0);
    cairo_region_destroy(empty);
    return FALSE;
}

int main(int argc, char **argv)
{
    const char *url = NULL;
    const char *output = "";
    const char *fit = "cover";
    const char *model = "";
    int x = -1, y = -1, width = -1, height = -1;
    double view_scale = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--url") && i + 1 < argc)
            url = argv[++i];
        else if (!strcmp(argv[i], "--output") && i + 1 < argc)
            output = argv[++i];
        else if (!strcmp(argv[i], "--fit") && i + 1 < argc)
            fit = argv[++i];
        else if (!strcmp(argv[i], "--model") && i + 1 < argc)
            model = argv[++i];
        else if (!strcmp(argv[i], "--x") && i + 1 < argc)
            x = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--y") && i + 1 < argc)
            y = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--width") && i + 1 < argc)
            width = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--height") && i + 1 < argc)
            height = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--scale") && i + 1 < argc)
            view_scale = atof(argv[++i]);
    }
    if (!url) {
        fprintf(stderr, "usage: ryogami-web --url <file-url> [--output NAME] [--x N --y N --width N --height N] [--scale S] [--fit MODE]\n");
        return 2;
    }

    gtk_init(&argc, &argv);

    WebState state = {0};
    state.url = g_strdup(url);
    state.output = g_strdup(output);
    state.window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    GdkDisplay *display = gtk_widget_get_display(state.window);
    state.monitor = pick_monitor(display, x, y, width, height, model);
    (void)fit;

    gtk_layer_init_for_window(GTK_WINDOW(state.window));
    gtk_layer_set_namespace(GTK_WINDOW(state.window), "ryogami-web");
    gtk_layer_set_layer(GTK_WINDOW(state.window), GTK_LAYER_SHELL_LAYER_BACKGROUND);
    if (state.monitor)
        gtk_layer_set_monitor(GTK_WINDOW(state.window), state.monitor);
    gtk_layer_set_anchor(GTK_WINDOW(state.window), GTK_LAYER_SHELL_EDGE_TOP, TRUE);
    gtk_layer_set_anchor(GTK_WINDOW(state.window), GTK_LAYER_SHELL_EDGE_BOTTOM, TRUE);
    gtk_layer_set_anchor(GTK_WINDOW(state.window), GTK_LAYER_SHELL_EDGE_LEFT, TRUE);
    gtk_layer_set_anchor(GTK_WINDOW(state.window), GTK_LAYER_SHELL_EDGE_RIGHT, TRUE);
    /* -1 lets the background surface ignore the panel's reserved strip and cover
       the whole output, including the gaps between the bar islands. */
    gtk_layer_set_exclusive_zone(GTK_WINDOW(state.window), -1);
    gtk_layer_set_keyboard_mode(GTK_WINDOW(state.window), GTK_LAYER_SHELL_KEYBOARD_MODE_NONE);
    gtk_window_set_decorated(GTK_WINDOW(state.window), FALSE);
    gtk_window_set_title(GTK_WINDOW(state.window), "ryogami-web");
    gtk_window_set_skip_taskbar_hint(GTK_WINDOW(state.window), TRUE);
    gtk_window_set_skip_pager_hint(GTK_WINDOW(state.window), TRUE);
    if (width > 0 && height > 0)
        gtk_window_set_default_size(GTK_WINDOW(state.window), width, height);

    WebKitUserContentManager *content = webkit_user_content_manager_new();
    /* GTK's fractional scaling makes screen.width report physical pixels on
       monitors scaled below 1 (1920 on DP-1) while the CSS viewport is logical
       (1600). Pages such as p5 wallpapers size their canvas from screen.width,
       which shifts the content off-centre and clips it. Pin the Screen metrics
       to the viewport so display-size and canvas-size agree. */
    /* GTK3 Wayland rounds fractional outputs up to an integer scale factor
       (2 on DP-1/DP-2), and WebKit reports that as devicePixelRatio. Canvas
       wallpapers such as p5 then allocate four times the pixels and each
       WebKitWebProcess grows by hundreds of MB. Pin devicePixelRatio to the
       real physical/logical scale passed by the daemon so canvas backing
       stores match the monitor instead. Screen metrics stay pinned to the CSS
       viewport as before. */
    gchar *dpr_js = NULL;
    if (view_scale > 0.0) {
        char scale_buf[G_ASCII_DTOSTR_BUF_SIZE];
        g_ascii_formatd(scale_buf, sizeof(scale_buf), "%.6g", view_scale);
        dpr_js = g_strdup_printf(
            "try{Object.defineProperty(window,'devicePixelRatio',{configurable:true,get:function(){return %s;}});}catch(e){}",
            scale_buf);
    }
    gchar *bootstrap_js = g_strdup_printf(
        "(function(){"
        "%s"
        "try{var s=window.screen;"
        "function pin(n,v){try{Object.defineProperty(s,n,{configurable:true,get:v});}catch(e){}}"
        "pin('width',function(){return window.innerWidth;});"
        "pin('height',function(){return window.innerHeight;});"
        "pin('availWidth',function(){return window.innerWidth;});"
        "pin('availHeight',function(){return window.innerHeight;});"
        "}catch(e){}"
        "if(typeof window.wallpaperRegisterAudioListener!=='function'){window.wallpaperRegisterAudioListener=function(cb){if(typeof cb!=='function')return;window.__ryogamiAudioListener=cb;if(window.__ryogamiAudioFrame){try{cb(window.__ryogamiAudioFrame);}catch(e){}}};}"
        "})();",
        dpr_js ? dpr_js : "");
    g_free(dpr_js);
    WebKitUserScript *bootstrap = webkit_user_script_new(
        bootstrap_js, WEBKIT_USER_CONTENT_INJECT_TOP_FRAME,
        WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, NULL, NULL);
    g_free(bootstrap_js);
    webkit_user_content_manager_add_script(content, bootstrap);
    webkit_user_script_unref(bootstrap);
    state.view = WEBKIT_WEB_VIEW(webkit_web_view_new_with_user_content_manager(content));
    g_object_unref(content);
    WebKitSettings *settings = webkit_web_view_get_settings(state.view);
    webkit_settings_set_enable_javascript(settings, TRUE);
    webkit_settings_set_allow_file_access_from_file_urls(settings, TRUE);
    webkit_settings_set_allow_universal_access_from_file_urls(settings, TRUE);
    webkit_settings_set_enable_smooth_scrolling(settings, FALSE);
    webkit_settings_set_enable_developer_extras(settings, FALSE);
    if (g_getenv("RYOGAMI_WEB_DEBUG"))
        webkit_settings_set_enable_write_console_messages_to_stdout(settings, TRUE);
    GdkRGBA black = {0.0, 0.0, 0.0, 1.0};
    webkit_web_view_set_background_color(state.view, &black);

    g_signal_connect(state.window, "realize", G_CALLBACK(window_realized), NULL);
    g_signal_connect(state.view, "load-changed", G_CALLBACK(load_changed), &state);
    g_signal_connect(state.view, "web-process-terminated", G_CALLBACK(web_process_terminated), &state);
    gtk_container_add(GTK_CONTAINER(state.window), GTK_WIDGET(state.view));
    gtk_widget_show_all(state.window);

    webkit_web_view_load_uri(state.view, url);

    GThread *reader = g_thread_new("ryogami-web-stdin", stdin_reader, &state);
    (void)reader;
    gtk_main();
    return 0;
}
