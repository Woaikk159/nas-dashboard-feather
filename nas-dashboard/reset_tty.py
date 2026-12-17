#!/usr/bin/env python3
"""Restore tty1 console state after the dashboard stops (show cursor, KD_TEXT)."""
import fcntl
import os

fd = os.open("/dev/tty1", os.O_RDWR | os.O_NOCTTY)
try:
    os.write(fd, b"\x1b[?25h")
    try:
        fcntl.ioctl(fd, 0x4B3A, 0)
    except OSError:
        pass
finally:
    os.close(fd)
