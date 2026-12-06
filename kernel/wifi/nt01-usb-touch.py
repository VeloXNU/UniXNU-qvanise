#!/usr/bin/env python3
"""Send one touch gesture to a booted NT01 using its QUD CDC control channel."""
import argparse
import fcntl
import json
import os
from pathlib import Path
import re
import select
import time
import zlib


OUT_BYTES = 4096
MAX_REPLY_BYTES = 512
FRAME = re.compile(rb"SXNU1R ([0-9a-f]{16}) ([0-9a-f]{8}) ([A-Z]+) (OK|ERR)( [^\r\n]*)? ([0-9a-f]{8})")


def coordinate(value):
    point = float(value)
    if not 0 <= point <= 1:
        raise argparse.ArgumentTypeError("coordinates must be between 0 and 1")
    return point


def on_target(runtime, tag):
    jobs = json.loads((runtime / "queue.json").read_text())["jobs"].values()
    return any(job["status"] == "running" and job["run_tag"] == tag
               and any(phase["phase"] == "boot" and phase.get("ok") for phase in job["phases"])
               for job in jobs)


def check_device(tty):
    path = (Path("/sys/class/tty") / tty.name / "device").resolve(strict=True)
    for node in (path, *path.parents):
        vendor, product = node / "idVendor", node / "idProduct"
        if vendor.exists() and product.exists():
            if vendor.read_text().strip() == "1209" and product.read_text().strip() == "316d":
                return
            break
    raise RuntimeError(f"{tty} is outside the NT01 QUD USB function")


def wait_reply(log, offset, verb, sequence, session):
    line = b""
    deadline = time.monotonic() + 5
    with log.open("rb") as capture:
        capture.seek(offset)
        while time.monotonic() < deadline:
            chunk = capture.read(4096)
            if not chunk:
                time.sleep(0.01)
                continue
            for part in chunk.split(b"\n")[:-1]:
                line += part
                for match in FRAME.finditer(line[: -1] if line.endswith(b"\r") else line):
                    body = match[0].rsplit(b" ", 1)[0]
                    if (len(match[0]) <= MAX_REPLY_BYTES and
                        zlib.crc32(body) == int(match[6], 16) and match[3] == verb and
                        int(match[2], 16) == sequence and
                        (session is None or session == int(match[1], 16))):
                        return match
                line = b""
            line = (line + chunk.rsplit(b"\n", 1)[-1])[-2 * MAX_REPLY_BYTES:]
    raise TimeoutError(f"no validated {verb.decode()} reply")


def exchange(fd, log, token, session=0, seq=0):
    body = f"SXNU1 {session:016x} {seq:08x} {token}".encode("ascii")
    frame = body + f" {zlib.crc32(body):08x}\n".encode("ascii")
    # The current NT01 receive path delivers a full 4 KiB DWC3 transfer.
    # Empty lines leave the parser idle, and the request fits in its RX ring.
    pending = frame.ljust(OUT_BYTES, b"\n")
    offset = log.stat().st_size
    deadline = time.monotonic() + 3
    while pending and time.monotonic() < deadline:
        if not select.select([], [fd], [], 0.1)[1]:
            continue
        try:
            pending = pending[os.write(fd, pending):]
        except BlockingIOError:
            time.sleep(0.01)
    if pending:
        raise TimeoutError("CDC OUT did not accept the complete frame")
    return wait_reply(log, offset, token.partition(":")[0].encode(), seq, session or None)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--plugbench", type=Path, default=Path("plugbench"))
    parser.add_argument("--tty", type=Path, default=Path("/dev/ttyACM0"))
    parser.add_argument("--run-tag", required=True, help="active NT01 Plugbench run tag")
    subparsers = parser.add_subparsers(dest="action", required=True)
    subparsers.add_parser("ping", help="check the USB control path without sending a gesture")
    for action in ("tap", "swipe"):
        command = subparsers.add_parser(action)
        command.add_argument("x0", type=coordinate, help="horizontal fraction from the left")
        command.add_argument("y0", type=coordinate, help="vertical fraction from the top")
        if action == "swipe":
            command.add_argument("x1", type=coordinate)
            command.add_argument("y1", type=coordinate)
            command.add_argument("--frames", type=int, choices=range(1, 121), default=45,
                                 metavar="1..120", help="8 ms per frame")
    args = parser.parse_args()
    runtime = args.plugbench / "runtime/devices/qvanise"
    log = runtime / "usb-capture-active.log"
    tag = args.run_tag.lower()
    if not re.fullmatch(r"0x[0-9a-f]{8}", tag):
        parser.error("run tag must be 0x followed by eight hex digits")

    try:
        with (runtime / "usb-touch.lock").open("a") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            if not on_target(runtime, tag) or tag.encode() not in log.read_bytes():
                raise RuntimeError("the requested run is outside the live USB capture")
            check_device(args.tty)
            fd = os.open(args.tty, os.O_WRONLY | os.O_NOCTTY | os.O_NONBLOCK | os.O_CLOEXEC)
            try:
                try:
                    hello = exchange(fd, log, "HELLO")
                except TimeoutError:
                    if not on_target(runtime, tag):
                        raise
                    hello = exchange(fd, log, "HELLO")
                fields = dict(part.split(b"=", 1) for part in (hello[5] or b"").split())
                session, last_seq = int(hello[1], 16), int(fields[b"last_seq"], 16)
                if hello[4] != b"OK" or not session or last_seq == 0xffffffff:
                    raise RuntimeError("QUD session unavailable")
                if not on_target(runtime, tag):
                    raise RuntimeError("the requested run ended during the handshake")
                token = "PING"
                if args.action != "ping":
                    x0, y0 = round(args.x0 * 30479), round(args.y0 * 20319)
                    if args.action == "tap":
                        x1, y1, frames = x0, y0, 15
                    else:
                        x1, y1 = round(args.x1 * 30479), round(args.y1 * 20319)
                        frames = args.frames
                    token = f"TOUCH:{x0:04x}{y0:04x}{x1:04x}{y1:04x}{frames:04x}"
                reply = exchange(fd, log, token, session, last_seq + 1)
            finally:
                os.close(fd)
            if reply[4] != b"OK":
                raise RuntimeError((reply[5] or b"").decode("ascii").strip() or "QUD rejected the request")
            print(reply[0].decode("ascii"))
    except (OSError, RuntimeError, ValueError, KeyError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
