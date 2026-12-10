# Dictator tasks

- [x] **Cancel silent recordings before upload.** On release, discard taps shorter than 150 ms and check the audio for sustained sound above the quiet background. Canceled recordings skip the request and show “Recording canceled. No speech detected.” when notifications are enabled. Loud background sounds can still trigger the filter.
  - **Verify** by holding and releasing the hotkey without speaking. No request should reach the server and no transcript such as “thank you” should appear. Repeat with a quietly spoken phrase and confirm it is transcribed.

- [x] **Retry dictation after a connection error.** Keep the full recording and the selected action. Show the Groq error immediately and pause new recordings. Retry the failed chunk every three seconds, honoring a longer delay requested by Groq. Resume dictation on recovery and complete the original action once.
  - **Verify** by disconnecting before releasing the hotkey after a two-minute dictation. Keep the connection down through several retries and try all three hotkeys. Each should show the outage with the microphone off. Then reconnect. The full dictation should be delivered once without recording it again.

- [x] **Restore the clipboard after auto-paste.** For both transcribe-and-paste and translate-and-paste, save the current clipboard contents before writing the result. Restore them after the target application has read the pasted text. The copy-only hotkey should still leave the transcript on the clipboard.
  - **Verify** on X11 and Wayland by copying a URL and dictating into an editor with each auto-paste hotkey. The editor should receive the dictated or translated text, and the next manual paste should insert the original URL.
