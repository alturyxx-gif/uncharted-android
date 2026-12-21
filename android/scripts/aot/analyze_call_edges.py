#!/usr/bin/env python3
"""Reduce a sampled AOT edge log to reproducible compiler profile inputs."""
import argparse
from collections import Counter, defaultdict
import json
from pathlib import Path


def analyze(path, min_samples, dominance):
    direct = Counter()
    indirect = defaultdict(Counter)
    callers = Counter()
    for line in path.read_text().splitlines():
        if not line.strip() or line.lstrip().startswith('#'):
            continue
        kind, caller, site, target = line.split()
        caller, site, target = (int(value, 16) for value in (caller, site, target))
        callers[caller] += 1
        if kind == 'D':
            direct[caller, site, target] += 1
        elif kind == 'I':
            indirect[site][target] += 1
        else:
            raise ValueError(f'unknown edge kind {kind}')
    candidates = []
    for site, counts in indirect.items():
        total = counts.total()
        target, count = min(counts.items(), key=lambda item: (-item[1], item[0]))
        if total >= min_samples and count / total >= dominance:
            candidates.append((site, target, count, total))
    candidates.sort(key=lambda row: (-row[2], row[0]))
    return callers, direct, indirect, candidates


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('log', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--min-samples', type=int, default=32)
    parser.add_argument('--dominance', type=float, default=0.9)
    args = parser.parse_args()
    if args.min_samples < 1 or not 0 < args.dominance <= 1:
        parser.error('minimum samples must be positive and dominance in (0, 1]')
    callers, direct, indirect, candidates = analyze(args.log, args.min_samples, args.dominance)
    args.output.mkdir(parents=True, exist_ok=True)
    with (args.output / 'hot-functions.txt').open('w') as out:
        for caller, count in sorted(callers.items(), key=lambda item: (-item[1], item[0])):
            out.write(f'{caller:x} # {count} sampled calls\n')
    with (args.output / 'indirect-targets.txt').open('w') as out:
        for site, target, count, total in candidates:
            out.write(f'{site:x} {target:x} # {count}/{total} samples\n')
    weighted = Counter()
    for (caller, _, target), count in direct.items():
        weighted[caller, target] += count
    with (args.output / 'direct-targets.txt').open('w') as out:
        for (caller, target), count in sorted(weighted.items(), key=lambda item: (-item[1], item[0])):
            out.write(f'{caller:x} {target:x} {count}\n')
    report = {
        'direct_samples': direct.total(),
        'indirect_samples': sum(counts.total() for counts in indirect.values()),
        'direct_edges': [{'caller': hex(caller), 'site': hex(site), 'target': hex(target), 'samples': count}
                         for (caller, site, target), count in direct.most_common()],
        'indirect_sites': [{'site': hex(site), 'targets': {hex(target): count for target, count in counts.most_common()}}
                           for site, counts in sorted(indirect.items())],
        'specialized_sites': [{'site': hex(site), 'target': hex(target), 'samples': count, 'total': total}
                              for site, target, count, total in candidates],
    }
    (args.output / 'edges.json').write_text(json.dumps(report, indent=2) + '\n')
    print(f'{direct.total()} direct samples, {report["indirect_samples"]} indirect samples, '
          f'{len(candidates)} eligible indirect call sites')


if __name__ == '__main__':
    main()
