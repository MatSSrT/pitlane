#!/usr/bin/env python3
"""Run, record and gate the pitlane order-book benchmark baseline.

The benchmark itself (build/pitlane_book_bench) enforces deterministic MBO
replay fingerprints, event/query mix, tape roundtrip, invariant and latency
gates. This wrapper runs it N times in independent processes, records the
median result together with the host/build identity, and compares a new run
against doc/benchmarks/book_baseline.json when the protocol matches.

Baseline update (only after an intentional profile or host change):
    python3 scripts/book_bench.py --update-baseline
"""

import argparse
import glob
import json
import platform
import subprocess
import sys
import tempfile
import time
from datetime import datetime, timezone
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_BASELINE = ROOT / "doc" / "benchmarks" / "book_baseline.json"
LAT_KEYS = (
    "mutation_add",
    "mutation_modify",
    "mutation_cancel",
    "mutation_trade",
    "query_best",
    "query_depth",
    "query_metrics",
    "query_level",
    "mutation_all",
    "query_all",
)


def read_text(path):
    try:
        return Path(path).read_text(encoding="utf-8", errors="replace")
    except OSError:
        return ""


def read_cmake_cache(build_dir):
    out = {}
    for line in read_text(build_dir / "CMakeCache.txt").splitlines():
        if not line or line.startswith("//") or line.startswith("#") or "=" not in line:
            continue
        key, val = line.split("=", 1)
        key = key.split(":", 1)[0]
        if key.startswith("CMAKE_") or key.startswith("PITLANE_"):
            out[key] = val
    return out


def collect_git(repo_dir):
    def git(*args):
        try:
            p = subprocess.run(["git", "-C", str(repo_dir), *args], capture_output=True, text=True, timeout=10)
            return p.stdout.strip() if p.returncode == 0 else None
        except (OSError, subprocess.SubprocessError):
            return None

    status = git("status", "--porcelain")
    return {
        "commit": git("rev-parse", "HEAD"),
        "branch": git("branch", "--show-current"),
        "dirty": bool(status) if status is not None else None,
    }


def collect_environment():
    cpu_model = ""
    physical = set()
    cores = set()
    cpus = 0
    for line in read_text("/proc/cpuinfo").splitlines():
        if line.startswith("model name") and not cpu_model:
            cpu_model = line.split(":", 1)[1].strip()
        elif line.startswith("processor"):
            cpus += 1
        elif line.startswith("physical id"):
            physical.add(line.split(":", 1)[1].strip())
        elif line.startswith("core id"):
            cores.add(line.split(":", 1)[1].strip())
    governors = set()
    for path in glob.glob("/sys/devices/system/cpu/cpu*/cpufreq/scaling_governor"):
        gov = read_text(path).strip()
        if gov:
            governors.add(gov)
    os_release = ""
    for line in read_text("/etc/os-release").splitlines():
        if line.startswith("PRETTY_NAME="):
            os_release = line.split("=", 1)[1].strip().strip('"')
            break
    return {
        "hostname": platform.node(),
        "os": os_release,
        "kernel": platform.release(),
        "machine": platform.machine(),
        "cpu_model": cpu_model,
        "online_cpus": cpus,
        "sockets": len(physical) if physical else None,
        "physical_cores_per_socket": len(cores) if cores else None,
        "governor": sorted(governors),
    }


def build_info(build_dir):
    cache = read_cmake_cache(build_dir)
    cxx = cache.get("CMAKE_CXX_COMPILER", "c++")
    compiler_version = ""
    try:
        p = subprocess.run([cxx, "--version"], capture_output=True, text=True, timeout=10)
        if p.returncode == 0 and p.stdout:
            compiler_version = p.stdout.splitlines()[0]
    except (OSError, subprocess.SubprocessError):
        pass
    return {
        "directory": str(build_dir),
        "CMAKE_BUILD_TYPE": cache.get("CMAKE_BUILD_TYPE"),
        "CMAKE_CXX_COMPILER": cxx,
        "compiler_version": compiler_version,
        "PITLANE_RELAX_LATENCY": cache.get("PITLANE_RELAX_LATENCY"),
        "PITLANE_SANITIZE": cache.get("PITLANE_SANITIZE"),
        "PITLANE_NATIVE": cache.get("PITLANE_NATIVE"),
        "PITLANE_LTO": cache.get("PITLANE_LTO"),
    }


def median(values):
    vals = sorted(v for v in values if v is not None)
    if not vals:
        return None
    return vals[len(vals) // 2]


def run_once(binary, args, timeout):
    with tempfile.TemporaryDirectory(prefix="pitlane_book_bench_") as td:
        out_json = Path(td) / "result.json"
        cmd = [
            str(binary),
            "--events", str(args.events),
            "--warmup", str(args.warmup),
            "--query-per-mutation", str(args.query_per_mutation),
            "--json", str(out_json),
            "--quiet",
        ]
        if args.mbo_tape:
            cmd += ["--mbo-tape", args.mbo_tape]
        if args.seed is not None:
            cmd += ["--seed", str(args.seed)]
        if args.no_tape_roundtrip:
            cmd += ["--no-tape-roundtrip"]
        if args.no_gate:
            cmd += ["--no-gate"]
        if args.allow_rejects:
            cmd += ["--allow-rejects"]
        started = time.time()
        try:
            proc = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
        except subprocess.TimeoutExpired as exc:
            return {
                "command": cmd,
                "exit_code": -9,
                "elapsed_s": round(time.time() - started, 3),
                "passed": False,
                "error": f"timeout after {timeout}s",
                "stdout_tail": (exc.stdout or "")[-2000:],
                "stderr_tail": (exc.stderr or "")[-2000:],
            }
        rec = {
            "command": cmd,
            "exit_code": proc.returncode,
            "elapsed_s": round(time.time() - started, 3),
        }
        data = None
        if out_json.is_file():
            try:
                data = json.loads(out_json.read_text(encoding="utf-8"))
            except (OSError, ValueError) as exc:
                rec["error"] = f"invalid json: {exc}"
        else:
            rec["error"] = "benchmark did not write --json output"
        if data is None:
            rec["passed"] = False
            rec["stdout_tail"] = proc.stdout[-3000:]
            rec["stderr_tail"] = proc.stderr[-3000:]
            return rec
        rec["data"] = data
        rec["passed"] = bool(
            proc.returncode == 0
            and data.get("gate", {}).get("ok")
            and data.get("invariant")
            and data.get("rejected") == 0
        )
        if not rec["passed"]:
            rec["stdout_tail"] = proc.stdout[-3000:]
            rec["stderr_tail"] = proc.stderr[-3000:]
        return rec


def aggregate(runs):
    if not runs:
        return None
    first = runs[0]["data"]
    fingerprints = {}
    for name in ("stream_checksum", "state_checksum", "sink_checksum"):
        values = {r["data"].get(name) for r in runs}
        if len(values) != 1:
            raise RuntimeError(f"non-deterministic {name} across runs: {sorted(map(str, values))}")
        fingerprints[name] = first.get(name)
    counts = first.get("counts")
    for r in runs[1:]:
        if r["data"].get("counts") != counts:
            raise RuntimeError("non-deterministic operation counts across runs")
    throughput = {}
    for key in ("duration_ns", "events_per_sec", "ops_per_sec"):
        throughput[key] = median(r["data"]["throughput"].get(key) for r in runs)
    latency = {}
    for key in LAT_KEYS:
        vals = [r["data"]["latency_ns"].get(key) for r in runs if r["data"].get("latency_ns", {}).get(key)]
        if not vals:
            latency[key] = None
            continue
        latency[key] = {
            "n": vals[0].get("n"),
            "p50": median(v.get("p50") for v in vals),
            "p99": median(v.get("p99") for v in vals),
            "p999": median(v.get("p999") for v in vals),
            "max": max(v.get("max", 0) for v in vals),
        }
    return {
        "profile": first.get("profile"),
        "source": first.get("source"),
        "tape_path": first.get("tape_path", ""),
        "events": first.get("events"),
        "applied": first.get("applied"),
        "rejected": first.get("rejected"),
        "query_per_mutation": first.get("query_per_mutation"),
        "warmup": first.get("warmup"),
        "seed": first.get("seed"),
        "tick": first.get("tick"),
        "instrument": first.get("instrument"),
        "fingerprints": fingerprints,
        "invariant": all(r["data"].get("invariant") for r in runs),
        "tape_roundtrip": all(r["data"].get("tape_roundtrip") for r in runs),
        "initial_snapshot_rows": first.get("initial_snapshot_rows", 0),
        "counts": counts,
        "mix": first.get("mix"),
        "profile_shape": first.get("profile_shape"),
        "stream": first.get("stream"),
        "throughput": throughput,
        "latency_ns": latency,
    }


def protocol_of(args, data):
    return {
        "profile": data.get("profile"),
        "source": data.get("source"),
        "events": data.get("events"),
        "warmup": data.get("warmup"),
        "query_per_mutation": data.get("query_per_mutation"),
        "seed": data.get("seed"),
        "tick": data.get("tick"),
        "instrument": data.get("instrument"),
        "tape_path": data.get("tape_path", ""),
    }


def compare_baseline(base_record, cur_record, max_slowdown, min_throughput_ratio):
    base = (base_record.get("result") or {}).get("aggregate") or {}
    cur = cur_record["result"]["aggregate"]
    base_proto = base_record.get("protocol", {})
    cur_proto = cur_record["protocol"]
    result = {"compared": False, "ok": True, "errors": [], "notes": []}
    if base_proto != cur_proto:
        result["notes"].append("protocol differs from baseline; fingerprint/performance comparison skipped")
        return result
    result["compared"] = True
    base_fp = base.get("fingerprints", {})
    for name in ("stream_checksum", "state_checksum", "sink_checksum"):
        if base_fp.get(name) != cur["fingerprints"].get(name):
            result["errors"].append(
                f"{name} mismatch: baseline={base_fp.get(name)} current={cur['fingerprints'].get(name)}"
            )
    if base.get("counts") != cur.get("counts"):
        result["errors"].append("counts mismatch against baseline")
    if base.get("profile_shape") != cur.get("profile_shape"):
        result["errors"].append("profile_shape mismatch against baseline")
    base_tp = base.get("throughput", {})
    cur_tp = cur.get("throughput", {})
    min_ops = (base_tp.get("ops_per_sec") or 0) * min_throughput_ratio
    if min_ops and (cur_tp.get("ops_per_sec") or 0) < min_ops:
        result["errors"].append(
            f"ops_per_sec {cur_tp.get('ops_per_sec')} below baseline*{min_throughput_ratio}: "
            f"{base_tp.get('ops_per_sec')}*{min_throughput_ratio}={min_ops:.2f}"
        )
    base_lat = base.get("latency_ns", {})
    cur_lat = cur.get("latency_ns", {})
    for key in ("mutation_all", "query_all"):
        bl = base_lat.get(key) or {}
        cl = cur_lat.get(key) or {}
        if not bl.get("p99") or not cl.get("p99"):
            continue
        limit = bl["p99"] * max_slowdown
        if cl["p99"] > limit:
            result["errors"].append(
                f"{key} p99 {cl['p99']}ns above baseline p99*{max_slowdown}: {bl['p99']}*{max_slowdown}={limit:.1f}ns"
            )
    result["ok"] = not result["errors"]
    return result


def markdown_report(record):
    env = record["environment"]
    build = record["build"]
    git = record["git"]
    res = record["result"]["aggregate"]
    proto = record["protocol"]
    lines = [
        "# pitlane order-book benchmark baseline",
        "",
        f"- Generated: {record['generated']['utc']} (UTC)",
        f"- Git: `{git.get('commit')}` branch `{git.get('branch')}` dirty={git.get('dirty')}",
        f"- Kernel: `{env.get('kernel')}` / `{env.get('machine')}`; CPU: {env.get('cpu_model')} "
        f"({env.get('online_cpus')} logical CPUs); governor: `{','.join(env.get('governor') or [])}`",
        f"- Build: type=`{build.get('CMAKE_BUILD_TYPE')}`, compiler=`{build.get('compiler_version')}`, "
        f"RELAX=`{build.get('PITLANE_RELAX_LATENCY')}`, SANITIZE=`{build.get('PITLANE_SANITIZE')}`, "
        f"NATIVE=`{build.get('PITLANE_NATIVE')}`, LTO=`{build.get('PITLANE_LTO')}`",
        f"- Protocol: profile=`{proto['profile']}`, source=`{proto['source']}`, events={proto['events']}, "
        f"warmup={proto['warmup']}, query_per_mutation={proto['query_per_mutation']}, seed={proto['seed']}",
        f"- Fingerprints: stream=`{res['fingerprints']['stream_checksum']}` "
        f"state=`{res['fingerprints']['state_checksum']}` sink=`{res['fingerprints']['sink_checksum']}`",
        f"- Throughput (median): ops/s={res['throughput']['ops_per_sec']:.2f}, "
        f"events/s={res['throughput']['events_per_sec']:.2f}, duration_ns={res['throughput']['duration_ns']}",
        "",
        "| Operation | n | p50 ns | p99 ns | p999 ns | max ns (worst run) |",
        "| --- | ---: | ---: | ---: | ---: | ---: |",
    ]
    for key in LAT_KEYS:
        lat = res["latency_ns"].get(key)
        if not lat:
            continue
        lines.append(
            f"| {key} | {lat['n']} | {lat['p50']} | {lat['p99']} | {lat['p999']} | {lat['max']} |"
        )
    gate = record.get("baseline_check")
    if gate:
        lines += [
            "",
            f"- Baseline check: compared={gate.get('compared')} ok={gate.get('ok')} "
            f"errors={gate.get('errors')} notes={gate.get('notes')}",
        ]
    lines.append("")
    return "\n".join(lines)


def main():
    ap = argparse.ArgumentParser(description="Run and gate the pitlane order-book benchmark baseline.")
    ap.add_argument("--build", default=str(ROOT / "build"), help="build directory containing pitlane_book_bench")
    ap.add_argument("--runs", type=int, default=5, help="independent process runs (default: 5)")
    ap.add_argument("--events", type=int, default=100000, help="MBO events (default: 100000)")
    ap.add_argument("--warmup", type=int, default=5000, help="warmup events (default: 5000)")
    ap.add_argument("--query-per-mutation", type=int, default=2, dest="query_per_mutation",
                    help="query operations issued after each mutation (default: 2)")
    ap.add_argument("--seed", type=int, default=None, help="override profile seed")
    ap.add_argument("--mbo-tape", default="", help="replay a real .mbo tape instead of the synthetic profile")
    ap.add_argument("--timeout", type=float, default=120.0, help="per-run timeout seconds")
    ap.add_argument("--quick", action="store_true", help="single run for a quick smoke")
    ap.add_argument("--out", default="", help="write full JSON record to this path")
    ap.add_argument("--markdown", default="", help="write Markdown summary to this path")
    ap.add_argument("--baseline", default=str(DEFAULT_BASELINE), help="baseline JSON path (default: doc baseline)")
    ap.add_argument("--update-baseline", action="store_true", help="write current record as baseline and skip compare")
    ap.add_argument("--max-slowdown", type=float, default=2.5,
                    help="allowed mutation_all/query_all p99 slowdown vs baseline (default: 2.5x)")
    ap.add_argument("--min-throughput-ratio", type=float, default=0.5,
                    help="minimum ops/s ratio vs baseline (default: 0.5x)")
    ap.add_argument("--no-baseline-check", action="store_true", help="skip baseline comparison")
    ap.add_argument("--no-tape-roundtrip", action="store_true", help="skip synthetic tape roundtrip self-check")
    ap.add_argument("--no-gate", action="store_true", help="disable benchmark internal gate (diagnostics only)")
    ap.add_argument("--allow-rejects", action="store_true", help="allow rejected events (diagnostics only)")
    args = ap.parse_args()

    build_dir = Path(args.build).resolve()
    binary = build_dir / "pitlane_book_bench"
    if not binary.is_file():
        raise SystemExit(f"missing benchmark binary: {binary} (build with -DPITLANE_BUILD_TESTS=ON)")
    runs_n = 1 if args.quick else max(1, args.runs)
    runs = [run_once(binary, args, args.timeout) for _ in range(runs_n)]
    passed = all(r.get("passed") for r in runs)
    if not passed:
        for i, r in enumerate(runs):
            if not r.get("passed"):
                print(f"run {i} failed: {json.dumps(r, ensure_ascii=False)[:4000]}", file=sys.stderr)
        raise SystemExit(1)
    agg = aggregate(runs)
    first = runs[0]["data"]
    record = {
        "schema": "pitlane-book-bench-record/1",
        "generated": {"utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")},
        "environment": collect_environment(),
        "build": build_info(build_dir),
        "git": collect_git(ROOT),
        "protocol": protocol_of(args, first),
        "result": {
            "passed": True,
            "runs": runs_n,
            "aggregate": agg,
            "runs_data": [r["data"] for r in runs],
        },
        "baseline_check": None,
    }

    baseline_path = Path(args.baseline)
    if args.update_baseline:
        out_path = Path(args.out) if args.out else baseline_path
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(json.dumps(record, indent=2) + "\n", encoding="utf-8")
        print(f"wrote baseline {out_path}")
    else:
        if not args.no_baseline_check and baseline_path.is_file():
            base = json.loads(baseline_path.read_text(encoding="utf-8"))
            chk = compare_baseline(base, record, args.max_slowdown, args.min_throughput_ratio)
            record["baseline_check"] = chk
            for note in chk.get("notes", []):
                print(f"baseline: {note}", file=sys.stderr)
            for err in chk.get("errors", []):
                print(f"baseline FAIL: {err}", file=sys.stderr)
        if args.out:
            out_path = Path(args.out)
            out_path.parent.mkdir(parents=True, exist_ok=True)
            out_path.write_text(json.dumps(record, indent=2) + "\n", encoding="utf-8")

    print(
        f"book_bench runs={runs_n} profile={agg['profile']} source={agg['source']} events={agg['events']} "
        f"ops/s={agg['throughput']['ops_per_sec']:.2f} "
        f"mut_p99_ns={agg['latency_ns']['mutation_all']['p99']} "
        f"qry_p99_ns={agg['latency_ns']['query_all']['p99']} "
        f"stream_fnv={agg['fingerprints']['stream_checksum']} "
        f"state_fnv={agg['fingerprints']['state_checksum']}"
    )
    for key in LAT_KEYS:
        lat = agg["latency_ns"].get(key)
        if lat:
            print(f"book_op kind={key} n={lat['n']} p50_ns={lat['p50']} p99_ns={lat['p99']} p999_ns={lat['p999']}")
    if args.markdown:
        md_path = Path(args.markdown)
        md_path.parent.mkdir(parents=True, exist_ok=True)
        md_path.write_text(markdown_report(record), encoding="utf-8")
    chk = record.get("baseline_check")
    if chk and chk.get("compared") and not chk.get("ok"):
        raise SystemExit(1)
    if chk and not chk.get("compared"):
        print(f"book_bench gate=ok baseline_skipped ({'; '.join(chk.get('notes') or [])})")
    elif chk:
        print("book_bench gate=ok baseline=ok")
    else:
        print("book_bench gate=ok baseline=not_checked")


if __name__ == "__main__":
    main()
