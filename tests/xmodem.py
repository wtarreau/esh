#!/usr/bin/env python3
"""xrecv, xsend and ysend against an independent XMODEM/YMODEM peer, esh
running on pipes, on a pseudo-terminal (whose output processing must be
turned off) and as a telnet server (binary mode, 255 doubled): XMODEM-1K
with a CRC, XMODEM with a checksum, YMODEM with the name and exact size, a
corrupted block sent again, binary bytes (NUL, CR, LF, ^Z, 255), and ^C.
Usage: xmodem.py ESH"""
import os, pty, random, select, shutil, socket, subprocess, sys, tempfile, time

SOH, STX, EOT, ACK, NAK, CAN, SUB = 1, 2, 4, 6, 21, 24, 26


def crc16(d):
    crc = 0
    for b in d:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xffff if crc & 0x8000 else (crc << 1) & 0xffff
    return crc


class Esh:
    def __init__(self, esh, d, mode):
        self.mode, self.buf, self.iac = mode, b"", 0
        self.nl = b"\n" if mode == "pipes" else b"\r\n"
        self.eol = b"\n" if mode == "pipes" else b"\r"   # what Enter sends
        if mode == "pipes":
            self.p = subprocess.Popen([esh, "-d", d], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                      stderr=subprocess.STDOUT)
            self.rfd, self.wfd = self.p.stdout.fileno(), self.p.stdin.fileno()
        elif mode == "pty":
            m, sl = pty.openpty()
            self.p = subprocess.Popen([esh, "-d", d], stdin=sl, stdout=sl, stderr=sl, close_fds=True)
            os.close(sl)
            self.rfd = self.wfd = m
        else:
            self.p = subprocess.Popen([esh, "-d", d, "-l", "47040"], stdout=subprocess.DEVNULL,
                                      stderr=subprocess.DEVNULL)
            for _ in range(50):
                try:
                    self.sock = socket.create_connection(("127.0.0.1", 47040))
                    break
                except OSError:
                    time.sleep(0.1)
            self.rfd = self.wfd = self.sock.fileno()
        if mode != "pipes":
            self.until(b"$ ")       # typing earlier would be flushed
        self.done()

    def close(self):
        if self.mode == "telnet":
            self.sock.close()
        else:
            os.close(self.wfd)
        self.p.terminate()
        self.p.wait(5)

    def send(self, b):
        if self.mode == "telnet":
            b = b.replace(b"\xff", b"\xff\xff")
        os.write(self.wfd, b)

    def getc(self, t=5):
        while True:
            if not self.buf:
                r, _, _ = select.select([self.rfd], [], [], t)
                if not r:
                    return None
                try:
                    self.buf = os.read(self.rfd, 4096)
                except OSError:
                    return None
                if not self.buf:
                    return None
            c, self.buf = self.buf[0], self.buf[1:]
            if self.mode != "telnet":
                return c
            # telnet: IAC IAC is 255, other commands are skipped
            if self.iac == 0:
                if c != 255:
                    return c
                self.iac = 1
            elif self.iac == 1:
                if c == 255:
                    self.iac = 0
                    return c
                self.iac = 2 if c >= 251 else 0
            else:
                self.iac = 0

    def read(self, n, t=5):
        out = bytearray()
        while len(out) < n:
            c = self.getc(t)
            if c is None:
                raise Exception("timeout after %d of %d bytes" % (len(out), n))
            out.append(c)
        return bytes(out)

    def until(self, text, t=10):
        out, end = b"", time.time() + t
        while text not in out:
            c = self.getc(max(0.01, end - time.time()))
            if c is None:
                raise Exception("no %r in %r" % (text, out))
            out += bytes([c])
        return out

    def cmd(self, line, wait):
        """runs a transfer command, up to the end of its message"""
        self.send(line.encode() + self.eol)
        return self.until(wait.encode()) + self.until(b"cancels" + self.nl)

    def done(self):
        """the output until the shell is back; the echo of the line typed
        reads @d""one
        """
        self.send(b'echo @d""one' + self.eol)
        return self.until(b"@done" + self.nl, 30)


def block(num, data, size, crc=True):
    data = data.ljust(size, b"\0" if num == 0 else bytes([SUB]))
    b = bytes([STX if size == 1024 else SOH, num & 0xff, ~num & 0xff]) + data
    if crc:
        c = crc16(data)
        return b + bytes([c >> 8, c & 0xff])
    return b + bytes([sum(data) & 0xff])


def send_blocks(e, blocks, corrupt=None):
    for i, b in enumerate(blocks):
        for _ in range(5):
            if corrupt == i:
                e.send(b[:-1] + bytes([b[-1] ^ 1]))
                corrupt = None
            else:
                e.send(b)
            c = e.getc()
            if c == ACK:
                break
            if c != NAK:
                raise Exception("block %d: got %r" % (i, c))
        else:
            raise Exception("block %d never acknowledged" % i)


def xmodem_send(e, data, corrupt=None):
    if e.getc() != ord("C"):
        raise Exception("no 'C'")
    send_blocks(e, [block(i // 1024 + 1, data[i:i + 1024], 1024) for i in range(0, len(data), 1024)], corrupt)
    e.send(bytes([EOT]))
    if e.getc() != ACK:
        raise Exception("EOT not acknowledged")


def ymodem_send(e, name, data):
    if e.getc() != ord("C"):
        raise Exception("no 'C'")
    send_blocks(e, [block(0, name.encode() + b"\0" + str(len(data)).encode() + b" 0", 128)])
    if e.getc() != ord("C"):
        raise Exception("no 'C' after block 0")
    send_blocks(e, [block(i // 1024 + 1, data[i:i + 1024], 1024) for i in range(0, len(data), 1024)])
    e.send(bytes([EOT]))
    if e.getc() != ACK:
        raise Exception("EOT not acknowledged")
    if e.getc() != ord("C"):
        raise Exception("no 'C' for the end of the batch")
    send_blocks(e, [block(0, b"", 128)])


def receive(e, crc=True, ymodem=False):
    e.send(b"C" if crc else bytes([NAK]))
    data, name, size, expect, nak_eot = b"", None, None, 0 if ymodem else 1, ymodem
    while True:
        c = e.getc(15)
        if c == EOT:
            if nak_eot:
                # as many YMODEM receivers do
                e.send(bytes([NAK]))
                nak_eot = False
                continue
            e.send(bytes([ACK]))
            break
        if c not in (SOH, STX):
            raise Exception("got %r instead of a block" % c)
        n = 1024 if c == STX else 128
        num, inv = e.read(2)
        body = e.read(n + (2 if crc else 1))
        d, chk = body[:n], body[n:]
        ok = (crc16(d) == (chk[0] << 8 | chk[1])) if crc else (sum(d) & 0xff) == chk[0]
        if not ok or num ^ inv != 0xff or num != expect & 0xff:
            raise Exception("bad block %d (expected %d)" % (num, expect))
        e.send(bytes([ACK]))
        if num == 0 and expect == 0:
            fields = d.split(b"\0")
            name, size = fields[0].decode(), int(fields[1].split()[0])
            e.send(b"C")
        else:
            data += d
        expect += 1
    if ymodem:
        e.send(b"C")
        c = e.getc()
        num, inv = e.read(2)
        body = e.read(130)
        if c != SOH or num != 0 or body[0] != 0:
            raise Exception("no empty block 0 at the end")
        e.send(bytes([ACK]))
        data = data[:size]
    return name, data


def main():
    esh = os.path.abspath(sys.argv[1])
    d = tempfile.mkdtemp()
    fails = []
    rnd = random.Random(1)
    data = bytes(rnd.randrange(256) for _ in range(5000)) + b"\0\r\n\x1a\xff\xff\r\x00end"
    ydata = b"exact size\x1a\x1a\x1a" + bytes(range(256)) * 9
    def check(name, f):
        try:
            f()
            print("  %-6s %-34s ok" % (e.mode, name))
        except Exception as ex:
            print("  %-6s %-34s FAILED: %s" % (e.mode, name, ex))
            fails.append(name)

    def t_xrecv():
        e.cmd("xrecv f1", "now")
        xmodem_send(e, data, corrupt=2)
        e.until(b"bytes received")
        got = open(os.path.join(d, "f1"), "rb").read()
        if got != data:
            raise Exception("file differs: %d bytes instead of %d" % (len(got), len(data)))

    def t_yrecv():
        e.cmd("xrecv", "YMODEM now")
        ymodem_send(e, "some/dir/y.bin", ydata)
        out = e.done()
        got = open(os.path.join(d, "y.bin"), "rb").read()
        if got != ydata or b"2317 bytes received in y.bin" not in out:
            raise Exception("file differs: %d bytes, %r" % (len(got), out))

    def t_yrecv_dir():
        e.send(b"mkdir sub" + e.eol)
        e.done()
        e.cmd("xrecv sub/", "YMODEM now")
        ymodem_send(e, "z.bin", b"tiny")
        e.until(b"bytes received")
        if open(os.path.join(d, "sub", "z.bin"), "rb").read() != b"tiny":
            raise Exception("file differs")

    def t_xsend_crc():
        e.cmd("xsend f1", "now")
        _, got = receive(e)
        e.until(b"bytes sent")
        if got.rstrip(bytes([SUB])) != data:
            raise Exception("data differs")

    def t_xsend_sum():
        e.cmd("xsend f1", "now")
        _, got = receive(e, crc=False)
        e.until(b"bytes sent")
        if got[:len(data)] != data or len(got) % 128:
            raise Exception("data differs")

    def t_ysend():
        e.cmd("ysend y.bin", "now")
        name, got = receive(e, ymodem=True)
        e.until(b"bytes sent")
        if name != "y.bin" or got != ydata:
            raise Exception("got %r, %d bytes" % (name, len(got)))

    def t_cancel():
        e.cmd("xrecv f2", "now")
        if e.getc() != ord("C"):
            raise Exception("no 'C'")
        e.send(b"\x03")
        out = e.done()
        if b"transfer failed" not in out or os.path.exists(os.path.join(d, "f2")):
            raise Exception(repr(out))

    def t_xmodem_noname():
        e.cmd("xrecv", "YMODEM now")
        if e.getc() != ord("C"):
            raise Exception("no 'C'")
        e.send(block(1, b"no name", 1024))
        out = e.until(b"xrecv file" + e.nl)
        e.done()
        if b"gives no name" not in out:
            raise Exception(repr(out))

    for mode in ("pipes", "pty", "telnet"):
        for f in os.listdir(d):
            p = os.path.join(d, f)
            shutil.rmtree(p) if os.path.isdir(p) else os.remove(p)
        e = Esh(esh, d, mode)
        for name, f in [("xrecv, XMODEM-1K, a bad block", t_xrecv), ("xrecv, YMODEM", t_yrecv),
                        ("xrecv dir/, YMODEM", t_yrecv_dir), ("xsend, CRC", t_xsend_crc),
                        ("xsend, checksum", t_xsend_sum), ("ysend", t_ysend),
                        ("xrecv, ^C", t_cancel), ("xrecv, XMODEM without name", t_xmodem_noname)]:
            check(name, f)
        e.close()
    shutil.rmtree(d)
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
