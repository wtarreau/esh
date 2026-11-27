#!/usr/bin/env python3
"""Drives esh through a pseudo-terminal to test line editing, history,
completion of commands and paths, multi-line input and ^C handling."""
import os
import pty
import select
import sys
import tempfile
import time

ESH = sys.argv[1] if len(sys.argv) > 1 else "./esh"
UP, LEFT, HOME = "\x1b[A", "\x1b[D", "\x1b[H"


class Term:
    def __init__(self):
        self.dir = tempfile.mkdtemp()
        self.pid, self.fd = pty.fork()
        if self.pid == 0:
            os.execv(ESH, [ESH, "-d", self.dir])
        self.buf = ""

    def send(self, s, delay=0.05):
        os.write(self.fd, s.encode())
        time.sleep(delay)

    def expect(self, text, timeout=3.0):
        end = time.time() + timeout
        while text not in self.buf:
            left = end - time.time()
            if left <= 0:
                raise AssertionError("expected %r, got %r" % (text, self.buf[-300:]))
            r, _, _ = select.select([self.fd], [], [], left)
            if r:
                try:
                    self.buf += os.read(self.fd, 4096).decode(errors="replace")
                except OSError:
                    break
        # consume up to the match so later expectations need new output
        self.buf = self.buf[self.buf.index(text) + len(text):]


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
    t.send("exit 3\r")
    _, st = os.waitpid(t.pid, 0)
    assert os.WEXITSTATUS(st) == 3, "exit status %d" % os.WEXITSTATUS(st)


if __name__ == "__main__":
    try:
        main()
    except AssertionError as e:
        print("pty_edit:", e)
        sys.exit(1)
