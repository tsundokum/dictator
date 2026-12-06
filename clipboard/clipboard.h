#ifndef DICTATOR_CLIPBOARD_H
#define DICTATOR_CLIPBOARD_H

#include <glib.h>
#include <stdbool.h>

/* The helper has its own display connection and owns both selections separately. */
enum selection { CLIPBOARD, PRIMARY, SELECTION_COUNT };
enum publication { PUBLISH_ERROR, PUBLISHED, SELECTION_UNAVAILABLE };
enum paste_result { PASTE_SENT, SNAPSHOT_FAILED, PASTE_FAILED, PASTE_UNCONFIRMED, RESTORE_FAILED };

struct clipboard_backend {
    bool (*focus)(bool acquire);
    bool (*capture)(enum selection);
    enum publication (*publish)(enum selection, const char *text);
    bool (*owned)(enum selection);
    bool (*restore)(enum selection);
    void (*dispatch)(int timeout_ms);
    bool (*pending)(void);
};

#define SNAPSHOT_LIMIT (128u * 1024u * 1024u)
static inline gint64 now_ms(void) { return g_get_monotonic_time() / 1000; }

const struct clipboard_backend *x11_clipboard(void);
const struct clipboard_backend *wayland_clipboard(void);
bool clipboard_observing(void);
void clipboard_transferred(void);
enum paste_result clipboard_transaction(const struct clipboard_backend *, const char *,
                                        bool (*shortcut)(void));
enum paste_result preserved_paste(const char *text, bool wayland);
int clipboard_helper(bool wayland);

#endif
