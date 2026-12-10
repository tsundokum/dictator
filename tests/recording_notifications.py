"""Exercise real hotkeys and uploads on Xvfb against a scripted local Groq server."""
from contextlib import ExitStack
from email import policy
from email.parser import BytesParser
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import os
from pathlib import Path
from queue import Queue
import shutil
import ssl
import struct
import subprocess
import sys
import tempfile
import threading
import time

from gi.repository import Gio, GLib


class GroqProxy(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_CONNECT(self):
        assert self.path == "api.groq.com:443"
        self.send_response_only(200)
        self.end_headers()
        if self.server.stall_handshake.is_set():
            self.server.handshake_started.set()
            self.server.release_handshake.wait(timeout=10)
            return
        if self.server.disconnect.is_set():
            self.server.failed_handshakes.put(time.monotonic())
            self.wfile.write(b"TLS handshake interrupted\r\n")
            return
        try:
            tls = self.server.tls.wrap_socket(self.connection, server_side=True)
        except ssl.SSLError:
            return  # The certificate verification test rejects the connection.
        with tls:
            GroqProxy(tls, self.client_address, self.server)

    def do_POST(self):
        body = self.rfile.read(int(self.headers["Content-Length"]))
        message = BytesParser(policy=policy.default).parsebytes(
            f"Content-Type: {self.headers['Content-Type']}\r\n\r\n".encode() + body)
        fields = {part.get_param("name", header="content-disposition"): part.get_payload(decode=True)
                  for part in message.iter_parts()}
        assert self.headers["Authorization"] == "Bearer fake"
        assert fields["file"][:4] == b"RIFF" and fields["response_format"] == b"text"
        answer = Queue()
        self.server.requests.put((self.path.rsplit("/", 1)[1], fields["file"][44:], answer))
        status, body, delay = answer.get(timeout=15)
        self.send_response(status)
        if delay:
            self.send_header("Retry-After", str(delay))
        data = body.encode()
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        if data:
            self.wfile.write(data)


class Notices:
    def __init__(self):
        self.messages = []
        self.changed = threading.Condition()
        self.owners = {}
        bus = Gio.bus_get_sync(Gio.BusType.SESSION)
        name = "org.freedesktop.Notifications"
        xml = '<node><interface name="' + name + '"><method name="Notify">' + ''.join(
            f'<arg type="{t}" direction="in"/>' for t in ("s", "u", "s", "s", "s", "as", "a{sv}", "i")
        ) + ('<arg type="u" direction="out"/></method><method name="CloseNotification">'
             '<arg type="u" direction="in"/></method></interface></node>')
        info = Gio.DBusNodeInfo.new_for_xml(xml)
        bus.register_object("/org/freedesktop/Notifications", info.interfaces[0], self.received)
        bus.call_sync("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                      "RequestName", GLib.Variant("(su)", (name, 0)), None,
                      Gio.DBusCallFlags.NONE, 2000, None)
        self.loop = GLib.MainLoop()
        threading.Thread(target=self.loop.run, daemon=True).start()
        self.bus = bus

    def received(self, conn, sender, path, interface, method, args, invocation):
        if method == "CloseNotification":
            (notice_id,) = args.unpack()
            assert self.owners.pop(notice_id) == sender
            invocation.return_value(None)
            return
        app, replaces, _, title, body, _, hints, _ = args.unpack()
        assert app == "Dictator"
        with self.changed:
            notice_id = replaces or len(self.messages) + 1
            if replaces:
                assert self.owners[replaces] == sender
            self.owners[notice_id] = sender
            invocation.return_value(GLib.Variant("(u)", (notice_id,)))
            self.messages.append((title, body, hints, replaces, notice_id))
            self.changed.notify_all()

    def expect(self, since, title, text, timeout=5):
        def match():
            return next((m for m in self.messages[since:] if m[0] == title and text in m[1]), None)
        with self.changed:
            found = self.changed.wait_for(match, timeout)
            assert found, f"Missing {title!r} {text!r} after {self.messages[since:]}"
            return found


def main(binary):
    with ExitStack() as stack:
        directory = Path(stack.enter_context(tempfile.TemporaryDirectory()))
        subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
                        "-subj", "/CN=api.groq.com", "-addext", "subjectAltName=DNS:api.groq.com",
                        "-keyout", "server.key", "-out", "ca.pem"], cwd=directory, check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        proxy = stack.enter_context(ThreadingHTTPServer(("127.0.0.1", 0), GroqProxy))
        proxy.tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        proxy.tls.load_cert_chain(directory / "ca.pem", directory / "server.key")
        proxy.disconnect = threading.Event()
        proxy.stall_handshake = threading.Event()
        proxy.handshake_started = threading.Event()
        proxy.release_handshake = threading.Event()
        proxy.failed_handshakes = Queue()
        proxy.requests = Queue()
        threading.Thread(target=proxy.serve_forever, daemon=True).start()
        stack.callback(proxy.shutdown)
        stack.callback(proxy.release_handshake.set)
        notices = Notices()
        stack.callback(notices.loop.quit)

        def spawn(args, **kwargs):
            proc = stack.enter_context(subprocess.Popen(args, **kwargs))
            stack.callback(proc.kill)
            return proc

        display = spawn(["Xvfb", "-displayfd", "1", "-nolisten", "tcp", "-noreset"],
                        stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        number = display.stdout.readline().strip().decode()
        assert number.isdecimal()
        env = dict(os.environ, DISPLAY=":" + number, XDG_SESSION_TYPE="x11",
                   ALSA_CONFIG_PATH=str(directory / "alsa.conf"), no_proxy="", NO_PROXY="",
                   PATH=str(directory) + os.pathsep + os.environ["PATH"])
        config = f"proxy = http://127.0.0.1:{proxy.server_port}\nmax_duration = 120\n"
        (directory / "dictator.conf").write_text(config)
        # The ALSA file plugin reads two minutes of distinguishable PCM at null-device speed.
        block = 16000 * 30
        pcm = b"".join((struct.pack("<h", level) * 32 + struct.pack("<h", -level) * 32)
                       * (block // 64) for level in (400, 800, 1200, 1600))
        source = directory / "speech.raw"
        source.write_bytes(bytes(len(pcm)))
        (directory / "alsa.conf").write_text(
            'pcm.!default { type file slave.pcm { type null } file "/dev/null" '
            f'infile "{directory}/speech.raw" format "raw" }}\n')
        # The daemon's paste shortcut is consumed by an isolated clipboard reader.
        shortcut = directory / "xdotool"
        shortcut.write_text('#!/bin/sh\nset -e\nxclip -selection primary -o >> pasted\necho >> pasted\n')
        shortcut.chmod(0o755)
        keytool = shutil.which("xdotool")
        log = directory / "daemon.log"

        def key(action, hotkey):
            subprocess.run([keytool, action, hotkey], env=env, check=True, timeout=3)

        def start():
            output = stack.enter_context(log.open("ab", buffering=0))
            mark = log.stat().st_size
            daemon = spawn([binary], cwd=directory, env=env, stdout=output, stderr=output)
            end = time.monotonic() + 5
            while b"ready (X11)" not in log.read_bytes()[mark:]:
                assert daemon.poll() is None and time.monotonic() < end, log.read_bytes()[mark:]
                time.sleep(.02)
            return daemon

        def stop(daemon):
            daemon.terminate()
            assert daemon.wait(timeout=3) == 0

        def capture(hotkey, release=True):
            since = len(notices.messages)
            key("keydown", hotkey)
            notices.expect(since, "Dictator", "Recording...")
            notices.expect(since, "Dictator", "Recording limit reached")
            if release:
                key("keyup", hotkey)

        def request(chunk, endpoint="transcriptions"):
            path, audio, answer = proxy.requests.get(timeout=7)
            assert path == endpoint, path
            expected = pcm[chunk * block * 2:(chunk + 1) * block * 2]
            assert audio == expected, (chunk, len(audio), len(expected), audio[:4])
            return answer

        for dotenv in ("", "GROQ=  \n", "UNKNOWN=fake\n"):
            (directory / ".env").write_text(dotenv)
            failed = subprocess.run([binary], cwd=directory, env=env, capture_output=True, timeout=3)
            assert failed.returncode and b"nonempty GROQ=" in failed.stderr
        (directory / ".env").write_text("GROQ=fake\n")
        daemon = start()
        outage = "Dictator — Groq unavailable"

        since = len(notices.messages)
        capture("shift+F1")
        notices.expect(since, "Dictator", "Recording canceled. No speech detected.")
        assert proxy.requests.empty() and not (directory / "pasted").exists()
        source.write_bytes(pcm)

        # Disconnect before release, keep the final refused hotkey held across recovery.
        capture("F1", release=False)
        proxy.disconnect.set()
        since = len(notices.messages)
        key("keyup", "F1")
        first = proxy.failed_handshakes.get(timeout=3)
        warning = notices.expect(since, outage, "SSL", timeout=2)
        assert warning[2]["urgency"] == 2 and not warning[2]["transient"]
        assert "in memory" in warning[1] and "3 seconds" in warning[1]
        for hotkey in ("F1", "ctrl+F1", "shift+F1"):
            mark = len(notices.messages)
            key("keydown", hotkey)
            repeat = notices.expect(mark, outage, "New recordings are paused")
            assert repeat[3] == warning[4]
            if hotkey != "shift+F1":
                key("keyup", hotkey)
        second = proxy.failed_handshakes.get(timeout=5)
        third = proxy.failed_handshakes.get(timeout=5)
        assert second - first >= 2.9 and third - second >= 2.9
        proxy.disconnect.clear()
        words = ["one", "two" * 6000, "three", "four"]
        for i, word in enumerate(words):
            request(i).put((200, word, 0))
        recovery = notices.expect(since, "Dictator", "Groq is back")
        assert recovery[3] == warning[4]
        notices.expect(since, "Dictator", "Done — copied")
        key("keyup", "shift+F1")
        assert sum(m[0] == outage for m in notices.messages[since:]) == 4
        assert not any(m[1] == "Recording..." for m in notices.messages[since:])
        copied = subprocess.check_output(["xclip", "-selection", "clipboard", "-o"], env=env, timeout=3)
        assert copied.decode() == " ".join(words)
        assert log.read_bytes().count(b"dictator: " + copied + b"\n") == 1

        # Fail in the middle, while the next recording is being held.
        capture("shift+F1")
        request(0).put((200, "first", 0))
        interrupted = request(1)
        capture("ctrl+F1", release=False)
        since = len(notices.messages)
        sent = time.monotonic()
        interrupted.put((429, "busy", 4))
        notices.expect(since, outage, "4 seconds", timeout=2)
        key("keyup", "ctrl+F1")
        notices.expect(since, "Dictator", "Recording queued")
        retried = request(1)
        assert time.monotonic() - sent >= 3.9
        retried.put((503, "unavailable", 0))
        notices.expect(since, outage, "503")
        for i, word in enumerate(["second", "third", "fourth"], 1):
            request(i).put((200, word, 0))
        for i in range(4):
            request(i, "translations").put((200, f"translated{i}", 0))
        notices.expect(since, "Dictator", "Translation — paste sent")
        assert (directory / "pasted").read_text().splitlines() == [
            "first second third fourth", "translated0 translated1 translated2 translated3"]

        # A recording-specific rejection suppresses the partial result and releases the queue.
        capture("F1")
        request(0).put((200, "partial transcript", 0))
        since = len(notices.messages)
        request(1).put((400, "invalid audio", 0))
        notices.expect(since, "Dictator — recording failed", "HTTP 400")
        assert b"partial transcript" not in log.read_bytes()
        capture("F1")
        since = len(notices.messages)
        request(0).put((401, "", 0))
        notices.expect(since, outage, "invalid API key")
        since = len(notices.messages)
        key("key", "F1")
        notices.expect(since, outage, "restart Dictator")
        stop(daemon)

        # A silent TLS handshake must trigger the connection timeout, even though the
        # overall deadline allows slow, established requests to run for two minutes.
        daemon = start()
        proxy.stall_handshake.set()
        since = len(notices.messages)
        capture("F1")
        assert proxy.handshake_started.wait(timeout=2)
        notices.expect(since, outage, "Timeout", timeout=7)
        stop(daemon)
        proxy.stall_handshake.clear()
        proxy.release_handshake.set()

        # Stop during a long retry wait and during an established but stalled request.
        daemon = start()
        capture("F1")
        since = len(notices.messages)
        request(0).put((429, "", 3600))
        notices.expect(since, outage, "3600 seconds")
        stop(daemon)

        (directory / "dictator.conf").write_text(config + "notify = false\n")
        daemon = start()
        since = len(notices.messages)
        key("keydown", "F1")
        time.sleep(.2)
        key("keyup", "F1")
        request(0).put((503, "", 0))
        stalled = request(0)
        key("key", "shift+F1")
        stop(daemon)
        stalled.put((200, "", 0))
        assert len(notices.messages) == since

        # With the system CA bundle the local server is no longer trusted.
        (directory / "dictator.conf").write_text(config)
        shutil.copyfile("/etc/ssl/certs/ca-certificates.crt", directory / "ca.pem")
        daemon = start()
        capture("F1")
        notices.expect(since, outage, "certificate")
        since = len(notices.messages)
        key("key", "F1")
        notices.expect(since, outage, "restart Dictator")
        stop(daemon)
        print("Two-minute recordings recovered in order, hotkeys paused, and shutdown interrupted retries.")


if __name__ == "__main__":
    main(sys.argv[1])
