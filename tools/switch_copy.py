#!/usr/bin/env python3
"""Copy your checked game files and the built library to the Switch, over the network or to an SD card.

    python3 tools/switch_copy.py DUMP BUILD --ssh USER@SWITCH[:FOLDER]
    python3 tools/switch_copy.py DUMP BUILD --folder FOLDER

DUMP is your dump of the game, BUILD the folder tools/switch_build.py wrote. Every file is checked on both sides, and
one that is already there and good is not sent again: run it again after a break, or to check a copy. Files on the
other side that are not part of this copy are left alone. The network needs ssh here, and python3 on the Switch.
"""
import argparse, base64, json, os, signal, subprocess, sys, threading

from switch_check import ROOT, check, file_crc, read_table, report

# Runs on the side that receives: over ssh, or here for a folder. First a line of JSON with the folder and the files,
# answered with the numbers of those it needs; then their contents, one after another; at the end, what went wrong.
RECEIVER = r'''
import json, os, shutil, sys, zlib
src, out = sys.stdin.buffer, sys.stdout
def say(**k):
    out.write(json.dumps(k) + "\n"); out.flush()
def crc_of(path):
    crc = 0
    with open(path, "rb") as f:
        while True:
            b = f.read(1 << 20)
            if not b: return crc
            crc = zlib.crc32(b, crc)
def receive():
    job = json.loads(src.readline())
    top = os.path.expanduser(job["folder"])
    need, size = [], 0
    for i, (rel, n, crc) in enumerate(job["files"]):
        parts = rel.split("/")
        if "\\" in rel or ":" in rel or any(p in ("", ".", "..") for p in parts):
            return say(error="unsafe file name " + rel)
        path = os.path.join(top, *parts)
        try:
            good = os.path.getsize(path) == n and crc_of(path) == crc
        except OSError:
            good = False
        if not good:
            need.append(i); size += n
        if i % 200 == 0: say(checked=i)
    os.makedirs(top, exist_ok=True)
    # A file being replaced frees its room only after the new one is there.
    if shutil.disk_usage(top).free < size + (64 << 20):
        return say(error="not enough free space: %.1f GB needed" % (size / 1e9))
    say(need=need)
    part = os.path.join(top, ".switch-copy.part")
    for i in need:
        rel, n, crc = job["files"][i]
        path = os.path.join(top, *rel.split("/"))
        os.makedirs(os.path.dirname(path), exist_ok=True)
        got, left = 0, n
        with open(part, "wb") as f:
            while left:
                b = src.read(min(left, 1 << 20))
                if not b: raise EOFError("the connection ended early")
                f.write(b); got = zlib.crc32(b, got); left -= len(b)
        if got != crc: return say(error=rel + " arrived damaged")
        os.replace(part, path)
        say(got=n)
    if hasattr(os, "sync"): os.sync()
    # Read back from the disk, not from memory, where the system lets us ask for that.
    bad = []
    for i in need:
        rel, n, crc = job["files"][i]
        path = os.path.join(top, *rel.split("/"))
        if hasattr(os, "posix_fadvise"):
            with open(path, "rb") as f: os.posix_fadvise(f.fileno(), 0, 0, os.POSIX_FADV_DONTNEED)
        if crc_of(path) != crc: bad.append(rel)
    say(done=len(need), bad=bad)
try:
    receive()
except Exception as e:
    say(error="%s: %s" % (type(e).__name__, e))
except KeyboardInterrupt:
    pass
'''


class Failed(Exception):
    pass


def receiver(ssh):
    if not ssh:
        return [sys.executable, '-c', RECEIVER]
    code = base64.b64encode(RECEIVER.encode()).decode()
    return ['ssh', '-o', 'ConnectTimeout=15', '-o', 'ServerAliveInterval=15', '--', ssh, f'python3 -c "import base64;exec(base64.b64decode(\'{code}\'))"']


def copy(files, folder, command, progress=lambda done, total: None):
    """files: (path on the other side, path here, size, CRC-32). Returns how many were sent."""
    try:
        p = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE)
    except FileNotFoundError:
        raise Failed(f'the program {command[0]} is missing on this PC')
    problem = []

    def send(need):
        try:
            for i in need:
                rel, full, size, _ = files[i]
                left = size
                with open(full, 'rb') as f:
                    while left:
                        block = f.read(min(left, 1 << 20))
                        if not block:
                            raise Failed(f'{rel} became shorter while it was copied')
                        p.stdin.write(block)
                        left -= len(block)
            p.stdin.flush()
        except (OSError, ValueError, Failed) as e:
            problem.append(str(e))
            p.kill()

    sender = None
    try:
        header = {'folder': folder, 'files': [(rel, size, crc) for rel, _, size, crc in files]}
        try:
            p.stdin.write(json.dumps(header).encode() + b'\n')
            p.stdin.flush()
        except OSError:
            pass  # the reading below says what happened
        done = total = 0
        for line in p.stdout:
            m = json.loads(line)
            if 'error' in m:
                raise Failed(m['error'])
            if 'need' in m:
                total = sum(files[i][2] for i in m['need'])
                sender = threading.Thread(target=send, args=(m['need'],), daemon=True)
                sender.start()
            if 'got' in m:
                done += m['got']
                progress(done, total)
            if 'done' in m:
                if m['bad']:
                    raise Failed(f'{len(m["bad"])} files read back wrong, for example {m["bad"][0]}. Is the card worn out?')
                return m['done']
        if command[0] == 'ssh' and p.wait() == 255 and not total:  # ssh's own failure; its reason is above
            raise Failed('no connection to the Switch. Is it on and in the same network? Is SSH turned on there? '
                         'Are the name, address and password right? The README shows how to turn SSH on.')
        raise Failed(problem[0] if problem else 'the other side stopped. Is the address right, and python3 there?')
    finally:
        p.kill()
        p.wait()
        if sender:
            sender.join()
        for pipe in (p.stdin, p.stdout):
            try:
                pipe.close()
            except OSError:
                pass


def stop(*_):
    raise KeyboardInterrupt


def main():
    signal.signal(signal.SIGTERM, stop)  # as Ctrl+C
    ap = argparse.ArgumentParser(usage=__doc__)
    ap.add_argument('dump')
    ap.add_argument('build')
    where = ap.add_mutually_exclusive_group(required=True)
    where.add_argument('--ssh')
    where.add_argument('--folder')
    args = ap.parse_args()
    try:
        ssh, folder = None, args.folder
        if args.ssh:
            ssh, _, folder = args.ssh.partition(':')
            folder = folder or 'landfall/savagewind/extracted'
        print('Checking your files', flush=True)
        dlc = os.path.isdir(os.path.join(args.dump, 'aoc1'))
        problems, good = check(args.dump, read_table(os.path.join(ROOT, 'runtime', 'data', 'game_files_1.9.0.bin')), dlc)
        if problems:
            report(problems)
            raise Failed('nothing was copied')
        files = [(rel, os.path.join(args.dump, *rel.split('/')), size, crc) for rel, size, crc in good]
        for name in ('swgame.so', 'swgame.so.id'):  # last: a copy that broke off has no library to start with
            full = os.path.join(args.build, name)
            files.append((name, full, os.path.getsize(full), file_crc(full)))
        shown = -1

        def progress(done, total):
            nonlocal shown
            if done * 100 // total > shown:
                shown = done * 100 // total
                print(f'  {shown}% of {total / 1e9:.1f} GB', flush=True)

        print('Comparing with what is already there', flush=True)
        sent = copy(files, folder, receiver(ssh), progress)
        print(f'Done. {sent} files copied, {len(files) - sent} were already there. All checked.')
    except (Failed, OSError, ValueError) as e:
        sys.exit(f'switch_copy: {e}')
    except KeyboardInterrupt:
        sys.exit('\nStopped. Run the same command again to go on from here.')


if __name__ == '__main__':
    main()
