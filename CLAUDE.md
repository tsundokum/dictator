# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Build & Test

```bash
make        # build
make test   # config, audio and clipboard tests
make test-recording-x11   # isolated hotkey, Groq retry and notification test (Xvfb, xdotool, dbus-run-session, python3-gi, openssl, xclip)
make test-clipboard-x11   # isolated X11 selection tests (requires Xvfb and xclip)
make clean  # remove build artifacts
```

Build dependencies and installation commands are listed in README.md. The Makefile generates Wayland client bindings in .build/clipboard.

Compile-time flags: `-DUSE_X11 -DUSE_EVDEV` (both enabled by default in Makefile)

## Architecture

Main daemon in `dictator.c`, clipboard helper in `clipboard/`, two backends (X11 and evdev/Wayland). Tests in `test_config.c` which `#include`s `dictator.c` directly (with `#define main dictator_main` to avoid symbol collision) so it can access the static `cfg` struct and `load_config_file()`.

Key statics: `pcm_buf` (recording buffer), `cfg` (config struct with speech2text_key/speech2text_paste_key hotkey sub-structs and notify flag), `groq_key` (loaded from .env), `active_backend` (detected at runtime).

### Backend detection

Runtime detection via `XDG_SESSION_TYPE`: if `"wayland"` → evdev backend, otherwise → X11 backend. Controlled by `detect_backend()`. Backend-specific code is guarded by `#ifdef USE_X11` / `#ifdef USE_EVDEV`.

### Backend-agnostic modifier flags

Config parsing uses `MOD_SHIFT`, `MOD_CTRL`, `MOD_ALT`, `MOD_SUPER` (not X11 masks). The X11 backend converts these to X11 masks via `mod_to_x11()` at the boundary.

### Flow

`load_config()` → `load_env()` → `detect_backend()` → backend-specific init + event loop → on key press spawn `record_thread()` → on key release join the capture thread and enqueue an owned copy of the samples and action.

1. **Main thread** — dispatches to `run_x11()` or `run_evdev()` based on detected backend. Each runs its own event loop.

2. **Recording thread** — ALSA capture at 16kHz/mono/16-bit into `pcm_buf` until the hotkey is released or the configured duration is reached.

3. **Transcription worker** — consumes the queue in release order and handles transcription and delivery.

### Key components

| Function / Symbol | What it does |
|---------|-------------|
| `cfg` struct + `load_config()` | Parses `/etc/dictator.conf`, sets speech2text_key/speech2text_paste_key hotkeys and notify |
| `parse_hotkey()` | Parses modifier prefixes + key name into a `struct hotkey` (using `MOD_*` flags) |
| `detect_backend()` | Checks `XDG_SESSION_TYPE` to pick X11 or evdev backend |
| `load_env()` | Requires a nonempty `GROQ=` in `.env` |
| `notify()` | Sends a desktop notification over the user session bus (respects `cfg.notify`) |
| `record_thread()` | ALSA capture into `pcm_buf` |
| `build_wav()` | Wraps PCM buffer in a WAV header (in-memory) |
| `transcribe_chunk()` | Retries a failed Groq request and updates the hotkey pause and desktop warning |
| `groq_audio()` | Single-POST Groq Whisper API (plain text response) |
| `transcribe_recording()` | Collects the results of all 30-second chunks before delivery |
| `process_recording()` | Shared post-recording logic: build WAV → transcribe → paste |
| `deliver_text()` | Copies directly for the copy-only action. Runs the selection-owning helper for both auto-paste actions. |
| `run_x11()` | X11 backend: hotkey grab, X11 event loop |
| `run_evdev()` | Evdev backend: device discovery, poll-based event loop with libevdev |
| `keyname_to_evdev()` | Maps config key names to evdev keycodes via static lookup table |
| `open_keyboard_device()` | Scans `/dev/input/event*` for first keyboard (EV_KEY + KEY_A) |
| `update_mod_state()` | Tracks evdev modifier key state (shift/ctrl/alt/super) |
| `main()` | Config/env init, backend detection, dispatches to `run_x11()` or `run_evdev()` |
