#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Measure VisionKit latency or alternate Geekbench Metal GPU and offload runs."""
import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import re
from statistics import median
import subprocess
import time

BUILD = Path(__file__).resolve().parents[3] / 'build/cdsp-npu'


def stats():
    info = json.loads(subprocess.check_output([BUILD / 'x1e-ane-stat', '--json']))['npud']
    if not info['online'] or not info['hmx_ready']:
        raise SystemExit('npud/HMX unavailable')
    return info


def delta(start, end):
    if start['pid'] != end['pid'] or start['total_invoke_errs'] != end['total_invoke_errs']:
        raise SystemExit('npud restarted or reported invoke errors')
    graphs = end['total_exec_graphs'] - start['total_exec_graphs']
    if graphs < 0:
        raise SystemExit('Graph counter reset')
    return graphs


def live(args):
    if not args.reference.is_file():
        raise SystemExit('First record and review the reference text')
    def run(n):
        cmd = [BUILD / 'live-text', args.image, str(n), args.reference]
        samples = [float(x) for x in subprocess.check_output(cmd, timeout=60*n).splitlines()]
        if len(samples) != n or not all(math.isfinite(t) and t > 0 for t in samples):
            raise SystemExit('Invalid timing data')
        return samples
    start = stats()
    samples = run(33)
    warm = samples[3:]
    cold = [run(1)[0] for _ in range(5)]
    graphs = delta(start, stats())
    print(json.dumps(dict(image_sha256=hashlib.sha256(args.image.read_bytes()).hexdigest(),
                          warmup_ms=samples[:3], warm_ms=warm, fresh_process_ms=cold, graphs=graphs,
                          warm_p50=median(warm), warm_p95=sorted(warm)[math.ceil(.95 * len(warm)) - 1],
                          fresh_process_p50=median(cold))))
    if not graphs:
        raise SystemExit('No NPU graph activity during Live Text')


def score(log, enabled):
    scores = re.findall(r'^[ \t]*GPU Score[ \t]+([1-9]\d*(?:,\d{3})*)\s*$', log, re.M)
    if len(scores) != 1 or 'EXEC_FAIL' in log:
        raise SystemExit('Missing or ambiguous GPU score, or graph execution failed')
    verified = set()
    routed = False
    for line in log.splitlines():
        check = re.search(r'VERIFY GRAPH#(\d+) .* -> (PASS|FAIL)\b', line)
        if check:
            if check[2] == 'PASS':
                verified.add(check[1])
            else:
                verified.discard(check[1])
        route = re.search(r'ROUTE GRAPH#(\d+) .* -> NPU\b', line)
        if route:
            if not enabled or route[1] not in verified:
                raise SystemExit('Unexpected or unverified NPU route')
            routed = True
    if enabled and not routed:
        raise SystemExit('No verified graph routed to NPU')
    return int(scores[0].replace(',', ''))


def online_result(log):
    # The CLI can print /0, followed by a private claim link. Never forward it.
    if 'Upload succeeded.' not in log:
        return 'upload unconfirmed'
    url = re.search(r'^\s*(https://browser\.geekbench\.com/v7/gpu/[1-9]\d*)\s*$', log, re.M)
    return url[1] if url else 'uploaded, no public result ID'


def metal(args):
    args.output.mkdir(mode=0o700, parents=True, exist_ok=False)
    env = {k: v for k, v in os.environ.items() if not k.startswith(('NM_V2_NPU_', 'X1E_NPU_'))}
    env.update(X1E_NPU_DAEMON='1', X1E_NPU_OFFLOAD_STATS='1', NM_V2_NPU_VERIFY='1')
    scores = [[], []]
    for i in range(3):
        for enabled in (0, 1):
            before = stats()
            path = args.output / f'pair-{i+1}-offload-{enabled}.log'
            with path.open('x') as log:
                start = time.monotonic()
                subprocess.run([args.executable, '--gpu', 'Metal'], check=True, timeout=900,
                               env=dict(env, NM_V2_NPU_OFFLOAD=str(enabled)),
                               stdout=log, stderr=subprocess.STDOUT)
                elapsed = time.monotonic() - start
            graphs = delta(before, stats())
            output = path.read_text(errors='replace')
            value = score(output, enabled)
            if bool(graphs) != bool(enabled):
                raise SystemExit('Unexpected graph activity. Close background clients and retry.')
            scores[enabled].append(value)
            print(path.name, value, f'{elapsed:.2f}s', f'graphs={graphs}', online_result(output), flush=True)
    gpu, npu = map(median, scores)
    print(f'GPU median {gpu}, assisted median {npu}, gain {100*(npu/gpu-1):+.2f}%')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(required=True)
    p = commands.add_parser('live')
    p.add_argument('image', type=Path)
    p.add_argument('reference', type=Path)
    p.set_defaults(action=live)
    p = commands.add_parser('metal')
    p.add_argument('executable', type=Path)
    p.add_argument('output', type=Path)
    p.set_defaults(action=metal)
    args = parser.parse_args()
    args.action(args)
