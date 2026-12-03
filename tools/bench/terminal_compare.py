#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later
"""Compare the output throughput and the memory of Afterglow and other terminals in the same way.

Each terminal runs alone and full screen in a headless KWin (the virtual backend, one 60 Hz output), as in
terminal_latency.py, with its default settings but the font, its size and the scrollback limit, which are the same
for each terminal. Two sessions of each terminal make a round:

| Session | Pane program | Measures |
| --- | --- | --- |
| Output | pty_workload.py sequence: rows to fill the scrollback, then 64 MiB of ASCII, SGR colors and Unicode | The time from the first byte to the first commit of the window after the terminal answered a cursor report request that follows the output. The PSS of the terminal's processes and their GPU memory: idle after the start, with the scrollback full, and after the output |
| DOOM-fire | doomfire, the C port of DOOM-fire-zig (doomfire/build.sh), for --doomfire-seconds | The frames that the program wrote, as it counts them |

The processes of a terminal are the process that the runner starts and its descendants, the tmux server of a tmux
variant, and the aglow-mux daemon of a session pane, without the pane program. The PSS is the sum of their
smaps_rollup. The GPU memory is the resident VRAM and GTT of their DRM clients (fdinfo), where the driver gives it.

Usage: terminal_compare.py BUILD OUTPUT --doomfire PROGRAM [--terminals ...] [--rounds 3]
"""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
import native_benchmark as nb  # noqa: E402
import terminal_latency as tl  # noqa: E402

REPO = nb.REPO
CHILD = REPO / 'tools/bench/pty_workload.py'
# The steps of the output session: the rows that fill the scrollback of SCROLLBACK lines and a screen, then the
# large outputs, AMOUNT MiB of each kind.
OUTPUT_KINDS = ('ascii', 'sgr', 'unicode')
# The window settles before the idle sample, and after an output before the next sample.
SETTLE_S = 3
# The longest wait for one output step.
STEP_TIMEOUT_S = 900


def terminal_settings(terminal, base, font, size, scrollback):
    """The command words before the pane program, and the files of the settings, of @p terminal: the font, its size
    and the scrollback limit. Ghostty limits its scrollback in bytes, not lines: it keeps its default."""
    config, data = base / 'config', base / 'data'
    (base / 'tmux.conf').write_text(f'set -g status-interval 0\nset -g history-limit {scrollback}\n')
    tmux = ['tmux', '-S', str(base / 'tmux.sock'), '-f', str(base / 'tmux.conf'), 'new-session', '--']
    kitty = ['kitty', '-o', f'font_family={font}', '-o', f'font_size={size}', '-o', f'scrollback_lines={scrollback}',
             '--']
    foot = ['foot', '-o', f'font={font}:size={size}', '-o', f'scrollback.lines={scrollback}', '--']
    if terminal.startswith('afterglow'):
        (config / 'phosphor-works/afterglow').mkdir(parents=True, exist_ok=True)
        nb.write_json(config / 'phosphor-works/afterglow/config.json',
                      {'Font': {'family': font, 'size': size},
                       'Terminal': {'scrollback': scrollback, 'shellIntegration': 'disabled'}})
    if terminal == 'konsole':
        profile = data / 'konsole/benchmark.profile'
        profile.parent.mkdir(parents=True, exist_ok=True)
        profile.write_text(f'[Appearance]\nFont={font},{size},-1,5,400,0,0,0,0,0\n\n[General]\nName=benchmark\n'
                           f'Parent=FALLBACK/\n\n[Scrolling]\nHistoryMode=1\nHistorySize={scrollback}\n')
    return {
        'afterglow': ['afterglow', '-e'],
        'kitty': kitty,
        'foot': foot,
        'ghostty': ['ghostty', '--gtk-single-instance=false', f'--font-family={font}', f'--font-size={size}', '-e'],
        'alacritty': ['alacritty', '-o', f'font.normal.family="{font}"', '-o', f'font.size={size}', '-o',
                      f'scrolling.history={scrollback}', '-e'],
        'konsole': ['konsole', '--separate', '--profile', 'benchmark', '-e'],
        'tmux-kitty': kitty + tmux,
        'tmux-foot': foot + tmux,
    }.get(terminal)


def tree_memory(roots, skip):
    """The PSS and the GPU memory of the processes of @p roots and their descendants, without the pane programs:
    those whose first or second command word is one of @p skip (python3 CHILD, or doomfire). The command line of
    a terminal has them too, after its options. KiB."""
    table = nb.processes()
    pids = set()
    for root in roots:
        pids.update(nb.descendants(table, root))
    total = {'pss_kib': 0, 'vram_kib': 0, 'gtt_kib': 0, 'gpu_reported': False, 'processes': []}
    for pid in sorted(pids):
        try:
            words = Path(f'/proc/{pid}/cmdline').read_bytes().decode(errors='replace').split('\0')
        except OSError:
            continue
        if any(word in skip for word in words[:2]):
            continue
        pss = nb.rollup(pid).get('Pss_kib', 0)
        gpu = nb.drm_memory(pid)
        total['pss_kib'] += pss
        if gpu:
            total['gpu_reported'] = True
            total['vram_kib'] += gpu['vram_kib']
            total['gtt_kib'] += gpu['gtt_kib']
        total['processes'].append({'pid': pid, 'name': table[pid]['name'], 'pss_kib': pss, 'gpu': gpu})
    return total


def first_commit_after(times, moment):
    return next((t for t in times if t >= moment), None)


class Session:
    """A headless KWin and @p terminal in it, full screen, with @p program in its pane."""

    def __init__(self, terminal, name, output, root, binary_dir, width, height, settings, program, debug):
        self.terminal, self.name, self.output = terminal, name, output
        self.base = root / name
        self.binary_dir, self.width, self.height = binary_dir, width, height
        self.settings, self.program, self.debug = settings, program, debug
        self.processes, self.logs, self.daemon, self.window = [], [], None, None

    def start(self, cmd, log_name, extra=None):
        log = (self.output / f'{self.name}.{log_name}.log').open('w')
        self.logs.append(log)
        process = subprocess.Popen(cmd, env=dict(self.env, **(extra or {})), stdout=log, stderr=subprocess.STDOUT,
                                   start_new_session=True)
        self.processes.append(process)
        return process

    def __enter__(self):
        runtime, config = self.base / 'run', self.base / 'config'
        runtime.mkdir(parents=True, mode=0o700)
        tl.kwin_config(config)
        for folder in ('data', 'state'):
            (self.base / folder).mkdir(exist_ok=True)
        words = terminal_settings(self.terminal, self.base, *self.settings)
        self.env = nb.private_environment(dict(
            os.environ, XDG_RUNTIME_DIR=str(runtime), XDG_CONFIG_HOME=str(config),
            XDG_DATA_HOME=str(self.base / 'data'), XDG_STATE_HOME=str(self.base / 'state'), QT_QPA_PLATFORM='wayland'))
        for variable in ('DISPLAY', 'WAYLAND_DISPLAY', 'WAYLAND_SOCKET', 'XAUTHORITY'):
            self.env.pop(variable, None)
        socket = 'wl-compare'
        kwin = self.start(['kwin_wayland', '--virtual', '--width', str(self.width), '--height', str(self.height),
                           '--socket', socket, '--no-lockscreen'], 'kwin')
        nb.wait_until(lambda: (runtime / socket).exists() or kwin.poll() is not None, 30, 'KWin did not start')
        if kwin.poll() is not None:
            raise RuntimeError(f'KWin ended; see {self.output / (self.name + ".kwin.log")}')
        wayland = {'WAYLAND_DISPLAY': str(runtime / socket)}
        if self.debug:
            wayland['WAYLAND_DEBUG'] = 'client'
        if self.terminal == 'afterglow-mux':
            self.daemon = nb.PrivateDaemon(self.binary_dir, config, self.program,
                                           self.output / f'{self.name}.daemon.log').__enter__()
            cmd = [str(self.binary_dir / 'afterglow'), '--mux-attach', 'benchmark']
            wayland.update(XDG_RUNTIME_DIR=str(self.daemon.runtime), XDG_STATE_HOME=str(self.daemon.state))
        else:
            cmd = words + self.program
            if cmd[0] == 'afterglow':
                cmd[0] = str(self.binary_dir / 'afterglow')
        self.window = self.start(cmd, 'terminal', wayland)
        return self

    def roots(self):
        roots = [self.window.pid]
        if self.daemon:
            roots.append(self.daemon.process.pid)
        if self.terminal.startswith('tmux-') and (self.base / 'tmux.sock').exists():
            pid = subprocess.run(['tmux', '-S', str(self.base / 'tmux.sock'), 'display-message', '-p', '#{pid}'],
                                 env=self.env, capture_output=True, text=True, timeout=10).stdout.strip()
            if pid.isdigit():
                roots.append(int(pid))
        return roots

    def alive(self):
        return self.window.poll() is None

    def __exit__(self, *_):
        if self.terminal.startswith('tmux-') and (self.base / 'tmux.sock').exists():
            subprocess.run(['tmux', '-S', str(self.base / 'tmux.sock'), 'kill-server'], env=self.env,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=10)
        for process in reversed(self.processes):
            nb.stop(process)
        if self.daemon:
            self.daemon.__exit__(None, None, None)
        for log in self.logs:
            log.close()


def run_output(terminal, output, root, binary_dir, width, height, settings, amount, scrollback, repeat):
    """The output session of one round: the throughput of each kind and the memory at its three moments."""
    name = f'{terminal}-output-r{repeat}'
    result_path = output / f'{name}.json'
    rows = scrollback + 2 * height
    steps = [f'rows:{rows}'] + [f'{kind}:{amount}' for kind in OUTPUT_KINDS]
    program = ['python3', str(CHILD), 'sequence', str(result_path), *steps]
    skip = (str(CHILD),)
    memory = {}
    offset = tl.wall_clock_offset()
    with Session(terminal, name, output, root, binary_dir, width, height, settings, program, True) as session:
        ready = Path(str(result_path) + '.ready')
        nb.wait_until(lambda: ready.exists() or not session.alive(), 60, f'{terminal} did not start')
        if not session.alive():
            raise RuntimeError(f'{terminal} ended; see {output / (name + ".terminal.log")}')
        time.sleep(SETTLE_S)
        memory['idle'] = tree_memory(session.roots(), skip)
        steps_done = []
        for index in range(len(steps)):
            Path(f'{result_path}.go.{index}').touch()
            done = Path(f'{result_path}.step.{index}.json')
            nb.wait_until(lambda: done.exists() or not session.alive(), STEP_TIMEOUT_S,
                          f'{terminal}: step {steps[index]} did not end')
            if not session.alive():
                raise RuntimeError(f'{terminal} ended in step {steps[index]}')
            steps_done.append(json.loads(done.read_text()))
            if index == 0:
                time.sleep(SETTLE_S)
                memory['scrollback_full'] = tree_memory(session.roots(), skip)
        time.sleep(SETTLE_S)
        memory['after_output'] = tree_memory(session.roots(), skip)
    surfaces = tl.commits(output / f'{name}.terminal.log', steps_done[0]['start'] + offset)
    if not surfaces:
        raise RuntimeError(f'{terminal}: the WAYLAND_DEBUG log has no commits')
    times = sorted(t - offset for t in max(surfaces.values(), key=len))
    throughput = {}
    for step in steps_done:
        drawn = first_commit_after(times, step['answered'])
        if drawn is None:
            raise RuntimeError(f'{terminal}: no commit after the {step["kind"]} output')
        throughput[step['kind']] = dict(step, drawn=drawn, seconds=drawn - step['start'],
                                        mb_per_s=step['bytes'] / (drawn - step['start']) / 1e6)
    result = {'terminal': terminal, 'version': tl.version(terminal, binary_dir), 'repeat': repeat,
              'width': width, 'height': height, 'scrollback': scrollback, 'rows': rows, 'amount_mib': amount,
              'load_average': os.getloadavg()[0], 'throughput': throughput, 'memory': memory}
    nb.write_json(result_path, result)
    print(json.dumps({'run': name, **{k: round(v['mb_per_s'], 1) for k, v in throughput.items()},
                      **{k: round(v['pss_kib'] / 1024, 1) for k, v in memory.items()}}), flush=True)
    return result


def run_doomfire(terminal, output, root, binary_dir, width, height, settings, doomfire, seconds, repeat):
    """The DOOM-fire session of one round: the frames that the program wrote in @p seconds."""
    name = f'{terminal}-doomfire-r{repeat}'
    result_path = output / f'{name}.json'
    fire = output / f'{name}.fire.json'
    # DOOM-fire reads the size of the terminal once: it starts when the window is full screen.
    program = ['env', f'DOOMFIRE_SECONDS={seconds}', f'DOOMFIRE_RESULT={fire}', 'sh', '-c', f'sleep {SETTLE_S}; exec "$0"',
               str(doomfire)]
    with Session(terminal, name, output, root, binary_dir, width, height, settings, program, False) as session:
        nb.wait_until(lambda: fire.exists() or not session.alive(), seconds + 120,
                      f'{terminal}: DOOM-fire did not end')
        if not fire.exists():
            raise RuntimeError(f'{terminal} ended; see {output / (name + ".terminal.log")}')
        time.sleep(.2)
    counts = json.loads(fire.read_text())
    result = {'terminal': terminal, 'version': tl.version(terminal, binary_dir), 'repeat': repeat,
              'load_average': os.getloadavg()[0], **counts,
              'fps': counts['frames'] / counts['seconds'],
              'cells_per_s': counts['frames'] * counts['cols'] * counts['rows'] / counts['seconds']}
    nb.write_json(result_path, result)
    print(json.dumps({'run': name, 'fps': round(result['fps'], 1), 'grid': f'{counts["cols"]}x{counts["rows"]}'}),
          flush=True)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('build', type=Path, help='the build directory of Afterglow')
    parser.add_argument('output', type=Path)
    parser.add_argument('--doomfire', type=Path, required=True, help='doomfire of doomfire/build.sh')
    parser.add_argument('--terminals', nargs='+', choices=tl.TERMINALS, default=list(tl.TERMINALS))
    parser.add_argument('--rounds', type=int, default=3)
    parser.add_argument('--size', default='1920x1080')
    parser.add_argument('--font', default='Monaspace Neon Var')
    parser.add_argument('--font-size', type=int, default=11)
    parser.add_argument('--scrollback', type=int, default=100000, help='lines; Alacritty takes at most 100000')
    parser.add_argument('--mib', type=int, default=64, help='MiB of each kind of output')
    parser.add_argument('--doomfire-seconds', type=int, default=15)
    parser.add_argument('--private-bus', action='store_true', help=argparse.SUPPRESS)
    args = parser.parse_args()
    if not 1 <= args.rounds <= 10 or not 1 <= args.mib <= 1024 or not 1000 <= args.scrollback <= 100000:
        parser.error('Rounds, MiB or scrollback are outside supported limits')
    width, height = map(int, args.size.split('x'))
    if not args.private_bus:
        with tempfile.TemporaryDirectory(prefix='afterglow-compare-bus-') as temp:
            nb.bus_config(Path(temp) / 'bus.conf')
            return subprocess.call(['dbus-run-session', '--config-file', str(Path(temp) / 'bus.conf'), '--',
                                    sys.executable, __file__, *sys.argv[1:], '--private-bus'])
    binary_dir = (args.build / 'afterglow').resolve(strict=True)
    doomfire = args.doomfire.resolve(strict=True)
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    if any(output.glob('*-r*.json')):
        parser.error('Output contains earlier runs; select an empty directory')
    missing = [t for t in args.terminals if not t.startswith('afterglow') and not shutil.which(t.split('-')[-1])]
    if missing:
        parser.error(f'Not installed: {" ".join(missing)}')
    settings = (args.font, args.font_size, args.scrollback)
    nb.write_json(output / 'environment.json', {
        'cpu': nb.command(['lscpu']), 'gpu_devices': nb.command(['sh', '-c', 'lspci | grep -Ei "vga|3d|display"']),
        'kernel': os.uname().release, 'compositor': nb.command(['kwin_wayland', '--version']),
        'commit': nb.command(['git', 'rev-parse', 'HEAD'], REPO), 'size': [width, height],
        'font': nb.command(['fc-match', args.font]), 'font_size': args.font_size, 'scrollback': args.scrollback,
        'mib': args.mib, 'rounds': args.rounds, 'doomfire_seconds': args.doomfire_seconds,
        'doomfire_commit': nb.command(['git', 'rev-parse', 'HEAD'], doomfire.parent / 'src')})
    results = []
    with tempfile.TemporaryDirectory(prefix='agc-') as temp:
        for repeat in range(1, args.rounds + 1):
            for terminal in args.terminals:
                results.append(run_output(terminal, output, Path(temp), binary_dir, width, height, settings,
                                          args.mib, args.scrollback, repeat))
                nb.write_json(output / 'results.json', results)
                results.append(run_doomfire(terminal, output, Path(temp), binary_dir, width, height, settings,
                                            doomfire, args.doomfire_seconds, repeat))
                nb.write_json(output / 'results.json', results)


if __name__ == '__main__':
    sys.exit(main())
