"""调试 cleasetup2 空值写入为何验证 FAIL（一次性）。"""
import hivex

h = hivex.Hivex("/mnt/d/Code/Deshab/ISO/wt_sys.hive", write=False)
r = h.root()
for n in h.node_children(r):
    if h.node_name(n) == "Setup":
        for key in ("CmdLine", "SetupPhase", "SystemSetupInProgress"):
            try:
                v = h.node_get_value(n, key)
                print(key, "handle=", v,
                      "type=", h.value_type(v),
                      "value=", repr(h.value_value(v)))
            except Exception as e:
                print(key, "EXC", type(e).__name__, e)
        break
