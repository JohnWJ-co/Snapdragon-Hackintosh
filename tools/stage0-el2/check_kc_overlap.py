#!/usr/bin/env python3
"""Check that no two members of a kernel collection share addresses. Exits 1 if any do."""
import struct,sys
total=0
def segs(d,o):
    n=struct.unpack_from('<I',d,o+16)[0]; q=o+32; S=[];M=[]
    for _ in range(n):
        c,s=struct.unpack_from('<II',d,q)
        if c==0x19:
            nm=d[q+8:q+24].split(b'\0')[0].decode(); va,vs,fo,fs=struct.unpack_from('<4Q',d,q+24); S.append((va,vs,fo,fs,nm))
        if c==0x80000035:
            va,fo,so=struct.unpack_from('<QQI',d,q+8); M.append((d[q+so:q+s].split(b'\0')[0].decode(),fo))
        q+=s
    return S,M
for p in sys.argv[1:]:
    d=open(p,'rb').read(); top,M=segs(d,0); R=[]
    for n,fo in M:
        for va,vs,f,fs,sn in segs(d,fo)[0]:
            if vs and sn!='__LINKEDIT': R.append((va,va+vs,n,sn,f,fs))
    R.sort(); print('==',p.split('/')[-1],'members',len(M)); k=[r for r in R if r[2]=='com.apple.kernel']
    for r in k: print('   kernel %-14s %x-%x'%(r[3],r[0],r[1]))
    bad=0; mx=None
    for r in R:
        if mx and r[0]<mx[1]:
            bad+=1; print('   overlap %s %s %x-%x <-> %s %s %x-%x'%(mx[2],mx[3],mx[0],mx[1],r[2],r[3],r[0],r[1]))
        if not mx or r[1]>mx[1]: mx=r
    # file offset vs va in the top level segment
    for r in R:
        t=next((t for t in top if t[0]<=r[0]<t[0]+t[1]),None)
        if not t: print('   outside every segment',r[2],r[3]); bad+=1
        elif r[5] and t[2]+(r[0]-t[0])!=r[4]: print('   wrong file offset',r[2],r[3],hex(r[0])); bad+=1
    print('   problems',bad); total+=bad
sys.exit(1 if total else 0)
