#!/usr/bin/env python3
"""Host-side tests for Deshab's shared credential/snapshot C implementation.

Builds the exact freestanding sec_core.c into a temporary shared library;
no repository user.conf, network, signing key or administrator right is used.
"""
from __future__ import annotations

import ctypes as C
import hashlib
import hmac
import struct
import os
from pathlib import Path
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
TMP = ROOT / ".build_tmp" / "security-save"


class Header(C.Structure):
    _pack_ = 1
    _fields_ = [
        ("magic", C.c_uint8 * 8), ("version", C.c_uint16), ("header_size", C.c_uint16),
        ("flags", C.c_uint32), ("sequence", C.c_uint64), ("created_ms", C.c_uint64),
        ("iterations", C.c_uint32), ("entry_count", C.c_uint32),
        ("payload_len", C.c_uint32), ("total_len", C.c_uint32),
        ("salt", C.c_uint8 * 16), ("payload_sha256", C.c_uint8 * 32),
        ("auth_tag", C.c_uint8 * 32),
    ]


class Info(C.Structure):
    _fields_ = [
        ("sequence", C.c_uint64), ("created_ms", C.c_uint64),
        ("flags", C.c_uint32), ("iterations", C.c_uint32),
        ("entry_count", C.c_uint32), ("payload_len", C.c_uint32),
        ("entry_data", C.POINTER(C.c_uint8) * 2),
        ("entry_len", C.c_uint32 * 2), ("entry_id", C.c_uint32 * 2),
    ]


class Builder(C.Structure):
    _fields_ = [
        ("buf", C.POINTER(C.c_uint8)), ("cap", C.c_size_t),
        ("payload_len", C.c_size_t), ("count", C.c_uint32),
        ("sequence", C.c_uint64), ("created_ms", C.c_uint64),
        ("iterations", C.c_uint32), ("flags", C.c_uint32),
        ("salt", C.c_uint8 * 16),
    ]


def buf(data: bytes):
    return (C.c_uint8 * len(data)).from_buffer_copy(data) if data else None


class Core:
    def __init__(self, lib):
        self.lib = lib
        u8p = C.POINTER(C.c_uint8)
        lib.sec_pbkdf2_sha256.argtypes = [u8p, C.c_size_t, u8p, C.c_size_t,
                                          C.c_uint32, u8p]
        lib.sec_pbkdf2_sha256.restype = C.c_int
        lib.sec_cred_build_header.argtypes = [C.c_char_p, C.c_size_t, C.c_char_p,
                                              u8p, C.c_size_t, C.c_uint32,
                                              u8p, C.c_uint32]
        lib.sec_cred_build_header.restype = C.c_int
        lib.sec_cred_verify_v2.argtypes = [u8p, C.c_size_t, C.c_char_p, u8p,
                                          C.c_size_t, C.POINTER(C.c_uint32)]
        lib.sec_cred_verify_v2.restype = C.c_int
        lib.sec_cred_migrate_v1.argtypes = [u8p, C.c_size_t, u8p, C.c_size_t,
                                            u8p, C.c_uint32, C.c_char_p, C.c_size_t]
        lib.sec_cred_migrate_v1.restype = C.c_int
        lib.sec_snap_build_init.argtypes = [C.POINTER(Builder), u8p, C.c_size_t,
                                            C.c_uint64, C.c_uint64, u8p,
                                            C.c_uint32, C.c_int]
        lib.sec_snap_build_init.restype = C.c_int
        lib.sec_snap_add.argtypes = [C.POINTER(Builder), C.c_uint32, u8p, C.c_uint32]
        lib.sec_snap_add.restype = C.c_int
        lib.sec_snap_finish.argtypes = [C.POINTER(Builder), u8p, C.c_size_t,
                                       C.POINTER(C.c_size_t)]
        lib.sec_snap_finish.restype = C.c_int
        lib.sec_snap_verify.argtypes = [u8p, C.c_size_t, u8p, C.c_size_t,
                                       C.POINTER(Info)]
        lib.sec_snap_verify.restype = C.c_int
        lib.sec_snap_entry.argtypes = [C.POINTER(Info), C.c_uint32,
                                      C.POINTER(u8p), C.POINTER(C.c_uint32)]
        lib.sec_snap_entry.restype = C.c_int
        lib.sec_snap_choose.argtypes = [C.POINTER(Info), C.c_int,
                                       C.POINTER(Info), C.c_int]
        lib.sec_snap_choose.restype = C.c_int
        lib.sec_bypass_allowed.argtypes = [C.c_int, C.c_int, C.c_int]
        lib.sec_bypass_allowed.restype = C.c_int
        lib.sec_audit_init.argtypes = [C.c_void_p]
        lib.sec_audit_push.argtypes = [C.c_void_p]
        lib.sec_audit_push.restype = C.c_int
        lib.sec_audit_recent.argtypes = [C.c_void_p, C.c_uint32, C.POINTER(C.c_uint32)]
        lib.sec_audit_recent.restype = C.c_int
        lib.sec_audit_sequence.restype = C.c_uint64

    def pbkdf2(self, password: bytes, salt: bytes, iterations: int) -> bytes:
        out = (C.c_uint8 * 32)()
        p = buf(password)
        s = buf(salt)
        rc = self.lib.sec_pbkdf2_sha256(p, len(password), s, len(salt), iterations, out)
        assert rc == 0, rc
        return bytes(out)


def main() -> int:
    TMP.mkdir(parents=True, exist_ok=True)
    cc = os.environ.get("CC", "gcc")
    so = TMP / "libsec_core_test.so"
    subprocess.run([cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2", "-fPIC",
                    "-shared", "-I", str(ROOT / "CODE/DKM/security"),
                    str(ROOT / "CODE/DKM/security/sec_core.c"),
                    str(ROOT / "CODE/DKM/security/audit_ring.c"), "-o", str(so)], check=True)
    core = Core(C.CDLL(str(so)))
    checks = 0

    def check(condition, name):
        nonlocal checks
        if not condition:
            raise AssertionError(name)
        checks += 1
        print(f"PASS {name}")

    for password, salt, iterations in [
        (b"password", b"salt", 1000),
        (b"Deshab-test-passphrase-longer-than-one-hmac-block!" * 3, b"deshab-salt-2026", 4096),
        (b"\x00\xffbinary-password\x00", b"\x00\x01\xfe\xff" * 4, 10000),
    ]:
        got = core.pbkdf2(password, salt, iterations)
        want = hashlib.pbkdf2_hmac("sha256", password, salt, iterations, 32)
        check(got == want, f"PBKDF2 Python vector iter={iterations} len={len(password)}")

    salt = bytes(range(16))
    out = C.create_string_buffer(1024)
    password = b"correct horse battery staple"
    n = core.lib.sec_cred_build_header(out, 1024, b"tester", buf(password), len(password),
                                       10000, buf(salt), 2)
    check(n > 0 and out.value.startswith(b"DESHAB_USERCONF_V2\n"), "V2 header encoding")
    conf = out.value
    data = buf(conf)
    it = C.c_uint32()
    check(core.lib.sec_cred_verify_v2(data, len(conf), b"tester", buf(password),
                                      len(password), C.byref(it)) == 0, "V2 correct password")
    check(it.value == 10000, "V2 iterations round-trip")
    bad = buf(conf)
    wrong = b"wrong"
    check(core.lib.sec_cred_verify_v2(bad, len(conf), b"tester", buf(wrong), 5, None) == -106,
          "V2 wrong password rejected")
    tampered = bytearray(conf)
    pos = tampered.index(b"iterations=") + len(b"iterations=")
    tampered[pos] = ord('9')
    check(core.lib.sec_cred_verify_v2(buf(bytes(tampered)), len(tampered), b"tester",
                                      buf(password), len(password), None) < 0,
          "V2 tampered iterations rejected")
    tampered = bytearray(conf)
    pos = tampered.index(b"verifier=") + len(b"verifier=")
    tampered[pos] = ord('0') if tampered[pos] != ord('0') else ord('1')
    check(core.lib.sec_cred_verify_v2(buf(bytes(tampered)), len(tampered), b"tester",
                                      buf(password), len(password), None) == -106,
          "V2 tampered verifier rejected")
    check(core.lib.sec_cred_verify_v2(data, len(conf), b"other", buf(password),
                                      len(password), None) == -106,
          "V2 username mismatch rejected")
    for name, mutated, expected in [
        ("wrong-valid-salt", b"", -106),
        ("bad-kdf", conf.replace(b"PBKDF2-HMAC-SHA256", b"PBKDF1-HMAC-SHA256", 1), -103),
        ("low-iterations", conf.replace(b"iterations=10000", b"iterations=00000", 1), -104),
        ("high-iterations", conf.replace(b"iterations=10000", b"iterations=999999", 1), -104),
        ("bad-version", conf.replace(b"DESHAB_USERCONF_V2\n", b"DESHAB_USERCONF_V3\n", 1), -101),
        ("empty-password", conf, -107),
        ("truncated", conf[:-8], -106),
    ]:
        if name == "wrong-valid-salt":
            pos = conf.index(b"salt=") + 5
            mutated = bytearray(conf)
            mutated[pos:pos + 2] = b"ff" if conf[pos:pos + 2] != b"ff" else b"00"
            mutated = bytes(mutated)
        got = core.lib.sec_cred_verify_v2(buf(mutated), len(mutated), b"tester",
                                          None if name == "empty-password" else buf(password),
                                          0 if name == "empty-password" else len(password), None)
        check(got == expected, f"V2 rejects {name} rc={got} expected={expected}")
    malformed_salt = bytearray(conf)
    pos = malformed_salt.index(b"salt=") + 5
    malformed_salt[pos:pos + 2] = b"zz"
    check(core.lib.sec_cred_verify_v2(buf(bytes(malformed_salt)), len(malformed_salt),
                                      b"tester", buf(password), len(password), None) == -105,
          "V2 rejects non-hex salt")
    oversized = b"x" * 2049
    check(core.lib.sec_cred_verify_v2(buf(oversized), len(oversized), b"tester",
                                      buf(password), len(password), None) == -107,
          "V2 oversized input rejected before parsing")

    v1 = (b"DESHAB_USERCONF_V1\ncomputer=TESTPC\nusername=tester\n"
          b"passwordSha256=" + b"0" * 64 + b"\nlocale=zh-CN\n"
          b"network.password=plain-wifi\nunknown=must-not-copy\n")
    mig = C.create_string_buffer(1024)
    mn = core.lib.sec_cred_migrate_v1(buf(v1), len(v1), buf(password), len(password),
                                      buf(salt), 2, mig, 1024)
    check(mn > 0 and b"passwordSha256=" not in mig.value and b"unknown=" not in mig.value,
          "V1 migration whitelist removes legacy verifier and unknown fields")
    check(core.lib.sec_cred_verify_v2(buf(mig.value), mn, b"tester", buf(password),
                                      len(password), None) == 0, "Migrated V2 verifies")

    snap = (C.c_uint8 * 65536)()
    builder = Builder()
    total = C.c_size_t()
    rc = core.lib.sec_snap_build_init(C.byref(builder), snap, 65536, 7, 123456,
                                      buf(salt), 1000, 1)
    check(rc == 0, "snapshot init authenticated")
    userconf = conf + b"computer=TESTPC\n"
    firstinit = b"1\n0"
    check(core.lib.sec_snap_add(C.byref(builder), 1, buf(userconf), len(userconf)) == 0,
          "snapshot add USER.CONF")
    check(core.lib.sec_snap_add(C.byref(builder), 2, buf(firstinit), len(firstinit)) == 0,
          "snapshot add FIRSTINIT.TXT")
    check(core.lib.sec_snap_add(C.byref(builder), 1, buf(userconf), len(userconf)) == -207,
          "snapshot duplicate ID rejected")
    check(core.lib.sec_snap_add(C.byref(builder), 99, buf(b"x"), 1) == -206,
          "snapshot non-whitelist ID rejected")
    recovery = b"recovery-pass"
    rc = core.lib.sec_snap_finish(C.byref(builder), buf(recovery), len(recovery), C.byref(total))
    check(rc == 0 and total.value == 128 + 8 + len(userconf) + 8 + len(firstinit),
          "snapshot finish length")
    raw = bytes(snap[:total.value])
    info = Info()
    rc = core.lib.sec_snap_verify(buf(raw), len(raw), buf(recovery), len(recovery), C.byref(info))
    check(rc == 0 and info.sequence == 7 and info.entry_count == 2,
          "snapshot authenticated verify")
    entry_ptr = C.POINTER(C.c_uint8)()
    entry_len = C.c_uint32()
    check(core.lib.sec_snap_entry(C.byref(info), 1, C.byref(entry_ptr),
                                  C.byref(entry_len)) == 0 and
          bytes(entry_ptr[:entry_len.value]) == userconf, "snapshot USER.CONF round-trip")
    wrong_recovery = b"wrong-pass"
    check(core.lib.sec_snap_verify(buf(raw), len(raw), buf(wrong_recovery), len(wrong_recovery), None) == -209,
          "snapshot wrong recovery key rejected")
    py_key = hashlib.pbkdf2_hmac("sha256", recovery, salt, 1000, 32)
    check(bytes(raw[64:96]) == hashlib.sha256(raw[128:]).digest(),
          "snapshot payload SHA256 matches independent Python hash")
    tag_input = raw[:96] + b"\x00" * 32 + raw[128:]
    check(bytes(raw[96:128]) == hmac.new(py_key, tag_input, hashlib.sha256).digest(),
          "snapshot HMAC matches independent Python construction")

    mutations = {
        "truncated": raw[:-1],
        "trailing-byte": raw + b"x",
        "bad-magic": b"XXXXXXXX" + raw[8:],
        "bad-version": raw[:8] + b"\xff\xff" + raw[10:],
        "bad-payload-length": raw[:40] + b"\xff\xff\xff\xff" + raw[44:],
        "flipped-payload": raw[:140] + bytes([raw[140] ^ 1]) + raw[141:],
        "flipped-header": raw[:16] + bytes([raw[16] ^ 1]) + raw[17:],
    }
    for name, mutated in mutations.items():
        rc = core.lib.sec_snap_verify(buf(mutated), len(mutated), buf(recovery), len(recovery), None)
        check(rc < 0, f"snapshot rejects {name} rc={rc}")

    def resign(mutated: bytearray) -> bytes:
        mutated[64:96] = hashlib.sha256(mutated[128:]).digest()
        key = hashlib.pbkdf2_hmac("sha256", recovery, bytes(mutated[48:64]), 1000, 32)
        mutated[96:128] = b"\x00" * 32
        mutated[96:128] = hmac.new(key, bytes(mutated), hashlib.sha256).digest()
        return bytes(mutated)

    for name, offset, value in [
        ("unknown-flags", 12, 0x2),
        ("zero-sequence", 16, 0),
        ("max-sequence", 16, 0xFFFFFFFFFFFFFFFF),
        ("zero-entry-count", 36, 0),
        ("three-entries", 36, 3),
        ("zero-payload-length", 40, 0),
        ("bad-total-length", 44, 129),
        ("oversized-entry", 132, 1025),
        ("unknown-file-id", 128, 99),
    ]:
        mutated = bytearray(raw)
        fmt = "<Q" if offset == 16 else "<I"
        mutated[offset:offset + struct.calcsize(fmt)] = struct.pack(fmt, value)
        candidate = bytes(mutated) if name in ("unknown-flags", "zero-sequence", "max-sequence",
                                               "zero-entry-count", "three-entries") else resign(mutated)
        rc = core.lib.sec_snap_verify(buf(candidate), len(candidate), buf(recovery), len(recovery), None)
        check(rc < 0, f"snapshot rejects {name} rc={rc}")

    duplicate = bytearray(raw)
    second_entry = 128 + 8 + len(userconf)
    duplicate[second_entry:second_entry + 4] = struct.pack("<I", 1)
    candidate = resign(duplicate)
    check(core.lib.sec_snap_verify(buf(candidate), len(candidate), buf(recovery),
                                   len(recovery), None) == -207,
          "snapshot rejects duplicate file ID after authentication")
    downgraded = bytearray(raw)
    downgraded[12:16] = struct.pack("<I", 0)
    downgraded[32:36] = struct.pack("<I", 0)
    downgraded[48:64] = b"\x00" * 16
    downgraded[96:128] = b"\x00" * 32
    check(core.lib.sec_snap_verify(buf(bytes(downgraded)), len(downgraded), buf(recovery),
                                   len(recovery), None) == -209,
          "authenticated snapshot rejects flag downgrade when password supplied")
    check(core.lib.sec_snap_build_init(C.byref(builder), snap, 65536, 0, 0,
                                        buf(salt), 1000, 1) == -203,
          "snapshot builder rejects sequence zero")
    check(core.lib.sec_snap_build_init(C.byref(builder), snap, 65536, 0xFFFFFFFFFFFFFFFF,
                                        0, buf(salt), 1000, 1) == -203,
          "snapshot builder rejects max sequence")
    ia, ib = Info(), Info()
    ia.sequence, ib.sequence = 7, 7
    check(core.lib.sec_snap_choose(C.byref(ia), 1, C.byref(ib), 1) == 1,
          "A/B equal sequence chooses B")
    ib.sequence = 6
    check(core.lib.sec_snap_choose(C.byref(ia), 1, C.byref(ib), 1) == 0,
          "A/B higher sequence chooses A")
    check(core.lib.sec_snap_choose(None, 0, C.byref(ib), 1) == 1,
          "A/B single valid slot chooses B")

    plain = (C.c_uint8 * 4096)()
    b2 = Builder()
    check(core.lib.sec_snap_build_init(C.byref(b2), plain, 4096, 8, 0, None, 0, 0) == 0,
          "integrity-only snapshot init")
    check(core.lib.sec_snap_add(C.byref(b2), 2, buf(b"1\n1"), 3) == 0,
          "integrity-only add")
    check(core.lib.sec_snap_finish(C.byref(b2), None, 0, C.byref(total)) == 0,
          "integrity-only finish")
    raw_plain = bytes(plain[:total.value])
    check(core.lib.sec_snap_verify(buf(raw_plain), len(raw_plain), None, 0, None) == 0,
          "integrity-only verify without key")
    changed = raw_plain[:132] + bytes([raw_plain[132] ^ 1]) + raw_plain[133:]
    check(core.lib.sec_snap_verify(buf(changed), len(changed), None, 0, None) == -208,
          "integrity-only detects payload change")

    for dev, allow, skip, want in [
        (1, 1, 1, 1), (0, 1, 1, 0), (1, 0, 1, 0), (1, 1, 0, 0), (0, 0, 0, 0)
    ]:
        got = core.lib.sec_bypass_allowed(dev, allow, skip)
        check(got == want, f"bypass truth table dev={dev} allow={allow} skip={skip}")

    class AuditEvent(C.Structure):
        _fields_ = [("magic", C.c_uint32), ("event_type", C.c_uint32),
                    ("result", C.c_int32), ("severity", C.c_uint32),
                    ("sequence", C.c_uint64), ("timestamp_ms", C.c_uint64),
                    ("detail", C.c_char * 48)]

    core.lib.sec_audit_init(None)
    for i in range(65):
        ev = AuditEvent()
        ev.magic = 0x41554454
        ev.event_type = 2
        ev.result = i
        ev.severity = 0
        ev.detail = b"test-event-no-secret"
        check_push = core.lib.sec_audit_push(C.byref(ev))
        assert check_push == 0
    out_events = (AuditEvent * 16)()
    count = C.c_uint32()
    check(core.lib.sec_audit_recent(out_events, 16, C.byref(count)) == 0 and count.value == 16,
          "audit recent bounded to 16")
    check(core.lib.sec_audit_sequence() == 65 and out_events[0].sequence == 50 and
          out_events[15].sequence == 65, "audit ring retains newest sequence 50..65")
    check(all(b"password" not in bytes(e.detail) for e in out_events),
          "audit detail contains no test secret field")

    harness = TMP / "test_save_module.exe"
    if os.name != "nt":
        harness = TMP / "test_save_module"
    subprocess.run([cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
                    "-I", str(ROOT / "CODE/zts/include"),
                    "-I", str(ROOT / "CODE/DKM/security"),
                    str(ROOT / "CODE/zts/test_save_module.c"),
                    str(ROOT / "CODE/DKM/security/sec_core.c"),
                    "-o", str(harness)], check=True)
    subprocess.run([str(harness)], check=True)
    checks += 1

    print(f"\n{checks} security core checks + save module harness PASS")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as exc:
        print(f"FAIL: {exc}", file=sys.stderr)
        raise
