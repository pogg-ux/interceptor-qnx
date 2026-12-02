"""
demo: the repeatable demo run for the video. Needs start.sh running and a
taught map (start.sh teach once).

  0. Normal running: the Interceptor just watches
  1. F1 sticking clamp valve  -> timing drift alert (PLC sees nothing)
  2. F3 lazy guard channel    -> safety discrepancy alert
  3. F2 welded pump contactor -> E-stop pressed, pump keeps running: mismatch alert
  4. F8 dead eject solenoid   -> broken chain alert, shows which link broke
  5. (extra, --only 5) F4 slow safety relay -> safety response alert
  6-8 (extra, --only 6,7,8) F6 encoder miscount, F7 weak heater, F5 pump wear
Each fault is cleared and the machine recovered before the next.

Usage: python3 demo.py [--only 1,3] [--qnx 192.168.122.158]
License: MIT
"""
import argparse
import os
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from modbus_tcp import ModbusTCPClient  # noqa: E402
from plc_watch import read_status  # noqa: E402
ap = argparse.ArgumentParser()
ap.add_argument("--qnx", default=os.environ.get("QNX_IP", "192.168.122.158"))
ap.add_argument("--only", default="")
ap.add_argument("--normal-s", type=float, default=20)
args = ap.parse_args()
only = {int(x) for x in args.only.split(",") if x.strip()}

BOLD, RED, GRN, DIM, END = "\033[1m", "\033[91m", "\033[92m", "\033[2m", "\033[0m"


def sim(*a):
    subprocess.run([sys.executable, os.path.join(HERE, "simctl.py")] + [str(x) for x in a],
                   stdout=subprocess.DEVNULL, check=False)


def alerts():
    """The Interceptor's alert list, read from /dev/interceptor/alerts on QNX."""
    try:
        t = subprocess.run(["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=3", "qnxuser@" + args.qnx,
                            "cat /dev/interceptor/alerts"], capture_output=True, text=True, timeout=10).stdout
    except (OSError, subprocess.TimeoutExpired):
        return 0, []
    lines = t.split("\n")
    n = int(lines[0].split(":")[1].split()[0]) if ":" in lines[0] else 0
    items = []
    for l in lines[1:]:
        if not l.strip():
            break
        if not l.strip().startswith("("):
            items.append(l.strip())
    return n, items


def caption(n, title, text):
    print("\n" + BOLD + "=" * 72 + END)
    print(BOLD + "  %s  %s" % (n, title) + END)
    for line in text.strip().split("\n"):
        print("  " + line.strip())
    print(BOLD + "=" * 72 + END, flush=True)


def wait_alert(before, timeout, want):
    t0 = time.time()
    while time.time() - t0 < timeout:
        n, items = alerts()
        new = [i for i in items[-(n - before):]] if n > before else []
        hits = [i for i in new if want in i]
        if hits:
            print("\n  " + RED + BOLD + "INTERCEPTOR ALERT" + END + "  (%.1f s after the fault)" % (time.time() - t0))
            for h in hits[:2]:
                print("  " + RED + h + END)
            return True
        print("\r  " + DIM + "watching... %4.0f s" % (time.time() - t0) + END, end="", flush=True)
        time.sleep(0.5)
    print("\n  (no alert within %d s)" % timeout)
    return False


CYCLING = range(110, 211)


def plc():
    """The PLC's own status (state, fault, cycles), read from OpenPLC."""
    c = None
    try:
        c = ModbusTCPClient("127.0.0.1", 502)
        return read_status(c)
    except (OSError, ConnectionError, ValueError):
        return None
    finally:
        try:
            c.sock.close()
        except Exception:
            pass


def wait_state(states, timeout):
    t0 = time.time()
    while time.time() - t0 < timeout:
        s = plc()
        if s and s["state"] in states:
            return s
        time.sleep(0.1)
    return None


def ensure_cycling(timeout=45):
    """Get the machine back into auto cycling, the way an operator would:
    reset a fault, wait for homing, press Start. Confirms it, or says why not."""
    t0 = time.time()
    last_press = 0
    while time.time() - t0 < timeout:
        s = plc()
        st = s["state"] if s else None
        if st in CYCLING:
            return True
        if time.time() - last_press > 4:
            if st in (0, 900, 999):          # IDLE after power-up, fault, guard stop: Reset
                sim("press", "PB_RESET"); last_press = time.time()
            elif st == 20:                   # waiting for the pump: start it at the selector
                sim("poweron"); last_press = time.time()
            elif st == 40:                   # READY: Start
                sim("press", "PB_START"); last_press = time.time()
        time.sleep(0.3)
    s = plc()
    print("  " + RED + "machine did not restart: PLC state %s fault %s" % (
        s and s["name"], s and s["fault"]) + END)
    if s and s["fault"] == 130:
        print("  (homing timeout: the table is off home. Restart with stop.sh / start.sh)")
    return False


def recover(after_estop=False):
    if after_estop:
        sim("twist"); sim("poweron"); time.sleep(3.0)
    ensure_cycling()


def step(k):
    return not only or k in only


if step(0):
    caption("0", "NORMAL RUNNING", """
    The machine runs its cycle. The PLC's I/O traffic passes through the
    Interceptor on QNX untouched; it watches, timestamps and compares every
    motion with what Teach Mode learned.""")
    if not ensure_cycling():
        sys.exit(1)
    time.sleep(args.normal_s)

if step(1):
    caption("1", "STICKING CLAMP VALVE  (F1)", """
    The clamp valve starts to stick: each cycle the clamp closes a little slower.
    The PLC only faults if the clamp takes more than 5 seconds.""")
    n0, _ = alerts()
    sim("fault", "F1_rate", 0.06)
    wait_alert(n0, 90, "F1")
    sim("fault", "F1_rate", 0); sim("fault", "F1_clamp_drift", 0)
    print("  " + GRN + "cleared: valve replaced" + END)
    time.sleep(5)

if step(2):
    caption("2", "LAZY SAFETY CHANNEL  (F3)", """
    Guard switch channel B has gone lazy. The safety relay still trips on
    channel A, so the PLC sees a normal guard stop. The hidden fault: one
    channel is no longer protecting anyone.""")
    n0, _ = alerts()
    sim("fault", "F3_guard_b_lag", 0.6)
    sim("set", "GUARD_A", 0); sim("set", "GUARD_B", 0)
    wait_alert(n0, 10, "F3")
    time.sleep(1)
    sim("set", "GUARD_A", 1); sim("set", "GUARD_B", 1); time.sleep(1)
    sim("fault", "F3_guard_b_lag", 0)
    print("  " + GRN + "cleared: guard switch replaced" + END)
    recover()
    time.sleep(8)

if step(3):
    caption("3", "WELDED PUMP CONTACTOR  (F2)", """
    The pump contactor's main contact has welded shut. Someone hits the E-stop:
    the coil drops, but the pump keeps running. The PLC's aux contact looks normal.""")
    n0, _ = alerts()
    sim("fault", "F2_m1_welded", 1)
    ensure_cycling()
    wait_state({140}, 25)          # E-stop while the press dwells: table locked, safe to home after
    sim("estop")
    wait_alert(n0, 10, "F2")
    time.sleep(2)
    sim("fault", "F2_m1_welded", 0)
    print("  " + GRN + "cleared: contactor replaced" + END)
    recover(after_estop=True)
    time.sleep(10)

if step(4):
    caption("4", "DEAD EJECT SOLENOID  (F8)", """
    The eject solenoid coil dies. The PLC turns the output on and, 5 seconds
    later, faults with a generic timeout. The Interceptor shows exactly where
    the chain broke: output ON, but the cylinder never left home.""")
    ensure_cycling()
    n0, _ = alerts()
    sim("fault", "F8_eject_dead", 1)
    wait_alert(n0, 40, "F8")
    sim("fault", "F8_eject_dead", 0)
    print("  " + GRN + "cleared: solenoid replaced" + END)
    recover()

if 5 in only:   # extra scene, not in the default video run
    caption("5", "SLOW SAFETY RELAY  (F4)", """
    The safety relay's contacts have started to stick. After an E-stop they
    still open, so everything looks fine, but they take several times longer
    than at Teach. Stopping time is part of the machine's safety design.""")
    sim("press", "PB_STOP")                  # finish the cycle, stop at READY: safe place for an E-stop
    wait_state({40}, 20)
    n0, _ = alerts()
    sim("fault", "F4_sr1_slow", 0.18)
    sim("estop")
    wait_alert(n0, 10, "F4")
    sim("fault", "F4_sr1_slow", 0)
    print("  " + GRN + "cleared: safety relay replaced" + END)
    recover(after_estop=True)

EXTRA = {
    6: ("ENCODER MISCOUNT  (F6)", """
    The index encoder is slipping: each index now measures 15 counts short of
    the 1000 it measured at Teach. The table still lands on its home sensor,
    so the PLC is happy, but parts sit slightly off-station.""",
        ("F6_enc_drop", 15), "F6", 120),
    7: ("WEAK HEATER  (F7)", """
    A heater element is weakening. The temperature controller compensates by
    running the heater harder, so temperature looks normal. The duty it needs
    to hold temperature climbs.""",
        ("F7_heater_weak", 0.4), "F7", 240),
    8: ("PUMP WEAR  (F5)", """
    The hydraulic pump is wearing. The press still reaches pressure, so the PLC
    sees nothing, but it takes longer, peaks lower, draws more current and
    vibrates more than at Teach.""",
        ("F5_pump_wear", 0.6), "F5", 120),
}
for k, (title, story, (fault, value), code, timeout) in EXTRA.items():
    if k not in only:
        continue
    caption(str(k), title, story)
    ensure_cycling()
    n0, _ = alerts()
    sim("fault", fault, value)
    wait_alert(n0, timeout, code)
    sim("fault", fault, 0)
    print("  " + GRN + "cleared" + END)

print("\n" + BOLD + "Demo complete." + END + " Every alert above froze a black-box file on the QNX target.")
