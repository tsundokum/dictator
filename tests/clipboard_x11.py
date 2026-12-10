"""Run against an isolated Xvfb server. Requires Xvfb, xclip and the built daemon."""
import os
from pathlib import Path
import selectors
import signal
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def read_ready(stream, timeout=6):
    with selectors.DefaultSelector() as selector:
        selector.register(stream, selectors.EVENT_READ)
        if not selector.select(timeout):
            raise TimeoutError("Timed out waiting for clipboard test process")


class ClipboardTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.directory = Path(self.temp.name)
        self.server = self.spawn(["Xvfb", "-displayfd", "1", "-nolisten", "tcp", "-noreset"],
                                 stdout=subprocess.PIPE)
        read_ready(self.server.stdout)
        display = self.server.stdout.readline().strip().decode()
        self.assertTrue(display.isdecimal(), "Xvfb did not provide a display number")
        self.env = dict(os.environ, DISPLAY=":" + display,
                        PATH=self.temp.name + os.pathsep + os.environ["PATH"])
        self.log = self.directory / "received"
        self.env["RECEIVED"] = str(self.log)

    def spawn(self, command, **kwargs):
        proc = subprocess.Popen(command, **kwargs)

        def cleanup():
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=2)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()
            for stream in (proc.stdin, proc.stdout, proc.stderr):
                if stream:
                    stream.close()

        self.addCleanup(cleanup)
        return proc

    def seed(self, selection, target, data):
        owner = self.spawn(["xclip", "-quiet", "-selection", selection, "-target", target],
                           env=self.env, stdin=subprocess.PIPE, stderr=subprocess.PIPE, bufsize=0)
        owner.stdin.write(data)
        owner.stdin.close()
        # With -quiet, xclip stays in the foreground and announces ownership.
        while True:
            read_ready(owner.stderr)
            line = owner.stderr.readline()
            if not line:
                self.fail("xclip exited before owning the selection")
            if b"Waiting for selection requests" in line:
                return owner

    def read(self, selection, target):
        return subprocess.check_output(["xclip", "-selection", selection, "-o", "-t", target],
                                       env=self.env, timeout=4)

    def seed_partial_offer(self, served, *declined):
        owner = self.spawn([ROOT / ".build/clipboard/test-selection-owner", served, *declined],
                           env=self.env, stdout=subprocess.PIPE)
        read_ready(owner.stdout)
        self.assertEqual(owner.stdout.readline(), b"ready\n")

    def paste(self, extra=""):
        key = self.directory / "xdotool"
        key.write_text('#!/bin/sh\nset -e\nxclip -selection primary -o >> "$RECEIVED"\n' + extra)
        key.chmod(0o755)
        owner = self.spawn([ROOT / "dictator", "--clipboard-helper", "x11"], env=self.env,
                           stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        owner.stdin.write("transcript Ж".encode())
        owner.stdin.close()
        read_ready(owner.stdout)
        self.assertEqual(owner.stdout.read(1), b"\x00")
        self.assertEqual(self.log.read_text(), "transcript Ж")

    def test_large_binary_and_independent_primary(self):
        binary = bytes(range(256)) * 8192
        self.seed("clipboard", "application/octet-stream", binary)
        self.seed("primary", "UTF8_STRING", b"a different value\n")
        self.paste()
        self.assertEqual(self.read("clipboard", "application/octet-stream"), binary)
        self.assertEqual(self.read("primary", "UTF8_STRING"), b"a different value\n")

    def test_refused_utf8_alias_with_readable_text(self):
        self.seed_partial_offer("UTF8_STRING", "text/plain;charset=utf-8", "text/plain;charset=UTF-8")
        self.seed("primary", "UTF8_STRING", b"middle-click selection")
        self.paste()
        self.assertEqual(self.read("clipboard", "UTF8_STRING"), "original Ж".encode())
        self.assertEqual(self.read("primary", "UTF8_STRING"), b"middle-click selection")

    def test_refused_format_without_equivalent(self):
        for served, declined in [("text/html", "text/plain;charset=utf-8"), ("UTF8_STRING", "text/html")]:
            with self.subTest(served=served, declined=declined):
                self.seed_partial_offer(served, declined)
                self.assertIn(f'target="{declined}"', self.failed_snapshot())
                self.assertEqual(self.read("clipboard", served), "original Ж".encode())

    def test_newer_copy_and_empty_primary(self):
        self.seed("clipboard", "UTF8_STRING", b"before")
        self.paste("printf newer | xclip -selection clipboard\n")
        self.assertEqual(self.read("clipboard", "UTF8_STRING"), b"newer")
        result = subprocess.run(["xclip", "-selection", "primary", "-o"], env=self.env,
                                capture_output=True, timeout=4)
        self.assertNotEqual(result.returncode, 0)

    def failed_snapshot(self):
        result = subprocess.run([ROOT / "dictator", "--clipboard-helper", "x11"],
                                env=self.env, input=b"private transcript", capture_output=True,
                                timeout=10, check=True)
        self.assertEqual(result.stdout, b"\x01")
        self.assertNotIn(b"private", result.stderr)
        return result.stderr.decode()

    def test_live_resource_names_the_selection_and_format(self):
        self.seed("clipboard", "UTF8_STRING", b"private copied text")
        target = "application/vnd.portal.filetransfer"
        self.seed("primary", target, b"private portal token")
        message = self.failed_snapshot()
        self.assertIn(f'selection=PRIMARY target="{target}"', message)
        self.assertIn("reason=target depends on a live resource", message)
        self.assertEqual(self.read("clipboard", "UTF8_STRING"), b"private copied text")
        self.assertEqual(self.read("primary", target), b"private portal token")

    def test_unresponsive_text_owner_reports_failed_request(self):
        owner = self.seed("clipboard", "UTF8_STRING", b"private ordinary text")
        self.assertEqual(self.read("clipboard", "UTF8_STRING"), b"private ordinary text")
        owner.send_signal(signal.SIGSTOP)
        try:
            message = self.failed_snapshot()
        finally:
            owner.send_signal(signal.SIGCONT)
        self.assertIn('selection=CLIPBOARD target="TARGETS"', message)
        self.assertRegex(message, r"reason=(timed out|Xt aborted)")
        self.assertRegex(message, r"owner=(0x[1-9a-f][0-9a-f]*) current_owner=\1 ")


if __name__ == "__main__":
    unittest.main()
