#!/usr/bin/env python3
"""Private Unix-socket lifecycle and serial client for QEMU-VMM."""
import argparse
import contextlib
import fcntl
import json
import os
from pathlib import Path
import select
import socket
import stat
import subprocess
import sys
import termios
import time
import tty

SOCKETS = ("console.sock", "qmp.sock", "monitor.sock", "agent.sock")
DETACH = b"\x0f"  # Ctrl-O, as in the original Orange Pi launcher.


def runtime_dir(path):
    """Reject symlinks, shared directories and sockets too long for FreeBSD."""
    p = Path(path)
    if not p.is_absolute() or len(os.fsencode(str(p / "monitor.sock"))) > 100:
        raise ValueError("Choose a short absolute runtime directory")
    p.mkdir(mode=0o700, parents=True, exist_ok=True)
    st = p.lstat()
    if not stat.S_ISDIR(st.st_mode) or st.st_uid != os.geteuid() or st.st_mode & 0o077:
        raise ValueError(f"{p} must be a private directory owned by this user (0700)")
    return p


@contextlib.contextmanager
def lock(path, name="lifecycle"):
    """Serialize starts and other lifecycle operations, not console input."""
    with os.fdopen(os.open(path / (name + ".lock"),
                           os.O_CREAT | os.O_RDWR | os.O_NOFOLLOW, 0o600), "a") as f:
        try:
            fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError as e:
            raise RuntimeError(f"{name} already in use") from e
        yield


def connect(path, timeout=2):
    s = socket.socket(socket.AF_UNIX)
    try:
        s.settimeout(timeout)
        s.connect(str(path))
        return s
    except BaseException:
        s.close()
        raise


def receive_json(stream, request_id):
    """Read replies, skipping asynchronous QMP events."""
    while True:
        line = stream.readline()
        if not line:
            raise ConnectionError("QEMU closed its control socket")
        message = json.loads(line)
        if message.get("id") != request_id:
            continue
        if "error" in message:
            raise RuntimeError(str(message["error"]))
        return message.get("return")


def qmp(path, command):
    with connect(path / "qmp.sock") as sock, sock.makefile("rb") as stream:
        greeting = json.loads(stream.readline())
        if "QMP" not in greeting:
            raise RuntimeError("Invalid QMP greeting")
        for request_id, execute in ((1, "qmp_capabilities"), (2, command)):
            sock.sendall(json.dumps({"execute": execute, "id": request_id}).encode() + b"\n")
            result = receive_json(stream, request_id)
        return result


def query(path):
    try:
        return qmp(path, "query-status")["status"]
    except (OSError, ValueError, RuntimeError, KeyError):
        return None


def pid(path):
    try:
        value = int((path / "qemu.pid").read_text().strip())
        return value if value > 1 else None
    except (OSError, ValueError):
        return None


def process_exists(number):
    if number is None:
        return False
    try:
        os.kill(number, 0)
        result = subprocess.run(["ps", "-o", "stat=", "-p", str(number)],
                                capture_output=True, text=True, check=False)
        status = result.stdout.strip()
        return not status.startswith("Z") and (bool(status) or result.returncode != 1)
    except ProcessLookupError:
        return False
    except PermissionError:
        return True


def state(path):
    current = query(path)
    if current:
        return current
    if process_exists(pid(path)):
        return "starting/unresponsive"
    return "stopped"


def start(path, command):
    with lock(path):
        old = state(path)
        if old != "stopped":
            raise RuntimeError(f"VM is {old}; refusing to start another instance")
        for name in SOCKETS:
            entry = path / name
            if entry.is_socket():
                entry.unlink()
            elif entry.exists() or entry.is_symlink():
                raise RuntimeError(f"Unexpected runtime file {entry}")
        # Keep history across restarts, including post-start diagnostics.
        with (path / "qemu.log").open("ab", buffering=0) as logfile:
            logfile.write(f"\n--- {time.strftime('%Y-%m-%d %H:%M:%S %z')} ---\n".encode())
            child = subprocess.Popen(command, stdin=subprocess.DEVNULL,
                                     stdout=logfile, stderr=logfile,
                                     start_new_session=True, close_fds=True)
            (path / "qemu.pid").write_text(f"{child.pid}\n")
        # Child uses a separate session, no inherited terminal and no QEMU daemonize.
        # This preserves stderr and survives SSH logout.
        deadline = time.monotonic() + 30
        while time.monotonic() < deadline:
            if child.poll() is not None:
                (path / "qemu.pid").unlink(missing_ok=True)
                lines = (path / "qemu.log").read_text(errors="replace").splitlines()
                raise RuntimeError("QEMU failed during startup:\n" + "\n".join(lines[-15:]))
            if query(path) is not None:
                print(f"VM started (PID {child.pid}); logs: {path}")
                return
            time.sleep(0.1)
        raise RuntimeError(f"QMP not ready; PID {child.pid} left running. Inspect {path / 'qemu.log'}")


def guest_shutdown(path):
    """Send QGA shutdown; successful guest-shutdown intentionally has no reply."""
    with connect(path / "agent.sock", 2) as sock:
        with sock.makefile("rb") as stream:
            # First verify the agent actually responds, not just its QEMU socket.
            sock.sendall(b'{"execute":"guest-ping","id":1}\n')
            receive_json(stream, 1)
            sock.sendall(b'{"execute":"guest-shutdown","arguments":{"mode":"powerdown"}}\n')


def stop(path, force=False, timeout=60):
    with lock(path):
        if state(path) == "stopped":
            print("VM already stopped")
            return
        if force:
            print("Forced power-off requested; guest data can be lost.")
            try:
                qmp(path, "quit")
            except ConnectionError:
                pass  # QEMU may close the socket before its reply.
        else:
            try:
                guest_shutdown(path)
                print("Guest-agent power-off requested.")
            except (OSError, ValueError, RuntimeError):
                qmp(path, "system_powerdown")
                print("Guest agent unavailable; virtual power button requested.")
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            # QMP closure alone is not proof of process exit.
            if query(path) is None and not process_exists(pid(path)):
                print("VM stopped")
                return
            time.sleep(0.3)
        raise RuntimeError("Shutdown not confirmed; VM was not killed. Check status and console.")


def terminal(path, channel):
    """Attach the terminal without making the VM a child of the console."""
    if not sys.stdin.isatty():
        raise RuntimeError("Use an interactive terminal (ssh -t)")
    with lock(path, channel), connect(path / (channel + ".sock")) as sock:
        sock.settimeout(None)
        fd = sys.stdin.fileno()
        original = termios.tcgetattr(fd)
        print("Ctrl-O: detach (the VM continues running). Ctrl-C goes to the guest.", flush=True)
        try:
            tty.setraw(fd)
            while True:
                ready, _, _ = select.select([fd, sock], [], [])
                if sock in ready:
                    data = sock.recv(65536)
                    if not data:
                        break
                    sys.stdout.buffer.write(data)
                    sys.stdout.buffer.flush()
                if fd in ready:
                    data = os.read(fd, 4096)
                    if not data:
                        break
                    before, sep, _ = data.partition(DETACH)
                    if before:
                        sock.sendall(before)
                    if sep:
                        break
        finally:
            termios.tcsetattr(fd, termios.TCSADRAIN, original)
        print("\nDetached.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("runtime")
    parser.add_argument("action", choices=["start", "status", "stop", "force-stop", "console", "debug"])
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    os.umask(0o077)
    path = runtime_dir(args.runtime)
    if args.action == "start":
        command = args.command
        if command and command[0] == "--":
            command = command[1:]
        if not command:
            parser.error("Missing QEMU launch command")
        start(path, command)
    elif args.action == "status":
        status = state(path)
        number = pid(path) if status != "stopped" else None
        print(f"{status} (PID {number or '-'})")
        return 0 if status not in ("stopped", "starting/unresponsive") else 1
    elif args.action == "stop":
        stop(path)
    elif args.action == "force-stop":
        stop(path, force=True)
    else:
        terminal(path, "console" if args.action == "console" else "monitor")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        print("\nInterrupted; the VM was not killed.", file=sys.stderr)
        sys.exit(130)
    except (OSError, ValueError, RuntimeError) as error:
        print(error, file=sys.stderr)
        sys.exit(1)
