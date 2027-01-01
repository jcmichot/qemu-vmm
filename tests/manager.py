#!/usr/bin/env python3
"""Real QEMU/TCG serial test. Set QEMU_BIN to an executable x86_64 QEMU."""
import os
from pathlib import Path
import pty
import select
import shutil
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]


def wait_until(check, timeout=15):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if check():
            return
        time.sleep(0.1)
    raise AssertionError("Timed out")


def read_until(fd, needle, timeout=5):
    out = b""
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        ready, _, _ = select.select([fd], [], [], 0.1)
        if ready:
            out += os.read(fd, 65536)
            if needle in out:
                return
    raise AssertionError(f"Console did not receive {needle!r}: {out!r}")


with tempfile.TemporaryDirectory(prefix="qvm-") as directory:
    work = Path(directory)
    disk = work / "disk.raw"
    shutil.copyfile(ROOT / "tests/console.raw", disk)
    with disk.open("ab") as f:
        f.truncate(1024 * 1024)
    cfg = work / "guest.conf"
    accel = os.environ.get("TEST_ACCEL", "tcg")
    assert accel in ("tcg", "bhyve")
    cfg.write_text(f"NAME=test\nARCH=amd64\nACCEL={accel}\nCPUS=1\nMEMORY=128\n"
                   f"DISK1='{disk}'\nRUNTIME_ROOT='{work}'\nGUEST_AGENT=no\n")
    runtime = work / "test"
    cmd = ["sh", str(ROOT / "qemu-vm.sh"), "-c", str(cfg)]
    def run(action, **kw):
        return subprocess.run(cmd + [action], text=True, **kw)
    try:
        run("start", check=True)
        logfile = runtime / "serial.log"
        wait_until(lambda: logfile.exists() and b"CONSOLE-READY" in logfile.read_bytes())
        assert run("start", capture_output=True).returncode != 0, "Duplicate start accepted"
        run("status", check=True)

        # Real PTY: Ctrl-C is sent to the guest, Ctrl-O detaches only the client.
        for payload in (b"first\x03", b"second"):
            master, slave = pty.openpty()
            client = subprocess.Popen(cmd + ["console"], stdin=slave, stdout=slave, stderr=slave)
            os.close(slave)
            try:
                read_until(master, b"Ctrl-O")
                time.sleep(0.1)
                os.write(master, payload)
                read_until(master, payload)
                os.write(master, b"\x0f")
                assert client.wait(timeout=5) == 0
            finally:
                os.close(master)
                if client.poll() is None:
                    client.terminate()
                    client.wait()
            run("status", check=True)
        print("PASS: Ctrl-C received by guest; two detach/reconnect cycles; VM stays running.")
        run("force-stop", check=True)
        assert run("status").returncode != 0
        assert b"CONSOLE-READY" in logfile.read_bytes()
        print("PASS: explicit forced shutdown and separate persistent serial log.")
    finally:
        if run("status", capture_output=True).returncode == 0:
            run("force-stop", check=False)
