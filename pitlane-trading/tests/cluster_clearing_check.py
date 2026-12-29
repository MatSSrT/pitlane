#!/usr/bin/env python3
"""Cluster deployment clearing check.

Runs a real three-node paper cluster on loopback (engine, gateway, market-data
hosts each with their own desk, work directory, and consensus daemon) and
verifies that:

* orders committed through Raft fill on the gateway host, reports return
  through the log, and both funding accounts appear in the engine clearing book;
* snapshot/run/settle/pipeline/report/history/task/cash operations work from the
  engine console in cluster mode;
* restarting the engine role keeps the clearing book (trades, positions, cash
  moves, settled days) and the next fill reconciles cleanly;
* restarting a consensus daemon persists its commit index and does not replay
  already-applied orders/reports into the desk.
"""

import glob
import json
import os
import shutil
import socket
import struct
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
        for _ in range(150):
            for pw in ("pitlane-new", "pitlane"):
                try:
                    st, j = self.req("POST", "/api/login",
                                     {"user": "admin", "password": pw, "mode": "live"})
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


class Cluster:
    def __init__(self, tmp, trading, consensus, src):
        self.tmp = tmp
        self.trading = trading
        self.consensus = consensus
        self.src = src
        self.shared = os.path.join(tmp, "shared")
        self.nodes = {
            "engine": os.path.join(tmp, "node-engine"),
            "gw": os.path.join(tmp, "node-gw"),
            "md": os.path.join(tmp, "node-md"),
        }
        for d in self.nodes.values():
            os.makedirs(d, exist_ok=True)
        self.web = free_port()
        self.cluster_ports = [free_port(), free_port(), free_port()]
        self.procs = {}
        self.logs = {}
        self.client = Client(self.web)
        self._write_conf()

    def _write_conf(self):
        s = self.shared
        write(os.path.join(s, "live.conf"),
              "mode = live\nadapter = paper\ninstruments = 1,2\nstrategy = remote\nstrategy_seats = 1\n"
              "buy_px_x10000 = 999999999\nmax_spread_x10000 = 500\norder_qty = 1\n"
              "min_order_gap_us = 0\nmax_live_orders = 16\nconnect_timeout_s = 30\n"
              "cash = 1000000000000\nwork_dir = ./run\n")
        write(os.path.join(s, "accounts.conf"),
              "account = live-a LiveA future CNY 1000000000000 live\n"
              "account = live-b LiveB future CNY 1000000000000 live\n")
        write(os.path.join(s, "gateways.conf"),
              "gateway = cluster-paper-md md paper live-a 1 live\n"
              "gateway = cluster-paper-td td paper live-a 1 live\n"
              "gateway = cluster-paper-td-b td paper live-b 1 live\n")
        write(os.path.join(s, "instruments.conf"),
              "instrument = 1 future CNY 200 1000 120000 23 close_today_fee_ppm=46 short=1 gw=cluster-paper-td close_style=split\n"
              "instrument = 2 future CNY 10000 15 120000 23 close_today_fee_ppm=46 short=1 gw=cluster-paper-td-b close_style=split\n")
        write(os.path.join(s, "ops.conf"),
              "web_root = %s\nsession_gate = 0\nrisk_guard = 0\nsession_auction_price = 0\n"
              "stale_tick_us = 86400000000\nmax_manual_qty = 100\n"
              "max_manual_notional = 500000000000\nmax_manual_per_min = 100\n"
              % os.path.join(self.src, "client"))
        peers = "\n".join("peer%d = 127.0.0.1:%d" % (i, p) for i, p in enumerate(self.cluster_ports))
        common = "nodes = 3\n%s\n" % peers
        write(os.path.join(s, "cluster-engine.conf"),
              "node = 0\nlisten = 127.0.0.1:%d\n%s"
              "local_roles = engine\nengine_hosts = 1\naccount = 1\n"
              "intent_in = 1\nreport_out = 1\nsub_in = 1\nquote_in = 1\n"
              "election_ms = 200\nheartbeat_ms = 40\n"
              % (self.cluster_ports[0], common))
        write(os.path.join(s, "cluster-gw.conf"),
              "node = 1\nlisten = 127.0.0.1:%d\n%s"
              "local_roles = td\ngateways = cluster-paper-td,cluster-paper-td-b\n"
              "intent_out = 1\nreport_in = 1\nquote_in = 1\n"
              "election_ms = 200\nheartbeat_ms = 40\n"
              % (self.cluster_ports[1], common))
        write(os.path.join(s, "cluster-md.conf"),
              "node = 2\nlisten = 127.0.0.1:%d\n%s"
              "local_roles = md\nquote_out = 1\nsub_out = 1\n"
              "election_ms = 200\nheartbeat_ms = 40\n"
              % (self.cluster_ports[2], common))

    def start(self, tag, exe, args, work):
        log = open(os.path.join(self.nodes[work], tag + ".log"), "a")
        env = os.environ.copy()
        env["PITLANE_WORK_DIR"] = self.nodes[work]
        p = subprocess.Popen([exe] + args, cwd=self.src, env=env,
                             stdout=log, stderr=subprocess.STDOUT)
        self.procs[tag] = (p, log)
        return p

    def stop(self, tag):
        item = self.procs.pop(tag, None)
        if not item:
            return
        p, log = item
        if p.poll() is None:
            p.terminate()
        try:
            p.wait(timeout=4)
        except Exception:
            p.kill()
        log.close()

    def start_engine_role(self, reset=False):
        args = ["--role", "engine", "--web", str(self.web),
                "--cluster", os.path.join(self.shared, "cluster-engine.conf"),
                "--ops-conf", os.path.join(self.shared, "ops.conf")]
        if reset:
            args.append("--reset-desk")
        args.append(os.path.join(self.shared, "live.conf"))
        return self.start("engine", self.trading, args, "engine")

    def start_all(self):
        self.start_engine_role(reset=True)
        time.sleep(0.8)
        self.start("td", self.trading,
                   ["--role", "td", "--cluster", os.path.join(self.shared, "cluster-gw.conf"),
                    "--ops-conf", os.path.join(self.shared, "ops.conf"), "--reset-desk",
                    os.path.join(self.shared, "live.conf")], "gw")
        self.start("md", self.trading,
                   ["--role", "md", "--cluster", os.path.join(self.shared, "cluster-md.conf"),
                    "--ops-conf", os.path.join(self.shared, "ops.conf"), "--reset-desk",
                    os.path.join(self.shared, "live.conf")], "md")
        time.sleep(0.8)
        # Elect the market-data/gateway pair first so the engine daemon joins
        # as a follower; cluster clearing must work when the engine host is not
        # the leader and its orders/reports are forwarded through another node.
        self.start("md-consensus", self.consensus,
                   ["--cluster", os.path.join(self.shared, "cluster-md.conf"),
                    "--ops-conf", os.path.join(self.shared, "ops.conf"),
                    os.path.join(self.shared, "live.conf")], "md")
        self.start("gw-consensus", self.consensus,
                   ["--cluster", os.path.join(self.shared, "cluster-gw.conf"),
                    "--ops-conf", os.path.join(self.shared, "ops.conf"),
                    os.path.join(self.shared, "live.conf")], "gw")
        time.sleep(1.0)
        self.start("engine-consensus", self.consensus,
                   ["--cluster", os.path.join(self.shared, "cluster-engine.conf"),
                    "--ops-conf", os.path.join(self.shared, "ops.conf"),
                    os.path.join(self.shared, "live.conf")], "engine")

    def stop_all(self):
        for tag in list(self.procs):
            self.stop(tag)

    def clearing(self, acct_id):
        st, j = self.client.req("GET", "/api/clearing")
        if st != 200:
            return {}
        for a in j.get("accounts", []):
            if a.get("id") == acct_id:
                return a
        return {}

    def wait_fill(self, acct_id, trades, timeout=8.0):
        end = time.time() + timeout
        last = {}
        while time.time() < end:
            last = self.clearing(acct_id)
            if last.get("trades") == trades and last.get("rows"):
                return last
            time.sleep(0.2)
        return last

    def quote_ask(self, name):
        st, q = self.client.req("GET", "/api/quotes")
        for row in (q.get("quotes") or []):
            if row.get("name") == name and row.get("ask", 0) > 0:
                return row["ask"]
        return 0

    def wait_quote_ask(self, name, timeout=8.0):
        end = time.time() + timeout
        while time.time() < end:
            px = self.quote_ask(name)
            if px > 0:
                return px
            time.sleep(0.1)
        return 0

    def order(self, name, acct, px):
        return self.client.req("POST", "/api/order",
                               {"action": "new", "name": name, "side": 1, "qty": 1,
                                "px": px, "acct": acct, "off": 0, "px_mode": 0, "tif": 2})


def main():
    if len(sys.argv) < 4:
        sys.stderr.write("usage: cluster_clearing_check.py <pitlane_trading> <pitlane_consensus> <source_dir>\n")
        return 2
    trading = os.path.abspath(sys.argv[1])
    consensus = os.path.abspath(sys.argv[2])
    src = os.path.abspath(sys.argv[3])
    tmp = tempfile.mkdtemp(prefix="pitlane_cluster_clearing_")
    cl = Cluster(tmp, trading, consensus, src)
    try:
        cl.start_all()
        check(cl.client.login(), "engine console login")
        if not cl.client.token:
            return 1
        st, j = cl.client.req("GET", "/api/cluster")
        check(st == 200 and j.get("node") == 0 and j.get("nodes") == 3,
              "cluster info node=0 nodes=3: %s" % j)
        plog = os.path.join(cl.nodes["engine"], "engine-consensus.log")
        deadline = time.time() + 3
        leader = None
        while time.time() < deadline and leader is None:
            if os.path.exists(plog):
                txt = open(plog, encoding="utf-8", errors="replace").read()
                for cand in ("leader=1", "leader=2"):
                    if cand in txt:
                        leader = cand
                        break
            if leader is None:
                time.sleep(0.1)
        check(leader is not None, "engine daemon follows a non-engine Raft leader")
        st, j = cl.client.req("POST", "/api/risk/limits",
                              {"max_order_qty": 1000, "max_order_notional": 100000000000,
                               "max_pos_long": 1000000000, "max_pos_short": 1000000000,
                               "max_daily_notional": 100000000000, "price_band_ppm": 2000000,
                               "tick_size": 0, "lot_size": 0, "max_orders_per_sec": 100,
                               "max_live_orders": 32})
        check(st == 200 and j.get("code") == 0, "risk limits set")
        # Wait for the market tape to reach the engine host and its board.
        ask1 = ask2 = 0
        for _ in range(100):
            st, q = cl.client.req("GET", "/api/quotes")
            for row in (q.get("quotes") or []):
                if row.get("name") == 1 and row.get("ask", 0) > 0:
                    ask1 = row["ask"]
                if row.get("name") == 2 and row.get("ask", 0) > 0:
                    ask2 = row["ask"]
            if ask1 > 0 and ask2 > 0:
                break
            time.sleep(0.1)
        check(ask1 > 0 and ask2 > 0, "quotes reached engine host: %s %s" % (ask1, ask2))
        st, j = cl.order(1, "live-a", cl.wait_quote_ask(1) + 1000)
        check(st == 200 and j.get("code") == 0, "place order live-a: %s" % j)
        st, j = cl.order(2, "live-b", cl.wait_quote_ask(2) + 1000)
        check(st == 200 and j.get("code") == 0, "place order live-b: %s" % j)
        ca = cl.wait_fill("live-a", 1)
        cb = cl.wait_fill("live-b", 1)
        check(ca.get("trades") == 1 and ca.get("turnover", 0) > 0 and ca.get("recon_diff") == 0,
              "clearing live-a sees replicated fill: %s" % ca)
        check(cb.get("trades") == 1 and cb.get("turnover", 0) > 0 and cb.get("recon_diff") == 0,
              "clearing live-b sees replicated fill: %s" % cb)
        rows_a = ca.get("rows") or []
        rows_b = cb.get("rows") or []
        check(len(rows_a) == 1 and rows_a[0].get("long") == 1, "live-a long=1: %s" % rows_a)
        check(len(rows_b) == 1 and rows_b[0].get("long") == 1, "live-b long=1: %s" % rows_b)

        # Console clearing operations in cluster mode.
        st, j = cl.client.req("GET", "/api/clearing?run=1")
        check(st == 200 and j.get("code") == 0 and os.path.exists(j.get("path", "")),
              "snapshot run writes CSV: %s" % j)
        st, j = cl.client.req("GET", "/api/clearing/pipeline?run=1")
        check(st == 200 and "accounts" in j and all(a.get("failed") == 0 for a in j["accounts"]),
              "clearing pipeline ok: %s" % j)
        st, j = cl.client.req("GET", "/api/clearing?settle=1")
        check(st == 200 and j.get("code") == 0 and j.get("settle_us", 0) > 0,
              "settle day ok: %s" % j)
        st, j = cl.client.req("GET", "/api/clearing/report?export=1")
        check(st == 200 and j.get("code") == 0 and os.path.exists(j.get("path", "")),
              "report export ok: %s" % j)
        st, j = cl.client.req("GET", "/api/clearing/history?days=8")
        hist = {a.get("id"): a.get("days", []) for a in j.get("accounts", [])}
        check(st == 200 and len(hist.get("live-a", [])) == 1 and hist["live-a"][0].get("trades") == 1,
              "history has settled day: %s" % j)
        st, j = cl.client.req("GET", "/api/clearing/period")
        check(st == 200 and len(j.get("accounts", [])) == 2, "period view ok: %s" % j)
        st, j = cl.client.req("POST", "/api/clearing/cash",
                              {"acct": "live-a", "action": "deposit", "amount": 1234, "ccy": "CNY"})
        check(st == 200 and j.get("code") == 0, "cash deposit queued: %s" % j)
        st, j = cl.client.req("POST", "/api/clearing/task",
                              {"action": "start", "kind": "daily"})
        check(st == 200 and j.get("code") == 0 and (j.get("task") or {}).get("id"),
              "clearing task starts: %s" % j)
        deadline = time.time() + 5
        while time.time() < deadline and cl.clearing("live-a").get("deposits") != 1234:
            time.sleep(0.15)
        ca = cl.clearing("live-a")
        check(ca.get("deposits") == 1234 and len(ca.get("days") or []) == 1 and ca.get("trades") == 1,
              "cash and settle visible before restart: %s" % ca)

        # Restart the engine role; the clearing book must survive from its
        # durable state and the re-seeded PMS must reconcile without a phantom diff.
        cl.stop("engine")
        time.sleep(0.3)
        cl.start_engine_role(reset=False)
        time.sleep(1.5)
        cl.client.token = ""
        check(cl.client.login(), "engine console login after restart")
        time.sleep(1.5)
        ca = cl.wait_fill("live-a", 1)
        cb = cl.wait_fill("live-b", 1)
        check(ca.get("trades") == 1 and ca.get("deposits") == 1234 and len(ca.get("days") or []) == 1 and
              len(ca.get("rows") or []) == 1 and ca["rows"][0].get("long") == 1,
              "clearing restored after engine role restart: %s" % ca)
        check(ca.get("recon_diff") == 0 and cb.get("recon_diff") == 0,
              "recon clean after restart: %s / %s" % (ca.get("recon_diff"), cb.get("recon_diff")))
        st, j = cl.order(1, "live-a", cl.wait_quote_ask(1) + 1000)
        check(st == 200 and j.get("code") == 0, "place post-restart order: %s" % j)
        ca = cl.wait_fill("live-a", 2)
        check(ca.get("trades") == 2 and ca.get("recon_diff") == 0 and
              (ca.get("rows") or [{}])[0].get("long") == 2,
              "post-restart fill accumulates into restored book: %s" % ca)

        # Restart the gateway consensus daemon: the persisted commit index must
        # stop old intents from replaying into the desk while new orders still flow.
        meta = os.path.join(cl.nodes["gw"], "cluster.meta")
        raw = open(meta, "rb").read() if os.path.exists(meta) else b""
        magic, version = struct.unpack("<IH", raw[:6]) if len(raw) >= 6 else (0, 0)
        commit = struct.unpack("<q", raw[24:32])[0] if len(raw) >= 32 else 0
        check(magic == 0x504C434D and version == 2 and commit > 0,
              "gateway consensus meta persisted commit: %s %s %s" % (magic, version, commit))
        cl.stop("gw-consensus")
        time.sleep(0.2)
        cl.start("gw-consensus", cl.consensus,
                 ["--cluster", os.path.join(cl.shared, "cluster-gw.conf"),
                  "--ops-conf", os.path.join(cl.shared, "ops.conf"),
                  os.path.join(cl.shared, "live.conf")], "gw")
        time.sleep(1.0)
        st, j = cl.order(2, "live-b", cl.wait_quote_ask(2) + 1000)
        check(st == 200 and j.get("code") == 0, "place order after gateway daemon restart: %s" % j)
        cb = cl.wait_fill("live-b", 2)
        check(cb.get("trades") == 2 and cb.get("recon_diff") == 0 and
              (cb.get("rows") or [{}])[0].get("long") == 2,
              "gateway daemon restart keeps clearing consistent: %s" % cb)
        raw2 = open(meta, "rb").read() if os.path.exists(meta) else b""
        commit2 = struct.unpack("<q", raw2[24:32])[0] if len(raw2) >= 32 else 0
        check(commit2 > commit, "gateway daemon advanced committed log after restart: %s" % commit2)

        # Take the gateway host offline while an order is committed by the
        # remaining quorum, then bring it back. The daemon must catch up on the
        # missed Intent (not skip it) and clearing must book the fill once.
        cl.stop("gw-consensus")
        st, j = cl.order(1, "live-a", cl.wait_quote_ask(1) + 1000)
        check(st == 200 and j.get("code") == 0, "place order while gateway daemon offline: %s" % j)
        time.sleep(0.8)
        ca = cl.clearing("live-a")
        check(ca.get("trades") == 2, "offline gateway has not filled the queued order: %s" % ca)
        cl.start("gw-consensus", cl.consensus,
                 ["--cluster", os.path.join(cl.shared, "cluster-gw.conf"),
                  "--ops-conf", os.path.join(cl.shared, "ops.conf"),
                  os.path.join(cl.shared, "live.conf")], "gw")
        ca = cl.wait_fill("live-a", 3)
        check(ca.get("trades") == 3 and ca.get("recon_diff") == 0 and
              (ca.get("rows") or [{}])[0].get("long") == 3,
              "gateway daemon catch-up fills the queued order once: %s" % ca)

        print("cluster clearing check ok: trades live-a=%s live-b=%s commit=%s"
              % (cl.clearing("live-a").get("trades"), cl.clearing("live-b").get("trades"), commit2))
    finally:
        cl.stop_all()
        audit_dir = os.environ.get("PITLANE_CLUSTER_AUDIT_DIR")
        if audit_dir:
            os.makedirs(audit_dir, exist_ok=True)
            for node, d in cl.nodes.items():
                dst = os.path.join(audit_dir, "node-" + node)
                os.makedirs(dst, exist_ok=True)
                for name in sorted(os.listdir(d)):
                    if name.endswith(".log") or name == "cluster.meta":
                        shutil.copy2(os.path.join(d, name), os.path.join(dst, name))
            for path in sorted(glob.glob(os.path.join(cl.shared, "clear-state-*.bin"))):
                shutil.copy2(path, os.path.join(audit_dir, os.path.basename(path)))
        if FAILS:
            for path in sorted(glob.glob(os.path.join(tmp, "node-*", "*.log"))):
                sys.stderr.write("--- %s\n" % path)
                sys.stderr.write(open(path, encoding="utf-8", errors="replace").read()[-1500:] + "\n")
        if FAILS:
            sys.stderr.write("kept temp dir: %s\n" % tmp)
        else:
            shutil.rmtree(tmp, ignore_errors=True)
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())
