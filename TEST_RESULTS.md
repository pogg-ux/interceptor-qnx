# Test results (real setup)

Measured on the EVO X2: QNX 8.0 in QEMU (x86_64, KVM) under WSL2 Ubuntu 24.04, OpenPLC v3 running the
GIPC program, field simulator rev 2. Interceptor v7. Taught once on 2026-11-27; tests run 2026-12-01.
All numbers below are copied from the runs, not estimated.

## Fault detection (all with the PLC seeing nothing wrong at the time)
| Fault (injected in the simulator) | Interceptor alert | Time to alert |
|---|---|---|
| F1 sticking clamp valve (+60 ms per cycle) | clamp close took 594 ms; baseline 411 ms (limit 435), slow 3 times in a row | 22.6 s (3 cycles) |
| F2 welded pump contactor + E-stop | pump contactor coil off but main contact stays ON for 114 ms: welded contact | 0.5 s |
| F3 lazy guard channel (B lags 0.6 s) | guard channels A/B disagree for 101 ms | 0.5 s |
| F4 slow safety relay (+180 ms) + E-stop | safety contacts took 223 ms to open; baseline 42 ms (limit 126) | 0.5 s |
| F5 pump wear (0.6) | peak pressure 1491 vs 1639 psi; pump current 25.5 vs 22.9 A; vibration 3.8 vs 2.0 mm/s | 27.3 s |
| F6 encoder slipping (15 counts per index) | 985 counts per index vs 1000 baseline, 3 in a row | 24.4 s |
| F7 weak heater (0.4) | heater duty 586 vs 401.8 to hold temperature, 3 in a row | 42.1 s |
| F8 dead eject solenoid | eject output ON, but the retract switch never opened (normally 25 ms) and the extend switch never made (normally 506 ms) | 13.2 s from the fault; 4.0 s after the output turned on, before the PLC's own 5 s timeout |

F5 also slowed the press stroke (2322 vs 2016 ms); the Interceptor reported the symptom (slower press, F1 timing) and the cause (pump pressure, current, vibration) side by side.

## Passthrough performance (forwarding time = data in to data out, per chunk)
| | Value |
|---|---|
| Average | 112–117 µs |
| Worst case seen | 2.49 ms (during E-stops), vs the PLC's 20 ms poll cycle |
| Under load (60 s: 4 ssh loops reading every /dev/interceptor file + 8 web clients at full speed) | 20,761 chunks forwarded, **0 over 1 ms**, average 112.5 µs, 0 bad frames |
| Modbus integrity | 614,772 requests / 614,772 replies, 0 exceptions, 0 bad frames (one 66-minute run) |
| Machine timing through QNX | cycle 10.4 s, same as direct |

QNX thread priorities (SCHED_RR): passthrough 28, resource manager 16, black box writer 12, web 8.

## Persistence
| | Result |
|---|---|
| Taught map (50 motion baselines, safety response 42 ms, 75 labels) | Survived 4 days and repeated restarts of QNX |
| Usage meters | "Continuous since 2026-11-27": 2.8 pump-hours, 899 cycles, 7 E-stops, 7 power losses at the time of the test |
| Black box | One file per alert in /data/home/qnxuser/blackbox, named by UTC time |

## Found by testing on the real PLC, fixed
1. OpenPLC switches some outputs in the same scan; the broken-chain rule now only expects a shared result when its twin output also switched.
2. A teach-time coincidence (operator releasing Reset as the heater relay came on) was learned as a chain; operator controls are now never treated as results.
3. F6 false alert from one double-length index (two moves counted as one); now ignored, trends use the median.
4. F7 false alert while the platen warmed up after sitting idle; heater duty is now judged only at temperature.
5. Black box files overwrote each other across restarts; now timestamped.
6. Demo recovery after an E-stop (cold boot to IDLE, homing) made scriptable and verified from the PLC's state.

## Machine reports (tested on Linux with the same code; QNX run pending)
- Owner setting (technician page, login + request header): day/week/month accepted; no login 401, missing header 400, bad value 400.
- Day rollover (clock pushed past local midnight): day file closed, `outbox/000001_day.json` written with 1 fault (builder's range) and 1 warning (learned timing), 19 readings.
- Week (setting "week", clock pushed to Monday 2026-12-07): last Monday-Sunday report written. Month (clock pushed to 2027-01-01): December report written even with the setting on week (monthly always).
- Uplink: sent both finished reports once, remembered the last one sent, sent nothing again on restart.
- Forge app: report issue created, retry ignored, trend kept per machine; 4 reports in a row show "+30% over 4 reports" and a sparkline (15 tests pass).

## Technician checks (tested on Linux with the same code; QNX run pending)
Self-test (machine running): PLC traffic, all 30 inputs, 15 outputs and 8 analog inputs read directly from the field I/O matched what the
Interceptor read from the PLC's traffic; 4 relays, 3 safety pairs, clock (2.0026 s vs 2.0026 s), disk and taught map (14 motions) PASS.
Relay pick-up times measured passively (MCR 12 ms, M1 30 ms).
- Welded pump contactor (F2 injected, coil off): self-test FAIL "Relay M1 - contact CLOSED while the coil is OFF".
- Walk test refused while output power was on; started with the guard open (31 inputs).
- Hand-actuated sensors and buttons ticked; a dead input (injected) stayed unticked; with control power off only the hardwired
  channels counted (PLC inputs ignored until it had booted again).
- Guard channel B made to lag 0.5 s: walk test flagged the guard pair "TOO SLOW" (worst 506 ms); E-stop pair 0 ms.
- No login 401, unknown action 400. Results saved to checks/selftest_*.txt and checks/walk_*.txt.

## Automatic self-test and shift handover (Linux, same code)
- Self-test ran by itself 62 s after start (PLC traffic seen); result shown on the Checks tab as "automatic" and written into the day file (`selftest 1 WARN WARN -`), so it reaches the daily report and Jira.
- Shift handover: clock moved past the 22:00 shift change; "last shift 14:00-22:00" kept 1 warning, 15 cycles, self-test WARN; the new shift started clean. Saved in reports/shift.txt so a restart keeps it.

## Technician checks on the real setup (QNX 8.0 VM + OpenPLC, 2026-12-01)
- Automatic self-test ran by itself on QNX: all 30 inputs, 15 outputs, 8 analog inputs and 3 analog outputs read directly from the field I/O
  matched what the Interceptor read from OpenPLC's traffic; 0 Modbus errors; 4 relays, 3 safety pairs PASS; ClockCycles() 2.0136 s vs
  system clock 2.0136 s; disk and taught map (38 motions) PASS. Worst forwarding delay 1.05 ms (VM in WSL).
- Walk test on QNX: refused with the guard closed (message on the page); started with the guard open; LS_CLAMP_OPEN (tripped by hand)
  and PB_START (pressed) ticked green.

## Final checks on the real setup (QNX 8.0 VM + OpenPLC, 2026-12-11)
- Automatic self-test on QNX: **PASS, 18 checks, 0 failed, 0 warnings** (worst forwarding 0.94 ms; ClockCycles() 2.0141 s vs system clock 2.0141 s; 38 motions trusted).
- Walk test on QNX with the safety channels: E-stop pair 2 changes together (worst 1 ms), guard pair 2 changes together (worst 4 ms);
  8 inputs actuated and ticked, the other 23 honestly reported "not seen to change" (result INCOMPLETE, as it should be).
- **slogger2 on QNX:** `slog2info -b interceptor` (run as root) shows the Interceptor's buffer set with the link opening, the automatic
  self-test result, two learned-timing WARNINGs, the walk test start and result, and the link closing. As `qnxuser` the buffer is not
  readable (owner/group only), which is normal QNX log security.

## Re-teach with the learning fixes (QNX, 2026-12-11 evening)
- Teach now runs 20 auto cycles and leaves out odd readings (median-based). Result: **46 motion baselines** (38 with 6 cycles),
  slowest safety response 42 ms, 75 labels.
- Pressure rise time fixed: expected **374 ms** (normal band up to 449 ms), last 385 ms. Before the fix the baseline was a
  meaningless 3052 ms (learned before a normal peak pressure existed).
- Locating pin: baseline 289 ms, limit 317 ms (was 293 / 310 from 6 cycles, which caused two marginal warnings).
- Shift handover on QNX: this shift since 14:00, 99 cycles, 4 E-stops, self-test PASS; relay pick-up times MCR 16 ms, M1 41 ms,
  CR2 13 ms, CR3 11 ms (measured passively from the coil and contact taps).
- VM boot failure found and fixed: the QEMU disk descriptor written by mkqnximage has no `CID=` line, so QEMU added one
  `parentCID=` line per boot to a 512-byte file; on boot 20 the line pointing at the disk was cut off and QNX could not mount
  `/system` or `/data`. `setup/fix_vmdk.sh` now writes a clean descriptor before every boot; the disk data was intact.

## Not yet tested on the real setup
- F10 coil, F16 seal bypass, F18 filter (tested in the simulator only)
- Machine reports rolling over on QNX itself (tested on Linux with the same code)
- Desktop pop-up notifications (blocked by Windows/Chrome settings on this PC; dashboard alerts work)
