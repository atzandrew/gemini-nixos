#!/usr/bin/env python3
# vibe-test.py — play one FF_RUMBLE effect on the Gemini PDA vibrator
# (input device "regulator-haptic"). Stdlib only (no python-evdev).
#
#   sudo python3 vibe-test.py [ms] [--raw]
#
# ms defaults to 200. Unless --raw is given, the duration is shaped the
# way the stock MediaTek driver did it (vibrator_drv.c vibrator_enable(),
# Gemini DT vib_timer = 25, vib_limit = 9):
#   vib_limit < ms < vib_timer  ->  ms = vib_timer   (10..24 ms -> 25 ms)
#   ms > 15000                  ->  ms = 15000
# The kernel (regulator-haptic / ff-memless) does not do this itself.
import fcntl, glob, os, struct, sys, time

VIB_TIMER, VIB_LIMIT, VIB_MAX = 25, 9, 15000

EV_FF = 0x15
FF_RUMBLE = 0x50
# struct ff_effect is 48 bytes on arm64 (union is 8-byte aligned at 16)
EVIOCSFF = 0x40304580   # _IOW('E', 0x80, struct ff_effect)
EVIOCRMFF = 0x40044581  # _IOW('E', 0x81, int)


def find_dev():
    for p in sorted(glob.glob('/sys/class/input/event*/device/name')):
        with open(p) as f:
            if f.read().strip() == 'regulator-haptic':
                return '/dev/input/' + p.split('/')[4]
    sys.exit('no "regulator-haptic" input device (module/driver not loaded?)')


def shape(ms):
    if VIB_LIMIT < ms < VIB_TIMER:
        ms = VIB_TIMER
    return min(ms, VIB_MAX)


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    raw = '--raw' in sys.argv
    ms = int(args[0]) if args else 200
    if ms <= 0:
        sys.exit('ms must be > 0 (0 would mean "forever" to ff-memless)')
    play_ms = ms if raw else shape(ms)
    play_ms = min(play_ms, 0xffff)
    dev = find_dev()
    print(f'{dev}: requested {ms} ms -> playing {play_ms} ms'
          f'{" (raw)" if raw else " (stock shaping)"}')

    head = struct.pack('<HhHHHHH', FF_RUMBLE, -1, 0, 0, 0, play_ms, 0)
    effect = bytearray(head + b'\0\0' + struct.pack('<HH', 0xffff, 0)
                       + bytes(48 - 20))
    assert len(effect) == 48
    fd = os.open(dev, os.O_RDWR)
    try:
        fcntl.ioctl(fd, EVIOCSFF, effect, True)
        eid = struct.unpack_from('<h', effect, 2)[0]
        # struct input_event (64-bit): timeval 16 bytes, type, code, value
        os.write(fd, struct.pack('<qqHHi', 0, 0, EV_FF, eid, 1))
        time.sleep(play_ms / 1000.0 + 0.1)
        fcntl.ioctl(fd, EVIOCRMFF, eid)
    finally:
        os.close(fd)  # close() also forces the motor off (driver .close)


if __name__ == '__main__':
    main()
