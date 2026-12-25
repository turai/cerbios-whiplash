#!/usr/bin/env python3
"""Prints the stats frames netstats.dll broadcasts (EtherType 0x88B5), one
line per console per second, and the crash logs crashlog.dll broadcasts as it
crashes and again on the boot after (same EtherType, printed once per crash; also saved to
crash-<mac>-<time>.log here). Raw socket: run as root (or with CAP_NET_RAW).

    sudo ./listen.py            all interfaces
    sudo ./listen.py --raw      also the frame bytes, for checking the layout
"""
import socket
import struct
import sys
import time

ETHERTYPE = 0x88B5
# The payload after the Ethernet header (docs/plugins.md, "netstats frame").
PAYLOAD = struct.Struct("<4sBBHIIIBBBBHHIIIIIIQQ")
# crashlog.dll's: magic, version, reserved, text length, sequence, title id, then the text.
CRASH = struct.Struct("<4sBBHII")


def rate(b):
    if b >= 1 << 20:
        return f"{b / (1 << 20):.1f} MB/s"
    if b >= 1 << 10:
        return f"{b / (1 << 10):.1f} KB/s"
    return f"{b} B/s"


last_crash = {}  # mac -> text: the log is repeated, print it once


def crash_log(frame):
    magic, version, _, length, seq, title = CRASH.unpack_from(frame, 14)
    text = frame[14 + CRASH.size:14 + CRASH.size + length].decode("ascii", "replace")
    mac = frame[6:12].hex(":")
    if last_crash.get(mac) == text:
        return
    last_crash[mac] = text
    stamp = time.strftime("%Y%m%d-%H%M%S")
    name = f"crash-{mac.replace(':', '')}-{stamp}.log"
    with open(name, "w") as f:
        f.write(text)
    bar = "!" * 60
    print(f"{bar}\n{mac} CRASHED (title {title:08x}), saved to {name}:\n{text.rstrip()}\n{bar}", flush=True)


def main():
    raw = "--raw" in sys.argv[1:]
    s = socket.socket(socket.AF_PACKET, socket.SOCK_RAW, socket.htons(ETHERTYPE))
    while True:
        frame = s.recv(2048)
        if len(frame) < 14 + CRASH.size or struct.unpack_from("!H", frame, 12)[0] != ETHERTYPE:
            continue
        if frame[14:18] == b"CRLG":
            crash_log(frame)
            continue
        if len(frame) < 14 + PAYLOAD.size:
            continue
        (magic, version, size, interval, seq, title, uptime, cpu_t, board_t, fan, _, fps10, mhz,
         mem_total, mem_free, tx_s, rx_s, ttx_s, trx_s, tx, rx) = PAYLOAD.unpack_from(frame, 14)
        if magic != b"CRBS" or version < 1:
            continue
        mac = frame[6:12].hex(":")
        fps = f"{fps10 / 10:.1f}" if fps10 else "?"
        print(f"{mac} #{seq} title {title:08x} up {uptime // 1000}s | CPU {cpu_t} C board {board_t} C "
              f"fan {fan}% | {mhz} MHz | FPS {fps} | mem {mem_free // 1024}/{mem_total // 1024} MB free | "
              f"up {rate(tx_s)} down {rate(rx_s)} (game up {rate(ttx_s)} down {rate(trx_s)})", flush=True)
        if raw:
            print("    " + frame.hex(), flush=True)


if __name__ == "__main__":
    try:
        main()
    except PermissionError:
        sys.exit("raw socket: run as root")
    except KeyboardInterrupt:
        pass
