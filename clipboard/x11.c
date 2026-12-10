#include "clipboard.h"

#include <X11/Intrinsic.h>
#include <X11/Shell.h>
#include <X11/StringDefs.h>
#include <X11/Xatom.h>
#include <poll.h>
#include <string.h>

struct format {
    Atom target, type;
    unsigned long count;
    int bits;
    void *bytes;
};

struct offer {
    GArray *formats;
    GArray *targets;
    Time timestamp;
};

static struct {
    Atom selection;
    Window original_owner;
    struct offer original, temporary, *current;
} slots[SELECTION_COUNT];
static Display *display;
static Widget window;
static XtAppContext app;
static Time capture_time;
static gint64 capture_started_ms;
static size_t saved_bytes;
static Atom targets, timestamp, multiple, utf8_string;
static unsigned active_requests;
static unsigned earlier_reads[SELECTION_COUNT];
static bool pending(void) { return active_requests != 0; }

static void dispatch(int timeout) {
    /* Xt also dispatches the toolkit's INCR transfers and selection timeouts. */
    if (!XtAppPending(app)) {
        struct pollfd fd = { ConnectionNumber(display), POLLIN, 0 };
        poll(&fd, 1, timeout < 0 ? -1 : MIN(timeout, 25));
    }
    while (XtAppPending(app)) XtAppProcessEvent(app, XtIMAll);
}

static Time server_time(void) {
    Atom property = XInternAtom(display, "_DICTATOR_TIME", False);
    XChangeProperty(display, XtWindow(window), property, XA_INTEGER, 8,
                    PropModeReplace, NULL, 0);
    XEvent event;
    do {
        XWindowEvent(display, XtWindow(window), PropertyChangeMask, &event);
    } while (event.xproperty.atom != property);
    return event.xproperty.time;
}

struct reply {
    struct format value;
    GByteArray *bytes;
    size_t limit;
    bool ready;
    const char *error;
};

/* Only an explicit refusal can be skipped for a redundant text format. */
static const char conversion_declined[] = "owner declined conversion";

static void received(Widget w, XtPointer data, Atom *selection, Atom *type,
                     XtPointer bytes, unsigned long *count, int *bits) {
    (void)w; (void)selection;
    struct reply *r = data;
    if (*type == None || *type == XT_CONVERT_FAIL) {
        if (!r->error)
            r->error = *type == None ? conversion_declined : "Xt aborted the selection transfer";
    } else if (!r->error) {
        /* Xlib stores 32-bit properties in native longs, including on LP64. */
        size_t unit = *bits == 32 ? sizeof(long) : *bits == 16 ? 2 : 1;
        if (*bits != 8 && *bits != 16 && *bits != 32)
            r->error = "invalid property format";
        else if (r->value.type && (r->value.type != *type || r->value.bits != *bits))
            r->error = "property type or format changed during transfer";
        else if (*count > (r->limit - r->bytes->len) / unit)
            r->error = "transfer exceeds snapshot limit";
        else if (*count) {
            g_byte_array_append(r->bytes, bytes, *count * unit);
            r->value.count += *count;
        }
        r->value.type = *type;
        r->value.bits = *bits;
        r->ready = *count == 0;
    }
    XtFree(bytes);
}

static const char *read_target(Atom selection, Atom target, struct format *value) {
    /* A late incremental callback can arrive after a timeout. A failed snapshot
     * ends this helper before it can take ownership of either selection. */
    struct reply *r = g_new0(struct reply, 1);
    r->bytes = g_byte_array_new();
    r->limit = target == targets ? 4096 * sizeof(Atom) : SNAPSHOT_LIMIT - saved_bytes;
    XtGetSelectionValueIncremental(window, selection, target, received, r, capture_time);
    gint64 deadline = now_ms() + 5000;
    while (!r->ready && !r->error && now_ms() < deadline) dispatch(25);
    if (r->error == conversion_declined) {
        /* A refused conversion is terminal. The helper can continue capturing other targets. */
        g_byte_array_unref(r->bytes);
        g_free(r);
        return conversion_declined;
    }
    if (r->error) return r->error;
    if (!r->ready) return "timed out after 5 seconds";
    *value = r->value;
    value->target = target;
    value->bytes = g_byte_array_free(r->bytes, false);
    g_free(r);
    return NULL;
}

static void init_offer(struct offer *offer) {
    offer->formats = g_array_new(false, false, sizeof(struct format));
    offer->targets = g_array_new(false, false, sizeof(Atom));
    g_array_append_val(offer->targets, targets);
    g_array_append_val(offer->targets, timestamp);
    g_array_append_val(offer->targets, multiple);
}

static bool contains_name(const char *name, const char *const names[]) {
    for (size_t i = 0; names[i]; i++)
        if (!strcmp(name, names[i])) return true;
    return false;
}

static void add_format(struct offer *offer, struct format value) {
    g_array_append_val(offer->targets, value.target);
    g_array_append_val(offer->formats, value);
}

static bool snapshot_failed(enum selection index, const char *target, const char *reason) {
    /* Atom names come from other applications. Keep each journal entry bounded and on one line. */
    char short_name[128];
    g_strlcpy(short_name, target, sizeof(short_name));
    g_autofree char *name = g_strescape(short_name, NULL);
    g_printerr("dictator: X11 clipboard snapshot failed: selection=%s target=\"%s\" "
               "owner=0x%lx current_owner=0x%lx saved_bytes=%zu elapsed_ms=%" G_GINT64_FORMAT
               " reason=%s\n",
               index == PRIMARY ? "PRIMARY" : "CLIPBOARD", name, slots[index].original_owner,
               XGetSelectionOwner(display, slots[index].selection), saved_bytes,
               now_ms() - capture_started_ms, reason);
    return false;
}

static bool is_utf8_text(const char *name) {
    return !strcmp(name, "UTF8_STRING") || !g_ascii_strcasecmp(name, "text/plain;charset=utf-8");
}

static const char *save_target(enum selection index, Atom target, const char *name,
                               bool *has_image, bool *has_utf8) {
    struct format value;
    const char *error = read_target(slots[index].selection, target, &value);
    if (error) return error;
    if (value.type == XA_PIXMAP || value.type == XA_DRAWABLE ||
        value.type == XA_BITMAP || value.type == XA_WINDOW || value.type == XA_COLORMAP) {
        g_free(value.bytes);
        return "owner returned a live X11 resource";
    }
    size_t unit = value.bits == 32 ? sizeof(long) : value.bits == 16 ? 2 : 1;
    saved_bytes += value.count * unit;
    add_format(&slots[index].original, value);
    *has_image |= g_str_has_prefix(name, "image/") && value.bits == 8 && value.count > 0;
    if (!*has_utf8 && is_utf8_text(name) && value.bits == 8 &&
        (value.type == target || value.type == utf8_string) && value.count &&
        g_utf8_validate(value.bytes, value.count, NULL))
        *has_utf8 = true;
    return NULL;
}

static bool capture(enum selection index) {
    capture_started_ms = now_ms();
    Atom sel = slots[index].selection;
    Window owner = XGetSelectionOwner(display, sel);
    slots[index].original_owner = owner;
    if (owner == None) return true;

    struct format list;
    const char *error = read_target(sel, targets, &list);
    if (error) return snapshot_failed(index, "TARGETS", error);
    g_autofree Atom *atoms = list.bytes;
    if (list.type != XA_ATOM || list.bits != 32 || !list.count || list.count > 4096) {
        char reason[128];
        g_snprintf(reason, sizeof(reason), "invalid format list (type=%lu bits=%d count=%lu)",
                   list.type, list.bits, list.count);
        return snapshot_failed(index, "TARGETS", reason);
    }

    struct offer *offer = &slots[index].original;
    init_offer(offer);
    const char *const protocol[] = {"TARGETS", "TIMESTAMP", "MULTIPLE", "SAVE_TARGETS",
        "DELETE", "INSERT_SELECTION", "INSERT_PROPERTY", "LENGTH", "LIST_LENGTH", NULL};
    const char *const resource[] = {"DRAWABLE", "WINDOW",
        "COLORMAP", "application/vnd.portal.files", "application/vnd.portal.filetransfer", NULL};
    const char *image_handle = NULL;
    bool has_image = false;
    bool has_utf8 = false;
    g_autofree char *declined_utf8 = NULL;
    for (unsigned long i = 0; i < list.count; i++) {
        Atom target = atoms[i];
        char *name = XGetAtomName(display, target);
        if (!name) return snapshot_failed(index, "TARGETS", "could not resolve a target atom");
        if (contains_name(name, resource)) {
            error = "target depends on a live resource";
        } else if (target == XA_PIXMAP || target == XA_BITMAP) {
            /* A server-side handle needs an encoded image to restore. */
            image_handle = target == XA_PIXMAP ? "PIXMAP" : "BITMAP";
        } else if (!contains_name(name, protocol)) {
            error = save_target(index, target, name, &has_image, &has_utf8);
            if (error == conversion_declined && is_utf8_text(name)) {
                /* Some owners advertise several UTF-8 names but only serve one.
                 * Check for a readable equivalent after trying all targets. */
                if (!declined_utf8) declined_utf8 = g_strdup(name);
                error = NULL;
            }
        }
        if (error) snapshot_failed(index, name, error);
        XFree(name);
        if (error) return false;
    }
    if (declined_utf8 && !has_utf8)
        return snapshot_failed(index, declined_utf8, "owner declined conversion and no readable UTF-8 text was saved");
    if (image_handle && !has_image)
        return snapshot_failed(index, image_handle, "no encoded image available");
    if (!offer->formats->len)
        return snapshot_failed(index, "TARGETS", "owner offered no restorable formats");
    if (XGetSelectionOwner(display, sel) != owner)
        return snapshot_failed(index, "TARGETS", "selection owner changed during capture");
    return true;
}

static enum selection slot(Atom atom) {
    return atom == XA_PRIMARY ? PRIMARY : CLIPBOARD;
}

static Boolean lookup(Widget w, Atom *sel, Atom *target, Atom *type, XtPointer *bytes,
                       unsigned long *count, int *bits) {
    (void)w;
    struct offer *offer = slots[slot(*sel)].current;
    if (!offer) return False;
    if (*target == targets) {
        *type = XA_ATOM; *bits = 32;
        *count = offer->targets->len; *bytes = offer->targets->data;
        return True;
    }
    if (*target == timestamp) {
        *type = XA_INTEGER; *bits = 32;
        *count = 1; *bytes = &offer->timestamp;
        return True;
    }
    for (guint i = 0; i < offer->formats->len; i++) {
        struct format *f = &g_array_index(offer->formats, struct format, i);
        if (f->target != *target) continue;
        *type = f->type; *bits = f->bits; *count = f->count; *bytes = f->bytes;
        return True;
    }
    return False;
}

static Boolean convert(Widget w, Atom *sel, Atom *target, Atom *type, XtPointer *bytes,
                       unsigned long *count, int *bits) {
    Boolean found = lookup(w, sel, target, type, bytes, count, bits);
    if (found) {
        int i = slot(*sel);
        active_requests++;
        if (slots[i].current == &slots[i].temporary && *target != targets &&
            *target != timestamp && !clipboard_observing()) earlier_reads[i]++;
    }
    return found;
}

static void done(Widget w, Atom *sel, Atom *target) {
    (void)w;
    int i = slot(*sel);
    if (active_requests) active_requests--;
    if (slots[i].current == &slots[i].temporary && *target != targets &&
        *target != timestamp && *target != multiple) {
        /* A manager can start a real read before the keystroke and finish later. */
        if (earlier_reads[i]) earlier_reads[i]--;
        else clipboard_transferred();
    }
}

static bool owned(enum selection i) {
    return XGetSelectionOwner(display, slots[i].selection) == XtWindow(window);
}

static bool claim(enum selection i, struct offer *offer, Window expected, Time time) {
    Atom sel = slots[i].selection;
    bool ok = false;
    /* Compare and replace while the X server serializes ownership changes. */
    XGrabServer(display);
    if (XGetSelectionOwner(display, sel) == expected) {
        if (!offer->formats) {
            XtDisownSelection(window, sel, time);
            ok = XGetSelectionOwner(display, sel) == None;
        } else {
            offer->timestamp = time;
            ok = XtOwnSelection(window, sel, time, convert, NULL, done) && owned(i);
        }
        if (ok) slots[i].current = offer;
    }
    XUngrabServer(display);
    XFlush(display);
    return ok;
}

static enum publication publish(enum selection i, const char *text) {
    struct offer *offer = &slots[i].temporary;
    init_offer(offer);
    const char *names[] = {"UTF8_STRING", "text/plain;charset=utf-8", "text/plain"};
    for (size_t n = 0; n < G_N_ELEMENTS(names); n++) {
        Atom atom = XInternAtom(display, names[n], False);
        add_format(offer, (struct format){atom, atom, strlen(text), 8, (void *)text});
    }
    add_format(offer, (struct format){XInternAtom(display, "TEXT", False), utf8_string,
                                      strlen(text), 8, (void *)text});
    gsize len;
    char *latin = g_convert(text, -1, "ISO-8859-1", "UTF-8", NULL, &len, NULL);
    if (latin) add_format(offer, (struct format){XA_STRING, XA_STRING, len, 8, latin});
    return claim(i, offer, slots[i].original_owner, capture_time) ? PUBLISHED : PUBLISH_ERROR;
}

static bool restore(enum selection i) {
    Time time = server_time();
    return claim(i, &slots[i].original, XtWindow(window), time) || !owned(i);
}

static bool focus(bool acquire) {
    if (acquire && !capture_time) capture_time = server_time();
    return true;
}

const struct clipboard_backend *x11_clipboard(void) {
    static const struct clipboard_backend backend = {focus, capture, publish, owned, restore, dispatch, pending};
    XtToolkitInitialize();
    app = XtCreateApplicationContext();
    int argc = 1;
    char *argv[] = {"dictator", NULL};
    display = XtOpenDisplay(app, NULL, "dictator", "Dictator", NULL, 0, &argc, argv);
    if (!display) {
        g_printerr("dictator: X11 clipboard snapshot failed: could not open display\n");
        return NULL;
    }
    window = XtVaAppCreateShell("dictator", "Dictator", applicationShellWidgetClass, display,
                                XtNwidth, 1, XtNheight, 1, XtNmappedWhenManaged, False, NULL);
    XtRealizeWidget(window);
    XWindowAttributes attr;
    XGetWindowAttributes(display, XtWindow(window), &attr);
    XSelectInput(display, XtWindow(window), attr.your_event_mask | PropertyChangeMask);
    XtAppSetSelectionTimeout(app, 5000);
    slots[CLIPBOARD].selection = XInternAtom(display, "CLIPBOARD", False);
    slots[PRIMARY].selection = XA_PRIMARY;
    targets = XInternAtom(display, "TARGETS", False);
    timestamp = XInternAtom(display, "TIMESTAMP", False);
    multiple = XInternAtom(display, "MULTIPLE", False);
    utf8_string = XInternAtom(display, "UTF8_STRING", False);
    return &backend;
}
