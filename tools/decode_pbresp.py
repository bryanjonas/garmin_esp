#!/usr/bin/env python3
"""Decode a PBTEST_RESPONSE hex (Smart{http_service{web_response}}) using the C Garmin-JSON decoder. usage: decode_pbresp.py HEX"""
import sys, subprocess
def fields(b):
    i=0
    while i<len(b):
        t=0;s=0
        while True:
            c=b[i];i+=1;t|=(c&0x7f)<<s;s+=7
            if not c&0x80:break
        f,w=t>>3,t&7
        if w==0:
            v=0;s=0
            while True:
                c=b[i];i+=1;v|=(c&0x7f)<<s;s+=7
                if not c&0x80:break
            yield f,v
        elif w==2:
            l=0;s=0
            while True:
                c=b[i];i+=1;l|=(c&0x7f)<<s;s+=7
                if not c&0x80:break
            yield f,b[i:i+l];i+=l
        else: raise SystemExit('bad wire type')
def gj(b): return subprocess.run(['/tmp/test_gjson','dec',b.hex()],capture_output=True,text=True).stdout.strip()
smart=bytes.fromhex(sys.argv[1])
for f,v in fields(smart):
    if f!=2: continue
    for f2,v2 in fields(v):
        names={2:'webResponse',6:'rawResponse'}
        print(names.get(f2,f2))
        for f3,v3 in fields(v2):
            if f2==2 and f3==1: print('  status      =',v3,'(100=OK)')
            elif f2==2 and f3==2: print('  httpStatus  =',v3)
            elif f2==2 and f3==3: print('  body        =',gj(v3))
            elif f2==2 and f3==4: print('  headers     =',gj(v3)[:300],'...')
            elif f2==2 and f3==5: print('  size        =',v3)
            else: print('  field',f3,v3 if isinstance(v3,int) else v3[:80])
