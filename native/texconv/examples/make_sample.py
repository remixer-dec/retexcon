#!/usr/bin/env python3
"""Generate deterministic RGB24/BGR DDS with a padded top-level row pitch."""
from pathlib import Path
import struct
w,h=121,119
pitch=w*3+3
p=bytearray(128)
p[:4]=b'DDS '
struct.pack_into('<I',p,4,124)
struct.pack_into('<IIIIII',p,8,0x100f,h,w,pitch,0,1)
struct.pack_into('<I',p,76,32)
struct.pack_into('<I',p,80,0x40)
struct.pack_into('<I',p,88,24)
struct.pack_into('<IIII',p,92,0xff0000,0xff00,0xff,0)
struct.pack_into('<I',p,108,0x1000)
with (Path(__file__).parent/'sample_rgb24.dds').open('wb') as f:
    f.write(p)
    for y in range(h):
        for x in range(w):
            r=(x*23+y*3)%256;g=(x*9+y*13)%256;b=(x*5+y*17)%256
            f.write(bytes((b,g,r)))
        f.write(b'\x00'*(pitch-3*w))
print(f'Wrote {w}×{h} padded BGR DDS')
