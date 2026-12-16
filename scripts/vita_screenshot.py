"""Takes a screenshot of the running Karoshi (KRSH00001) app over FTP (debugMode=1 required).

Usage:
    python scripts/vita_screenshot.py [out.png] [--host HOST]
"""
import argparse
import ftplib
import io
import struct
import time
from pathlib import Path

from PIL import Image

from vita_common import FTP_PORT, HOST, SHARED, ftp_connect


def main():
    ap = argparse.ArgumentParser(description="Capture a live framebuffer screenshot from Karoshi on PS Vita.")
    ap.add_argument("out", nargs="?", default="build/screenshot.png")
    ap.add_argument("--host", default=HOST)
    ap.add_argument("--port", type=int, default=FTP_PORT)
    ap.add_argument("--timeout", type=float, default=15)
    args = ap.parse_args()

    ftp = ftp_connect(args.host, args.port, timeout=10)
    ftp.cwd(SHARED)
    try:
        ftp.delete("screenshot.raw")
    except ftplib.error_perm:
        pass
    ftp.storbinary("STOR screenshot.req", io.BytesIO(b"1"))

    deadline = time.time() + args.timeout
    data = None
    while time.time() < deadline:
        time.sleep(0.5)
        if "screenshot.raw" in ftp.nlst():
            buf = io.BytesIO()
            ftp.retrbinary("RETR screenshot.raw", buf.write)
            data = buf.getvalue()
            break
    ftp.quit()
    if data is None:
        raise SystemExit("No screenshot: is Karoshi (KRSH00001) running with debugMode=1?")

    width, height, pitch = struct.unpack("<III", data[:12])
    img = Image.frombuffer("RGBA", (pitch, height), data[12:12 + pitch * height * 4], "raw", "RGBA", 0, 1)
    out_path = Path(args.out)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    img.crop((0, 0, width, height)).convert("RGB").save(out_path)
    print(f"saved {out_path} ({width}x{height})")


if __name__ == "__main__":
    main()
