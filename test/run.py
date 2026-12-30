#!/usr/bin/env python3
"""Run ZeroKVM in emulators and check what it does. First: test/rig.sh
   test/run.py [picture signal modes link usb monitor phone bluetooth adapter noroot]
   phone needs "web/build.sh pc" before test/rig.sh, and Node with Playwright. bluetooth needs
   "bt/build.sh pc" before test/rig.sh. adapter needs Python's Pillow.
Screenshots go to $RIG/shots."""
import io, os, re, subprocess, sys, time
from concurrent.futures import ThreadPoolExecutor
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from emu import Emu, RIG, WEB_PORT

SHOTS = f"{RIG}/shots"; os.makedirs(SHOTS, exist_ok=True)
C = "devtool ctrl /dev/video0 "
SIGNAL = C + "'DV Timings Signal Mode' "          # 0 current, 1 none, 2 no lock, 3 out of range, 4 selected
# evdev codes
ESC, K4, K5, K6, K7, K8, ENTER = 1, 5, 6, 7, 8, 9, 28
F, X, Z, C_, H, S, A, SPACE, FN, N, B = 33, 45, 44, 46, 35, 31, 30, 57, 389, 49, 48

def ok(what, cond, detail=""):
    assert cond, f"{what}: {detail}"

def rgb(px, x, y):
    v = px[y * 320 + x]; return v >> 11 << 3, (v >> 5 & 63) << 2, (v & 31) << 3

def near(a, b, d=12): return all(abs(p - q) <= d for p, q in zip(a, b))

def picture(e):
    """Colours, zoom, look around, freeze, save, the menu."""
    e.app(args="--stats"); time.sleep(3)
    px = e.shot(f"{SHOTS}/whole.png")
    # Eight bars at 75%, left to right, inside the letterbox (302 wide, from x = 9).
    bars = [(191, 191, 191), (191, 191, 0), (0, 191, 191), (0, 191, 0), (191, 0, 191), (191, 0, 0), (0, 0, 191), (0, 0, 0)]
    for i, want in enumerate(bars):
        got = rgb(px, 9 + int((i + .5) * 302 / 8), 90)
        ok(f"bar {i}", near(got, want), f"{got} not {want}")
    ok("letterbox", rgb(px, 3, 90) == (0, 0, 0))
    e.key(K7, K7, K7, K7, K7); e.shot(f"{SHOTS}/zoomed.png")
    e.key(ENTER); a = e.shot(f"{SHOTS}/one-to-one.png"); e.key(C_, C_, C_); e.key(ENTER); b = e.shot(f"{SHOTS}/moved.png")
    ok("looking around moves the view", a != b)
    e.key(17, SPACE); a = e.shot(f"{SHOTS}/frozen.png"); time.sleep(.5); b = e.shot(f"{SHOTS}/frozen.png")
    ok("frozen stays still", a[20 * 320:150 * 320] == b[20 * 320:150 * 320])
    e.key(SPACE, S); ok("picture saved", "hdmi-" in e.run("sleep 1; ls /home/Pictures"))
    e.key(K8); e.shot(f"{SHOTS}/menu.png")
    e.key(X, X, X, C_, ESC); ok("mode kept", "mode=1" in e.run("sleep 2; cat /home/.config/zerokvm/settings"))
    ok("EDID changed", "c791" in e.run("devtool edid /dev/video0"))
    e.key(H); time.sleep(2.6); e.shot(f"{SHOTS}/keys.png"); e.key(H)
    log = e.run("cat /tmp/log"); ok("cached buffers", "cached buffers" in log and "uncached" not in log, log)
    e.key(ESC); ok("quits", e.run("sleep 1; pidof zerokvm") == "")
    ok("display unplugged on quit", "no edid" in e.run("devtool edid /dev/video0 2>&1"), "EDID left")
    return re.findall(r"in \d+ fps.*", log)[-1]

def signal(e):
    """Lost signal, bad mode, broken stream, SIGTERM, and slow memory."""
    e.app("ZEROKVM_NO_HEAP=1"); ok("driver's own buffers", "uncached" in e.run("cat /tmp/log"))
    live = lambda px: rgb(px, 100, 90) == rgb(e.first, 100, 90)
    e.first = e.shot(f"{SHOTS}/slow.png"); ok("picture", rgb(e.first, 100, 90) != (14, 16, 22))
    for mode, name in ((1, "no-signal"), (2, "no-lock"), (3, "bad-mode")):
        e.run(SIGNAL + f"{mode}; sleep 1.5"); px = e.shot(f"{SHOTS}/{name}.png"); ok(name, not live(px))
        t = e.run("a=$(awk '{print $14+$15}' /proc/$(pidof zerokvm)/stat); sleep 3; b=$(awk '{print $14+$15}' /proc/$(pidof zerokvm)/stat); echo ticks $((b-a))")
        ok(f"{name}: idle", int(t.split()[-1]) <= 6, t)
        e.run(SIGNAL + "0; sleep 2"); ok(f"back after {name}", live(e.shot(f"{SHOTS}/back.png")))
    e.run(C + "'Inject Fatal Streaming Error' 1; sleep 3"); ok("back after a broken stream", live(e.shot(f"{SHOTS}/back.png")))
    ok("SIGTERM ends it", e.run("kill -TERM $(pidof zerokvm); sleep 1; pidof zerokvm") == "")

def modes(e):
    """What sources may send, by their number in the kernel's list."""
    e.app()
    for idx, name, good in ((0, "640x480", True), (12, "1920x1080", True), (14, "1920x1080", True), (1, "interlaced", False), (13, "interlaced", False), (9, "1280x720", True)):
        e.run(f"{SIGNAL} 1; {C} 'DV Timings' {idx}; {SIGNAL} 4; sleep 3")
        log = e.run("tail -1 /tmp/log"); px = e.shot(f"{SHOTS}/mode-{idx}.png")
        if good: ok(name, name in log and rgb(px, 100, 90) != (14, 16, 22) and rgb(px, 100, 90) != (8, 16, 16), log)
        else: ok(name, name not in log and rgb(px, 100, 90) == rgb(px, 100, 120), log)

def link(e):
    """Gh0st OS's shell link: hello, awake, pause, resume."""
    e.app(start=False); e.run("mkfifo /tmp/shell; (devtool shell zerokvm > /tmp/w 2>/tmp/log &); sleep 3")
    ok("hello and awake", re.search(r"hello\t5.*awake\t1", e.run("cat /tmp/w"), re.S), e.run("cat /tmp/w"))
    a = e.shot(f"{SHOTS}/link.png")
    e.run("echo pause > /tmp/shell; sleep 1; dd if=/dev/zero of=/dev/fb0 bs=640 count=170 2>/dev/null")
    ok("paused", "paused" in e.run("cat /tmp/w"))
    ok("camera freed", "video0" not in e.run("ls -l /proc/$(pidof zerokvm)/maps /proc/$(pidof zerokvm)/map_files 2>/dev/null | grep video0"))
    time.sleep(1); ok("draws nothing", set(e.shot(f"{SHOTS}/paused.png")) == {0})
    e.run("echo resume > /tmp/shell; sleep 3"); b = e.shot(f"{SHOTS}/resumed.png")
    ok("back whole", b[60 * 320:140 * 320] == a[60 * 320:140 * 320])

def typed(e): return re.findall(r"(key|abs|rel) (\d+) (-?\d+)", e.run("sleep .4; cat /tmp/w; > /tmp/w"))

def downs(t): return [int(c) for k, c, v in t if k == "key" and v == "1"]

def usb(e):
    """Keys and pointer as the computer on the other end of the cable sees them."""
    e.run("echo 0 > /proc/sys/kernel/ctrl-alt-del; (sleep 1000 & echo $! > /proc/sys/kernel/cad_pid)")     # or the computer obeys: restarts, or interrupts this shell
    e.app(); e.key(K4); e.run("sleep 2; (devtool watch >> /tmp/w &); sleep 1"); e.shot(f"{SHOTS}/type.png")
    w = e.run("cat /tmp/w; >/tmp/w"); ok("three devices", "watching 3" in w, w)
    e.key(H, 23, 26, ESC, 103, 59); ok("letters, a Sym symbol, Esc, arrow, F1", downs(typed(e)) == [35, 23, 42, 2, 1, 103, 59])
    e.key("+29", 46, "-29"); ok("Ctrl+C", typed(e) == [("key", "29", "1"), ("key", "46", "1"), ("key", "46", "0"), ("key", "29", "0")])
    e.key(f"+{FN}", 56, f"-{FN}", 38); ok("Super+L", downs(typed(e)) in ([125, 38], [38, 125]))
    e.key(f"+{FN}", 56, 56, f"-{FN}"); ok("Super alone", downs(typed(e)) == [125])
    e.key("+30", f"+{FN}", SPACE); t = typed(e); ok("a held key is let go on leaving", ("key", "30", "0") in t, t); e.key("-30", f"-{FN}")
    e.shot(f"{SHOTS}/mouse.png"); typed(e)
    e.key(f"+{C_}"); time.sleep(.6); e.key(f"-{C_}"); xs = [int(v) for k, c, v in typed(e) if (k, c) == ("abs", "0")]
    ok("pointer goes right, faster", len(xs) > 5 and xs == sorted(xs) and xs[-1] - xs[-2] > xs[1] - xs[0], xs)
    e.key(f"+{ENTER}", f"+{X}", f"-{X}", f"-{ENTER}"); t = typed(e)
    ok("drag", t[0] == ("key", "272", "1") and ("abs", "1") in [a[:2] for a in t] and t[-1] == ("key", "272", "0"), t)
    e.key(14, 19); t = typed(e); ok("right button, wheel", ("key", "273", "1") in t and ("rel", "8", "1") in t, t)
    e.key(K7, K7, K7, K7); e.shot(f"{SHOTS}/mouse-zoomed.png")
    e.key(K8, X, X, X, X, C_); e.shot(f"{SHOTS}/menu-mouse.png"); e.key(ESC); typed(e)      # the normal mouse
    e.key(f"+{Z}"); time.sleep(.5); e.key(f"-{Z}", ENTER, 19); t = typed(e); xs = [int(v) for k, c, v in t if (k, c) == ("rel", "0")]
    ok("normal mouse", xs and max(xs) < 0 and sum(xs) < -20 and not [a for a in t if a[0] == "abs"] and ("key", "272", "1") in t and ("rel", "8", "1") in t, t)
    e.key(K8, X, ENTER); time.sleep(.3); t = typed(e); e.shot(f"{SHOTS}/cad.png"); ok("Ctrl+Alt+Del", set(downs(t)) == {29, 56, 111}, t)
    ok("gadget is there", "zerokvm" in e.run("ls /sys/kernel/config/usb_gadget"))
    e.key(K4, "+30"); e.run("kill -9 $(pidof zerokvm | tr ' ' '\\n' | sort -n | head -1)")
    for _ in range(10):
        w, g = e.run("sleep .5; cat /tmp/w"), e.run("ls /sys/kernel/config/usb_gadget")
        if "unplugged" in w and not g: break
    ok("killed: keyboard unplugged, gadget gone", "unplugged" in w and not g, f"{w!r} {g!r} {e.run('ps | grep zerokvm')}")

def fb1(e, *colours):
    """Fill the USB monitor with bands of these colours (RGB565 or 32 bits), as a desktop would."""
    w, h = map(int, e.run("cat /sys/class/graphics/fb1/virtual_size").split(",")); bits = int(e.run("cat /sys/class/graphics/fb1/bits_per_pixel"))
    line = int(e.run("cat /sys/class/graphics/fb1/stride")); rows = h // len(colours); cmd = ""
    for r_, g, b in colours:
        px = bytes([b, g, r_, 0]) if bits == 32 else ((r_ >> 3) << 11 | (g >> 2) << 5 | b >> 3).to_bytes(2, "little")
        cmd += f"printf '{''.join(f'{chr(92)}{v:03o}' for v in px * (64 // len(px)))}' > /tmp/px; for i in 1 2 3 4 5 6; do cat /tmp/px /tmp/px > /tmp/p2; mv /tmp/p2 /tmp/px; done; "
        cmd += f"for i in $(seq {line * rows // 4096 + 1}); do cat /tmp/px; done | head -c {line * rows}; "
    # In one piece: after small writes Linux's driver leaves out parts of lines (seen in what it sends).
    e.run(f"({cmd}) > /tmp/fb; dd if=/tmp/fb of=/dev/fb1 bs={line * h} 2>/dev/null; sleep 1.5", 40); return w, h

RED, GREEN, BLUE, WHITE = (248, 0, 0), (0, 252, 0), (0, 0, 248), (248, 252, 248)

def monitor(e):
    """The USB monitor, with Linux's own DisplayLink driver as the computer."""
    e.run("echo 0 > /proc/sys/kernel/ctrl-alt-del"); e.app(); e.key(K8, C_); e.shot(f"{SHOTS}/menu-usb.png"); e.key(ESC); e.run("sleep 4")
    e.shot(f"{SHOTS}/monitor-start.png"); d = e.run("dmesg | grep -iE 'udl|gadget|17e9|usb 1-' | tail -8; cat /tmp/log")
    ok("the driver found it", "fb1" in e.run("ls /dev"), d)
    w, h = fb1(e, RED, GREEN, BLUE, WHITE); ok("mode", (w, h) == (1280, 720), (w, h))
    px = e.shot(f"{SHOTS}/monitor.png")
    for i, want in enumerate((RED, GREEN, BLUE, WHITE)): got = {rgb(px, x, y) for x in range(12, 308) for y in range(4 + i * 42, 38 + i * 42)}; ok(f"band {i}", got == {want}, f"{got} not {want}")
    time.sleep(3)       # until the bars are gone
    t = e.run("a=$(awk '{print $14+$15}' /proc/$(pidof zerokvm | tr ' ' '\\n' | sort -n | head -1)/stat); sleep 3; b=$(awk '{print $14+$15}' /proc/$(pidof zerokvm | tr ' ' '\\n' | sort -n | head -1)/stat); echo ticks $((b-a))")
    ok("idle when nothing changes", int(t.split()[-1]) <= 6, t)
    e.key(S); ok("picture saved", "hdmi-" in e.run("sleep 1; ls /home/Pictures"))
    e.key(K4); e.run("(devtool watch >> /tmp/w &); sleep 1"); w = e.run("cat /tmp/w; >/tmp/w"); ok("keyboard and mice too", "watching 3" in w, w)
    e.key(H); ok("types", downs(typed(e)) == [35]); e.key(f"+{FN}", SPACE, SPACE, f"-{FN}")
    e.run("echo 4 > /sys/class/graphics/fb1/blank; sleep 1.5"); off = e.shot(f"{SHOTS}/monitor-off.png"); ok("screen off", rgb(off, 10, 21) == (8, 16, 16), rgb(off, 10, 21))
    e.run("echo 0 > /sys/class/graphics/fb1/blank; sleep 1.5"); fb1(e, GREEN); ok("and on", near(rgb(e.shot(f"{SHOTS}/monitor-on.png"), 40, 90), GREEN))
    e.key(K8, X, X, X, C_, ESC); e.run("sleep 5"); w, h = map(int, e.run("cat /sys/class/graphics/fb1/virtual_size").split(",")); ok("another mode", (w, h) != (1280, 720), (w, h))
    fb1(e, BLUE); ok("shows it", near(rgb(e.shot(f"{SHOTS}/monitor-mode.png"), 100, 90), BLUE))
    e.key(K8, F, F, F, Z, ESC); time.sleep(3); px = e.shot(f"{SHOTS}/back-to-hdmi.png"); ok("back to HDMI", len(set(px)) > 6)
    ok("no USB device left", not e.run("ls /sys/kernel/config/usb_gadget"), e.run("find /sys/kernel/config/usb_gadget"))
    e.key(K8, C_, ESC); e.run("sleep 4"); ok("and to USB again", "fb1" in e.run("ls /dev")); e.run("kill -9 $(pidof zerokvm | tr ' ' '\\n' | sort -n | head -1); sleep 3")
    ok("killed: all gone", not e.run("ls /sys/kernel/config/usb_gadget; ls /dev | grep fb1; mount | grep functionfs"), e.run("dmesg | tail -5; ps | grep zero"))

def read_text(px, x, y, n):
    """Text in the big font on the screen, so that the test reads the password as a person does."""
    src = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "../src/font.h")).read()
    glyphs = {tuple(int(v, 16) for v in m.split(",")): chr(32 + i) for i, m in enumerate(re.findall(r"\{((?:0x..,?){16})\}", src))}
    back = px[(y - 2) * 320 + x]; out = ""
    for i in range(n):
        out += glyphs.get(tuple(sum(0x80 >> b for b in range(8) if px[(y + j) * 320 + x + i * 8 + b] != back) for j in range(16)), "#")
    return out.strip()

class Phone:
    def __init__(self):
        self.p = subprocess.Popen(["node", os.path.join(os.path.dirname(os.path.abspath(__file__)), "phone.mjs")], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
    def __call__(self, *a):
        self.p.stdin.write(" ".join(map(str, a)) + "\n"); self.p.stdin.flush(); r = self.p.stdout.readline().strip()
        ok(f"phone: {a[0]}", r.startswith("ok"), r); return r[3:]
    def close(self): self.p.stdin.close(); self.p.wait(20)

def phone(e):
    """A phone's browser logs in, watches and controls, for both kinds of picture."""
    e.run("echo 0 > /proc/sys/kernel/ctrl-alt-del"); e.app(); e.key(N); e.shot(f"{SHOTS}/phone-off.png"); e.key(K6); e.run("sleep 3")
    px = e.shot(f"{SHOTS}/phone-on.png"); at, password = read_text(px, 8, 42, 32), read_text(px, 68, 62, 20)
    ok("address and password", at == "https://10.0.2.15:8443" and re.fullmatch(r"\w{4}-\w{4}-\w{4}", password), (at, password, e.run("cat /tmp/log")))
    e.key(K4); e.run("(devtool watch >> /tmp/w &); sleep 1; >/tmp/w"); p = Phone()
    try:
        p("open", f"https://127.0.0.1:{WEB_PORT}/"); p("login", password); p("picture", 1280)
        got = tuple(map(int, p("pixel", 80, 400).split())); ok("bar 0", near(got, (191, 191, 191), 14), got)
        got = tuple(map(int, p("pixel", 880, 400).split())); ok("bar 5", near(got, (191, 0, 0), 14), got)
        e.shot(f"{SHOTS}/watched.png"); p("take"); typed(e); p("key", "a"); t = typed(e); ok("types", downs(t) == [30], t)
        p("tap", .5, .5); t = typed(e); ok("taps", ("key", "272", "1") in t and ("key", "272", "0") in t and any(a[:2] == ("abs", "0") and 15500 < int(a[2]) < 17200 for a in t), t)
        p("shot", f"{SHOTS}/phone-hdmi.png"); e.shot(f"{SHOTS}/phone-controls.png")
        e.key(K4, H); ok("the device takes over", downs(typed(e)) == [35]); p("watching"); e.key(f"+{FN}", SPACE, SPACE, f"-{FN}")
        e.run(SIGNAL + "1; sleep 1.5"); t = p("notice"); ok("why no picture", t == "Plug in an HDMI cable", t); e.run(SIGNAL + "0; sleep 2"); p("picture", 1280)
        e.put("/tmp/dongle-720", jpeg(1280, 720, [RED, GREEN])); e.run("(dongle jpeg </dev/null >/tmp/d 2>&1 &)"); e.key(K8, Z, ESC); e.run("sleep 4"); p("picture", 1280)
        for c in (RED, BLUE): e.put("/tmp/dongle-720", jpeg(1280, 720, [c, GREEN])); time.sleep(1.5); got = tuple(map(int, p("pixel", 300, 300).split())); ok("USB adapter's picture", near(got, c, 14), got)
        e.run("echo out > /tmp/dongle; sleep 1"); e.key(K8, C_, C_, ESC); e.run("sleep 5"); fb1(e, RED, GREEN); p("picture", 1280)
        for y, want in ((100, RED), (600, GREEN)): got = tuple(map(int, p("pixel", 600, y).split())); ok("USB picture", near(got, want, 14), got)
        fb1(e, BLUE, GREEN); time.sleep(1.5); got = tuple(map(int, p("pixel", 600, 100).split())); ok("follows", near(got, BLUE, 14), got)
        e.run("(devtool watch >> /tmp/w &); sleep 1; >/tmp/w"); p("take"); p("key", "b"); t = typed(e); ok("types there too", 48 in downs(t), t); p("shot", f"{SHOTS}/phone-usb.png")
        e.key(N, K6); time.sleep(1.5); ok("turned off", e.run("pidof zerokvm-web") == "", e.run("ps | grep zero"))
    finally: p.close()

HOSTS = "cat /home/.config/zerokvm/bluetooth 2>/dev/null"

class Computer:
    """A computer with Bluetooth: a second simulated radio, worked with BlueZ's own tool."""
    def __init__(self, e):
        self.e = e
        e.run("dbus-daemon --system --fork </dev/null; (btvirt -L -l2 </dev/null >/tmp/btvirt 2>&1 &); sleep 2; (bluetoothd -n </dev/null >/tmp/bluez 2>&1 &); sleep 2")
        ok("two radios", "hci1" in e.run("ls /sys/class/bluetooth"), e.run("cat /tmp/btvirt"))
        e.run("mkfifo /tmp/ctl; (sleep 1000 > /tmp/ctl &); (bluetoothctl < /tmp/ctl >> /tmp/ctl.out 2>&1 &); sleep 1")
        found = sorted(set(re.findall(r"Controller (\S+:\S+)", self("list")))); ok("BlueZ sees both", len(found) == 2, found)
        self.device, own = found; self("select " + own)
    def __call__(self, cmd, wait=1):
        t = self.e.run(f"> /tmp/ctl.out; echo '{cmd}' > /tmp/ctl; sleep {wait}; cat /tmp/ctl.out")
        return re.sub(r"\x1b\[[0-9;?]*[A-Za-z]|[\x00-\x02\r]", "", t)
    def pair(self, yes=True):
        self("scan le", 2); self.e.key(K5); time.sleep(.5); self.e.key(K5); time.sleep(1)   # btvirt sends an advert once, when it starts
        self("scan off"); self("pair " + self.device, 1)
        for _ in range(20):
            px = self.e.shot(f"{SHOTS}/bt-code.png")
            if rgb(px, 116, 95) != rgb(px, 100, 95): break      # the frame around the code
        else: raise AssertionError("no code on the device")
        time.sleep(.7)
        ok("nobody in before Yes", not self.e.run(HOSTS)); self("yes", .5)      # BlueZ may have said yes for the computer: both radios are its own
        self.e.key(K6 if yes else K4)

def bluetooth(e):
    """Pair with a code, then keys and both mice over Bluetooth, as the computer sees them."""
    e.run("echo 0 > /proc/sys/kernel/ctrl-alt-del"); pc = Computer(e); pc("power on", 2)
    e.app(); e.key(B); e.shot(f"{SHOTS}/bt-off.png"); e.key(K6); time.sleep(3)
    ok("not found before pairing is asked for", "peripheral" in pc("show " + pc.device) and "ActiveInstances: 0x00" in pc("show " + pc.device))
    e.key(K5); time.sleep(1); e.shot(f"{SHOTS}/bt-waiting.png")
    pc.pair(yes=False); time.sleep(1); t = pc("info " + pc.device); ok("No refuses", "Paired: yes" not in t, t)
    ok("nobody kept", not e.run(HOSTS))
    pc("remove " + pc.device); time.sleep(.5); e.shot(f"{SHOTS}/bt-again.png")
    pc.pair(); time.sleep(3); e.shot(f"{SHOTS}/bt-ready.png"); t = pc("info " + pc.device); ok("paired", "Paired: yes" in t and "Connected: yes" in t, t)
    pc("trust " + pc.device); ok("kept", ":" in e.run(HOSTS))
    ok("no USB gadget", e.run("ls /sys/kernel/config/usb_gadget 2>/dev/null") == "")
    e.key(K4, K4); e.run("sleep 1; (devtool watch </dev/null >> /tmp/w &); sleep 1"); e.shot(f"{SHOTS}/bt-type.png")
    w = e.run("cat /tmp/w; >/tmp/w"); ok("keyboard and mice", "watching 3" in w, w)
    e.key(H, 23, 26, ESC, 103, 59); t = typed(e); ok("letters, a Sym symbol, Esc, arrow, F1", downs(t) == [35, 23, 42, 2, 1, 103, 59], t)
    e.key("+29", 46, "-29"); t = typed(e); ok("Ctrl+C", t == [("key", "29", "1"), ("key", "46", "1"), ("key", "46", "0"), ("key", "29", "0")], t)
    e.key(f"+{FN}", SPACE, f"-{FN}"); typed(e)
    e.key(f"+{C_}"); time.sleep(.6); e.key(f"-{C_}"); t = typed(e); xs = [int(v) for k, c, v in t if (k, c) == ("abs", "0")]
    ok("exact pointer goes right", len(xs) > 5 and xs == sorted(xs), t)
    e.key(f"+{ENTER}", f"+{X}", f"-{X}", f"-{ENTER}", 19); t = typed(e); ok("drag, wheel", ("key", "272", "1") in t and ("key", "272", "0") in t and ("rel", "8", "1") in t, t)
    e.key(K8, X, X, X, X, C_, ESC); typed(e)
    e.key(f"+{Z}"); time.sleep(.5); e.key(f"-{Z}", ENTER); t = typed(e); xs = [int(v) for k, c, v in t if (k, c) == ("rel", "0")]
    ok("normal mouse", xs and max(xs) < 0 and sum(xs) < -20 and not [a for a in t if a[0] == "abs"] and ("key", "272", "1") in t, t)
    pc("disconnect " + pc.device, 2); e.shot(f"{SHOTS}/bt-gone.png"); pc("connect " + pc.device, 4)
    e.run("(devtool watch </dev/null >> /tmp/w &); sleep 1; >/tmp/w"); e.key(ENTER); t = typed(e); ok("works again after a break", ("key", "272", "1") in t, t)
    e.run("kill -TERM $(pidof zerokvm); sleep 2"); ok("helper ends too", e.run("pidof zerokvm-bt") == ""); e.run("(zerokvm </dev/null >/tmp/log 2>&1 &); sleep 4"); pc("connect " + pc.device, 4)
    e.key(B); e.shot(f"{SHOTS}/bt-restarted.png"); e.key(ESC, K4); e.run("(devtool watch </dev/null >> /tmp/w &); sleep 1; >/tmp/w"); e.key(H); t = typed(e); ok("remembered after a restart", 35 in downs(t), t)
    e.key(f"+{FN}", SPACE, SPACE, f"-{FN}", B, K7); time.sleep(.5); e.shot(f"{SHOTS}/bt-forget.png"); e.key(K7); time.sleep(2); e.shot(f"{SHOTS}/bt-forgotten.png")
    ok("forgotten", not e.run(HOSTS) and "Paired: yes" not in e.run("bluetoothctl </dev/null devices Paired"))
    e.key(K6); time.sleep(1.5); ok("turned off", e.run("pidof zerokvm-bt") == "")

BARS = [(191, 191, 191), (191, 191, 0), (0, 191, 191), (0, 191, 0), (191, 0, 191), (191, 0, 0), (0, 0, 191), (0, 0, 0)]

def jpeg(w, h, colours, sub=1, tables=True):
    """A JPEG of upright bars. sub: 0 is 4:4:4, 1 is 4:2:2, 2 is 4:2:0."""
    from PIL import Image
    im, b = Image.new("RGB", (w, h)), io.BytesIO()
    for i, c in enumerate(colours): im.paste(c, (i * w // len(colours), 0, (i + 1) * w // len(colours), h))
    im.save(b, "JPEG", quality=85, subsampling=sub); b = b.getvalue()
    if not tables:      # many adapters leave out the Huffman tables, since everyone knows the standard ones
        out, at = b[:2], 2
        while b[at + 1] != 0xda:
            n = 2 + int.from_bytes(b[at + 2:at + 4], "big"); out += b"" if b[at + 1] == 0xc4 else b[at:at + n]; at += n
        b = out + b[at:]
    return b

def adapter(e):
    """An HDMI-to-USB adapter: found, unpacked, silent, spoiled, pulled out, of the plain kind, and on a phone."""
    def bars(what, x0=9, wide=302, want=BARS, y=90):
        px = e.shot(f"{SHOTS}/adapter.png")
        for i, c in enumerate(want): got = rgb(px, x0 + int((i + .5) * wide / len(want)), y); ok(f"{what}: bar {i}", near(got, c), f"{got} not {c}")
    plug = lambda kind: e.run(f"(dongle {kind} </dev/null >>/tmp/d 2>&1 &); sleep 3")
    e.put("/tmp/dongle-720", jpeg(1280, 720, BARS)); e.put("/tmp/dongle-1080", jpeg(1920, 1080, BARS, 2)); e.put("/tmp/dongle-480", jpeg(640, 480, BARS, 0, False))
    e.app(args="--stats"); e.key(K8, Z); e.shot(f"{SHOTS}/adapter-menu.png"); e.key(ESC); e.shot(f"{SHOTS}/adapter-none.png")
    ok("kept", "source=3" in e.run("cat /home/.config/zerokvm/settings")); plug("jpeg"); time.sleep(4); bars("found by itself")
    ok("30 a second, not 60", "asked for 1280x720 at 30" in e.run("cat /tmp/d"), e.run("cat /tmp/d"))
    e.key(K4); time.sleep(.3); e.shot(f"{SHOTS}/adapter-type.png"); ok("no USB keyboard tried", e.run("ls /sys/kernel/config/usb_gadget") == ""); e.key(f"+{FN}", SPACE, SPACE, f"-{FN}")
    e.run("echo spoil > /tmp/dongle; sleep 1"); bars("after a spoiled one")
    e.run("echo silent > /tmp/dongle; sleep 5"); e.shot(f"{SHOTS}/adapter-silent.png"); ok("says so", rgb(e.shot(f"{SHOTS}/adapter-silent.png"), 28, 60) != BARS[0])
    e.run("echo go > /tmp/dongle; sleep 5"); bars("pictures again")
    e.key(K8, X, X, X, Z, ESC); time.sleep(3); bars("1080, 4:2:0"); e.key(K8, Z, ESC); time.sleep(3); bars("480, 4:4:4, no tables", 47, 226)
    ok("sizes", re.findall(r"asked for (\S+)", e.run("cat /tmp/d"))[-2:] == ["1920x1080", "640x480"], e.run("cat /tmp/d"))
    e.run("echo out > /tmp/dongle; sleep 2"); e.shot(f"{SHOTS}/adapter-out.png"); ok("still runs", e.run("pidof zerokvm") != "")
    raw = b"".join(b"\x51\x5b\x51\xf0" if x < 160 else b"\x29\xf0\x29\x6e" for x in range(320)) * 480; e.put("/tmp/dongle-480", raw)     # red and blue
    plug("yuyv"); time.sleep(4); bars("plain video", 47, 226, [(255, 0, 0), (0, 0, 255)])
    log = e.run("cat /tmp/log"); e.key(K8, F, F, F, C_, ESC); time.sleep(3); ok("back to the C790", near(rgb(e.shot(f"{SHOTS}/adapter-back.png"), 9 + 57, 90), BARS[1])); e.key(ESC); time.sleep(1); ok("quits", e.run("pidof zerokvm") == "")
    return re.findall(r"in \d+ fps.*", log)[0]

def noroot(e):
    """Run as a plain user, with sudo refusing."""
    e.run("chmod 666 /dev/fb0 /dev/video0; printf '#!/bin/sh\\nexit 1\\n' > /bin/sudo; chmod 755 /bin/sudo; echo 'u:x:1000:1000::/home:/bin/sh' > /etc/passwd; chmod 777 /home")
    e.app(start=False); e.run("chmod 666 $LV_LINUX_KEYBOARD_DEVICE; (su u -c zerokvm >/tmp/log 2>&1 &); sleep 2"); e.key(K4); time.sleep(1); e.shot(f"{SHOTS}/refused.png")
    ok("still runs, no gadget", e.run("pidof zerokvm") != "" and e.run("ls /sys/kernel/config/usb_gadget") == "")

TESTS = dict(picture=(picture, "pi"), signal=(signal, "pi"), modes=(modes, "pi"), link=(link, "pi"), usb=(usb, "x86"), monitor=(monitor, "x86"), phone=(phone, "x86"), bluetooth=(bluetooth, "x86"), adapter=(adapter, "x86"), noroot=(noroot, "x86"))

def one(name):
    fn, arch = TESTS[name]; e = None
    try:
        e = Emu(name, arch=arch, web=name == "phone")
        return True, fn(e) or ""
    except Exception as x:
        try: log = e.run("tail -5 /tmp/log")
        except Exception: log = "(no answer from the emulator)"
        return False, f"{type(x).__name__}: {x}\n{log}"
    finally:
        if e: e.close()

if __name__ == "__main__":
    names = sys.argv[1:] or list(TESTS); bad = 0
    with ThreadPoolExecutor(2) as pool:
        for n, (good, text) in zip(names, pool.map(one, names)):
            bad += not good; print("PASS" if good else "FAIL", n, text)
    sys.exit(bool(bad))
