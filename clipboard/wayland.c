#define _GNU_SOURCE
#include "clipboard.h"
#include "ext-data-control-v1.h"
#include "wlr-data-control-unstable-v1.h"
#include "primary-selection-unstable-v1.h"
#include "xdg-shell.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <gio/gio.h>
#include <gio/gunixoutputstream.h>
#include <glib-unix.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

/* Both data-control protocols work in the background. The core protocols
 * require a focused surface and a keyboard serial to change a selection. */
enum protocol { EXT, WLR, CORE, PRIMARY_PROTOCOL };
struct offer {
    enum protocol protocol;
    void *proxy;
    GPtrArray *types;
    int refs;
};
struct source {
    enum protocol protocol;
    void *proxy;
    GHashTable *formats; /* MIME name -> GBytes */
    bool temporary;
};
static struct {
    struct offer *offer;
    unsigned generation, captured;
    GHashTable *saved;
    GPtrArray *saved_types;
    struct source *owner;
    bool supported;
} slots[SELECTION_COUNT];

static struct wl_display *display;
static struct wl_seat *seat;
static struct wl_keyboard *keyboard;
static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct xdg_wm_base *shell;
static struct wl_surface *surface;
static struct xdg_surface *xdg;
static struct xdg_toplevel *toplevel;
static struct wl_buffer *pixel;
static uint32_t focus_serial;
static bool broken;
static size_t saved_bytes;
static char *transaction_type;

static struct ext_data_control_manager_v1 *ext;
static struct ext_data_control_device_v1 *ext_device;
static struct zwlr_data_control_manager_v1 *wlr;
static struct zwlr_data_control_device_v1 *wlr_device;
static struct wl_data_device_manager *core;
static struct wl_data_device *core_device;
static struct zwp_primary_selection_device_manager_v1 *primary;
static struct zwp_primary_selection_device_v1 *primary_device;

static gboolean wakeup(gpointer unused) { (void)unused; return G_SOURCE_CONTINUE; }

static void dispatch(int timeout) {
    if (broken) return;
    wl_display_flush(display);
    if (timeout && !g_main_context_pending(NULL)) {
        guint timer = timeout > 0 ? g_timeout_add(timeout, wakeup, NULL) : 0;
        g_main_context_iteration(NULL, true);
        if (timer) g_source_remove(timer);
    }
    while (!broken && g_main_context_iteration(NULL, false)) {}
}
static gboolean display_ready(gint fd, GIOCondition condition, gpointer data) {
    (void)fd; (void)data;
    if ((condition & (G_IO_ERR | G_IO_HUP)) || wl_display_dispatch(display) < 0) {
        broken = true;
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

static void synced(void *data, struct wl_callback *cb, uint32_t serial) {
    (void)cb; (void)serial;
    *(bool *)data = true;
}
static bool sync_display(void) {
    static const struct wl_callback_listener listener = {synced};
    if (broken) return false;
    bool ready = false;
    struct wl_callback *cb = wl_display_sync(display);
    wl_callback_add_listener(cb, &listener, &ready);
    gint64 deadline = now_ms() + 2000;
    while (!broken && !ready && now_ms() < deadline) dispatch(25);
    wl_callback_destroy(cb);
    return ready && !broken;
}

static void unref_offer(struct offer *o) {
    if (!o || --o->refs) return;
    switch (o->protocol) {
    case EXT: ext_data_control_offer_v1_destroy(o->proxy); break;
    case WLR: zwlr_data_control_offer_v1_destroy(o->proxy); break;
    case CORE: wl_data_offer_destroy(o->proxy); break;
    case PRIMARY_PROTOCOL: zwp_primary_selection_offer_v1_destroy(o->proxy); break;
    }
    g_ptr_array_unref(o->types);
    g_free(o);
}
static void selected(enum selection i, void *proxy) {
    struct offer *o = proxy ? wl_proxy_get_user_data(proxy) : NULL;
    slots[i].supported = true;
    if (o == slots[i].offer) return;
    unref_offer(slots[i].offer);
    slots[i].offer = o;
    slots[i].generation++;
}
static GHashTable *new_formats(void) {
    return g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_bytes_unref);
}
static bool capture(enum selection i) {
    if (!sync_display()) return false;
    slots[i].captured = slots[i].generation;
    struct offer *o = slots[i].offer;
    if (!o) return true; /* The compositor reported an empty/unsupported selection. */
    o->refs++;
    GHashTable *formats = new_formats();
    slots[i].saved_types = g_ptr_array_ref(o->types);
    bool ok = o->types->len > 0 && o->types->len <= 4096;
    for (guint n = 0; ok && n < o->types->len; n++) {
        const char *type = g_ptr_array_index(o->types, n);
        /* A file-transfer portal token is bound to a live transfer. */
        if (!strcmp(type, "application/vnd.portal.filetransfer") ||
            !strcmp(type, "application/vnd.portal.files")) {
            ok = false;
            break;
        }
        if (g_hash_table_contains(formats, type)) continue;
        int pipefd[2];
        if (pipe2(pipefd, O_CLOEXEC)) { ok = false; break; }
        int fd = pipefd[0];
        fcntl(fd, F_SETFL, O_NONBLOCK);
        switch (o->protocol) {
        case EXT: ext_data_control_offer_v1_receive(o->proxy, type, pipefd[1]); break;
        case WLR: zwlr_data_control_offer_v1_receive(o->proxy, type, pipefd[1]); break;
        case CORE: wl_data_offer_receive(o->proxy, type, pipefd[1]); break;
        case PRIMARY_PROTOCOL: zwp_primary_selection_offer_v1_receive(o->proxy, type, pipefd[1]); break;
        }
        close(pipefd[1]);
        wl_display_flush(display);
        GByteArray *bytes = g_byte_array_new();
        gint64 deadline = now_ms() + 2000;
        while (ok) {
            unsigned char buf[65536];
            ssize_t count = read(fd, buf, sizeof(buf));
            if (count == 0) break;
            if (count > 0) {
                if ((size_t)count > SNAPSHOT_LIMIT - saved_bytes) { ok = false; break; }
                saved_bytes += count;
                g_byte_array_append(bytes, buf, count);
                deadline = now_ms() + 2000;
            } else if (errno == EAGAIN || errno == EINTR) {
                /* Wait for the writer or a compositor event (including replacement). */
                struct pollfd fds[] = {{fd, POLLIN, 0}, {wl_display_get_fd(display), POLLIN, 0}};
                poll(fds, 2, 25);
                dispatch(0);
                ok = !broken && now_ms() < deadline && slots[i].captured == slots[i].generation;
            } else ok = false;
        }
        close(fd);
        g_hash_table_insert(formats, g_strdup(type), g_byte_array_free_to_bytes(bytes));
    }
    unref_offer(o);
    slots[i].saved = formats;
    return ok && slots[i].captured == slots[i].generation;
}

static unsigned writes_pending;
static void written(GObject *stream, GAsyncResult *result, gpointer temporary) {
    if (g_output_stream_splice_finish(G_OUTPUT_STREAM(stream), result, NULL) >= 0 &&
        GPOINTER_TO_INT(temporary)) clipboard_transferred();
    writes_pending--;
}
static void send_data(struct source *source, const char *type, int fd) {
    GBytes *bytes = g_hash_table_lookup(source->formats, type);
    if (!bytes) { close(fd); return; }
    fcntl(fd, F_SETFL, O_NONBLOCK);
    GOutputStream *out = g_unix_output_stream_new(fd, true);
    GInputStream *in = g_memory_input_stream_new_from_bytes(bytes);
    writes_pending++;
    g_output_stream_splice_async(out, in, G_OUTPUT_STREAM_SPLICE_CLOSE_TARGET |
        G_OUTPUT_STREAM_SPLICE_CLOSE_SOURCE, G_PRIORITY_DEFAULT, NULL, written,
        GINT_TO_POINTER(source->temporary && clipboard_observing() && g_str_has_prefix(type, "text/plain")));
    g_object_unref(in);
    g_object_unref(out);
}
static void cancelled(struct source *s) {
    for (int i = 0; i < SELECTION_COUNT; i++)
        if (slots[i].owner == s) slots[i].owner = NULL;
    switch (s->protocol) {
    case EXT: ext_data_control_source_v1_destroy(s->proxy); break;
    case WLR: zwlr_data_control_source_v1_destroy(s->proxy); break;
    case CORE: wl_data_source_destroy(s->proxy); break;
    case PRIMARY_PROTOCOL: zwp_primary_selection_source_v1_destroy(s->proxy); break;
    }
    g_hash_table_unref(s->formats);
    g_free(s);
}
static struct offer *new_offer(enum protocol protocol, void *proxy) {
    struct offer *o = g_new0(struct offer, 1);
    o->protocol = protocol;
    o->proxy = proxy;
    o->types = g_ptr_array_new_with_free_func(g_free);
    o->refs = 1;
    return o;
}

/* Typed Wayland callbacks for the identical offer/send operations in the four
 * protocols. The scanner checks each listener against its protocol definition. */
#define OFFER_AND_SOURCE(tag, offer_t, source_t) \
static void tag##_type(void *data, struct offer_t *p, const char *type) { \
    (void)p; struct offer *o = data; g_ptr_array_add(o->types, g_strdup(type)); \
} \
static const struct offer_t##_listener tag##_offer = {.offer = tag##_type}; \
static void tag##_send(void *s, struct source_t *p, const char *type, int fd) { \
    (void)p; send_data(s, type, fd); \
} \
static void tag##_cancel(void *s, struct source_t *p) { (void)p; cancelled(s); }

OFFER_AND_SOURCE(ex, ext_data_control_offer_v1, ext_data_control_source_v1)
OFFER_AND_SOURCE(wr, zwlr_data_control_offer_v1, zwlr_data_control_source_v1)
OFFER_AND_SOURCE(co, wl_data_offer, wl_data_source)
OFFER_AND_SOURCE(pr, zwp_primary_selection_offer_v1, zwp_primary_selection_source_v1)

#define DEVICE_EVENTS(tag, kind, device_t, offer_t) \
static void tag##_introduced(void *data, struct device_t *dev, struct offer_t *proxy) { \
    (void)data; (void)dev; offer_t##_add_listener(proxy, &tag##_offer, new_offer(kind, proxy)); \
} \
static void tag##_selection(void *data, struct device_t *dev, struct offer_t *p) { \
    (void)data; (void)dev; selected(kind == PRIMARY_PROTOCOL ? PRIMARY : CLIPBOARD, p); \
}

#define DATA_CONTROL(tag, kind, prefix) \
DEVICE_EVENTS(tag, kind, prefix##_device_v1, prefix##_offer_v1) \
static void tag##_primary(void *data, struct prefix##_device_v1 *d, struct prefix##_offer_v1 *o) { \
    (void)data; (void)d; selected(PRIMARY, o); \
} \
static void tag##_finished(void *data, struct prefix##_device_v1 *d) { (void)data; (void)d; broken = true; } \
static const struct prefix##_device_v1_listener tag##_device = {tag##_introduced, tag##_selection, tag##_finished, tag##_primary}; \
static const struct prefix##_source_v1_listener tag##_source = {tag##_send, tag##_cancel};

DATA_CONTROL(ex, EXT, ext_data_control)
DATA_CONTROL(wr, WLR, zwlr_data_control)
DEVICE_EVENTS(co, CORE, wl_data_device, wl_data_offer)
DEVICE_EVENTS(pr, PRIMARY_PROTOCOL, zwp_primary_selection_device_v1, zwp_primary_selection_offer_v1)

static const struct zwp_primary_selection_device_v1_listener pr_device = {pr_introduced, pr_selection};
static const struct zwp_primary_selection_source_v1_listener pr_source = {pr_send, pr_cancel};
static void drag_enter(void *d, struct wl_data_device *dev, uint32_t serial, struct wl_surface *s,
                       wl_fixed_t x, wl_fixed_t y, struct wl_data_offer *o) {
    (void)d; (void)dev; (void)serial; (void)s; (void)x; (void)y;
    if (o) unref_offer(wl_data_offer_get_user_data(o));
}
static void drag_ignore(void *d, struct wl_data_device *dev) { (void)d; (void)dev; }
static void drag_motion(void *d, struct wl_data_device *dev, uint32_t t, wl_fixed_t x, wl_fixed_t y) {
    (void)d; (void)dev; (void)t; (void)x; (void)y;
}
static void source_target(void *d, struct wl_data_source *s, const char *t) { (void)d; (void)s; (void)t; }
static const struct wl_data_device_listener co_device = {co_introduced, drag_enter, drag_ignore,
                                                          drag_motion, drag_ignore, co_selection};
static const struct wl_data_source_listener co_source = {.target = source_target, .send = co_send, .cancelled = co_cancel};

static void set_selection(enum selection i, GHashTable *formats, GPtrArray *types, bool temporary) {
    struct source *s = NULL;
    if (formats) {
        s = g_new0(struct source, 1);
        s->formats = g_hash_table_ref(formats);
        s->temporary = temporary;
    }
    /* Create and advertise each new source exactly once, including on restore. */
#define ADVERTISE(mgr, create, source_t, tag, kind) do { \
    if (s) { \
        s->protocol = kind; s->proxy = create(mgr); \
        source_t##_add_listener(s->proxy, &tag##_source, s); \
        for (guint n = 0; n < types->len; n++) \
            source_t##_offer(s->proxy, g_ptr_array_index(types, n)); \
    } \
} while (0)
    if (ext_device) {
        ADVERTISE(ext, ext_data_control_manager_v1_create_data_source, ext_data_control_source_v1, ex, EXT);
        if (i == PRIMARY) ext_data_control_device_v1_set_primary_selection(ext_device, s ? s->proxy : NULL);
        else ext_data_control_device_v1_set_selection(ext_device, s ? s->proxy : NULL);
    } else if (wlr_device) {
        ADVERTISE(wlr, zwlr_data_control_manager_v1_create_data_source, zwlr_data_control_source_v1, wr, WLR);
        if (i == PRIMARY) zwlr_data_control_device_v1_set_primary_selection(wlr_device, s ? s->proxy : NULL);
        else zwlr_data_control_device_v1_set_selection(wlr_device, s ? s->proxy : NULL);
    } else if (i == PRIMARY) {
        ADVERTISE(primary, zwp_primary_selection_device_manager_v1_create_source, zwp_primary_selection_source_v1, pr, PRIMARY_PROTOCOL);
        zwp_primary_selection_device_v1_set_selection(primary_device, s ? s->proxy : NULL, focus_serial);
    } else {
        ADVERTISE(core, wl_data_device_manager_create_data_source, wl_data_source, co, CORE);
        wl_data_device_set_selection(core_device, s ? s->proxy : NULL, focus_serial);
    }
#undef ADVERTISE
    slots[i].owner = s;
}
static enum publication publish(enum selection i, const char *text) {
    if (!sync_display() || slots[i].captured != slots[i].generation) return PUBLISH_ERROR;
    if (!slots[i].supported) return SELECTION_UNAVAILABLE;
    GHashTable *formats = new_formats();
    GBytes *bytes = g_bytes_new(text, strlen(text));
    g_hash_table_insert(formats, g_strdup("text/plain;charset=utf-8"), g_bytes_ref(bytes));
    g_hash_table_insert(formats, g_strdup("text/plain"), bytes);
    g_hash_table_insert(formats, g_strdup(transaction_type), g_bytes_new(NULL, 0));
    GPtrArray *types = g_ptr_array_new();
    g_ptr_array_add(types, "text/plain;charset=utf-8");
    g_ptr_array_add(types, "text/plain");
    g_ptr_array_add(types, transaction_type);
    set_selection(i, formats, types, true);
    g_ptr_array_unref(types);
    g_hash_table_unref(formats);
    if (!sync_display() || !slots[i].owner || !slots[i].offer) return PUBLISH_ERROR;
    return g_ptr_array_find_with_equal_func(slots[i].offer->types, transaction_type,
                                            g_str_equal, NULL) ? PUBLISHED : PUBLISH_ERROR;
}
static bool pending(void) { return !broken && writes_pending > 0; }

static bool owned(enum selection i) {
    return !broken && slots[i].owner != NULL;
}
static bool restore(enum selection i) {
    if (!sync_display()) return false;
    if (!owned(i)) return true;
    /* A denied serial may leave our source uncancelled without ever making
     * it current. Only replace a verified copy of this transaction's offer. */
    if (!slots[i].offer || !g_ptr_array_find_with_equal_func(slots[i].offer->types,
            transaction_type, g_str_equal, NULL)) {
        slots[i].owner = NULL;
        return true;
    }
    set_selection(i, slots[i].saved, slots[i].saved_types, false);
    if (!sync_display()) return false;
    if (!slots[i].offer) return slots[i].saved == NULL;
    return !g_ptr_array_find_with_equal_func(slots[i].offer->types, transaction_type,
                                             g_str_equal, NULL);
}

static void keymap(void *d, struct wl_keyboard *k, uint32_t f, int fd, uint32_t size) {
    (void)d; (void)k; (void)f; (void)size; close(fd);
}
static void enter(void *d, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s, struct wl_array *keys) {
    (void)d; (void)k; (void)keys;
    if (s == surface) focus_serial = serial;
}
static void leave(void *d, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s) {
    (void)d; (void)k; (void)serial; (void)s; focus_serial = 0;
}
static void key(void *d, struct wl_keyboard *k, uint32_t s, uint32_t t, uint32_t code, uint32_t state) {
    (void)d; (void)k; (void)s; (void)t; (void)code; (void)state;
}
static void mods(void *d, struct wl_keyboard *k, uint32_t s, uint32_t a, uint32_t b, uint32_t c, uint32_t g) {
    (void)d; (void)k; (void)s; (void)a; (void)b; (void)c; (void)g;
}
static const struct wl_keyboard_listener keyboard_events = {.keymap=keymap, .enter=enter, .leave=leave, .key=key, .modifiers=mods};
static void capabilities(void *d, struct wl_seat *s, uint32_t caps) {
    (void)d;
    if (!keyboard && (caps & WL_SEAT_CAPABILITY_KEYBOARD)) {
        keyboard = wl_seat_get_keyboard(s);
        wl_keyboard_add_listener(keyboard, &keyboard_events, NULL);
    }
}
static const struct wl_seat_listener seat_events = {.capabilities=capabilities};
static void ping(void *d, struct xdg_wm_base *s, uint32_t serial) { (void)d; xdg_wm_base_pong(s, serial); }
static const struct xdg_wm_base_listener shell_events = {ping};
static void configure(void *d, struct xdg_surface *s, uint32_t serial) {
    (void)d; xdg_surface_ack_configure(s, serial);
    wl_surface_attach(surface, pixel, 0, 0);
    wl_surface_damage(surface, 0, 0, 1, 1);
    wl_surface_commit(surface);
}
static const struct xdg_surface_listener surface_events = {configure};
static void top_configure(void *d, struct xdg_toplevel *t, int32_t w, int32_t h, struct wl_array *states) {
    (void)d; (void)t; (void)w; (void)h; (void)states;
}
static void top_close(void *d, struct xdg_toplevel *t) { (void)d; (void)t; }
static const struct xdg_toplevel_listener top_events = {.configure=top_configure, .close=top_close};

static bool focus(bool acquire) {
    if (ext_device || wlr_device) return !broken;
    if (!acquire) {
        if (!surface) return !broken;
        xdg_toplevel_destroy(toplevel);
        xdg_surface_destroy(xdg);
        wl_surface_destroy(surface);
        surface = NULL;
        focus_serial = 0;
        return sync_display();
    }
    if (surface && focus_serial) return true;
    if (broken || !keyboard || !shell || !compositor || !shm) return false;
    if (!pixel) {
        int fd = memfd_create("dictator-cursor-surface", MFD_CLOEXEC);
        if (fd < 0) return false;
        if (!ftruncate(fd, 4)) {
            struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, 4);
            pixel = wl_shm_pool_create_buffer(pool, 0, 1, 1, 4, WL_SHM_FORMAT_ARGB8888);
            wl_shm_pool_destroy(pool);
        }
        close(fd);
        if (!pixel) return false;
    }
    surface = wl_compositor_create_surface(compositor);
    xdg = xdg_wm_base_get_xdg_surface(shell, surface);
    xdg_surface_add_listener(xdg, &surface_events, NULL);
    toplevel = xdg_surface_get_toplevel(xdg);
    xdg_toplevel_add_listener(toplevel, &top_events, NULL);
    xdg_toplevel_set_app_id(toplevel, "dictator");
    xdg_toplevel_set_title(toplevel, "Dictator");
    wl_surface_commit(surface);
    gint64 deadline = now_ms() + 2000;
    while (!broken && !focus_serial && now_ms() < deadline) dispatch(25);
    return focus_serial && sync_display();
}

static void global(void *d, struct wl_registry *r, uint32_t id, const char *name, uint32_t version) {
    (void)d;
#define BIND(var, iface, v) if (!var && !strcmp(name, iface##_interface.name) && version >= v) \
    var = wl_registry_bind(r, id, &iface##_interface, v)
    BIND(ext, ext_data_control_manager_v1, 1);
    BIND(wlr, zwlr_data_control_manager_v1, 2);
    BIND(core, wl_data_device_manager, 1);
    BIND(primary, zwp_primary_selection_device_manager_v1, 1);
    BIND(compositor, wl_compositor, 1);
    BIND(shm, wl_shm, 1);
    BIND(shell, xdg_wm_base, 1);
    BIND(seat, wl_seat, 1);
#undef BIND
}
static void removed(void *d, struct wl_registry *r, uint32_t id) { (void)d; (void)r; (void)id; }

const struct clipboard_backend *wayland_clipboard(void) {
    static const struct clipboard_backend backend = {focus, capture, publish, owned, restore, dispatch, pending};
    static const struct wl_registry_listener registry_events = {global, removed};
    char *uuid = g_uuid_string_random();
    transaction_type = g_strconcat("application/x-dictator-", uuid, NULL);
    g_free(uuid);
    display = wl_display_connect(NULL);
    if (!display) return NULL;
    g_unix_fd_add(wl_display_get_fd(display), G_IO_IN | G_IO_HUP | G_IO_ERR, display_ready, NULL);
    struct wl_registry *r = wl_display_get_registry(display);
    wl_registry_add_listener(r, &registry_events, NULL);
    if (!sync_display() || !seat) return NULL;
    if (shell) xdg_wm_base_add_listener(shell, &shell_events, NULL);
    wl_seat_add_listener(seat, &seat_events, NULL);
    if (ext) {
        ext_device = ext_data_control_manager_v1_get_data_device(ext, seat);
        ext_data_control_device_v1_add_listener(ext_device, &ex_device, NULL);
    } else if (wlr) {
        wlr_device = zwlr_data_control_manager_v1_get_data_device(wlr, seat);
        zwlr_data_control_device_v1_add_listener(wlr_device, &wr_device, NULL);
    } else if (core) {
        core_device = wl_data_device_manager_get_data_device(core, seat);
        wl_data_device_add_listener(core_device, &co_device, NULL);
        if (primary) {
            primary_device = zwp_primary_selection_device_manager_v1_get_device(primary, seat);
            zwp_primary_selection_device_v1_add_listener(primary_device, &pr_device, NULL);
        }
    } else return NULL;
    slots[CLIPBOARD].supported = true;
    slots[PRIMARY].supported = primary_device != NULL;
    return sync_display() ? &backend : NULL;
}
