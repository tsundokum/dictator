"""Press real hotkeys on Xvfb with a null microphone and a stalled local proxy."""
from contextlib import ExitStack
import os
from pathlib import Path
from queue import Queue
import select
import socketserver
import subprocess
import sys
import tempfile
import threading
import time

from gi.repository import Gio, GLib


class Proxy(socketserver.StreamRequestHandler):
    def handle(self):
        request = self.rfile.readline().decode().split()
        if len(request) != 3 or request[0] != "CONNECT":
            return
        while self.rfile.readline() not in (b"\r\n", b""):
            pass
        self.server.connections.put(request[1])
        self.server.release.wait(timeout=10)
        self.wfile.write(b"HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\n\r\n")


class Notices:
    def __init__(self):
        self.messages = Queue()
        bus = Gio.bus_get_sync(Gio.BusType.SESSION)
        name = "org.freedesktop.Notifications"
        xml = '<node><interface name="' + name + '"><method name="Notify">' + ''.join(
            f'<arg type="{t}" direction="in"/>' for t in ("s", "u", "s", "s", "s", "as", "a{sv}", "i")
        ) + '<arg type="u" direction="out"/></method></interface></node>'
        info = Gio.DBusNodeInfo.new_for_xml(xml)
        bus.register_object("/org/freedesktop/Notifications", info.interfaces[0], self.received)
        bus.call_sync("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                      "RequestName", GLib.Variant("(su)", (name, 0)), None,
                      Gio.DBusCallFlags.NONE, 2000, None)
        self.loop = GLib.MainLoop()
        threading.Thread(target=self.loop.run, daemon=True).start()
        self.bus = bus

    def received(self, conn, sender, path, interface, method, args, invocation):
        app, _, _, title, body, _, hints, _ = args.unpack()
        invocation.return_value(GLib.Variant("(u)", (1,)))
        self.messages.put((app, title, body, hints))

    def expect(self, title, text):
        end = time.monotonic() + 5
        while time.monotonic() < end:
            app, summary, body, hints = self.messages.get(timeout=max(.001, end - time.monotonic()))
            if app == "Dictator" and summary == title and text in body:
                return body, hints
        raise AssertionError(f"Missing notification {title!r} {text!r}")


def main(binary):
    with ExitStack() as stack:
        directory = Path(stack.enter_context(tempfile.TemporaryDirectory()))
        proxy = stack.enter_context(socketserver.ThreadingTCPServer(("127.0.0.1", 0), Proxy))
        proxy.connections = Queue()
        proxy.release = threading.Event()
        threading.Thread(target=proxy.serve_forever, daemon=True).start()
        stack.callback(proxy.shutdown)
        stack.callback(proxy.release.set)
        notices = Notices()
        stack.callback(notices.loop.quit)

        def spawn(args, **kwargs):
            proc = stack.enter_context(subprocess.Popen(args, **kwargs))
            stack.callback(proc.kill)
            return proc

        display = spawn(["Xvfb", "-displayfd", "1", "-nolisten", "tcp", "-noreset"],
                        stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        assert select.select([display.stdout], [], [], 5)[0], "Xvfb did not start"
        number = display.stdout.readline().strip().decode()
        assert number.isdecimal()
        (directory / ".env").write_text("GROQ=fake\nASSEMBLYAI=fake\n")
        (directory / "alsa.conf").write_text("pcm.!default { type null }\n")
        (directory / "dictator.conf").write_text(
            f"proxy = http://127.0.0.1:{proxy.server_address[1]}\nmax_duration = 10\n")
        env = dict(os.environ, DISPLAY=":" + number, XDG_SESSION_TYPE="x11",
                   ALSA_CONFIG_PATH=str(directory / "alsa.conf"), no_proxy="", NO_PROXY="")
        daemon = spawn([binary], cwd=directory, env=env, stdout=subprocess.PIPE)
        assert select.select([daemon.stdout], [], [], 5)[0] and b"ready (X11)" in daemon.stdout.readline()

        def key(action, hotkey):
            subprocess.run(["xdotool", action, hotkey], env=env, check=True, timeout=3)

        key("keydown", "F1")
        notices.expect("Dictator", "Recording...")
        key("keyup", "F1")
        assert proxy.connections.get(timeout=5) == "api.groq.com:443"

        key("keydown", "ctrl+F1")
        notices.expect("Dictator", "Recording...")
        key("keyup", "F1")
        key("keyup", "Control_L")
        notices.expect("Dictator", "Recording queued")
        proxy.release.set()

        _, hints = notices.expect("Dictator — Groq failed", "Trying AssemblyAI")
        assert hints["transient"] is False
        notices.expect("Dictator — AssemblyAI failed", "")
        body, _ = notices.expect("Dictator — Groq failed", "")
        assert "AssemblyAI" not in body
        assert proxy.connections.get(timeout=5) == "api.assemblyai.com:443"
        assert proxy.connections.get(timeout=5) == "api.groq.com:443"
        daemon.terminate()
        assert daemon.wait(timeout=3) == 0
        print("Recording stayed responsive during a stalled request and provider failures reached D-Bus.")


if __name__ == "__main__":
    main(sys.argv[1])
