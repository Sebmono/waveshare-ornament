#!/usr/bin/env python3
"""Print what the board writes to its USB serial port for a few seconds, then exit.

Usage: serial_tail.py [port] [seconds] [--send "command" ...]

Each --send line is typed into the board's console before listening. Uses only the standard
library, and does not touch DTR/RTS, so it does not reset the board.
"""
import os
import select
import sys
import termios
import time

args = sys.argv[1:]
sends = []
while "--send" in args:
    i = args.index("--send")
    sends.append(args[i + 1])
    del args[i:i + 2]
port = args[0] if len(args) > 0 else "/dev/cu.usbmodem2101"
seconds = float(args[1]) if len(args) > 1 else 6.0

fd = os.open(port, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
attrs = termios.tcgetattr(fd)
attrs[0] = 0  # iflag: raw input
attrs[1] = 0  # oflag
attrs[3] = 0  # lflag: no echo, no canonical mode
attrs[2] |= termios.CLOCAL | termios.CREAD
attrs[2] &= ~termios.HUPCL
termios.tcsetattr(fd, termios.TCSANOW, attrs)


def listen(duration):
    deadline = time.time() + duration
    while time.time() < deadline:
        ready, _, _ = select.select([fd], [], [], 0.2)
        if ready:
            try:
                data = os.read(fd, 4096)
            except BlockingIOError:
                continue
            if data:
                sys.stdout.write(data.decode("utf-8", "replace"))
                sys.stdout.flush()


for command in sends:
    os.write(fd, (command + "\n").encode())
    listen(1.0)
listen(seconds)
os.close(fd)
