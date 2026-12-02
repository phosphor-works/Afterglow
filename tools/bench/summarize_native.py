#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later
"""Archive a completed native benchmark and summarize variation between runs."""
import argparse
from collections import defaultdict
import gzip
import json
from pathlib import Path
import statistics


def spread(values):
    values = [value for value in values if value is not None]
    if not values:
        return {'count': 0}
    return {'count': len(values), 'median': statistics.median(values),
            'min': min(values), 'max': max(values)}


def accounting(case, runs):
    """The CPU of each role of the path between the measure and done phases, and
    the memory of each role at each phase, from the runner's process samples."""
    roles = sorted({role for run in runs for role in run.get('accounting', {}).get('cpu_ms', {})})
    case['role_cpu_percent_one_core'] = {
        role: spread([run['accounting'].get('cpu_percent_one_core', {}).get(role, 0) for run in runs])
        for role in roles}
    case['role_system_cpu_percent_one_core'] = {
        role: spread([run['accounting'].get('system_cpu_percent_one_core', {}).get(role) for run in runs])
        for role in roles}
    case['role_context_switches_per_second'] = {
        role: {kind: spread([run['accounting'].get('context_switches_per_second', {}).get(role, {}).get(kind)
                             for run in runs])
               for kind in ('voluntary_ctxt_switches', 'nonvoluntary_ctxt_switches')}
        for role in roles}
    phases = sorted({phase for run in runs for phase in run.get('accounting', {}).get('phases', {})})
    case['role_memory_mib'] = {
        phase: {
            role: {name.lower(): spread([
                run['accounting']['phases'].get(phase, {}).get('roles', {}).get(role, {}).get(name + '_kib', 0) / 1024
                for run in runs]) for name in ('Rss', 'Pss', 'Private_Dirty')}
            for role in sorted({role for run in runs
                                for role in run['accounting']['phases'].get(phase, {}).get('roles', {})})}
        for phase in phases}
    # The frames of a session pane: what the daemon sent and what the window
    # read, in each interval between two phases.
    for source, key in (('daemon_frames', lambda run: run.get('accounting', {}).get('daemon_frames', {})),
                        ('mux_window', lambda run: run.get('mux_window', {}))):
        intervals = sorted({interval for run in runs for interval in key(run)})
        if intervals:
            case[source] = {
                interval: {name: spread([key(run).get(interval, {}).get(name) for run in runs])
                           for name in sorted({name for run in runs for name in key(run).get(interval, {})})}
                for interval in intervals}
    case['load_average_1min'] = spread([
        phase['loadavg'][0] for run in runs for phase in run.get('accounting', {}).get('phases', {}).values()])


def summarize(environment, results):
    if not environment.get('finished_utc') or not results:
        raise ValueError('The benchmark has not completed')
    groups = defaultdict(list)
    for result in results:
        # The panes of the rendering cases are their snapshot panes too.
        key = (result.get('path', 'local'), result['width'], result['height'], result['case'],
               result.get('variant'), result.get('history_rows', 0),
               result.get('snapshot_panes', result.get('panes', 1)))
        groups[key].append(result)
    cases = []
    for key, runs in groups.items():
        if sorted(run['repeat'] for run in runs) != list(range(1, environment['repeats'] + 1)):
            raise ValueError(f'Missing or duplicate repeats: {key}')
        case = dict(zip(('path', 'width', 'height', 'case', 'variant', 'history_rows', 'snapshot_panes'), key))
        case['repeats'] = len(runs)
        accounting(case, runs)
        if key[0] == 'detached':
            for name in ('history_fill_ms', 'daemon_start_ms', 'session_new_ms'):
                case[name] = spread([run.get(name) for run in runs])
            cases.append(case)
            continue
        for name in ('cpu_percent_one_core', 'wall_ms', 'history_fill_ms', 'daemon_start_ms', 'session_new_ms',
                     'window_new_ms', 'start_to_window_ms', 'start_to_first_frame_ms', 'script_load_ms'):
            case[name] = spread([run.get(name) for run in runs])
        for metric in ('frame_service', 'frame_intervals', 'terminal_gpu_elapsed',
                       'input_to_submitted_snapshot', 'input_key_to_program', 'input_program',
                       'input_program_to_content', 'input_key_to_content', 'input_content_to_submitted',
                       'input_content_since_frame', 'operation', 'attach', 'attach_to_screen',
                       'overview_frame_service', 'overview_gpu_elapsed'):
            for run in runs:
                data = run.get(metric, {'count': 0})
                if len(data.get('samples_ms', [])) != data['count']:
                    raise ValueError(f'Sample count mismatch: {key}, {metric}')
            case[metric] = {
                statistic: spread([run.get(metric, {}).get(statistic) for run in runs])
                for statistic in ('count', 'mean_ms', 'p50_ms', 'p95_ms', 'p99_ms', 'max_ms')}
        for name in ('Rss_kib', 'Pss_kib', 'Private_Dirty_kib', 'peak_rss_kib'):
            case[name] = spread([run['memory_after'].get(name) for run in runs])
        case['resident_growth_mib'] = spread([
            (run['memory_after']['Rss_kib'] - run['memory_before']['Rss_kib']) / 1024 for run in runs])
        case['operations_per_second'] = spread([
            run['operations'] * 1000 / run['wall_ms'] for run in runs])
        case['submitted_events_per_second'] = spread([
            run['frame_service']['count'] * 1000 / run['wall_ms'] for run in runs])
        case['output_mib_per_second'] = spread([
            run['pty_output']['bytes_since_first_ack'] / run['pty_output']['seconds_since_first_ack'] / 1048576
            for run in runs if run.get('pty_output', {}).get('seconds_since_first_ack', 0) > 0])
        # What the pane programs of the image and transfer cases timed.
        case['image_round_trip_ms'] = spread([
            statistics.median(run['pty_output']['round_trip_ms']) for run in runs
            if run.get('pty_output', {}).get('round_trip_ms')])
        case['transfer_mib_per_second'] = spread([
            run['pty_output']['mib'] * 1000 / statistics.median(run['pty_output']['transfer_ms']) for run in runs
            if run.get('pty_output', {}).get('transfer_ms')])
        case['gpu_framebuffer_mib'] = spread([
            sample['framebuffer_mib'] for run in runs for sample in run['gpu_process_samples']])
        samples = [sample for run in runs for sample in run['gpu_process_samples']]
        case['gpu_process_sample_count'] = len(samples)
        for metric in ('sm_percent', 'memory_activity_percent'):
            case['gpu_' + metric] = spread([sample.get(metric) for sample in samples])
        if key[3].startswith('input'):
            if any(run['input_to_submitted_snapshot']['count'] != environment['input_samples'] for run in runs):
                raise ValueError(f'Missing input acknowledgements: {key}')
        cases.append(case)
    return {'schema_version': 2, 'environment': environment, 'case_runs': len(results),
            'aggregation': 'Median, minimum and maximum across per-run statistics; percentiles are not pooled. GPU allocation and activity statistics pool available external samples. Activity excludes missing values and is not time-weighted; vendor readings can repeat.',
            'cases': cases}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('input', type=Path, help='Completed benchmark output directory')
    parser.add_argument('prefix', type=Path, help='Output path prefix for .summary.json and .raw.json.gz')
    args = parser.parse_args()
    try:
        environment = json.loads((args.input / 'environment.json').read_text())
        results = json.loads((args.input / 'results.json').read_text())
        summary = summarize(environment, results)
    except (OSError, ValueError, KeyError) as error:
        parser.error(str(error))
    summary_path = Path(str(args.prefix) + '.summary.json')
    raw_path = Path(str(args.prefix) + '.raw.json.gz')
    if summary_path.exists() or raw_path.exists():
        parser.error('Output already exists')
    summary_path.parent.mkdir(parents=True, exist_ok=True)
    raw = {'schema_version': 2, 'environment': environment, 'results': results}
    raw_path.write_bytes(gzip.compress(json.dumps(raw, separators=(',', ':')).encode(), mtime=0))
    summary_path.write_text(json.dumps(summary, indent=2) + '\n')
    print(f'Saved {len(results)} case runs: {summary_path}, {raw_path}')


if __name__ == '__main__':
    main()
