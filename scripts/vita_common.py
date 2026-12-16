"""Shared helpers for scripts talking to a PS Vita running vitacompanion (FTP 1337, commands 1338).

Title ID: KRSH00001
Game data directory: ux0:/data/gms/karoshi
Shared log/debug directory: ux0:/data/gms/shared

The console's IP comes from the VITA_HOST environment variable (default 192.168.1.151).
"""
import contextlib
import ftplib
import io
import os
import socket
import subprocess
import sys
import time
from pathlib import Path

TITLE_ID = "KRSH00001"
NP_COMM_ID = "KRSH00001_00"
GAME_DATA_DIR = "ux0:/data/gms/karoshi"
SHARED = "ux0:/data/gms/shared"

DEFAULT_HOST = "192.168.1.151"
HOST = os.environ.get("VITA_HOST") or DEFAULT_HOST
FTP_PORT = 1337
COMMAND_PORT = 1338
LOCK_PATH = Path.home() / ".t3" / "vita-device.lock"


def ftp_connect(host=None, port=FTP_PORT, timeout=30):
    f = ftplib.FTP()
    f.connect(host or HOST, port, timeout=timeout)
    f.login()
    return f


@contextlib.contextmanager
def ftp_session(host=None):
    """One FTP connection, closed with QUIT."""
    f = ftp_connect(host)
    try:
        yield f
    finally:
        try:
            f.quit()
        except (OSError, EOFError, ftplib.Error):
            f.close()


def ftp_get(remote, host=None):
    """Returns the remote file's bytes, or None if it does not exist."""
    with ftp_session(host) as f:
        buf = io.BytesIO()
        try:
            f.retrbinary(f"RETR {remote}", buf.write)
        except ftplib.error_perm:
            return None
        return buf.getvalue()


def ftp_put(data_or_path, remote, host=None):
    """Uploads bytes or a local file."""
    data = data_or_path if isinstance(data_or_path, bytes) else Path(data_or_path).read_bytes()
    with ftp_session(host) as f:
        f.storbinary(f"STOR {remote}", io.BytesIO(data))


def ftp_delete(remote, host=None):
    """Deletes a remote file; a missing file is not an error."""
    with ftp_session(host) as f:
        try:
            f.delete(remote)
        except ftplib.error_perm:
            pass


def vc(cmd, timeout=120, host=None):
    """Runs a vitacompanion command chain and returns its output."""
    with socket.create_connection((host or HOST, COMMAND_PORT), timeout=10) as s:
        s.sendall((cmd + "\n").encode())
        s.settimeout(timeout)
        out = b""
        try:
            while True:
                chunk = s.recv(4096)
                if not chunk:
                    break
                out += chunk
        except socket.timeout:
            pass
    return out.decode(errors="replace")


@contextlib.contextmanager
def device_lock(holder, wait=1800, poll=10, path=None):
    """Holds the shared console lock file ~/.t3/vita-device.lock."""
    path = Path(path) if path else LOCK_PATH
    path.parent.mkdir(parents=True, exist_ok=True)
    line = f"{holder} {time.strftime('%H:%M')}"
    deadline = time.monotonic() + wait
    while True:
        try:
            fd = os.open(path, os.O_CREAT | os.O_EXCL | os.O_WRONLY)
        except FileExistsError:
            if time.monotonic() >= deadline:
                try:
                    current = path.read_text(encoding="utf-8", errors="replace").splitlines()[0]
                except (OSError, IndexError):
                    current = "?"
                raise TimeoutError(f"{path} still held after {wait} s by: {current}")
            time.sleep(poll)
            continue
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            f.write(f"{line}\npid {os.getpid()}\n")
        break
    try:
        yield
    finally:
        try:
            if path.read_text(encoding="utf-8", errors="replace").splitlines()[:1] == [line]:
                path.unlink()
        except OSError:
            pass


def main(argv):
    if len(argv) >= 3 and argv[0] == "hold" and argv[2] == "--" and len(argv) > 3:
        with device_lock(argv[1]):
            return subprocess.call(argv[3:])
    raise SystemExit(__doc__)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
