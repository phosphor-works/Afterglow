#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later
"""The pane programs of the native benchmark.

fill OUTPUT HISTORY: waits for the file OUTPUT.go, writes HISTORY rows of history
and a full screen, asks for a cursor report, and writes OUTPUT.fill.json when the
answer comes. The terminal at the other end then has all the rows. Then it reads
its input until the end, as cat does with no echo.

input OUTPUT, input-load OUTPUT: bounded output with a persistent first-row input
acknowledgement. It hides the cursor, and makes OUTPUT.ready when it reads its
input. For each acknowledgement, it appends "ACK READ WRITTEN" to
OUTPUT.acks: when it read the Return key and when it wrote the acknowledgement,
in CLOCK_MONOTONIC seconds.

input-flood OUTPUT: as input-load, but the output is a full screen of fire
under the first row (cells of 256-color backgrounds, as DOOM-fire draws) again
and again, as fast as the terminal reads it.

input OUTPUT DELAY: as input, but it waits DELAY milliseconds after it read the
Return key before it writes. The frames that a terminal makes for the key itself
then come before the acknowledgement (terminal_latency.py).

stream RATE [away]: writes RATE rows a second, in 60 parts a second, as a log
that a program follows does, until its input ends. Each row has its number, so
that each part changes the screen. With away, it says first that its shell is
on another host (OSC 1337 RemoteHost).

image OUTPUT WIDTH HEIGHT: waits for OUTPUT.go, then sends a PNG of WIDTH x
HEIGHT pixels with the Kitty graphics protocol again and again, as image 1 at
the top left, each time when the answer to the last one came. It writes the
time of each round trip (the write of the first byte to the answer) to
OUTPUT.child.json.

sequence OUTPUT STEP...: makes OUTPUT.ready, then for each STEP N in turn waits
for the file OUTPUT.go.N, writes the output of the step, asks for a cursor
report, and writes OUTPUT.step.N.json when the answer comes: the bytes, and
the CLOCK_MONOTONIC times of the first write, of the last write and of the
answer. A step is KIND:AMOUNT (output()). Then it reads its input until the
end (terminal_compare.py).

transfer OUTPUT AGLOW MIB PASSWORD DATA: waits for OUTPUT.go, then sends a file
of MIB MiB to OUTPUT.received with `AGLOW transfer --permissions-bypass
PASSWORD`, again and again, and writes the time of each transfer to
OUTPUT.child.json. DATA is random (bytes that do not compress) or text (rows
of a log).
"""
import base64
import json
import os
import random
import struct
import subprocess
from pathlib import Path
import select
import sys
import termios
import time
import tty
import zlib


ROW = b'0123456789 abcdefghijklmnopqrstuvwxyz ABCDEFGHIJKLMNOPQRSTUVWXYZ 0123456789\r\n'


def write_all(data):
    view = memoryview(data)
    while view:
        select.select([], [1], [])
        view = view[os.write(1, view):]


# The words of the unicode kind: Japanese, Chinese and Korean words, emoji, a
# ZWJ family sequence and accented Latin words, as afterglow_vtbench has them.
UNICODE_WORDS = ['日本語', 'テキスト', '中文字符', '한국어', '😀', '🚀', '👨‍👩‍👧‍👦', 'café', 'naïve', 'Ångström',
                 'über', 'señor']


def output(kind, amount):
    """The output of a sequence step, the same for each run. rows: AMOUNT rows of 73 ASCII characters, each with
    its number. ascii: lines of 20 to 119 random printable ASCII characters. sgr: words of six letters, each in a
    256-color SGR color. unicode: lines of the UNICODE_WORDS. The last three are AMOUNT MiB, cut at a line end."""
    if kind == 'rows':
        return b''.join(b'%08d' % n + ROW[10:] for n in range(amount))
    rng = random.Random(1)
    lines = []
    size, limit = 0, amount << 20
    while size < limit:
        if kind == 'ascii':
            line = bytes(rng.randrange(32, 127) for _ in range(rng.randrange(20, 120)))
        elif kind == 'sgr':
            line = b''.join(b'\x1b[38;5;%dm%s ' % (rng.randrange(256), bytes(rng.randrange(97, 123) for _ in range(6)))
                            for _ in range(12)) + b'\x1b[0m'
        elif kind == 'unicode':
            line = ' '.join(rng.choice(UNICODE_WORDS) for _ in range(rng.randrange(4, 16))).encode()
        else:
            raise ValueError(f'Unknown output kind {kind}')
        lines.append(line + b'\r\n')
        size += len(lines[-1])
    return b''.join(lines)


def sequence(result_path, steps):
    original = termios.tcgetattr(0)
    tty.setraw(0)
    try:
        Path(result_path + '.ready').touch()
        for index, step in enumerate(steps):
            kind, amount = step.split(':')
            data = output(kind, int(amount))
            go = Path(f'{result_path}.go.{index}')
            while not go.exists():
                time.sleep(.01)
            start = time.monotonic()
            write_all(data)
            written = time.monotonic()
            write_all(b'\x1b[6n')
            answer = b''
            while not answer.endswith(b'R'):
                part = os.read(0, 64)
                if not part:
                    return
                answer += part
            path = Path(f'{result_path}.step.{index}.json')
            temporary = path.with_suffix('.tmp')
            temporary.write_text(json.dumps({'kind': kind, 'amount': int(amount), 'bytes': len(data), 'start': start,
                                             'written': written, 'answered': time.monotonic()}))
            temporary.replace(path)
        while os.read(0, 4096):
            pass
    finally:
        termios.tcsetattr(0, termios.TCSANOW, original)


def fill(result_path, history):
    go = Path(result_path + '.go')
    while not go.exists():
        time.sleep(.01)
    original = termios.tcgetattr(0)
    tty.setraw(0)
    try:
        size = os.get_terminal_size(1)
        # The screen's last row holds FILLED, so the rows above it and the
        # history are HISTORY + lines - 1 rows.
        count = history + size.lines - 1
        start = time.monotonic()
        batch = ROW * 1000
        written = 0
        for first in range(0, count, 1000):
            part = batch[:min(1000, count - first) * len(ROW)]
            write_all(part)
            written += len(part)
        write_all(b'FILLED\x1b[6n')
        answer = b''
        while not answer.endswith(b'R'):
            data = os.read(0, 64)
            if not data:
                return
            answer += data
        stats = {'history_rows': history, 'lines': size.lines, 'columns': size.columns, 'bytes': written,
                 'seconds': time.monotonic() - start}
        path = Path(result_path + '.fill.json')
        temporary = path.with_suffix('.tmp')
        temporary.write_text(json.dumps(stats))
        temporary.replace(path)
        while os.read(0, 4096):
            pass
    finally:
        termios.tcsetattr(0, termios.TCSANOW, original)


def stream(rate, away=False):
    original = termios.tcgetattr(0)
    tty.setraw(0)
    try:
        if away:
            # The shell of the pane is on another host (iTerm2's RemoteHost):
            # the window marks the pane in each frame.
            write_all(b'\x1b]1337;RemoteHost=bench@elsewhere\x07')
        start = time.monotonic()
        sent = 0
        while True:
            # The rows that are due now; the next part is due 1/60 s later.
            due = int((time.monotonic() - start) * rate)
            if due > sent:
                write_all(b''.join(b'%08d ' % n + ROW for n in range(sent, due)))
                sent = due
            readable, _, _ = select.select([0], [], [], 1 / 60)
            if readable and not os.read(0, 4096):
                return
    finally:
        termios.tcsetattr(0, termios.TCSANOW, original)


def wait_for_go(result_path):
    go = Path(result_path + '.go')
    while not go.exists():
        time.sleep(.01)


def write_result(result_path, value):
    path = Path(result_path + '.child.json')
    temporary = path.with_suffix('.tmp')
    temporary.write_text(json.dumps(value))
    temporary.replace(path)


def png(width, height):
    """An RGBA PNG of noise over a gradient, which compresses as a photo
    does, not as a plain color."""
    rng = random.Random(1)
    noise = bytes(rng.getrandbits(8) for _ in range(8192))
    rows = []
    for y in range(height):
        green = y * 255 // height
        row = bytearray(b'\0')
        for x in range(width):
            n = noise[(y * 31 + x) % 8192]
            row += bytes(((x * 255 // width) ^ (n & 31), green ^ (n >> 3), 128, 255))
        rows.append(bytes(row))

    def chunk(kind, data):
        return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data))
    return (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', width, height, 8, 6, 0, 0, 0))
            + chunk(b'IDAT', zlib.compress(b''.join(rows), 6)) + chunk(b'IEND', b''))


def image(result_path, width, height):
    encoded = png(width, height)
    data = base64.b64encode(encoded)
    # The image in parts of 4096 bytes, as kitty's icat sends it; it stays
    # at the top left and does not move the cursor.
    parts = [data[i:i + 4096] for i in range(0, len(data), 4096)]
    command = b'\x1b[H'
    for index, part in enumerate(parts):
        more = 1 if index + 1 < len(parts) else 0
        keys = b'a=T,f=100,i=1,C=1,m=%d' % more if index == 0 else b'm=%d' % more
        command += b'\x1b_G' + keys + b';' + part + b'\x1b\\'
    original = termios.tcgetattr(0)
    tty.setraw(0)
    try:
        wait_for_go(result_path)
        times = []
        answer = b''
        while True:
            start = time.monotonic()
            write_all(command)
            while b'\x1b\\' not in answer:
                read = os.read(0, 4096)
                if not read:
                    return
                answer += read
            reply, answer = answer.split(b'\x1b\\', 1)
            times.append((time.monotonic() - start) * 1000)
            if not reply.endswith(b';OK'):
                raise ValueError(f'The terminal refused the image: {reply!r}')
            if len(times) % 10 == 0:
                write_result(result_path, {'png_bytes': len(encoded), 'width': width, 'height': height,
                                           'round_trip_ms': times})
    finally:
        termios.tcsetattr(0, termios.TCSANOW, original)


def transfer(result_path, aglow, mib, password, data):
    source = Path(result_path + '.source')
    rng = random.Random(1)
    with source.open('wb') as f:
        for index in range(mib):
            if data == 'random':
                f.write(rng.randbytes(1 << 20))
            else:
                rows = b''.join(b'%08d %s ' % (index * 16384 + n, ROW[rng.randrange(40):].rstrip())
                                + b'\n' for n in range(16384))
                f.write(rows[:1 << 20].ljust(1 << 20, b'\n'))
    wait_for_go(result_path)
    times = []
    while True:
        start = time.monotonic()
        # Its own terminal: the pane's PTY, which is standard input.
        # A failure is a result too: the runner finds an error and no times.
        try:
            run = subprocess.run([aglow, 'transfer', '--permissions-bypass', password, str(source),
                                  result_path + '.received'], stdin=0, stdout=subprocess.DEVNULL,
                                 stderr=subprocess.PIPE, timeout=300)
        except (OSError, subprocess.TimeoutExpired) as error:
            write_result(result_path, {'error': str(error)})
            return
        if run.returncode:
            write_result(result_path, {'error': run.stderr.decode(errors='replace')[-2000:]})
            return
        times.append((time.monotonic() - start) * 1000)
        write_result(result_path, {'mib': mib, 'data': data, 'transfer_ms': times})


def fire_frames(width, height, count=8):
    """Full screens of fire under the first row: each cell a space on a
    background of the fire's 256-color palette, which the frames change."""
    palette = (16, 52, 88, 124, 160, 196, 202, 208, 214, 220, 226, 227, 228, 229, 230, 231)
    generator = random.Random(1)
    frames = []
    for _ in range(count):
        rows = []
        for y in range(2, height + 1):
            heat = (y - 1) * len(palette) // max(1, height)
            cells = ''.join(f'\x1b[48;5;{palette[min(len(palette) - 1, max(0, heat + generator.randint(-2, 2)))]}m '
                            for _ in range(width))
            rows.append(f'\x1b[{y};1H{cells}')
        frames.append((''.join(rows) + '\x1b[0m').encode())
    return frames


def main():
    if sys.argv[1:2] == ['image']:
        return image(sys.argv[2], int(sys.argv[3]), int(sys.argv[4]))
    if sys.argv[1:2] == ['transfer']:
        return transfer(sys.argv[2], sys.argv[3], int(sys.argv[4]), sys.argv[5], sys.argv[6])
    if sys.argv[1:2] == ['fill']:
        return fill(sys.argv[2], int(sys.argv[3]))
    if sys.argv[1:2] == ['sequence']:
        return sequence(sys.argv[2], sys.argv[3:])
    if sys.argv[1:2] == ['stream']:
        return stream(int(sys.argv[2]), sys.argv[3:4] == ['away'])
    mode, result_path, *rest = sys.argv[1:]
    delay = float(rest[0]) / 1000 if rest else 0.0
    if mode not in ('input', 'input-load', 'input-flood') or len(rest) > 1 or (delay and mode != 'input'):
        raise ValueError('Unknown workload')
    original = termios.tcgetattr(0)
    tty.setraw(0)
    os.set_blocking(1, False)
    height = os.get_terminal_size(1).lines
    # The cursor is hidden, so that a blinking cursor adds no frames between
    # a request and its acknowledgement.
    pending = f'\x1b[?25l\x1b[2J\x1b[2;{height}r\x1b[{height};1H'.encode()
    row = b'\x1b[32moutput-load\x1b[0m ' + b'0123456789' * 5 + b'\r\n'
    chunk = row * 256
    rate = 4194304 if mode == 'input-load' else 0
    flood = mode == 'input-flood'
    fire = []
    credit = 0.0
    previous = time.monotonic()
    first_ack = None
    first_bytes = 0
    written = 0
    input_buffer = b''
    replies = b''
    # The acknowledgements in the output: (name, read time, the value of
    # written when its last byte is out).
    marks = []
    acks = open(result_path + '.acks', 'a', buffering=1)
    Path(result_path + '.ready').touch()
    try:
        while True:
            now = time.monotonic()
            credit = min(65536, credit + (now - previous) * rate)
            previous = now
            if not pending:
                if replies:
                    pending, replies = replies, b''
                elif flood:
                    width, height = os.get_terminal_size(1)
                    if not fire or fire[0] != (width, height):
                        fire = [(width, height), fire_frames(width, height), 0]
                    frames = fire[1]
                    pending = frames[fire[2] % len(frames)]
                    fire[2] += 1
                elif rate and credit >= len(chunk):
                    height = os.get_terminal_size(1).lines
                    pending = f'\x1b[2;{height}r\x1b[{height};1H'.encode() + chunk
                    credit -= len(pending)
            # With nothing to write and no output rate, sleep until input arrives
            # instead of waking the measured machine 500 times a second.
            idle = not pending and not rate and not flood
            readable, writable, _ = select.select([0], [1] if pending else [], [], None if idle else .002)
            if readable:
                data = os.read(0, 4096)
                if not data:
                    break
                input_buffer += data.replace(b'\r', b'\n')
                if len(input_buffer) > 65536:
                    raise ValueError('Input exceeds limit')
                while b'\n' in input_buffer:
                    line, input_buffer = input_buffer.split(b'\n', 1)
                    if len(line) != 9 or not line.startswith(b'ACK') or not line[3:].isdigit():
                        continue
                    read = time.monotonic()
                    if delay:
                        time.sleep(delay)
                    replies += b'\x1b[s\x1b[1;1H\x1b[2K' + line + b'\x1b[u'
                    marks.append((line.decode(), read, written + len(pending) + len(replies)))
                    if first_ack is None:
                        first_ack, first_bytes = now, written
                # With no output in progress, the acknowledgement goes now, not
                # after one more select.
                if replies and not pending:
                    pending, replies = replies, b''
                    writable = True
            if writable and pending:
                try:
                    size = os.write(1, pending)
                    written += size
                    pending = pending[size:]
                except BlockingIOError:
                    pass
            # The logs come after the write, so that they do not delay it.
            while marks and written >= marks[0][2]:
                name, read, _ = marks.pop(0)
                acks.write(f'{name} {read:.6f} {time.monotonic():.6f}\n')
                stats = {'last_ack': name, 'bytes_since_first_ack': written - first_bytes,
                         'seconds_since_first_ack': now - first_ack, 'target_bytes_per_second': rate}
                path = Path(result_path + '.child.json')
                temporary = path.with_suffix('.tmp')
                temporary.write_text(json.dumps(stats))
                temporary.replace(path)
    finally:
        acks.close()
        termios.tcsetattr(0, termios.TCSANOW, original)


if __name__ == '__main__':
    main()
