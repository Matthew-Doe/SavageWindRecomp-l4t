#!/usr/bin/env python3
"""Run from the Switch bundle with python3 profile_oled.py. See --help."""
import argparse
import csv
import datetime
import json
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import tempfile
import threading
import time


def read(path):
    try:
        return Path(path).read_text().strip()
    except OSError:
        return ""


def fields(path):
    result = {}
    for line in read(path).splitlines():
        parts = line.replace(":", "", 1).split()
        if len(parts) >= 2 and parts[1].isdigit():
            result[parts[0]] = int(parts[1])
    return result


def sample(pid):
    memory = fields("/proc/meminfo")
    vm = fields("/proc/vmstat")
    proc = Path("/proc") / str(pid)
    status = fields(proc / "status")
    io = fields(proc / "io")
    stat = read(proc / "stat").rpartition(") ")[2].split()
    row = {k + "_KiB": memory.get(k) for k in
           ("MemAvailable", "MemFree", "Cached", "Dirty", "SwapTotal", "SwapFree")}
    row.update({k: vm.get(k) for k in ("pswpin", "pswpout", "pgmajfault", "oom_kill")})
    row.update({k + "_KiB": status.get(k) for k in ("VmRSS", "VmHWM", "VmSwap", "RssAnon")})
    row.update({k: io.get(k) for k in ("read_bytes", "write_bytes")})
    cpu_line = read("/proc/stat").splitlines()[0].split()[1:9]
    for name, ticks in zip(("user", "nice", "system", "idle", "iowait", "irq", "softirq", "steal"), cpu_line):
        row["system_cpu_" + name + "_ticks"] = ticks
    for resource in ("memory", "io", "cpu"):
        for line in read("/proc/pressure/" + resource).splitlines():
            words = line.split()
            totals = dict(item.split("=", 1) for item in words[1:])
            row[resource + "_" + words[0] + "_stall_us"] = totals.get("total")
    row["threads"] = status.get("Threads")
    if len(stat) >= 13:
        row.update(minor_faults=int(stat[7]), major_faults=int(stat[9]),
                   cpu_ticks=int(stat[11]) + int(stat[12]))
    return row


def snapshot(args):
    try:
        return subprocess.run(args, capture_output=True, text=True, errors="replace",
                              timeout=12).stdout.strip()
    except (OSError, subprocess.TimeoutExpired) as error:
        return str(error)


def record_tegra(process, output, start):
    with output.open("w") as log:
        for line in process.stdout:
            print("%.3f" % (time.monotonic() - start), line.rstrip(), file=log, flush=True)


def main():
    parser = argparse.ArgumentParser(description="Launch the prepared game and record Linux and Tegra telemetry.")
    parser.add_argument("--bundle", type=Path, default=Path(__file__).resolve().parent,
                        help="folder containing play.sh")
    parser.add_argument("--capture", metavar="FIRST:FRAMES", default="120:180",
                        help="automatic detailed frame capture (default 120:180, or off); F6 also works")
    args = parser.parse_args()
    if args.capture != "off":
        parts = args.capture.split(":")
        if len(parts) != 2 or not all(p.isdecimal() for p in parts) or int(parts[1]) < 1:
            parser.error("--capture expects FIRST:FRAMES or off")
    bundle = args.bundle.resolve()
    if not os.access(bundle / "play.sh", os.X_OK):
        parser.error("play.sh missing or not executable; specify --bundle")
    parent = bundle / "profiles"
    parent.mkdir(exist_ok=True)
    out = Path(tempfile.mkdtemp(prefix=datetime.datetime.now().strftime("%Y%m%d-%H%M%S-"), dir=parent))
    print("Recording to", out, flush=True)
    meta = dict(kernel=platform.release(), arch=platform.machine(), os=read("/etc/os-release"),
                page_bytes=os.sysconf("SC_PAGE_SIZE"), ticks_per_second=os.sysconf("SC_CLK_TCK"),
                swap=read("/proc/swaps"), session=os.getenv("XDG_SESSION_TYPE"),
                display=snapshot(["xrandr", "--current"]), vulkan=snapshot(["vulkaninfo", "--summary"]),
                gamelib_id=read(bundle / "extracted/swgame.so.id"), capture=args.capture)
    sensors = {}
    for zone in sorted(Path("/sys/class/thermal").glob("thermal_zone*")):
        sensors["temp_mC_" + zone.name + "_" + read(zone / "type")] = zone / "temp"
    for policy in sorted(Path("/sys/devices/system/cpu/cpufreq").glob("policy*")):
        sensors["cpu_kHz_" + policy.name] = policy / "scaling_cur_freq"
    for device in sorted(Path("/sys/class/devfreq").glob("*")):
        sensors["devfreq_Hz_" + device.name] = device / "cur_freq"
    for device in sorted(Path("/sys/block").glob("zram*")):
        sensors[device.name + "_mm_stat"] = device / "mm_stat"
    captures = bundle / "profile"
    before = set(captures.glob("*.swprof"))
    env = os.environ.copy()
    env["SAVAGEWIND_PROF"] = "" if args.capture == "off" else args.capture
    env.setdefault("SAVAGEWIND_PROF_MB", "16")
    meta["capture_buffer_MB"] = env["SAVAGEWIND_PROF_MB"]
    meta["tegrastats"] = shutil.which("tegrastats")
    (out / "system.json").write_text(json.dumps(meta, indent=2))
    start = time.monotonic()
    first = fields("/proc/vmstat")
    summary = {}
    tegra = None
    reader = None
    with (out / "samples.csv").open("w", newline="") as log, (out / "launch.log").open("w") as launch:
        game = subprocess.Popen([bundle / "play.sh"], cwd=bundle, env=env, stdout=launch, stderr=launch)
        try:
            if meta["tegrastats"]:
                try:
                    tegra = subprocess.Popen([meta["tegrastats"], "--interval", "1000"],
                                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                             text=True, errors="replace")
                    reader = threading.Thread(target=record_tegra, args=(tegra, out / "tegrastats.log", start))
                    reader.start()
                except OSError as error:
                    print(error, file=launch)
            writer = None
            while game.poll() is None:
                row = sample(game.pid)
                for key in ("minor_faults", "major_faults", "cpu_ticks"):
                    row.setdefault(key, None)
                row.update({name: read(path) for name, path in sensors.items()})
                row["elapsed_s"] = round(time.monotonic() - start, 3)
                if writer is None:
                    writer = csv.DictWriter(log, fieldnames=["elapsed_s"] + sorted(set(row) - {"elapsed_s"}))
                    writer.writeheader()
                writer.writerow(row)
                log.flush()
                for key, fn in (("MemAvailable_KiB", min), ("VmRSS_KiB", max), ("VmSwap_KiB", max)):
                    value = row[key]
                    if value is not None:
                        label = fn.__name__ + "_" + key
                        summary[label] = fn(value, summary.get(label, value))
                try:
                    game.wait(timeout=1)
                except subprocess.TimeoutExpired:
                    pass
        except KeyboardInterrupt:
            print("Stopping capture.", flush=True)
        finally:
            if game.poll() is None:
                game.terminate()
                try:
                    game.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    game.kill()
                    game.wait()
            if tegra:
                if tegra.poll() is None:
                    tegra.terminate()
                try:
                    tegra.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    tegra.kill()
                    tegra.wait()
                reader.join()
    last = fields("/proc/vmstat")
    for key in ("pswpin", "pswpout", "pgmajfault", "oom_kill"):
        if key in first and key in last:
            summary["system_" + key + "_delta"] = last[key] - first[key]
    summary.update(elapsed_s=round(time.monotonic() - start, 3), game_exit=game.returncode)
    (out / "summary.json").write_text(json.dumps(summary, indent=2))
    game_log = bundle / "savagewind.log"
    if game_log.exists() and game_log.stat().st_mtime >= (out / "system.json").stat().st_mtime:
        shutil.copy2(game_log, out)
    for capture in sorted(set(captures.glob("*.swprof")) - before):
        shutil.copy2(capture, out)
    print(json.dumps(summary, indent=2), flush=True)
    return game.returncode if game.returncode >= 0 else 128 - game.returncode


if __name__ == "__main__":
    sys.exit(main())
