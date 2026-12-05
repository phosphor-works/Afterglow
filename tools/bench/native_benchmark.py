#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later
"""Measure native terminal workloads in a headless KWin (the virtual backend), with no window on the user's desktop.

Results describe frame service, asynchronous terminal GPU timestamps, retained
memory, synthetic key-to-submitted-snapshot response and isolated Luau callbacks.
They do not measure physical keyboard-to-display latency.

Each workload runs on the paths of a pane: local (the window's own PTY), mux (a
session of a private aglow-mux daemon), ssh (the same session through
`aglow-mux proxy` over ssh to a private sshd on 127.0.0.1) and detached (the
daemon's terminal with no window). The runner samples the CPU time and memory of
each process of the path at each phase of a case, and what the daemon sent to
the window (AGLOW_MUX_STATS of aglow-mux).
"""
import argparse
import contextlib
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import platform
import pwd
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / 'afterglow/tests'))
from nested_desktop import HeadlessDesktop


def command(args, cwd=None):
    try:
        return subprocess.check_output(args, cwd=cwd, text=True, stderr=subprocess.STDOUT, timeout=10).strip()
    except (OSError, subprocess.SubprocessError) as error:
        return f'unavailable: {error}'


def bus_config(path):
    # No activation directories: unrelated portal services must not join a workload.
    path.write_text(
        '<busconfig><type>session</type><listen>unix:tmpdir=/tmp</listen><auth>EXTERNAL</auth>'
        '<policy context="default"><allow send_destination="*"/><allow receive_sender="*"/>'
        '<allow own="*"/></policy></busconfig>')


def recorded(cmd, output, config, repo):
    """The command line with the local paths replaced, so archived results name no directories."""
    replace = [(str(output), '<output>'), (str(config), '<config>'), (str(repo), '<repo>')]
    def anonymous(argument):
        for prefix, name in replace:
            if argument == prefix or argument.startswith(prefix + '/'):
                return name + argument[len(prefix):]
        return argument
    return [Path(cmd[0]).name] + [anonymous(argument) for argument in cmd[1:]]


def write_json(path, value):
    temporary = path.with_suffix(path.suffix + '.tmp')
    temporary.write_text(json.dumps(value, indent=2) + '\n')
    temporary.replace(path)


def drm_memory(pid):
    """The GPU memory of a process from the fdinfo of its DRM clients (amdgpu,
    i915, xe and others): resident VRAM and GTT in KiB, each client once."""
    clients = {}
    try:
        fds = list(Path(f'/proc/{pid}/fdinfo').iterdir())
    except OSError:
        return None
    for fd in fds:
        try:
            fields = dict(line.split(':', 1) for line in fd.read_text().splitlines() if ':' in line)
        except OSError:
            continue
        client = fields.get('drm-client-id')
        if client is None:
            continue
        def kib(key):
            value = fields.get(key, '').split()
            if not value:
                return 0
            return int(value[0]) * {'KiB': 1, 'MiB': 1024, 'GiB': 1048576}.get(value[1] if len(value) > 1 else 'KiB', 1)
        clients[client.strip()] = {'vram_kib': kib('drm-memory-vram'), 'gtt_kib': kib('drm-memory-gtt')}
    if not clients:
        return None
    return {key: sum(c[key] for c in clients.values()) for key in ('vram_kib', 'gtt_kib')}


def gpu_sample(pid):
    samples = []
    if not shutil.which('nvidia-smi'):
        memory = drm_memory(pid)
        if memory:
            samples.append({'framebuffer_mib': memory['vram_kib'] / 1024, 'gtt_mib': memory['gtt_kib'] / 1024})
        return samples
    text = command(['nvidia-smi', 'pmon', '-s', 'um', '-c', '1'])
    for line in text.splitlines():
        parts = line.split()
        if len(parts) >= 12 and parts[1] == str(pid):
            def number(i):
                return float(parts[i]) if parts[i] != '-' else None
            samples.append({'gpu': int(parts[0]), 'sm_percent': number(3),
                            'memory_activity_percent': number(4), 'framebuffer_mib': number(9)})
    return samples


TICK_MS = 1000 / os.sysconf('SC_CLK_TCK')
PATHS = ('local', 'mux', 'ssh', 'detached')
# The cases of each path. The scripts case does not use a pane, and the attach
# case needs a session. A detached session has no window to draw, scroll,
# resize or type in. The renderer draws the same frames on each path, so the
# rendering cases (shader, panes, overview) have the local path only.
PATH_CASES = {'local': {'idle', 'idle-blink', 'scroll', 'wheel', 'resize', 'history', 'input', 'input-load',
                        'input-flood', 'scripts', 'shader', 'panes', 'overview', 'image', 'transfer'},
              'mux': {'idle', 'idle-blink', 'scroll', 'wheel', 'attach', 'resize', 'history', 'input', 'input-load',
                      'input-flood', 'image', 'transfer'},
              'detached': {'idle', 'history'}}
PATH_CASES['ssh'] = PATH_CASES['mux']


def processes():
    """Each process of this user: its parent, its name and its CPU time in milliseconds, all of it and in the
    kernel (system calls such as the reads and writes of sockets and PTYs, and the copies that they make)."""
    table = {}
    for entry in Path('/proc').iterdir():
        if not entry.name.isdigit():
            continue
        try:
            text = (entry / 'stat').read_text()
        except OSError:
            continue
        # The name is between the first "(" and the last ")", and can hold spaces.
        name = text[text.index('(') + 1:text.rindex(')')]
        fields = text[text.rindex(')') + 2:].split()
        table[int(entry.name)] = {'ppid': int(fields[1]), 'name': name,
                                  'cpu_ms': (int(fields[11]) + int(fields[12])) * TICK_MS,
                                  'system_ms': int(fields[12]) * TICK_MS}
    return table


def descendants(table, root):
    children = {}
    for pid, info in table.items():
        children.setdefault(info['ppid'], []).append(pid)
    found, stack = [], [root]
    while stack:
        pid = stack.pop()
        if pid in table:
            found.append(pid)
            stack.extend(children.get(pid, []))
    return found


def rollup(pid):
    values = {}
    try:
        for line in Path(f'/proc/{pid}/smaps_rollup').read_text().splitlines():
            parts = line.split()
            if len(parts) >= 2 and parts[0] in ('Rss:', 'Pss:', 'Private_Dirty:'):
                values[parts[0][:-1] + '_kib'] = int(parts[1])
    except OSError:
        pass
    return values


def switches(pid):
    """The context switches of a process: each time that it waited (voluntary), as for a socket or a PTY with
    nothing to read, and each time that the scheduler took the CPU from it."""
    values = {}
    try:
        tasks = list(Path(f'/proc/{pid}/task').iterdir())
    except OSError:
        return values
    # Each thread counts its own.
    for task in tasks:
        try:
            lines = (task / 'status').read_text().splitlines()
        except OSError:
            continue
        for line in lines:
            if line.startswith(('voluntary_ctxt_switches:', 'nonvoluntary_ctxt_switches:')):
                name, value = line.split(':')
                values[name] = values.get(name, 0) + int(value)
    return values


def account(roots):
    """The processes of a path by role: window (the benchmark and its helpers),
    daemon (aglow-mux and its helpers), transport (ssh, sshd, the login shell
    and aglow-mux proxy) and workload (the pane programs)."""
    table = processes()
    sample = {'monotonic_s': time.monotonic(), 'loadavg': os.getloadavg(), 'processes': {}}
    for role, root in roots.items():
        if root is None:
            continue
        for pid in descendants(table, root):
            info = table[pid]
            if role == 'transport':
                kind = 'transport'
            elif pid == root:
                kind = role
            elif info['name'] == 'ssh':
                kind = 'transport'
            elif info['name'].startswith('aglow-mux'):
                kind = role
            else:
                kind = 'workload'
            sample['processes'][str(pid)] = dict(info, role=kind, **rollup(pid), **switches(pid))
    return sample


def accounting_summary(samples, first, last):
    """CPU per role between phases @p first and @p last, and memory per role at each phase."""
    start, end = samples.get(first), samples.get(last)
    result = {'phases': {}}
    for name, sample in samples.items():
        roles = {}
        for info in sample['processes'].values():
            role = roles.setdefault(info['role'], {'processes': 0, 'Rss_kib': 0, 'Pss_kib': 0, 'Private_Dirty_kib': 0})
            role['processes'] += 1
            for key in ('Rss_kib', 'Pss_kib', 'Private_Dirty_kib'):
                role[key] += info.get(key, 0)
        result['phases'][name] = {'roles': roles, 'loadavg': sample['loadavg']}
    if start and end:
        wall = (end['monotonic_s'] - start['monotonic_s']) * 1000
        cpu, system, waits = {}, {}, {}
        for pid, info in end['processes'].items():
            earlier = start['processes'].get(pid, {})
            role = info['role']
            cpu[role] = cpu.get(role, 0) + info['cpu_ms'] - earlier.get('cpu_ms', 0)
            system[role] = system.get(role, 0) + info.get('system_ms', 0) - earlier.get('system_ms', 0)
            for key in ('voluntary_ctxt_switches', 'nonvoluntary_ctxt_switches'):
                counts = waits.setdefault(role, {})
                counts[key] = counts.get(key, 0) + info.get(key, 0) - earlier.get(key, 0)
        result['wall_ms'] = wall
        result['cpu_ms'] = cpu
        result['cpu_percent_one_core'] = {role: 100 * value / wall for role, value in cpu.items()} if wall else {}
        result['system_cpu_percent_one_core'] = {role: 100 * value / wall for role, value in system.items()} if wall else {}
        result['context_switches_per_second'] = {
            role: {key: value * 1000 / wall for key, value in counts.items()} for role, counts in waits.items()} if wall else {}
    # The frames that the daemon sent between each two phases that follow.
    names = list(samples)
    frames = {}
    for first, last in zip(names, names[1:]):
        a, b = samples[first].get('daemon_frames'), samples[last].get('daemon_frames')
        if a is None or b is None:
            continue
        delta = {key: b[key] - a[key] for key in b}
        delta['encode_ms'] = delta.pop('encode_ns') / 1e6
        delta['bytes_per_frame'] = delta['bytes'] / delta['frames'] if delta['frames'] else 0
        seconds = samples[last]['monotonic_s'] - samples[first]['monotonic_s']
        delta['frames_per_s'] = delta['frames'] / seconds if seconds > 0 else 0
        frames[f'{first}_{last}'] = delta
    if frames:
        result['daemon_frames'] = frames
    return result


def free_port():
    with socket.socket() as probe:
        probe.bind(('127.0.0.1', 0))
        return probe.getsockname()[1]


def wait_until(condition, timeout, what):
    deadline = time.monotonic() + timeout
    while not condition():
        if time.monotonic() > deadline:
            raise TimeoutError(what)
        time.sleep(.02)


class PrivateSsh:
    """An sshd of this user on 127.0.0.1, with its own host key, client key,
    known hosts and configuration. ssh runs with -F, so it reads nothing in ~/.ssh,
    and without an agent."""

    def __init__(self, root):
        self.root = root
        self.process = None

    def __enter__(self):
        sshd, keygen = shutil.which('sshd') or '/usr/bin/sshd', shutil.which('ssh-keygen')
        if not keygen or not Path(sshd).exists() or not shutil.which('ssh'):
            raise RuntimeError('The ssh path needs ssh, sshd and ssh-keygen')
        self.root.mkdir(mode=0o700)
        for key in ('host', 'client'):
            subprocess.run([keygen, '-q', '-t', 'ed25519', '-N', '', '-f', str(self.root / key)], check=True)
        (self.root / 'authorized_keys').write_text((self.root / 'client.pub').read_text())
        self.port = free_port()
        user = pwd.getpwuid(os.getuid()).pw_name
        (self.root / 'sshd_config').write_text('\n'.join([
            f'Port {self.port}', 'ListenAddress 127.0.0.1', f'HostKey {self.root / "host"}',
            f'PidFile {self.root / "sshd.pid"}', f'AuthorizedKeysFile {self.root / "authorized_keys"}',
            'PasswordAuthentication no', 'KbdInteractiveAuthentication no', 'UsePAM no', 'StrictModes no',
            f'AllowUsers {user}', 'PrintMotd no', 'X11Forwarding no', 'AllowAgentForwarding no', '']))
        host_key = (self.root / 'host.pub').read_text().split()
        (self.root / 'known_hosts').write_text(f'[127.0.0.1]:{self.port} {host_key[0]} {host_key[1]}\n')
        (self.root / 'ssh_config').write_text('\n'.join([
            'Host benchmark', '  HostName 127.0.0.1', f'  Port {self.port}', f'  User {user}',
            f'  IdentityFile {self.root / "client"}', '  IdentitiesOnly yes', '  IdentityAgent none',
            f'  UserKnownHostsFile {self.root / "known_hosts"}', '  GlobalKnownHostsFile /dev/null',
            '  StrictHostKeyChecking yes', '  BatchMode yes', '  ControlMaster no', '  ControlPath none',
            '  ForwardAgent no', '  ForwardX11 no', '']))
        self.log = (self.root / 'sshd.log').open('w')
        self.process = subprocess.Popen([sshd, '-D', '-e', '-f', str(self.root / 'sshd_config')],
                                        stdout=self.log, stderr=subprocess.STDOUT, start_new_session=True)
        def listening():
            if self.process.poll() is not None:
                raise RuntimeError(f'sshd ended; see {self.root / "sshd.log"}')
            with socket.socket() as probe:
                return probe.connect_ex(('127.0.0.1', self.port)) == 0
        wait_until(listening, 10, 'sshd did not listen')
        return self

    def command(self):
        return [shutil.which('ssh'), '-F', str(self.root / 'ssh_config'), 'benchmark']

    def __exit__(self, *_):
        if self.process and self.process.poll() is None:
            os.killpg(self.process.pid, signal.SIGTERM)
            self.process.wait(timeout=10)
        self.log.close()


def private_environment(env):
    """@p env without the variables that lead to the user's Afterglow, mux daemon or tmux."""
    env = dict(env)
    for name in ('AFTERGLOW_SOCKET', 'AFTERGLOW_PANE_ID', 'AFTERGLOW_SESSION', 'TMUX', 'TMUX_PANE', 'SSH_AUTH_SOCK'):
        env.pop(name, None)
    return env


class PrivateDaemon:
    """An aglow-mux of the runner, with runtime and state directories of its own, and one
    session "benchmark" that runs @p program. The directories are short paths under /tmp,
    because a socket path has at most 107 bytes."""

    def __init__(self, binary_dir, config, program, log_path):
        self.binary_dir, self.config, self.program, self.log_path = binary_dir, config, program, log_path

    def __enter__(self):
        self.root = Path(tempfile.mkdtemp(prefix='agb-', dir='/tmp'))
        self.runtime, self.state = self.root / 'run', self.root / 'state'
        self.runtime.mkdir(mode=0o700)
        self.state.mkdir(mode=0o700)
        self.env = private_environment(dict(os.environ, XDG_RUNTIME_DIR=str(self.runtime),
                                            XDG_STATE_HOME=str(self.state), XDG_CONFIG_HOME=str(self.config)))
        self.log = self.log_path.open('w')
        self.stats = self.root / 'frames.json'
        begin = time.monotonic()
        self.process = subprocess.Popen([str(self.binary_dir / 'aglow-mux')],
                                        env=dict(self.env, AGLOW_MUX_STATS=str(self.stats)), stdout=self.log,
                                        stderr=subprocess.STDOUT, start_new_session=True)
        def listening():
            if self.process.poll() is not None:
                raise RuntimeError(f'aglow-mux ended; see {self.log_path}')
            return any((self.runtime / 'aglow-mux').glob('*'))
        wait_until(listening, 15, 'aglow-mux did not listen')
        # The start of the daemon until its socket exists (in steps of the
        # wait), and the start of a session with its program.
        self.start_ms = (time.monotonic() - begin) * 1000
        begin = time.monotonic()
        subprocess.run([str(self.binary_dir / 'afterglow'), 'mux', 'new', '--detach', '--name', 'benchmark', '--',
                        *self.program], env=self.env, stdout=self.log, stderr=subprocess.STDOUT, check=True,
                       timeout=30)
        self.session_ms = (time.monotonic() - begin) * 1000
        return self

    def frames(self):
        """What the daemon sent to its windows until now: SIGUSR1 writes the counts."""
        self.stats.unlink(missing_ok=True)
        self.process.send_signal(signal.SIGUSR1)
        wait_until(self.stats.exists, 10, f'aglow-mux wrote no counts; see {self.log_path}')
        return json.loads(self.stats.read_text())

    def proxy(self, ssh):
        """The proxy command of the ssh path: the login shell of the private sshd runs
        aglow-mux proxy with the directories of this daemon."""
        return ssh.command() + ['env', f'XDG_RUNTIME_DIR={self.runtime}', f'XDG_STATE_HOME={self.state}',
                                str(self.binary_dir / 'aglow-mux')]

    def __exit__(self, *_):
        if self.process.poll() is None:
            # The daemon ends its sessions and their programs.
            self.process.terminate()
            try:
                self.process.wait(timeout=10)
            except subprocess.TimeoutExpired:
                os.killpg(self.process.pid, signal.SIGKILL)
                self.process.wait()
        self.log.close()
        shutil.rmtree(self.root, ignore_errors=True)


def case_config(config, mode):
    """The configuration that `afterglow mux new` reads: the history limit of the
    session's terminal, and the blink of the idle-blink case."""
    path = config / 'phosphor-works/afterglow/config.json'
    path.parent.mkdir(parents=True, exist_ok=True)
    write_json(path, {'Terminal': {'scrollback': 1000000, 'cursorBlink': mode == 'idle-blink',
                                   'shellIntegration': 'disabled'}})


# The file and the password of the transfer case, as nativebench.cpp has them.
TRANSFER_MIB = 64
TRANSFER_PASSWORD = 'afterglow-benchmark'


def pane_program(mode, history, result_path, aglow=None, variant=None):
    child = str(REPO / 'tools/bench/pty_workload.py')
    if mode.startswith('input'):
        return ['python3', child, mode, str(result_path)]
    if mode == 'image':
        return ['python3', child, 'image', str(result_path), '1920', '1080']
    if mode == 'transfer':
        return ['python3', child, 'transfer', str(result_path), str(aglow), str(TRANSFER_MIB), TRANSFER_PASSWORD,
                variant]
    return ['python3', child, 'fill', str(result_path), str(0 if mode.startswith('idle') else history)]


def stop(process):
    if process.poll() is None:
        os.killpg(process.pid, signal.SIGTERM)
        try:
            process.wait(timeout=10)
        except subprocess.TimeoutExpired:
            os.killpg(process.pid, signal.SIGKILL)
            process.wait()


# The packs of each variant of the shader case: the Shaders settings, and the
# folders of example packs that the case copies to the user's shader folder.
# Each pack is in a chain that its README names. "phosphor" is the scene of the
# Phosphor example, with the chains of its config.
SHADER_VARIANTS = {
    'none': ({}, []),
    'bloom': ({'window': ['bloom']}, []),
    'cursor-trail': ({'pane': ['cursor-trail']}, []),
    'phosphor-depths': ({'window': ['phosphor-depths']}, []),
    'crt-curve': ({'window': ['crt-curve']}, ['examples/shaders/crt-curve']),
    'feedback-glow': ({'pane': ['feedback-glow']}, ['examples/shaders/feedback-glow']),
    'depth-trails': ({'background': ['depth-trails']}, ['examples/shaders/depth-trails']),
    'orrery': ({'background': ['orrery']}, ['examples/shaders/orrery']),
    'mesh-reactor': ({'background': ['mesh-reactor']}, ['examples/shaders/mesh-reactor']),
    'phosphor': (None, ['examples/phosphor/shaders']),
    # Script graphs: no packs, and the example script of GRAPH_SCRIPTS.
    'load-glow': ({}, []),
    'window-drift': ({}, []),
}
# The variants of the shader case that measure a render graph of an example
# script: the script, which the case copies to the scripts folder, and the
# command that makes its graph on the pane.
GRAPH_SCRIPTS = {
    'load-glow': ('examples/scripts/load-glow.luau', 'load-glow.load-glow'),
    'window-drift': ('examples/scripts/window-drift.luau', 'window-drift.window-drift'),
}
# The packs of the overview case: Shaders.overview.
OVERVIEW_PACKS = {'phosphor-overview': [], 'plain-overview': [], 'pane-deck': ['examples/shaders/pane-deck']}
# The variants of the panes case: Shaders.paneEffects. Each pane says that its
# shell is on another host, so that the pack marks every pane in each frame;
# 'off' draws the same panes with no pane effects.
PANE_EFFECTS = {'phosphor-panes': 'phosphor-panes', 'plain-panes': 'plain-panes', 'off': ''}
# The variants of the wheel case: Animation.scroll on (the view eases) and off
# (the view moves by whole rows at once).
WHEEL_ANIMATION = {'eased': 1, 'immediate': 0}


def case_shaders(config, mode, variant):
    """The Shaders settings of a rendering case, after its example packs are in
    the shader folder beside the case's config.json in @p config. None for the
    other cases."""
    if mode not in ('shader', 'overview', 'panes'):
        return None
    if mode == 'panes':
        return {'paneEffects': PANE_EFFECTS[variant]}
    if mode == 'overview':
        shaders, folders = {'overview': variant}, OVERVIEW_PACKS[variant]
    else:
        shaders, folders = SHADER_VARIANTS[variant]
    target = config / 'shaders'
    for folder in folders:
        source = REPO / folder
        # A folder of packs (the Phosphor example), or one pack.
        if (source / 'metadata.json').exists():
            shutil.copytree(source, target / source.name, dirs_exist_ok=True)
        else:
            shutil.copytree(source, target, dirs_exist_ok=True)
    if shaders is None:
        example = json.loads((REPO / 'examples/phosphor/config/phosphor.json').read_text())['Shaders']
        shaders = {key: example[key] for key in ('background', 'text', 'cursor', 'pane', 'window') if key in example}
    return shaders


def aglow(binary):
    """The aglow of the build of @p binary, beside it in BUILD/afterglow."""
    return binary.parent / 'aglow'


def run_window_case(binary, output, config_root, case, path, width, height, repeat, duration, samples, ssh,
                    window_history=None, variant=None):
    mode, history, panes = case
    label = f'{mode}-{variant}' if variant else mode
    name = f'{path}-{width}x{height}-{label}-h{history}-p{panes}-r{repeat}'
    result_path = output / (name + '.json')
    config = config_root / name
    config.mkdir()
    shaders = case_shaders(config, mode, variant)
    # The cache folder is the runner's, shared by the cases of one size: the
    # user's caches take no part.
    env = private_environment(dict(
        os.environ, XDG_CONFIG_HOME=str(config), XDG_CACHE_HOME=str(config_root / 'cache'),
        QT_QUICK_CONTROLS_STYLE='Basic',
        QT_QPA_PLATFORMTHEME='generic', QT_LOGGING_RULES='*.debug=false',
        QT_SCALE_FACTOR='1', QT_SCREEN_SCALE_FACTORS='', QT_AUTO_SCREEN_SCALE_FACTOR='0'))
    cmd = [str(binary), '--case', mode, '--output', str(result_path), '--config', str(config / 'config.json'),
           '--repo', str(REPO), '--child', str(REPO / 'tools/bench/pty_workload.py'),
           '--width', str(width), '--height', str(height), '--duration', str(duration),
           '--history', str(history), '--panes', str(panes), '--samples', str(samples),
           '--path', path, '--accounting', '--aglow', str(aglow(binary))]
    if window_history is not None:
        cmd += ['--window-history', str(window_history)]
    if shaders is not None:
        cmd += ['--shaders', json.dumps(shaders)]
    if mode == 'shader' and variant in GRAPH_SCRIPTS:
        script, command = GRAPH_SCRIPTS[variant]
        (config / 'scripts').mkdir(exist_ok=True)
        shutil.copy(REPO / script, config / 'scripts')
        cmd += ['--graph-command', command]
    if mode == 'transfer':
        cmd += ['--transfer-data', variant]
    if mode == 'wheel':
        cmd += ['--scroll-animation', str(WHEEL_ANIMATION[variant])]
    if mode == 'panes':
        cmd += ['--pane-away']
    gpu = []
    samples_by_phase = {}
    start = time.monotonic()
    with contextlib.ExitStack() as stack:
        daemon = None
        if path != 'local':
            case_config(config, mode)
            daemon = stack.enter_context(PrivateDaemon(binary.parent, config,
                                                       pane_program(mode, history, result_path, aglow(binary),
                                                                    variant),
                                                       output / (name + '.daemon.log')))
            cmd += ['--mux-session', 'benchmark', '--mux-runtime', str(daemon.runtime), '--mux-state', str(daemon.state)]
            if path == 'ssh':
                cmd += ['--proxy', json.dumps(daemon.proxy(ssh))]
        log = stack.enter_context((output / (name + '.log')).open('w'))
        # On CLOCK_MONOTONIC, as the benchmark's times.
        launched_ms = time.monotonic() * 1000
        process = subprocess.Popen(['dbus-run-session', '--config-file', str(config_root / 'bus.conf'), '--'] + cmd,
                                   env=env, stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
        stack.callback(stop, process)
        ack = Path(str(result_path) + '.phase.ack')
        sampled = 0
        while process.poll() is None:
            if time.monotonic() - start > 900:
                raise TimeoutError(name)
            try:
                phase = json.loads(Path(str(result_path) + '.phase.json').read_text())
            except (FileNotFoundError, json.JSONDecodeError):
                phase = {}
            if phase.get('phase') and phase['phase'] not in samples_by_phase:
                roots = {'window': phase['pid'], 'daemon': daemon.process.pid if daemon else None,
                         'transport': ssh.process.pid if path == 'ssh' else None}
                samples_by_phase[phase['phase']] = account(roots)
                if daemon:
                    samples_by_phase[phase['phase']]['daemon_frames'] = daemon.frames()
                ack.write_text(phase['phase'])
            # Twice a second: a read of DRM fdinfo walks the buffers of the
            # process, which the window's render thread then waits for.
            if phase.get('phase') == 'measure' and time.monotonic() - sampled >= .5:
                sampled = time.monotonic()
                gpu.extend(gpu_sample(phase['pid']))
            time.sleep(.02)
        if process.returncode:
            raise RuntimeError(f'{name} failed ({process.returncode}); see {output / (name + ".log")}')
    result = json.loads(result_path.read_text())
    result['repeat'] = repeat
    # The start of the window process: to the call that makes the window,
    # and to its first frame. The private bus of the case starts first.
    if result.get('first_frame_monotonic_ms'):
        result['start_to_window_ms'] = result['window_new_monotonic_ms'] - launched_ms
        result['start_to_first_frame_ms'] = result['first_frame_monotonic_ms'] - launched_ms
    for leftover in ('.source', '.received'):
        Path(str(result_path) + leftover).unlink(missing_ok=True)
    if variant:
        result['variant'] = variant
    if daemon:
        result['daemon_start_ms'], result['session_new_ms'] = daemon.start_ms, daemon.session_ms
    result['gpu_process_samples'] = gpu
    result['accounting'] = accounting_summary(samples_by_phase, 'measure', 'done')
    child = Path(str(result_path) + '.child.json')
    if child.exists():
        result['pty_output'] = json.loads(child.read_text())
    result['command'] = recorded(cmd, output, config, REPO)
    write_json(result_path, result)
    print(json.dumps({'case': name, 'cpu_percent': result['accounting'].get('cpu_percent_one_core'),
                      'frames': result['frame_service']['count'],
                      'frame_p95_ms': result['frame_service'].get('p95_ms'),
                      'rss_mib': result['memory_after'].get('Rss_kib', 0)/1024}), flush=True)
    return result


def run_detached_case(binary, output, config_root, case, repeat, duration):
    """A session with no window: the daemon's terminal alone. Idle measures the
    daemon for the duration. History measures the time and memory of the fill."""
    mode, history, panes = case
    name = f'detached-{mode}-h{history}-p{panes}-r{repeat}'
    result_path = output / (name + '.json')
    config = config_root / name
    config.mkdir()
    case_config(config, mode)
    samples_by_phase = {}
    with PrivateDaemon(binary.parent, config, pane_program(mode, history, result_path),
                       output / (name + '.daemon.log')) as daemon:
        roots = {'daemon': daemon.process.pid}
        started = {'daemon_start_ms': daemon.start_ms, 'session_new_ms': daemon.session_ms}
        fill = Path(str(result_path) + '.fill.json')
        samples_by_phase['before'] = account(roots)
        begin = time.monotonic()
        Path(str(result_path) + '.go').touch()
        wait_until(fill.exists, 600, f'{name}: the pane program did not fill the terminal')
        filled = json.loads(fill.read_text())
        filled['runner_ms'] = (time.monotonic() - begin) * 1000
        time.sleep(1)
        samples_by_phase['measure'] = account(roots)
        time.sleep(duration if mode == 'idle' else 0)
        samples_by_phase['done'] = account(roots)
    result = {'case': mode, 'path': 'detached', 'repeat': repeat, 'width': None, 'height': None,
              'history_rows': history, 'snapshot_panes': None, 'duration_requested_s': duration,
              'fill': filled, 'accounting': accounting_summary(samples_by_phase, 'measure', 'done'), **started}
    if mode == 'history':
        result['history_fill_ms'] = filled['runner_ms']
    write_json(result_path, result)
    print(json.dumps({'case': name, 'cpu_percent': result['accounting'].get('cpu_percent_one_core'),
                      'fill_ms': filled['runner_ms']}), flush=True)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('binary', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--repeats', type=int, default=3)
    parser.add_argument('--duration', type=int, default=15)
    parser.add_argument('--samples', type=int, default=100)
    parser.add_argument('--sizes', nargs='+', default=['1920x1080', '3840x2160'])
    parser.add_argument('--cases', nargs='+', choices=['idle','idle-blink','scroll','wheel','attach','resize','history',
                                                       'input','input-load','input-flood','scripts','shader','panes',
                                                       'overview','image','transfer'])
    parser.add_argument('--shaders', nargs='+', choices=list(SHADER_VARIANTS), default=list(SHADER_VARIANTS),
                        help='The variants of the shader case')
    parser.add_argument('--transfer-data', nargs='+', choices=['random', 'text'], default=['random', 'text'],
                        help='The files of the transfer case: random bytes, or the rows of a log')
    parser.add_argument('--pane-effects', nargs='+', choices=list(PANE_EFFECTS), default=list(PANE_EFFECTS),
                        help='The Shaders.paneEffects of the panes case')
    parser.add_argument('--pane-counts', nargs='+', type=int, choices=[1, 4, 16, 32, 64],
                        help='The pane counts of the panes case (all of them when not given)')
    parser.add_argument('--overview-packs', nargs='+', choices=list(OVERVIEW_PACKS), default=list(OVERVIEW_PACKS),
                        help='The packs of the overview case')
    parser.add_argument('--wheel-scroll', nargs='+', choices=list(WHEEL_ANIMATION), default=list(WHEEL_ANIMATION),
                        help='The variants of the wheel case: the scroll eased or immediate')
    parser.add_argument('--paths', nargs='+', choices=PATHS, default=list(PATHS))
    parser.add_argument('--window-history', type=int,
                        help='Mux.windowHistory of the window: the history rows that it keeps of a session pane')
    parser.add_argument('--private-bus', action='store_true', help=argparse.SUPPRESS)
    args = parser.parse_args()
    if not 1 <= args.repeats <= 10 or not 1 <= args.duration <= 120 or not 1 <= args.samples <= 1000:
        parser.error('Repeats, duration or samples are outside supported limits')
    sizes = []
    for value in args.sizes:
        try:
            w, h = map(int, value.split('x'))
            # 720 pixels fit the 75-column history rows of the benchmark at 11 points.
            if not 720 <= w <= 7680 or not 480 <= h <= 4320:
                raise ValueError()
        except ValueError:
            parser.error('Sizes must be WIDTHxHEIGHT within 720x480 and 7680x4320')
        if (w, h) in sizes:
            parser.error('Each size can be given only once')
        sizes.append((w,h))
    if not args.private_bus:
        # The nested KWin must not join the user's session bus: run on a private one.
        with tempfile.TemporaryDirectory(prefix='afterglow-benchmark-bus-') as temp:
            bus_config(Path(temp) / 'bus.conf')
            return subprocess.call(['dbus-run-session', '--config-file', str(Path(temp) / 'bus.conf'), '--',
                                    sys.executable, __file__, *sys.argv[1:], '--private-bus'])
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    if any(output.glob('*-r*.json')):
        parser.error('Output contains earlier runs; select an empty directory')
    binary = args.binary.resolve(strict=True)
    cache = binary.parents[1] / 'CMakeCache.txt' if len(binary.parents) > 1 else None
    try:
        build_type = next((line.split('=',1)[1] for line in cache.read_text().splitlines()
                           if line.startswith('CMAKE_BUILD_TYPE:')), 'unknown')
    except (AttributeError, OSError):
        build_type = 'unknown'
    try:
        diff = subprocess.run(['git','diff','HEAD'], cwd=REPO, capture_output=True, timeout=30, check=True).stdout
        diff_sha256 = hashlib.sha256(diff).hexdigest()
    except (OSError, subprocess.SubprocessError) as error:
        diff_sha256 = f'unavailable: {error}'
    metadata = {
        'started_utc': datetime.now(timezone.utc).isoformat(), 'platform': platform.platform(),
        'commit': command(['git','rev-parse','HEAD'],REPO),
        'source_status': command(['git','status','--short','--untracked-files=no'],REPO),
        'tool_sources': {str(path.relative_to(REPO)): hashlib.sha256(path.read_bytes()).hexdigest()
                         for path in sorted((REPO/'tools/bench').glob('*')) if path.is_file()},
        'source_diff_sha256': diff_sha256,
        'binary_sha256': hashlib.sha256(binary.read_bytes()).hexdigest(),
        'cpu': command(['lscpu']), 'gpu_devices': command(['sh', '-c', 'lspci | grep -Ei "vga|3d|display"']),
        'gpu': command(['nvidia-smi','--query-gpu=name,driver_version,power.limit,clocks.gr,clocks.mem','--format=csv']),
        'kernel': platform.release(), 'compositor': command(['kwin_wayland','--version']),
        'build_type': build_type,
        'paths': args.paths, 'repeats':args.repeats, 'duration_s':args.duration, 'input_samples':args.samples,
        'style':'Basic', 'platform_theme':'generic', 'opacity':1, 'scale':1,
        'note':'Headless KWin (virtual backend, one output of the window size); ordinary power management and shared GPU. No clock locking.',
    }
    write_json(output/'environment.json',metadata)
    cases = [('idle',0,1),('idle-blink',0,1),('scroll',100000,1),('scroll',1000000,1),
             ('wheel',100000,1),('wheel',1000000,1),('attach',0,1),('attach',100000,1),('attach',1000000,1),('resize',100000,1),
             ('history',0,1),('history',100000,1),('history',1000000,1),
             ('input',0,1),('input-load',0,1),('input-flood',0,1),('scripts',0,1),('scripts',0,8),('scripts',0,32),
             ('shader',1000,1),('panes',0,1),('panes',0,4),('panes',0,16),('panes',0,32),('panes',0,64),('overview',0,4),('overview',0,16),
             ('image',0,1),('transfer',0,1)]
    if args.cases:
        cases = [case for case in cases if case[0] in args.cases]
    if args.pane_counts:
        cases = [case for case in cases if case[0] != 'panes' or case[2] in args.pane_counts]
    results = []
    def record(result):
        results.append(result)
        write_json(output/'results.json',results)
        if 'font' not in metadata and 'settings' in result:
            # Record the font and settings that the benchmark set, not a fixed name.
            applied = result['settings']
            metadata['settings'] = applied
            metadata['font'] = command(['fc-match', applied.get('Font', {}).get('family', '')])
            write_json(output/'environment.json',metadata)
    def path_cases(path):
        allowed = PATH_CASES[path]
        return [case for case in cases if allowed is None or case[0] in allowed]
    window_paths = [path for path in args.paths if path != 'detached']
    with tempfile.TemporaryDirectory(prefix='afterglow-benchmark-') as temp, contextlib.ExitStack() as stack:
        ssh = stack.enter_context(PrivateSsh(Path(temp)/'ssh')) if 'ssh' in args.paths else None
        if 'detached' in args.paths:
            detached_root = Path(temp)/'detached'
            detached_root.mkdir()
            for repeat in range(1,args.repeats+1):
                for case in path_cases('detached'):
                    record(run_detached_case(binary,output,detached_root,case,repeat,args.duration))
        for width,height in sizes if window_paths else []:
            desktop_root=Path(temp)/f'desktop-{width}-{height}'
            desktop_root.mkdir()
            bus_config(desktop_root / 'bus.conf')
            with HeadlessDesktop(desktop_root,width=width,height=height) as desktop:
                # Set only this runner's environment; children use its private Wayland socket and no X display.
                previous = os.environ.copy()
                os.environ.clear()
                os.environ.update(desktop.env)
                try:
                    for repeat in range(1,args.repeats+1):
                        for path in window_paths:
                            for case in path_cases(path):
                                variants = {'shader': args.shaders, 'overview': args.overview_packs,
                                            'transfer': args.transfer_data, 'panes': args.pane_effects,
                                            'wheel': args.wheel_scroll}.get(case[0], [None])
                                for variant in variants:
                                    record(run_window_case(binary,output,desktop_root,case,path,width,height,repeat,
                                                           args.duration,args.samples,ssh,args.window_history,variant))
                finally:
                    os.environ.clear()
                    os.environ.update(previous)
    metadata['finished_utc'] = datetime.now(timezone.utc).isoformat()
    write_json(output/'environment.json',metadata)


if __name__ == '__main__':
    sys.exit(main())
