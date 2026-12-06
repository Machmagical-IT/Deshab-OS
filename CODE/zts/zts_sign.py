#!/usr/bin/env python3
"""ZTS 签名清单工具（RSA-2048 / SHA-256 / PKCS#1 v1.5）

生成 ZTS 目录下的三个信任文件：

    TRUST.RSA     2048-bit 模数（256 字节，大端原始字节；e 固定 65537）
    MANIFEST      "EPOCH <n>" + 每行 "<sha256hex>  <文件名>"
    MANIFEST.SIG  对 MANIFEST 原始字节的 RSA-2048/SHA-256 签名（256 字节）

内核侧（CODE/DKM/zts/zts_sign.c）在启动时验签：
  - 有 TRUST.RSA → 强制校验，签名/清单缺失或验签失败则拒绝加载任何模块（ZTS-E11）
  - 无 TRUST.RSA → 未签名模式（开发机），仅打日志
  - MANIFEST 的 EPOCH 小于本机已记录值 → 拒绝（防降级回滚）

用法：
    python3 CODE/zts/zts_sign.py genkey --key zts-signing.key
    python3 CODE/zts/zts_sign.py sign   --zts-dir SYSTEM/ESP/zts --key zts-signing.key [--epoch N]
    python3 CODE/zts/zts_sign.py verify --zts-dir SYSTEM/ESP/zts

依赖：openssl 命令行。
"""
import argparse
import hashlib
import os
import subprocess
import sys
import tempfile


def run(cmd):
    p = subprocess.run(cmd, capture_output=True)
    if p.returncode != 0:
        sys.stderr.write(p.stdout.decode(errors="replace") + p.stderr.decode(errors="replace"))
        raise SystemExit(f"命令失败: {' '.join(cmd)}")
    return p.stdout


def der_len(n):
    if n < 0x80:
        return bytes([n])
    body = n.to_bytes((n.bit_length() + 7) // 8, "big")
    return bytes([0x80 | len(body)]) + body


def der_int(v):
    body = v.to_bytes((v.bit_length() + 7) // 8 or 1, "big")
    if body[0] & 0x80:
        body = b"\x00" + body
    return b"\x02" + der_len(len(body)) + body


def der_seq(*items):
    body = b"".join(items)
    return b"\x30" + der_len(len(body)) + body


def modulus_to_pem(modulus: int, out_path: str):
    """把裸模数包装成 SPKI PEM（供 openssl 验签使用）"""
    rsa_pub = der_seq(der_int(modulus), der_int(65537))
    alg = der_seq(bytes.fromhex("06092a864886f70d010101"), b"\x05\x00")  # rsaEncryption + NULL
    spki = der_seq(alg, b"\x03" + der_len(len(rsa_pub) + 1) + b"\x00" + rsa_pub)
    b64 = __import__("base64").encodebytes(spki).decode().replace("\n", "")
    lines = [b64[i:i + 64] for i in range(0, len(b64), 64)]
    with open(out_path, "w") as f:
        f.write("-----BEGIN PUBLIC KEY-----\n")
        f.write("\n".join(lines) + "\n")
        f.write("-----END PUBLIC KEY-----\n")


def cmd_genkey(args):
    if os.path.exists(args.key) and not args.force:
        raise SystemExit(f"{args.key} 已存在（--force 覆盖）")
    run(["openssl", "genrsa", "-out", args.key, "2048"])
    print(f"已生成签名私钥: {args.key}（请离线保存，切勿提交到仓库）")


def read_epoch_from_manifest(path):
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as f:
            for line in f:
                if line.lower().startswith("epoch "):
                    return int(line.split()[1])
    except FileNotFoundError:
        pass
    return 0


def cmd_sign(args):
    zdir = args.zts_dir
    if not os.path.isdir(zdir):
        raise SystemExit(f"目录不存在: {zdir}")

    modules = sorted(f for f in os.listdir(zdir) if f.lower().endswith(".zts"))
    if not modules:
        raise SystemExit(f"{zdir} 下没有 .zts 模块")

    epoch = args.epoch if args.epoch is not None else read_epoch_from_manifest(
        os.path.join(zdir, "MANIFEST")) + 1

    lines = [f"EPOCH {epoch}"]
    for name in modules:
        h = hashlib.sha256()
        with open(os.path.join(zdir, name), "rb") as f:
            for chunk in iter(lambda: f.read(1 << 20), b""):
                h.update(chunk)
        lines.append(f"{h.hexdigest()}  {name}")
    manifest_bytes = ("\n".join(lines) + "\n").encode("utf-8")

    manifest_path = os.path.join(zdir, "MANIFEST")
    sig_path = os.path.join(zdir, "MANIFEST.SIG")
    with open(manifest_path, "wb") as f:
        f.write(manifest_bytes)

    # 签名
    run(["openssl", "dgst", "-sha256", "-sign", args.key, "-out", sig_path, manifest_path])
    sig = open(sig_path, "rb").read()
    if len(sig) != 256:
        raise SystemExit(f"签名长度异常: {len(sig)}")

    # 导出模数 -> TRUST.RSA
    out = run(["openssl", "rsa", "-in", args.key, "-noout", "-modulus"]).decode().strip()
    mod = bytes.fromhex(out.split("=", 1)[1])
    if len(mod) != 256:
        raise SystemExit(f"模数长度异常: {len(mod)}")
    with open(os.path.join(zdir, "TRUST.RSA"), "wb") as f:
        f.write(mod)

    # 自校验
    with tempfile.NamedTemporaryFile("w", suffix=".pem", delete=False) as tf:
        pem_path = tf.name
    try:
        modulus_to_pem(int.from_bytes(mod, "big"), pem_path)
        run(["openssl", "dgst", "-sha256", "-verify", pem_path,
             "-signature", sig_path, manifest_path])
    finally:
        os.unlink(pem_path)

    print(f"[zts-sign] 已签名 {len(modules)} 个模块, epoch={epoch}")
    for line in lines[1:]:
        print("  " + line)
    print(f"[zts-sign] 写出: MANIFEST / MANIFEST.SIG / TRUST.RSA -> {zdir}")


def cmd_verify(args):
    zdir = args.zts_dir
    mod = open(os.path.join(zdir, "TRUST.RSA"), "rb").read()
    with tempfile.NamedTemporaryFile("w", suffix=".pem", delete=False) as tf:
        pem_path = tf.name
    try:
        modulus_to_pem(int.from_bytes(mod, "big"), pem_path)
        run(["openssl", "dgst", "-sha256", "-verify", pem_path,
             "-signature", os.path.join(zdir, "MANIFEST.SIG"),
             os.path.join(zdir, "MANIFEST")])
    finally:
        os.unlink(pem_path)
    print("[zts-sign] MANIFEST 验签通过")


def main():
    ap = argparse.ArgumentParser(description="ZTS 签名清单工具")
    sub = ap.add_subparsers(dest="cmd", required=True)

    g = sub.add_parser("genkey", help="生成 RSA-2048 签名私钥")
    g.add_argument("--key", required=True)
    g.add_argument("--force", action="store_true")
    g.set_defaults(func=cmd_genkey)

    s = sub.add_parser("sign", help="生成 MANIFEST / MANIFEST.SIG / TRUST.RSA")
    s.add_argument("--zts-dir", required=True)
    s.add_argument("--key", required=True)
    s.add_argument("--epoch", type=int, default=None)
    s.set_defaults(func=cmd_sign)

    v = sub.add_parser("verify", help="用 TRUST.RSA 校验现有 MANIFEST.SIG")
    v.add_argument("--zts-dir", required=True)
    v.set_defaults(func=cmd_verify)

    args = ap.parse_args()
    args.func(args)


if __name__ == "__main__":
    main()
