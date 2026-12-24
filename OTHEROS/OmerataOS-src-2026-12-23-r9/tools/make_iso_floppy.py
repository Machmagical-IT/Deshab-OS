import io, os, struct, zlib, pycdlib

ROOT='/home/user/ConlyesOS'
B=ROOT+'/build'
FL=ROOT+'/out/floppy-installer.img'
ISO=ROOT+'/out/omerata-installer.iso'
FLOPPY_SIZE=1474560
stage1=open(B+'/stage1_floppy.bin','rb').read()
stage2=open(B+'/stage2_floppy.bin','rb').read()
kernel=open(B+'/kernel.bin','rb').read()
system=open(ROOT+'/out/omerata.img','rb').read()
assert len(system)==67108864

fl=bytearray(FLOPPY_SIZE)
fl[0:512]=stage1
fl[512:512+len(stage2)]=stage2
off=64*512
fl[off:off+len(kernel)]=kernel

def patch_marker(buf, marker, value):
    m=struct.pack('<I', marker)
    idx=buf.find(m)
    if idx<0: raise SystemExit('marker %08x missing'%marker)
    buf[idx:idx+4]=struct.pack('<I', value)

def make_iso(floppy_bytes, sys_lba=None):
    out=io.BytesIO()
    iso=pycdlib.PyCdlib(); iso.new(interchange_level=3, vol_ident='OMERATA_OS')
    iso.add_fp(io.BytesIO(floppy_bytes), len(floppy_bytes), '/BOOT.IMG;1')
    iso.add_fp(io.BytesIO(system), len(system), '/SYSTEM.IMG;1')
    iso.add_eltorito('/BOOT.IMG;1', boot_load_size=2880, media_name='floppy')
    iso.write_fp(out); iso.close()
    return out.getvalue()

tmp=make_iso(bytes(fl))
# find SYSTEM.IMG extent via pycdlib parse
open('/tmp/iso_probe.iso','wb').write(tmp)
i=pycdlib.PyCdlib(); i.open('/tmp/iso_probe.iso')
rec=i.get_record(iso_path='/SYSTEM.IMG;1')
sys_lba=rec.extent_location()
i.close()
patch_marker(fl, 0x33333333, sys_lba)
patch_marker(fl, 0x44444444, len(system))
patch_marker(fl, 0x55555555, zlib.crc32(system)&0xFFFFFFFF)
open(FL,'wb').write(fl)
final=make_iso(bytes(fl))
open(ISO,'wb').write(final)
print('floppy',len(fl),'system lba',sys_lba,'crc %08x'%(zlib.crc32(system)&0xFFFFFFFF),'ISO',len(final))
