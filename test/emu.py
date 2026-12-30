"""Boot a Raspberry Pi kernel in QEMU and run zerokvm against a simulated HDMI input.

The kernel, its vivid test driver and the framebuffer are the Raspberry Pi's own
(github.com/raspberrypi/firmware). The panel is a 320x170 RGB565 framebuffer, as on the device.
"""
import base64, os, re, socket, struct, subprocess, time, zlib

RIG = os.environ.get("RIG", "/tmp/rig")
FW = os.environ.get("RPIFW", "/tmp/rpifw")
WEB_PORT = 28443        # on this machine, for the emulated PC's phone viewing

class Emu:
    def __init__(self, name="a", cma="64M", arch="pi", web=False):
        self.sock = f"{RIG}/ser-{name}"
        if os.path.exists(self.sock): os.unlink(self.sock)
        serial = ["-display", "none", "-monitor", "none", "-serial", f"unix:{self.sock},server=on,wait=on"]
        if arch == "pi":    # the Raspberry Pi's own kernel, DMA heaps and framebuffer; no USB device port
            cmd = ["qemu-system-aarch64", "-M", "raspi3b", "-kernel", f"{FW}/Image", "-dtb", f"{RIG}/emu.dtb",
                "-initrd", f"{RIG}/initrd.gz", "-append", f"console=ttyAMA1,115200 rdinit=/init cma={cma} "
                "bcm2708_fb.fbwidth=320 bcm2708_fb.fbheight=170 bcm2708_fb.fbdepth=16 vt.global_cursor_default=0 loglevel=3"]
        else:               # Ubuntu's kernel with dummy_hcd: a USB device port wired to its own host
            cmd = ["qemu-system-x86_64", "-m", "1024", "-smp", "2", "-initrd", f"{RIG}/initrd-x86.gz",
                "-kernel", f"{RIG}/ub/x/boot/vmlinuz-6.8.0-163-generic", "-append", "console=ttyS0 rdinit=/init vt.global_cursor_default=0 loglevel=3",
                "-nic", "user,model=virtio-net-pci" + (f",hostfwd=tcp:127.0.0.1:{WEB_PORT}-:8443" if web else "")]
        self.p = subprocess.Popen(cmd + serial, stderr=subprocess.DEVNULL)
        for _ in range(100):
            if os.path.exists(self.sock): break
            time.sleep(.05)
        self.s = socket.socket(socket.AF_UNIX); self.s.connect(self.sock)
        self.boot = self.until("READY", 60)
        self.n = 0
        self.run("stty -echo; PS1=")
    def until(self, mark, timeout=20):
        buf, end = b"", time.time() + timeout
        self.s.settimeout(.5)
        while mark.encode() not in buf:
            if time.time() > end: raise TimeoutError(buf[-2000:].decode(errors="replace"))
            try: buf += self.s.recv(65536)
            except socket.timeout: pass
        return buf.decode(errors="replace").replace("\r", "")
    def run(self, cmd, timeout=20):
        self.n += 1
        self.s.sendall(f"{cmd}\necho E'N'D{self.n}.\n".encode())
        try: return self.until(f"END{self.n}.", timeout).split(f"END{self.n}.")[0].strip()
        except TimeoutError as x: raise TimeoutError(f"after {cmd[:200]!r}: {x}") from None
    def key(self, *codes, gap=.12):
        """30 taps a key, "+30" presses it, "-30" lets go."""
        for c in codes:
            self.run(f"echo {c} > /tmp/keys"); time.sleep(gap)
    def app(self, env="", args="", start=True):
        self.run("mkfifo /tmp/keys 2>/dev/null && (devtool keys &); sleep 1; export LV_LINUX_FBDEV_DEVICE=/dev/fb0 "
                 "LV_LINUX_KEYBOARD_DEVICE=/dev/input/$(basename $(ls -d $(grep -l 'test keyboard' "
                 "/sys/class/input/event*/device/name | xargs dirname)/event*))")
        if start: self.run(f"({env} zerokvm {args} >/tmp/log 2>&1 &); sleep 2")
    def put(self, path, data):
        """A file for the emulated machine, over the serial line."""
        t = base64.b64encode(zlib.compress(data, 9, 31)).decode(); self.run("> /tmp/put")
        for i in range(0, len(t), 900): self.run(f"echo {t[i:i + 900]} >> /tmp/put")
        self.run(f"base64 -d /tmp/put | gzip -dc > {path}")
        got = self.run(f"wc -c < {path}; crc32 {path} 2>/dev/null").split()
        assert got[0] == str(len(data)), f"{path} arrived as {got}, not {len(data)} bytes"
    def shot(self, path):
        self.run("dd if=/dev/fb0 bs=640 count=170 2>/dev/null | gzip -c | base64 > /tmp/shot")
        for left in 2, 1, 0:        # the serial line can lose or mix in characters: gzip's checksum tells
            t = self.run("cat /tmp/shot", 30)
            try: raw = zlib.decompress(base64.b64decode(re.sub(r"[^A-Za-z0-9+/=]", "", t)), 31); break
            except (ValueError, zlib.error):
                if not left: raise
        px = struct.unpack("<54400H", raw)
        rgb = b"".join(b"\0" + b"".join(bytes(((v >> 11) * 255 // 31, (v >> 5 & 63) * 255 // 63, (v & 31) * 255 // 31))
              for v in px[y * 320:y * 320 + 320]) for y in range(170))
        ch = lambda k, d: struct.pack(">I", len(d)) + k + d + struct.pack(">I", zlib.crc32(k + d))
        open(path, "wb").write(b"\x89PNG\r\n\x1a\n" + ch(b"IHDR", struct.pack(">IIBBBBB", 320, 170, 8, 2, 0, 0, 0))
              + ch(b"IDAT", zlib.compress(rgb)) + ch(b"IEND", b""))
        return px
    def close(self):
        self.p.kill(); self.p.wait()
