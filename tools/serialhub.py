#!/usr/bin/env python3
"""Owns the ESP32 serial port. Logs everything to a file; commands are read from a FIFO.
usage: serialhub.py LOG FIFO [--reset]   then:  echo "pin 123456" > FIFO"""
import serial, sys, os, time, threading, select
log, fifo = sys.argv[1], sys.argv[2]
s = serial.Serial('/dev/ttyUSB0', 460800, timeout=0.2)
if '--reset' in sys.argv:
    s.dtr = False; s.rts = True; time.sleep(.1); s.rts = False
if not os.path.exists(fifo): os.mkfifo(fifo)
def writer():
    while True:
        with open(fifo) as f:
            for line in f:
                s.write(line.strip().encode() + b'\n')
threading.Thread(target=writer, daemon=True).start()
def send_time():
    time.sleep(2.5)
    off = -time.timezone if not time.localtime().tm_isdst else -time.altzone
    s.write(('time %d %d\n' % (time.time(), off)).encode())
threading.Thread(target=send_time, daemon=True).start()
with open(log, 'ab', buffering=0) as lf:
    while True:
        d = s.readline()
        if d: lf.write(d.replace(b'\r', b''))
