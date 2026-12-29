#!/usr/bin/env python3
"""Run ZeroKVM in emulators and check what it does. First: test/rig.sh
   test/run.py [picture signal modes link usb noroot]
Screenshots go to $RIG/shots."""
import os, re, sys, time
from concurrent.futures import ThreadPoolExecutor
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from emu import Emu, RIG

SHOTS = f"{RIG}/shots"; os.makedirs(SHOTS, exist_ok=True)
C = "devtool ctrl /dev/video0 "
SIGNAL = C + "'DV Timings Signal Mode' "          # 0 current, 1 none, 2 no lock, 3 out of range, 4 selected
# evdev codes
ESC, K4, K5, K6, K7, K8, ENTER = 1, 5, 6, 7, 8, 9, 28
F, X, Z, C_, H, S, A, SPACE, FN = 33, 45, 44, 46, 35, 31, 30, 57, 389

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
    e.key(C_, ESC); ok("mode kept", "mode=1" in e.run("sleep 2; cat /home/.config/zerokvm/settings"))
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

def usb(e):
    """Keys and pointer as the computer on the other end of the cable sees them."""
    e.run("echo 0 > /proc/sys/kernel/ctrl-alt-del")     # or the computer obeys and restarts
    e.app(); e.key(K4); e.run("sleep 2; (devtool watch >> /tmp/w &); sleep 1"); e.shot(f"{SHOTS}/type.png")
    w = e.run("cat /tmp/w; >/tmp/w"); ok("two devices", "watching 2" in w, w)
    downs = lambda t: [int(c) for k, c, v in t if k == "key" and v == "1"]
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
    e.key(K8, X, X, X, ENTER); time.sleep(.3); t = typed(e); e.shot(f"{SHOTS}/cad.png"); ok("Ctrl+Alt+Del", set(downs(t)) == {29, 56, 111}, t)
    ok("gadget is there", "zerokvm" in e.run("ls /sys/kernel/config/usb_gadget"))
    e.key(K4, "+30"); e.run("kill -9 $(pidof zerokvm | tr ' ' '\\n' | sort -n | head -1)")
    for _ in range(10):
        w, g = e.run("sleep .5; cat /tmp/w"), e.run("ls /sys/kernel/config/usb_gadget")
        if "unplugged" in w and not g: break
    ok("killed: keyboard unplugged, gadget gone", "unplugged" in w and not g, f"{w!r} {g!r} {e.run('ps | grep zerokvm')}")

def noroot(e):
    """Run as a plain user, with sudo refusing."""
    e.run("chmod 666 /dev/fb0 /dev/video0; printf '#!/bin/sh\\nexit 1\\n' > /bin/sudo; chmod 755 /bin/sudo; echo 'u:x:1000:1000::/home:/bin/sh' > /etc/passwd; chmod 777 /home")
    e.app(start=False); e.run("chmod 666 $LV_LINUX_KEYBOARD_DEVICE; (su u -c zerokvm >/tmp/log 2>&1 &); sleep 2"); e.key(K4); time.sleep(1); e.shot(f"{SHOTS}/refused.png")
    ok("still runs, no gadget", e.run("pidof zerokvm") != "" and e.run("ls /sys/kernel/config/usb_gadget") == "")

TESTS = dict(picture=(picture, "pi"), signal=(signal, "pi"), modes=(modes, "pi"), link=(link, "pi"), usb=(usb, "x86"), noroot=(noroot, "x86"))

def one(name):
    fn, arch = TESTS[name]; e = None
    try:
        e = Emu(name, arch=arch)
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
