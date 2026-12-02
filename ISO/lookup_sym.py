"""查 RVA 最近公共符号: python3 lookup_sym.py <symfile> <rva_hex>..."""
import bisect, sys

syms = []
for ln in open(sys.argv[1]):
    p = ln.split()
    if len(p) >= 2:
        try:
            syms.append((int(p[0], 16), p[1]))
        except ValueError:
            pass
syms.sort()
addrs = [s[0] for s in syms]
for a in sys.argv[2:]:
    rva = int(a, 16)
    i = bisect.bisect_right(addrs, rva) - 1
    if i >= 0:
        print("%s -> %s+0x%x" % (a, syms[i][1], rva - syms[i][0]))
    else:
        print("%s -> ?" % a)
