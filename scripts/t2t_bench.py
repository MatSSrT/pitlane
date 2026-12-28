#!/usr/bin/env python3
"""The single standard tick-to-trade (T2T) benchmark for pitlane.

Definition lives in doc/T2T_BENCHMARK.md / doc/T2T_BENCHMARK_CN.md:
production --mp console topology (MD shard publish -> engine -> TD gateway
receipt, with the paper quote-forwarding segment explicitly excluded), measured
by pitlane_trading_test_t2t_mp as 5 batches x 2000 samples
after 10000 warmup samples, repeated N independent times (default 5), with
nearest-rank percentiles and the max(2000 ns, 8 * raw p50) stall rule.
"""

import argparse
import glob
import json
import platform
import re
import resource
import subprocess
import sys
import time
from datetime import datetime, timezone
from pathlib import Path

STAT_FIELDS = ("p50", "p90", "p99", "p999", "raw_p999", "max", "stalls")
KV_RE = re.compile(r"([A-Za-z0-9_]+)=(?:\"([^\"]*)\"|([^\s]+))")
REPORT_INT_FIELDS = STAT_FIELDS + (
    "batch",
    "n",
    "body",
    "samples",
    "warmup",
    "batches",
    "quotes",
    "sends",
    "fails",
    "stall_samples",
)


def kv_fields(text):
    out = {}
    for m in KV_RE.finditer(text):
        out[m.group(1)] = m.group(2) if m.group(2) is not None else m.group(3)
    return out


def median_int(values):
    vals = sorted(int(v) for v in values if v is not None)
    if not vals:
        return None
    return vals[len(vals) // 2]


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

    meminfo = {}
    for line in read_text("/proc/meminfo").splitlines():
        if ":" in line:
            k, v = line.split(":", 1)
            meminfo[k.strip()] = v.strip()

    cap = ""
    for line in read_text("/proc/self/status").splitlines():
        if line.startswith("CapEff:"):
            cap = line.split(":", 1)[1].strip()
            break

    lock_soft, lock_hard = resource.getrlimit(resource.RLIMIT_MEMLOCK)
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
        "numa_nodes_online": read_text("/sys/devices/system/node/online").strip(),
        "governor": sorted(governors),
        "transparent_hugepage": read_text("/sys/kernel/mm/transparent_hugepage/enabled").strip(),
        "hugepages_total": meminfo.get("HugePages_Total"),
        "hugepages_free": meminfo.get("HugePages_Free"),
        "rlimit_memlock_soft": lock_soft,
        "rlimit_memlock_hard": lock_hard,
        "container_dockerenv": Path("/.dockerenv").exists(),
        "cap_eff": cap,
    }


def run_once(cmd, timeout):
    started = time.time()
    try:
        proc = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
        return {
            "command": cmd,
            "exit_code": proc.returncode,
            "elapsed_s": round(time.time() - started, 3),
            "stdout": proc.stdout,
            "stderr": proc.stderr,
        }
    except subprocess.TimeoutExpired as exc:
        return {
            "command": cmd,
            "exit_code": -9,
            "elapsed_s": round(time.time() - started, 3),
            "stdout": exc.stdout or "",
            "stderr": (exc.stderr or "") + f"\ntimeout after {timeout}s",
        }


def parse_t2t(stdout):
    batches = []
    summary = None
    pinned = None
    for line in stdout.splitlines():
        if line.startswith("t2t_report "):
            kv = kv_fields(line[len("t2t_report "):])
            if kv.get("scenario") != "t2t":
                continue
            rec = {"scenario": "t2t", "stage": kv.get("stage")}
            for f in REPORT_INT_FIELDS:
                if f in kv:
                    try:
                        rec[f] = int(kv[f])
                    except ValueError:
                        pass
            if kv.get("stage") == "batch":
                batches.append(rec)
            elif kv.get("stage") == "summary":
                summary = rec
        elif line.startswith("t2t_meta "):
            kv = kv_fields(line[len("t2t_meta "):])
            if kv.get("scenario") == "t2t" and "pinned_cpus" in kv:
                pinned = [int(x) for x in kv["pinned_cpus"].split(",") if x]
    batches.sort(key=lambda r: r.get("batch", 0))
    return batches, summary, pinned


def aggregate_summary(run_summaries):
    out = {}
    for f in STAT_FIELDS:
        out[f] = median_int([r.get(f) for r in run_summaries if r])
    return out


def worst_summary(run_summaries):
    out = {}
    for f in STAT_FIELDS:
        vals = [r.get(f) for r in run_summaries if r and r.get(f) is not None]
        out[f] = max(vals) if vals else None
    return out


def run_t2t(test_bin, trading_bin, runs, timeout):
    for path in (test_bin, trading_bin):
        if not path.is_file():
            raise RuntimeError(f"missing T2T benchmark binary: {path} (build with -DPITLANE_ENABLE_PERF=ON)")
    records = []
    for i in range(runs):
        r = run_once([str(test_bin), str(trading_bin)], timeout)
        batches, summary, pinned = parse_t2t(r["stdout"])
        ok = r["exit_code"] == 0 and summary is not None and len(batches) == 5
        rec = {
            "run": i,
            "exit_code": r["exit_code"],
            "elapsed_s": r["elapsed_s"],
            "passed": ok,
            "pinned_cpus": pinned,
            "batches": batches,
            "summary": summary,
        }
        if not ok:
            rec["stdout_tail"] = r["stdout"][-4000:]
            rec["stderr_tail"] = r["stderr"][-4000:]
        records.append(rec)
    summaries = [r["summary"] for r in records if r["summary"]]
    return {
        "passed": all(r["passed"] for r in records),
        "runs": records,
        "summary": aggregate_summary(summaries),
        "worst_run": worst_summary(summaries),
        "protocol": {
            "runs": runs,
            "batches_per_run": 5,
            "samples_per_batch": 2000,
            "warmup_samples": 10000,
            "quote_gap_us": 200,
            "endpoint": "production --mp topology: MD gateway shard quote publish to TD gateway receipt; report and paper quote-forward excluded",
            "excluded_segments": ["paper_quote_forward"],
            "exclusion_rule": "when the standard T2T auto-order probe is active, the engine omits the kPaperReader desk quote publish; production non-T2T paper topologies still fan out paper quotes, and paper matching/report remain outside the measured span",
        },
    }


def markdown_report(record):
    env = record["environment"]
    build = record["build"]
    git = record["git"]
    res = record["result"]
    s = res["summary"]
    p = res["protocol"]
    lines = [
        "# pitlane T2T benchmark",
        "",
        f"- Generated: {record['generated']['utc']} (UTC)",
        f"- Git: `{git.get('commit')}` branch `{git.get('branch')}` dirty={git.get('dirty')}",
        f"- Kernel: `{env.get('kernel')}` / `{env.get('machine')}`",
        f"- CPU: {env.get('cpu_model')} ({env.get('online_cpus')} logical CPUs, "
        f"{env.get('sockets')} sockets, {env.get('physical_cores_per_socket')} physical cores/socket)",
        f"- NUMA online: `{env.get('numa_nodes_online')}`, governor: `{','.join(env.get('governor') or [])}`",
        f"- THP: `{env.get('transparent_hugepage')}`, hugepages: {env.get('hugepages_total')} total "
        f"({env.get('hugepages_free')} free), RLIMIT_MEMLOCK soft/hard: "
        f"{env.get('rlimit_memlock_soft')}/{env.get('rlimit_memlock_hard')}",
        f"- Scope: {p.get('endpoint')}; excluded segments: `{', '.join(p.get('excluded_segments') or [])}`",
        f"- Build: type=`{build.get('CMAKE_BUILD_TYPE')}`, compiler=`{build.get('compiler_version')}`, "
        f"PERF=`{build.get('PITLANE_ENABLE_PERF')}`, RELAX=`{build.get('PITLANE_RELAX_LATENCY')}`, "
        f"SANITIZE=`{build.get('PITLANE_SANITIZE')}`, NATIVE=`{build.get('PITLANE_NATIVE')}`, "
        f"LTO=`{build.get('PITLANE_LTO')}`",
        "",
        "| Scenario | Runs | Batches/run | Samples/batch | p50 ns | p90 ns | p99 ns | p999 ns | "
        "raw p999 ns | max ns | stalls (median) | Status |",
        "| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | --- |",
        f"| t2t | {p['runs']} | {p['batches_per_run']} | {p['samples_per_batch']} | "
        f"{s.get('p50')} | {s.get('p90')} | {s.get('p99')} | {s.get('p999')} | "
        f"{s.get('raw_p999')} | {s.get('max')} | {s.get('stalls')} | "
        f"{'PASS' if res['passed'] else 'FAIL'} |",
        "",
    ]
    return "\n".join(lines)


def main():
    root = Path(__file__).resolve().parent.parent
    ap = argparse.ArgumentParser(description="Run the single standard pitlane T2T benchmark.")
    ap.add_argument("--build", default=str(root / "build"), help="build directory with PITLANE_ENABLE_PERF=ON")
    ap.add_argument("--runs", type=int, default=5, help="independent process runs (default: 5)")
    ap.add_argument("--timeout", type=float, default=180.0, help="per-run timeout seconds")
    ap.add_argument("--quick", action="store_true", help="single run for a quick smoke")
    ap.add_argument("--out", default="", help="write full JSON record to this path")
    ap.add_argument("--markdown", default="", help="write Markdown summary table to this path")
    args = ap.parse_args()

    build_dir = Path(args.build).resolve()
    if not build_dir.is_dir():
        raise SystemExit(f"build directory not found: {build_dir}")
    runs = 1 if args.quick else max(1, args.runs)

    cache = read_cmake_cache(build_dir)
    if cache.get("PITLANE_ENABLE_PERF") != "ON":
        raise SystemExit(
            f"PITLANE_ENABLE_PERF is {cache.get('PITLANE_ENABLE_PERF', 'unset')} in {build_dir}; "
            "configure with -DPITLANE_ENABLE_PERF=ON"
        )

    cxx = cache.get("CMAKE_CXX_COMPILER", "c++")
    compiler_version = ""
    try:
        p = subprocess.run([cxx, "--version"], capture_output=True, text=True, timeout=10)
        if p.returncode == 0 and p.stdout:
            compiler_version = p.stdout.splitlines()[0]
    except (OSError, subprocess.SubprocessError):
        pass
    build_info = {
        "directory": str(build_dir),
        "CMAKE_BUILD_TYPE": cache.get("CMAKE_BUILD_TYPE"),
        "CMAKE_CXX_COMPILER": cxx,
        "compiler_version": compiler_version,
        "PITLANE_ENABLE_PERF": cache.get("PITLANE_ENABLE_PERF"),
        "PITLANE_RELAX_LATENCY": cache.get("PITLANE_RELAX_LATENCY"),
        "PITLANE_SANITIZE": cache.get("PITLANE_SANITIZE"),
        "PITLANE_NATIVE": cache.get("PITLANE_NATIVE"),
        "PITLANE_LTO": cache.get("PITLANE_LTO"),
        "PITLANE_PGO": cache.get("PITLANE_PGO"),
        "CMAKE_CXX_FLAGS_RELEASE": cache.get("CMAKE_CXX_FLAGS_RELEASE"),
    }

    result = run_t2t(
        build_dir / "pitlane_trading_test_t2t_mp",
        build_dir / "pitlane_trading",
        runs,
        args.timeout,
    )

    now = datetime.now(timezone.utc)
    record = {
        "schema": "pitlane-t2t-benchmark/2",
        "generated": {
            "utc": now.strftime("%Y-%m-%dT%H:%M:%SZ"),
            "local": datetime.now().astimezone().isoformat(timespec="seconds"),
        },
        "git": collect_git(root),
        "environment": collect_environment(),
        "build": build_info,
        "standard": {
            "name": "t2t",
            "percentile": "nearest-rank ceil(q*n)-th smallest (1-based)",
            "stall_rule": "sample > max(2000 ns, 8 * raw p50) is set aside and counted",
            "aggregation": "per-batch summary per run; overall = median across independent run summaries",
        },
        "result": result,
    }

    print("pitlane T2T benchmark (single standard)")
    print(f"  git {record['git'].get('commit')}  dirty={record['git'].get('dirty')}  build={build_info['CMAKE_BUILD_TYPE']}")
    print(
        f"  cpu {record['environment'].get('cpu_model')}  kernel {record['environment'].get('kernel')}  "
        f"governor {','.join(record['environment'].get('governor') or [])}  "
        f"perf={build_info['PITLANE_ENABLE_PERF']} relax={build_info['PITLANE_RELAX_LATENCY']}"
    )
    s = result["summary"]
    print(
        f"  t2t          {'PASS' if result['passed'] else 'FAIL'}  runs={len(result['runs'])} "
        f"p50={s.get('p50')} p90={s.get('p90')} p99={s.get('p99')} p999={s.get('p999')} "
        f"raw_p999={s.get('raw_p999')} max={s.get('max')} stalls={s.get('stalls')} ns"
    )

    if args.out:
        out_path = Path(args.out)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(json.dumps(record, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    if args.markdown:
        md_path = Path(args.markdown)
        md_path.parent.mkdir(parents=True, exist_ok=True)
        md_path.write_text(markdown_report(record), encoding="utf-8")

    return 0 if result["passed"] else 1


if __name__ == "__main__":
    try:
        sys.exit(main())
    except RuntimeError as exc:
        print(f"error: {exc}", file=sys.stderr)
        sys.exit(2)
