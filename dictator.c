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

static int16_t  pcm_buf[BUF_SAMPLES];
static size_t   pcm_pos;           /* samples written */
static atomic_int recording;       /* flag: 1 = keep recording */

static char groq_key[1024];
static char aai_key[1024];
static int  have_groq, have_aai;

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
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "GROQ=", 5) == 0) {
            char *val = line + 5;
            val[strcspn(val, "\r\n")] = '\0';
            snprintf(groq_key, sizeof(groq_key), "Authorization: Bearer %s", val);
            have_groq = 1;
        } else if (strncmp(line, "ASSEMBLYAI=", 11) == 0) {
            char *val = line + 11;
            val[strcspn(val, "\r\n")] = '\0';
            snprintf(aai_key, sizeof(aai_key), "Authorization: %s", val);
            have_aai = 1;
        }
    }
    fclose(f);
    if (!have_groq && !have_aai) {
        fprintf(stderr, "dictator: need GROQ= or ASSEMBLYAI= in .env\n");
        return -1;
    }
    return 0;
}

/* ── Notify helper ──────────────────────────────────────────────────── */

static void desktop_notice(const char *title, const char *message, bool transient) {
    if (!cfg.notify) return;
    GError *error = NULL;
    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &error);
    if (bus) {
        GVariantBuilder hints;
        g_variant_builder_init(&hints, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&hints, "{sv}", "transient", g_variant_new_boolean(transient));
        char *utf8 = g_utf8_make_valid(message, -1);
        char *body = g_markup_escape_text(utf8, -1);
        GVariant *reply = g_dbus_connection_call_sync(bus, "org.freedesktop.Notifications",
            "/org/freedesktop/Notifications", "org.freedesktop.Notifications", "Notify",
            g_variant_new("(susss@as@a{sv}i)", "Dictator", 0u, "audio-input-microphone",
                          title, body, g_variant_new_strv(NULL, 0), g_variant_builder_end(&hints),
                          transient ? 2500 : -1),
            G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 1000, NULL, &error);
        if (reply) g_variant_unref(reply);
        g_free(body);
        g_free(utf8);
        g_object_unref(bus);
    }
    if (error) {
        fprintf(stderr, "dictator: could not send notification (%s): %s\n", title, error->message);
        g_error_free(error);
    }
}

static void notify(const char *msg) { desktop_notice("Dictator", msg, true); }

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

static size_t build_wav(int16_t *samples, size_t num_samples, uint8_t **out) {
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
struct provider_error { char reason[192]; };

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

/* ── Minimal JSON string extraction ─────────────────────────────────── */

/* Decode a hex digit, returns -1 on invalid input */
static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Parse \uXXXX at *p (p points past the 'u'), returns codepoint, advances *p */
static uint32_t parse_u_escape(char **p) {
    uint32_t cp = 0;
    for (int i = 0; i < 4; i++) {
        int v = hexval((*p)[i]);
        if (v < 0) return 0xFFFD;
        cp = (cp << 4) | (uint32_t)v;
    }
    *p += 4;
    return cp;
}

/* Write a Unicode codepoint as UTF-8, returns number of bytes written */
static size_t utf8_encode(uint32_t cp, char *out) {
    if (cp < 0x80) {
        out[0] = (char)cp;
        return 1;
    } else if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    } else if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    } else if (cp < 0x110000) {
        out[0] = (char)(0xF0 | (cp >> 18));
        out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[3] = (char)(0x80 | (cp & 0x3F));
        return 4;
    }
    return utf8_encode(0xFFFD, out); /* replacement char */
}

/* Unescape a JSON string in-place: \uXXXX → UTF-8, \n, \t, etc. */
static char *json_unescape(char *s) {
    char *r = s, *w = s;
    while (*r) {
        if (*r == '\\' && r[1]) {
            r++;
            switch (*r) {
            case '"': case '\\': case '/': *w++ = *r++; break;
            case 'n': *w++ = '\n'; r++; break;
            case 't': *w++ = '\t'; r++; break;
            case 'r': *w++ = '\r'; r++; break;
            case 'b': *w++ = '\b'; r++; break;
            case 'f': *w++ = '\f'; r++; break;
            case 'u': {
                r++; /* skip 'u' */
                uint32_t cp = parse_u_escape(&r);
                /* Handle surrogate pairs: \uD800-\uDBFF \uDC00-\uDFFF */
                if (cp >= 0xD800 && cp <= 0xDBFF && r[0] == '\\' && r[1] == 'u') {
                    r += 2; /* skip \u */
                    uint32_t lo = parse_u_escape(&r);
                    if (lo >= 0xDC00 && lo <= 0xDFFF)
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                }
                w += utf8_encode(cp, w);
                break;
            }
            default: *w++ = '\\'; *w++ = *r++; break;
            }
        } else {
            *w++ = *r++;
        }
    }
    *w = '\0';
    return s;
}

/* Extract the string value for a given key from JSON.
 * Looks for "key": "value" and returns a malloc'd copy of value (UTF-8).
 * Returns NULL if not found. */
static char *json_get_string(const char *json, const char *key) {
    char needle[128];
    snprintf(needle, sizeof(needle), "\"%s\"", key);
    const char *p = json;
    while ((p = strstr(p, needle)) != NULL) {
        p += strlen(needle);
        /* skip whitespace */
        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
        if (*p == ':') break; /* found as key */
        /* matched as value (e.g. "status": "error"), keep searching */
    }
    if (!p) return NULL;
    p++; /* skip colon */
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    if (*p == 'n' && strncmp(p, "null", 4) == 0) return NULL;
    if (*p != '"') return NULL;
    p++; /* skip opening quote */
    const char *start = p;
    while (*p && !(*p == '"' && *(p - 1) != '\\')) p++;
    if (!*p) return NULL;
    size_t len = (size_t)(p - start);
    char *val = malloc(len + 1);
    if (!val) return NULL;
    memcpy(val, start, len);
    val[len] = '\0';
    return json_unescape(val);
}

/* ── Shared curl helper ─────────────────────────────────────────────── */

/* Perform request, check for errors, return response.
 * Caller must free resp->data. Returns 0 on success, -1 on failure. */
static int api_request(CURL *curl, struct curl_slist *headers,
                       struct response *resp, const char *label, struct provider_error *error) {
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, resp);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 120L);
    curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
    if (cfg.proxy[0])
        curl_easy_setopt(curl, CURLOPT_PROXY, cfg.proxy);

    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    CURLcode res = curl_easy_perform(curl);
    if (res != CURLE_OK) {
        snprintf(error->reason, sizeof(error->reason), "%s", curl_easy_strerror(res));
        fprintf(stderr, "dictator: %s curl: %s\n", label, curl_easy_strerror(res));
        return -1;
    }

    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    if (http_code < 200 || http_code >= 300) {
        snprintf(error->reason, sizeof(error->reason), "HTTP %ld", http_code);
        fprintf(stderr, "dictator: API error %ld (%s): %s\n", http_code, label, resp->data ? resp->data : "");
        return -1;
    }
    return 0;
}

/* ── Groq Whisper API ──────────────────────────────────────────────── */

static char *groq_audio(uint8_t *wav, size_t wav_len, const char *endpoint,
                        struct provider_error *error) {
    CURL *curl = curl_easy_init();
    if (!curl) return NULL;

    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, groq_key);

    curl_mime *mime = curl_mime_init(curl);

    curl_mimepart *part = curl_mime_addpart(mime);
    curl_mime_name(part, "file");
    curl_mime_data(part, (char *)wav, wav_len);
    curl_mime_filename(part, "audio.wav");
    curl_mime_type(part, "audio/wav");

    part = curl_mime_addpart(mime);
    curl_mime_name(part, "model");
    curl_mime_data(part, cfg.groq_model, CURL_ZERO_TERMINATED);

    part = curl_mime_addpart(mime);
    curl_mime_name(part, "response_format");
    curl_mime_data(part, "text", CURL_ZERO_TERMINATED);

    struct response resp = {0};

    curl_easy_setopt(curl, CURLOPT_URL, endpoint);
    curl_easy_setopt(curl, CURLOPT_MIMEPOST, mime);

    if (api_request(curl, headers, &resp, "groq", error) < 0) {
        curl_mime_free(mime);
        curl_slist_free_all(headers);
        curl_easy_cleanup(curl);
        free(resp.data);
        return NULL;
    }

    curl_mime_free(mime);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    /* Trim leading and trailing whitespace */
    if (!resp.data) g_strlcpy(error->reason, "The server returned an empty response", sizeof(error->reason));
    if (resp.data) {
        size_t len = strlen(resp.data);
        while (len > 0 && (resp.data[len-1] == '\n' || resp.data[len-1] == '\r'
                           || resp.data[len-1] == ' '))
            resp.data[--len] = '\0';
        char *start = resp.data;
        while (*start == ' ' || *start == '\n' || *start == '\r')
            start++;
        if (start != resp.data)
            memmove(resp.data, start, strlen(start) + 1);
    }
    return resp.data;
}

/* ── AssemblyAI transcription API ──────────────────────────────────── */

static char *transcribe_aai(uint8_t *wav, size_t wav_len, struct provider_error *error) {
    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, aai_key);

    /* ── Step 1: Upload audio ─────────────────────────────────────── */
    CURL *curl = curl_easy_init();
    if (!curl) { curl_slist_free_all(headers); return NULL; }

    headers = curl_slist_append(headers, "Content-Type: application/octet-stream");
    curl_easy_setopt(curl, CURLOPT_URL, "https://api.assemblyai.com/v2/upload");
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, (char *)wav);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)wav_len);

    struct response resp = {0};
    if (api_request(curl, headers, &resp, "aai-upload", error) < 0) {
        free(resp.data);
        curl_easy_cleanup(curl);
        curl_slist_free_all(headers);
        return NULL;
    }

    char *upload_url = json_get_string(resp.data ? resp.data : "", "upload_url");
    free(resp.data);
    curl_easy_cleanup(curl);

    if (!upload_url) {
        g_strlcpy(error->reason, "The upload returned no URL", sizeof(error->reason));
        curl_slist_free_all(headers);
        return NULL;
    }

    /* ── Step 2: Submit transcription job ─────────────────────────── */
    curl = curl_easy_init();
    if (!curl) { free(upload_url); curl_slist_free_all(headers); return NULL; }

    /* Replace Content-Type for JSON body */
    curl_slist_free_all(headers);
    headers = NULL;
    headers = curl_slist_append(headers, aai_key);
    headers = curl_slist_append(headers, "Content-Type: application/json");

    char body[1024];
    snprintf(body, sizeof(body),
             "{\"audio_url\": \"%s\", \"speech_models\": [\"universal-3-pro\", \"universal-2\"]}", upload_url);
    free(upload_url);

    curl_easy_setopt(curl, CURLOPT_URL, "https://api.assemblyai.com/v2/transcript");
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);

    resp = (struct response){0};
    if (api_request(curl, headers, &resp, "aai-submit", error) < 0) {
        free(resp.data);
        curl_easy_cleanup(curl);
        curl_slist_free_all(headers);
        return NULL;
    }

    char *transcript_id = json_get_string(resp.data ? resp.data : "", "id");
    free(resp.data);
    curl_easy_cleanup(curl);

    if (!transcript_id) {
        g_strlcpy(error->reason, "The server returned no transcription ID", sizeof(error->reason));
        curl_slist_free_all(headers);
        return NULL;
    }

    /* ── Step 3: Poll for completion ──────────────────────────────── */
    char poll_url[512];
    snprintf(poll_url, sizeof(poll_url),
             "https://api.assemblyai.com/v2/transcript/%s", transcript_id);
    free(transcript_id);

    /* Switch headers back (no Content-Type needed for GET) */
    curl_slist_free_all(headers);
    headers = NULL;
    headers = curl_slist_append(headers, aai_key);

    char *result = NULL;
    for (int attempt = 0; attempt < 120; attempt++) {
        sleep(1);

        curl = curl_easy_init();
        if (!curl) break;

        curl_easy_setopt(curl, CURLOPT_URL, poll_url);
        curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);

        resp = (struct response){0};
        if (api_request(curl, headers, &resp, "aai-poll", error) < 0) {
            free(resp.data);
            curl_easy_cleanup(curl);
            break;
        }

        char *status = json_get_string(resp.data ? resp.data : "", "status");
        if (status && strcmp(status, "completed") == 0) {
            result = json_get_string(resp.data ? resp.data : "", "text");
            if (!result) g_strlcpy(error->reason, "The result contained no text field", sizeof(error->reason));
            free(status);
            free(resp.data);
            curl_easy_cleanup(curl);
            break;
        }
        if (status && strcmp(status, "error") == 0) {
            char *err = json_get_string(resp.data ? resp.data : "", "error");
            g_strlcpy(error->reason, err ? err : "The server could not transcribe the recording",
                      sizeof(error->reason));
            free(err);
            free(status);
            free(resp.data);
            curl_easy_cleanup(curl);
            break;
        }
        free(status);
        free(resp.data);
        curl_easy_cleanup(curl);
        if (attempt == 119) g_strlcpy(error->reason, "Timed out waiting for transcription", sizeof(error->reason));
    }

    curl_slist_free_all(headers);

    /* Trim trailing whitespace */
    if (result) {
        size_t len = strlen(result);
        while (len > 0 && (result[len-1] == '\n' || result[len-1] == '\r'
                           || result[len-1] == ' '))
            result[--len] = '\0';
    }
    return result;
}

/* ── Transcription with fallback ───────────────────────────────────── */

static void provider_failed(const char *provider, const struct provider_error *error, bool fallback) {
    char title[80], body[256];
    snprintf(title, sizeof(title), "Dictator — %s failed", provider);
    snprintf(body, sizeof(body), "%s%s", error->reason, fallback ? ". Trying AssemblyAI." : "");
    fprintf(stderr, "dictator: %s failed: %s\n", provider, body);
    desktop_notice(title, body, false);
}

static char *transcribe(uint8_t *wav, size_t wav_len) {
    if (have_groq) {
        struct provider_error error = {"Could not start the request"};
        char *result = groq_audio(wav, wav_len, "https://api.groq.com/openai/v1/audio/transcriptions", &error);
        if (result) return result;
        provider_failed("Groq", &error, have_aai);
    }
    if (have_aai) {
        struct provider_error error = {"Could not start the request"};
        char *result = transcribe_aai(wav, wav_len, &error);
        if (!result) provider_failed("AssemblyAI", &error, false);
        return result;
    }
    return NULL;
}

static char *translate(uint8_t *wav, size_t wav_len) {
    if (!have_groq) {
        desktop_notice("Dictator — translation unavailable", "Translation requires a Groq API key.", false);
        return NULL;
    }
    struct provider_error error = {"Could not start the request"};
    char *result = groq_audio(wav, wav_len, "https://api.groq.com/openai/v1/audio/translations", &error);
    if (!result) provider_failed("Groq", &error, false);
    return result;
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

static volatile sig_atomic_t quit;

static void handle_signal(int sig) {
    (void)sig;
    quit = 1;
}

/* ── Shared post-recording logic ─────────────────────────────────────── */

static void process_recording(struct recording_job *job) {
    size_t nchunks = (job->count + CHUNK_SAMPLES - 1) / CHUNK_SAMPLES;
    char result[16384] = "";
    size_t result_len = 0;
    bool failed = false;

    for (size_t i = 0; i < nchunks; i++) {
        size_t offset = i * CHUNK_SAMPLES;
        size_t chunk_samples = job->count - offset;
        if (chunk_samples > CHUNK_SAMPLES) chunk_samples = CHUNK_SAMPLES;

        uint8_t *wav;
        size_t wav_len = build_wav(job->samples + offset, chunk_samples, &wav);
        if (!wav_len) { notify("WAV build failed"); return; }

        char *text = (job->action == ACT_TRANSLATE) ? translate(wav, wav_len)
                                                    : transcribe(wav, wav_len);
        free(wav);
        if (!text) failed = true;

        if (text && strlen(text) > 0) {
            if (result_len > 0 && result_len + 1 < sizeof(result)) {
                result[result_len++] = ' ';
            }
            size_t tlen = strlen(text);
            if (result_len + tlen < sizeof(result)) {
                memcpy(result + result_len, text, tlen);
                result_len += tlen;
                result[result_len] = '\0';
            }
        }
        free(text);
    }

    if (result_len > 0) {
        deliver_text(result, job->action);
    } else if (!failed) {
        notify("No text returned");
    }
}

static gpointer transcription_worker(gpointer unused) {
    (void)unused;
    for (;;) {
        struct recording_job *job = g_async_queue_pop(job_queue);
        if (job == &stop_worker) return NULL;
        process_recording(job);
        g_free(job);
        atomic_fetch_sub(&pending_jobs, 1);
    }
}

static void submit_recording(enum action action) {
    if (!pcm_pos) {
        notify("No audio captured");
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

            if (ev.type == KeyPress && !is_recording) {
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

    g_async_queue_push(job_queue, &stop_worker);
    g_thread_join(worker);
    g_async_queue_unref(job_queue);
    curl_global_cleanup();
    printf("dictator: shutdown\n");
    return rc;
}
