#!/usr/bin/env python3
"""Build the Switch's game code library on a PC, from your own copy of the game.

    python3 tools/switch_build.py EXEFS OUT [--jobs N] [--info FILE] [--cc zig|clang] [--sysroot DIR]
                                      [--profile FILE]

EXEFS is the folder with main, sdk and the other modules of version 1.9.0. OUT gets swgame.so and swgame.so.id, for the
folder of the Switch's game files. Needs no compiler, headers or Switch of its own: zig brings them (tools/fetch_zig.sh).
Works on Linux; written to work on Windows too, not tried there yet.

FILE says how the runtime in the release was built (make switch-build-info). The runtime refuses a library with
another id, so the two always go together.
"""
import argparse, concurrent.futures, json, os, re, shutil, signal, struct, subprocess, sys, tempfile, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
GLIBC = '2.35'  # as runtime/gamebuild.c


class Failed(Exception):
    pass


def run(args, log, env=None, watch=None):
    with open(log, 'wb') as f:
        p = subprocess.Popen(args, stdout=f, stderr=subprocess.STDOUT, env=env)
        try:
            while watch and p.poll() is None:
                watch(log)
                time.sleep(0.5)
            code = p.wait()
        except BaseException:
            p.terminate()
            p.wait()
            raise
    if code:
        with open(log, 'rb') as f:
            tail = f.read()[-3000:].decode('utf-8', 'replace')
        # A compiler that is killed or dies without a word usually ran out of memory.
        raise Failed(f'{os.path.basename(args[0])} failed ({code}) on {os.path.basename(log)}\n{tail}')


def show_percent(done, total, shown=[-1]):
    percent = done * 100 // total
    if percent != shown[0]:
        shown[0] = percent
        print(f'  {percent}%', flush=True)


def watch_reading(log):
    """The generator's own progress; nearly all of the time goes to the module main."""
    with open(log, 'rb') as f:
        f.seek(max(0, os.path.getsize(log) - 4096))
        found = re.findall(rb'main: progress (\d+)/(\d+)', f.read())
    if found:
        show_percent(int(found[-1][0]), int(found[-1][1]))


def memory_jobs():
    """One compile per core, and at most one per 1.5 GB of free memory."""
    cores = os.cpu_count() or 1
    try:
        with open('/proc/meminfo') as f:
            free = next(int(l.split()[1]) for l in f if l.startswith('MemAvailable'))
        return max(1, min(cores, free // 1536000))
    except (OSError, StopIteration):
        return max(1, cores // 2)


def compiler(args):
    if args.cc == 'clang':  # for developers
        cc = ['clang', '--target=aarch64-linux-gnu']
        return cc + ([f'--sysroot={args.sysroot}'] if args.sysroot else []), ['-fuse-ld=lld']
    zig = os.path.join(ROOT, 'build', 'zig', 'zig' + ('.exe' if os.name == 'nt' else ''))
    if not os.path.exists(zig):
        raise Failed('build/zig is missing: run tools/fetch_zig.sh first')
    return [zig, 'cc', '-target', f'aarch64-linux-gnu.{GLIBC}'], []


def check_library(path, build_id):
    with open(path, 'rb') as f:
        data = f.read()
    # ELF, 64 bit, little endian; a shared object for AArch64
    if data[:6] != b'\x7fELF\x02\x01' or struct.unpack_from('<HH', data, 16) != (3, 183):
        raise Failed('the result is not an AArch64 Linux library')
    if build_id.encode() + b'\0' not in data:
        raise Failed('the result does not carry its build id')


def build(args):
    with open(args.info) as f:
        info = json.load(f)
    need = [m for m in ('main', 'sdk', 'subsdk0') if not os.path.isfile(os.path.join(args.exefs, m))]
    if need:
        raise Failed(f'{args.exefs} has no {", ".join(need)}. It should be the exefs folder of your game dump.')
    cc, link = compiler(args)
    jobs = args.jobs or memory_jobs()
    os.makedirs(args.out, exist_ok=True)
    work = tempfile.mkdtemp(prefix='.switch-build-', dir=args.out)
    env = dict(os.environ, ZIG_LOCAL_CACHE_DIR=os.path.join(work, 'zig'), ZIG_GLOBAL_CACHE_DIR=os.path.join(work, 'zig'))
    gen, obj = os.path.join(work, 'gen'), os.path.join(work, 'obj')
    os.mkdir(obj)
    start = time.time()
    try:
        print('1/3 Reading your game code', flush=True)
        run([sys.executable, os.path.join(ROOT, 'tools', 'gen.py'), 'all', os.path.abspath(args.exefs), gen,
             '--hle', os.path.join(ROOT, 'runtime', 'hle', 'hle_symbols.txt'), *info['gen'].split()],
            os.path.join(work, 'gen.log'), dict(os.environ, PYTHONHASHSEED='0'), watch_reading)  # the same output each time
        generated = time.time()

        flags = [f for f in info['cflags'].split() if not f.startswith('-I')] + ['-I' + os.path.join(ROOT, 'runtime')]
        if args.cc == 'zig':
            flags += info['zigflags'].split()
        units = [(os.path.join(ROOT, 'tools', 'gamelib_entry.c'), [f'-DGAMELIB_ID="{info["id"]}"'])]
        for folder, _, names in os.walk(gen):
            # The profile is of the game's own module (main), and is made for one version of the compiler.
            tuned = args.profile and os.path.basename(folder) == 'main'
            extra = ['-fprofile-instr-use=' + os.path.abspath(args.profile)] if tuned else []
            units += [(os.path.join(folder, n), extra) for n in names if n.endswith('.c')]
        # The big ones first, so that none is left for the end; by name after that, for the same library every time.
        units.sort(key=lambda u: (-os.path.getsize(u[0]), u[0]))

        def compile_one(i):
            o = os.path.join(obj, f'{i}.o')
            run([*cc, *flags, *units[i][1], '-c', units[i][0], '-o', o], o + '.log', env)
            return o

        print(f'2/3 Compiling {len(units)} files, {jobs} at a time', flush=True)
        objects = []
        with concurrent.futures.ThreadPoolExecutor(jobs) as pool:
            todo = [pool.submit(compile_one, i) for i in range(len(units))]
            try:
                for done in concurrent.futures.as_completed(todo):
                    objects.append(done.result())
                    show_percent(len(objects), len(units))
            except BaseException:
                for t in todo:
                    t.cancel()
                raise
        compiled = time.time()

        print('3/3 Linking', flush=True)
        objects.sort(key=lambda o: int(os.path.basename(o)[:-2]))
        listing = os.path.join(work, 'objects.rsp')  # too many names for a Windows command line
        with open(listing, 'w') as f:
            f.writelines('"%s"\n' % o.replace('\\', '/') for o in objects)
        made = os.path.join(work, 'swgame.so')
        run([*cc, '-shared', *link, '-o', made, '@' + listing], os.path.join(work, 'link.log'), env)
        check_library(made, info['id'])
        with open(made + '.id', 'w', newline='\n') as f:
            f.write(info['id'] + '\n')
        for name in ('swgame.so', 'swgame.so.id'):
            os.replace(os.path.join(work, name), os.path.join(args.out, name))
        end = time.time()
        print(f'Done in {end - start:.0f} s (reading {generated - start:.0f}, compiling {compiled - generated:.0f}, '
              f'linking {end - compiled:.0f}): {os.path.join(args.out, "swgame.so")}')
    finally:
        if args.keep:
            print('Work files kept in', work)
        else:
            shutil.rmtree(work, ignore_errors=True)


def stop(*_):
    raise KeyboardInterrupt


def main():
    signal.signal(signal.SIGTERM, stop)  # as Ctrl+C
    ap = argparse.ArgumentParser(usage=__doc__)
    ap.add_argument('exefs')
    ap.add_argument('out')
    ap.add_argument('--jobs', type=int, default=0)
    ap.add_argument('--info', default=os.path.join(ROOT, 'build', 'switch-build.json'))
    ap.add_argument('--cc', choices=('zig', 'clang'), default='zig')
    ap.add_argument('--sysroot')
    ap.add_argument('--profile')  # a recording of real play (llvm-profdata), which the build id does not cover
    ap.add_argument('--keep', action='store_true')
    args = ap.parse_args()
    try:
        build(args)
    except (Failed, OSError, ValueError, KeyError) as e:
        sys.exit(f'switch_build: {e}')
    except KeyboardInterrupt:
        sys.exit('\nStopped. Nothing was changed.')


if __name__ == '__main__':
    main()
