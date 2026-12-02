"""
uplink: sends the Interceptor's alerts, usage meters and finished reports to the Forge app
(Interceptor for Jira), which turns them into Jira work orders.

The Interceptor on QNX publishes its views as files under /dev/interceptor
(QNX resource manager). This gateway, running in WSL, reads them over ssh and
posts to the Forge web trigger over HTTPS. In a real install it is the box's network uplink; it never sends
anything back to the machine.

Settings (never commit these): ~/.config/interceptor/uplink.env
    FORGE_URL=https://....webtrigger.atlassian.app/public/....
    INTERCEPTOR_TOKEN=<same value as: forge variables set --encrypt INTERCEPTOR_TOKEN ...>
    MACHINE=GIPC-1

Usage: python3 uplink.py [--send-existing] [--once-test]
License: MIT
"""
import argparse
import json
import os
import re
import subprocess
import sys
import time
import urllib.request
from datetime import datetime, timezone

ap = argparse.ArgumentParser()
ap.add_argument("--qnx", default=os.environ.get("QNX_IP", "192.168.122.158"))
ap.add_argument("--config", default=os.path.expanduser("~/.config/interceptor/uplink.env"))
ap.add_argument("--reports-dir", default="/data/home/qnxuser/reports/outbox", help="finished reports on the QNX side")
ap.add_argument("--state", default=os.path.expanduser("~/.config/interceptor/uplink.state"), help="remembers the last report sent")
ap.add_argument("--meters-every", type=float, default=900, help="seconds between meter snapshots")
ap.add_argument("--send-existing", action="store_true", help="also send alerts that were already there at start")
ap.add_argument("--once-test", action="store_true", help="send one test alert to check the connection, then exit")
args = ap.parse_args()

cfg = {}
if os.path.exists(args.config):
    for line in open(args.config):
        line = line.strip()
        if line and not line.startswith("#") and "=" in line:
            k, v = line.split("=", 1)
            cfg[k.strip()] = v.strip().strip('"')
FORGE_URL = os.environ.get("FORGE_URL", cfg.get("FORGE_URL", ""))
TOKEN = os.environ.get("INTERCEPTOR_TOKEN", cfg.get("INTERCEPTOR_TOKEN", ""))
MACHINE = os.environ.get("MACHINE", cfg.get("MACHINE", "GIPC-1"))
if not FORGE_URL or not TOKEN:
    sys.exit("uplink: set FORGE_URL and INTERCEPTOR_TOKEN in %s (see the top of this file)" % args.config)

BASE = "qnxuser@%s:/dev/interceptor/" % args.qnx
ALERT_RE = re.compile(r"^\s*([\d.]+)  (.{16}) (.*)$")


def now_iso():
    return datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def view(name):
    r = subprocess.run(["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=3", "qnxuser@" + args.qnx,
                        "cat /dev/interceptor/" + name], capture_output=True, text=True, timeout=10)
    if r.returncode != 0:
        raise OSError(r.stderr.strip() or "ssh failed")
    return r.stdout


def ssh(cmd):
    r = subprocess.run(["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=3", "qnxuser@" + args.qnx, cmd],
                       capture_output=True, text=True, timeout=20)
    if r.returncode != 0:
        raise OSError(r.stderr.strip() or "ssh failed")
    return r.stdout


def sent_seq():
    try:
        return int(open(args.state).read().split()[0])
    except Exception:
        return 0


def mark_sent(seq):
    os.makedirs(os.path.dirname(args.state), exist_ok=True)
    with open(args.state, "w") as f:
        f.write("%d\n" % seq)


def new_reports(queued):
    """Finished day/week/month reports the Interceptor left in its outbox, oldest first."""
    out = []
    for name in sorted(ssh("ls %s 2>/dev/null" % args.reports_dir).split()):
        m = re.match(r"^(\d{6})_(day|week|month)\.json$", name)
        if not m or int(m.group(1)) <= max(sent_seq(), queued):
            continue
        rep = json.loads(ssh("cat %s/%s" % (args.reports_dir, name)))
        out.append((int(m.group(1)), rep))
    return out


def post(msg):
    msg = {k: v for k, v in msg.items() if not k.startswith("_")}
    data = json.dumps(msg).encode()
    req = urllib.request.Request(FORGE_URL, data=data, method="POST", headers={
        "Content-Type": "application/json", "x-interceptor-token": TOKEN})
    with urllib.request.urlopen(req, timeout=15) as r:
        return r.status


def parse_alerts(text):
    lines = text.split("\n")
    m = re.search(r"(\d+) total", lines[0])
    total = int(m.group(1)) if m else 0
    items = []
    for l in lines[1:]:
        if not l.strip():
            break
        a = ALERT_RE.match(l)
        if a:
            items.append({"t": float(a.group(1)), "code": a.group(2).strip(), "text": a.group(3).strip()})
    return total, items


def timeline_before(t, events_text, n=40):
    out = []
    for l in events_text.split("\n")[1:]:
        m = re.match(r"^\s*([\d.]+)\s", l)
        if m and float(m.group(1)) <= t + 0.001:
            out.append(l.rstrip())
    return out[-n:]


def parse_meters(text):
    meters = {}
    for l in text.split("\n"):
        m = re.match(r"^\s+([a-z_]+)\s+([\d.]+)\s", l)
        if m:
            meters[m.group(1)] = float(m.group(2))
    return meters


queue = []          # messages waiting to be delivered (retried on failure)


def send_queue():
    while queue:
        msg = queue[0]
        try:
            status = post(msg)
        except Exception as e:
            print("  ! Forge not reachable (%s); will retry, %d waiting" % (e, len(queue)), flush=True)
            return
        print("  -> Forge %s %s %s" % (status, msg["kind"], msg.get("alert", {}).get("code", "")), flush=True)
        done = queue.pop(0)
        if "_seq" in done:
            mark_sent(done["_seq"])


if args.once_test:
    queue.append({"v": 1, "machine": MACHINE, "kind": "alert", "sent_at": now_iso(),
                  "alert": {"code": "TEST", "text": "Uplink connection test from the Interceptor gateway", "t": 0},
                  "timeline": []})
    send_queue()
    sys.exit(0 if not queue else 1)

print("uplink: %s -> Forge (machine %s)" % (BASE, MACHINE), flush=True)
last_total = None
last_meters = 0.0
last_reports = 0.0
queued_seq = 0
while True:
    try:
        total, items = parse_alerts(view("alerts"))
        if last_total is None:
            last_total = 0 if args.send_existing else total
            print("  %d alert(s) already there; %s" % (total, "sending them" if args.send_existing else "watching for new ones"), flush=True)
        if total < last_total:                       # Interceptor restarted
            last_total = 0
        if total > last_total:
            new = items[-(total - last_total):] if total - last_total <= len(items) else items
            ev = view("events")
            for a in new:
                queue.append({"v": 1, "machine": MACHINE, "kind": "alert", "sent_at": now_iso(),
                              "alert": a, "timeline": timeline_before(a["t"], ev)})
                print("  alert %s: %s" % (a["code"], a["text"][:80]), flush=True)
            last_total = total
        if time.time() - last_meters >= args.meters_every:
            queue.append({"v": 1, "machine": MACHINE, "kind": "meters", "sent_at": now_iso(),
                          "meters": parse_meters(view("meters"))})
            last_meters = time.time()
    except Exception as e:
        print("  ! Interceptor not reachable (%s)" % e, flush=True)
    if time.time() - last_reports >= 60:              # finished day/week/month reports
        last_reports = time.time()
        try:
            for seq, rep in new_reports(queued_seq):
                queue.append({"v": 1, "machine": MACHINE, "kind": "report", "sent_at": now_iso(),
                              "report": rep, "_seq": seq})
                queued_seq = seq
                print("  report %s %s..%s: %d faults, %d warnings" % (rep.get("period"), rep.get("from"), rep.get("to"),
                      rep.get("faults", 0), rep.get("warnings", 0)), flush=True)
        except Exception as e:
            print("  ! reports not readable (%s)" % e, flush=True)
    send_queue()
    time.sleep(2)
