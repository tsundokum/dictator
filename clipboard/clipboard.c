#define _GNU_SOURCE
#include "clipboard.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

static gint64 last_transfer;
static bool observing;

bool clipboard_observing(void) { return observing; }

void clipboard_transferred(void) {
    if (observing) last_transfer = now_ms();
}

enum paste_result clipboard_transaction(const struct clipboard_backend *b, const char *text,
                                        bool (*shortcut)(void)) {
    bool published[SELECTION_COUNT] = {false};
    enum paste_result result = SNAPSHOT_FAILED;
    if (!b) return result;
    if (!b->focus(true)) goto release;
    for (int i = 0; i < SELECTION_COUNT; i++)
        if (!b->capture(i)) goto release;

    result = PASTE_FAILED;
    for (int i = 0; i < SELECTION_COUNT; i++) {
        published[i] = true;
        enum publication state = b->publish(i, text);
        if (state == PUBLISH_ERROR) goto rollback;
        published[i] = state == PUBLISHED;
    }
    if (!b->focus(false)) goto rollback;
    b->dispatch(0);
    for (int i = 0; i < SELECTION_COUNT; i++)
        if (published[i] && !b->owned(i)) goto rollback;
    last_transfer = 0;
    gint64 deadline = now_ms() + 2000;
    observing = true;
    if (shortcut()) {
        while (!last_transfer && now_ms() < deadline)
            b->dispatch((int)MAX(0, deadline - now_ms()));
        if (last_transfer) {
            /* Allow clients which request the same paste in several formats. */
            gint64 finish = MIN(deadline + 250, last_transfer + 250);
            while (now_ms() < finish) b->dispatch((int)MAX(0, finish - now_ms()));
            result = PASTE_SENT;
        } else {
            result = PASTE_UNCONFIRMED;
        }
    }
rollback:
    observing = false;
    if ((published[CLIPBOARD] && b->owned(CLIPBOARD)) || (published[PRIMARY] && b->owned(PRIMARY))) {
        if (!b->focus(true)) {
            result = RESTORE_FAILED;
        } else {
            for (int i = 0; i < SELECTION_COUNT; i++) {
                if (published[i] && b->owned(i) && !b->restore(i)) result = RESTORE_FAILED;
            }
        }
    }
release:
    if (!b->focus(false)) return RESTORE_FAILED;
    return result;
}

static bool wayland_keys;
static const struct clipboard_backend *desktop;

static bool send_shortcut(void) {
    pid_t pid = fork();
    if (pid < 0) return false;
    if (pid == 0) {
        dup2(STDERR_FILENO, STDOUT_FILENO);
        close(STDIN_FILENO);
        close_range(3, ~0U, 0);
        if (wayland_keys)
            execlp("ydotool", "ydotool", "key", "42:1", "110:1", "110:0", "42:0", (char *)NULL);
        else
            execlp("xdotool", "xdotool", "key", "--clearmodifiers", "shift+Insert", (char *)NULL);
        _exit(127);
    }
    gint64 deadline = now_ms() + 2000;
    int status;
    while (now_ms() < deadline) {
        pid_t finished = waitpid(pid, &status, WNOHANG);
        if (finished == pid) return WIFEXITED(status) && WEXITSTATUS(status) == 0;
        if (finished < 0 && errno != EINTR) return false;
        desktop->dispatch(10);
    }
    kill(pid, SIGKILL);
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    return false;
}

int clipboard_helper(bool wayland) {
    signal(SIGPIPE, SIG_IGN);
    GString *text = g_string_new(NULL);
    char block[4096];
    ssize_t n;
    while ((n = read(STDIN_FILENO, block, sizeof(block))) > 0)
        g_string_append_len(text, block, n);
    if (n < 0 || !text->len) return 1;

    wayland_keys = wayland;
    desktop = wayland ? wayland_clipboard() : x11_clipboard();
    unsigned char result = clipboard_transaction(desktop, text->str, send_shortcut);
    /* Keep serving the restored selection even if the caller has exited. */
    ssize_t reported;
    do { reported = write(STDOUT_FILENO, &result, 1); }
    while (reported < 0 && errno == EINTR);
    close(STDIN_FILENO);
    close(STDOUT_FILENO);
    /* Selection data is served on demand. Keep it available after reporting back. */
    while (desktop && (desktop->owned(CLIPBOARD) || desktop->owned(PRIMARY)))
        desktop->dispatch(-1);
    /* A receiver can still be reading an incremental transfer after a new copy. */
    gint64 finish = now_ms() + 2000;
    while (desktop && desktop->pending() && now_ms() < finish) desktop->dispatch(25);
    g_string_free(text, true);
    return reported == 1 ? 0 : 1;
}

enum paste_result preserved_paste(const char *text, bool wayland) {
    int channel[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, channel)) return PASTE_FAILED;
    pid_t child = fork();
    if (child == 0) {
        close(channel[0]);
        /* The selection owner can outlive the request. Reparent it to the session
         * reaper without changing SIGCHLD handling for other subprocesses. */
        pid_t owner = fork();
        if (owner < 0) _exit(1);
        if (owner > 0) _exit(0);
        if (dup2(channel[1], STDIN_FILENO) < 0 || dup2(channel[1], STDOUT_FILENO) < 0)
            _exit(1);
        close_range(3, ~0U, 0);
        execl("/proc/self/exe", "dictator", "--clipboard-helper",
              wayland ? "wayland" : "x11", (char *)NULL);
        _exit(1);
    }
    close(channel[1]);
    if (child >= 0) {
        while (waitpid(child, NULL, 0) < 0 && errno == EINTR) {}
        size_t left = strlen(text);
        while (left) {
            ssize_t n = send(channel[0], text, left, MSG_NOSIGNAL);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            text += n;
            left -= n;
        }
        shutdown(channel[0], SHUT_WR);
        unsigned char result;
        ssize_t n;
        do { n = read(channel[0], &result, 1); } while (n < 0 && errno == EINTR);
        close(channel[0]);
        return !left && n == 1 && result <= RESTORE_FAILED ? result : PASTE_FAILED;
    }
    close(channel[0]);
    return PASTE_FAILED;
}
