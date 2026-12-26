#!/usr/bin/env python3
"""Runs tests/*.esh scripts on the ESP32 port in Espressif's QEMU.

Each script is typed into a file on the emulated serial console of a
freshly booted board with an empty file system, then run with arguments
"a1" and "b 2" like tests/run.sh does, and what the board prints is
compared with the script's .out file, the reference from the Unix port.
The build must use the "QEMU Ethernet" option (see doc/HOWTO-ESP.txt); the
network is then reachable with telnet on localhost:2323.

    . $IDF_PATH/export.sh
    python3 tests/qemu_esp32.py BUILD_DIR [test...]   # default: all that apply
    python3 tests/qemu_esp32.py BUILD_DIR -i          # console, Ctrl-A X quits

net.esh, http.esh and mqtt.esh are skipped since they need servers on
the same machine, and deep.esh since it nests deeper than the stack of a
shell task allows. The results that differ only because "long" has 32
bits, or by the RAM disk in listings of the root, are accepted. The
pseudo-test "telnet" checks "ping" to QEMU's gateway, "mqtt" to
tests/mqtt_broker.py on the PC, "httpd -e" from the PC (port 2380), the
telnet password (printed at startup), a telnet session, its own current
directory, and HTTP requests from the board to a server on the PC, by
hand and with "http get".
"""
import os, re, select, shutil, subprocess, sys, tempfile, time

TOP = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def images(build, dest):
    """flash (with an empty file system) and efuse images made in dest"""
    flash = os.path.join(dest, "flash.bin")
    efuse = os.path.join(dest, "efuse.bin")
    subprocess.check_call([sys.executable, "-m", "esptool", "--chip=esp32", "merge_bin",
                           "--output=" + flash, "--fill-flash-size=4MB", "@flash_args"],
                          cwd=build, stdout=subprocess.DEVNULL)
    sys.path.insert(0, os.path.join(os.environ["IDF_PATH"], "tools"))
    from idf_py_actions.qemu_ext import QEMU_TARGETS
    open(efuse, "wb").write(QEMU_TARGETS["esp32"].default_efuse)
    return flash, efuse


def qemu_cmd(flash, efuse):
    return ["qemu-system-xtensa", "-M", "esp32", "-m", "4M",
            "-drive", "file=%s,if=mtd,format=raw" % flash,
            "-drive", "file=%s,if=none,format=raw,id=efuse" % efuse,
            "-global", "driver=nvram.esp32.efuse,property=drive,value=efuse",
            "-global", "driver=timer.esp32.timg,property=wdt_disable,value=true",
            "-nic", "user,model=open_eth,hostfwd=tcp::2323-:23,hostfwd=tcp::2380-:80",
            "-display", "none", "-monitor", "none", "-serial", "stdio"]


class Board:
    def __init__(self, flash, efuse):
        # a copy, so that every test starts with an empty file system
        self.tmp = tempfile.mkdtemp()
        f = os.path.join(self.tmp, "flash.bin")
        shutil.copy(flash, f)
        self.p = subprocess.Popen(qemu_cmd(f, efuse), stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        self.out = b""

    def read(self, t):
        r, _, _ = select.select([self.p.stdout], [], [], t)
        if r:
            d = os.read(self.p.stdout.fileno(), 65536)
            self.out += d
            return d
        return b""

    def wait_prompt(self, timeout=60):
        """until the board shows a prompt and stays silent for 0.3 s"""
        end = time.time() + timeout
        while time.time() < end:
            if self.out.endswith((b"$ ", b"> ")) and not self.read(0.3):
                return True
            self.read(0.1)
        return False

    def send(self, line):
        for ch in line.encode():
            self.p.stdin.write(bytes([ch]))
            self.p.stdin.flush()
            time.sleep(0.002)  # the emulated UART has a small FIFO

    def close(self):
        self.p.kill()
        self.p.wait()
        shutil.rmtree(self.tmp)


def clean(b):
    # UTF-8 as the board prints it (e.g. "json"), Latin-1 if it is not
    try:
        t = b.decode("utf-8")
    except UnicodeDecodeError:
        t = b.decode("latin1")
    s = re.sub(r"\x1b\[[0-9;?]*[A-Za-z]", "", t).replace("\r", "")
    # the final prompt is not part of the output
    return s[:-2] if s.endswith("$ ") else s


def run_test(flash, efuse, name):
    text = open(os.path.join(TOP, "tests", name + ".esh")).read()
    want = open(os.path.join(TOP, "tests", name + ".out")).read()
    want = re.sub(r"\[exit \d+\]\n$", "", want)
    # long is 32-bit on the ESP32
    want = want.replace("18446744073709551615", "4294967295").replace("1099511627776", "256")
    b = Board(flash, efuse)
    try:
        if not b.wait_prompt():
            return "no prompt"
        # the script is typed into a file without echo, ^V before a tab
        # inserting it instead of completing, then run like run.sh does
        b.send("stty -echo; cat > .t.esh\r")
        time.sleep(0.5)
        for l in text.split("\n")[:-1]:
            b.send(l.replace("\t", "\x16\t") + "\r")
            time.sleep(0.03)
        b.send("\x04")
        b.wait_prompt()
        b.out = b""
        b.send("size .t.esh\r")
        b.wait_prompt()
        n = re.search(rb"(\d+)", b.out)
        if not n or int(n.group(1)) != len(text.encode()):
            return ".t.esh has %s bytes instead of %d" % (n and n.group(1), len(text.encode()))
        b.out = b""
        b.send(". .t.esh a1 'b 2'\r")
        if not b.wait_prompt(300):
            return "timeout, last output:\n" + clean(b.out)[-1500:]
        got = clean(b.out)
    finally:
        b.close()
    got = got[1:] if got.startswith("\n") else got  # the Enter key
    # the RAM disk the ESP32 application mounts at /ram shows in listings
    # of the root, which the Unix port does not have
    got = got.replace("     dir  ram/\n", "")
    if got == want:
        return None
    import difflib
    return "".join(difflib.unified_diff(want.splitlines(1), got.splitlines(1), "unix", "qemu"))


def run_net(flash, efuse):
    """a telnet session with its own current directory, and a TCP
    connection from the board to an HTTP server on the PC (10.0.2.2)"""
    import http.server, socket, threading
    www = tempfile.mkdtemp()
    open(os.path.join(www, "hi.txt"), "w").write("hello from the PC\n")

    class Handler(http.server.SimpleHTTPRequestHandler):
        def __init__(self, *a):
            super().__init__(*a, directory=www)

        def log_message(self, *a):
            pass

    httpd = http.server.HTTPServer(("127.0.0.1", 0), Handler)
    threading.Thread(target=httpd.serve_forever, daemon=True).start()
    b = Board(flash, efuse)
    try:
        if not b.wait_prompt():
            return "no prompt"
        m = re.search(rb"telnet password: (\S+)", b.out)
        if not m:
            return "no telnet password at startup: " + clean(b.out)
        pw = m.group(1)
        b.send("mkdir con; cd con\r")
        b.wait_prompt()
        for i in range(20):  # DHCP takes a moment after the boot
            b.out = b""
            b.send("ip\r")
            b.wait_prompt()
            if b"10.0.2.15" in b.out:
                break
            time.sleep(0.5)
        else:
            return "no address: " + clean(b.out)
        # one ICMP echo to QEMU's gateway, which answers, and to nobody
        b.out = b""
        b.send("ping 10.0.2.2; echo \"s=$? ms=$PINGMS\"; ping 10.0.2.99 500; echo \"s=$?\"\r")
        b.wait_prompt(15)
        got = clean(b.out)
        if not re.search(r"reply from 10.0.2.2: \d+\.\d{3} ms\ns=0 ms=\d+\n", got) or \
                "no reply from 10.0.2.99\ns=1" not in got:
            return "ping: " + got
        # MQTT to tests/mqtt_broker.py on the PC, closing after 2 messages
        bdir = tempfile.mkdtemp()
        broker = subprocess.Popen([sys.executable, os.path.join(TOP, "tests", "mqtt_broker.py"),
                                   os.path.join(bdir, "port"), "2"], stdout=subprocess.PIPE)
        for i in range(50):
            if os.path.exists(os.path.join(bdir, "port")):
                break
            time.sleep(0.1)
        bport = int(open(os.path.join(bdir, "port")).read())
        b.out = b""
        b.send("mqtt connect -i qemu 10.0.2.2:%d && for i in 1 2 3; do mqtt pub t m$i; sleep 0.3; "
               "done; mqtt pub -q 1 t q && mqtt ping && echo mqtt ok; mqtt close\r" % bport)
        b.wait_prompt(30)
        blog = broker.communicate(timeout=10)[0].decode()
        shutil.rmtree(bdir)
        want = ("CONNECT id='qemu' user=None pass=None keepalive=0\nPUBLISH q0 r0 t 'm1'\n"
                "PUBLISH q0 r0 t 'm2'\nCONNECT id='qemu' user=None pass=None keepalive=0\n"
                "PUBLISH q0 r0 t 'm3'\nPUBLISH q1 r0 t 'q'\nCONNECT id='qemu' user=None "
                "pass=None keepalive=0\nPINGREQ\nDISCONNECT\n")
        if "mqtt ok" not in clean(b.out) or blog != want:
            return "mqtt: %s\nbroker:\n%s" % (clean(b.out), blog)
        # pages made by a command, fetched from the PC, then ^C
        b.out = b""
        b.send("httpd -q -e 'echo \"page $HTTP_PATH $HTTP_QUERY\"; HTTP_STATUS=201'\r")
        time.sleep(1)
        import urllib.request
        try:
            r = urllib.request.urlopen("http://127.0.0.1:2380/t?a=1", timeout=10)
            page = (r.status, r.read())
        except Exception as e:
            page = repr(e)
        b.send("\x03")
        if not b.wait_prompt(15) or page != (201, b"page /t a=1\n"):
            return "httpd -e: %r %s" % (page, clean(b.out))
        # in the background, with a function and a variable of this shell
        b.out = b""
        b.send("n=7; pg() { echo \"bg $HTTP_PATH $n\"; n=$((n + 1)); }; httpd -b -q -e pg; "
               "echo started\r")
        b.wait_prompt(15)
        pages = []
        for i in range(2):
            try:
                pages.append(urllib.request.urlopen("http://127.0.0.1:2380/x", timeout=10).read())
            except Exception as e:
                pages.append(repr(e))
        b.send("httpd -k; sleep 1; echo \"n still $n\"; httpd -b -q -e pg && echo again; httpd -k\r")
        b.wait_prompt(15)
        if pages != [b"bg /x 7\n", b"bg /x 8\n"] or "n still 7" not in clean(b.out) or \
                "again" not in clean(b.out):
            return "httpd -b -e: %r %s" % (pages, clean(b.out))
        t = socket.create_connection(("127.0.0.1", 2323), 10)
        t.settimeout(1)
        cmd = ("cd /; mkdir tel; cd tel; pwd; exec {h}<>/dev/tcp/10.0.2.2/%d; "
               "printf 'GET /hi.txt HTTP/1.0\\r\\n\\r\\n' >&$h; cat <&$h; exec {h}<&-\r" % httpd.server_port)
        cmd2 = ("x=$(http get http://10.0.2.2:%d/hi.txt); echo \"got $x, status $HTTPSTS\"\r"
                % httpd.server_port)
        # a wrong password first, then the right one
        got, end, sent, sent2, tries = b"", time.time() + 30, False, False, 0
        while time.time() < end and b"got hello" not in got:
            try:
                got += t.recv(4096)
            except socket.timeout:
                pass
            if got.count(b"password: ") > tries:
                t.sendall(b"nope\r\n" if not tries else pw + b"\r\n")
                tries += 1
            if not sent and b"$ " in got:
                t.sendall(cmd.encode())
                sent = True
            if not sent2 and got.rstrip().endswith(b"$") and got.count(b"hello from the PC") >= 1:
                t.sendall(cmd2.encode())
                sent2 = True
        t.close()
        got = clean(re.sub(rb"\xff[\xfb-\xfe].", b"", got))
        if ("wrong password" not in got or "/tel\n" not in got or "hello from the PC" not in got
                or "got hello from the PC, status 200" not in got):
            return "telnet session:\n" + got
        b.out = b""
        b.send("pwd\r")
        b.wait_prompt()
        if "/con\n" not in clean(b.out):
            return "console directory changed: " + clean(b.out)
    finally:
        b.close()
        httpd.shutdown()
        shutil.rmtree(www)
    return None


def applies(name):
    return name not in ("net", "http", "deep", "mqtt")


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    build = sys.argv[1]
    tmp = tempfile.mkdtemp()
    flash, efuse = images(build, tmp)
    if sys.argv[2:] == ["-i"]:
        # the QEMU monitor shares the terminal: Ctrl-A X quits
        cmd = qemu_cmd(flash, efuse)
        cmd = cmd[:cmd.index("-monitor")] + ["-serial", "mon:stdio"]
        os.execvp(cmd[0], cmd)
    tests = sys.argv[2:] or sorted(n[:-4] for n in os.listdir(os.path.join(TOP, "tests"))
                                   if n.endswith(".esh") and applies(n[:-4]))
    fail = 0
    if not sys.argv[2:]:
        tests.append("telnet")
    for t in tests:
        err = run_net(flash, efuse) if t == "telnet" else run_test(flash, efuse, t)
        print("%-10s %s" % (t, "ok" if not err else "FAIL"))
        if err:
            print(err)
            fail += 1
    shutil.rmtree(tmp)
    print("%d passed, %d failed" % (len(tests) - fail, fail))
    sys.exit(1 if fail else 0)


if __name__ == "__main__":
    main()
