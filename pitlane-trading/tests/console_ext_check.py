#!/usr/bin/env python3
"""End-to-end check for the console data-quality, clearing-task,
settlement-detail, and strategy-following endpoints.

Starts the real paper console on loopback, logs in as the seeded admin, feeds
it small deterministic CSV/conf fixtures, and asserts the API contracts.
"""

import json
import math
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time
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
        for _ in range(80):
            try:
                st, j = self.req("POST", "/api/login",
                                 {"user": "admin", "password": "pitlane", "mode": "test"})
                if st == 200 and j.get("code") == 0 and j.get("token"):
                    self.token = j["token"]
                    if not j.get("must_change"):
                        return True
                    # The seeded admin must replace its password on first login.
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


def main():
    if len(sys.argv) < 3:
        sys.stderr.write("usage: console_ext_check.py <pitlane_trading> <source_dir>\n")
        return 2
    binary = os.path.abspath(sys.argv[1])
    src = os.path.abspath(sys.argv[2])
    tmp = tempfile.mkdtemp(prefix="pitlane_console_ext_")
    try:
        os.makedirs(os.path.join(tmp, "run", "data"), exist_ok=True)
        write(os.path.join(tmp, "run", "ops.conf"), "web_root = %s\n" % os.path.join(src, "client"))
        write(os.path.join(tmp, "paper.conf"),
              "mode = paper\ninstruments = au2602\nwork_dir = %s\ncapital = 1000000\ncash = 1000000000\n"
              % os.path.join(tmp, "run"))
        quotes = ("ts_us,bid,ask,last,bid_qty,ask_qty,volume\n"
                  "1000000,100000,100100,100050,10,20,5\n"
                  "2000000,100100,100200,100150,11,21,6\n"
                  "2000000,100200,100100,100100,11,21,6\n"   # crossed
                  "3000000,100000,100100,160000,11,21,6\n"   # jump
                  "10000000,100100,100200,100150,11,21,6\n")  # gap
        write(os.path.join(tmp, "run", "data", "quotes.csv"), quotes)
        # minute 2000..2002, one missing minute
        ticks = ("ts,px,qty\n"
                 "120000000000,100000,100\n"
                 "120030000000,102000,100\n"
                 "120120000000,104000,50\n")
        write(os.path.join(tmp, "run", "data", "ticks.csv"), ticks)
        write(os.path.join(tmp, "run", "data_checks.conf"),
              "check = 1 quotes run/data/quotes.csv max_age_sec=86400 same_day=1 min_rows=3 enabled=1\n")
        write(os.path.join(tmp, "run", "statement.csv"),
              "acct,trader,product,strategy,symbol,side,qty,price,amount,commission,stamp,transfer,other_fee,fee\n"
              "A1,t1,p1,s1,1,buy,1000,10.5000,10500.00,3.15,0,0.10,0,0\n"
              "A1,t1,p1,s1,1,sell,400,11.0000,4400.00,1.32,0.44,0.04,0,0\n"
              "A1,t1,p1,s1,2,buy,200,20.0000,4000.00,1.20,0,0.04,0,0\n")
        write(os.path.join(tmp, "run", "custody.csv"),
              "date=20260102\nproduct=test\nnet_asset=1990000\nshares=1900000\nunit_nav=1.047368\n"
              "class_a_shares=1000000\nclass_b_shares=900000\nclass_a_nav=1.050000\nclass_b_nav=1.040000\n"
              "symbol,qty,price,mv\n1,650,10.5000,6825\n2,200,20.0000,4000\n")
        write(os.path.join(tmp, "run", "data", "daybar.csv"),
              "name,open,high,low,close,volume,turnover\n"
              "1,100000,101000,99000,100500,1000,100500000\n"
              "2,200000,201000,199000,210000,800,168000000\n")
        write(os.path.join(tmp, "run", "data", "daybar_ref.csv"),
              "name,open,high,low,close,volume,turnover\n"
              "1,100000,101000,99000,100500,1000,100500000\n"
              "2,200000,201000,199000,200000,800,160000000\n")
        write(os.path.join(tmp, "run", "data", "daybar_b.csv"),
              "name,open,high,low,close,volume,turnover\n"
              "1,100000,101000,99000,100500,1000,100500000\n"
              "2,200000,201000,199000,200000,800,160000000\n")
        write(os.path.join(tmp, "run", "data", "minbars.csv"),
              "name,minute,open,high,low,close,volume,turnover,prev_close\n"
              "1,100,100000,101000,99000,100000,10,1000000,99000\n"
              "1,101,100000,102000,100000,102000,30,3060000,99000\n")
        write(os.path.join(tmp, "run", "data", "etf_basket.csv"),
              "name=510050\nmin_units=900000\nestimate_cash=120000\n"
              "name,qty,cash_sub,premium_ppm,discount_ppm,purchase_sub,redemption_sub,px,delivered,cross_market\n"
              "1,1000,1,10000,10000,0,0,105000,800,0\n"
              "2,200,2,0,0,400000,380000,200000,0,0\n")
        # Long deterministic quote tape for research grid and portfolio backtest.
        tape_lines = ["# pitlane tape v2 exch_us,name,bid_px,ask_px,last_px,bid_qty,ask_qty,last_qty,phase"]
        import math
        for i in range(180):
            mid = 1000000 + i * 300 + int(1500 * math.sin(i / 5.0))
            t = 1767578400000000 + i * 1000000
            tape_lines.append("%d,1,%d,%d,%d,10,20,5,0" % (t, mid - 10, mid + 10, mid))
        write(os.path.join(tmp, "run", "data", "research_tape.csv"), "\n".join(tape_lines) + "\n")
        shutil.copyfile(os.path.join(src, "run", "data", "cross_panel.csv"),
                        os.path.join(tmp, "run", "data", "cross_panel.csv"))
        shutil.copyfile(os.path.join(src, "run", "data", "ohlc_panel.csv"),
                        os.path.join(tmp, "run", "data", "ohlc_panel.csv"))
        shutil.copyfile(os.path.join(src, "run", "data", "ref_ci.csv"),
                        os.path.join(tmp, "run", "data", "ref_ci.csv"))
        shutil.copyfile(os.path.join(src, "run", "following.conf"),
                        os.path.join(tmp, "run", "following.conf"))
        write(os.path.join(tmp, "run", "back.csv"),
              "day,day_netvalue,back_sum_netvalue\n20260105,1.0000,1.0000\n20260106,1.0100,1.0100\n")
        write(os.path.join(tmp, "run", "live.csv"),
              "day,pnl,scale\n20260105,0,1000000\n20260106,5000,1000000\n")

        port = free_port()
        proc = subprocess.Popen(
            [binary, "--full", "--web", str(port), "--web-bind", "127.0.0.1",
             "--ops-conf", os.path.join(tmp, "run", "ops.conf"),
             os.path.join(tmp, "paper.conf")],
            cwd=tmp, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        try:
            cl = Client(port)
            check(cl.login(), "console login")
            if not cl.token:
                out = proc.stdout.read() if proc.stdout else ""
                sys.stderr.write(out[-2000:] + "\n")
                return 1

            st, j = cl.req("GET", "/api/quotes?name=1")
            check(st == 200 and isinstance(j.get("quotes"), list) and j["quotes"], "quotes by name")
            q0 = (j.get("quotes") or [{}])[0]
            check("prev_close" in q0 and "lag_us" in q0 and "label" in q0, "quote prev close fields: %s" % q0)

            st, j = cl.req("GET", "/api/borrow")
            check(st == 200 and j.get("code") == 0, "borrow get")
            st, j = cl.req("POST", "/api/borrow", {"action": "set", "acct": 1, "name": 1, "qty": 500})
            check(st == 200 and j.get("code") == 0, "borrow set")
            st, j = cl.req("GET", "/api/borrow")
            rows = j.get("rows") or []
            check(any(r.get("name") == 1 and r.get("qty") == 500 for r in rows), "borrow row: %s" % rows)
            st, j = cl.req("POST", "/api/order", {"action": "cancel", "tag": 1})
            check(st in (200, 400, 409) and j.get("code") != 7, "cancel one reachable: %s %s" % (st, j))

            st, j = cl.req("GET", "/api/data/quality?path=run/data/quotes.csv&jump_ppm=200000&spread_ppm=200000")
            check(st == 200 and j.get("code") == 0, "quality status")
            check(j.get("rows") == 5 and j.get("kept") == 3 and j.get("dropped") == 2,
                  "quality counts: %s" % j)
            check(j.get("gaps") == 1, "quality gap")
            reasons = {r["name"]: r["count"] for r in j.get("reasons", [])}
            check(reasons.get("crossed") == 1 and reasons.get("jump") == 1, "quality reasons: %s" % reasons)
            check(len(j.get("rejected", [])) == 2, "quality rejected sample")

            st, j = cl.req("POST", "/api/data/clean",
                           {"path": "run/data/quotes.csv", "jump_ppm": 200000, "spread_ppm": 200000})
            check(st == 200 and j.get("code") == 0 and j.get("kept") == 3, "clean status")
            out = j.get("out", "")
            check(bool(out) and os.path.exists(out), "clean output exists: %s" % out)
            if out and os.path.exists(out):
                with open(out) as f:
                    check(len(f.readlines()) == 4, "clean output rows")

            # start_min = 1999 fills one head bar; end_min = 2004 fills two tail bars.
            st, j = cl.req("GET",
                           "/api/data/minbar?path=run/data/ticks.csv&prev_close=99000&start_min=1999"
                           "&end_min=2004&up_limit=104000&down_limit=90000")
            check(st == 200 and j.get("code") == 0, "minbar status")
            check(j.get("bars") == 6 and j.get("head_added") == 1 and j.get("tail_added") == 2,
                  "minbar fill counts: %s" % j.get("bars"))
            bars = j.get("bar", [])
            check(len(bars) == 6 and bars[0]["filled"] == 1 and bars[0]["close"] == 99000, "minbar head")
            check(bars[2]["filled"] == 4 and bars[2]["close"] == 102000, "minbar interior fill")
            check(bars[1]["vwap"] == 101000 and bars[1]["roll_volume"][0] == 200, "minbar vwap/roll")
            check(bars[5]["filled"] == 2 and bars[5]["close"] == 104000, "minbar tail")
            check(bars[5]["buy_ok"] == 0 and bars[5]["sell_ok"] == 1, "minbar limit flags")

            st, j = cl.req("GET", "/api/data/quality?path=run/data/ticks.csv&kind=trade")
            check(st == 200 and j.get("code") == 0 and j.get("rows") == 3, "trade quality: %s" % j)

            st, j = cl.req("GET",
                           "/api/data/complete?path=run/data/ticks.csv&start_min=2000&end_min=2002")
            check(st == 200 and j.get("code") == 0 and j.get("missing") == 1, "complete missing: %s" % j)

            st, j = cl.req("GET",
                           "/api/data/score?path=run/data/daybar.csv&ref=run/data/daybar_ref.csv")
            check(st == 200 and j.get("code") == 0 and j.get("low") == 1, "score low: %s" % j)

            st, j = cl.req("GET",
                           "/api/data/fuse?paths=run/data/daybar.csv,run/data/daybar_b.csv"
                           "&ref=run/data/daybar_ref.csv")
            check(st == 200 and j.get("code") == 0 and j.get("rows") == 2, "fuse rows: %s" % j)
            picks = {p["name"]: p for p in j.get("pick", [])}
            check(picks.get(2, {}).get("source") == 2, "fuse picks closer source: %s" % picks)

            st, j = cl.req("GET", "/api/data/checks")
            check(st == 200 and j.get("code") == 0 and j.get("loaded") == 1, "checks loaded")
            rows = j.get("rows", [])
            check(len(rows) == 1 and rows[0]["ok"] == 1 and rows[0]["rows"] >= 3, "checks result: %s" % rows)

            st, j = cl.req("GET", "/api/clearing/task")
            check(st == 200 and j.get("code") == 0 and j.get("count") == 0, "task list initial")

            st, j = cl.req("POST", "/api/clearing/task",
                           {"action": "start", "mode": "daily",
                            "step_list": "import,clear,eval,verify,report",
                            "symbols": "1,2", "run": 0})
            check(st == 200 and j.get("code") == 0 and j["task"]["state"] == "pending", "task create pending")
            tid = j["task"]["id"]
            st, j = cl.req("POST", "/api/clearing/task", {"action": "run", "id": tid})
            check(st == 200 and j.get("code") == 0, "task run")
            check(j["task"]["state"] in ("failed", "done"), "task run terminal: %s" % j["task"]["state"])
            st, j = cl.req("POST", "/api/clearing/task",
                           {"action": "start", "mode": "realsub", "steps": 31, "run": 0})
            tid2 = j["task"]["id"]
            st, j = cl.req("POST", "/api/clearing/task", {"action": "cancel", "id": tid2})
            check(st == 200 and j["task"]["state"] == "cancelled", "task cancel")
            st, j = cl.req("GET", "/api/clearing/task")
            check(j.get("count") == 2, "task list after actions")

            st, j = cl.req("POST", "/api/clearing/statement",
                           {"path": "run/statement.csv", "custody": "run/custody.csv",
                            "qty_tol": 0, "fee_tol": 0, "amount_tol": 0, "csv": 1})
            check(st == 200 and j.get("code") == 0, "statement status")
            sm = j.get("summary", {})
            check(sm.get("rows") == 3 and sm.get("net_qty") == 800 and sm.get("total_fee") == 629,
                  "statement summary: %s" % sm)
            syms = {s["name"]: s for s in j.get("symbols", [])}
            check(syms.get(1, {}).get("net_qty") == 600 and syms.get(1, {}).get("total_fee") == 505,
                  "statement symbol 1")
            co = j.get("custody", {})
            check(co.get("have") == 1 and co.get("loaded") == 1 and co.get("product") == "test",
                  "custody parsed: %s" % co)
            check(co.get("class_a_shares") == 1000000 and co.get("class_b_shares") == 900000,
                  "custody class shares: %s" % co)
            check(len(j.get("rows", [])) == 3 and j["rows"][0]["price"] == 105000, "statement rows")

            st, j = cl.req("POST", "/api/clearing/etf",
                           {"path": "run/data/etf_basket.csv", "side": "purchase", "units": 900000})
            check(st == 200 and j.get("code") == 0 and j.get("baskets") == 1, "etf expand: %s" % j)
            check(any(l.get("t2_cover") == 1 for l in j.get("leg", [])), "etf t+2: %s" % j.get("leg"))

            st, j = cl.req("POST", "/api/clearing/fee-split",
                           {"path": "run/statement.csv", "total_fee": 629})
            check(st == 200 and j.get("code") == 0 and j.get("rows") == 2, "fee split: %s" % j)
            fees = sum(r.get("fee", 0) for r in j.get("split", []))
            check(fees == 629, "fee split residual: %s" % j)

            st, j = cl.req("GET", "/api/following?mark_mode=vwap&bar_path=run/data/minbars.csv")
            check(st == 200 and j.get("code") == 0 and j.get("loaded") == 1, "following loaded")
            marks = {m["name"]: m["px"] for m in j.get("marks", [])}
            check(marks.get(1) == 101500, "following vwap mark: %s" % marks)
            check(j.get("name") == "pitlane-follow-demo" and len(j.get("trades", [])) == 1, "following config")
            tr = j["trades"][0] if j.get("trades") else {}
            check(tr.get("avg_buy") == 105000 and tr.get("avg_sell") == 110000 and tr.get("qty") == 1300,
                  "following trade row: %s" % tr)
            rep = j.get("report", {})
            check(rep.get("have") == 1 and rep.get("rows") == 4 and rep.get("months") == 1,
                  "following report: %s" % rep)
            check(rep.get("diff_ppm") != 0 and len(rep.get("row", [])) == 4, "following report rows")

            st, j = cl.req("POST", "/api/following",
                           {"action": "export", "path": "", "back_path": "run/back.csv",
                            "live_path": "run/live.csv"})
            check(st == 200 and j.get("code") == 0, "following export status")
            rep2 = j.get("report", {})
            check(rep2.get("rows") == 2 and rep2.get("back_return_ppm") == 10000
                  and rep2.get("live_return_ppm") == 5000, "following CSV report: %s" % rep2)
            path = rep2.get("path", "")
            check(bool(path) and os.path.exists(path), "following export exists: %s" % path)
            if path and os.path.exists(path):
                with open(path) as f:
                    check(len(f.readlines()) == 3, "following export rows")

            # Data catalog: classification, schema check, freshness and row count.
            st, j = cl.req("GET", "/api/data/catalog?dir=run/data&max_age_sec=86400")
            check(st == 200 and j.get("code") == 0 and j.get("dir") == "run/data", "catalog status: %s" % j)
            cat = {x.get("path"): x for x in j.get("items", [])}
            qrow = cat.get("run/data/quotes.csv", {})
            trow = cat.get("run/data/research_tape.csv", {})
            check(qrow.get("kind") == "csv" and qrow.get("schema_ok") == 1 and qrow.get("rows") == 5,
                  "catalog quote entry: %s" % qrow)
            check(trow.get("kind") == "tape-csv" and trow.get("schema_ok") == 1 and trow.get("rows") == 180,
                  "catalog tape entry: %s" % trow)
            check(isinstance(qrow.get("fresh"), int) and "age_sec" in qrow and
                  int(qrow.get("start_us", -1)) > 0 and int(qrow.get("end_us", -1)) >= int(qrow.get("start_us", 0)),
                  "catalog freshness and time range fields")

            # Data dictionary and bounded preview.
            st, j = cl.req("GET", "/api/data/dictionary")
            ds = {x.get("dataset"): x for x in j.get("datasets", [])}
            check(st == 200 and j.get("code") == 0 and int(j.get("price_scale", 0)) == 10000 and
                  all(k in ds for k in ("quote", "trade", "order", "minbar", "daybar", "reference", "option",
                                        "option_greeks", "synthetic_future", "atm_iv", "margin")),
                  "data dictionary datasets: %s" % sorted(ds))
            qfields = {f.get("name"): f for f in ds.get("quote", {}).get("fields", [])}
            check("bid_px" in qfields and qfields["bid_px"].get("unit") == "price_1e4",
                  "data dictionary quote fields")
            st, j = cl.req("GET", "/api/data/preview?path=run/data/quotes.csv&limit=2&offset=1&fields=ts_us,bid,ask")
            check(st == 200 and j.get("code") == 0 and j.get("columns") == ["ts_us", "bid", "ask"] and
                  len(j.get("rows", [])) == 2 and all(len(r) == 3 for r in j.get("rows", [])),
                  "data preview bounded rows: %s" % j)
            check(j.get("truncated") == 1, "data preview truncated flag")

            # Cross-section factor evaluation with preprocessing chain.
            st, j = cl.req("POST", "/api/research/cross",
                           {"panel": "run/data/cross_panel.csv", "groups": 3, "long_groups": 1,
                            "short_groups": 1, "top_k": 2, "preprocess": 0, "fee_ppm": 100})
            check(st == 200 and j.get("code") == 0 and j.get("periods") == 3 and j.get("rows") == 18,
                  "cross-section basic: %s" % j)
            check(j.get("rank_ic_ppm") == 1000000 and j.get("hit_ppm") == 1000000,
                  "cross-section rank ic: %s" % {k: j.get(k) for k in ("rank_ic_ppm", "hit_ppm")})
            check(j.get("ic_std_ppm") == 0 and j.get("ic_ir_milli") == 0 and j.get("win_ppm") == 1000000 and
                  j.get("pnl_ratio_milli") == 0 and j.get("long_turnover_ppm") == 0 and
                  j.get("short_turnover_ppm") == 0 and j.get("ls_turnover_ppm") == 0,
                  "cross-section quality metrics: %s" %
                  {k: j.get(k) for k in ("ic_std_ppm", "ic_ir_milli", "win_ppm", "pnl_ratio_milli",
                                         "long_turnover_ppm", "short_turnover_ppm", "ls_turnover_ppm")})
            check(len(j.get("group_mean", [])) == 3 and j.get("group_mean", [0])[2] > j.get("group_mean", [0])[0],
                  "cross-section groups")
            check([x.get("name") for x in j.get("long_targets", [])] == [6, 5] and
                  [x.get("name") for x in j.get("short_targets", [])] == [1, 2],
                  "cross-section targets: %s" % j.get("long_targets"))
            check(sum(x.get("weight_ppm", 0) for x in j.get("long_targets", [])) == 1000000,
                  "cross-section target weights")
            st, j = cl.req("POST", "/api/research/cross",
                           {"panel": "run/data/cross_panel.csv", "groups": 3, "long_groups": 1,
                            "short_groups": 1, "top_k": 2, "preprocess": 7, "fee_ppm": 100})
            check(st == 200 and j.get("code") == 0 and len(j.get("months", [])) == 3,
                  "cross-section preprocess chain: %s" % j)
            st, j = cl.req("POST", "/api/research/cross", {"panel": "run/data/cross_panel.csv", "groups": 1})
            check(st == 400 and j.get("code") == 1, "cross-section rejects bad groups: %s %s" % (st, j))

            # Bar volatility / liquidity indicators and volatility cone.
            st, j = cl.req("POST", "/api/research/indicators",
                           {"path": "run/data/ohlc_panel.csv", "window": 10, "periods_per_year": 252,
                            "alpha_ppm": 340000, "horizons": "5,10,20"})
            syms = j.get("symbols", [])
            check(st == 200 and j.get("code") == 0 and j.get("count") == 2 and j.get("symbols_total") == 2 and
                  len(syms) == 2 and syms[0].get("symbol") == "000001.SZ" and syms[0].get("bars") == 28,
                  "bar indicators symbols: %s" % {k: j.get(k) for k in ("count", "symbols_total", "note")})
            s0 = syms[0] if syms else {}
            check(s0.get("c2c_vol", 0) > 0 and s0.get("parkinson_vol", 0) > 0 and
                  s0.get("garman_klass_vol", 0) > 0 and s0.get("rogers_satchell_vol", 0) > 0 and
                  s0.get("yang_zhang_vol", 0) > 0 and 0 <= s0.get("vol_rank_ppm", -1) <= 1000000,
                  "bar indicators vols: %s" % s0)
            check(s0.get("amihud", 0) > 0 and s0.get("amihud_basis") == 1 and
                  s0.get("corwin_schultz_ppm", -1) >= 0 and s0.get("amplitude_ppm", 0) > 0,
                  "bar indicators liquidity: %s" % s0)
            cone = s0.get("cone", [])
            check(len(cone) == 3 and [c.get("horizon") for c in cone] == [5, 10, 20] and
                  all(c.get("min", 1) <= c.get("p25", 1) <= c.get("median", 1) <= c.get("p75", 1) <=
                      c.get("max", 0) and 0 <= c.get("percentile_ppm", -1) <= 1000000 for c in cone),
                  "bar indicators cone: %s" % cone)
            st, j = cl.req("POST", "/api/research/indicators",
                           {"path": "run/data/ohlc_panel.csv", "window": 10, "horizons": "5,10,20",
                            "symbol": "000002.SZ"})
            check(st == 200 and j.get("code") == 0 and j.get("count") == 1 and
                  j.get("symbols", [{}])[0].get("symbol") == "000002.SZ",
                  "bar indicators symbol filter: %s" % j)
            st, j = cl.req("POST", "/api/research/indicators",
                           {"path": "run/data/ohlc_panel.csv", "window": 1})
            check(st == 400 and j.get("code") == 1, "bar indicators reject bad window: %s %s" % (st, j))
            st, j = cl.req("POST", "/api/research/indicators", {"path": "run/data/missing.csv"})
            check(st == 400 and j.get("code") == 1, "bar indicators reject missing file: %s %s" % (st, j))

            # Option pricing / Greeks / implied vol / synthetic forward.
            st, j = cl.req("POST", "/api/research/option",
                           {"type": "C", "spot_x10000": 1000000, "strike_x10000": 1000000, "ttm_days": 365,
                            "rate_ppm": 50000, "carry_ppm": 20000, "vol_ppm": 200000})
            check(st == 200 and j.get("code") == 0 and j.get("mode") == "price" and j.get("style") == "E" and
                  j.get("price", 0) > 0 and 0 < j.get("delta", 0) < 1 and j.get("gamma", 0) > 0 and
                  abs(j.get("iv_pct", 0) - 20.0) < 1e-3, "option price/greeks: %s" % j)
            call_px = j.get("price", 0)
            st, j = cl.req("POST", "/api/research/option",
                           {"type": "C", "spot_x10000": 1000000, "strike_x10000": 1000000, "ttm_days": 365,
                            "rate_ppm": 50000, "carry_ppm": 20000, "price_x10000": int(round(call_px * 10000))})
            check(st == 200 and j.get("code") == 0 and j.get("mode") == "iv" and
                  abs(j.get("iv_pct", 0) - 20.0) < 0.05, "option implied vol: %s" % j)
            st, j = cl.req("POST", "/api/research/option",
                           {"type": "P", "spot_x10000": 1000000, "strike_x10000": 1000000, "ttm_days": 365,
                            "rate_ppm": 50000, "carry_ppm": 20000, "vol_ppm": 200000,
                            "call_x10000": 1000, "put_x10000": 500})
            check(st == 200 and j.get("code") == 0 and j.get("parity") == 1 and
                  abs(j.get("synthetic_fwd", 0) - (100.0 + 0.05 * math.exp(0.05))) < 0.01,
                  "option parity forward: %s" % j)
            st, j = cl.req("POST", "/api/research/option",
                           {"type": "P", "style": "A", "steps": 200, "spot_x10000": 1000000,
                            "strike_x10000": 1000000, "ttm_days": 365, "rate_ppm": 50000, "carry_ppm": 0,
                            "vol_ppm": 200000})
            check(st == 200 and j.get("code") == 0 and j.get("style") == "A" and j.get("steps") == 200 and
                  j.get("mode") == "price" and j.get("price", 0) > 5.9 and
                  j.get("early_exercise_premium", 0) > 0.3 and j.get("delta", 0) < 0,
                  "option american price/greeks: %s" % j)
            amer_px = j.get("price", 0)
            st, j = cl.req("POST", "/api/research/option",
                           {"type": "P", "style": "A", "steps": 200, "spot_x10000": 1000000,
                            "strike_x10000": 1000000, "ttm_days": 365, "rate_ppm": 50000, "carry_ppm": 0,
                            "price_x10000": int(round(amer_px * 10000))})
            check(st == 200 and j.get("code") == 0 and j.get("mode") == "iv" and j.get("style") == "A" and
                  abs(j.get("iv_pct", 0) - 20.0) < 0.1 and j.get("early_exercise_premium", 0) > 0.3,
                  "option american implied vol: %s" % j)
            st, j = cl.req("POST", "/api/research/option",
                           {"type": "C", "style": "X", "spot_x10000": 1000000, "strike_x10000": 1000000,
                            "ttm_days": 30, "vol_ppm": 200000})
            check(st == 400 and j.get("code") == 1, "option rejects invalid style: %s %s" % (st, j))
            st, j = cl.req("POST", "/api/research/option",
                           {"type": "C", "spot_x10000": 1000000, "strike_x10000": 1000000, "ttm_days": 30})
            check(st == 400 and j.get("code") == 1, "option rejects missing vol/price")

            # Factor metadata covers the 12 supported factor kinds.
            st, j = cl.req("GET", "/api/research/factors")
            kinds_meta = {x.get("kind"): x for x in j.get("items", [])}
            check(st == 200 and j.get("code") == 0 and int(j.get("count", 0)) >= 12,
                  "factor metadata: %s" % j)
            check(all(k in kinds_meta for k in (1, 2, 8, 10, 11, 12, 13)),
                  "factor metadata kinds: %s" % sorted(kinds_meta))
            check(all(bool(x.get("name")) and int(x.get("min_window", 0)) >= 1 and
                      bool(x.get("frequency")) and bool(x.get("required_fields")) for x in j.get("items", [])),
                  "factor metadata shape/dependencies")
            check("bid_qty" in kinds_meta[8].get("required_fields", ""), "factor metadata quote fields")

            # Research grid with the new factor kinds and job history.
            st, j = cl.req("POST", "/api/research",
                           {"tape": "run/data/research_tape.csv", "name": 1})
            check(st == 202 and j.get("code") == 0 and int(j.get("param_hash", 0)) != 0,
                  "research queued: %s %s" % (st, j))
            res = {}
            for _ in range(200):
                st, res = cl.req("GET", "/api/research")
                if res.get("state") in ("done", "failed"):
                    break
                time.sleep(0.05)
            check(res.get("state") == "done" and int(res.get("rows_n", 0)) > 0,
                  "research done: %s" % res)
            check(int(res.get("param_hash", 0)) != 0 and isinstance(res.get("rows"), list),
                  "research hash and rows")
            best = res.get("best", {})
            check(int(best.get("n", 0)) > 0 and int(best.get("kind", 0)) in
                  (1, 2, 3, 4, 5, 6, 7, 8, 10, 11, 12, 13), "research best combo: %s" % best)
            gate0 = res.get("gate", {})
            check(isinstance(gate0, dict) and "reason_text" in gate0 and len(str(gate0.get("checksum", ""))) == 16,
                  "research gate fields: %s" % gate0)
            check(int(res.get("tape", {}).get("rows", 0)) == 180 and
                  len(str(res.get("tape", {}).get("fnv", ""))) == 16, "research tape provenance: %s" % res.get("tape"))

            # A deterministic multi-row tape that passes the validation gate can
            # be applied: research.conf is written and archived with lineage.
            gate_lines = ["# pitlane tape v2 exch_us,name,bid_px,ask_px,last_px,bid_qty,ask_qty,last_qty,phase"]
            for i in range(2000):
                mid = 1000000 + i * 300 + int(1500 * math.sin(i / 5.0))
                t = 1767578400000000 + i * 1000000
                gate_lines.append("%d,1,%d,%d,%d,10,20,5,0" % (t, mid - 10, mid + 10, mid))
            write(os.path.join(tmp, "run", "data", "gate_tape.csv"), "\n".join(gate_lines) + "\n")
            st, j = cl.req("POST", "/api/research",
                           {"tape": "run/data/gate_tape.csv", "name": 1})
            check(st == 202 and j.get("code") == 0, "gate research queued: %s %s" % (st, j))
            gres = {}
            for _ in range(400):
                st, gres = cl.req("GET", "/api/research")
                if gres.get("state") in ("done", "failed") and int(gres.get("tape", {}).get("rows", 0)) == 2000:
                    break
                time.sleep(0.05)
            gg = gres.get("gate", {})
            check(gres.get("state") == "done" and int(gg.get("pass", 0)) == 1 and int(gg.get("reasons", -1)) == 0 and
                  gg.get("reason_text") == "pass", "gate accepts stable tape: %s" % gg)
            check(int(gg.get("folds", 0)) == 4 and int(gg.get("fold_pass", 0)) >= 3 and
                  int(gg.get("neighbor_pass", 0)) >= 5 and int(gg.get("oos_n", 0)) > 0,
                  "gate fold/neighbor metrics: %s" % gg)
            st, ap = cl.req("POST", "/api/research/apply", {})
            rel = ap.get("release", {}) if isinstance(ap, dict) else {}
            check(st == 200 and ap.get("code") == 0 and int(rel.get("id", 0)) >= 1 and
                  len(str(rel.get("hash", ""))) == 16 and len(str(rel.get("artifact_fnv", ""))) == 16,
                  "gate apply release: %s %s" % (st, ap))
            conf_path = os.path.join(tmp, "run", "research.conf")
            conf_body = open(conf_path, "r", encoding="utf-8").read() if os.path.exists(conf_path) else ""
            check("factor_kind" in conf_body and "oos_rank_ic_ppm" in conf_body, "applied research.conf: %s" % conf_body[:120])
            st, rl = cl.req("GET", "/api/releases")
            items = rl.get("items", []) if isinstance(rl, dict) else []
            check(st == 200 and rl.get("code") == 0 and int(rl.get("total", 0)) == 1 and len(items) == 1,
                  "release archive load: %s" % rl)
            if items:
                it = items[0]
                check(int(it.get("id", 0)) == int(rel.get("id", 0)) and it.get("hash") == rel.get("hash") and
                      it.get("approver") == "admin" and str(it.get("tape", "")).endswith("gate_tape.csv") and
                      int(it.get("gate_pass", 0)) == 1 and it.get("gate_checksum") == gg.get("checksum"),
                      "release archive lineage: %s" % it)

            # A candidate that fails the gate is refused by apply and leaves the
            # published product and release archive untouched.
            st, j = cl.req("POST", "/api/research",
                           {"tape": "run/data/research_tape.csv", "name": 1})
            check(st == 202 and j.get("code") == 0, "failing gate research queued: %s %s" % (st, j))
            fres = {}
            for _ in range(200):
                st, fres = cl.req("GET", "/api/research")
                if fres.get("state") in ("done", "failed") and int(fres.get("tape", {}).get("rows", 0)) == 180:
                    break
                time.sleep(0.05)
            fg = fres.get("gate", {})
            check(fres.get("state") == "done" and int(fg.get("pass", 1)) == 0 and int(fg.get("reasons", 0)) != 0,
                  "gate rejects short tape: %s" % fg)
            before_conf = open(conf_path, "rb").read() if os.path.exists(conf_path) else b""
            st, fa = cl.req("POST", "/api/research/apply", {})
            after_conf = open(conf_path, "rb").read() if os.path.exists(conf_path) else b""
            check(st == 400 and fa.get("code") == 1 and "validation gate failed" in str(fa.get("msg", "")) and
                  before_conf == after_conf and len(before_conf) > 0, "gate apply refuses failed candidate: %s %s" % (st, fa))
            st, rl2 = cl.req("GET", "/api/releases")
            check(st == 200 and int(rl2.get("total", 0)) == 1, "failed apply keeps release archive: %s" % rl2)

            # Invalid factor kind 9 (pair strategy code) is rejected.
            st, j = cl.req("POST", "/api/backtest",
                           {"tape": "run/data/research_tape.csv", "kind": 9, "window": 8,
                            "cash": 100000000})
            check(st == 400 and j.get("code") == 1, "backtest rejects pair kind: %s %s" % (st, j))

            # Realizable portfolio backtest: TWAP, staggered buckets, threshold,
            # cost filters and the expanded report.
            st, j = cl.req("POST", "/api/backtest",
                           {"tape": "run/data/research_tape.csv", "mode": 2, "name": 1, "kind": 2,
                            "window": 8, "sign": 1, "threshold_ppm": 10, "qty": 1, "fee_ppm": 5,
                            "cash": 100000000, "exec_mode": 2, "exec_bars": 3, "rebalance_bars": 5,
                            "buckets": 5, "rebalance_threshold_ppm": 100, "max_spread_ppm": 1000000,
                            "min_top_qty": 1, "slippage_ppm": 10, "allow_short": 1, "skip_locked": 0,
                            "signal_delay_bars": 1, "participation_ppm": 1000000,
                            "impact_coeff_ppm": 100, "ref": "run/data/ref_ci.csv"})
            check(st == 202 and j.get("code") == 0 and int(j.get("param_hash", 0)) != 0,
                  "portfolio queued: %s %s" % (st, j))
            bt = {}
            for _ in range(200):
                st, bt = cl.req("GET", "/api/backtest")
                if bt.get("state") in ("done", "failed"):
                    break
                time.sleep(0.05)
            check(bt.get("state") == "done" and bt.get("mode") == 2, "portfolio done: %s" % bt)
            check(bt.get("buckets") == 5 and bt.get("exec_mode") == 2 and bt.get("exec_bars") == 3 and
                  bt.get("signal_delay_bars") == 1 and bt.get("participation_ppm") == 1000000 and
                  bt.get("impact_coeff_ppm") == 100,
                  "portfolio params echoed: %s" % {k: bt.get(k) for k in ("buckets", "exec_mode", "exec_bars",
                                                                          "signal_delay_bars", "participation_ppm",
                                                                          "impact_coeff_ppm")})
            check(int(bt.get("rebalances", 0)) > 0 and int(bt.get("trades", 0)) > 0,
                  "portfolio traded: rebalances=%s trades=%s" % (bt.get("rebalances"), bt.get("trades")))
            check(len(bt.get("curve", [])) > 0 and ("excess_ppm" in bt) and ("info_ratio_milli" in bt),
                  "portfolio report fields")
            check(all(k in bt for k in ("tracking_error_milli", "beta_milli", "alpha_ppm", "excess_dd_ppm",
                                        "pnl_ratio_milli", "partials", "round_trips")),
                  "portfolio relative report fields: %s" % sorted(k for k in bt if "milli" in k or "dd" in k))
            check(isinstance(bt.get("years", []), list) and len(bt.get("years", [])) >= 1,
                  "portfolio yearly report: %s" % bt.get("years"))
            check(isinstance(bt.get("months", []), list) and len(bt.get("months", [])) >= 1,
                  "portfolio monthly report: %s" % bt.get("months"))
            check(isinstance(bt.get("dd", []), list), "portfolio drawdown report")

            # Invalid portfolio bucket count is rejected.
            st, j = cl.req("POST", "/api/backtest",
                           {"tape": "run/data/research_tape.csv", "mode": 2, "kind": 2,
                            "window": 8, "cash": 100000000, "buckets": 11})
            check(st == 400 and j.get("code") == 1, "portfolio rejects buckets > 10: %s %s" % (st, j))

            # Job history holds the completed research and backtest runs.
            st, j = cl.req("GET", "/api/jobs/history")
            hist = j.get("items", [])
            check(st == 200 and j.get("code") == 0 and len(hist) >= 2, "job history: %s" % j)
            check(any(h.get("kind") == 1 and h.get("state") == "done" for h in hist),
                  "history research entry: %s" % hist)
            check(any(h.get("kind") == 4 and h.get("state") == "done" and h.get("buckets") == 5 for h in hist),
                  "history portfolio entry: %s" % hist)
            check(all(int(h.get("param_hash", 0)) != 0 for h in hist if h.get("state") == "done"),
                  "history param hashes")
            ledger_path = os.path.join(tmp, "run", "study_ledger.tsv")
            ledger_ok = os.path.exists(ledger_path)
            ledger_lines = 0
            if ledger_ok:
                with open(ledger_path, "r", errors="ignore") as lf:
                    ledger_lines = len([x for x in lf if x.startswith("v1\t")])
            check(ledger_ok and ledger_lines >= 2, "persistent ledger: %s lines=%d" % (ledger_ok, ledger_lines))

            # Process config preview / history / diff / rollback and local process resources.
            st, apps = cl.req("GET", "/api/apps")
            app_rows = apps.get("apps", []) if isinstance(apps, dict) else []
            res_rows = [a for a in app_rows if int(a.get("pid") or 0) > 0]
            check(st == 200 and res_rows and all("rss_kb" in a and "threads" in a and "fds" in a and "cpu_ppm" in a
                                                  for a in res_rows), "apps process resource fields: %s" %
                  [a.get("name") for a in res_rows][:5])
            check(any(int(a.get("rss_kb", 0)) > 0 and int(a.get("threads", 0)) >= 1 for a in res_rows),
                  "local process resource values")
            target = next((a for a in app_rows if a.get("name") == "console"), None) or next(
                (a for a in app_rows if a.get("config")), None)
            check(target is not None, "app config target exists")
            if target:
                tname = target["name"]
                st, cfg = cl.req("GET", "/api/app/config?name=" + tname)
                files = {f.get("key"): f for f in cfg.get("files", [])}
                main_f = files.get("main", {})
                check(st == 200 and main_f.get("exists") == 1 and main_f.get("truncated") == 0,
                      "app config initial read: %s" % main_f.get("path"))
                orig = main_f.get("text", "")
                candidate = orig + "\n# history-check\n"
                st, pv = cl.req("POST", "/api/app/config",
                                {"name": tname, "main": candidate, "preview": 1})
                check(st == 200 and pv.get("preview") == 1 and pv.get("changed") == 1 and
                      int(pv.get("adds", 0)) >= 1 and "+# history-check" in pv.get("diff", ""),
                      "config preview diff: %s" % pv)
                st, cfg_after_preview = cl.req("GET", "/api/app/config?name=" + tname)
                after_files = {f.get("key"): f for f in cfg_after_preview.get("files", [])}
                check(after_files.get("main", {}).get("text", "") == orig, "config preview does not write")
                st, sv = cl.req("POST", "/api/app/config", {"name": tname, "main": candidate})
                check(st == 200 and sv.get("code") == 0 and sv.get("changed") == 1 and
                      int(sv.get("snapshot_id", 0)) > 0, "config save records snapshot: %s" % sv)
                st, hs = cl.req("GET", "/api/app/config/history?name=" + tname)
                items = hs.get("items", []) if isinstance(hs, dict) else []
                check(st == 200 and hs.get("code") == 0 and len(items) >= 2, "config history list: %s" % hs)
                check(items and items[0].get("current") == 1 and items[0].get("note") == "save",
                      "config history marks current save: %s" % (items[:1]))
                initial = next((x for x in items if x.get("note") == "initial"), None)
                check(initial is not None and initial.get("current") == 0, "config history has initial snapshot")
                if initial:
                    st, snap = cl.req("GET", "/api/app/config/snapshot?name=%s&id=%s" % (tname, initial["id"]))
                    check(st == 200 and snap.get("main") == orig, "config snapshot contents")
                    st, df = cl.req("POST", "/api/app/config/diff", {"name": tname, "id": initial["id"]})
                    check(st == 200 and df.get("changed") == 1 and "+# history-check" in df.get("diff", ""),
                          "config snapshot diff: %s" % df)
                    st, rb = cl.req("POST", "/api/app/config/rollback", {"name": tname, "id": initial["id"]})
                    check(st == 200 and rb.get("code") == 0 and rb.get("changed") == 1,
                          "config rollback: %s %s" % (st, rb))
                    st, cfg_back = cl.req("GET", "/api/app/config?name=" + tname)
                    back_files = {f.get("key"): f for f in cfg_back.get("files", [])}
                    check(back_files.get("main", {}).get("text", "") == orig, "config rollback restores text")
                    st, hs2 = cl.req("GET", "/api/app/config/history?name=" + tname)
                    h2 = hs2.get("items", []) if isinstance(hs2, dict) else []
                    check(any("rollback" in str(x.get("note", "")) for x in h2), "rollback recorded in history")
                st, pv0 = cl.req("POST", "/api/app/config", {"name": tname, "main": orig, "preview": 1})
                check(st == 200 and pv0.get("changed") == 0 and pv0.get("diff") == "", "config preview unchanged")

            # New UI markup and JS hooks are present.
            st, rj = cl.req("GET", "/assets/legacy.html")
            lhtml = rj.get("raw", "") if isinstance(rj, dict) else ""
            check(st == 200 and 'value="2" data-t="btModePortfolio"' in lhtml
                  and 'id="bt_exec_mode"' in lhtml and 'id="bt_dd_rows"' in lhtml
                  and 'id="dq_cat_rows"' in lhtml and 'id="bt_hist"' in lhtml,
                  "console portfolio/catalog markup")
            check('value="13"' in lhtml and 'data-t="kindFlowPressure"' in lhtml, "console new factors markup")
            check('id="cross_form"' in lhtml and 'id="cross_panel"' in lhtml and 'id="bt_signal_delay"' in lhtml
                  and 'id="bt_participation"' in lhtml and 'id="bt_impact"' in lhtml and
                  'id="dq_prev_path"' in lhtml and 'onclick="dqPreview' in lhtml,
                  "console cross-section/risk/preview markup")
            check('id="opt_form"' in lhtml and 'id="opt_style"' in lhtml and 'id="opt_steps"' in lhtml
                  and 'id="opt_call_px"' in lhtml, "console option markup")
            check('id="ind_form"' in lhtml and 'id="ind_path"' in lhtml and 'id="ind_window"' in lhtml
                  and 'id="ind_rows"' in lhtml and 'id="ind_cone_rows"' in lhtml,
                  "console bar indicators markup")
            st, rj = cl.req("GET", "/assets/js/main.js")
            mjs2 = rj.get("raw", "") if isinstance(rj, dict) else ""
            check(st == 200 and "function dqCatalog" in mjs2 and "function loadJobHistory" in mjs2
                  and "btModePortfolio" in mjs2 and "kindFlowPressure" in mjs2 and
                  "async function dqPreview" in mjs2 and "async function runCross" in mjs2 and
                  "btTrackingError" in mjs2 and "crossTitle" in mjs2 and "function appConfRollback" in mjs2 and
                  "function renderDiffBox" in mjs2 and "function procResText" in mjs2 and "appHist" in mjs2 and
                  "async function runOption" in mjs2 and "optTitle" in mjs2 and "optEarlyPrem" in mjs2 and
                  "async function runIndicators" in mjs2 and "renderIndicators" in mjs2 and "indTitle" in mjs2 and
                  "/api/research/option" in mjs2 and "/api/research/indicators" in mjs2,
                  "console new feature code")

            # Operator attention: one ranked list shared by every console layout.
            st, j = cl.req("GET", "/api/ops/attention")
            check(st == 200 and j.get("code") == 0 and j.get("env") in ("test", "live"),
                  "attention status: %s" % j)
            items = j.get("items", [])
            check(isinstance(items, list) and int(j.get("count", -1)) >= len(items),
                  "attention items: %s" % j)
            # When not truncated, list length equals count and severity totals add up.
            if not j.get("truncated"):
                check(len(items) == int(j.get("count", -1)), "attention count matches items")
                check(int(j.get("critical", 0)) == sum(1 for x in items if x.get("sev") == "critical"),
                      "attention critical total")
                check(int(j.get("warn", 0)) == sum(1 for x in items if x.get("sev") == "warn"),
                      "attention warn total")
            rank = {"critical": 0, "warn": 1, "info": 2}
            check(all(rank.get(a.get("sev"), 9) <= rank.get(b.get("sev"), 9) for a, b in zip(items, items[1:])),
                  "attention ranked order")
            for it in items:
                check(it.get("sev") in rank and bool(it.get("kind")) and bool(it.get("code"))
                      and "target" in it and "detail" in it and isinstance(it.get("ref"), int),
                      "attention item shape: %s" % it)

            # The shell renders attention instead of repeated status strips.
            st, rj = cl.req("GET", "/")
            idx = rj.get("raw", "") if isinstance(rj, dict) else ""
            check(st == 200 and 'id="sys_attention"' in idx and 'id="sys_stats"' not in idx
                  and 'id="ms_attn"' in idx and 'id="muteBtn"' in idx, "console shell attention markup")
            st, rj = cl.req("GET", "/assets/js/multisys.js")
            mjs = rj.get("raw", "") if isinstance(rj, dict) else ""
            check(st == 200 and "/api/ops/attention" in mjs and "renderAttentionPanel" in mjs,
                  "console shell attention code")
            st, rj = cl.req("GET", "/assets/js/main.js")
            ljs = rj.get("raw", "") if isinstance(rj, dict) else ""
            check(st == 200 and "sys_strip" not in ljs and "sys_fed_stats" not in ljs,
                  "console legacy strips removed")
        finally:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except Exception:
                proc.kill()
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    if FAILS:
        sys.stderr.write("%d console extension check(s) failed\n" % FAILS)
        return 1
    print("console extension checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
