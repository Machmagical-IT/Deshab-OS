"""打印 Windows SYSTEM hive 的启动/setup 关键状态。

用法: python3 setupstate.py <SYSTEM hive 路径>
"""
import sys
from regipy.registry import RegistryHive

h = RegistryHive(sys.argv[1])
root = h.root


def child(node, name):
    for sk in node.iter_subkeys():
        if sk.name.lower() == name.lower():
            return sk
    return None


def show(node, keys=None, prefix=""):
    if node is None:
        print(prefix + "<missing>")
        return
    for v in node.iter_values():
        if keys and v.name.lower() not in keys:
            continue
        val = v.value
        if isinstance(val, (bytes, bytearray)):
            try:
                val = val.decode("utf-16-le", "ignore").rstrip("\0")
            except Exception:
                val = repr(val)
        print("%s%s = %r" % (prefix, v.name, val))


print("== Setup")
show(child(root, "Setup"))
print("== Setup\\Status")
st = child(root, "Setup")
if st:
    show(child(st, "Status"), prefix="  ")
    sp = child(st, "Status")
    if sp:
        show(child(sp, "SysprepStatus"), prefix="    ")
print("== Select")
show(child(root, "Select"))
cs = child(root, "ControlSet001")
print("== ControlSet001\\Control\\Session Manager (BootExecute 等)")
sm = child(child(cs, "Control"), "Session Manager")
show(sm, keys=("bootexecute", "setupexecute", "execute", "s0initialcommand",
               "pendingfilerenameoperations"), prefix="  ")
print("== ControlSet001\\Services\\viostor (存在性)")
svcs = child(cs, "Services")
vio = child(svcs, "viostor") if svcs else None
if vio:
    show(vio, keys=("start", "type", "group", "imagepath"), prefix="  ")
else:
    print("  <absent>")
