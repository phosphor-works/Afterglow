#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later
"""Reproducible Phosphor scene renders and per-process GPU memory sampling.

Build afterglow_renderpng with AFTERGLOW_BUILD_TOOLS=ON. Timings include CPU
submission and synchronous GPU readback, not presentation or input latency.
GPU memory comes from nvidia-smi, else from the DRM fdinfo of the process
(the VRAM of each DRM client of amdgpu, i915, xe and other DRM drivers).
"""
import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import time
import xml.etree.ElementTree as ET

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('binary', type=Path)
parser.add_argument('output', type=Path)
# The recorded scene numbers were taken with this font, not the fontconfig monospace.
parser.add_argument('--family', default='Monaspace Neon Var', help='font family (default: %(default)s)')
args = parser.parse_args()
repo = Path(__file__).resolve().parents[2]
out = args.output.resolve(); out.mkdir(parents=True, exist_ok=True)
config = out / 'config/phosphor-works/afterglow/shaders'
shutil.copytree(repo / 'examples/phosphor/shaders', config, dirs_exist_ok=True)
# The example packs that the scenes use.
for pack in ['feedback-glow', 'mesh-reactor']:
    shutil.copytree(repo / 'examples/shaders' / pack, config / pack, dirs_exist_ok=True)
source = out / 'input.ansi'
source.write_text('\x1b[38;2;100;228;242mPHOSPHOR / REACTIVE SCENE\x1b[0m\r\n\r\n' +
    ''.join(f'  [{i:02d}]  build / render / verify    \x1b[32mPASS\x1b[0m\r\n' for i in range(24)) +
    '\r\nuser@afterglow ~/Projects $ ')


def drm_vram_mib(pid):
    """The VRAM of the DRM clients of PID in MiB, from /proc/PID/fdinfo, or None."""
    clients = {}
    for info in Path(f'/proc/{pid}/fdinfo').glob('*'):
        try:
            fields = dict(line.split(':', 1) for line in info.read_text().splitlines() if ':' in line)
        except OSError:
            continue
        client = fields.get('drm-client-id', '').strip()
        # drm-memory-vram is the older key, drm-resident-vram the newer one.
        value = fields.get('drm-resident-vram', fields.get('drm-memory-vram', '')).split()
        if client and len(value) == 2:
            scale = {'KiB': 1 / 1024, 'MiB': 1, 'GiB': 1024}.get(value[1])
            if scale:
                clients[client] = int(value[0]) * scale
    return round(sum(clients.values())) if clients else None


def nvidia_mib(pid):
    """The graphics memory of PID in MiB from nvidia-smi, or None."""
    xml = subprocess.check_output(['nvidia-smi', '-q', '-x'], timeout=5, stderr=subprocess.DEVNULL)
    for item in ET.fromstring(xml).findall('.//process_info'):
        if item.findtext('pid') == str(pid):
            value = item.findtext('used_memory', '')
            if value.endswith(' MiB'):
                return int(value.split()[0])
    return None


env = dict(os.environ, XDG_CONFIG_HOME=str(out / 'config'))
results = []
full = ['--background-shader','phosphor-field','--background-shader','phosphor-lens',
        '--text-shader','phosphor-emission','--cursor-shader','phosphor-cursor','--pane-shader','phosphor-frame']
# The launcher's --mesh scene: the mesh reactor in linear light, then the Phosphor lens and chains.
mesh = ['--background-shader','mesh-reactor','--param','mesh-reactor:linearOutput=1','--background-shader','phosphor-lens',
        '--text-shader','phosphor-emission','--cursor-shader','phosphor-cursor','--pane-shader','phosphor-frame']
for pixels in ['1920x1080', '3840x2160']:
    for name, extra, frames in [
        ('plain',[],32),
        ('field-baseline-repeat',['--background-shader','phosphor-field','--param','phosphor-field:quality=1'],12),
        ('quiet',full+['--param','phosphor-field:quality=0','--param','phosphor-field:intensity=.75','--param','phosphor-field:audioStrength=.5','--param','phosphor-field:historyStrength=.5'],32),
        ('balanced',full+['--param','phosphor-field:quality=1'],32),
        ('cinematic',full+['--param','phosphor-field:quality=2','--param','phosphor-field:intensity=1.15','--param','phosphor-field:audioStrength=1.2'],32),
        ('balanced-feedback',full+['--param','phosphor-field:quality=1','--text-shader','feedback-glow'],32),
        ('mesh-reactor',['--background-shader','mesh-reactor'],32),
        ('mesh-scene',mesh,32),
        ('mesh-scene-split',mesh+['--split'],32),
    ]:
        stem = pixels+'-'+name
        # Two panes side by side share the same total frame size (and a 2-pixel divider).
        width, height = map(int, pixels.split('x'))
        size = f'{(width-2)//2}x{height}' if '--split' in extra else pixels
        cmd = [str(args.binary.resolve()),'--pixels',size,'--cols','120','--rows','40','--family',args.family,
               '--frames',str(frames),'--last-only','--timings','--time','10',
               '--audio-bands','.5,.3,.2','--scrollback-lines','5000'] + extra + [str(source),str(out/(stem+'.png'))]
        memory = []
        with (out/(stem+'.log')).open('w') as log:
            process = subprocess.Popen(cmd, env=env, stdout=log, stderr=subprocess.STDOUT)
            while process.poll() is None:
                try:
                    value = nvidia_mib(process.pid)
                except (OSError, subprocess.SubprocessError, ET.ParseError):
                    value = drm_vram_mib(process.pid)
                if value is not None: memory.append(value)
                time.sleep(.1)
            if process.returncode: raise RuntimeError((out/(stem+'.log')).read_text())
        text = (out/(stem+'.log')).read_text()
        p50,p95 = re.search(r'p50 ([\d.]+) ms; p95 ([\d.]+) ms',text).groups()
        mean = re.search(r'render \+ readback ([\d.]+) ms/frame',text).group(1)
        result = dict(case=stem,frames_after_warmup=frames-1,p50_ms=float(p50),p95_ms=float(p95),mean_ms=float(mean),
                      gpu_peak_mib=max(memory) if memory else None,gpu_samples=len(memory),command=cmd)
        results.append(result); (out/'results.json').write_text(json.dumps(results,indent=2)+'\n')
        print(json.dumps({k:v for k,v in result.items() if k!='command'}),flush=True)
