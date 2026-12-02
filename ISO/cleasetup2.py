"""彻底清除 SYSTEM hive 的 setup 恢复态（正常启动路径），写后回读验证。

用法: python3 cleasetup2.py <SYSTEM hive 路径>
"""
import sys
import hivex

HIVE = sys.argv[1]
h = hivex.Hivex(HIVE, write=True)
root = h.root()


def child(node, name, create=False):
    try:
        n = h.node_get_child(node, name)
    except Exception:
        n = None
    if not n:
        if not create:
            return None
        h.node_add_child(node, name)
        n = h.node_get_child(node, name)
    return n


def set_dw(node, key, val):
    h.node_set_value(node, {"key": key, "t": 4,
                            "value": int(val).to_bytes(4, "little")})


def del_val(node, key, t=1, empty=b"\x00\x00"):
    # 本机 hivex 无 node_delete_value：写空值等价于删除（winload/smss 对
    # 空 CmdLine/SetupExecute 与缺省处理一致）
    try:
        h.node_get_value(node, key)
    except Exception:
        return
    h.node_set_value(node, {"key": key, "t": t, "value": empty})


setup = child(root, "Setup")
assert setup is not None, "Setup key missing"

set_dw(setup, "SystemSetupInProgress", 0)
set_dw(setup, "SetupType", 0)
set_dw(setup, "OOBEInProgress", 0)
del_val(setup, "CmdLine", t=1, empty=b"\x00\x00")
del_val(setup, "RespecializeCmdLine", t=1, empty=b"\x00\x00")
set_dw(setup, "SetupPhase", 0)

cs = child(root, "ControlSet001")
sm = child(child(cs, "Control"), "Session Manager")
if sm:
    del_val(sm, "SetupExecute", t=7, empty=b"\x00\x00")

st = child(setup, "Status")
if st:
    sp = child(st, "SysprepStatus")
    if sp:
        set_dw(sp, "GeneralizationState", 0)

h.commit(None)

# ---- 回读验证 ----
h2 = hivex.Hivex(HIVE, write=False)
s2 = h2.root()
ok = True


def get_dw(node, key):
    # 本机 hivex：node_get_value 返回 int 句柄，取值走 value_dword/value_value
    try:
        v = h2.node_get_value(node, key)
    except Exception:
        return None
    if v is None:
        return None
    return h2.value_dword(v)


def has_val(node, key):
    try:
        v = h2.node_get_value(node, key)
    except Exception:
        return False
    if v is None:
        return False
    # value_value 返回 (type, bytes)；空值（全 NUL）等价于删除
    data = h2.value_value(v)
    if isinstance(data, tuple):
        data = data[1]
    return any(b != 0 for b in data)


s = None
for n in h2.node_children(s2):
    if h2.node_name(n) == "Setup":
        s = n
        break
assert s is not None, "Setup missing in verify"
for key, want in (("SystemSetupInProgress", 0), ("SetupType", 0),
                  ("OOBEInProgress", 0)):
    got = get_dw(s, key)
    print("%s = %s (want 0) %s" % (key, got, "OK" if got == 0 else "FAIL"))
    ok = ok and got == 0
for key in ("CmdLine", "RespecializeCmdLine", "SetupPhase"):
    present = has_val(s, key)
    print("%s present=%s (want False) %s" % (key, present,
                                             "OK" if not present else "FAIL"))
    ok = ok and not present
sm2 = None
for n in h2.node_children(s2):
    if h2.node_name(n) == "ControlSet001":
        for c in h2.node_children(n):
            if h2.node_name(c) == "Control":
                for k in h2.node_children(c):
                    if h2.node_name(k) == "Session Manager":
                        sm2 = k
se = has_val(sm2, "SetupExecute") if sm2 else None
print("SetupExecute present=%s (want False) %s" % (se,
                                                   "OK" if not se else "FAIL"))
ok = ok and not se
print("VERIFY:", "PASS" if ok else "FAIL")
sys.exit(0 if ok else 1)
