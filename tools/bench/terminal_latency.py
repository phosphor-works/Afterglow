#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later
"""Measure the input latency of Afterglow and other terminals in the same way.

Each terminal runs alone in a headless KWin (the virtual backend, one 60 Hz
output) on a private session bus, full screen, with its default settings. The
runner types through KWin's emulated input (EIS, with libei), as a keyboard
does. The pane program (pty_workload.py input) logs when it read the Return key
and when it wrote its acknowledgement, 50 ms later. libwayland's WAYLAND_DEBUG log of the
terminal gives the time of each commit of its window. A sample is the time from
the Return key to the first commit of the window after the acknowledgement.

The parts of a sample:

| Field | From | To |
| --- | --- | --- |
| key_to_program | The Return key | The pane program read it |
| program_to_commit | The acknowledgement written | The commit of the window |
| key_to_commit | The Return key | The commit of the window, without the 50 ms |
"""
import argparse
import ctypes
import json
import os
from pathlib import Path
import random
import select
import shutil
import signal
import statistics
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
import native_benchmark as nb  # noqa: E402
from nested_desktop import KWINRC  # noqa: E402

REPO = nb.REPO
CHILD = REPO / 'tools/bench/pty_workload.py'
TERMINALS = ('afterglow', 'afterglow-mux', 'kitty', 'foot', 'ghostty', 'alacritty', 'konsole', 'tmux-kitty',
             'tmux-foot')

# evdev key codes of the characters that a request has.
KEYS = {'A': 30, 'C': 46, 'K': 37, '0': 11, **{str(n): 1 + n for n in range(1, 10)}}
KEY_SHIFT, KEY_ENTER = 42, 28
# The pane program waits this long before it writes, so that the frames of
# the key itself (some terminals draw one for each key) come before the
# acknowledgement, and the first commit after the acknowledgement shows it.
PROGRAM_DELAY_MS = 50


class Keyboard:
    """A keyboard of KWin's emulated input: org.kde.KWin.EIS.RemoteDesktop on the
    private session bus gives the socket, and libei sends the keys."""

    EVENT_SEAT_ADDED, EVENT_DEVICE_ADDED, EVENT_DEVICE_RESUMED = 3, 5, 8
    CAP_KEYBOARD = 1 << 2

    def __init__(self):
        import dbus
        remote = dbus.SessionBus().get_object('org.kde.KWin', '/org/kde/KWin/EIS/RemoteDesktop')
        # KWin's capabilities: 1 keyboard, 2 pointer, 4 touch.
        fd, self.cookie = remote.connectToEIS(dbus.Int32(1), dbus_interface='org.kde.KWin.EIS.RemoteDesktop')
        self.lib = ctypes.CDLL('libei.so.1')
        lib = self.lib
        for name, restype in (('ei_new_sender', ctypes.c_void_p), ('ei_get_event', ctypes.c_void_p),
                              ('ei_event_get_seat', ctypes.c_void_p), ('ei_event_get_device', ctypes.c_void_p),
                              ('ei_device_ref', ctypes.c_void_p), ('ei_now', ctypes.c_uint64),
                              ('ei_event_get_type', ctypes.c_int), ('ei_get_fd', ctypes.c_int),
                              ('ei_setup_backend_fd', ctypes.c_int), ('ei_device_has_capability', ctypes.c_bool),
                              ('ei_event_unref', ctypes.c_void_p)):
            getattr(lib, name).restype = restype
        lib.ei_new_sender.argtypes = [ctypes.c_void_p]
        for name in ('ei_get_event', 'ei_get_fd', 'ei_now', 'ei_dispatch'):
            getattr(lib, name).argtypes = [ctypes.c_void_p]
        for name in ('ei_event_get_type', 'ei_event_get_seat', 'ei_event_get_device', 'ei_event_unref'):
            getattr(lib, name).argtypes = [ctypes.c_void_p]
        lib.ei_device_ref.argtypes = [ctypes.c_void_p]
        lib.ei_setup_backend_fd.argtypes = [ctypes.c_void_p, ctypes.c_int]
        lib.ei_configure_name.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
        lib.ei_device_has_capability.argtypes = [ctypes.c_void_p, ctypes.c_int]
        lib.ei_device_start_emulating.argtypes = [ctypes.c_void_p, ctypes.c_uint32]
        lib.ei_device_keyboard_key.argtypes = [ctypes.c_void_p, ctypes.c_uint32, ctypes.c_bool]
        lib.ei_device_frame.argtypes = [ctypes.c_void_p, ctypes.c_uint64]
        self.ei = lib.ei_new_sender(None)
        lib.ei_configure_name(self.ei, b'afterglow-latency')
        if lib.ei_setup_backend_fd(self.ei, fd.take()) != 0:
            raise RuntimeError('libei did not take the EIS socket')
        self.device = None
        deadline = time.monotonic() + 10
        while self.device is None:
            if time.monotonic() > deadline:
                raise TimeoutError('KWin gave no keyboard')
            select.select([lib.ei_get_fd(self.ei)], [], [], .1)
            lib.ei_dispatch(self.ei)
            while event := lib.ei_get_event(self.ei):
                kind = lib.ei_event_get_type(event)
                if kind == self.EVENT_SEAT_ADDED:
                    lib.ei_seat_bind_capabilities(ctypes.c_void_p(lib.ei_event_get_seat(event)),
                                                  ctypes.c_int(self.CAP_KEYBOARD), ctypes.c_void_p(None))
                elif kind == self.EVENT_DEVICE_RESUMED:
                    device = lib.ei_event_get_device(event)
                    if lib.ei_device_has_capability(device, self.CAP_KEYBOARD):
                        self.device = lib.ei_device_ref(device)
                        lib.ei_device_start_emulating(self.device, 1)
                lib.ei_event_unref(event)

    def key(self, code, press):
        self.lib.ei_device_keyboard_key(self.device, code, press)
        self.lib.ei_device_frame(self.device, self.lib.ei_now(self.ei))
        self.lib.ei_dispatch(self.ei)

    def tap(self, code, shift=False):
        if shift:
            self.key(KEY_SHIFT, True)
        self.key(code, True)
        self.key(code, False)
        if shift:
            self.key(KEY_SHIFT, False)

    def drain(self):
        """Reads what KWin sent, so that its socket does not fill."""
        while select.select([self.lib.ei_get_fd(self.ei)], [], [], 0)[0]:
            self.lib.ei_dispatch(self.ei)
            while event := self.lib.ei_get_event(self.ei):
                self.lib.ei_event_unref(event)


def commits(log, reference):
    """The times (CLOCK_REALTIME, seconds) of the commits of each toplevel surface in a WAYLAND_DEBUG log.
    libwayland writes the UTC time of day: @p reference, a CLOCK_REALTIME time of the run, gives the day."""
    import re
    stamp = r'\[(\d+):(\d+):(\d+\.\d+)\]\s*(?:\{[^}]*\}\s*)?'
    toplevel = re.compile(stamp + r'->\s*xdg_wm_base#\d+\.get_xdg_surface\(new id xdg_surface#\d+, wl_surface#(\d+)\)')
    commit = re.compile(stamp + r'->\s*wl_surface#(\d+)\.commit\(\)')
    day = reference - reference % 86400

    def wall(m):
        t = day + int(m.group(1)) * 3600 + int(m.group(2)) * 60 + float(m.group(3))
        return t - 86400 if t - reference > 43200 else t + 86400 if reference - t > 43200 else t
    surfaces, times = set(), {}
    for line in log.read_text(errors='replace').splitlines():
        if m := toplevel.search(line):
            surfaces.add(m.group(4))
        elif (m := commit.search(line)) and m.group(4) in surfaces:
            times.setdefault(m.group(4), []).append(wall(m))
    return times


def wall_clock_offset():
    """CLOCK_REALTIME minus CLOCK_MONOTONIC, in seconds, from the closest of 20 readings."""
    best = None
    for _ in range(20):
        a = time.monotonic()
        wall = time.time()
        b = time.monotonic()
        if best is None or b - a < best[0]:
            best = (b - a, wall - (a + b) / 2)
    return best[1]


def terminal_command(terminal, program, root, binary_dir):
    """The command that opens @p terminal with @p program in it."""
    tmux = ['tmux', '-S', str(root / 'tmux.sock'), '-f', str(root / 'tmux.conf'), 'new-session', '--',
            *program]
    commands = {
        'afterglow': [str(binary_dir / 'afterglow'), '-e', *program],
        'kitty': ['kitty', '--', *program],
        'foot': ['foot', '--', *program],
        'ghostty': ['ghostty', '--gtk-single-instance=false', '-e', *program],
        'alacritty': ['alacritty', '-e', *program],
        'konsole': ['konsole', '--separate', '-e', *program],
        'tmux-kitty': ['kitty', '--', *tmux],
        'tmux-foot': ['foot', '--', *tmux],
    }
    return commands[terminal]


def version(terminal, binary_dir):
    name = terminal.removeprefix('tmux-')
    if name.startswith('afterglow'):
        return nb.command(['git', 'rev-parse', '--short', 'HEAD'], REPO)
    out = nb.command([name, '--version'])
    if terminal.startswith('tmux-'):
        out = nb.command(['tmux', '-V']) + ' in ' + out
    return out.splitlines()[0] if out else out


def kwin_config(config):
    """KWin's configuration: no PlasmaZones, and every normal window full screen."""
    config.mkdir(parents=True, exist_ok=True)
    (config / 'kwinrc').write_text(KWINRC)
    (config / 'kwinrulesrc').write_text('[General]\ncount=1\nrules=1\n\n[1]\nDescription=Full screen\n'
                                        'fullscreen=true\nfullscreenrule=2\ntypes=1\nwmclassmatch=0\n')


def run(terminal, output, root, binary_dir, width, height, samples, repeat):
    """One run: a headless KWin, the terminal and its pane program, and @p samples requests."""
    name = f'{terminal}-r{repeat}'
    base = root / name
    runtime, config = base / 'run', base / 'config'
    runtime.mkdir(parents=True, mode=0o700)
    kwin_config(config)
    (base / 'tmux.conf').write_text('set -g status-interval 0\n')
    for folder in ('data', 'state'):
        (base / folder).mkdir()
    result_path = output / f'{name}.json'
    socket = 'wl-latency'
    env = nb.private_environment(dict(
        os.environ, XDG_RUNTIME_DIR=str(runtime), XDG_CONFIG_HOME=str(config), XDG_DATA_HOME=str(base / 'data'),
        XDG_STATE_HOME=str(base / 'state'), QT_QPA_PLATFORM='wayland'))
    for variable in ('DISPLAY', 'WAYLAND_DISPLAY', 'WAYLAND_SOCKET', 'XAUTHORITY'):
        env.pop(variable, None)
    logs = []
    processes = []

    def start(cmd, log_name, extra=None, **kwargs):
        log = (output / f'{name}.{log_name}.log').open('w')
        logs.append(log)
        process = subprocess.Popen(cmd, env=dict(env, **(extra or {})), stdout=log, stderr=subprocess.STDOUT,
                                   start_new_session=True, **kwargs)
        processes.append(process)
        return process

    program = ['python3', str(CHILD), 'input', str(result_path), str(PROGRAM_DELAY_MS)]
    daemon = None
    try:
        kwin = start(['kwin_wayland', '--virtual', '--width', str(width), '--height', str(height), '--socket',
                      socket, '--no-lockscreen'], 'kwin')
        nb.wait_until(lambda: (runtime / socket).exists() or kwin.poll() is not None, 30, 'KWin did not start')
        if kwin.poll() is not None:
            raise RuntimeError(f'KWin ended; see {output / (name + ".kwin.log")}')
        wayland = {'WAYLAND_DISPLAY': str(runtime / socket), 'WAYLAND_DEBUG': 'client'}
        if terminal == 'afterglow-mux':
            nb.case_config(config, 'input')
            daemon = nb.PrivateDaemon(binary_dir, config, program, output / f'{name}.daemon.log').__enter__()
            cmd = [str(binary_dir / 'afterglow'), '--mux-attach', 'benchmark']
            extra = dict(wayland, XDG_RUNTIME_DIR=str(daemon.runtime), XDG_STATE_HOME=str(daemon.state))
        else:
            cmd = terminal_command(terminal, program, base, binary_dir)
            extra = wayland
        window = start(cmd, 'terminal', extra)
        ready = Path(str(result_path) + '.ready')
        nb.wait_until(lambda: ready.exists() or window.poll() is not None, 60, f'{terminal} did not start')
        if window.poll() is not None:
            raise RuntimeError(f'{terminal} ended; see {output / (name + ".terminal.log")}')
        # Start-up frames, shader compilation and the full-screen change end first.
        time.sleep(3)
        keyboard = Keyboard()
        acks = Path(str(result_path) + '.acks')
        rng = random.Random(repeat)
        sent = {}
        offset = wall_clock_offset()
        load = [os.getloadavg()[0]]
        for index in range(1, samples + 1):
            ack = f'ACK{index:06d}'
            for ch in ack:
                keyboard.tap(KEYS[ch], shift=ch.isalpha())
            sent[ack] = time.monotonic()
            keyboard.tap(KEY_ENTER)
            deadline = time.monotonic() + 5
            while ack not in (acks.read_text() if acks.exists() else ''):
                if time.monotonic() > deadline:
                    raise TimeoutError(f'{terminal}: no acknowledgement for {ack}')
                time.sleep(.0005)
            keyboard.drain()
            # The next request comes at a random phase of the display's frames.
            time.sleep(.1 + rng.uniform(0, 1 / 60))
        load.append(os.getloadavg()[0])
        time.sleep(.5)
    finally:
        # The tmux server leaves the process group of the terminal: it ends here.
        if terminal.startswith('tmux-') and (base / 'tmux.sock').exists():
            subprocess.run(['tmux', '-S', str(base / 'tmux.sock'), 'kill-server'], env=env,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=10)
        for process in reversed(processes):
            nb.stop(process)
        if daemon:
            daemon.__exit__(None, None, None)
        for log in logs:
            log.close()
    program_times = {}
    for line in Path(str(result_path) + '.acks').read_text().splitlines():
        ack, read, written = line.split()
        program_times[ack] = (float(read), float(written))
    surfaces = commits(output / f'{name}.terminal.log', next(iter(sent.values())) + offset)
    if not surfaces:
        raise RuntimeError(f'{terminal}: the WAYLAND_DEBUG log has no commits')
    # The window of the terminal is the toplevel with the most commits.
    times = sorted(t - offset for t in max(surfaces.values(), key=len))
    parts = {'key_to_program': [], 'program_to_commit': [], 'key_to_commit': []}
    # The commits between the key and the acknowledgement: the frames that
    # the terminal drew for the key itself.
    key_commits = 0
    for ack, key in sent.items():
        read, written = program_times[ack]
        commit = next((t for t in times if t >= written), None)
        key_commits += sum(1 for t in times if key <= t < written)
        if commit is None:
            raise RuntimeError(f'{terminal}: no commit after {ack}')
        parts['key_to_program'].append((read - key) * 1000)
        parts['program_to_commit'].append((commit - written) * 1000)
        # Without the wait of the pane program.
        parts['key_to_commit'].append((read - key + commit - written) * 1000)
    result = {'terminal': terminal, 'version': version(terminal, binary_dir), 'repeat': repeat,
              'width': width, 'height': height, 'samples': samples, 'load_average': load,
              'program_delay_ms': PROGRAM_DELAY_MS, 'key_commits_per_sample': key_commits / len(sent),
              **{field: distribution(values) for field, values in parts.items()}}
    nb.write_json(result_path, result)
    print(json.dumps({'run': name, 'load': load, 'key_commits': result['key_commits_per_sample'],
                      **{field: {'p50': result[field]['p50_ms'], 'p95': result[field]['p95_ms']}
                         for field in parts}}), flush=True)
    return result


def distribution(values):
    ordered = sorted(values)
    def percentile(p):
        return ordered[min(len(ordered) - 1, max(0, int(-(-p * len(ordered) // 1)) - 1))]
    return {'count': len(values), 'mean_ms': statistics.fmean(values), 'p50_ms': percentile(.5),
            'p95_ms': percentile(.95), 'p99_ms': percentile(.99), 'max_ms': ordered[-1], 'samples_ms': values}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('build', type=Path, help='the build directory of Afterglow')
    parser.add_argument('output', type=Path)
    parser.add_argument('--terminals', nargs='+', choices=TERMINALS, default=list(TERMINALS))
    parser.add_argument('--samples', type=int, default=300)
    parser.add_argument('--repeats', type=int, default=3)
    parser.add_argument('--size', default='1920x1080')
    parser.add_argument('--private-bus', action='store_true', help=argparse.SUPPRESS)
    args = parser.parse_args()
    if not 1 <= args.samples <= 1000 or not 1 <= args.repeats <= 10:
        parser.error('Samples or repeats are outside supported limits')
    width, height = map(int, args.size.split('x'))
    if not args.private_bus:
        # KWin and each terminal must not join the user's session bus.
        with tempfile.TemporaryDirectory(prefix='afterglow-latency-bus-') as temp:
            nb.bus_config(Path(temp) / 'bus.conf')
            return subprocess.call(['dbus-run-session', '--config-file', str(Path(temp) / 'bus.conf'), '--',
                                    sys.executable, __file__, *sys.argv[1:], '--private-bus'])
    binary_dir = (args.build / 'afterglow').resolve(strict=True)
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    if any(output.glob('*-r*.json')):
        parser.error('Output contains earlier runs; select an empty directory')
    missing = [t for t in args.terminals if not t.startswith('afterglow') and not shutil.which(t.split('-')[-1])]
    if missing:
        parser.error(f'Not installed: {" ".join(missing)}')
    nb.write_json(output / 'environment.json', {
        'cpu': nb.command(['lscpu']), 'gpu_devices': nb.command(['sh', '-c', 'lspci | grep -Ei "vga|3d|display"']),
        'kernel': os.uname().release, 'compositor': nb.command(['kwin_wayland', '--version']),
        'commit': nb.command(['git', 'rev-parse', 'HEAD'], REPO), 'size': [width, height],
        'samples': args.samples, 'repeats': args.repeats})
    results = []
    with tempfile.TemporaryDirectory(prefix='agl-') as temp:
        for repeat in range(1, args.repeats + 1):
            for terminal in args.terminals:
                results.append(run(terminal, output, Path(temp), binary_dir, width, height, args.samples, repeat))
                nb.write_json(output / 'results.json', results)


if __name__ == '__main__':
    sys.exit(main())
