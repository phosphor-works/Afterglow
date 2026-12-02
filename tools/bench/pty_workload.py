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

input OUTPUT DELAY: as input, but it waits DELAY milliseconds after it read the
Return key before it writes. The frames that a terminal makes for the key itself
then come before the acknowledgement (terminal_latency.py).

stream RATE: writes RATE rows a second, in 60 parts a second, as a log that a
program follows does, until its input ends. Each row has its number, so that
each part changes the screen.
"""
import json
import os
from pathlib import Path
import select
import sys
import termios
import time
import tty


ROW = b'0123456789 abcdefghijklmnopqrstuvwxyz ABCDEFGHIJKLMNOPQRSTUVWXYZ 0123456789\r\n'


def write_all(data):
    view = memoryview(data)
    while view:
        select.select([], [1], [])
        view = view[os.write(1, view):]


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


def stream(rate):
    original = termios.tcgetattr(0)
    tty.setraw(0)
    try:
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


def main():
    if sys.argv[1:2] == ['fill']:
        return fill(sys.argv[2], int(sys.argv[3]))
    if sys.argv[1:2] == ['stream']:
        return stream(int(sys.argv[2]))
    mode, result_path, *rest = sys.argv[1:]
    delay = float(rest[0]) / 1000 if rest else 0.0
    if mode not in ('input', 'input-load') or len(rest) > 1 or (delay and mode != 'input'):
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
                elif rate and credit >= len(chunk):
                    height = os.get_terminal_size(1).lines
                    pending = f'\x1b[2;{height}r\x1b[{height};1H'.encode() + chunk
                    credit -= len(pending)
            # With nothing to write and no output rate, sleep until input arrives
            # instead of waking the measured machine 500 times a second.
            idle = not pending and not rate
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
