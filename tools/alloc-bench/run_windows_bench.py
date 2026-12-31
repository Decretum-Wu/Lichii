#!/usr/bin/env python3
"""Alternating A/B allocator benchmark for the Windows CI runner."""
import argparse
import json
import os
import statistics
import subprocess
import time

CONFIGS = {
    "normal": {"MIMALLOC_DISABLE_REDIRECT": "1"},
    "mimalloc": {},
    "mimalloc_purge0": {"MIMALLOC_PURGE_DELAY": "0"},
    "mimalloc_purge100": {"MIMALLOC_PURGE_DELAY": "100", "MIMALLOC_ARENA_PURGE_MULT": "1"},
}

WORKLOADS = [
    ("sw:4:4", 1, 400, 2000),
    ("sw:8:8", 1, 100, 2000),
    ("sw:8:16", 1, 25, 2000),
    ("sw:16:16", 1, 4, 2000),
    ("arith:1024", 1, 100, 0),
    ("arith:4096", 1, 20, 0),
    ("sw:8:8", 4, 25, 1000),
    ("sw:8:16", 4, 6, 1000),
]


def run_once(exe, args, extra_env):
    env = {k: v for k, v in os.environ.items() if not k.startswith("MIMALLOC_")}
    env.update(extra_env)
    start = time.perf_counter()
    proc = subprocess.run([exe, *args], capture_output=True, text=True, errors="replace",
                          env=env, timeout=180)
    wall_ms = (time.perf_counter() - start) * 1000.0
    payload = None
    for line in reversed(proc.stdout.splitlines()):
        line = line.strip()
        if line.startswith("{") and line.endswith("}"):
            try:
                payload = json.loads(line)
                break
            except json.JSONDecodeError:
                pass
    return {"code": proc.returncode, "wall_ms": wall_ms, "json": payload,
            "stderr": proc.stderr[-1000:], "stdout": proc.stdout[-1000:]}


def med(values):
    if not values:
        return None
    return {"median": statistics.median(values), "min": min(values), "max": max(values),
            "n": len(values)}


def summarize(runs):
    js = [r["json"] for r in runs if r["json"]]
    out = {
        "wall_ms": med([r["wall_ms"] for r in runs]),
        "total_ms": med([j["total_ms"] for j in js]) if js else None,
        "user_ms": med([j["user_ms"] for j in js]) if js else None,
        "sys_ms": med([j["sys_ms"] for j in js]) if js else None,
        "maxrss_mb": med([j["maxrss_kb"] / 1024 for j in js]) if js else None,
        "rss_mb": med([j["rss_kb"] / 1024 for j in js]) if js else None,
        "commit_mb": med([j["commit_kb"] / 1024 for j in js]) if js else None,
        "peak_commit_mb": med([j["peak_commit_kb"] / 1024 for j in js]) if js else None,
        "mimalloc_region": sorted({j.get("mimalloc_region") for j in js}),
        "mimalloc_new_region": sorted({j.get("mimalloc_new_region") for j in js}),
        "hashes": sorted({j.get("hash") for j in js if "hash" in j}),
        "tail_rss_mb": med([j["rss_timeline"][-1][1] / 1024 for j in js
                            if j.get("rss_timeline")]) if js else None,
    }
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--base", required=True)
    ap.add_argument("--fix", required=True)
    ap.add_argument("--rounds", type=int, default=5)
    ap.add_argument("--out", default="alloc-windows-results.json")
    args = ap.parse_args()
    bins = {"base": args.base, "fix": args.fix}
    results = {}
    for shader, threads, iterations, idle in WORKLOADS:
        key = f"{shader}/{threads}t/{iterations}i"
        results[key] = {c: {b: [] for b in bins} for c in CONFIGS}
        shader_args = ["shader", shader, str(threads), str(iterations), str(idle)]
        for rnd in range(args.rounds):
            order = list(CONFIGS)
            order = order[rnd % len(order):] + order[:rnd % len(order)]
            for config in order:
                names = ("base", "fix") if rnd % 2 == 0 else ("fix", "base")
                for name in names:
                    res = run_once(bins[name], shader_args, CONFIGS[config])
                    results[key][config][name].append(res)
                    if res["code"] != 0:
                        print(f"ERROR {key} {config} {name}: rc={res['code']} "
                              f"{res['stderr']}", flush=True)
        for config in CONFIGS:
            base = summarize(results[key][config]["base"])
            fix = summarize(results[key][config]["fix"])
            bt = base["total_ms"]["median"] if base["total_ms"] else base["wall_ms"]["median"]
            ft = fix["total_ms"]["median"] if fix["total_ms"] else fix["wall_ms"]["median"]
            gain = (bt - ft) / bt * 100 if bt else 0
            print(f"RESULT {key} {config}: base={bt:.2f}ms fix={ft:.2f}ms gain={gain:+.1f}% "
                  f"base_rss={base['maxrss_mb']['median']:.1f}MB fix_rss={fix['maxrss_mb']['median']:.1f}MB "
                  f"base_commit={base['commit_mb']['median']:.1f}MB fix_commit={fix['commit_mb']['median']:.1f}MB "
                  f"base_peak={base['peak_commit_mb']['median']:.1f}MB fix_peak={fix['peak_commit_mb']['median']:.1f}MB "
                  f"base_tail={base['tail_rss_mb']['median'] if base['tail_rss_mb'] else 0:.1f}MB "
                  f"fix_tail={fix['tail_rss_mb']['median'] if fix['tail_rss_mb'] else 0:.1f}MB "
                  f"region={base['mimalloc_region']}/{fix['mimalloc_region']} "
                  f"new_region={base['mimalloc_new_region']}/{fix['mimalloc_new_region']} "
                  f"hash_equal={base['hashes'] == fix['hashes']} hashes={fix['hashes']}", flush=True)
    allocfail = {}
    for config, env in CONFIGS.items():
        for retry in ("0", None):
            for name in ("base", "fix"):
                env2 = dict(env)
                if retry is not None:
                    env2["MIMALLOC_RETRY_ON_OOM"] = retry
                res = run_once(bins[name], ["allocfail"], env2)
                tag = f"{config}/retry={retry or 'default'}/{name}"
                allocfail[tag] = res
                print(f"ALLOCFAIL {tag}: rc={res['code']} json={res['json']} "
                      f"stderr={res['stderr'][-200:]}", flush=True)
    summary = {}
    for key, per_config in results.items():
        summary[key] = {c: {b: summarize(runs) for b, runs in per_bin.items()}
                        for c, per_bin in per_config.items()}
    with open(args.out, "w") as f:
        json.dump({"workloads": summary, "allocfail": allocfail}, f, indent=1)


if __name__ == "__main__":
    main()
