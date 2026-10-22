#!/usr/bin/env python3
"""Pull files from the ESP over the serialhub FIFO with per-chunk CRC + retry, validate FIT.
usage: fetch.py LOG FIFO OUTDIR [name ...]   (no names = everything from 'ls')"""
import sys, os, time, base64, struct, re
T=[0x0000,0xCC01,0xD801,0x1400,0xF001,0x3C00,0x2800,0xE401,0xA001,0x6C00,0x7800,0xB401,0x5000,0x9C01,0x8801,0x4400]
def crc(d,c=0):
    for b in d:
        c=(((c>>4)&4095)^T[c&15])^T[b&15]; c=(((c>>4)&4095)^T[c&15])^T[(b>>4)&15]
    return c
log, fifo, out = sys.argv[1:4]; names = sys.argv[4:]
os.makedirs(out, exist_ok=True)
def send(cmd):
    with open(fifo,'w') as f: f.write(cmd+'\n')
def wait(pattern, mark, timeout=4.0):
    rx = re.compile(pattern); t=time.time()
    while time.time()-t < timeout:
        with open(log,'rb') as f:
            f.seek(mark); data=f.read().decode('ascii','ignore')
        for line in data.split('\n'):
            m = rx.search(line.strip())
            if m: return m
        time.sleep(0.05)
    return None
def fsize(): return os.path.getsize(log)
if not names:
    mark=fsize(); send('ls')
    if not wait(r'^LS_DONE',mark,8): sys.exit('ls timed out')
    with open(log,'rb') as f: f.seek(mark); data=f.read().decode('ascii','ignore')
    sizes={m.group(1):int(m.group(2)) for m in re.finditer(r'^FILE (\S+) (\d+)',data,re.M)}
else:
    sizes={}
    for n in names:
        mark=fsize(); send('ls'); wait(r'^LS_DONE',mark,8)
        with open(log,'rb') as f: f.seek(mark); data=f.read().decode('ascii','ignore')
        m=re.search(r'^FILE '+re.escape(n)+r' (\d+)',data,re.M); sizes[n]=int(m.group(1)) if m else 0
ok=bad=0
for name,size in sizes.items():
    buf=bytearray(); off=0; fail=False; retries=0
    while off<size:
        ln=min(192,size-off); mark=fsize(); send(f'get {name} {off} {ln}')
        m=wait(r'^FDATA '+re.escape(name)+r' (\d+) (\d+) ([0-9a-f]{4}) ([A-Za-z0-9+/=]*)$',mark,3)
        good=False
        if m and int(m.group(1))==off:
            try:
                d=base64.b64decode(m.group(4),validate=True)
                good = len(d)==int(m.group(2))==ln and crc(d)==int(m.group(3),16)
            except Exception: pass
        if good: buf+=d; off+=ln; retries=0
        else:
            retries+=1
            if retries>8: fail=True; break
    if fail: print('BAD ',name,'transfer failed at',off); bad+=1; continue
    data=bytes(buf); res=[]
    if data[8:12]!=b'.FIT': res.append('no .FIT signature')
    else:
        hs=data[0]
        if hs>=14 and crc(data[:12])!=struct.unpack('<H',data[12:14])[0]: res.append('header crc bad')
        if crc(data)!=0: res.append('file crc bad')
        if hs+struct.unpack('<I',data[4:8])[0]+2!=len(data): res.append('data_size inconsistent')
    if res: print('BAD ',name,res); bad+=1
    else: open(os.path.join(out,name),'wb').write(data); print('OK  ',name,len(data),'bytes, FIT valid'); ok+=1
print(f'{ok} ok, {bad} bad')
