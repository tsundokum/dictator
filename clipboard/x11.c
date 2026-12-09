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
static size_t saved_bytes;
static Atom targets, timestamp, multiple;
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
    bool ready, failed;
};

static void received(Widget w, XtPointer data, Atom *selection, Atom *type,
                     XtPointer bytes, unsigned long *count, int *bits) {
    (void)w; (void)selection;
    struct reply *r = data;
    if (*type == None || *type == XT_CONVERT_FAIL) {
        r->failed = r->ready = true;
    } else {
        /* Xlib stores 32-bit properties in native longs, including on LP64. */
        size_t unit = *bits == 32 ? sizeof(long) : *bits == 16 ? 2 : 1;
        if ((*bits != 8 && *bits != 16 && *bits != 32) ||
            (r->value.type && (r->value.type != *type || r->value.bits != *bits)) ||
            *count > (r->limit - r->bytes->len) / unit)
            r->failed = true;
        if (*count && !r->failed) {
            g_byte_array_append(r->bytes, bytes, *count * unit);
            r->value.count += *count;
        }
        r->value.type = *type;
        r->value.bits = *bits;
        r->ready = *count == 0;
    }
    XtFree(bytes);
}

static bool read_target(Atom selection, Atom target, struct format *value) {
    /* A late incremental callback can arrive after a timeout. A failed snapshot
     * ends this helper before it can take ownership of either selection. */
    struct reply *r = g_new0(struct reply, 1);
    r->bytes = g_byte_array_new();
    r->limit = target == targets ? 4096 * sizeof(Atom) : SNAPSHOT_LIMIT - saved_bytes;
    XtGetSelectionValueIncremental(window, selection, target, received, r, capture_time);
    gint64 deadline = now_ms() + 5000;
    while (!r->ready && !r->failed && now_ms() < deadline) dispatch(25);
    if (!r->ready || r->failed) return false;
    *value = r->value;
    value->target = target;
    value->bytes = g_byte_array_free(r->bytes, false);
    g_free(r);
    return true;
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

static bool capture(enum selection index) {
    Atom sel = slots[index].selection;
    Window owner = XGetSelectionOwner(display, sel);
    slots[index].original_owner = owner;
    if (owner == None) return true;

    struct format list;
    if (!read_target(sel, targets, &list) || list.type != XA_ATOM ||
        list.bits != 32 || !list.count || list.count > 4096) return false;

    struct offer *offer = &slots[index].original;
    init_offer(offer);
    const char *const protocol[] = {"TARGETS", "TIMESTAMP", "MULTIPLE", "SAVE_TARGETS",
        "DELETE", "INSERT_SELECTION", "INSERT_PROPERTY", "LENGTH", "LIST_LENGTH", NULL};
    const char *const resource[] = {"DRAWABLE", "WINDOW",
        "COLORMAP", "application/vnd.portal.files", "application/vnd.portal.filetransfer", NULL};
    bool ok = true;
    bool needs_image = false;
    bool has_image = false;
    for (unsigned long i = 0; ok && i < list.count; i++) {
        Atom target = ((Atom *)list.bytes)[i];
        char *name = XGetAtomName(display, target);
        if (!name) { ok = false; break; }
        bool pixmap = target == XA_PIXMAP || target == XA_BITMAP;
        bool image = g_str_has_prefix(name, "image/");
        bool skip = contains_name(name, protocol);
        ok = !contains_name(name, resource);
        XFree(name);
        if (!ok || skip) continue;
        if (pixmap) {
            // A server-side handle cannot outlive its owner. Keep encoded image data instead.
            needs_image = true;
            continue;
        }
        struct format value;
        if (!read_target(sel, target, &value)) { ok = false; break; }
        size_t unit = value.bits == 32 ? sizeof(long) : value.bits == 16 ? 2 : 1;
        if (value.type == XA_PIXMAP || value.type == XA_DRAWABLE ||
            value.type == XA_BITMAP || value.type == XA_WINDOW || value.type == XA_COLORMAP) {
            g_free(value.bytes);
            ok = false;
            break;
        }
        saved_bytes += value.count * unit;
        add_format(offer, value);
        has_image |= image && value.bits == 8 && value.count > 0;
    }
    g_free(list.bytes);
    return ok && (!needs_image || has_image) && offer->formats->len &&
           XGetSelectionOwner(display, sel) == owner;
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
    Atom utf8 = XInternAtom(display, "UTF8_STRING", False);
    const char *names[] = {"UTF8_STRING", "text/plain;charset=utf-8", "text/plain"};
    for (size_t n = 0; n < G_N_ELEMENTS(names); n++) {
        Atom atom = XInternAtom(display, names[n], False);
        add_format(offer, (struct format){atom, atom, strlen(text), 8, (void *)text});
    }
    add_format(offer, (struct format){XInternAtom(display, "TEXT", False), utf8,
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
    if (!display) return NULL;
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
    return &backend;
}
