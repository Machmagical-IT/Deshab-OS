import io, os, struct, zlib, sys, subprocess
import pycdlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, 'out')
boot_path = os.path.join(ROOT, 'build', 'boot_iso.bin')
nasm = os.path.join(ROOT, 'tools/nasm/usr/bin/nasm')
subprocess.run([nasm, '-f', 'bin', os.path.join(ROOT,'boot/stage1_iso.asm'), '-o', os.path.join(ROOT,'build/stage1_iso.bin')], check=True)
subprocess.run([nasm, '-f', 'bin', os.path.join(ROOT,'boot/stage2_cd.asm'), '-o', os.path.join(ROOT,'build/stage2_cd.bin')], check=True, stderr=subprocess.DEVNULL)
_stub = open(os.path.join(ROOT,'build/stage1_iso.bin'),'rb').read()
_st = open(os.path.join(ROOT,'build/stage2_cd.bin'),'rb').read()
_bl = bytearray(_stub + _st); _bl += b'\0' * (32768-len(_bl))
open(boot_path,'wb').write(_bl)
kernel_path = os.path.join(ROOT, 'build', 'kernel.bin')
system_path = os.path.join(OUT, 'omerata.img')

boot = bytearray(open(boot_path, 'rb').read())
kernel = open(kernel_path, 'rb').read()
system = open(system_path, 'rb').read()
crc = zlib.crc32(system) & 0xFFFFFFFF
kcrc = zlib.crc32(kernel) & 0xFFFFFFFF
print('system crc', hex(crc), 'size', len(system))

def build(path):
    iso = pycdlib.PyCdlib()
    iso.new(interchange_level=3, joliet=3, vol_ident='OMERATA_INSTALL', sys_ident='OMERATA')
    iso.add_fp(io.BytesIO(boot), len(boot), iso_path='/BOOT.BIN;1')
    iso.add_fp(io.BytesIO(kernel), len(kernel), iso_path='/KERNEL.BIN;1')
    iso.add_fp(io.BytesIO(system), len(system), iso_path='/SYSTEM.IMG;1')
    iso.add_eltorito('/BOOT.BIN;1', boot_load_size=32, media_name='noemul')
    iso.write(path)
    iso.close()

def extent(path, recpath):
    iso = pycdlib.PyCdlib(); iso.open(path)
    r = iso.get_record(iso_path=recpath)
    loc = r.extent_location()
    iso.close()
    return loc

def patch(bl, old, new):
    pat = struct.pack('<I', old)
    idx = bl.find(pat)
    if idx < 0: raise RuntimeError('placeholder %08x missing' % old)
    bl[idx:idx+4] = struct.pack('<I', new)

tmp = os.path.join(OUT, 'omerata-installer.tmp.iso')
build(tmp)
kloc = extent(tmp, '/KERNEL.BIN;1')
sloc = extent(tmp, '/SYSTEM.IMG;1')
print('first extents kernel', kloc, 'system', sloc)
orig_boot = bytes(boot)
for _ in range(6):
    boot = bytearray(orig_boot)
    patch(boot, 0x11111111, kloc)
    patch(boot, 0x22222222, (len(kernel) + 2047) // 2048)
    patch(boot, 0x33333333, sloc)
    patch(boot, 0x44444444, len(system))
    patch(boot, 0x55555555, crc)
    patch(boot, 0x66666666, len(kernel))
    patch(boot, 0x77777777, kcrc)
    build(tmp)
    nk = extent(tmp, '/KERNEL.BIN;1'); ns = extent(tmp, '/SYSTEM.IMG;1')
    if nk == kloc and ns == sloc:
        break
    kloc, sloc = nk, ns
final = os.path.join(OUT, 'omerata-installer.iso')
build(final)
print('final extents', extent(final, '/KERNEL.BIN;1'), extent(final, '/SYSTEM.IMG;1'))
print('ISO', os.path.getsize(final), 'bytes')
