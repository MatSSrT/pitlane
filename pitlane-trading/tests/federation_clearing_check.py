#!/usr/bin/env python3
"""End-to-end check for multi-system clearing coordination.

Starts two real paper consoles in separate working directories, binds the
remote node on a non-loopback local interface when available (otherwise
127.0.0.2), points the first at the second via systems.conf, and asserts that
the federation clearing endpoints merge snapshots, run/settle/pipeline/tasks/
reports/history/trades across both systems, keep per-system success/failure
statuses, and route targeted task actions by system or account prefix.
"""

import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request

FAILS = 0


def check(cond, what):
    global FAILS
    if cond:
        return
    FAILS += 1
    sys.stderr.write("fail: %s\n" % what)


def free_port(host="127.0.0.1"):
    s = socket.socket()
    s.bind((host, 0))
    p = s.getsockname()[1]
    s.close()
    return p


def local_addr():
    """Return a non-loopback IPv4 address of this host when one exists."""
    for target in (("192.0.2.1", 9), ("8.8.8.8", 80)):
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            s.connect(target)
            addr = s.getsockname()[0]
            if addr and not addr.startswith("127."):
                return addr
        except OSError:
            pass
        finally:
            s.close()
    try:
        addr = socket.gethostbyname(socket.gethostname())
        if addr and not addr.startswith("127."):
            return addr
    except OSError:
        pass
    return "127.0.0.2"


def write(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8") as f:
        f.write(text)


class Client:
    def __init__(self, host, port):
        self.host = host
        self.port = port
        self.token = ""

    def req(self, method, path, body=None):
        data = None
        headers = {"Accept": "application/json"}
        if body is not None:
            data = json.dumps(body).encode()
            headers["Content-Type"] = "application/json"
        if self.token:
            headers["Authorization"] = "Bearer " + self.token
        r = urllib.request.Request("http://%s:%d%s" % (self.host, self.port, path),
                                   data=data, headers=headers, method=method)
        opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
        try:
            with opener.open(r, timeout=10) as resp:
                raw = resp.read().decode()
                status = resp.status
        except urllib.error.HTTPError as e:
            raw = e.read().decode()
            status = e.code
        try:
            j = json.loads(raw)
        except Exception:
            j = {"raw": raw}
        return status, j

    def login(self):
        for _ in range(200):
            for pw in ("pitlane-new", "pitlane"):
                try:
                    st, j = self.req("POST", "/api/login",
                                     {"user": "admin", "password": pw, "mode": "test"})
                    if st == 200 and j.get("code") == 0 and j.get("token"):
                        self.token = j["token"]
                        if not j.get("must_change"):
                            return True
                        st2, j2 = self.req("POST", "/api/user",
                                           {"action": "password", "user": "admin",
                                            "password": "pitlane-new"})
                        if st2 == 200 and j2.get("code") == 0:
                            self.token = ""
                            continue
                except Exception:
                    pass
            time.sleep(0.1)
        return False


def stop(proc):
    proc.terminate()
    try:
        proc.wait(timeout=4)
    except Exception:
        proc.kill()


def make_node(root, src, name, acct):
    os.makedirs(os.path.join(root, "run"), exist_ok=True)
    write(os.path.join(root, "paper.conf"),
          "mode = paper\ninstruments = 1\nwork_dir = %s\ncapital = 1000000\ncash = 1000000000\n"
          % os.path.join(root, "run"))
    write(os.path.join(root, "run", "ops.conf"),
          "web_root = %s\nsession_gate = 0\n" % os.path.join(src, "client"))
    write(os.path.join(root, "run", "accounts.conf"),
          "account = %s %s astock CNY 1000000000000 test\n" % (acct, name))
    write(os.path.join(root, "run", "instruments.conf"),
          "instrument = 1 astock CNY 100 1 0 23 min_fee=5\n")


def main():
    if len(sys.argv) < 3:
        sys.stderr.write("usage: federation_clearing_check.py <pitlane_trading> <source_dir>\n")
        return 2
    binary = os.path.abspath(sys.argv[1])
    src = os.path.abspath(sys.argv[2])
    tmp = tempfile.mkdtemp(prefix="pitlane_fed_clearing_")
    procs = []
    try:
        a = os.path.join(tmp, "nodeA")
        b = os.path.join(tmp, "nodeB")
        make_node(a, src, "NodeA", "acct-a")
        make_node(b, src, "NodeB", "acct-b")
        remote_host = local_addr()
        port_b = free_port(remote_host)
        port_a = free_port("127.0.0.1")
        pb = subprocess.Popen(
            [binary, "--full", "--web", str(port_b), "--web-bind", remote_host,
             "--ops-conf", os.path.join(b, "run", "ops.conf"), os.path.join(b, "paper.conf")],
            cwd=b, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        procs.append(pb)
        cb = Client(remote_host, port_b)
        check(cb.login(), "nodeB console login")
        if not cb.token:
            sys.stderr.write((pb.stdout.read() if pb.stdout else "")[-2000:] + "\n")
            return 1

        # Configure the coordinator (A) with B as a same-mode remote system on
        # a different interface/address than coordinator loopback.
        write(os.path.join(a, "run", "systems.conf"),
              "system = nodeB NodeB http://%s:%d test user=admin password=pitlane-new\n"
              % (remote_host, port_b))
        pa = subprocess.Popen(
            [binary, "--full", "--web", str(port_a), "--web-bind", "127.0.0.1",
             "--ops-conf", os.path.join(a, "run", "ops.conf"), os.path.join(a, "paper.conf")],
            cwd=a, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        procs.append(pa)
        ca = Client("127.0.0.1", port_a)
        check(ca.login(), "nodeA console login")
        if not ca.token:
            sys.stderr.write((pa.stdout.read() if pa.stdout else "")[-2000:] + "\n")
            return 1

        st, j = ca.req("GET", "/api/federation/systems")
        check(st == 200 and j.get("code") == 0 and len(j.get("systems", [])) == 1,
              "systems.conf lists nodeB: %s" % j)

        # 1. Merged snapshot: both accounts tagged with their owning system.
        st, j = ca.req("GET", "/api/federation/clearing")
        check(st == 200 and j.get("code") == 0 and j.get("failed") == 0, "unified snapshot ok: %s" % j)
        accts = {x.get("_sys"): x for x in j.get("accounts", [])}
        check(set(accts) == {"local", "nodeB"}, "snapshot has local and remote accounts: %s" % list(accts))
        check(accts.get("local", {}).get("id") == "acct-a", "local account id")
        check(accts.get("nodeB", {}).get("id") == "acct-b", "remote account id")
        check(accts.get("nodeB", {}).get("_native_id") == "acct-b", "remote native account id")
        check(len(j.get("systems", [])) == 2 and all(x.get("ok") == 1 for x in j["systems"]),
              "snapshot systems both ok: %s" % j.get("systems"))
        check(j.get("totals", {}).get("accounts") == 2, "snapshot totals accounts: %s" % j.get("totals"))

        # 2. Run snapshot across both systems; each writes its own CSV.
        st, j = ca.req("GET", "/api/federation/clearing?run=1")
        check(st == 200 and j.get("code") == 0 and j.get("action") == "run" and j.get("failed") == 0,
              "unified run ok: %s" % j)
        check(len(j.get("systems", [])) == 2 and all(x.get("action_ok") == 1 for x in j["systems"]),
              "run action_ok both systems")
        paths = j.get("paths", [])
        check(len(paths) == 2 and {x.get("sys") for x in paths} == {"local", "nodeB"},
              "run returned one path per system: %s" % paths)
        for p in paths:
            # On separate nodes the CSV only exists on the owning node; in this
            # single-host test both directories are local, so verify ownership
            # and existence there without assuming a shared filesystem.
            check(bool(p.get("path")) and os.path.exists(p["path"]), "run path exists: %s" % p)
            node = b if p.get("sys") == "nodeB" else a
            check(os.path.abspath(p.get("path", "")).startswith(os.path.abspath(node)),
                  "run path belongs to its system: %s" % p)

        # 3. Pipeline across both systems writes a snapshot on each.
        st, j = ca.req("GET", "/api/federation/clearing/pipeline?run=1")
        check(st == 200 and j.get("code") == 0 and j.get("run") == 1 and j.get("failed") == 0,
              "unified pipeline run ok: %s" % j)
        check(len(j.get("accounts", [])) == 2 and
              {x.get("_sys") for x in j["accounts"]} == {"local", "nodeB"},
              "pipeline merged accounts: %s" % j.get("accounts"))
        check(len(j.get("paths", [])) == 2, "pipeline paths per system: %s" % j.get("paths"))

        # 4. Settle across both systems; each records a settled day.
        st, j = ca.req("GET", "/api/federation/clearing?settle=1")
        check(st == 200 and j.get("code") == 0 and j.get("action") == "settle" and j.get("failed") == 0,
              "unified settle ok: %s" % j)
        check(all(x.get("settle_us", 0) > 0 for x in j.get("systems", [])),
              "settle_us on both systems: %s" % j.get("systems"))

        # 5. Task broadcast start creates one task per system.
        task_body = {"action": "start", "mode": "daily", "step_list": "import,clear,eval,report", "run": 1}
        st, j = ca.req("POST", "/api/federation/clearing/task", task_body)
        check(st == 200 and j.get("code") == 0 and j.get("failed") == 0, "task broadcast start: %s" % j)
        tasks = j.get("tasks", [])
        check(len(tasks) == 2 and {x.get("_sys") for x in tasks} == {"local", "nodeB"},
              "task broadcast created two tagged tasks: %s" % tasks)
        check(all(x.get("state") == "done" for x in tasks), "broadcast tasks done: %s" % tasks)
        check(len(j.get("systems", [])) == 2 and all(x.get("ok") == 1 for x in j["systems"]),
              "task broadcast systems ok: %s" % j.get("systems"))

        # 6. Task list merges both systems' tasks and keeps native ids.
        st, j = ca.req("GET", "/api/federation/clearing/task")
        check(st == 200 and j.get("code") == 0 and len(j.get("tasks", [])) == 2,
              "task list merged: %s" % j)
        check({x.get("_sys") for x in j.get("tasks", [])} == {"local", "nodeB"}, "task list systems")

        # 7. Targeted pending task on nodeB: run and cancel route by sys.
        st, j = ca.req("POST", "/api/federation/clearing/task",
                       {"action": "start", "sys": "nodeB", "mode": "daily",
                        "step_list": "import,clear", "run": 0})
        check(st == 200 and j.get("code") == 0 and len(j.get("tasks", [])) == 1,
              "targeted task start: %s" % j)
        pending = j["tasks"][0]
        check(pending.get("_sys") == "nodeB" and pending.get("state") == "pending",
              "targeted task is pending on nodeB: %s" % pending)
        nid = pending.get("id")
        st, j = ca.req("POST", "/api/federation/clearing/task",
                       {"action": "run", "id": nid, "sys": "nodeB"})
        check(st == 200 and j.get("code") == 0 and j.get("tasks", [{}])[0].get("state") == "done",
              "targeted task run: %s" % j)
        st, j = ca.req("POST", "/api/federation/clearing/task",
                       {"action": "start", "sys": "nodeB", "mode": "daily", "run": 0})
        nid2 = j.get("tasks", [{}])[0].get("id")
        st, j = ca.req("POST", "/api/federation/clearing/task",
                       {"action": "cancel", "id": nid2, "sys": "nodeB"})
        check(st == 200 and j.get("code") == 0 and j.get("tasks", [{}])[0].get("state") == "cancelled",
              "targeted task cancel: %s" % j)
        st, j = ca.req("POST", "/api/federation/clearing/task", {"action": "run", "id": nid})
        check(st == 400 and j.get("code") == 1 and "sys" in j.get("msg", ""),
              "run without sys rejected under multi-system: %s %s" % (st, j))
        # Account prefix targeting routes a task to its owning system too.
        st, j = ca.req("POST", "/api/federation/clearing/task",
                       {"action": "start", "acct": "nodeB:acct-b", "mode": "daily", "run": 0})
        check(st == 200 and j.get("code") == 0 and len(j.get("tasks", [])) == 1 and
              j.get("tasks", [{}])[0].get("_sys") == "nodeB" and
              len(j.get("systems", [])) == 1 and j.get("systems", [{}])[0].get("id") == "nodeB",
              "acct prefix targets nodeB task: %s" % j)
        nid3 = j.get("tasks", [{}])[0].get("id")
        st, j = ca.req("POST", "/api/federation/clearing/task",
                       {"action": "cancel", "id": nid3, "sys": "nodeB"})
        check(st == 200 and j.get("code") == 0, "cancel acct-targeted task")

        # 8. Unified final report lists one report per system.
        st, j = ca.req("GET", "/api/federation/clearing/report?warning=0&stop=0&initial=1000000")
        check(st == 200 and j.get("code") == 0, "unified report ok: %s" % j)
        reps = j.get("accounts", [])
        check(len(reps) == 2 and {x.get("_sys") for x in reps} == {"local", "nodeB"},
              "report merged per system: %s" % [x.get("_sys") for x in reps])
        check(all(isinstance(x.get("rows"), list) for x in reps), "reports carry rows")

        # 9. History / period / trades merge across systems.
        st, j = ca.req("GET", "/api/federation/clearing/history?days=8")
        check(st == 200 and j.get("code") == 0 and len(j.get("accounts", [])) == 2 and
              {x.get("_sys") for x in j["accounts"]} == {"local", "nodeB"}, "history merged")
        st, j = ca.req("GET", "/api/federation/clearing/period")
        check(st == 200 and j.get("code") == 0 and len(j.get("accounts", [])) == 2, "period merged")
        st, j = ca.req("GET", "/api/federation/clearing/trades?since=0")
        check(st == 200 and j.get("code") == 0 and len(j.get("systems", [])) == 2 and
              isinstance(j.get("trades"), list), "trades merged")

        # 10. Offline remote stays visible and fails the action without hiding
        # the healthy systems.
        write(os.path.join(a, "run", "systems.conf"),
              "system = nodeB NodeB http://%s:%d test user=admin password=pitlane-new\n"
              "system = dead Offline http://127.0.0.1:1 test token=bad\n" % (remote_host, port_b))
        st, j = ca.req("POST", "/api/federation/reload")
        check(st == 200 and j.get("code") == 0 and j.get("systems") == 2, "reload with dead remote")
        st, j = ca.req("GET", "/api/federation/clearing?run=1")
        check(st == 200 and j.get("code") == 1 and j.get("failed") == 1,
              "action with offline remote reports failure: %s" % j)
        sysmap = {x.get("id"): x for x in j.get("systems", [])}
        check(sysmap.get("dead", {}).get("ok") == 0 and bool(sysmap.get("dead", {}).get("error")),
              "offline system carries error: %s" % sysmap.get("dead"))
        check(sysmap.get("local", {}).get("ok") == 1 and sysmap.get("nodeB", {}).get("ok") == 1,
              "healthy systems still ok: %s" % sysmap)
        check(len(j.get("accounts", [])) == 2, "accounts still merged when one remote is down")
        st, j = ca.req("GET", "/api/federation/clearing")
        check(st == 200 and j.get("failed") == 1 and len(j.get("accounts", [])) == 2,
              "snapshot with offline remote keeps healthy rows")

        # 11. Unified frontend assets carry the federation wiring.
        req = urllib.request.Request("http://127.0.0.1:%d/assets/js/main.js" % port_a)
        opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
        with opener.open(req, timeout=10) as resp:
            js = resp.read().decode()
        check("/api/federation/clearing" in js and "uniClearSummary" in js and "ct_sys" in js,
              "unified frontend JS wires federation clearing")
    finally:
        for p in procs:
            stop(p)
        shutil.rmtree(tmp, ignore_errors=True)
    if FAILS:
        sys.stderr.write("%d federation clearing check(s) failed\n" % FAILS)
        return 1
    print("ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
