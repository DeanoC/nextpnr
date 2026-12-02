#!/usr/bin/env python3
"""Per-corner registered SDRAM pad bounds from characterize.py evidence.

The adjacent pad references keep each arc's extremes across all four corners.
Correlating a pad with the forwarded clock pad needs each corner's own
interval instead. This reads the same evidence through pad_summary.arc and,
for every corner, keeps the envelope over pins and transitions. It refuses
unless, per load, the envelope over corners reproduces the committed
reference's minimum and maximum exactly for every arc it reports.

    corner_summary.py --load 0 EVIDENCE0 REFERENCE0 --load 30 EVIDENCE30 REFERENCE30 \
        --input EVIDENCE_ZERO REFERENCE_ZERO --output ramtest-pad-corners.json

Input capture comes from the zero-input-delay fit (input-zero-reference30.json),
the reference the backend's read model already uses; output load does not
change it.
"""
from __future__ import annotations

import argparse
import collections
import hashlib
import json
from pathlib import Path

import pad_summary

CORNERS = ('7_slow_1100mv_100c', '7_slow_1100mv_-40c', 'MIN_fast_1100mv_100c', 'MIN_fast_1100mv_-40c')


def corner_bounds(evidence: dict) -> dict:
    rows = collections.defaultdict(list)
    for data in evidence['variants'].values():
        for report, paths in data['reports'].items():
            output = '/output-' in report
            if not output and '/input-' not in report:
                continue
            kind = 'hold' if report.endswith('hold.rpt') else 'setup'
            for path in paths:
                extracted = pad_summary.arc(path, kind, output)
                if extracted is None:
                    continue
                family, row = extracted
                key = family + '_' + ('early' if kind == 'hold' else 'late') if output else family + '_' + kind
                rows[(key, report.split('/')[0])].append(row['value_ps'])
    result = collections.defaultdict(dict)
    for (key, corner), values in rows.items():
        result[key][corner] = {'minimum_ps': min(values), 'maximum_ps': max(values), 'count': len(values)}
    for key, corners in result.items():
        if set(corners) != set(CORNERS):
            raise SystemExit(f'{key}: corners {sorted(corners)} are not the four expected')
    return dict(result)


def check_against(bounds: dict, reference: dict, label: str) -> None:
    for key, corners in bounds.items():
        ref = reference['bounds'].get(key)
        if ref is None:
            raise SystemExit(f'{label}: {key} missing from the committed reference')
        lo = min(c['minimum_ps'] for c in corners.values())
        hi = max(c['maximum_ps'] for c in corners.values())
        if lo != ref['minimum']['value_ps'] or hi != ref['maximum']['value_ps']:
            raise SystemExit(f'{label}: {key} envelope {lo}..{hi} differs from the reference '
                             f'{ref["minimum"]["value_ps"]}..{ref["maximum"]["value_ps"]}')
        if sum(c['count'] for c in corners.values()) != ref['count']:
            raise SystemExit(f'{label}: {key} observation count differs from the reference')
    if set(bounds) != set(reference['bounds']):
        raise SystemExit(f'{label}: arcs differ from the reference')


def sha(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--load', nargs=3, action='append', required=True, metavar=('PF', 'EVIDENCE', 'REFERENCE'))
    parser.add_argument('--input', nargs=2, required=True, metavar=('EVIDENCE', 'REFERENCE'))
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    loads = {}
    for pf, evidence, reference in args.load:
        bounds = corner_bounds(json.loads(Path(evidence).read_text()))
        ref = json.loads(Path(reference).read_text())
        check_against(bounds, ref, f'{pf} pF')
        loads[pf] = {'reference': Path(reference).name, 'reference_sha256': sha(Path(reference)), 'bounds': bounds}
    capture = corner_bounds(json.loads(Path(args.input[0]).read_text()))
    ref = json.loads(Path(args.input[1]).read_text())
    check_against(capture, ref, 'zero-input-delay capture')
    result = {
        'classification': 'per-corner fitted pad reference observations; not a production model or hardware signoff',
        'clock_reference': ref['clock_reference'],
        'device': ref['device'], 'io_standard': ref['io_standard'],
        'corners': list(CORNERS),
        'loads_pf': loads,
        'input_capture': {'reference': Path(args.input[1]).name, 'reference_sha256': sha(Path(args.input[1])),
                          'bounds': {k: v for k, v in capture.items() if k.startswith('read_')}},
    }
    args.output.write_text(json.dumps(result, indent=2) + '\n')
    print('PASS: per-corner envelopes reproduce every committed reference extreme and count')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
