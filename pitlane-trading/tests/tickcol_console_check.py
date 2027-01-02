#!/usr/bin/env python3
"""Console API check for the tickcol adapter contract.

Starts the real paper console, exercises the built-in tickcol adapter through
the HTTP API, then switches tickcol.conf to an external shared-library adapter
and asserts that the same console endpoints keep working.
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


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


def write(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8") as f:
        f.write(text)


class Client:
    def __init__(self, port):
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
        r = urllib.request.Request("http://127.0.0.1:%d%s" % (self.port, path),
                                   data=data, headers=headers, method=method)
        opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
        try:
            with opener.open(r, timeout=15) as resp:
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
        for _ in range(80):
            try:
                st, j = self.req("POST", "/api/login",
                                 {"user": "admin", "password": "pitlane", "mode": "test"})
                if st == 200 and j.get("code") == 0 and j.get("token"):
                    self.token = j["token"]
                    if not j.get("must_change"):
                        return True
                    st2, j2 = self.req("POST", "/api/user",
                                       {"action": "password", "user": "admin", "password": "pitlane-new"})
                    if st2 == 200 and j2.get("code") == 0:
                        st3, j3 = self.req("POST", "/api/login",
                                           {"user": "admin", "password": "pitlane-new", "mode": "test"})
                        if st3 == 200 and j3.get("code") == 0 and j3.get("token"):
                            self.token = j3["token"]
                            return True
            except Exception:
                pass
            time.sleep(0.1)
        return False

    def login_as(self, user, password, mode="test"):
        for _ in range(80):
            try:
                st, j = self.req("POST", "/api/login",
                                 {"user": user, "password": password, "mode": mode})
                if st == 200 and j.get("code") == 0 and j.get("token"):
                    self.token = j["token"]
                    return True
            except Exception:
                pass
            time.sleep(0.1)
        return False


def main():
    if len(sys.argv) < 4:
        sys.stderr.write("usage: tickcol_console_check.py <pitlane_trading> <source_dir> <mock_adapter_so>\n")
        return 2
    binary = os.path.abspath(sys.argv[1])
    src = os.path.abspath(sys.argv[2])
    mock_so = os.path.abspath(sys.argv[3])
    tmp = tempfile.mkdtemp(prefix="pitlane_tickcol_console_")
    try:
        os.makedirs(os.path.join(tmp, "run", "data"), exist_ok=True)
        write(os.path.join(tmp, "run", "ops.conf"), "web_root = %s\n" % os.path.join(src, "client"))
        write(os.path.join(tmp, "paper.conf"),
              "mode = paper\ninstruments = au2602\nwork_dir = %s\ncapital = 1000000\ncash = 1000000000\n"
              % os.path.join(tmp, "run"))
        write(os.path.join(tmp, "run", "data", "tk_quotes.csv"),
              "exch_us,local_us,bid_px,ask_px,last_px,bid_qty,ask_qty,last_qty\n"
              "1000000,1000001,100,102,101,10,12,1\n"
              "1200000,1200001,101,103,102,11,13,2\n"
              "2400000,2400001,102,104,103,12,14,3\n"
              "2600000,2600001,103,105,104,13,15,4\n"
              "3600000,3600001,104,106,105,14,16,5\n"
              "3800000,3800001,105,107,106,15,17,6\n")
        write(os.path.join(tmp, "run", "data", "tk_quotes2.csv"),
              "exch_us,local_us,bid_px,ask_px,last_px,bid_qty,ask_qty,last_qty\n"
              "4000000,4000001,106,108,107,16,18,7\n"
              "4200000,4200001,107,109,108,17,19,8\n")

        port = free_port()
        procs = []
        proc = subprocess.Popen(
            [binary, "--full", "--web", str(port), "--web-bind", "127.0.0.1",
             "--ops-conf", os.path.join(tmp, "run", "ops.conf"),
             os.path.join(tmp, "paper.conf")],
            cwd=tmp, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        procs.append(proc)
        try:
            cl = Client(port)
            check(cl.login(), "console login")
            if not cl.token:
                out = proc.stdout.read() if proc.stdout else ""
                sys.stderr.write(out[-2000:] + "\n")
                return 1

            st, j = cl.req("GET", "/api/tickcol/status")
            check(st == 200 and j.get("code") == 0, "tickcol status")
            check(j.get("loaded") is True and j.get("builtin_available") is True, "builtin loaded: %s" % j)
            check((j.get("adapter") or {}).get("id") == "builtin", "builtin adapter id")
            check(int((j.get("adapter") or {}).get("caps") or 0) & 16 != 0, "builtin import capability")
            check((j.get("config") or {}).get("root", "").endswith("/run/tickcol"), "default root: %s" % j.get("config"))

            st, j = cl.req("POST", "/api/tickcol/import",
                           {"csv": "run/data/tk_quotes.csv", "market": "astock",
                            "instrument": "600519", "freq": "tick", "append": 0,
                            "compression": 0, "level": 1})
            check(st == 200 and j.get("code") == 0 and j.get("rows") == 6, "tickcol import: %s %s" % (st, j))

            st, j = cl.req("GET", "/api/tickcol/catalog")
            check(st == 200 and j.get("code") == 0 and j.get("count") == 1, "tickcol catalog: %s %s" % (st, j))
            parts = j.get("parts") or []
            check(bool(parts) and parts[0].get("rows") == 6 and "exch_us" in parts[0].get("schema", ""),
                  "tickcol catalog partition: %s" % parts)
            check((j.get("snapshot_path") or "").endswith("/run/tickcol_snapshot.tsv"),
                  "default snapshot path: %s" % j.get("snapshot_path"))

            st, j = cl.req("POST", "/api/tickcol/catalog/build", {})
            check(st == 200 and j.get("code") == 0 and (j.get("snapshot") or {}).get("count") == 1,
                  "tickcol snapshot build: %s %s" % (st, j))
            st, j = cl.req("GET", "/api/tickcol/catalog/verify")
            check(st == 200 and j.get("code") == 0 and (j.get("report") or {}).get("ok") is True,
                  "tickcol snapshot verify clean: %s %s" % (st, j))
            st, j = cl.req("GET", "/api/tickcol/catalog/diff")
            check(st == 200 and j.get("code") == 0 and (j.get("report") or {}).get("ok") is True,
                  "tickcol snapshot diff clean")

            st, j = cl.req("GET", "/api/tickcol/bars?market=astock&instrument=600519&freq=tick&interval_us=1000000")
            check(st == 200 and j.get("code") == 0 and j.get("count", 0) >= 2, "tickcol bars: %s %s" % (st, j))
            st, j = cl.req("GET", "/api/tickcol/stats?market=astock&instrument=600519&freq=tick")
            check(st == 200 and j.get("code") == 0 and j.get("count") == 6, "tickcol stats: %s %s" % (st, j))
            st, j = cl.req("GET", "/api/tickcol/features?market=astock&instrument=600519&freq=tick&limit=4")
            check(st == 200 and j.get("code") == 0 and j.get("rows") == 4 and j.get("ncols") == 6,
                  "tickcol features: %s %s" % (st, j))
            check((j.get("names") or [])[:1] == ["last_px"], "tickcol feature names: %s" % j.get("names"))

            st, j = cl.req("POST", "/api/tickcol/features/export",
                           {"market": "astock", "instrument": "600519", "freq": "tick",
                            "out": "run/data/tk_features.npy", "limit": 0})
            check(st == 200 and j.get("code") == 0 and j.get("rows") == 6 and j.get("ncols") == 6,
                  "tickcol export features: %s %s" % (st, j))
            npy_path = os.path.join(tmp, "run", "data", "tk_features.npy")
            check(os.path.exists(npy_path), "tickcol npy exists")
            if os.path.exists(npy_path):
                with open(npy_path, "rb") as f:
                    head = f.read(8)
                check(head[:6] == b"\x93NUMPY", "tickcol npy magic")

            st, j = cl.req("POST", "/api/tickcol/import",
                           {"csv": "run/data/tk_quotes2.csv", "market": "astock",
                            "instrument": "600519", "freq": "tick", "append": 1,
                            "compression": 0, "level": 1})
            check(st == 200 and j.get("code") == 0 and j.get("rows") == 2 and j.get("versions") == 2,
                  "tickcol append: %s %s" % (st, j))
            st, j = cl.req("GET", "/api/tickcol/catalog/verify")
            rep = j.get("report") or {}
            check(st == 200 and j.get("code") == 0 and rep.get("ok") is False and rep.get("changed") == 1 and
                  rep.get("delta_rows") == 2, "tickcol drift detected: %s" % j)
            st, j = cl.req("POST", "/api/tickcol/catalog/build", {})
            check(st == 200 and j.get("code") == 0, "tickcol rebuild snapshot")
            st, j = cl.req("GET", "/api/tickcol/catalog/verify")
            check(st == 200 and (j.get("report") or {}).get("ok") is True, "tickcol snapshot clean after rebuild")

            # Switch to an external tickcol-like adapter; console endpoints stay the same.
            st, j = cl.req("POST", "/api/tickcol/config",
                           {"adapter": mock_so, "root": "mock://dataset", "options": ""})
            check(st == 200 and j.get("code") == 0 and j.get("loaded") is True,
                  "tickcol config external adapter: %s %s" % (st, j))
            check((j.get("adapter") or {}).get("id") == "mock-ext", "external adapter id: %s" % j.get("adapter"))
            check((j.get("config") or {}).get("root") == "mock://dataset", "external adapter root")
            conf_path = os.path.join(tmp, "run", "tickcol.conf")
            check(os.path.exists(conf_path), "tickcol.conf exists")
            if os.path.exists(conf_path):
                with open(conf_path, encoding="utf-8") as f:
                    conf_text = f.read()
                check("adapter = " + mock_so in conf_text and "root = mock://dataset" in conf_text,
                      "tickcol.conf persisted")

            st, j = cl.req("GET", "/api/tickcol/catalog")
            parts = j.get("parts") or []
            check(st == 200 and j.get("code") == 0 and j.get("count") == 1 and parts and
                  parts[0].get("market") == "mock" and parts[0].get("rows") == 100,
                  "external catalog through same API: %s %s" % (st, j))
            st, j = cl.req("GET", "/api/tickcol/bars?market=mock&instrument=EXT&freq=tick")
            check(st == 200 and j.get("code") == 0 and j.get("count") == 2, "external bars through same API")
            st, j = cl.req("GET", "/api/tickcol/stats?market=mock&instrument=EXT&freq=tick")
            check(st == 200 and j.get("code") == 0 and j.get("count") == 1, "external stats through same API")
            st, j = cl.req("GET", "/api/tickcol/features?market=mock&instrument=EXT&freq=tick")
            check(st == 200 and j.get("code") == 0 and j.get("rows") == 2 and j.get("ncols") == 2,
                  "external features through same API")
            st, j = cl.req("POST", "/api/tickcol/import",
                           {"csv": "run/data/tk_quotes.csv", "market": "mock",
                            "instrument": "EXT", "freq": "tick"})
            check(st == 400 and j.get("code") == 1 and "unsupported" in j.get("msg", ""),
                  "external read-only import rejected: %s %s" % (st, j))
            st, j = cl.req("GET", "/api/tickcol/catalog/verify")
            check(st == 400 and j.get("code") == 1 and "mismatch" in j.get("msg", ""),
                  "snapshot adapter mismatch rejected: %s %s" % (st, j))
            st, j = cl.req("POST", "/api/tickcol/catalog/build", {})
            check(st == 200 and j.get("code") == 0, "external snapshot build")
            st, j = cl.req("GET", "/api/tickcol/catalog/verify")
            check(st == 200 and (j.get("report") or {}).get("ok") is True, "external snapshot verify")

            st, rj = cl.req("GET", "/assets/legacy.html")
            html = rj.get("raw", "") if isinstance(rj, dict) else ""
            check(st == 200 and 'id="tk_status"' in html and 'id="tk_parts"' in html and
                  'id="tk_import_btn"' in html and 'id="tk_bars_rows"' in html,
                  "console tickcol markup")
            st, rj = cl.req("GET", "/assets/js/main.js")
            js = rj.get("raw", "") if isinstance(rj, dict) else ""
            check(st == 200 and "/api/tickcol/status" in js and "tkConfigSave" in js and
                  "tkExportFeatures" in js and "Object.assign(window" in js,
                  "console tickcol javascript")
            check(js.count('p0.startsWith("/api/tickcol/")') >= 2, "unified tickcol GET/POST routing")
            check('secId === "p-data"' in js and "window.tkLoad" in js and "window.tkCatalog" in js,
                  "unified data-source selector refreshes tickcol")
            check("tkCaps(ad.caps, 16)" in js and "has(P.GATEWAY)" in js, "tickcol capability and permission gating")

            # Remote multi-system: each full system keeps its own tickcol adapter,
            # config and data; the proxy mirrors local read/write permissions.
            remote_dir = os.path.join(tmp, "remote")
            os.makedirs(os.path.join(remote_dir, "run", "data"), exist_ok=True)
            write(os.path.join(remote_dir, "run", "ops.conf"),
                  "web_root = %s\n" % os.path.join(src, "client"))
            write(os.path.join(remote_dir, "paper.conf"),
                  "mode = paper\ninstruments = au2602\nwork_dir = %s\ncapital = 1000000\ncash = 1000000000\n"
                  % os.path.join(remote_dir, "run"))
            write(os.path.join(remote_dir, "run", "data", "tk_quotes.csv"),
                  "exch_us,local_us,bid_px,ask_px,last_px,bid_qty,ask_qty,last_qty\n"
                  "1000000,1000001,100,102,101,10,12,1\n"
                  "1200000,1200001,101,103,102,11,13,2\n"
                  "2400000,2400001,102,104,103,12,14,3\n"
                  "2600000,2600001,103,105,104,13,15,4\n"
                  "3600000,3600001,104,106,105,14,16,5\n"
                  "3800000,3800001,105,107,106,15,17,6\n")
            remote_port = free_port()
            remote_proc = subprocess.Popen(
                [binary, "--full", "--web", str(remote_port), "--web-bind", "127.0.0.1",
                 "--ops-conf", os.path.join(remote_dir, "run", "ops.conf"),
                 os.path.join(remote_dir, "paper.conf")],
                cwd=remote_dir, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            procs.append(remote_proc)
            rcl = Client(remote_port)
            check(rcl.login(), "remote console login")
            if rcl.token:
                write(os.path.join(tmp, "run", "systems.conf"),
                      "system = peer Peer http://127.0.0.1:%d test token=%s\n" % (remote_port, rcl.token))
                st, j = cl.req("POST", "/api/federation/reload", {})
                check(st == 200 and j.get("code") == 0 and j.get("systems") == 1,
                      "federation reload: %s %s" % (st, j))
                st, j = cl.req("GET", "/api/remote/peer/api/tickcol/status")
                check(st == 200 and j.get("code") == 0 and (j.get("adapter") or {}).get("id") == "builtin" and
                      (j.get("config") or {}).get("root", "").endswith("/remote/run/tickcol"),
                      "remote tickcol status is independent: %s %s" % (st, j))
                st, j = cl.req("POST", "/api/remote/peer/api/tickcol/import",
                               {"csv": "run/data/tk_quotes.csv", "market": "astock",
                                "instrument": "600519", "freq": "tick", "append": 0,
                                "compression": 0, "level": 1})
                check(st == 200 and j.get("code") == 0 and j.get("rows") == 6,
                      "remote tickcol import: %s %s" % (st, j))
                st, j = cl.req("GET", "/api/remote/peer/api/tickcol/catalog")
                check(st == 200 and j.get("code") == 0 and j.get("count") == 1 and
                      (j.get("parts") or [{}])[0].get("rows") == 6,
                      "remote tickcol catalog: %s %s" % (st, j))
                st, j = cl.req("GET", "/api/tickcol/catalog")
                check(st == 200 and j.get("code") == 0 and
                      (j.get("parts") or [{}])[0].get("market") == "mock",
                      "local tickcol stays separate from remote")
                st, j = cl.req("POST", "/api/remote/peer/api/tickcol/catalog/build", {})
                check(st == 200 and j.get("code") == 0, "remote tickcol snapshot build")
                st, j = cl.req("POST", "/api/user",
                               {"action": "add", "user": "trader1", "password": "trader1pw", "role": "trader"})
                check(st == 200 and j.get("code") == 0, "create trader user")
                tr = Client(port)
                check(tr.login_as("trader1", "trader1pw"), "trader login")
                if tr.token:
                    st, j = tr.req("GET", "/api/remote/peer/api/tickcol/status")
                    check(st == 200 and j.get("code") == 0, "trader remote tickcol read allowed: %s %s" % (st, j))
                    st, j = tr.req("POST", "/api/remote/peer/api/tickcol/config",
                                   {"adapter": "builtin", "root": "peer://bad", "options": ""})
                    check(st == 403 and j.get("code") == 7,
                          "trader remote tickcol write denied: %s %s" % (st, j))
                    st, j = tr.req("POST", "/api/remote/peer/api/tickcol/catalog/build", {})
                    check(st == 403 and j.get("code") == 7,
                          "trader remote tickcol build denied: %s %s" % (st, j))
        finally:
            for p in procs:
                p.terminate()
            for p in procs:
                try:
                    p.wait(timeout=5)
                except Exception:
                    p.kill()
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    if FAILS:
        sys.stderr.write("%d tickcol console check(s) failed\n" % FAILS)
        return 1
    print("tickcol console checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
