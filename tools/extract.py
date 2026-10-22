#!/usr/bin/env python3
"""Reassemble files dumped by the firmware (FILEBEGIN / FB64 / FILEEND) from a serial log and validate FIT."""
import sys, base64, os, struct
T=[0x0000,0xCC01,0xD801,0x1400,0xF001,0x3C00,0x2800,0xE401,0xA001,0x6C00,0x7800,0xB401,0x5000,0x9C01,0x8801,0x4400]
def crc(d,c=0):
    for b in d:
        c=(((c>>4)&4095)^T[c&15])^T[b&15]; c=(((c>>4)&4095)^T[c&15])^T[(b>>4)&15]
    return c
log, out = sys.argv[1], sys.argv[2]; os.makedirs(out, exist_ok=True)
cur=None; ok=bad=0
for raw in open(log,'rb'):
    line=raw.decode('ascii','ignore').strip()
    if line.startswith('FILEBEGIN '):
        _,name,size=line.split(); cur=[name,int(size),bytearray(),True]
    elif line.startswith('FB64 ') and cur:
        try: cur[2]+=base64.b64decode(line[5:],validate=True)
        except Exception: cur[3]=False
    elif line.startswith('FILEEND ') and cur:
        name,size,data,clean=cur; cur=None
        res=[]
        if not clean or len(data)!=size: res.append(f'size/transfer mismatch {len(data)}/{size}')
        else:
            if data[8:12]!=b'.FIT': res.append('no .FIT signature')
            else:
                hs=data[0]
                if hs>=14 and crc(data[:12])!=struct.unpack('<H',data[12:14])[0]: res.append('header crc bad')
                if crc(data)!=0: res.append('file crc bad')
                dsz=struct.unpack('<I',data[4:8])[0]
                if hs+dsz+2!=len(data): res.append(f'data_size {dsz} inconsistent with len {len(data)}')
        if res: bad+=1; print('BAD ',name,res)
        else:
            ok+=1; open(os.path.join(out,name),'wb').write(data); print('OK  ',name,len(data),'bytes, FIT valid')
print(f'{ok} ok, {bad} bad')
