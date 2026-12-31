#!/usr/bin/env python3
"""Run, record and gate the pitlane tickcol columnar market-data benchmark baseline.

Wraps build/pitlane_tickcol_bench: runs N independent processes on the fixed
equity_mbo_v1 quote projection (or a raw quote file), records medians plus
host/build identity, and compares deterministic fingerprints, mixed-load
counts, store compression roundtrip and latency/throughput against
doc/benchmarks/tickcol_baseline.json when the protocol matches.
"""

import argparse
import json
import subprocess
import sys
import tempfile
import time
from datetime import datetime, timezone
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(Path(__file__).resolve().parent))
import book_bench as bb  # noqa: E402

DEFAULT_BASELINE = ROOT / "doc" / "benchmarks" / "tickcol_baseline.json"
LAT_KEYS = ("write", "query_bars", "query_sma", "query_quote_stats", "query_features", "query_all")


def median_val(values):
    vals = sorted(v for v in values if v is not None)
    return vals[len(vals) // 2] if vals else None


def run_once(binary, args, timeout):
    with tempfile.TemporaryDirectory(prefix="pitlane_tickcol_bench_") as td:
        out_json = Path(td) / "result.json"
        cmd = [
            str(binary),
            "--events", str(args.events),
            "--query-per-write", str(args.query_per_write),
            "--window", str(args.window),
            "--json", str(out_json),
            "--quiet",
        ]
        if args.raw_file:
            cmd += ["--raw-file", args.raw_file]
        if args.pin_cpu >= 0:
            cmd += ["--pin-cpu", str(args.pin_cpu)]
        if args.no_gate:
            cmd += ["--no-gate"]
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
        rec = {"command": cmd, "exit_code": proc.returncode, "elapsed_s": round(time.time() - started, 3)}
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
        rec["passed"] = bool(proc.returncode == 0 and data.get("gate", {}).get("ok"))
        if not rec["passed"]:
            rec["stdout_tail"] = proc.stdout[-3000:]
            rec["stderr_tail"] = proc.stderr[-3000:]
        return rec


def aggregate(runs):
    first = runs[0]["data"]
    fingerprints = {}
    for name in ("stream_checksum", "frame_checksum", "sink_checksum"):
        values = {r["data"].get(name) for r in runs}
        if len(values) != 1:
            raise RuntimeError(f"non-deterministic {name} across runs: {sorted(map(str, values))}")
        fingerprints[name] = first.get(name)
    mixed = first.get("mixed", {})
    for r in runs[1:]:
        m = r["data"].get("mixed", {})
        for k in ("writes", "queries", "query_bars", "query_sma", "query_quote_stats", "query_features",
                  "mutation_ppm", "query_ppm"):
            if m.get(k) != mixed.get(k):
                raise RuntimeError(f"non-deterministic mixed.{k} across runs")
    store = first.get("store", {})
    for r in runs[1:]:
        s = r["data"].get("store", {})
        for k in ("raw_bytes", "compressed_bytes", "read_checksum", "range_rows", "proj_match", "range_match"):
            if s.get(k) != store.get(k):
                raise RuntimeError(f"non-deterministic store.{k} across runs")
    lat = {}
    for key in LAT_KEYS:
        vals = [r["data"]["latency_ns"].get(key) for r in runs if r["data"].get("latency_ns", {}).get(key)]
        if not vals:
            lat[key] = None
            continue
        lat[key] = {
            "n": vals[0].get("n"),
            "p50": median_val(v.get("p50") for v in vals),
            "p99": median_val(v.get("p99") for v in vals),
            "p999": median_val(v.get("p999") for v in vals),
            "max": max(v.get("max", 0) for v in vals),
        }
    m = dict(mixed)
    m["ops_per_sec"] = median_val(r["data"]["mixed"].get("ops_per_sec") for r in runs)
    m["writes_per_sec"] = median_val(r["data"]["mixed"].get("writes_per_sec") for r in runs)
    m["queries_per_sec"] = median_val(r["data"]["mixed"].get("queries_per_sec") for r in runs)
    m["duration_ns"] = median_val(r["data"]["mixed"].get("duration_ns") for r in runs)
    st = dict(store)
    for k in ("write_ns", "read_all_ns", "read_proj_ns", "read_range_ns"):
        st[k] = median_val(r["data"]["store"].get(k) for r in runs)
    st["codec"] = store.get("codec")
    st["raw_bytes"] = store.get("raw_bytes")
    st["compressed_bytes"] = store.get("compressed_bytes")
    st["ratio_ppm"] = store.get("ratio_ppm")
    st["read_checksum"] = store.get("read_checksum")
    return {
        "profile": first.get("profile"),
        "source": first.get("source"),
        "events": first.get("events"),
        "rows": first.get("rows"),
        "applied": first.get("applied"),
        "rejected": first.get("rejected"),
        "window": first.get("window"),
        "fingerprints": fingerprints,
        "mixed": m,
        "store": st,
        "raw": {"layout": first.get("raw", {}).get("layout"), "frames": first.get("raw", {}).get("frames"),
                "pump_ns": median_val(r["data"].get("raw", {}).get("pump_ns") for r in runs),
                "checksum": first.get("raw", {}).get("checksum"), "ok": all(r["data"].get("raw", {}).get("ok") for r in runs)},
        "latency_ns": lat,
    }


def protocol_of(args, data):
    return {
        "profile": data.get("profile"),
        "source": data.get("source"),
        "events": data.get("events"),
        "rows": data.get("rows"),
        "query_per_write": data.get("mixed", {}).get("query_per_write"),
        "window": data.get("window"),
        "raw_file": args.raw_file if args.raw_file else "",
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
    for name in ("stream_checksum", "frame_checksum", "sink_checksum"):
        if base.get("fingerprints", {}).get(name) != cur["fingerprints"].get(name):
            result["errors"].append(
                f"{name} mismatch: baseline={base.get('fingerprints', {}).get(name)} current={cur['fingerprints'].get(name)}"
            )
    for k in ("writes", "queries", "query_bars", "query_sma", "query_quote_stats", "query_features",
              "mutation_ppm", "query_ppm"):
        if base.get("mixed", {}).get(k) != cur["mixed"].get(k):
            result["errors"].append(f"mixed.{k} mismatch against baseline")
    for k in ("raw_bytes", "compressed_bytes", "read_checksum", "range_rows", "proj_match", "range_match"):
        if base.get("store", {}).get(k) != cur["store"].get(k):
            result["errors"].append(f"store.{k} mismatch against baseline")
    if not cur["raw"].get("ok"):
        result["errors"].append("raw ingest failed")
    base_ops = base.get("mixed", {}).get("ops_per_sec") or 0
    cur_ops = cur.get("mixed", {}).get("ops_per_sec") or 0
    if base_ops and cur_ops < base_ops * min_throughput_ratio:
        result["errors"].append(
            f"ops_per_sec {cur_ops:.2f} below baseline*{min_throughput_ratio}: {base_ops:.2f}*{min_throughput_ratio}"
        )
    for key in ("write", "query_all"):
        bl = (base.get("latency_ns", {}).get(key) or {})
        cl = (cur.get("latency_ns", {}).get(key) or {})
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
        "# pitlane tickcol benchmark baseline",
        "",
        f"- Generated: {record['generated']['utc']} (UTC)",
        f"- Git: `{git.get('commit')}` branch `{git.get('branch')}` dirty={git.get('dirty')}",
        f"- Kernel: `{env.get('kernel')}` / `{env.get('machine')}`; CPU: {env.get('cpu_model')} "
        f"({env.get('online_cpus')} logical CPUs); governor: `{','.join(env.get('governor') or [])}`",
        f"- Build: type=`{build.get('CMAKE_BUILD_TYPE')}`, compiler=`{build.get('compiler_version')}`, "
        f"RELAX=`{build.get('PITLANE_RELAX_LATENCY')}`, SANITIZE=`{build.get('PITLANE_SANITIZE')}`",
        f"- Protocol: profile=`{proto['profile']}`, source=`{proto['source']}`, events={proto['events']}, "
        f"rows={proto['rows']}, query_per_write={proto['query_per_write']}, window={proto['window']}",
        f"- Fingerprints: stream=`{res['fingerprints']['stream_checksum']}` "
        f"frame=`{res['fingerprints']['frame_checksum']}` sink=`{res['fingerprints']['sink_checksum']}`",
        f"- Mixed load (median): writes={res['mixed']['writes']}, queries={res['mixed']['queries']}, "
        f"mutation_ppm={res['mixed']['mutation_ppm']}, query_ppm={res['mixed']['query_ppm']}, "
        f"ops/s={res['mixed']['ops_per_sec']:.2f}, duration_ns={res['mixed']['duration_ns']}",
        f"- Store: zstd raw_bytes={res['store']['raw_bytes']}, compressed_bytes={res['store']['compressed_bytes']}, "
        f"ratio_ppm={res['store']['ratio_ppm']}, write_ns={res['store']['write_ns']}, "
        f"read_all_ns={res['store']['read_all_ns']}, read_proj_ns={res['store']['read_proj_ns']}, "
        f"read_range_ns={res['store']['read_range_ns']}, range_rows={res['store']['range_rows']}",
        f"- Raw ingest: layout={res['raw']['layout']}, frames={res['raw']['frames']}, pump_ns={res['raw']['pump_ns']}",
        "",
        "| Operation | n | p50 ns | p99 ns | p999 ns | max ns (worst run) |",
        "| --- | ---: | ---: | ---: | ---: | ---: |",
    ]
    for key in LAT_KEYS:
        lat = res["latency_ns"].get(key)
        if lat:
            lines.append(f"| {key} | {lat['n']} | {lat['p50']} | {lat['p99']} | {lat['p999']} | {lat['max']} |")
    gate = record.get("baseline_check")
    if gate:
        lines += ["", f"- Baseline check: compared={gate.get('compared')} ok={gate.get('ok')} "
                      f"errors={gate.get('errors')} notes={gate.get('notes')}"]
    lines.append("")
    return "\n".join(lines)


def main():
    ap = argparse.ArgumentParser(description="Run and gate the pitlane tickcol columnar market-data benchmark baseline.")
    ap.add_argument("--build", default=str(ROOT / "build"))
    ap.add_argument("--runs", type=int, default=5)
    ap.add_argument("--events", type=int, default=50000)
    ap.add_argument("--query-per-write", type=int, default=2, dest="query_per_write")
    ap.add_argument("--window", type=int, default=512)
    ap.add_argument("--raw-file", default="")
    ap.add_argument("--pin-cpu", type=int, default=-1, dest="pin_cpu")
    ap.add_argument("--timeout", type=float, default=180.0)
    ap.add_argument("--quick", action="store_true")
    ap.add_argument("--out", default="")
    ap.add_argument("--markdown", default="")
    ap.add_argument("--baseline", default=str(DEFAULT_BASELINE))
    ap.add_argument("--update-baseline", action="store_true")
    ap.add_argument("--max-slowdown", type=float, default=2.5)
    ap.add_argument("--min-throughput-ratio", type=float, default=0.5)
    ap.add_argument("--no-baseline-check", action="store_true")
    ap.add_argument("--no-gate", action="store_true")
    args = ap.parse_args()

    build_dir = Path(args.build).resolve()
    binary = build_dir / "pitlane_tickcol_bench"
    if not binary.is_file():
        raise SystemExit(f"missing benchmark binary: {binary} (build with -DPITLANE_BUILD_TESTS=ON)")
    runs_n = 1 if args.quick else max(1, args.runs)
    runs = [run_once(binary, args, args.timeout) for _ in range(runs_n)]
    if not all(r.get("passed") for r in runs):
        for i, r in enumerate(runs):
            if not r.get("passed"):
                print(f"run {i} failed: {json.dumps(r, ensure_ascii=False)[:4000]}", file=sys.stderr)
        raise SystemExit(1)
    agg = aggregate(runs)
    first = runs[0]["data"]
    record = {
        "schema": "pitlane-tickcol-bench-record/1",
        "generated": {"utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")},
        "environment": bb.collect_environment(),
        "build": bb.build_info(build_dir),
        "git": bb.collect_git(ROOT),
        "protocol": protocol_of(args, first),
        "result": {"passed": True, "runs": runs_n, "aggregate": agg, "runs_data": [r["data"] for r in runs]},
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
        f"tickcol_bench runs={runs_n} profile={agg['profile']} source={agg['source']} rows={agg['rows']} "
        f"writes={agg['mixed']['writes']} queries={agg['mixed']['queries']} "
        f"ops/s={agg['mixed']['ops_per_sec']:.2f} "
        f"write_p99_ns={agg['latency_ns']['write']['p99']} "
        f"query_p99_ns={agg['latency_ns']['query_all']['p99']} "
        f"store_ratio_ppm={agg['store']['ratio_ppm']} "
        f"frame_fnv={agg['fingerprints']['frame_checksum']}"
    )
    for key in LAT_KEYS:
        lat = agg["latency_ns"].get(key)
        if lat:
            print(f"tickcol_op kind={key} n={lat['n']} p50_ns={lat['p50']} p99_ns={lat['p99']} p999_ns={lat['p999']}")
    if args.markdown:
        md_path = Path(args.markdown)
        md_path.parent.mkdir(parents=True, exist_ok=True)
        md_path.write_text(markdown_report(record), encoding="utf-8")
    chk = record.get("baseline_check")
    if chk and chk.get("compared") and not chk.get("ok"):
        raise SystemExit(1)
    if chk and not chk.get("compared"):
        print(f"tickcol_bench gate=ok baseline_skipped ({'; '.join(chk.get('notes') or [])})")
    elif chk:
        print("tickcol_bench gate=ok baseline=ok")
    else:
        print("tickcol_bench gate=ok baseline=not_checked")


if __name__ == "__main__":
    main()
