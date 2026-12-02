"""纯 QEMU 探测 Windows guest：按秒数截图 + OCR + RIP 采样。

用法: python3 probe_wintest.py <img> <wait1,wait2,...> [smp] [tag]
环境: WIN_DUMP=1 时在最后一次采样前 dump-guest-memory 到 ISO/<tag>_ram.elf
输出: ISO/<tag>_serial.log, ISO/<tag>_<wait>.ppm（均已被 .gitignore 覆盖）
"""
import os, re, socket, subprocess, time, sys
from PIL import Image

IMG = sys.argv[1]
WAITS = [int(x) for x in sys.argv[2].split(",")] if len(sys.argv) > 2 else [120]
SMP = sys.argv[3] if len(sys.argv) > 3 else "2"
TAG = sys.argv[4] if len(sys.argv) > 4 else "wintest"
DO_DUMP = os.environ.get("WIN_DUMP") == "1"

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
OVMF_DIR = os.path.join(ROOT, "SYSTEM", "ESP", "boot", "windows-vm")
OVMF_CODE = os.path.join(OVMF_DIR, "OVMF_CODE_4M.fd")
OVMF_VARS_SRC = os.path.join(OVMF_DIR, "OVMF_VARS_4M.fd")
VARS = "/tmp/ovmf_vars_%s.fd" % TAG
SOCK = "/tmp/qemu_%s.sock" % TAG
SER = os.path.join(HERE, "%s_serial.log" % TAG)
OUT_PPM = os.path.join(HERE, "%s_%%s.ppm" % TAG)

for p in (SOCK, VARS):
    try:
        os.unlink(p)
    except OSError:
        pass
subprocess.run(["cp", OVMF_VARS_SRC, VARS], check=True)

cmd = [
    "qemu-system-x86_64", "-accel", "kvm", "-machine", "q35", "-m", "4G",
    "-smp", SMP, "-cpu", "host",
    "-drive", "if=pflash,format=raw,readonly=on,file=" + OVMF_CODE,
    "-drive", "if=pflash,format=raw,file=" + VARS,
    "-drive", "if=none,id=d0,format=raw,file=" + IMG + ",cache=unsafe",
    "-device", "nvme,serial=deadbeef,drive=d0,bootindex=1",
    "-vga", "std", "-display", "none",
    "-serial", "file:" + SER,
    "-monitor", "unix:" + SOCK + ",server,nowait",
]
print("[probe] exec:", " ".join(cmd))
proc = subprocess.Popen(cmd)


class Hmp:
    def __init__(self):
        self.s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.s.connect(SOCK)
        self.s.settimeout(2.0)
        time.sleep(0.2)
        try:
            self.s.recv(65536)
        except Exception:
            pass

    def cmd(self, c, wait=0.6, idle=4.0):
        self.s.sendall((c + "\n").encode())
        time.sleep(wait)
        out = b""
        self.s.settimeout(idle)
        while True:
            try:
                d = self.s.recv(65536)
            except Exception:
                break
            if not d:
                break
            out += d
            if b"(qemu)" in out:
                break
        return out.decode(errors="replace")

    def close(self):
        try:
            self.s.close()
        except Exception:
            pass


def sample(tag):
    try:
        h = Hmp()
        regs = h.cmd("info registers")
        m = re.search(r"RIP=([0-9a-f]{16})", regs)
        mc = re.search(r"CR3=([0-9a-f]{16})", regs)
        path = OUT_PPM % tag
        h.cmd("screendump " + path, 1.0)
        if DO_DUMP and tag == str(WAITS[-1]):
            dump = os.path.join(HERE, "%s_ram.elf" % TAG)
            print("[probe] dumping guest memory ->", dump)
            h.cmd("dump-guest-memory " + dump, 2.0, 300.0)
        h.close()
    except Exception as e:
        print("[probe] sample %s failed: %s" % (tag, e))
        return
    if not os.path.exists(path):
        print("[probe] no screenshot at t=%s" % tag)
        return
    im = Image.open(path).convert("RGB")
    col = len(im.getcolors(1 << 20) or [])
    g = im.convert("L")
    hist = g.histogram()
    n = float(g.width * g.height)
    big = g.resize((g.width * 2, g.height * 2), Image.LANCZOS)
    bp = "/tmp/%s_%s_ocr.png" % (TAG, tag)
    big.save(bp)
    r = subprocess.run(["tesseract", bp, "-", "--psm", "6"],
                       capture_output=True, text=True)
    print("[%s t=%s] RIP=%s CR3=%s dark=%.2f colors=%d OCR: %s" %
          (TAG, tag, m.group(1) if m else "?", mc.group(1) if mc else "?",
           sum(hist[:32]) / n, col,
           r.stdout.strip()[:300].replace("\n", " | ")))
    sys.stdout.flush()


start = time.time()
for w in WAITS:
    d = w - (time.time() - start)
    if d > 0:
        time.sleep(d)
    sample(str(w))

proc.terminate()
try:
    proc.wait(20)
except Exception:
    proc.kill()
print("[probe] done", TAG)
