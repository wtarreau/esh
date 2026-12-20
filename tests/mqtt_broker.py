#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""A minimal MQTT 3.1.1 broker for esh's "mqtt" tests: it accepts
connections one at a time, answers CONNECT (refusing user "bad" with
code 4, showing its last will if any), PUBLISH QoS 1 (PUBACK) and PINGREQ, and prints one line per
packet received:

    python3 tests/mqtt_broker.py PORTFILE [drop_after]

It listens on a free port, written to PORTFILE, and exits after 3 s
without a connection. With drop_after, it closes each connection after
that many PUBLISH, as a broker whose keepalive ran out would.
"""
import os, socket, sys


def recv_exact(c, n):
    b = b""
    while len(b) < n:
        d = c.recv(n - len(b))
        if not d:
            raise EOFError
        b += d
    return b


def packet(c):
    t = recv_exact(c, 1)[0]
    n, sh = 0, 0
    while True:
        d = recv_exact(c, 1)[0]
        n |= (d & 0x7f) << sh
        sh += 7
        if not d & 0x80:
            break
    return t, recv_exact(c, n)


def string(b, o):
    n = b[o] << 8 | b[o + 1]
    return b[o + 2:o + 2 + n].decode(), o + 2 + n


def serve(c, drop):
    pubs = 0
    while True:
        t, b = packet(c)
        if t >> 4 == 1:
            flags, keep = b[7], b[8] << 8 | b[9]
            cid, o = string(b, 10)
            user = pw = will = None
            if flags & 0x04:
                wt, o = string(b, o)
                wm, o = string(b, o)
                will = "will q%d r%d %s %r " % ((flags >> 3) & 3, (flags >> 5) & 1, wt, wm)
            if flags & 0x80:
                user, o = string(b, o)
            if flags & 0x40:
                pw, o = string(b, o)
            print("CONNECT id=%r %suser=%r pass=%r keepalive=%d" % (cid, will or "", user, pw, keep),
                  flush=True)
            c.sendall(b"\x20\x02\x00" + (b"\x04" if user == "bad" else b"\x00"))
        elif t >> 4 == 3:
            qos, o = (t >> 1) & 3, 0
            topic, o = string(b, 0)
            if qos:
                c.sendall(b"\x40\x02" + b[o:o + 2])
                o += 2
            print("PUBLISH q%d r%d %s %r" % (qos, t & 1, topic, b[o:].decode()), flush=True)
            pubs += 1
            if drop and pubs >= drop:
                return
        elif t >> 4 == 12:
            print("PINGREQ", flush=True)
            c.sendall(b"\xd0\x00")
        elif t >> 4 == 14:
            print("DISCONNECT", flush=True)
            return


def main():
    drop = int(sys.argv[2]) if len(sys.argv) > 2 else 0
    l = socket.socket()
    l.bind(("127.0.0.1", 0))
    l.listen(4)
    l.settimeout(3)
    tmp = sys.argv[1] + ".tmp"
    open(tmp, "w").write("%d\n" % l.getsockname()[1])
    os.rename(tmp, sys.argv[1])
    while True:
        try:
            c, _ = l.accept()
        except socket.timeout:
            return
        c.settimeout(3)
        try:
            serve(c, drop)
        except (EOFError, socket.timeout):
            print("EOF", flush=True)
        c.close()


if __name__ == "__main__":
    main()
