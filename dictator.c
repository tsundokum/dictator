/*
 * dictator — hold a hotkey to dictate, release to transcribe
 * Build with make.
 */

#include "clipboard/clipboard.h"
#include <gio/gio.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <stdatomic.h>
#include <signal.h>


#ifdef USE_X11
#include <X11/Xlib.h>
#include <X11/keysym.h>
#include <X11/XKBlib.h>
#endif

#ifdef USE_EVDEV
#include <libevdev/libevdev.h>
#include <linux/input-event-codes.h>
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#endif

#include <alsa/asoundlib.h>
#include <curl/curl.h>

/* Audio config: 16kHz mono 16-bit — Whisper sweet spot */
#define SAMPLE_RATE  16000
#define CHANNELS     1
#define FRAME_SIZE   2              /* 16-bit = 2 bytes */
#define MAX_SECONDS  300
#define BUF_SAMPLES  (SAMPLE_RATE * MAX_SECONDS)
#define BUF_BYTES    (BUF_SAMPLES * FRAME_SIZE)
#define PERIOD_FRAMES 1024
#define CHUNK_SECONDS 30
#define CHUNK_SAMPLES (SAMPLE_RATE * CHUNK_SECONDS)
#define MIN_RECORDING_MS 150

static int16_t  pcm_buf[BUF_SAMPLES];
static size_t   pcm_pos;           /* samples written */
static atomic_int recording;       /* flag: 1 = keep recording */

static char groq_key[1024];
static atomic_bool quit;

/* ── Backend-agnostic modifier flags ──────────────────────────────── */

#define MOD_SHIFT  (1 << 0)
#define MOD_CTRL   (1 << 1)
#define MOD_ALT    (1 << 2)
#define MOD_SUPER  (1 << 3)

enum action { ACT_COPY, ACT_PASTE, ACT_TRANSLATE };

/* ── Backend detection ────────────────────────────────────────────── */

enum backend { BACKEND_X11, BACKEND_EVDEV };
static enum backend active_backend;

static enum backend detect_backend(void) {
    const char *st = getenv("XDG_SESSION_TYPE");
    if (st && strcmp(st, "wayland") == 0) {
#ifdef USE_EVDEV
        return BACKEND_EVDEV;
#else
        fprintf(stderr, "dictator: Wayland detected but built without evdev support\n");
        return BACKEND_X11;
#endif
    }
    return BACKEND_X11;
}

/* ── Config ─────────────────────────────────────────────────────────── */

struct hotkey {
    char     key_name[64];    /* key name, e.g. "F1" */
    unsigned mod_mask;        /* modifier mask using MOD_* flags */
};

static struct {
    struct hotkey speech2text_key;       /* transcribe + clipboard only */
    struct hotkey speech2text_paste_key;      /* transcribe + clipboard + Ctrl+V */
    struct hotkey speech2text_translate_paste_key;  /* translate to English + clipboard + paste */
    int           notify;         /* 1 = show desktop notifications */
    int           max_duration;   /* recording limit in seconds */
    char          groq_model[64]; /* Groq Whisper model name */
    char          proxy[256];     /* HTTP proxy URL, empty = direct */
} cfg = {
    .speech2text_key      = { .key_name = "F1", .mod_mask = 0 },
    .speech2text_paste_key     = { .key_name = "F1", .mod_mask = MOD_SHIFT },
    .speech2text_translate_paste_key = { .key_name = "F1", .mod_mask = MOD_CTRL },
    .notify        = 1,
    .max_duration  = MAX_SECONDS,
    .groq_model    = "whisper-large-v3",
    .proxy         = "",
};

/* ── Config file loader ─────────────────────────────────────────────── */

static void parse_hotkey(const char *val, struct hotkey *hk) {
    hk->mod_mask = 0;
    char tmp[64];
    snprintf(tmp, sizeof(tmp), "%s", val);
    char *rest = tmp;
    for (;;) {
        if (strncasecmp(rest, "shift+", 6) == 0) {
            hk->mod_mask |= MOD_SHIFT; rest += 6;
        } else if (strncasecmp(rest, "ctrl+", 5) == 0) {
            hk->mod_mask |= MOD_CTRL; rest += 5;
        } else if (strncasecmp(rest, "control+", 8) == 0) {
            hk->mod_mask |= MOD_CTRL; rest += 8;
        } else if (strncasecmp(rest, "alt+", 4) == 0) {
            hk->mod_mask |= MOD_ALT; rest += 4;
        } else if (strncasecmp(rest, "super+", 6) == 0) {
            hk->mod_mask |= MOD_SUPER; rest += 6;
        } else {
            break;
        }
    }
    snprintf(hk->key_name, sizeof(hk->key_name), "%s", rest);
}

static int load_config_file(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return -1;

    char line[256];
    while (fgets(line, sizeof(line), f)) {
        /* strip trailing whitespace */
        size_t len = strlen(line);
        while (len > 0 && (line[len-1] == '\n' || line[len-1] == '\r'
                           || line[len-1] == ' '  || line[len-1] == '\t'))
            line[--len] = '\0';

        /* skip blank lines and comments */
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '\0' || *p == '#') continue;

        /* split on '=' */
        char *eq = strchr(p, '=');
        if (!eq) continue;

        /* key: trim trailing spaces before '=' */
        char *kend = eq - 1;
        while (kend > p && (*kend == ' ' || *kend == '\t')) kend--;
        *(kend + 1) = '\0';
        char *key = p;

        /* value: trim leading spaces after '=' */
        char *val = eq + 1;
        while (*val == ' ' || *val == '\t') val++;

        if (strcmp(key, "speech2text_key") == 0) {
            parse_hotkey(val, &cfg.speech2text_key);
        } else if (strcmp(key, "speech2text_paste_key") == 0) {
            parse_hotkey(val, &cfg.speech2text_paste_key);
        } else if (strcmp(key, "speech2text_translate_paste_key") == 0) {
            parse_hotkey(val, &cfg.speech2text_translate_paste_key);
        } else if (strcmp(key, "notify") == 0) {
            cfg.notify = (strcmp(val, "true") == 0);
        } else if (strcmp(key, "groq_model") == 0) {
            snprintf(cfg.groq_model, sizeof(cfg.groq_model), "%s", val);
        } else if (strcmp(key, "proxy") == 0) {
            snprintf(cfg.proxy, sizeof(cfg.proxy), "%s", val);
        } else if (strcmp(key, "max_duration") == 0) {
            int v = atoi(val);
            if (v < 10) v = 10;
            if (v > MAX_SECONDS) v = MAX_SECONDS;
            cfg.max_duration = v;
        }
        /* old "key" and "autopaste" entries silently ignored */
    }
    fclose(f);
    return 0;
}

#ifndef DICTATOR_CONFIG_FILE
#define DICTATOR_CONFIG_FILE "/etc/dictator.conf"
#endif

static void load_config(void) {
    load_config_file(DICTATOR_CONFIG_FILE); /* missing is fine — defaults apply */
}

/* ── .env loader ────────────────────────────────────────────────────── */

static int load_env(void) {
    FILE *f = fopen(".env", "r");
    if (!f) { fprintf(stderr, "dictator: cannot open .env\n"); return -1; }
    char line[256];
    groq_key[0] = '\0';
    while (fgets(line, sizeof(line), f)) {
        if (g_str_has_prefix(line, "GROQ=")) {
            const char *val = g_strstrip(line + 5);
            if (*val) snprintf(groq_key, sizeof(groq_key), "Authorization: Bearer %s", val);
        }
    }
    fclose(f);
    if (!groq_key[0]) {
        fprintf(stderr, "dictator: need a nonempty GROQ= API key in .env\n");
        return -1;
    }
    return 0;
}

/* ── Notify helper ──────────────────────────────────────────────────── */

/* Keep one sender on the session bus so notification replacements and close
 * requests belong to the same desktop client as the original warning. */
static GDBusConnection *notice_bus;
static GMutex notice_bus_lock;

static GDBusConnection *notification_bus(GError **error) {
    g_mutex_lock(&notice_bus_lock);
    if (notice_bus && g_dbus_connection_is_closed(notice_bus))
        g_clear_object(&notice_bus);
    if (!notice_bus)
        notice_bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, error);
    GDBusConnection *bus = notice_bus ? g_object_ref(notice_bus) : NULL;
    g_mutex_unlock(&notice_bus_lock);
    return bus;
}

static guint32 send_notice(const char *title, const char *message, bool transient,
                           bool urgent, guint32 replaces) {
    if (!cfg.notify) return 0;
    GError *error = NULL;
    GDBusConnection *bus = notification_bus(&error);
    if (bus) {
        GVariantBuilder hints;
        g_variant_builder_init(&hints, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&hints, "{sv}", "transient", g_variant_new_boolean(transient));
        if (urgent)
            g_variant_builder_add(&hints, "{sv}", "urgency", g_variant_new_byte(2));
        char *utf8 = g_utf8_make_valid(message, -1);
        char *body = g_markup_escape_text(utf8, -1);
        GVariant *reply = g_dbus_connection_call_sync(bus, "org.freedesktop.Notifications",
            "/org/freedesktop/Notifications", "org.freedesktop.Notifications", "Notify",
            g_variant_new("(susss@as@a{sv}i)", "Dictator", replaces, "audio-input-microphone",
                          title, body, g_variant_new_strv(NULL, 0), g_variant_builder_end(&hints),
                          urgent ? 0 : (transient ? 2500 : -1)),
            G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 1000, NULL, &error);
        if (reply) {
            g_variant_get(reply, "(u)", &replaces);
            g_variant_unref(reply);
        }
        g_free(body);
        g_free(utf8);
        g_object_unref(bus);
    }
    if (error) {
        fprintf(stderr, "dictator: could not send notification (%s): %s\n", title, error->message);
        g_error_free(error);
    }
    return replaces;
}

static void desktop_notice(const char *title, const char *message, bool transient) {
    send_notice(title, message, transient, false, 0);
}

static void notify(const char *msg) { desktop_notice("Dictator", msg, true); }

/* Only the worker changes the outage. The hotkey thread can redisplay its
 * current warning. Serialize replacements so a stale notice cannot win. */
static GMutex outage_lock;
static GCond retry_wakeup;
static char outage_message[384];
static guint32 outage_notice_id;
static bool restart_required;  /* owned by the worker */

static void show_outage_locked(void) {
    outage_notice_id = send_notice("Dictator — Groq unavailable", outage_message,
                                   false, true, outage_notice_id);
}

static bool recording_paused(void) {
    g_mutex_lock(&outage_lock);
    bool paused = outage_message[0] != '\0';
    if (paused) show_outage_locked();
    g_mutex_unlock(&outage_lock);
    return paused;
}

static void report_outage(const char *message) {
    g_mutex_lock(&outage_lock);
    if (strcmp(message, outage_message) != 0 || (cfg.notify && !outage_notice_id)) {
        g_strlcpy(outage_message, message, sizeof(outage_message));
        show_outage_locked();
    }
    g_mutex_unlock(&outage_lock);
}

static void finish_outage(const char *title, const char *message, bool failed) {
    g_mutex_lock(&outage_lock);
    if (outage_message[0] || failed) {
        send_notice(title, message, !failed, false, outage_notice_id);
        outage_notice_id = 0;
        outage_message[0] = '\0';
    }
    g_mutex_unlock(&outage_lock);
}

/* Called after the input loop, capture thread and worker have all stopped. */
static void close_notifications(void) {
    if (outage_notice_id && notice_bus) {
        GVariant *reply = g_dbus_connection_call_sync(notice_bus, "org.freedesktop.Notifications",
            "/org/freedesktop/Notifications", "org.freedesktop.Notifications", "CloseNotification",
            g_variant_new("(u)", outage_notice_id), G_VARIANT_TYPE_UNIT,
            G_DBUS_CALL_FLAGS_NONE, 1000, NULL, NULL);
        if (reply) g_variant_unref(reply);
    }
    g_clear_object(&notice_bus);
}

/* ── ALSA recording thread ──────────────────────────────────────────── */

static void *record_thread(void *arg) {
    (void)arg;
    snd_pcm_t *pcm;
    int err;

    if ((err = snd_pcm_open(&pcm, "default", SND_PCM_STREAM_CAPTURE, 0)) < 0) {
        fprintf(stderr, "dictator: ALSA open: %s\n", snd_strerror(err));
        return NULL;
    }

    snd_pcm_hw_params_t *params;
    snd_pcm_hw_params_alloca(&params);
    snd_pcm_hw_params_any(pcm, params);
    snd_pcm_hw_params_set_access(pcm, params, SND_PCM_ACCESS_RW_INTERLEAVED);
    snd_pcm_hw_params_set_format(pcm, params, SND_PCM_FORMAT_S16_LE);
    snd_pcm_hw_params_set_channels(pcm, params, CHANNELS);
    unsigned int rate = SAMPLE_RATE;
    snd_pcm_hw_params_set_rate_near(pcm, params, &rate, NULL);
    if (rate != SAMPLE_RATE) {
        fprintf(stderr, "dictator: ALSA rate %u != %d, aborting\n",
                rate, SAMPLE_RATE);
        snd_pcm_close(pcm);
        return NULL;
    }
    snd_pcm_uframes_t period = PERIOD_FRAMES;
    snd_pcm_hw_params_set_period_size_near(pcm, params, &period, NULL);

    if ((err = snd_pcm_hw_params(pcm, params)) < 0) {
        fprintf(stderr, "dictator: ALSA params: %s\n", snd_strerror(err));
        snd_pcm_close(pcm);
        return NULL;
    }

    int warned = 0;
    size_t max_samples = (size_t)(SAMPLE_RATE * cfg.max_duration);
    while (recording && pcm_pos + period <= (snd_pcm_uframes_t)max_samples) {
        snd_pcm_sframes_t n = snd_pcm_readi(pcm, pcm_buf + pcm_pos, period);
        if (n == -EPIPE) {
            snd_pcm_prepare(pcm);
            continue;
        }
        if (n < 0) {
            fprintf(stderr, "dictator: ALSA read: %s\n", snd_strerror((int)n));
            break;
        }
        pcm_pos += (size_t)n;
        if (!warned && pcm_pos >= (size_t)(SAMPLE_RATE * (cfg.max_duration - 10))) {
            char msg[128];
            snprintf(msg, sizeof(msg),
                     "Recording limit approaching (max_duration=%ds)",
                     cfg.max_duration);
            notify(msg);
            warned = 1;
        }
    }
    if (pcm_pos + period > (snd_pcm_uframes_t)max_samples) {
        notify("Recording limit reached — set max_duration in /etc/dictator.conf to increase");
    }

    snd_pcm_close(pcm);
    return NULL;
}

/* The input loop owns the capture buffer. The transcription worker owns a
 * separate copy of each released recording, including its requested action. */
struct recording_job {
    enum action action;
    size_t count;
    int16_t samples[];
};

static GAsyncQueue *job_queue;
static atomic_uint pending_jobs;
static struct recording_job stop_worker;
#define MAX_PENDING_JOBS 8

static bool start_recording(pthread_t *thread) {
    if (recording_paused()) return false;
    if (atomic_load(&pending_jobs) >= MAX_PENDING_JOBS) {
        desktop_notice("Dictator is busy", "Eight recordings are still processing. Try again shortly.", false);
        return false;
    }
    pcm_pos = 0;
    recording = 1;
    int err = pthread_create(thread, NULL, record_thread, NULL);
    if (err) {
        recording = 0;
        fprintf(stderr, "dictator: recording thread: %s\n", strerror(err));
        notify("Failed to start recording");
        return false;
    }
    notify("Recording...");
    return true;
}

/* ── WAV builder (in-memory) ────────────────────────────────────────── */

static size_t build_wav(const int16_t *samples, size_t num_samples, uint8_t **out) {
    size_t data_bytes = num_samples * FRAME_SIZE;
    size_t total = 44 + data_bytes;
    uint8_t *wav = malloc(total);
    if (!wav) return 0;

    uint32_t u32;
    uint16_t u16;

    memcpy(wav, "RIFF", 4);
    u32 = (uint32_t)(total - 8);    memcpy(wav + 4, &u32, 4);
    memcpy(wav + 8, "WAVE", 4);
    memcpy(wav + 12, "fmt ", 4);
    u32 = 16;                        memcpy(wav + 16, &u32, 4);
    u16 = 1;                         memcpy(wav + 20, &u16, 2); /* PCM */
    u16 = CHANNELS;                  memcpy(wav + 22, &u16, 2);
    u32 = SAMPLE_RATE;               memcpy(wav + 24, &u32, 4);
    u32 = SAMPLE_RATE * CHANNELS * FRAME_SIZE;
                                     memcpy(wav + 28, &u32, 4); /* byte rate */
    u16 = CHANNELS * FRAME_SIZE;     memcpy(wav + 32, &u16, 2); /* block align */
    u16 = 16;                        memcpy(wav + 34, &u16, 2); /* bits/sample */
    memcpy(wav + 36, "data", 4);
    u32 = (uint32_t)data_bytes;      memcpy(wav + 40, &u32, 4);
    memcpy(wav + 44, samples, data_bytes);

    *out = wav;
    return total;
}

/* ── curl write callback ────────────────────────────────────────────── */

struct response { char *data; size_t len; };
enum request_status { REQUEST_OK, RETRY, REJECTED, NEEDS_RESTART };

struct request_error {
    enum request_status status;
    char reason[192];
    curl_off_t retry_after;
};

static size_t write_cb(void *ptr, size_t size, size_t nmemb, void *userp) {
    size_t bytes = size * nmemb;
    struct response *r = userp;
    char *tmp = realloc(r->data, r->len + bytes + 1);
    if (!tmp) return 0;
    r->data = tmp;
    memcpy(r->data + r->len, ptr, bytes);
    r->len += bytes;
    r->data[r->len] = '\0';
    return bytes;
}

static enum request_status http_status(long code) {
    switch (code) {
    case 408: case 429: case 498: case 500: case 502: case 503: case 504:
        return RETRY;
    case 401: case 403: case 407:
        return NEEDS_RESTART;
    default:
        return REJECTED;
    }
}

static enum request_status transport_status(CURL *curl G_GNUC_UNUSED, CURLcode code) {
    switch (code) {
    case CURLE_COULDNT_RESOLVE_PROXY: case CURLE_COULDNT_RESOLVE_HOST:
    case CURLE_COULDNT_CONNECT: case CURLE_OPERATION_TIMEDOUT:
    case CURLE_SEND_ERROR: case CURLE_RECV_ERROR: case CURLE_PARTIAL_FILE:
    case CURLE_GOT_NOTHING: case CURLE_SSL_CONNECT_ERROR:
        return RETRY;
#if LIBCURL_VERSION_NUM >= 0x074900
    case CURLE_PROXY: {
        long detail = CURLPX_OK;
        curl_easy_getinfo(curl, CURLINFO_PROXY_ERROR, &detail);
        switch (detail) {
        case CURLPX_CLOSED: case CURLPX_RESOLVE_HOST:
        case CURLPX_RECV_ADDRESS: case CURLPX_RECV_AUTH: case CURLPX_RECV_CONNECT:
        case CURLPX_RECV_REQACK: case CURLPX_SEND_AUTH: case CURLPX_SEND_CONNECT:
        case CURLPX_SEND_REQUEST: case CURLPX_REPLY_CONNECTION_REFUSED:
        case CURLPX_REPLY_GENERAL_SERVER_FAILURE: case CURLPX_REPLY_HOST_UNREACHABLE:
        case CURLPX_REPLY_NETWORK_UNREACHABLE: case CURLPX_REPLY_TTL_EXPIRED:
            return RETRY;
        default:
            return NEEDS_RESTART;
        }
    }
#endif
    case CURLE_PEER_FAILED_VERIFICATION: case CURLE_SSL_CACERT_BADFILE:
    case CURLE_SSL_CERTPROBLEM: case CURLE_SSL_ISSUER_ERROR:
        return NEEDS_RESTART;
    default:
        return REJECTED;
    }
}

static int cancel_on_shutdown(void *unused, curl_off_t dt, curl_off_t dn,
                              curl_off_t ut, curl_off_t un) {
    (void)unused; (void)dt; (void)dn; (void)ut; (void)un;
    return quit;
}

/* ── Groq Whisper API ──────────────────────────────────────────────── */

static char *groq_audio(uint8_t *wav, size_t wav_len, const char *endpoint,
                        struct request_error *error) {
    CURL *curl = curl_easy_init();
    if (!curl) return NULL;

    struct response resp = {0};
    struct curl_slist *headers = curl_slist_append(NULL, groq_key);
    curl_mime *mime = curl_mime_init(curl);
    if (!headers || !mime) goto cleanup;

    curl_mimepart *file = curl_mime_addpart(mime);
    curl_mimepart *model = curl_mime_addpart(mime);
    curl_mimepart *format = curl_mime_addpart(mime);
    if (!file || !model || !format ||
        curl_mime_name(file, "file") || curl_mime_data(file, (const char *)wav, wav_len) ||
        curl_mime_filename(file, "audio.wav") || curl_mime_type(file, "audio/wav") ||
        curl_mime_name(model, "model") || curl_mime_data(model, cfg.groq_model, CURL_ZERO_TERMINATED) ||
        curl_mime_name(format, "response_format") || curl_mime_data(format, "text", CURL_ZERO_TERMINATED))
        goto cleanup;

    curl_easy_setopt(curl, CURLOPT_URL, endpoint);
    curl_easy_setopt(curl, CURLOPT_MIMEPOST, mime);

    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 120L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, cancel_on_shutdown);
    if (cfg.proxy[0]) curl_easy_setopt(curl, CURLOPT_PROXY, cfg.proxy);
#ifdef DICTATOR_TEST_CA_FILE
    curl_easy_setopt(curl, CURLOPT_CAINFO, DICTATOR_TEST_CA_FILE);
#endif
    CURLcode code = curl_easy_perform(curl);
    long http = 0, tunnel = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http);
    curl_easy_getinfo(curl, CURLINFO_HTTP_CONNECTCODE, &tunnel);
    curl_easy_getinfo(curl, CURLINFO_RETRY_AFTER, &error->retry_after);
    if (tunnel >= 300) {
        error->status = http_status(tunnel);
        snprintf(error->reason, sizeof(error->reason), "Proxy returned HTTP %ld", tunnel);
    } else if (http >= 300) {
        error->status = http_status(http);
        if (resp.len) fprintf(stderr, "dictator: Groq HTTP %ld: %.1024s\n", http, resp.data);
        snprintf(error->reason, sizeof(error->reason), "Groq returned HTTP %ld%s", http,
                 http == 401 ? " (invalid API key)" : http == 429 ? " (rate limit)" : "");
    } else if (code != CURLE_OK) {
        error->status = transport_status(curl, code);
        snprintf(error->reason, sizeof(error->reason), "Groq: %s", curl_easy_strerror(code));
    } else if (http < 200 || !resp.data) {
        g_strlcpy(error->reason, "Groq returned an empty response", sizeof(error->reason));
    } else {
        error->status = REQUEST_OK;
        g_strstrip(resp.data);
    }

cleanup:
    curl_mime_free(mime);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    if (error->status == REQUEST_OK) return resp.data;
    free(resp.data);
    return NULL;
}

static char *transcribe_chunk(uint8_t *wav, size_t wav_len, enum action action) {
    const char *endpoint = action == ACT_TRANSLATE
        ? "https://api.groq.com/openai/v1/audio/translations"
        : "https://api.groq.com/openai/v1/audio/transcriptions";
    while (!quit) {
        struct request_error error = { REJECTED, "Could not start Groq request", 0 };
        char *text = groq_audio(wav, wav_len, endpoint, &error);
        if (quit) { free(text); return NULL; }
        if (text) {
            finish_outage("Dictator", "Groq is back. You can dictate again.", false);
            return text;
        }
        char message[sizeof(outage_message)];
        if (error.status == REJECTED) {
            snprintf(message, sizeof(message), "%s. Could not transcribe this recording.", error.reason);
            fprintf(stderr, "dictator: %s\n", message);
            finish_outage("Dictator — recording failed", message, true);
            return NULL;
        }
        if (error.status == NEEDS_RESTART) {
            restart_required = true;
            snprintf(message, sizeof(message),
                     "%s. New recordings are paused. Correct the configuration and restart Dictator. "
                     "Restarting clears pending audio.",
                     error.reason);
            fprintf(stderr, "dictator: %s\n", message);
            report_outage(message);
            return NULL;
        }
        curl_off_t delay = MAX(error.retry_after, 3);
        snprintf(message, sizeof(message),
                 "%s. Your recording is in memory. Retrying in %" CURL_FORMAT_CURL_OFF_T
                 " seconds. New recordings are paused.", error.reason, delay);
        fprintf(stderr, "dictator: %s\n", message);
        gint64 now = g_get_monotonic_time();
        gint64 deadline = now + MIN(delay, (G_MAXINT64 - now) / G_USEC_PER_SEC) * G_USEC_PER_SEC;
        report_outage(message);
        g_mutex_lock(&outage_lock);
        while (!quit && g_cond_wait_until(&retry_wakeup, &outage_lock, deadline)) {}
        g_mutex_unlock(&outage_lock);
    }
    return NULL;
}

/* ── Clipboard + paste ──────────────────────────────────────────────── */

static bool copy_text(const char *text) {
    static const char *const wayland[] = {"wl-copy", "wl-copy --primary"};
    static const char *const x11[] = {"xclip -selection clipboard", "xclip -selection primary"};
    const char *const *commands = active_backend == BACKEND_EVDEV ? wayland : x11;
    for (int i = 0; i < SELECTION_COUNT; i++) {
        FILE *p = popen(commands[i], "w");
        if (!p) return i == PRIMARY;
        size_t len = strlen(text);
        bool written = fwrite(text, 1, len, p) == len;
        /* Some Wayland compositors only provide the regular clipboard. */
        if (pclose(p) != 0 || !written) return i == PRIMARY;
    }
    return true;
}

static void deliver_text(const char *text, enum action act) {
    /* Flush the transcript even if a clipboard owner or the key tool fails. */
    printf("dictator: %s\n", text);
    fflush(stdout);
    if (act == ACT_COPY) {
        notify(copy_text(text) ? "Done — copied to clipboard" : "Copy failed — transcript in service log");
        return;
    }
    enum paste_result result = preserved_paste(text, active_backend == BACKEND_EVDEV);
    const char *message;
    switch (result) {
    case PASTE_SENT:
        message = act == ACT_TRANSLATE ? "Translation — paste sent" : "Paste sent";
        break;
    case SNAPSHOT_FAILED: message = "Could not preserve clipboard — transcript in service log"; break;
    case PASTE_UNCONFIRMED: message = "Paste unconfirmed — transcript in service log"; break;
    case RESTORE_FAILED: message = "Clipboard restoration failed — transcript in service log"; break;
    default: message = "Paste failed — transcript in service log"; break;
    }
    if (result != PASTE_SENT) fprintf(stderr, "dictator: %s\n", message);
    notify(message);
}

/* ── Signal handling ─────────────────────────────────────────────────── */

static void handle_signal(int sig) {
    (void)sig;
    quit = 1;
}

/* ── Shared post-recording logic ─────────────────────────────────────── */

static char *transcribe_recording(const int16_t *samples, size_t count, enum action action) {
    GString *result = g_string_new(NULL);
    for (size_t offset = 0; offset < count; offset += CHUNK_SAMPLES) {
        uint8_t *wav = NULL;
        size_t wav_len = build_wav(samples + offset, MIN(count - offset, CHUNK_SAMPLES), &wav);
        if (!wav_len) {
            notify("WAV build failed");
            g_string_free(result, TRUE);
            return NULL;
        }
        char *text = transcribe_chunk(wav, wav_len, action);
        free(wav);
        if (!text) {
            g_string_free(result, TRUE);
            return NULL;
        }
        if (*text) {
            if (result->len) g_string_append_c(result, ' ');
            g_string_append(result, text);
        }
        free(text);
    }
    return g_string_free(result, FALSE);
}

static void process_recording(struct recording_job *job) {
    if (quit) return;
    char *text = transcribe_recording(job->samples, job->count, job->action);
    if (text && !quit) {
        if (*text) deliver_text(text, job->action);
        else notify("No text returned");
    }
    g_free(text);
}

static gpointer transcription_worker(gpointer unused) {
    (void)unused;
    for (;;) {
        struct recording_job *job = g_async_queue_pop(job_queue);
        if (job == &stop_worker) return NULL;
        process_recording(job);
        if (restart_required) {
            /* Preserve this job and queued audio until service shutdown. */
            g_mutex_lock(&outage_lock);
            while (!quit) g_cond_wait(&retry_wakeup, &outage_lock);
            g_mutex_unlock(&outage_lock);
        }
        g_free(job);
        atomic_fetch_sub(&pending_jobs, 1);
    }
}

/* Look for 60 ms of sustained sound above the quiet background. Subtract the
 * mean of each 20 ms frame so microphone DC offset does not count as sound. */
static bool has_audible_signal(const int16_t *samples, size_t count) {
    const int frame = SAMPLE_RATE / 50;
    const int min_power = 24 * 24, max_power = 160 * 160;
    int quietest = max_power, sustained = 0, previous = 0, before_previous = 0;
    for (size_t end = frame; end <= count; end += frame) {
        int64_t sum = 0, squares = 0;
        for (size_t i = end - frame; i < end; i++) {
            int sample = samples[i];
            sum += sample;
            squares += sample * sample;
        }
        int power = (squares - sum * sum / frame) / frame;
        if (end >= 3 * (size_t)frame) {
            quietest = MIN(quietest, MAX(power, MAX(previous, before_previous)));
            sustained = MAX(sustained, MIN(power, MIN(previous, before_previous)));
            /* Require a 6 dB rise above the quiet background. Bound the threshold
             * so a word that fills the recording can pass without a silent lead-in. */
            if (sustained >= CLAMP(4 * quietest, min_power, max_power)) return true;
        }
        before_previous = previous;
        previous = power;
    }
    return false;
}

static void submit_recording(enum action action) {
    if (!pcm_pos) {
        notify("No audio captured");
        return;
    }
    bool tap = pcm_pos < SAMPLE_RATE * MIN_RECORDING_MS / 1000;
    if (tap || !has_audible_signal(pcm_buf, pcm_pos)) {
        fprintf(stderr, "dictator: recording canceled (%zu ms): %s\n",
                pcm_pos / (SAMPLE_RATE / 1000), tap ? "too short" : "no speech detected");
        notify("Recording canceled. No speech detected.");
        return;
    }
    size_t bytes = pcm_pos * sizeof(*pcm_buf);
    struct recording_job *job = g_try_malloc(sizeof(*job) + bytes);
    if (!job) {
        desktop_notice("Dictator — recording failed", "Insufficient memory to submit the recording.", false);
        return;
    }
    job->action = action;
    job->count = pcm_pos;
    memcpy(job->samples, pcm_buf, bytes);
    fprintf(stderr, "dictator: captured %zu samples (%.1fs)\n", pcm_pos, (double)pcm_pos / SAMPLE_RATE);
    unsigned ahead = atomic_fetch_add(&pending_jobs, 1);
    g_async_queue_push(job_queue, job);
    if (ahead) notify("Recording queued for transcription");
}

/* ── Hotkey display helper ───────────────────────────────────────────── */

static void print_hotkey(const struct hotkey *hk, char *buf, size_t len) {
    snprintf(buf, len, "%s%s%s%s%s",
             (hk->mod_mask & MOD_SHIFT) ? "Shift+" : "",
             (hk->mod_mask & MOD_CTRL)  ? "Ctrl+"  : "",
             (hk->mod_mask & MOD_ALT)   ? "Alt+"   : "",
             (hk->mod_mask & MOD_SUPER) ? "Super+" : "",
             hk->key_name);
}

/* ── X11 hotkey grab helpers ─────────────────────────────────────────── */

#ifdef USE_X11

static unsigned mod_to_x11(unsigned mod) {
    unsigned x = 0;
    if (mod & MOD_SHIFT) x |= ShiftMask;
    if (mod & MOD_CTRL)  x |= ControlMask;
    if (mod & MOD_ALT)   x |= Mod1Mask;
    if (mod & MOD_SUPER) x |= Mod4Mask;
    return x;
}

static const unsigned int lock_combos[] = {0, Mod2Mask, LockMask, Mod2Mask | LockMask};
#define N_LOCK_COMBOS (sizeof(lock_combos)/sizeof(lock_combos[0]))

static void grab_hotkey(Display *dpy, Window root, KeyCode kc, unsigned mod) {
    unsigned xmod = mod_to_x11(mod);
    for (size_t i = 0; i < N_LOCK_COMBOS; i++)
        XGrabKey(dpy, kc, xmod | lock_combos[i], root,
                 False, GrabModeAsync, GrabModeAsync);
}

static void ungrab_hotkey(Display *dpy, Window root, KeyCode kc, unsigned mod) {
    unsigned xmod = mod_to_x11(mod);
    for (size_t i = 0; i < N_LOCK_COMBOS; i++)
        XUngrabKey(dpy, kc, xmod | lock_combos[i], root);
}

static int run_x11(void) {
    Display *dpy = XOpenDisplay(NULL);
    if (!dpy) { fprintf(stderr, "dictator: cannot open display\n"); return 1; }
    XkbSetDetectableAutoRepeat(dpy, True, NULL);

    /* Resolve speech2text_key */
    KeySym copy_ks = XStringToKeysym(cfg.speech2text_key.key_name);
    if (copy_ks == NoSymbol) {
        fprintf(stderr, "dictator: unknown speech2text_key '%s'\n", cfg.speech2text_key.key_name);
        XCloseDisplay(dpy);
        return 1;
    }
    /* Resolve speech2text_paste_key */
    KeySym paste_ks = XStringToKeysym(cfg.speech2text_paste_key.key_name);
    if (paste_ks == NoSymbol) {
        fprintf(stderr, "dictator: unknown speech2text_paste_key '%s'\n", cfg.speech2text_paste_key.key_name);
        XCloseDisplay(dpy);
        return 1;
    }
    /* Resolve speech2text_translate_paste_key */
    KeySym translate_ks = XStringToKeysym(cfg.speech2text_translate_paste_key.key_name);
    if (translate_ks == NoSymbol) {
        fprintf(stderr, "dictator: unknown speech2text_translate_paste_key '%s'\n", cfg.speech2text_translate_paste_key.key_name);
        XCloseDisplay(dpy);
        return 1;
    }

    Window root = DefaultRootWindow(dpy);
    KeyCode copy_kc      = XKeysymToKeycode(dpy, copy_ks);
    KeyCode paste_kc     = XKeysymToKeycode(dpy, paste_ks);
    KeyCode translate_kc = XKeysymToKeycode(dpy, translate_ks);
    if (!copy_kc) {
        fprintf(stderr, "dictator: speech2text_key '%s' has no keycode in X11 keymap\n",
                cfg.speech2text_key.key_name);
        XCloseDisplay(dpy);
        return 1;
    }
    if (!paste_kc) {
        fprintf(stderr, "dictator: speech2text_paste_key '%s' has no keycode in X11 keymap\n",
                cfg.speech2text_paste_key.key_name);
        XCloseDisplay(dpy);
        return 1;
    }
    if (!translate_kc) {
        fprintf(stderr, "dictator: speech2text_translate_paste_key '%s' has no keycode in X11 keymap\n",
                cfg.speech2text_translate_paste_key.key_name);
        XCloseDisplay(dpy);
        return 1;
    }

    unsigned copy_xmod      = mod_to_x11(cfg.speech2text_key.mod_mask);
    unsigned paste_xmod     = mod_to_x11(cfg.speech2text_paste_key.mod_mask);
    unsigned translate_xmod = mod_to_x11(cfg.speech2text_translate_paste_key.mod_mask);

    grab_hotkey(dpy, root, copy_kc,      cfg.speech2text_key.mod_mask);
    grab_hotkey(dpy, root, paste_kc,     cfg.speech2text_paste_key.mod_mask);
    grab_hotkey(dpy, root, translate_kc, cfg.speech2text_translate_paste_key.mod_mask);

    char copy_str[128], paste_str[128], translate_str[128];
    print_hotkey(&cfg.speech2text_key,      copy_str,      sizeof(copy_str));
    print_hotkey(&cfg.speech2text_paste_key,     paste_str,     sizeof(paste_str));
    print_hotkey(&cfg.speech2text_translate_paste_key, translate_str,  sizeof(translate_str));
    printf("dictator: ready (X11) — hold %s to copy, %s to paste, %s to translate\n",
           copy_str, paste_str, translate_str);

    pthread_t tid;
    int is_recording = 0;
    enum action active_action = ACT_COPY;
    KeyCode active_kc = 0;
    bool refused_keys[256] = {false};

    int xfd = ConnectionNumber(dpy);
    XFlush(dpy); /* flush grab requests before entering poll loop */
    while (!quit) {
        /* Poll X fd with timeout so we can check quit flag */
        struct pollfd xpfd = { .fd = xfd, .events = POLLIN };
        int pr = poll(&xpfd, 1, 200);
        if (pr <= 0) continue;
        while (XEventsQueued(dpy, QueuedAfterReading) > 0 && !quit) {
            XEvent ev;
            XNextEvent(dpy, &ev);

            if (ev.type == KeyRelease) refused_keys[ev.xkey.keycode] = false;
            if (ev.type == KeyPress && !is_recording && !refused_keys[ev.xkey.keycode]) {
                /* Strip lock-key bits to match our configured modifiers */
                unsigned clean = ev.xkey.state & ~(Mod2Mask | LockMask);

                if (ev.xkey.keycode == translate_kc &&
                    clean == translate_xmod) {
                    active_action = ACT_TRANSLATE;
                    active_kc = translate_kc;
                } else if (ev.xkey.keycode == paste_kc &&
                    clean == paste_xmod) {
                    active_action = ACT_PASTE;
                    active_kc = paste_kc;
                } else if (ev.xkey.keycode == copy_kc &&
                           clean == copy_xmod) {
                    active_action = ACT_COPY;
                    active_kc = copy_kc;
                } else {
                    continue;
                }

                is_recording = start_recording(&tid);
                refused_keys[active_kc] = !is_recording;
            }
            else if (ev.type == KeyRelease && is_recording &&
                     ev.xkey.keycode == active_kc) {
                recording = 0;
                pthread_join(tid, NULL);
                is_recording = 0;
                submit_recording(active_action);
            }
        }
    }

    if (is_recording) {
        recording = 0;
        pthread_join(tid, NULL);
    }
    ungrab_hotkey(dpy, root, copy_kc,      cfg.speech2text_key.mod_mask);
    ungrab_hotkey(dpy, root, paste_kc,     cfg.speech2text_paste_key.mod_mask);
    ungrab_hotkey(dpy, root, translate_kc, cfg.speech2text_translate_paste_key.mod_mask);
    XCloseDisplay(dpy);
    return 0;
}

#endif /* USE_X11 */

/* ── Evdev backend ───────────────────────────────────────────────────── */

#ifdef USE_EVDEV

/* Key name -> evdev keycode lookup table */
static const struct {
    const char *name;
    unsigned    code;
} evdev_key_table[] = {
    {"F1",  KEY_F1},  {"F2",  KEY_F2},  {"F3",  KEY_F3},  {"F4",  KEY_F4},
    {"F5",  KEY_F5},  {"F6",  KEY_F6},  {"F7",  KEY_F7},  {"F8",  KEY_F8},
    {"F9",  KEY_F9},  {"F10", KEY_F10}, {"F11", KEY_F11}, {"F12", KEY_F12},
    {"F13", KEY_F13}, {"F14", KEY_F14}, {"F15", KEY_F15}, {"F16", KEY_F16},
    {"F17", KEY_F17}, {"F18", KEY_F18}, {"F19", KEY_F19}, {"F20", KEY_F20},
    {"F21", KEY_F21}, {"F22", KEY_F22}, {"F23", KEY_F23}, {"F24", KEY_F24},
    {"space", KEY_SPACE}, {"Space", KEY_SPACE},
    {"Return", KEY_ENTER}, {"return", KEY_ENTER},
    {"Tab", KEY_TAB}, {"tab", KEY_TAB},
    {"Escape", KEY_ESC}, {"escape", KEY_ESC},
    {"BackSpace", KEY_BACKSPACE}, {"backspace", KEY_BACKSPACE},
    {"Delete", KEY_DELETE}, {"delete", KEY_DELETE},
    {"Home", KEY_HOME}, {"End", KEY_END},
    {"Prior", KEY_PAGEUP}, {"Next", KEY_PAGEDOWN},
    {"Up", KEY_UP}, {"Down", KEY_DOWN}, {"Left", KEY_LEFT}, {"Right", KEY_RIGHT},
    {"a", KEY_A}, {"b", KEY_B}, {"c", KEY_C}, {"d", KEY_D},
    {"e", KEY_E}, {"f", KEY_F}, {"g", KEY_G}, {"h", KEY_H},
    {"i", KEY_I}, {"j", KEY_J}, {"k", KEY_K}, {"l", KEY_L},
    {"m", KEY_M}, {"n", KEY_N}, {"o", KEY_O}, {"p", KEY_P},
    {"q", KEY_Q}, {"r", KEY_R}, {"s", KEY_S}, {"t", KEY_T},
    {"u", KEY_U}, {"v", KEY_V}, {"w", KEY_W}, {"x", KEY_X},
    {"y", KEY_Y}, {"z", KEY_Z},
    {"0", KEY_0}, {"1", KEY_1}, {"2", KEY_2}, {"3", KEY_3},
    {"4", KEY_4}, {"5", KEY_5}, {"6", KEY_6}, {"7", KEY_7},
    {"8", KEY_8}, {"9", KEY_9},
    {"minus", KEY_MINUS}, {"equal", KEY_EQUAL},
    {"bracketleft", KEY_LEFTBRACE}, {"bracketright", KEY_RIGHTBRACE},
    {"semicolon", KEY_SEMICOLON}, {"apostrophe", KEY_APOSTROPHE},
    {"grave", KEY_GRAVE}, {"backslash", KEY_BACKSLASH},
    {"comma", KEY_COMMA}, {"period", KEY_DOT}, {"slash", KEY_SLASH},
    {NULL, 0}
};

static int keyname_to_evdev(const char *name) {
    for (int i = 0; evdev_key_table[i].name; i++) {
        if (strcasecmp(name, evdev_key_table[i].name) == 0)
            return (int)evdev_key_table[i].code;
    }
    return -1;
}

/* Evdev keyboard device discovery */
static struct libevdev *open_keyboard_device(void) {
    DIR *dir = opendir("/dev/input");
    if (!dir) {
        fprintf(stderr, "dictator: cannot open /dev/input\n");
        return NULL;
    }

    struct libevdev *dev = NULL;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (strncmp(ent->d_name, "event", 5) != 0) continue;

        char path[280];
        snprintf(path, sizeof(path), "/dev/input/%s", ent->d_name);

        int fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd < 0) continue;

        struct libevdev *candidate = NULL;
        if (libevdev_new_from_fd(fd, &candidate) < 0) {
            close(fd);
            continue;
        }

        /* Pick first device with EV_KEY + KEY_A (filters mice, power buttons) */
        if (libevdev_has_event_type(candidate, EV_KEY) &&
            libevdev_has_event_code(candidate, EV_KEY, KEY_A)) {
            dev = candidate;
            break;
        }

        libevdev_free(candidate);
        close(fd);
    }
    closedir(dir);

    if (!dev)
        fprintf(stderr, "dictator: no keyboard device found in /dev/input/\n"
                        "  Ensure you are in the 'input' group: sudo usermod -aG input $USER\n");
    return dev;
}

/* Evdev modifier state tracking */
static unsigned evdev_mod_state;

static void update_mod_state(unsigned code, int pressed) {
    unsigned bit = 0;
    switch (code) {
        case KEY_LEFTSHIFT: case KEY_RIGHTSHIFT: bit = MOD_SHIFT; break;
        case KEY_LEFTCTRL:  case KEY_RIGHTCTRL:  bit = MOD_CTRL;  break;
        case KEY_LEFTALT:   case KEY_RIGHTALT:   bit = MOD_ALT;   break;
        case KEY_LEFTMETA:  case KEY_RIGHTMETA:  bit = MOD_SUPER; break;
    }
    if (bit) {
        if (pressed) evdev_mod_state |= bit; else evdev_mod_state &= ~bit;
    }
}

static int run_evdev(void) {
    /* Resolve keycodes from config */
    int copy_code = keyname_to_evdev(cfg.speech2text_key.key_name);
    if (copy_code < 0) {
        fprintf(stderr, "dictator: unknown speech2text_key '%s' for evdev\n",
                cfg.speech2text_key.key_name);
        return 1;
    }
    int paste_code = keyname_to_evdev(cfg.speech2text_paste_key.key_name);
    if (paste_code < 0) {
        fprintf(stderr, "dictator: unknown speech2text_paste_key '%s' for evdev\n",
                cfg.speech2text_paste_key.key_name);
        return 1;
    }
    int translate_code = keyname_to_evdev(cfg.speech2text_translate_paste_key.key_name);
    if (translate_code < 0) {
        fprintf(stderr, "dictator: unknown speech2text_translate_paste_key '%s' for evdev\n",
                cfg.speech2text_translate_paste_key.key_name);
        return 1;
    }

    struct libevdev *dev = open_keyboard_device();
    if (!dev) return 1;

    int fd = libevdev_get_fd(dev);

    char copy_str[128], paste_str[128], translate_str[128];
    print_hotkey(&cfg.speech2text_key,      copy_str,      sizeof(copy_str));
    print_hotkey(&cfg.speech2text_paste_key,     paste_str,     sizeof(paste_str));
    print_hotkey(&cfg.speech2text_translate_paste_key, translate_str,  sizeof(translate_str));
    printf("dictator: ready (evdev/Wayland) — hold %s to copy, %s to paste, %s to translate\n",
           copy_str, paste_str, translate_str);

    pthread_t tid;
    int is_recording = 0;
    enum action active_action = ACT_COPY;
    int active_code = 0;

    struct pollfd pfd = { .fd = fd, .events = POLLIN };

    while (!quit) {
        int ret = poll(&pfd, 1, 200); /* 200ms timeout to check quit */
        if (ret <= 0) continue;

        struct input_event ev;
        int rc;
        while ((rc = libevdev_next_event(dev, LIBEVDEV_READ_FLAG_NORMAL, &ev))
               == LIBEVDEV_READ_STATUS_SUCCESS ||
               rc == LIBEVDEV_READ_STATUS_SYNC) {
            if (ev.type != EV_KEY) continue;

            /* Update modifier state for all key events */
            update_mod_state(ev.code, ev.value != 0);

            if (ev.value == 1 && !is_recording) {
                /* Key press (not repeat) */
                int matched = 0;
                if ((int)ev.code == translate_code &&
                    evdev_mod_state == cfg.speech2text_translate_paste_key.mod_mask) {
                    active_action = ACT_TRANSLATE;
                    active_code = translate_code;
                    matched = 1;
                } else if ((int)ev.code == paste_code &&
                    evdev_mod_state == cfg.speech2text_paste_key.mod_mask) {
                    active_action = ACT_PASTE;
                    active_code = paste_code;
                    matched = 1;
                } else if ((int)ev.code == copy_code &&
                           evdev_mod_state == cfg.speech2text_key.mod_mask) {
                    active_action = ACT_COPY;
                    active_code = copy_code;
                    matched = 1;
                }
                if (!matched) continue;

                is_recording = start_recording(&tid);
            }
            else if (ev.value == 0 && is_recording &&
                     (int)ev.code == active_code) {
                /* Key release */
                recording = 0;
                pthread_join(tid, NULL);
                is_recording = 0;
                submit_recording(active_action);
            }
        }
    }

    if (is_recording) {
        recording = 0;
        pthread_join(tid, NULL);
    }
    libevdev_free(dev);
    close(fd);
    return 0;
}

#endif /* USE_EVDEV */

/* ── Main ───────────────────────────────────────────────────────────── */

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "--clipboard-helper"))
        return clipboard_helper(!strcmp(argv[2], "wayland"));
    setvbuf(stdout, NULL, _IOLBF, 0);
    load_config();
    if (load_env() < 0) return 1;
    curl_global_init(CURL_GLOBAL_ALL);

    signal(SIGINT,  handle_signal);
    signal(SIGTERM, handle_signal);

    active_backend = detect_backend();
    job_queue = g_async_queue_new();
    GError *error = NULL;
    GThread *worker = g_thread_try_new("transcription", transcription_worker, NULL, &error);
    if (!worker) {
        fprintf(stderr, "dictator: could not start transcription worker: %s\n", error->message);
        g_error_free(error);
        g_async_queue_unref(job_queue);
        curl_global_cleanup();
        return 1;
    }

    int rc = 1;
    switch (active_backend) {
#ifdef USE_X11
    case BACKEND_X11:
        rc = run_x11();
        break;
#endif
#ifdef USE_EVDEV
    case BACKEND_EVDEV:
        rc = run_evdev();
        break;
#endif
    default:
        fprintf(stderr, "dictator: no backend available for this session type\n");
        break;
    }

    g_mutex_lock(&outage_lock);
    quit = true;
    g_cond_signal(&retry_wakeup);
    g_mutex_unlock(&outage_lock);
    g_async_queue_push(job_queue, &stop_worker);
    g_thread_join(worker);
    close_notifications();
    g_async_queue_unref(job_queue);
    curl_global_cleanup();
    printf("dictator: shutdown\n");
    return rc;
}
