#!/usr/bin/env python3
"""A telnet session lost while a command runs: the command stops as at
^C and the session ends, so that the next client gets a shell (esh -l
serves one session at a time). Also "ps" shows the session's line."""
import os
import re
import socket
import subprocess
import sys
import time

ESH = sys.argv[1] if len(sys.argv) > 1 else "./esh"


def read_until(s, text, timeout=3.0):
    data, end = b"", time.time() + timeout
    s.settimeout(0.2)
    while time.time() < end and text.encode() not in data:
        try:
            d = s.recv(4096)
            if not d:
                break
            data += d
        except socket.timeout:
            pass
    assert text.encode() in data, "expected %r, got %r" % (text, data)
    return data.decode(errors="replace")


def connect(port):
    for _ in range(50):
        try:
            return socket.create_connection(("127.0.0.1", port), timeout=3)
        except OSError:
            time.sleep(0.1)
    raise AssertionError("cannot connect to esh -l %d" % port)


def main():
    probe = socket.socket()
    probe.bind(("127.0.0.1", 0))
    port = probe.getsockname()[1]
    probe.close()
    p = subprocess.Popen([ESH, "-l", str(port)], stdout=subprocess.DEVNULL,
                         stderr=subprocess.DEVNULL)
    try:
        a = connect(port)
        read_until(a, "esh ready")
        a.sendall(b"while true; do :; done\r\n")
        time.sleep(0.5)
        a.close()       # gone while the loop runs
        b = connect(port)
        read_until(b, "esh ready")
        b.sendall(b"ps\r\n")
        out = read_until(b, "$ ", 3.0)
        # its own process, running "ps" (on Linux among all of them)
        assert re.search(r"^\* +%d .* ps\r?$" % p.pid, out, re.M), "ps: %r" % out
        b.sendall(b"exit\r\n")
        b.close()
    finally:
        p.kill()
        p.wait()


if __name__ == "__main__":
    try:
        main()
    except AssertionError as e:
        print("session:", e)
        sys.exit(1)
