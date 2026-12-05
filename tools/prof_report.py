#!/usr/bin/env python3
"""Turn mohf_prof.txt (written when 'Record a performance profile' is ticked) into a report.

Usage: python prof_report.py Moh2RelGC.elf mohf_prof_*.txt [--nm path\\to\\llvm-nm.exe]
Give it as many session files as you like; they are added together.
The ELF is game\\files\\Moh2RelGC.elf in the install folder. nm comes from the llvm-mingw
folder (llvm-nm.exe) or any `nm`; it is only used to turn guest addresses into function names.
"""
import re, subprocess, sys, bisect, shutil, os

def load_syms(elf, nm):
    out = subprocess.run([nm, "-C", elf], capture_output=True, text=True).stdout
    syms = []
    for line in out.splitlines():
        m = re.match(r"([0-9a-fA-F]{8})\s+[TtWw]\s+(.*)", line)
        if m: syms.append((int(m.group(1), 16), m.group(2)))
    syms.sort()
    return [a for a, _ in syms], [n for _, n in syms]

def func(addrs, names, pc):
    i = bisect.bisect_right(addrs, pc) - 1
    return names[i] if i >= 0 else "?"

def parse(path):
    sec, data = None, {}
    for line in open(path, encoding="utf-8", errors="replace"):
        line = line.rstrip("\n")
        m = re.match(r"\[(.+)\]$", line)
        if m: sec = m.group(1); data[sec] = []; continue
        if sec: data[sec].append(line)
    return data

def pc_table(lines):
    t = {}
    for l in lines:
        a, c = l.split()
        t[int(a, 16)] = int(c)
    return t

def by_func(tab, addrs, names):
    f = {}
    for pc, c in tab.items():
        n = func(addrs, names, pc)
        f[n] = f.get(n, 0) + c
    return sorted(f.items(), key=lambda x: -x[1])

def show(title, tab, addrs, names, top=25):
    total = sum(tab.values())
    print(f"\n== {title} ({total} samples) ==")
    for n, c in by_func(tab, addrs, names)[:top]:
        print(f"{100.0*c/max(total,1):5.1f}%  {c:7d}  {n[:110]}")

def merge(paths):
    m = {"summary": {}, "frame_hist": {}, "host_modules": {}, "tabs": {}, "threads": []}
    for path in paths:
        d = parse(path)
        for l in d.get("summary", []):
            k, v = l.split()
            m["summary"][k] = m["summary"].get(k, 0.0) + float(v)
        for l in d.get("frame_hist", []):
            k, c, _, w = l.split()
            a = m["frame_hist"].setdefault(k, [0, 0.0])
            a[0] += int(c); a[1] = max(a[1], float(w))
        for l in d.get("host_modules", []):
            mm = re.match(r"(\d+) \"(.*)\"", l)
            if mm: m["host_modules"][mm.group(2)] = m["host_modules"].get(mm.group(2), 0) + int(mm.group(1))
        for sec in ("guest_pc", "host_caller_pc", "slow_guest_pc", "slow_host_caller_pc"):
            t = m["tabs"].setdefault(sec, {})
            for pc, c in pc_table(d.get(sec, [])).items():
                t[pc] = t.get(pc, 0) + c
        m["threads"] = d.get("threads", [])      # the last session's threads
    return m

def main():
    args = sys.argv[1:]
    nm = shutil.which("llvm-nm") or shutil.which("nm") or "nm"
    if "--nm" in args:
        i = args.index("--nm"); nm = args[i + 1]; del args[i:i + 2]
    if len(args) < 2:
        print(__doc__); return
    import glob
    elf, paths = args[0], []
    for a in args[1:]:
        paths += sorted(glob.glob(a)) if any(c in a for c in "*?[") else [a]
    if not paths:
        print("No session files found. Run this in the folder that holds mohf_prof_*.txt (the game's working folder).")
        return
    d = merge(paths)
    if not os.path.isfile(elf):
        print("Cannot find the ELF file:", elf)
        print("In the installed build it is build\\MOHFrontline-Recomp\\game\\files\\Moh2RelGC.elf (inside the release folder).")
        return
    try:
        addrs, names = load_syms(elf, nm)
    except OSError:
        addrs = []
    if not addrs:
        print("Could not read function names from", elf, "using", nm)
        print("Pass the llvm-nm that setup downloaded, for example:")
        print("  --nm build\\MOHFrontline-Recomp\\tools\\llvm-mingw\\bin\\llvm-nm.exe")
        return
    s = d["summary"]
    print("\n== each session (to compare runs: same mission before and after a change) ==")
    print(f"{'file':<34}{'frames':>8}{'avg ms':>8}{'<=17.5':>8}{'<=20':>7}{'<=34':>7}{'>34':>7}   (percent of frames)")
    for pth in paths:
        one = parse(pth)
        sm = {}
        for l in one.get("summary", []):
            k, v = l.split(); sm[k] = float(v)
        fr = int(sm.get("frames", 0))
        if fr == 0:
            continue
        hist = {}
        for l in one.get("frame_hist", []):
            k, c, _, _w = l.split(); hist[k] = int(c)
        def pc(*ks): return 100.0 * sum(hist.get(k, 0) for k in ks) / fr
        print(f"{os.path.basename(pth)[:33]:<34}{fr:8d}{sm.get('sum_ms',0)/fr:8.2f}{pc('<=17.5ms'):8.1f}{pc('<=20ms'):7.1f}{pc('<=25ms','<=34ms'):7.1f}{pc('<=50ms','<=100ms','>100ms'):7.1f}")
    frames = int(s.get("frames", 0)); sum_ms = s.get("sum_ms", 0.0)
    print(f"{len(paths)} session file(s): {frames} frames, average {sum_ms/max(frames,1):.2f} ms ({1000*frames/max(sum_ms,1):.1f} fps during missions)")
    print("\n== frame times ==")
    for k, (c, w) in d["frame_hist"].items():
        print(f"{k:>9} {c:8d} frames ({100.0*c/max(frames,1):4.1f}%)  worst {w:.1f} ms")
    g, h = int(s.get("guest", 0)), int(s.get("host", 0))
    tot = max(g + h, 1)
    print(f"\n== CPU thread: {100.0*g/tot:.0f}% in recompiled game code, {100.0*h/tot:.0f}% in host code (Dolphin: graphics commands, audio, memory handling) ==")
    for n, c in sorted(d["host_modules"].items(), key=lambda x: -x[1]):
        print(f"  host module {n}: {c} samples")
    t = d["tabs"]
    show("game functions, time in game code", t["guest_pc"], addrs, names)
    show("game functions that were waiting on host code", t["host_caller_pc"], addrs, names)
    show("SLOW FRAMES (>20 ms): game code", t["slow_guest_pc"], addrs, names)
    show("SLOW FRAMES (>20 ms): host code, by calling game function", t["slow_host_caller_pc"], addrs, names)
    print("\n== threads, last session (id, CPU % of one core over the last 10 s, total CPU s, name) ==")
    th = []
    for l in d["threads"]:
        mm = re.match(r"(\d+) (\S+) (\S+) \"(.*)\"", l)
        if mm: th.append((float(mm.group(2)), mm.group(1), mm.group(3), mm.group(4)))
    for pct, tid, tot_s, name in sorted(th, reverse=True)[:12]:
        print(f"{tid:>7}  {pct:6.1f}%  {tot_s:>8}s  {name}")

main()
