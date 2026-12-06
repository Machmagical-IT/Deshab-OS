#!/bin/bash
# 生成 ZTS 验签自检向量（测试密钥，仅用于 selftest，不用于发布签名）
set -e
cd /tmp
rm -f ztstest.pem ztstest.pub msg.bin sig.bin
printf 'DeshabOS ZTS selftest manifest\n' > msg.bin
openssl genrsa -out ztstest.pem 2048 2>/dev/null
openssl rsa -in ztstest.pem -pubout -out ztstest.pub 2>/dev/null
openssl dgst -sha256 -sign ztstest.pem -out sig.bin msg.bin
openssl dgst -sha256 -verify ztstest.pub -signature sig.bin msg.bin
python3 - <<'PY'
import subprocess, binascii
mod_hex = subprocess.check_output(['openssl','rsa','-in','/tmp/ztstest.pem','-noout','-modulus'], stderr=subprocess.DEVNULL).decode().strip().split('=')[1]
mod = bytes.fromhex(mod_hex)
sig = open('/tmp/sig.bin','rb').read()
msg = open('/tmp/msg.bin','rb').read()
assert len(mod) == 256 and len(sig) == 256, (len(mod), len(sig))
def carr(name, data):
    out = [f"static const u8 {name}[{len(data)}] = {{"]
    for i in range(0, len(data), 12):
        out.append("    " + ", ".join(f"0x{b:02x}" for b in data[i:i+12]) + ",")
    out.append("};")
    return "\n".join(out)
with open('/tmp/zts_sign_kat.h','w') as f:
    f.write("/* 自动生成：ZTS 验签自检向量（测试密钥，禁止用于生产签名） */\n")
    f.write("/* 生成器：CODE/zts/gen_sign_kat.sh */\n\n")
    f.write(carr("sg_kat_modulus", mod) + "\n\n")
    f.write(carr("sg_kat_sig", sig) + "\n\n")
    f.write(f'static const char sg_kat_msg[] = "DeshabOS ZTS selftest manifest\\n";\n')
print("wrote /tmp/zts_sign_kat.h")
PY
wc -l /tmp/zts_sign_kat.h
