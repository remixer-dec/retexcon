#!/usr/bin/env python3
"""No third-party dependencies; independently constructs DDS and parses ASTC/KTX outputs."""
import itertools
import os
import pathlib
import random
import struct
import subprocess
import sys
import tempfile

EXE = sys.argv[1]

def make_dds(w,h,codec='RGB',pitch_pad=0,mips=1,bgr=True,blocksolid=False):
    flags=0x1007 | (0x20000 if mips>1 else 0)
    raw=codec in ('RGB','RGBA32','RGBX32')
    bpp=3 if codec=='RGB' else 4
    pf=0x4 if not raw else (0x41 if codec=='RGBA32' else 0x40)
    pf_bytes={'BC1':b'DXT1','BC2':b'DXT3','BC3':b'DXT5'}.get(codec,b'\0'*4)
    head=bytearray(128)
    head[:4]=b'DDS '
    struct.pack_into('<I',head,4,124)
    struct.pack_into('<IIIIII',head,8,flags|(0x8 if raw and pitch_pad else 0),h,w,w*bpp+pitch_pad if raw else 0,0,mips)
    struct.pack_into('<I',head,76,32)
    struct.pack_into('<I',head,80,pf)
    head[84:88]=pf_bytes
    struct.pack_into('<I',head,88,bpp*8 if raw else 0)
    if raw:
        masks=[0xff0000,0xff00,0xff] if bgr else [0xff,0xff00,0xff0000]
        struct.pack_into('<IIII',head,92,*masks,0xff000000 if codec=='RGBA32' else 0)
    struct.pack_into('<I',head,108,0x1000 | (0x400000 if mips>1 else 0))
    payload=b'';expected_alpha=[]
    for lev in range(mips):
        width=max(1,w>>lev);height=max(1,h>>lev)
        if raw:
            pitch=width*bpp+(pitch_pad if lev==0 else 0)
            for y in range(height):
                for x in range(width):
                    if blocksolid:
                        r=((x//4)*23)%256;g=((y//4)*29)%256;b=(((x//4)+(y//4))*37)%256
                    else:
                        r=(x*23+y*3+lev*19)%256;g=(x*9+y*13+lev*7)%256;b=(x*5+y*17)%256
                    color=[b,g,r] if bgr else [r,g,b]
                    alpha=(x*11+y*29+lev*7)%256 if codec=='RGBA32' else 255
                    payload+=bytes(color+([alpha] if bpp==4 else []));expected_alpha.append(alpha)
                payload+=b'\x7f'*(pitch-width*bpp)
        else:
            nx=(width+3)//4;ny=(height+3)//4
            for by in range(ny):
                for bx in range(nx):
                    colors=struct.pack('<HHI',0xf800,0x07e0,0xe4e4e4e4)
                    if codec=='BC1':
                        # Alternates a three-color block with fully transparent selector #3.
                        block=struct.pack('<HHI',0x07e0,0xf800,0xffffffff) if (bx+by)%2==0 else colors
                        payload+=block
                    elif codec=='BC2':
                        alpha=sum((i&15)<<(4*i) for i in range(16)).to_bytes(8,'little')
                        payload+=alpha+colors
                    else:
                        if (bx+by)%2==0: a0,a1=255,0
                        else: a0,a1=0,255
                        packed=sum((i%8)<<(3*i) for i in range(16)).to_bytes(6,'little')
                        payload+=bytes([a0,a1])+packed+colors
    return bytes(head)+payload

def full_levels(levels):
    levels=list(levels)
    while levels[-1]!=(1,1):
        w,h=levels[-1]
        levels.append((max(1,w//2),max(1,h//2)))
    return levels

def astc_name(files,block=4,level=0):
    prefix=f'texture.m{level:02}.' if 'texture.m00.astc4x4.astc' in files else 'texture.'
    return prefix+f'astc{block}x{block}.astc'

def run(data,args=(),expect_success=True,preexisting=None):
    with tempfile.TemporaryDirectory() as temp:
        d=pathlib.Path(temp);source=d/'texture.dds';source.write_bytes(data)
        out=d/'out';out.mkdir()
        if preexisting:
            for name in preexisting:(out/name).write_bytes(b'preserve')
        proc=subprocess.run([EXE,str(source),'--out-dir',str(out),'--threads','2',
                            '--memory-mib','512',*args],capture_output=True,text=True)
        if expect_success:
            assert proc.returncode==0, (args,proc.stderr)
            files=list(out.iterdir())
            actual={p.name:p.read_bytes() for p in files}
            mips=struct.unpack_from('<I',data,28)[0] if len(data)>=32 else 1
            selected_all=('--mips' not in args or args[args.index('--mips')+1]=='all')
            top_w=struct.unpack_from('<I',data,16)[0];top_h=struct.unpack_from('<I',data,12)[0]
            count=len(full_levels([(top_w,top_h)])) if selected_all else 1
            assert len(files)==4*count+2,(len(files),files)
            return actual
        assert proc.returncode!=0,(args,proc.stdout,proc.stderr)
        if preexisting:
            for name in preexisting:assert (out/name).read_bytes()==b'preserve'
        assert not list(out.glob('*.tmp.*')),(args,list(out.iterdir()))
        return proc.stderr

def verify(files,levels,complete=True):
    if complete:levels=full_levels(levels)
    for lev,(w,h) in enumerate(levels):
        prefix='texture'+(f'.m{lev:02}' if len(levels)>1 else '')+'.'
        for block in [4,6,8,10]:
            payload=files[prefix+f'astc{block}x{block}.astc']
            assert payload[:4]==bytes.fromhex('13aba15c')
            assert payload[4:7]==bytes([block,block,1])
            assert int.from_bytes(payload[7:10],'little')==w
            assert int.from_bytes(payload[10:13],'little')==h
            assert int.from_bytes(payload[13:16],'little')==1
            assert len(payload)==16+((w+block-1)//block)*((h+block-1)//block)*16
    for fmt,gl,base in [('etc1',0x8d64,0x1907),('etc2a1',0x9276,0x1908)]:
        ktx=files[f'texture.{fmt}.ktx']
        assert ktx[:12]==b'\xabKTX 11\xbb\r\n\x1a\n'
        assert struct.unpack_from('<13I',ktx,12)==(
            0x04030201,0,1,0,gl,base,levels[0][0],levels[0][1],0,0,1,len(levels),28)
        assert struct.unpack_from('<I',ktx,64)[0]==23
        assert ktx[68:83]==b'KTXorientation\x00'
        assert ktx[83:91]==b'S=r,T=d\0'
        offset=92
        for w,h in levels:
            size=struct.unpack_from('<I',ktx,offset)[0]
            assert size==((w+3)//4)*((h+3)//4)*8
            offset+=4+size
            offset=(offset+3)&~3
        assert offset==len(ktx), (offset,len(ktx))

def check_bc2_bc3_mask(files,w,h,codec):
    image=files['texture.etc2a1.ktx'][96:]
    nx=(w+3)//4
    for y in range(h):
        for x in range(w):
            bx=x//4;by=y//4;block=image[8*(by*nx+bx):8*(by*nx+bx+1)]
            opaque=(block[3]>>1)&1
            indices=int.from_bytes(block[4:8],'big')
            b=(x%4)*4+y%4
            idx=((indices>>b)&1)|(((indices>>(16+b))&1)<<1)
            a=255 if opaque or idx!=2 else 0
            i=(y%4)*4+x%4
            if codec=='BC2':orig=(i&15)*17
            elif (bx+by)%2==0:
                pal=[255,0,218,182,145,109,72,36];orig=pal[i%8]
            else:pal=[0,255,51,102,153,204,0,255];orig=pal[i%8]
            assert a==(255 if orig>=128 else 0),(codec,x,y,orig,a,idx)

def decode_etc_independent(block, punchthrough):
    """Reference-style decoder independent of the C++ search/fitting path."""
    diff=punchthrough or bool(block[3]&2)
    q=[]
    for v in block[:3]:
        if diff:
            a=v>>3;d=(v&7);d=d-8 if d>3 else d
            assert 0<=a+d<=31
            q.append(((a<<3)|(a>>2),((a+d)<<3)|((a+d)>>2)))
        else:
            a=v>>4;b=v&15;q.append(((a<<4)|a,(b<<4)|b))
    modifiers=((2,8,-2,-8),(5,17,-5,-17),(9,29,-9,-29),(13,42,-13,-42),
               (18,60,-18,-60),(24,80,-24,-80),(33,106,-33,-106),(47,183,-47,-183))
    transparent_modifiers=((0,8,0,-8),(0,17,0,-17),(0,29,0,-29),(0,42,0,-42),
                           (0,60,0,-60),(0,80,0,-80),(0,106,0,-106),(0,183,0,-183))
    nonopaque=punchthrough and not bool(block[3]&2)
    mods=transparent_modifiers if nonopaque else modifiers
    flip=block[3]&1;tables=((block[3]>>5)&7,(block[3]>>2)&7)
    bits=int.from_bytes(block[4:8],'big')
    out=[]
    for y in range(4):
        for x in range(4):
            b=x*4+y
            idx=((bits>>b)&1)|(((bits>>(16+b))&1)<<1)
            if nonopaque and idx==2:
                out.append((0,0,0,0));continue
            sub=(y>=2) if flip else (x>=2)
            m=mods[tables[sub]][idx]
            out.append(tuple(max(0,min(255,ch[sub]+m)) for ch in q)+(255,))
    return out

def main():
    # Edge sizes, non-square multi-tile, both RGB mask orders and padded pitch.
    for w,h in [(1,1),(3,5),(120,120),(121,119),(240,73)]:
        files=run(make_dds(w,h,pitch_pad=5))
        verify(files,[(w,h)])
        files=run(make_dds(w,h,bgr=False))
        verify(files,[(w,h)])
    multi=run(make_dds(9,7,mips=4)) # --mips all is the default
    verify(multi,[(9,7),(4,3),(2,1),(1,1)])
    for codec in ('RGBA32','RGBX32'):
        for bgr in (True,False):
            files=run(make_dds(19,9,codec=codec,pitch_pad=4,bgr=bgr))
            verify(files,[(19,9)])
        files=run(make_dds(9,7,codec=codec,mips=4))
        verify(files,[(9,7),(4,3),(2,1),(1,1)])
    for codec in ('BC1','BC2','BC3'):
        data=make_dds(17,9,codec=codec)
        files=run(data);verify(files,[(17,9)])
        if codec!='BC1':check_bc2_bc3_mask(files,17,9,codec)
    # Independently decode every ETC block on a block-solid two-dimensional
    # pattern crossing both a horizontal and vertical 120-pixel tile boundary.
    w,h=241,121
    solid=run(make_dds(w,h,bgr=True,blocksolid=True))
    verify(solid,[(w,h)])
    for fmt in ('etc1','etc2a1'):
        raw=solid[f'texture.{fmt}.ktx'][96:]
        blocks_x=(w+3)//4
        for y in range(h):
            for x in range(w):
                pos=(y//4*blocks_x+x//4)*8
                pix=decode_etc_independent(raw[pos:pos+8],fmt=='etc2a1')[y%4*4+x%4]
                expected=(((x//4)*23)%256,((y//4)*29)%256,(((x//4)+(y//4))*37)%256)
                assert all(abs(int(pix[i])-int(expected[i]))<=25 for i in range(3)),(fmt,x,y,pix,expected)
                assert pix[3]==255
    # Native fitted ASTC uses 4x4-grid CEM8/CEM12, never void-extent on patterned input.
    astc=solid[astc_name(solid)]
    assert astc[16:18]!=b'\xfc\xfd', 'native ASTC must preserve image detail'
    for preset in ('balanced','best'):
        candidate=run(make_dds(9,7,codec='BC3'),('--quality',preset))
        check_bc2_bc3_mask(candidate,9,7,'BC3')
    # Verify mask positions are not accidentally exchanged in raw RGB and BGR.
    for bgr in (True,False):
        data=bytearray(make_dds(4,4,bgr=bgr))
        for y in range(4):
            for x in range(4):
                data[128+3*(y*4+x):131+3*(y*4+x)]=bytes([3,17,221] if bgr else [221,17,3])
        channels=run(bytes(data))
        astc=channels[astc_name(channels)]
        assert astc[16:18]!=b'\xfc\xfd', 'native ASTC must preserve image detail'
    # RGB24 without DDSD_PITCH may still have DWORD-aligned rows. Verify the
    # physical padding is not interpreted as the first pixels of later rows.
    d=bytearray(make_dds(254,3,codec='RGB',pitch_pad=2,blocksolid=True))
    flags=struct.unpack_from('<I',d,8)[0]
    struct.pack_into('<I',d,8,flags&~0x8)
    inferred=run(bytes(d))
    raw=inferred['texture.etc1.ktx'][96:]
    bxcount=(254+3)//4
    for x,y in [(0,0),(16,0),(64,1),(128,2),(252,2)]:
        bc=raw[((y//4)*bxcount+x//4)*8:((y//4)*bxcount+x//4+1)*8]
        pix=decode_etc_independent(bc,False)[(y%4)*4+x%4]
        exp=((x//4*23)%256,0,(x//4*37)%256)
        assert all(abs(int(pix[i])-int(exp[i]))<=35 for i in range(3)),(x,y,pix,exp)
    # Top-only mode emits one ASTC per footprint and a single-mip KTX pair.
    top=run(make_dds(9,7,mips=3),('--mips','top'))
    verify(top,[(9,7)],complete=False)
    # Existing final outputs must survive invalid input and collision checks.
    name='texture.m00.astc4x4.astc'
    run(make_dds(3,5)[:-1],expect_success=False,preexisting=[name])
    run(make_dds(3,5),expect_success=False,preexisting=[name])
    success=run(make_dds(3,5),args=('--force',),preexisting=[name]);verify(success,[(3,5)])
    assert 'truncated' in run(make_dds(3,5)[:-1],expect_success=False)
    dx10=bytearray(make_dds(3,5));struct.pack_into('<I',dx10,80,4);dx10[84:88]=b'DX10'
    assert 'DX10' in run(bytes(dx10),expect_success=False)
    assert 'magic' in run(b'junk',expect_success=False)
    # For each encoding, tile order must be independent of worker allocation.
    data=make_dds(121,119,pitch_pad=3)
    with tempfile.TemporaryDirectory() as d:
        p=pathlib.Path(d);src=p/'determinism.dds';src.write_bytes(data)
        for n in (1,2):
            dest=p/f't{n}';dest.mkdir()
            result=subprocess.run([EXE,str(src),'--out-dir',str(dest),'--threads',str(n),
                                   '--memory-mib','512'],capture_output=True,text=True)
            assert result.returncode==0,result.stderr
        for p1 in (p/'t1').iterdir():assert p1.read_bytes()==(p/'t2'/p1.name).read_bytes()
    # Explicit disguised ASTC: constant void-extent blocks can be handled without Arm.
    w,h=8,8;disguised=bytearray(make_dds(w,h,codec='BC3')[:128])
    disguised+=4*(bytes.fromhex('fcfdffffffffffff')+b'\x10\x10'*4)
    files=run(bytes(disguised),('--input-codec','astc-4x4','--flip-source-block-rows'))
    verify(files,[(8,8)])
    # Soft strict path: single-footprint ASTC request must emit a well-formed
    # file through the strict policy (direct-or-full per block) without changing
    # the output layout. BC1 cutout/three-colour blocks fall back as usual.
    for policy in ('direct','strict'):
        with tempfile.TemporaryDirectory() as temp:
            d=pathlib.Path(temp);source=d/'strict.dds';source.write_bytes(make_dds(17,9,codec='BC1'))
            dest=d/'out';dest.mkdir()
            proc=subprocess.run([EXE,str(source),'--out-dir',str(dest),'--threads','1','--mips','top',
                                 '--targets','astc4x4','--mode','soft','--soft-policy',policy],
                                capture_output=True,text=True)
            assert proc.returncode==0,(policy,proc.stderr)
            payload=(dest/'strict.astc4x4.astc').read_bytes()
            assert payload[:4]==bytes.fromhex('13aba15c'),policy
            assert len(payload)==16+((17+3)//4)*((9+3)//4)*16,policy
    # Transcode path: the optional search-free lossy mode must emit the same
    # layout as the other modes and handle generated mips (no compressed source)
    # without the full encoder. BC1 cutout and BC3 alpha blocks drive the derived
    # pack, so a mixed BC3 source is the useful case.
    with tempfile.TemporaryDirectory() as temp:
        d=pathlib.Path(temp);source=d/'transcode.dds';source.write_bytes(make_dds(17,9,codec='BC3'))
        for mips,count in (('top',1),('all',5)):
            dest=d/f'out_{mips}';dest.mkdir()
            proc=subprocess.run([EXE,str(source),'--out-dir',str(dest),'--threads','1','--mips',mips,
                                 '--targets','astc4x4','--mode','transcode'],
                                capture_output=True,text=True)
            assert proc.returncode==0,(mips,proc.stderr)
            payload=(dest/('transcode.astc4x4.astc' if mips=='top' else 'transcode.m00.astc4x4.astc')).read_bytes()
            assert payload[:4]==bytes.fromhex('13aba15c'),mips
            assert len(payload)==16+((17+3)//4)*((9+3)//4)*16,mips
    # Phase 0 per-block CSV. Only compiled into a RETEXCON_DIAGNOSTICS build; a
    # release build must refuse --diagnostics rather than silently ignore it.
    diag_header=('asset,mip,bx,by,source_codec,path,astc_mode,rgb_sse,alpha_sse,'
                 'coverage_mismatch,full_rgb_sse,full_alpha_sse,elapsed_ns,fallback_reason')
    with tempfile.TemporaryDirectory() as temp:
        d=pathlib.Path(temp);source=d/'diag.dds';source.write_bytes(make_dds(9,7,codec='BC3'))
        dest=d/'out';dest.mkdir();csv=d/'diag.csv'
        proc=subprocess.run([EXE,str(source),'--out-dir',str(dest),'--threads','2','--mips','top',
                             '--targets','astc4x4','--mode','soft','--diagnostics',str(csv)],
                            capture_output=True,text=True)
        if os.getenv('RETEXCON_DIAGNOSTICS'):
            assert proc.returncode==0,proc.stderr
            lines=csv.read_text().splitlines()
            assert lines[0]==diag_header,lines[0]
            assert len(lines)==1+((9+3)//4)*((7+3)//4),(len(lines),lines)
            for row in lines[1:]:
                cols=row.split(',')
                assert len(cols)==14,(row,)
                assert cols[4]=='BC3' and cols[5] in ('direct','fallback','strict-full'),row
                assert cols[13] in ('none','edge','three_color','alpha_binary','alpha_multilevel'),row
        else:
            assert proc.returncode!=0,proc.stderr
            assert 'RETEXCON_DIAGNOSTICS' in proc.stderr,proc.stderr
            assert not csv.exists()
    if os.getenv('RETEXCON_SLOW_TESTS'):
        w=h=512;disguised=bytearray(make_dds(w,h,codec='BC3')[:128])
        disguised+=((w+3)//4)*((h+3)//4)*(bytes.fromhex('fcfdffffffffffff')+b'\x77\x77'*4)
        large=run(bytes(disguised),('--input-codec','astc-4x4','--flip-source-block-rows'))
        verify(large,[(w,h)])
    print('integration tests passed: six formats, unified KTX mips, RGBA32, BC alpha, staging, determinism')

if __name__=='__main__':main()
