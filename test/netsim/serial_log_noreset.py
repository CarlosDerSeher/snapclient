#!/usr/bin/env python3
"""Like serial_log.py, but attaching doesn't reset the board.

usage: serial_log_noreset.py PORT LOG
Linux raises DTR and RTS together when the port opens; with both up the usual
two-transistor auto-reset circuit leaves EN alone. serial_log.py then drops DTR
first, so for a moment RTS is up alone, which pulls EN low and resets the board.
Here RTS goes down first, then DTR. Works on the CH340 (Louder Esparagus) and the
ESP32-S3 USB-Serial/JTAG. On the CP2104 of the ADAU1961 board it left the board in
download mode ("waiting for download"); use serial_log.py there. Needs pyserial.
Stop it with Ctrl-C or kill.
"""
import sys
import time

import serial

s = serial.Serial()
s.port = sys.argv[1]
s.baudrate = 115200
s.dtr = True
s.rts = True
s.timeout = 1
s.open()
s.rts = False
s.dtr = False
with open(sys.argv[2], 'a') as f:
    while True:
        line = s.readline()
        if line:
            f.write(time.strftime('%H:%M:%S ') + line.decode(errors='replace').rstrip() + '\n')
            f.flush()
