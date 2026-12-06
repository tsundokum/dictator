#include "clipboard/clipboard.h"
#include <string.h>

/* Exercise the real orchestration without a display or a transcription service.
 * Each pointer identifies the complete selection, including all its formats. */
struct item {
    const char *text;
    GBytes *binary;
};
static struct item old[2], transcript, newer;
static struct item *current[2], *saved[2];
static gint64 read_at;
static bool fail_capture, fail_publish, fail_keys, replace, replace_before_key, ignore_paste;
static unsigned captures, commands, reads, restores;

static bool focus(bool acquire) { (void)acquire; return true; }
static bool capture(enum selection i) {
    captures++;
    saved[i] = current[i];
    return !(i == PRIMARY && fail_capture);
}
static enum publication publish(enum selection i, const char *text) {
    g_assert_cmpuint(captures, ==, 2);
    transcript.text = text;
    current[i] = &transcript;
    /* Simulate failure after ownership was acquired. */
    return i == PRIMARY && fail_publish ? PUBLISH_ERROR : PUBLISHED;
}
static bool owned(enum selection i) { return current[i] == &transcript; }
static bool restore(enum selection i) {
    g_assert_true(owned(i));
    current[i] = saved[i];
    restores++;
    return true;
}
static bool shortcut(void) {
    commands++;
    g_assert_true(owned(CLIPBOARD) && owned(PRIMARY));
    read_at = now_ms() + 30;
    return !fail_keys;
}
static void dispatch(int ms) {
    if (replace_before_key && !ms) current[CLIPBOARD] = &newer;
    if (ms > 0) g_usleep(MIN(ms, 10) * 1000);
    if (read_at && now_ms() >= read_at && !ignore_paste) {
        g_assert_cmpstr(current[PRIMARY]->text, ==, "Dictated text");
        read_at = 0;
        reads++;
        clipboard_transferred();
        if (replace) current[CLIPBOARD] = &newer;
    }
}
static const struct clipboard_backend mock = {focus, capture, publish, owned, restore, dispatch, NULL};
static enum paste_result paste(void) {
    return clipboard_transaction(&mock, "Dictated text", shortcut);
}
static void reset(void) {
    current[CLIPBOARD] = &old[0];
    current[PRIMARY] = &old[1];
    fail_capture = fail_publish = fail_keys = replace = replace_before_key = ignore_paste = false;
    read_at = commands = captures = reads = restores = 0;
}
static void check_original(void) {
    g_assert_true(current[CLIPBOARD] == &old[0]);
    g_assert_true(current[PRIMARY] == &old[1]);
}
int main(void) {
    old[0] = (struct item){"https://example.org", g_bytes_new_static("a\0b", 3)};
    old[1].text = "middle-click text";
    reset();
    g_assert_cmpint(paste(), ==, PASTE_SENT);
    g_assert_cmpuint(commands, ==, 1);
    g_assert_cmpuint(reads, ==, 1);
    g_assert_cmpuint(restores, ==, 2);
    check_original();
    g_assert_cmpmem(g_bytes_get_data(current[0]->binary, NULL), 3, "a\0b", 3);

    reset();
    current[CLIPBOARD] = current[PRIMARY] = NULL;
    g_assert_cmpint(paste(), ==, PASTE_SENT);
    g_assert_null(current[CLIPBOARD]);
    g_assert_null(current[PRIMARY]);

    reset();
    replace = true;
    g_assert_cmpint(paste(), ==, PASTE_SENT);
    g_assert_true(current[CLIPBOARD] == &newer);
    g_assert_true(current[PRIMARY] == &old[1]);

    reset();
    replace_before_key = true;
    g_assert_cmpint(paste(), ==, PASTE_FAILED);
    g_assert_cmpuint(commands, ==, 0);
    g_assert_true(current[CLIPBOARD] == &newer);
    g_assert_true(current[PRIMARY] == &old[1]);

    reset();
    fail_capture = true;
    g_assert_cmpint(paste(), ==, SNAPSHOT_FAILED);
    g_assert_cmpuint(commands, ==, 0);
    g_assert_cmpuint(restores, ==, 0);
    check_original();

    reset();
    fail_publish = true;
    g_assert_cmpint(paste(), ==, PASTE_FAILED);
    g_assert_cmpuint(commands, ==, 0);
    check_original();

    reset();
    fail_keys = true;
    g_assert_cmpint(paste(), ==, PASTE_FAILED);
    check_original();

    reset();
    ignore_paste = true;
    g_assert_cmpint(paste(), ==, PASTE_UNCONFIRMED);
    g_assert_cmpuint(commands, ==, 1);
    check_original();
    g_bytes_unref(old[0].binary);
    g_print("Clipboard transaction checks passed\n");
    return 0;
}
