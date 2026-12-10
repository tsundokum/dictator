# Dictator

Voice-to-text tool for Ubuntu. Hold a hotkey to dictate, release to transcribe. Three hotkeys: one copies to clipboard, one copies and auto-pastes, and one translates to English and pastes. Works on both X11 and Wayland.

[MacOS port](https://github.com/youllbeaman-sketch/transcribe)
## Install

### Build dependencies

```bash
sudo apt install build-essential pkg-config libasound2-dev libcurl4-openssl-dev libx11-dev libxt-dev libevdev-dev libglib2.0-dev libwayland-dev wayland-protocols
```

### Runtime dependencies

**X11:** `xdotool`, `xclip`
```bash
sudo apt install xdotool xclip
```

**Wayland:** `wl-clipboard`, `ydotool` + user must be in the `input` group
```bash
sudo apt install wl-clipboard ydotool
sudo usermod -aG input $USER   # log out and back in
```

### Build

```bash
make
```

Create `.env` with a Groq API key for transcription and translation. [Get a Groq API key](https://console.groq.com/keys)

```
GROQ=gsk_...
```

When you release a hotkey, Dictator checks the audio locally. It cancels recordings shorter than 150 ms. For longer recordings, it looks for at least 60 ms of sustained sound above the quiet background. Silence and isolated key clicks can then be discarded before upload. With notifications enabled, you’ll see “Recording canceled. No speech detected.”

Recordings that pass the check go to Groq. You can start another recording while the first request is pending. Dictator processes up to eight released recordings in order and warns you before capture if the queue is full.

If a connection drops, the SSL handshake fails, or Groq returns a temporary error, Dictator immediately shows the reason and pauses new recordings. You can finish a recording that was already in progress. Pressing a hotkey while paused shows the current warning. Dictator retries the affected 30-second chunk every three seconds, or after Groq’s longer requested delay. When Groq responds successfully, you can dictate again. The original hotkey action runs once the full recording is transcribed.

Pending audio stays in memory until the service exits. A recording-specific rejection ends that recording and reports the error. For an invalid API key or a certificate verification error, correct the configuration and restart the service. Stopping or restarting Dictator clears pending audio.

Install and enable the systemd service:
```bash
make install
systemctl --user start dictator.service
```

Check status / logs:
```bash
systemctl --user status dictator.service
journalctl --user -u dictator.service -f
```

## Uninstall

```bash
make uninstall
```

Your API key in `~/.config/dictator/.env` is preserved.

## How it works

The backend is detected automatically at startup via `XDG_SESSION_TYPE`:

- **X11** — uses `XGrabKey` for global hotkeys, `xclip` for clipboard, `xdotool` for paste simulation
- **Wayland** — uses evdev (`/dev/input/event*`) for global hotkeys, `wl-copy` for clipboard, `ydotool` for paste simulation

Both backends use ALSA capture and the same Groq transcription worker.

### Clipboard behavior

The copy-only hotkey leaves the transcript on the clipboard. Both auto-paste hotkeys send Shift+Insert and then restore the previous clipboard and middle-click selection independently. Dictator takes the snapshot when the transcription is ready, so you can copy something else while dictating. A new copy made during the paste takes precedence.

Snapshots keep the original formats in memory, including formatted text, images and file lists. On X11, some applications advertise several names for the same UTF-8 text and serve only one. Dictator can restore the readable text and proceed with the paste in that case. If the data exceeds 128 MiB in total or depends on a live resource such as a file-transfer portal token, Dictator skips the paste. If it cannot confirm a transfer within two seconds, it restores the selections it still owns and reports an unconfirmed paste. To recover the transcript, read the service log.

```bash
journalctl --user -u dictator.service
```

If auto-paste reports “Could not preserve clipboard” on X11, look up the failed snapshot. The entry identifies the selection (`CLIPBOARD` or the middle-click `PRIMARY` selection), the requested format, the owner window IDs and the reason. A request for `TARGETS` asks the owner which formats it offers. These diagnostics contain only metadata.

```bash
journalctl --user -u dictator.service --since today -g 'X11 clipboard snapshot failed'
```

## Configuration

Optional config file at `/etc/dictator.conf`. If missing, defaults apply. Format is `key = value`, with `#` comments and blank lines allowed.

```ini
# /etc/dictator.conf
speech2text_key = F1
speech2text_paste_key = shift+F1
speech2text_translate_paste_key = ctrl+F1
notify = true
# optional, default: whisper-large-v3
groq_model = whisper-large-v3
# optional, default: no proxy
proxy = http://user:pass@www.example.com:1234
```

### Options

| Key | Description | Format | Default |
|-----|-------------|--------|---------|
| `speech2text_key` | Hotkey: transcribe + clipboard only | `[shift+][ctrl+][alt+][super+]KeyName` | `F1` |
| `speech2text_paste_key` | Hotkey: transcribe + clipboard + paste | `[shift+][ctrl+][alt+][super+]KeyName` | `shift+F1` |
| `speech2text_translate_paste_key` | Hotkey: translate to English + paste | `[shift+][ctrl+][alt+][super+]KeyName` | `ctrl+F1` |
| `notify` | Desktop notifications | `true` / `false` | `true` |
| `groq_model` | Groq Whisper model name | string | `whisper-large-v3` |


- **KeyName** on X11: any keysym name recognized by `XStringToKeysym()` (e.g. `F1`, `F5`, `space`, `a`). Case-sensitive.
- **KeyName** on Wayland: looked up from a built-in table (`F1`–`F12`, `a`–`z`, `0`–`9`, `space`, `Return`, `Tab`, etc.). Case-insensitive.
- Modifier prefixes are case-insensitive on both backends (`Shift+F1` and `shift+F1` both work).
- When `notify = false`, desktop notifications are disabled.
- Invalid key names cause a clear error on stderr and exit.
