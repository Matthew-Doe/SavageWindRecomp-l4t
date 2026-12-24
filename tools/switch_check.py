#!/usr/bin/env python3
"""Check your dump of the game before building or copying anything.

    python3 tools/switch_check.py DUMP [--quick] [--no-dlc]

DUMP holds exefs/, romfs/ and, with the DLC, aoc1/ and aoc2/. Every file is compared with the hashes of a clean 1.9.0 dump, by the
rules of the runtime's own check (runtime/game_file_check.c). --quick compares names and sizes only.
"""
import argparse, collections, os, struct, sys, zlib
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SECTIONS = ('exefs', 'romfs', 'aoc1')
SECOND_DLC = 'aoc2/System/AocVersion.txt'  # all there is to the DLC's second part (runtime/dlc_check.c); not in the table
Problem = collections.namedtuple('Problem', 'kind path')  # kind: missing, damaged, extra, unreadable


def path_hash(rel):
    h = 0xCBF29CE484222325
    for b in rel.encode('utf-8', 'surrogateescape'):
        h = ((h ^ b) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


def read_table(path):
    with open(path, 'rb') as f:
        data = f.read()
    if data[:4] != b'SWGF' or struct.unpack_from('<I', data, 4)[0] != 1:
        raise ValueError(f'{path} is not a table of game files')
    counts, at, table = struct.unpack_from('<3I', data, 24), 36, {}
    for name, n in zip(SECTIONS, counts):
        rows = struct.iter_unpack('<QII', data[at:at + n * 16])
        table[name] = {h: (size, crc) for h, size, crc in rows}
        at += n * 16
    if at != len(data):
        raise ValueError(f'{path} is cut short')
    return table


def system_file(name):  # what Windows and macOS leave in any folder
    return name in ('desktop.ini', 'Thumbs.db', '.DS_Store') or name.startswith('._')


def file_crc(path):
    crc = 0
    with open(path, 'rb') as f:
        while block := f.read(4 << 20):
            crc = zlib.crc32(block, crc)
    return crc


def check(dump, table, dlc=True, quick=False, progress=lambda done, total: None):
    """The problems found, and the good files as (path in the dump, size, CRC-32)."""
    problems, files = [], []
    for sec in SECTIONS:
        if sec == 'aoc1' and not dlc:
            continue
        top, seen = os.path.join(dump, sec), set()
        for folder, _, names in os.walk(top, followlinks=True):
            for name in names:
                if system_file(name):
                    continue
                full = os.path.join(folder, name)
                inside = os.path.relpath(full, top).replace(os.sep, '/')
                h, rel = path_hash(inside), f'{sec}/{inside}'
                if h not in table[sec]:
                    if sec == 'romfs':  # other files in exefs and aoc1 are left alone, as the runtime does
                        problems.append(Problem('extra', rel))
                    continue
                seen.add(h)
                files.append((rel, full, *table[sec][h]))
        missing = len(table[sec]) - len(seen)
        if missing:
            problems.append(Problem('missing', f'{sec} ({missing} of {len(table[sec])} files)'))

    total = sum(f[2] for f in files)

    def one(f):
        rel, full, size, crc = f
        try:
            if os.path.getsize(full) != size or (not quick and file_crc(full) != crc):
                return Problem('damaged', rel), size
        except OSError:
            return Problem('unreadable', rel), size
        return None, size

    done, bad = 0, set()
    with ThreadPoolExecutor(4) as pool:
        for problem, size in pool.map(one, files):
            if problem:
                problems.append(problem)
                bad.add(problem.path)
            done += size
            progress(done, total)
    good = [(rel, size, crc) for rel, _, size, crc in files if rel not in bad]
    if dlc:
        full = os.path.join(dump, *SECOND_DLC.split('/'))
        size = os.path.getsize(full) if os.path.isfile(full) else 0
        if size:
            good.append((SECOND_DLC, size, file_crc(full)))
        else:
            problems.append(Problem('missing', SECOND_DLC))
    return sorted(problems), good


ADVICE = {
    'missing': 'Missing. Dump the game again, or copy these folders again.',
    'damaged': 'Damaged, changed by a mod, or from another version. Copy these files from your dump again.',
    'extra': 'Not part of the game. Move these out of romfs, they are probably from a mod.',
    'unreadable': 'Could not be read. Check the disk and the permissions.',
}


def report(problems):
    for kind, advice in ADVICE.items():
        paths = [p.path for p in problems if p.kind == kind]
        if paths:
            print(advice)
            for p in paths[:10]:
                print('   ', p)
            if len(paths) > 10:
                print(f'    and {len(paths) - 10} more')


def main():
    ap = argparse.ArgumentParser(usage=__doc__)
    ap.add_argument('dump')
    ap.add_argument('--quick', action='store_true')
    ap.add_argument('--no-dlc', action='store_true')
    args = ap.parse_args()
    table = read_table(os.path.join(ROOT, 'runtime', 'data', 'game_files_1.9.0.bin'))
    # No aoc1 folder at all: someone without the DLC. One that is there has to be whole.
    dlc = not args.no_dlc and os.path.isdir(os.path.join(args.dump, 'aoc1'))
    shown = -1

    def progress(done, total):
        nonlocal shown
        if total and done * 10 // total > shown:
            shown = done * 10 // total
            print(f'  {shown * 10}% of {total / 1e9:.1f} GB', flush=True)

    problems, good = check(args.dump, table, dlc, args.quick, progress)
    report(problems)
    if problems:
        sys.exit(1)
    print(f'All {len(good)} files are good' + (' (sizes only)' if args.quick else '') + ('' if dlc else ', no DLC') + '.')


if __name__ == '__main__':
    main()
