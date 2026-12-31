#!/usr/bin/env python3
"""console-drive.py - type at a Kovalen console in QEMU and wait for answers.

    tests/console-drive.py MONITOR-SOCKET SERIAL-LOG SCRIPT [TIMEOUT]

Kovalen's console reads the keyboard only (the serial line is output), so
keys go in through QEMU's monitor (`sendkey`) and the answers are read from
the serial log. SCRIPT has one step per line:

    expect TEXT     wait until TEXT appears in the log after the point the
                    last `expect` matched (so a prompt seen twice is waited
                    for twice), then continue after it
    menu            wait until Limine's boot menu counts down (its screen
                    is drawn with escape codes, so `expect` can't see it
                    under UEFI); the keys after it choose an entry
    type TEXT       type TEXT and Enter (TEXT may be empty)
    key NAME        press one key or chord (a QEMU sendkey name, such as
                    esc or ctrl-alt-delete)
    sleep SECONDS   wait
    screendump PATH save the screen (PPM) - for a person to look at
    serial TEXT     send TEXT and a newline to the SECOND serial port
                    (COM2), at the socket named by $SERIAL_IN: the test
                    kernel's input for the simulated EC (build/kovalen-
                    sim.iso, drivers/acpi/ec_sim_serial.c), e.g.
                    `serial battery simulate 9`
    monitor CMD     any other QEMU monitor command (device_del ID,
                    device_add ..., set_link ID on|off: hardware faults)
    wiggle S [keys] move the mouse in small random steps at irregular
                    gaps (10-60 ms) for S seconds - with `keys`, also press
                    a random letter now and then - as a person training the
                    random generator would (tests/randomness-shots.sh)
    # ...           a comment

Exit status 0 when every step is done; 1 and the step that timed out
otherwise (TIMEOUT seconds per `expect`, default 120).
"""
import os
import random
import re
import socket
import sys
import time

KEYS = {
    ' ': 'spc', '/': 'slash', '-': 'minus', '=': 'equal', '.': 'dot', ',': 'comma',
    ';': 'semicolon', "'": 'apostrophe', '_': 'shift-minus', ':': 'shift-semicolon',
    '|': 'shift-backslash', '>': 'shift-dot', '<': 'shift-comma', '&': 'shift-7',
    '*': 'shift-8', '(': 'shift-9', ')': 'shift-0', '"': 'shift-apostrophe',
    '!': 'shift-1', '@': 'shift-2', '#': 'shift-3', '$': 'shift-4', '%': 'shift-5',
    '+': 'shift-equal', '~': 'shift-grave_accent',
}


def key_of(c):
    if c in KEYS:
        return KEYS[c]
    if c.isupper():
        return 'shift-' + c.lower()
    if c.isalnum():
        return c
    raise ValueError('no key for %r' % c)


def main():
    if len(sys.argv) < 4:
        print(__doc__, file=sys.stderr)
        return 2
    sock_path, log_path, script_path = sys.argv[1:4]
    timeout = float(sys.argv[4]) if len(sys.argv) > 4 else 120.0

    monitor = None
    deadline = time.time() + 30
    while monitor is None:
        try:
            monitor = socket.socket(socket.AF_UNIX)
            monitor.connect(sock_path)
        except OSError:
            monitor = None
            if time.time() > deadline:
                print('console-drive: no QEMU monitor at %s' % sock_path)
                return 1
            time.sleep(0.5)
    monitor.settimeout(0.2)

    def drain():
        try:
            while monitor.recv(4096):
                pass
        except OSError:
            pass

    def log_text():
        try:
            with open(log_path, 'rb') as f:
                return f.read().decode('utf-8', 'replace')
        except OSError:
            return ''

    serial_in = None

    def serial_send(text):
        nonlocal serial_in
        if serial_in is None:
            path = os.environ.get('SERIAL_IN', '')
            if not path:
                raise OSError('no SERIAL_IN socket for a serial step')
            end = time.time() + 30
            while True:
                try:
                    serial_in = socket.socket(socket.AF_UNIX)
                    serial_in.connect(path)
                    break
                except OSError:
                    serial_in = None
                    if time.time() > end:
                        raise
                    time.sleep(0.5)
        serial_in.sendall((text + '\n').encode())

    position = 0
    with open(script_path) as f:
        steps = [line.rstrip('\n') for line in f]
    for number, step in enumerate(steps, 1):
        if not step.strip() or step.lstrip().startswith('#'):
            continue
        word, _, text = step.partition(' ')
        if word == 'expect':
            end = time.time() + timeout
            while True:
                found = log_text().find(text, position)
                if found >= 0:
                    position = found + len(text)
                    break
                if time.time() > end:
                    print('console-drive: step %d: no "%s" within %ds' % (number, text, timeout))
                    return 1
                time.sleep(0.5)
        elif word == 'menu':
            end = time.time() + timeout
            while 'Booting automatically' not in re.sub(r'\x1b\[[0-9;=?]*[a-zA-Z]', '', log_text()):
                if time.time() > end:
                    print('console-drive: step %d: no boot menu within %ds' % (number, timeout))
                    return 1
                time.sleep(0.05)
        elif word == 'type':
            for c in text:
                monitor.sendall(('sendkey %s\n' % key_of(c)).encode())
                time.sleep(0.06)
                drain()
            monitor.sendall(b'sendkey ret\n')
            time.sleep(0.2)
            drain()
        elif word == 'key':
            monitor.sendall(('sendkey %s\n' % text).encode())
            time.sleep(0.3)
            drain()
        elif word == 'sleep':
            time.sleep(float(text))
        elif word == 'screendump':
            monitor.sendall(('screendump %s\n' % text).encode())
            time.sleep(0.5)
            drain()
        elif word == 'wiggle':
            seconds, _, how = text.partition(' ')
            end = time.time() + float(seconds)
            rng = random.Random(0x5EED)     # the same path each run
            while time.time() < end:
                dx, dy = rng.randint(-25, 25), rng.randint(-18, 18)
                monitor.sendall(('mouse_move %d %d\n' % (dx, dy)).encode())
                if how == 'keys' and rng.random() < 0.12:
                    monitor.sendall(('sendkey %s\n' % rng.choice('qwertyuiopasdfghjkl')).encode())
                time.sleep(rng.uniform(0.010, 0.060))
                drain()
        elif word == 'serial':
            try:
                serial_send(text)
            except OSError as e:
                print('console-drive: step %d: serial: %s' % (number, e))
                return 1
            time.sleep(0.3)
        elif word == 'monitor':
            monitor.sendall(('%s\n' % text).encode())
            time.sleep(1.0)
            drain()
        else:
            print('console-drive: step %d: unknown "%s"' % (number, word))
            return 2
    return 0


if __name__ == '__main__':
    sys.exit(main())
