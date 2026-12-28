#!/usr/bin/env python3
"""Summarise a liberty-debug log, one block per game process.

Usage: summarize_log.py LOG [LOG ...] [--min-gpu 20]

HUD lines are one-second averages, so "p90" is the 90th percentile of those
averages, not of single frames. Samples with less than --min-gpu ms of GPU time
(menus, loading) are left out of the frame figures.
"""
import argparse, collections, re, statistics as st

LINE = re.compile(r"^(\d\d-\d\d) (\d\d:\d\d:\d\d)\.\d+ +(\d+) +\d+ \w (.*)$")


def pct(values, q):
    values = sorted(values)
    return values[min(len(values) - 1, int(q * len(values)))]


def num(pattern, text):
    m = re.search(pattern, text)
    return float(m.group(1)) if m else None


def summarise(paths, min_gpu):
    # A saved log can start with the previous run, so merge by process and drop repeats.
    procs, source, seen = collections.defaultdict(list), {}, set()
    for path in sorted(paths):
        for raw in open(path, errors="replace"):
            line = raw.rstrip("\n")
            m = LINE.match(line)
            if m and line not in seen:
                seen.add(line)
                procs[m.group(3)].append((m.group(1) + " " + m.group(2), m.group(4)))
                source.setdefault(m.group(3), path)
    # Crash records can belong to a process with no HUD lines, so list them all.
    for rows in procs.values():
        for when, text in rows:
            if "Fatal signal" in text:
                print(f"\ncrash record  {when}  {text[:150]}")
    for pid, rows in sorted(procs.items(), key=lambda kv: kv[1][0][0]):
        hud = [t for _, t in rows if t.startswith("LibertyHud") and "chip needs" in t]
        if not hud:
            continue
        play = [t for t in hud if num(r"chip needs (\d+)", t) >= min_gpu]
        print(f"\n{source[pid].split('/')[-1]}  pid {pid}  {rows[0][0]} -> {rows[-1][0]}")
        print(f"  HUD samples: {len(hud)}, gameplay: {len(play)}")
        if play:
            res = collections.Counter(re.search(r"(\d+x\d+)", t).group(1) for t in play)
            print("  render size:", dict(res))
            for label, rx in [("FPS", r"FPS ([\d.]+)"), ("frame ms", r"Frame (\d+)"),
                              ("GPU ms", r"chip needs (\d+)"), ("recorder work ms", r"Draw thread: (\d+)"),
                              ("screen wait ms", r"screen (\d+)")]:
                v = [num(rx, t) for t in play]
                print(f"  {label:17s} median {st.median(v):6.1f}   p10 {pct(v, .1):6.1f}   p90 {pct(v, .9):6.1f}")
            threads = collections.defaultdict(list)
            for t in play:
                for name, cpu in re.findall(r"(GtaRecorder|GtaWorker|XMA Decoder|T[0-9A-F]{5,}|Main|SDLThread|SDLActivity|Audio Worker[^|]*?) (\d+)% (?:fast|slow)", t):
                    threads[name].append(int(cpu))
            top = sorted(threads.items(), key=lambda kv: -len(kv[1]))[:5]
            print("  busiest threads (% of one core, median while in HUD top 3):",
                  ", ".join(f"{n} {st.median(v):.0f}% x{len(v)}" for n, v in top))
        text = "\n".join(t for _, t in rows)
        blocks = [(int(a), int(b)) for a, b in re.findall(r"audio: (\d+) of (\d+) blocks were silence", text)][1:]
        if blocks:
            silent, total = sum(a for a, _ in blocks), sum(b for _, b in blocks)
            print(f"  silent audio blocks: {100 * silent / total:.0f}% of {total} "
                  f"(counts only the {len(blocks)} reports that had silence, first skipped)")
        for line in re.findall(r"audio: \d+ of \d+ blocks were silence[^\n]*lowest[^\n]*", text)[-2:]:
            print("  " + line)
        for line in re.findall(r"mixer: \d+ blocks[^\n]*", text)[-2:]:
            print("  " + line)
        args = sorted(set(re.findall(r" args=(\d+)", text)))
        if args:
            print("  launch arguments:", ", ".join(args))
        temps = [float(x) for x in re.findall(r" gpu=([\d.]+)C", text)]
        if temps:
            print(f"  GPU temperature max {max(temps):.1f} C")
        for key in ("reverting to SIG_DFL", "pgo: profile written"):
            n = text.count(key)
            if n:
                print(f"  '{key}': {n}")


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("logs", nargs="+")
    ap.add_argument("--min-gpu", type=float, default=20)
    a = ap.parse_args()
    summarise(a.logs, a.min_gpu)
