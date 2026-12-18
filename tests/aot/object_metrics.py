#!/usr/bin/env python3
"""Static metrics for AArch64 lifted objects and optional optimized LLVM IR."""
import argparse
import json
from pathlib import Path
import re
import subprocess


def object_metrics(path):
    sections = subprocess.check_output(['llvm-size', '-A', str(path)], text=True)
    text_bytes = sum(int(line.split()[1]) for line in sections.splitlines()
                     if line.startswith('.text '))
    dump = subprocess.check_output(['llvm-objdump', '-dr', '--no-show-raw-insn', str(path)],
                                   text=True)
    instructions = branches = memory_helpers = remill_helpers = stack_refs = 0
    for line in dump.splitlines():
        branch = re.search(r'R_AARCH64_(?:CALL26|JUMP26)\s+(\S+)', line)
        if branch:
            branches += 1
            symbol = branch[1]
            remill_helpers += symbol.startswith('__remill_')
            memory_helpers += symbol.startswith(('__remill_read_memory', '__remill_write_memory'))
        elif 'R_AARCH64_' not in line and re.match(r'^\s+[0-9a-f]+:\s+\S+', line):
            instructions += 1
            stack_refs += bool(re.search(r'\[sp(?:,|\])', line))
    return dict(text_bytes=text_bytes, static_instructions=instructions,
                relocated_branch_sites=branches, memory_helper_branches=memory_helpers,
                remill_helper_branches=remill_helpers, sp_relative_instructions=stack_refs)


def state_metrics(path, prefix, seed):
    # Count direct LLVM accesses through the state argument and its GEPs.
    # This is a structural IR metric, not dynamic traffic or a complete alias analysis.
    loads = stores = 0
    for function in re.split(r'(?m)^define ', path.read_text())[1:]:
        if f'@{prefix}' not in function.splitlines()[0]:
            continue
        state = {seed}
        for line in function.splitlines():
            match = re.match(r'\s*(%[\w.]+) = getelementptr.*?ptr (%[\w.]+)', line)
            if match and match[2] in state:
                state.add(match[1])
        for line in function.splitlines():
            match = re.search(r'\b(load|store)\b.*?, ptr (%[\w.]+)(?:,|\s|$)', line)
            if match and match[2] in state:
                loads += match[1] == 'load'
                stores += match[1] == 'store'
    return dict(state_gep_loads=loads, state_gep_stores=stores)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('object', type=Path)
    parser.add_argument('--ir', type=Path)
    parser.add_argument('--prefix')
    parser.add_argument('--state-arg')
    args = parser.parse_args()
    metrics = object_metrics(args.object)
    if args.ir:
        if not args.prefix or not args.state_arg:
            parser.error('--ir requires --prefix and --state-arg')
        metrics.update(state_metrics(args.ir, args.prefix, args.state_arg))
    print(json.dumps(metrics, indent=2))


if __name__ == '__main__':
    main()
