#!/usr/bin/env python3
"""Build /system/pinyin.dat: pinyin syllable -> up to nine characters,
ordered by Chinese word frequency so the first candidate is the common one."""
import struct, os
from pypinyin import lazy_pinyin
from wordfreq import zipf_frequency

def gb_chars():
    out = []
    for hi in range(0xB0, 0xF8):
        for lo in range(0xA1, 0xFF):
            try:
                ch = bytes((hi, lo)).decode('gb2312')
            except UnicodeDecodeError:
                continue
            if len(ch) == 1 and '\u4e00' <= ch <= '\u9fff':
                out.append(ch)
    return out

chars = gb_chars()
groups = {}
for ch in chars:
    try:
        py = lazy_pinyin(ch)[0]
    except Exception:
        continue
    if not py.isascii() or not py.isalpha():
        continue
    groups.setdefault(py.lower(), []).append(ch)

for k in groups:
    groups[k].sort(key=lambda c: -zipf_frequency(c, 'zh'))

syls = sorted(groups)
rows = []
nch = 0
for s in syls:
    c = [ch for ch in groups[s][:9]]
    rows.append((s, nch, len(c)))
    nch += len(c)

out = bytearray()
out += b'PYI1'
out += struct.pack('<HH', len(rows), nch)
for s, start, cnt in rows:
    py = s.encode()[:8]
    out += py + b'\0' * (9 - len(py))
    out += bytes([cnt]) + struct.pack('<H', start)
allc = [ord(ch) for s in syls for ch in groups[s][:9]]
out += struct.pack('<%dH' % len(allc), *allc)

path = os.path.join(os.path.dirname(__file__), 'rootfs', 'system', 'pinyin.dat')
open(path, 'wb').write(out)
print('syllables=%d chars=%d bytes=%d' % (len(rows), nch, len(out)))
for probe in ('ni', 'hao', 'wo', 'shi', 'zhong', 'guo', 'wen', 'zi'):
    print(probe, ''.join(groups.get(probe, [])[:9]))
