#!/usr/bin/env python3
"""Group exported iOS .ips reports without printing their raw contents."""
import argparse
from collections import Counter, defaultdict
from datetime import datetime, timezone
import json
from pathlib import Path
import re


MAX_REPORT_BYTES = 16 * 1024 * 1024
HEADER_END = re.compile(r'\s*')
TIMEZONE_SPACE = re.compile(r'\s+([+-]\d{2}:?\d{2})$')
WATCHDOG_CODE = 0x8BADF00D
ABORT_WRAPPERS = {'abort', 'pthread_kill', '__pthread_kill', '__assert_rtn'}


def read_report(path):
    with path.open('rb') as stream:
        raw = stream.read(MAX_REPORT_BYTES + 1)
    if len(raw) > MAX_REPORT_BYTES:
        raise ValueError('report exceeds size limit')
    text = raw.decode('utf-8-sig').strip()
    decoder = json.JSONDecoder()
    first, end = decoder.raw_decode(text)
    end = HEADER_END.match(text, end).end()
    if not isinstance(first, dict):
        raise ValueError('expected a JSON object')
    if end == len(text):
        return {}, first
    body, end = decoder.raw_decode(text, end)
    if not isinstance(body, dict) or text[end:].strip():
        raise ValueError('expected one report body after the metadata header')
    return first, body


def clean(field):
    return ''.join(ch for ch in field if ch.isprintable()).strip()[:180] if isinstance(field, str) else ''


def report_time(header, body):
    for time in (body.get('captureTime'), body.get('timestamp'), header.get('timestamp')):
        if not isinstance(time, str):
            continue
        try:
            value = datetime.fromisoformat(TIMEZONE_SPACE.sub(r'\1', time.strip()).replace('Z', '+00:00'))
            return value.astimezone(timezone.utc) if value.tzinfo else value
        except (ValueError, OverflowError):
            continue
    return None


def as_code(value):
    if type(value) is int:
        return value if value >= 0 else None
    if isinstance(value, str):
        try:
            code = int(value, 16 if value.lower().startswith('0x') else 10)
        except ValueError:
            return None
        return code if code >= 0 else None
    return None


def stack_site(body):
    threads = body.get('threads')
    if not isinstance(threads, list):
        return ''
    index = body.get('faultingThread')
    if type(index) is int and 0 <= index < len(threads):
        thread = threads[index]
    else:
        thread = next((t for t in threads if isinstance(t, dict) and t.get('triggered') is True), None)
    if not isinstance(thread, dict) or not isinstance(thread.get('frames'), list):
        return ''
    for frame in thread['frames'][:16]:
        if isinstance(frame, dict):
            name = clean(frame.get('symbol'))
            if name and name not in ABORT_WRAPPERS:
                return name
    return ''


def describe(header, body):
    bug_type = str(header.get('bug_type', body.get('bug_type', '')))
    name = clean(body.get('procName')) or clean(header.get('app_name')) or clean(body.get('app_name'))
    termination = body.get('termination')
    namespace = ''
    code = None
    if isinstance(termination, dict):
        namespace = clean(termination.get('namespace'))
        code = as_code(termination.get('code'))
    exception = body.get('exception')
    errors = tuple(clean(exception.get(k)) for k in ('type', 'signal')) if isinstance(exception, dict) else ('', '')
    if body.get('panicString') or bug_type == '210':
        kind, name = 'panic', 'kernel'
    elif bug_type == '298':
        kind, name = 'jetsam', ''
    elif code == WATCHDOG_CODE:
        kind = 'watchdog'
    elif errors[0] == 'EXC_RESOURCE':
        kind = 'resource'
    elif any(errors) or namespace or bug_type == '309':
        kind = 'crash'
    else:
        kind = 'other'
    return kind, name or '(unknown)', *errors, namespace, hex(code) if code is not None else '', stack_site(body)


def is_report(path):
    return '.ips' in path.suffixes and not path.is_symlink() and path.is_file()


def sort_time(value):
    # Some reports have no zone. Use the displayed time for ordering them,
    # but leave the timezone unspecified in the summary itself.
    return value.replace(tzinfo=None)


def summarize(paths, processes):
    grouped = defaultdict(lambda: {'count': 0, 'last': None})
    totals = Counter(parsed=0, unreadable=0, duplicate=0, matched=0)
    seen_incidents = set()
    for path in paths:
        try:
            header, body = read_report(path)
        except (OSError, ValueError, RecursionError):
            totals['unreadable'] += 1
            continue
        totals['parsed'] += 1
        incident = body.get('incident') or header.get('incident_id')
        if isinstance(incident, str) and incident:
            if incident in seen_incidents:
                totals['duplicate'] += 1
                continue
            seen_incidents.add(incident)
        key = describe(header, body)
        if processes and key[1].casefold() not in processes:
            continue
        totals['matched'] += 1
        bucket = grouped[key]
        bucket['count'] += 1
        time = report_time(header, body)
        if time and (bucket['last'] is None or sort_time(time) > sort_time(bucket['last'])):
            bucket['last'] = time
    ordered = sorted(grouped, key=lambda key: (-grouped[key]['count'], key))
    fields = ('kind', 'process', 'exception', 'signal', 'termination', 'code', 'stack_site')
    groups = []
    for key in ordered:
        bucket = grouped[key]
        time = bucket['last']
        groups.append({**dict(zip(fields, key)), 'count': bucket['count'],
                       'last': time.isoformat() if time is not None else None})
    return {'files': dict(totals), 'groups': groups}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('paths', nargs='+', type=Path, help='exported report(s) or directory of .ips files')
    parser.add_argument('--process', action='append', default=[], help='match a process name; can be repeated')
    args = parser.parse_args()
    paths = set()
    for path in args.paths:
        if path.is_dir() and not path.is_symlink():
            paths.update(p.resolve() for p in path.rglob('*.ips*') if is_report(p))
        elif is_report(path):
            paths.add(path.resolve())
        else:
            parser.error('expected an existing .ips report or directory')
    if not paths:
        parser.error('no .ips reports found')
    print(json.dumps(summarize(sorted(paths), {p.casefold() for p in args.process}), ensure_ascii=False, indent=2))


if __name__ == '__main__':
    main()
