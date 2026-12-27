#!/usr/bin/env python3
"""Android's logcat out of a RAM dump (tools/dm2q-ctl.py --ram-dump), in time order, without adb.

    python3 tools/m52/ram-logcat.py DUMP OUTPUT [FIRST_MIB LAST_MIB]

The range splits the work between processes. Only what the log buffers still hold is there.
"""
import re, struct, sys
f=open(sys.argv[1],'rb'); f.seek(0,2); size=f.tell(); lo=int(sys.argv[3])<<20 if len(sys.argv)>3 else 0; hi=min(size,int(sys.argv[4])<<20) if len(sys.argv)>4 else size
r=re.compile(rb'[\x02-\x07]([A-Za-z][\x20-\x7e]{1,48})\x00([\x20-\x7e\t\n]{3,1500})[\x00\n]'); C=1<<24; out=[]; seen=set(); o=lo
while o<hi:
    f.seek(o); b=f.read(min(C+4096,size-o)); o+=C
    if not any(b[:C:4093]): 
        if not any(b): continue
    for x in r.finditer(b,0,min(len(b),C+2048)):
        s=x.start(); h=b[max(0,s-34):s]
        if len(h)<34: continue
        uid,pid,tid,seq,sec,ns,ln=struct.unpack('<IiiQIIH',h[-30:])
        ok=0<pid<40000 and 0<tid<40000 and uid<200000 and ns<10**9 and abs(ln-(x.end()-s))<4
        if not ok: continue
        k=(seq,tid,x.group(1))
        if k in seen: continue
        seen.add(k); out.append((sec,ns,pid,tid,'?VDIWEF'[b[s]-1] if b[s]<8 else '?',x.group(1).decode('latin1'),x.group(2).decode('latin1').replace('\n',' / ')))
out.sort()
with open(sys.argv[2],'w',encoding='utf-8') as g:
    for t in out: g.write(f'{t[0]}.{t[1]//1000000:03d} {t[2]:5d} {t[3]:5d} {t[4]} {t[5]}: {t[6]}\n')
print(len(out),'entries')
