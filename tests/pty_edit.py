#!/usr/bin/env python3
"""Drives esh through a pseudo-terminal to test line editing, history,
completion of commands and paths, multi-line input and ^C handling."""
import fcntl
import os
import pty
import re
import struct
import termios
import select
import sys
import tempfile
import time

ESH = sys.argv[1] if len(sys.argv) > 1 else "./esh"
UP, LEFT, HOME = "\x1b[A", "\x1b[D", "\x1b[H"


class Term:
    def __init__(self, cols=0):
        self.dir = tempfile.mkdtemp()
        self.pid, self.fd = pty.fork()
        if self.pid == 0:
            os.execv(ESH, [ESH, "-d", self.dir])
        if cols:
            fcntl.ioctl(self.fd, termios.TIOCSWINSZ, struct.pack("HHHH", 24, cols, 0, 0))
        self.buf = ""
        self.all = ""

    def send(self, s, delay=0.05):
        os.write(self.fd, s.encode())
        time.sleep(delay)

    def drain(self, wait=0.3):
        """reads what came within wait seconds of silence"""
        while select.select([self.fd], [], [], wait)[0]:
            d = os.read(self.fd, 4096).decode(errors="replace")
            self.buf += d
            self.all += d

    def expect(self, text, timeout=3.0):
        end = time.time() + timeout
        while text not in self.buf:
            left = end - time.time()
            if left <= 0:
                raise AssertionError("expected %r, got %r" % (text, self.buf[-300:]))
            r, _, _ = select.select([self.fd], [], [], left)
            if r:
                try:
                    d = os.read(self.fd, 4096).decode(errors="replace")
                    self.buf += d
                    self.all += d
                except OSError:
                    break
        # consume up to the match so later expectations need new output
        self.buf = self.buf[self.buf.index(text) + len(text):]


class Screen:
    """The VT100 subset the line editor sends, with the pending wrap of
    the last column, to look at what a narrow terminal shows."""
    def __init__(self, cols, rows=24):
        self.cols, self.rows = cols, rows
        self.s = [[" "] * cols for _ in range(rows)]
        self.x = self.y = 0
        self.wrap = False

    def lf(self):
        if self.y == self.rows - 1:
            self.s = self.s[1:] + [[" "] * self.cols]
        else:
            self.y += 1

    def feed(self, data):
        for m in re.finditer(r"\x1b\[([0-9;]*)([A-Za-z])|(.)", data, re.S):
            if m.group(3) is not None:
                ch = m.group(3)
                if ch == "\r":
                    self.x, self.wrap = 0, False
                elif ch == "\n":
                    self.lf()
                    self.wrap = False
                elif ch == "\b":
                    self.x, self.wrap = max(0, self.x - 1), False
                elif ch >= " ":
                    if self.wrap:
                        self.x, self.wrap = 0, False
                        self.lf()
                    self.s[self.y][self.x] = ch
                    if self.x == self.cols - 1:
                        self.wrap = True
                    else:
                        self.x += 1
                continue
            n = int(m.group(1) or 0)
            f = m.group(2)
            self.wrap = False
            if f == "A":
                self.y = max(0, self.y - max(n, 1))
            elif f == "B":
                self.y = min(self.rows - 1, self.y + max(n, 1))
            elif f == "C":
                self.x = min(self.cols - 1, self.x + max(n, 1))
            elif f == "D":
                self.x = max(0, self.x - max(n, 1))
            elif f == "K":
                self.s[self.y][self.x:] = [" "] * (self.cols - self.x)
            elif f == "J":
                self.s[self.y][self.x:] = [" "] * (self.cols - self.x)
                for r in range(self.y + 1, self.rows):
                    self.s[r] = [" "] * self.cols

    def text(self):
        return "\n".join("".join(r).rstrip() for r in self.s).rstrip()


def wrapped():
    """A line longer than a 20 column terminal, edited across its rows."""
    t = Term(20)
    t.expect("$ ")
    long = "echo 0123456789abcdefghijklmnopqrstuvwxyz"
    t.send(long + LEFT * 30 + "_" + "\x05" + "!" + "\r")
    t.expect("012345_6789abcdefghijklmnopqrstuvwxyz!\r\n")
    t.expect("$ ")
    sc = Screen(20)
    sc.feed(t.all)
    got = sc.text().split("\n")
    want = ["$ echo 012345_6789ab", "cdefghijklmnopqrstuv", "wxyz!",
            "012345_6789abcdefghi", "jklmnopqrstuvwxyz!", "$"]
    assert got[-len(want):] == want, "wrapped screen:\n%s" % sc.text()
    # ending on the last column (the cursor then below), edited before
    # it and after it
    t.all = ""
    t.send("echo " + "x" * 33 + LEFT + "y" + "\x05" + "\x08")
    t.drain()
    sc = Screen(20)
    sc.feed("$ " + t.all)
    want = ["$ echo " + "x" * 13, "x" * 19 + "y"]
    assert sc.text().split("\n") == want and (sc.y, sc.x) == (2, 0), \
        "last column:\n%s %r" % (sc.text(), (sc.y, sc.x))
    t.send("z")
    t.drain()
    sc = Screen(20)
    sc.feed("$ " + t.all)
    assert sc.text().split("\n") == want + ["z"] and (sc.y, sc.x) == (2, 1), \
        "after it:\n%s %r" % (sc.text(), (sc.y, sc.x))
    t.send("\r")
    t.send("exit\r")
    os.waitpid(t.pid, 0)


def main():
    t = Term()
    t.expect("$ ")
    # typed text never equals the expected output (quotes are removed by
    # the shell), so matches cannot come from the terminal echo
    checks = [
        ("echo he''llo\r", "hello\r\n"),
        (UP + "\r", "hello\r\n"),                                  # history
        ("echo w''rld" + LEFT * 3 + "o\r", "world\r\n"),           # insert
        ("garbage\x01\x0becho cle''ared\r", "cleared\r\n"),        # ^A ^K
        ("echo bad\x17\x17echo go''od\r", "good\r\n"),             # ^W twice
        ("echo no\x03", "^C"),                                     # ^C cancels
        ("echo y''es\r", "yes\r\n"),
        ("for i in 1 2; do\r", "> "),                              # PS2
        ("echo it$i\r", "> "),
        ("done\r", "it2\r\n"),
        ("ech\t", "echo "),                                        # completion
        ("ta''b\r", "tab\r\n"),
        ("mkdir subdir; echo con''tent > subdir/file1\r", "$ "),   # paths
        ("cat sub\t", "dir/"),
        ("fi\t", "le1 "),
        ("\r", "content\r\n"),
        ("cd /sub\t", "dir/"),
        ("\r", "$ "),
        ("p''wd\r", "/subdir\r\n"),
        ("read -p 'name? ' n; echo \"hi $n\"\r", "name? "),
        ("bob\r", "hi bob\r\n"),
        ("x:=6*7; echo $x\r", "42\r\n"),
        ("ome" + HOME + "echo h''\r", "home\r\n"),                   # Home key
    ]
    # commands reading the console get edited lines, ^D ends the input,
    # ^C interrupts, inkey still reads raw keys
    checks += [
        ("hexdump\r", "hexdump\r\n"),
        ("abc\r", "abc\r\n"),
        ("\x04", "61 62 63 0a"),
        ("cat\r", "cat\r\n"),
        ("line1\r", "line1\r\nline1\r\n"),                         # echo + output
        ("\x03", "^C\r\n$ "),
        ("echo s''t=$?\r", "st=130\r\n"),
        ("inkey k; echo k''ey=$k\r", "\r\n"),
        ("z", "key=z\r\n"),
        ("read -t 200 x; echo s''t=$?\r", "st=2\r\n"),               # timeout
        ("read -t 3000 x; echo \"x=[$x]\"\r", "\r\n"),
        ("typed in time\r", "x=[typed in time]\r\n"),
    ]
    # stty: speed, extra erase key, no echo for passwords
    checks += [
        ("stty 9600 erase ^X; s''tty\r", "speed 9600 baud; erase ^H ^? ^X; echo\r\n"),
        ("echo abcd\x18\x18ef\r", "abef\r\n"),
        ("stty -echo; read pw; stty echo; echo \"pw=$pw\"\r", "\r\n"),
        ("secret\r", "\r\npw=secret\r\n"),
    ]
    for keys, want in checks:
        t.send(keys)
        t.expect(want)
    # ^C interrupts a running loop
    t.send("while true; do :; done\r", 0.3)
    t.send("\x03")
    t.expect("^C")
    t.send("echo alive\r")
    t.expect("alive\r\n")
    # still after more keys than the type-ahead holds (16)
    t.send("while true; do :; done\r", 0.3)
    for _ in range(40):
        t.send("\r", 0.02)
    t.send("\x03")
    t.expect("^C")
    t.send("echo alive again\r")
    t.expect("alive again\r\n")
    # "kill" of the shell's own number (0, the only one): as a ^C, and
    # one sent while nothing runs does not cut the next line short
    t.send("while true; do kill 0; done\r", 0.3)
    t.expect("^C")
    t.send("kill 0\r")
    t.send("echo after\r")
    t.expect("after\r\n")
    # ^C in a program (a "#!" file run by name) stops it and the rest
    # of the caller's line, once
    t.send("printf '#!esh\\nwhile true; do :; done\\n' > /loop\r")
    start = len(t.all)
    t.send("/loop; echo not-reached\r", 0.3)
    t.send("\x03")
    t.expect("^C")
    t.send("echo alive in the caller\r")
    t.expect("alive in the caller\r\n")
    seg = t.all[start:]
    assert "\nnot-reached" not in seg, "the caller went on after ^C: %r" % seg
    assert seg.count("^C") == 1, "^C told %d times: %r" % (seg.count("^C"), seg)
    t.send("exit 3\r")
    _, st = os.waitpid(t.pid, 0)
    assert os.WEXITSTATUS(st) == 3, "exit status %d" % os.WEXITSTATUS(st)
    wrapped()


if __name__ == "__main__":
    try:
        main()
    except AssertionError as e:
        print("pty_edit:", e)
        sys.exit(1)
