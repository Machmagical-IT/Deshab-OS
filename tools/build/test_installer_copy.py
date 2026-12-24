"""Boot the built installer's serial entry with two disposable virtio files."""
import hashlib
import os
from pathlib import Path
import selectors
import subprocess
import sys
import tempfile
import time


def digest(path):
    with path.open("rb") as f:
        h = hashlib.sha256()
        for block in iter(lambda: f.read(4 << 20), b""):
            h.update(block)
        return h.digest()


def test(iso, evidence, image=None, installed=None):
    if bool(image) != bool(installed):
        raise ValueError("Specify both a source image and a NEW target file")
    with tempfile.TemporaryDirectory() as d:
        d = Path(d)
        for name in ("bzImage", "initrd.gz"):
            subprocess.run(["xorriso", "-osirrox", "on", "-indev", iso,
                            "-extract", "/boot/" + name, d / name], check=True)
        src, dst = d / "source", d / "target"
        if image:
            src, dst = Path(image).resolve(strict=True), Path(installed).absolute()
        else:
            src.write_bytes(os.urandom(4 * 1024 * 1024))
        with dst.open("xb") as f:
            f.truncate(src.stat().st_size)
        q = subprocess.Popen([
            "qemu-system-x86_64", "-m", "384", "-accel", "kvm", "-display", "none",
            "-monitor", "none", "-serial", "stdio", "-no-reboot", "-nic", "none",
            "-kernel", d / "bzImage", "-initrd", d / "initrd.gz", "-append",
            "console=ttyS0 installer.console=serial",
            "-drive", f"if=none,id=src,file={src},format=raw,readonly=on",
            "-device", "virtio-blk-pci,drive=src,serial=deshab-dev.img",
            "-drive", f"if=virtio,file={dst},format=raw"
        ], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        inputs = iter([("请输入镜像编号", b"1\n"), ("请输入目标磁盘名", b"vdb\n"),
                       ("确认请输入大写 YES", b"YES\n")])
        pending = next(inputs)
        buf = b""
        try:
            with selectors.DefaultSelector() as sel, open(evidence, "xb") as log:
                sel.register(q.stdout, selectors.EVENT_READ)
                end = time.monotonic() + 100 + src.stat().st_size / (8 << 20)
                while time.monotonic() < end:
                    if not sel.select(1):
                        continue
                    chunk = os.read(q.stdout.fileno(), 8192)
                    if not chunk:
                        break
                    log.write(chunk)
                    buf = (buf + chunk)[-8192:]
                    if pending and pending[0].encode() in buf:
                        q.stdin.write(pending[1])
                        q.stdin.flush()
                        pending = next(inputs, None)
                        buf = b""
            if pending or q.wait(timeout=5) or digest(dst) != digest(src):
                raise RuntimeError("installer did not complete a byte-identical copy")
            print("Offline installer copy verified:", dst)
        finally:
            if q.poll() is None:
                q.kill()
                q.wait()


if __name__ == "__main__":
    test(*sys.argv[1:])
