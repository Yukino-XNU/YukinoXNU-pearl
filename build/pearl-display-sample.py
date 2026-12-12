#!/usr/bin/env python3
"""Capture a finite, read-only Pearl display/Metal trace over CDC."""
import argparse
import importlib.util
import json
import os
from pathlib import Path
import re
import select
import termios
import time
import tty


def capture_uptime_window(samples):
    anchors = [sample for sample in samples
               if sample['response'].get('verb') == 'UPTIME' and
               'ns' in sample['response']]
    if not anchors or not samples:
        return None
    anchor = anchors[0]
    start = int(anchor['response']['ns'])
    end = start + round((samples[-1]['elapsed'] - anchor['elapsed']) * 1e9)
    return start, end


def phase_in_window(phase, window):
    if window is None or 't' not in phase or phase.get('ctc', -1) < 0:
        return False
    completed_ns = (phase['t'] + phase['ctc']) * 100000
    return window[0] <= completed_ns <= window[1]


def summarize_blit(samples):
    rows = [sample['response'] for sample in samples if sample.get('arg') == 'blit']
    if len(rows) < 2:
        return None
    first, last = rows[0], rows[-1]
    delta_jobs = int(last['jobs']) - int(first['jobs'])
    if delta_jobs <= 0:
        return {'jobs': 0}
    return {
        'jobs': delta_jobs,
        'avg_blit_ms': (int(last['blit_ns']) - int(first['blit_ns'])) / delta_jobs / 1e6,
        'avg_tail_ms': (int(last['tail_ns']) - int(first['tail_ns'])) / delta_jobs / 1e6,
        'avg_flush_work_ms': (int(last['flush_ns']) - int(first['flush_ns'])) / delta_jobs / 1e6,
        'blit_max_ms': int(last['blit_max_us']) / 1e3,
        'tail_max_ms': int(last['tail_max_us']) / 1e3,
        'flush_max_ms': int(last['flush_max_us']) / 1e3,
        'slice_max_ms': int(last['slice_max_us']) / 1e3,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output-prefix', type=Path, required=True)
    parser.add_argument('--seconds', type=float, default=30)
    parser.add_argument('--interval', type=float, default=.5)
    parser.add_argument('--port', type=Path, default=Path(
        '/dev/serial/by-id/usb-Apple_Inc._iPhone_0000803000000000000000000000000000000000-if01'))
    args = parser.parse_args()
    if not 1 <= args.seconds <= 300 or not .1 <= args.interval <= 5:
        parser.error('seconds must be 1..300 and interval .1..5')
    prefix = args.output_prefix
    paths = {key: Path(str(prefix) + suffix) for key, suffix in [
        ('serial', '.log'), ('samples', '.json'), ('summary', '-summary.json')]}
    if any(path.exists() for path in paths.values()):
        parser.error('output already exists')
    prefix.parent.mkdir(parents=True, exist_ok=True)
    spec = importlib.util.spec_from_file_location('pearl_control',
        Path(__file__).with_name('pearl-cdc-control.py'))
    control = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(control)
    samples, error = [], None
    marker = ('PEARL_SAMPLE_' + str(time.time_ns())).encode('ascii')
    serial_fd = control_fd = None
    began = time.monotonic()
    try:
        serial_fd = os.open(args.port, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        tty.setraw(serial_fd, termios.TCSANOW)
        os.write(serial_fd, b'loud\necho ' + marker + b'\n')
        control_fd = os.open(control.find_device(), os.O_RDWR | os.O_CLOEXEC)
        initial = control.decode(control.transfer(control_fd, 0xc0, 0x50, None))
        session = initial['session']
        seq = int(initial.get('last_seq', initial['seq']))
        with paths['serial'].open('xb') as serial:
            while time.monotonic() - began < args.seconds:
                delay = max(0, min(.05, began + len(samples) * args.interval - time.monotonic()))
                if select.select([serial_fd], [], [], delay)[0]:
                    data = os.read(serial_fd, 65536)
                    if not data:
                        raise OSError('serial disconnected')
                    serial.write(data)
                    serial.flush()
                if time.monotonic() < began + len(samples) * args.interval:
                    continue
                index = len(samples)
                verb = 'UPTIME' if index % 20 == 0 else 'DISPREGS'
                argument = 'pace' if verb == 'DISPREGS' and index % 3 == 1 else (
                    'blit' if verb == 'DISPREGS' and index % 3 == 2 else '')
                seq += 1
                requested = time.monotonic()
                control.transfer(control_fd, 0x40, 0x51, control.encode(session, seq, verb, argument))
                time.sleep(.02)
                reply = control.decode(control.transfer(control_fd, 0xc0, 0x50, None))
                if (reply['session'], reply['seq'], reply['verb'], reply['status']) != (
                        session, seq, verb, 'OK'):
                    raise RuntimeError('control response mismatch: ' + repr(reply))
                samples.append({'host_time': time.time(), 'elapsed': time.monotonic() - began,
                    'request_seconds': time.monotonic() - requested, 'arg': argument, 'response': reply})
                paths['samples'].write_text(json.dumps(samples, indent=2) + '\n')
                if index % 20 == 0:
                    print(json.dumps({'elapsed': samples[-1]['elapsed'], 'response': reply}), flush=True)
    except Exception as exc:
        error = str(exc)
    finally:
        for fd in (serial_fd, control_fd):
            if fd is not None:
                os.close(fd)
    summary = {'seconds': time.monotonic() - began, 'samples': len(samples), 'error': error}
    pace = [sample for sample in samples if sample['arg'] == 'pace']
    summary['intervals'] = []
    for first, last in zip(pace, pace[1:]):
        seconds = last['elapsed'] - first['elapsed']
        rates = {key: (int(last['response'][key]) - int(first['response'][key])) / seconds
            for key in ('swaps', 'cpu_frames', 'flips', 'vsync', 'gpu_waits', 'refused', 'recoveries', 'vskip')}
        summary['intervals'].append({'start': first['elapsed'], 'end': last['elapsed'], 'rates': rates})
    if len(pace) > 1:
        first, last = pace[0], pace[-1]
        seconds = last['elapsed'] - first['elapsed']
        summary['average_rates'] = {key: (int(last['response'][key]) - int(first['response'][key])) / seconds
            for key in ('swaps', 'cpu_frames', 'flips', 'vsync', 'gpu_waits', 'refused', 'recoveries', 'vskip')}
    blit_summary = summarize_blit(samples)
    if blit_summary is not None:
        summary['blit'] = blit_summary
    text = paths['serial'].read_text(errors='replace') if paths['serial'].exists() else ''
    # Unread console output may predate this capture by minutes. Only the
    # ordered shell marker establishes which Metal records are current.
    summary['serial_marker_seen'] = marker.decode() in text
    text = text.split(marker.decode(), 1)[1] if summary['serial_marker_seen'] else ''
    # Legacy records have no process tag. New WebKit diagnostics carry PM[pid].
    # A zero GPU duration is not a measured indication of zero GPU work.
    phases = [{key: int(value) for key, value in re.findall(r'([a-z]+)=(-?[0-9]+)', line)}
        for line in text.splitlines() if 'Pearl Metal phase: i=' in line]
    # The console marker only orders delivery. Older frontend builds replay
    # their timeline long after the commit, even in freshly emitted logs.
    # Compare the completion's CLOCK_UPTIME_RAW with the EP0 uptime clock.
    window = capture_uptime_window(samples)
    current = [phase for phase in phases if phase_in_window(phase, window)]
    summary['phase_uptime_window_ns'] = window
    summary['phase_records_outside_window'] = len(phases) - len(current)
    phases = current
    summary['phase_records'] = len(phases)
    if phases:
        callbacks = sorted(phase['ctc'] / 10 for phase in phases if phase.get('ctc', -1) >= 0)
        summary['phase_records'] = len(phases)
        if callbacks:
            summary['commit_to_callback_ms'] = {
                'median': callbacks[len(callbacks) // 2],
                'p95': callbacks[min(len(callbacks) - 1, int(len(callbacks) * .95))], 'max': callbacks[-1]}
    summary['metal_memory_records'] = re.findall(r'Pearl Metal (?:mem |detail: M )maxrss=[^\r\n]+', text)
    processes = {}
    for line in text.splitlines():
        tag = re.search(r'PM\[([0-9]+)\] (.*)', line)
        if not tag:
            continue
        pid, message = tag.groups()
        process = processes.setdefault(pid, {'samples': [], 'phase_records': []})
        if 'Pearl Metal sample process=' in message:
            fields = dict(re.findall(r'([a-z_]+)=([^ ]+)', message))
            process['name'] = fields.get('process', '?')
            process['samples'].append(fields)
        if 'Pearl Metal phase: i=' in message:
            phase = dict((key, int(value))
                for key, value in re.findall(r'([a-z]+)=(-?[0-9]+)', message))
            if phase_in_window(phase, window):
                process['phase_records'].append(phase)
    for process in processes.values():
        rows = process['samples']
        if len(rows) > 1:
            delta_ms = int(rows[-1]['uptime_ms']) - int(rows[0]['uptime_ms'])
            if delta_ms > 0:
                process['average_cpu_cores'] = (int(rows[-1]['cpu_us']) - int(rows[0]['cpu_us'])) / (delta_ms * 1000)
        if rows and process['phase_records']:
            process['last_phase_age_ms'] = int(rows[-1]['uptime_ms']) - process['phase_records'][-1]['t'] / 10
    summary['processes'] = processes
    paths['summary'].write_text(json.dumps(summary, indent=2) + '\n')
    print(json.dumps({key: value for key, value in summary.items() if key != 'intervals'}, indent=2))
    if error:
        raise SystemExit(1)


if __name__ == '__main__':
    main()
