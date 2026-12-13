# The Interceptor: Devpost write-up (QNX Global Hackathon) — DRAFT

**Category:** Robotics & Medical
**Repo:** https://github.com/pogg-ux/interceptor-qnx (MIT)
**Video:** https://youtu.be/G4Gm-NPpi-c

**Tagline:** A read-only black box for old factory machines, on QNX 8.0. *"You'll never know it's there, but eventually, you'll know if it isn't."*

---

## Inspiration
I'm a field service technician. Most of the machines I work on are 15 to 20 years old and run on a mix of a PLC, a motion controller and a cabinet of hardwired relays. When one of them stops, the PLC usually reports nothing useful, because half of what failed is wired around it: a welded contactor, a lazy safety channel, a relay that's getting slow. So the troubleshooting starts with guessing.

I wanted a box that sits in that cabinet, watches everything on one timeline, and can say "everything on this list is healthy, look here", without ever being able to move the machine.

## What it does
The Interceptor sits in the network path between the PLC and its field I/O and passes all traffic through unchanged. It also listens to signals the PLC can't see: relay coils and contacts, both channels of every safety circuit, and extra sensors the owner adds. Every change from both sides lands on one timeline, timestamped by QNX.

- **Teach Mode:** the technician walks the machine once: operates each button, switch and sensor and names it, trips each safety, and lets the machine run 20 normal cycles on its own. From that the Interceptor learns every input and output, and which input answers each output and how fast, for example "clamp valve ON → clamp closed switch makes 395 ms later", without ever reading the PLC program. The map is saved on the QNX target and reloads at every start.
- **Faults the PLC doesn't see:** a sticking valve, a welded pump contactor, a lagging guard channel, a slow safety relay, pump wear, an encoder slipping, a weak heater, a dead solenoid. Each alert says what the machine showed and what to check first.
- **Warnings vs faults:** drifting from what the machine learned is a **warning**. Breaking the machine builder's acceptable range, or hard evidence like a welded contact, is a **fault**. Builders set their ranges in a plain file they can ship with the machine.
- **Black box:** every alert freezes the last 60 seconds of the timeline to disk.
- **Technician service page:** a password-protected page served by the Interceptor itself, for a tech standing at the machine with a phone or laptop: live I/O, faults, expected vs actual for every motion, the black box, usage meters and a shift handover.
- **Self-test and input walk test:** the self-test reads the field I/O directly and proves the Interceptor's view matches, checks every relay contact against its coil and both channels of each safety pair, and runs by itself once a day. The walk test finds dead inputs: with the outputs unpowered, the tech actuates each sensor by hand and watches it tick green. It refuses to start while the outputs have power.
- **Reports:** daily, weekly and monthly reports (averages vs learned vs the builder's range, faults, usage), saved as plain files on the QNX target. They can feed any maintenance or work-order system; as the example, I connected them to Jira, where alerts and reports become work orders.

**Read-only by design.** Nothing in the Interceptor, and nothing on its web page, can drive an output. If it stops, the machine runs exactly as before.

The demo machine is the **Generic Indexing Press Cell**, a fictional heated press cell built for this project, run by OpenPLC with a Python field simulator. The same Interceptor applies to any machine built this way (saws, presses, benders, shears) because Teach Mode learns the machine instead of reading its program.

## How it uses QNX 8.0 (where to look)
| QNX feature | File · function | What for |
|---|---|---|
| `ClockCycles()` + system page `cycles_per_sec` | `interceptor/hrclock.h` · `hr_now_ns()` | Nanosecond timestamps on every event |
| Resource manager (`dispatch_create`, `resmgr_attach`, `iofunc_*`, `resmgr_msgread`) | `interceptor/resmgr.c` · `resmgr_start()`, `io_read()`, `io_write()` | `/dev/interceptor/{live,events,status,map,alerts,teach,meters,expect.json,checks.json,report.*}`: any QNX tool can `cat` the machine's state; Teach commands are written to `/dev/interceptor/teach` |
| `SCHED_RR` priorities (`pthread_setschedparam`) | `interceptor/prio.h` · `prio_set()` | Passthrough 28 > resource manager 16 > black box 12 > web 8, so nothing that reads can delay the PLC's traffic |
| `slogger2` (`slog2_register`, `slog2f`) | `interceptor/slog.c` · `slog_init()`, `slog_alert()` | Alerts appear in `slog2info -b interceptor` next to the system's own messages |
| POSIX threads on QNX | `resmgr.c`, `blackbox.c`, `httpd.c`, `checks.c` | Dispatch loop, disk writer, web server and self-test, all off the passthrough path |
| io-sock networking | `interceptor/interceptor.c` · `main()` | TCP passthrough, UDP taps, HTTP |
| Persistent storage on the target | `teach.c`, `meters.c`, `blackbox.c`, `report.c` | Taught map, meters, black box, reports in `/data/home/qnxuser/` |

**Why a real-time OS:** the Interceptor's value is timing. "The clamp closed 96 ms late" or "safety contacts opened in 223 ms instead of 42" only means something if the timestamps are trustworthy and the monitor itself can never slow the machine down. QNX's priority scheduling keeps the passthrough ahead of everything else, and `ClockCycles()` gives the timeline its resolution.

## Measured on the real setup (QNX 8.0 in QEMU, OpenPLC)
- Forwarding time, data in to data out: **112–117 µs average**. Under load (4 ssh loops reading every `/dev/interceptor` file plus 8 web clients at full speed for 60 s): 20,761 chunks, **0 over 1 ms**.
- Modbus integrity over a 66-minute run: 614,772 requests, 614,772 replies, 0 exceptions, 0 bad frames.
- Time to alert: welded contactor, guard channel and slow safety relay **0.5 s**; dead eject solenoid **4.0 s after the output turned on, before the PLC's own 5 s timeout**; sticking clamp valve after 3 slow cycles (22.6 s).
- Self-test on QNX: all 30 inputs, 15 outputs, 8 analog inputs and 3 analog outputs read directly from the field I/O matched the Interceptor's view; `ClockCycles()` measured 2.0136 s against the system clock's 2.0136 s.
- Taught map and usage meters survived 4 days of QNX restarts.

Full numbers: `TEST_RESULTS.md`.

## How it was built
C on QNX 8.0 (`qcc -Vgcc_ntox86_64`): about 5,300 lines plus the web page it serves, using only the QNX libraries (no outside dependencies). The simulator and test tools are Python (standard library only). The virtual PLC is OpenPLC v3 running a Structured Text program written for the demo machine. The whole thing starts with one command (`bash start.sh`): it boots QNX in QEMU, builds and deploys the Interceptor, and starts the PLC and the simulator.

I'm not a programmer. Claude (Anthropic's AI) wrote the code, including the PLC program and the simulator. My part was the design and the field knowledge: what fails on these machines, what a tech needs to see, what must never happen, and what the Interceptor should and shouldn't do. I ran every test on my own PC, and every fault, threshold and number in this write-up was measured there.

## Challenges
- **Real PLC behavior broke clean assumptions.** OpenPLC switches some outputs in the same scan, a technician releasing Reset was learned as a cause, a heater warming up after idle looked like a weak heater. Each one was found by testing against the real PLC and fixed.
- **Never delaying the machine.** Traffic is forwarded first and copied for parsing after, and everything else runs at lower priority. The load test was how I proved it.
- **A VM that stopped booting.** After about twenty boots QNX suddenly couldn't mount its own disk. The cause: the disk descriptor file QEMU uses had no `CID=` line, so QEMU added a line on every boot to a file capped at 512 bytes, until the line pointing at the disk fell off the end. A small script now rewrites a clean descriptor before each boot (`setup/fix_vmdk.sh`).
- **Learning a good baseline from a short Teach.** Six cycles gave limits so tight that normal VM jitter raised warnings, and one fluke reading could loosen a limit. Teach now runs 20 cycles (the machine runs itself, so it costs the technician nothing) and leaves out readings far from the median before setting each baseline.
- **Keeping it read-only while still useful for troubleshooting.** I considered a test mode that feeds the PLC fake inputs and decided against it. The walk test and self-test answer "is everything reading right?" without the Interceptor ever taking control.

## What I learned
How much a PLC doesn't know about the machine it runs. And how QNX resource managers turn a program's state into files any tool can read.

Before this I didn't know what QNX was. Then I found out it has most likely been running in my truck all along, watching everything and never getting in the way. That's exactly what I want the Interceptor to be for a factory machine.

## What's next
A Raspberry Pi 5 on QNX 8.0 with isolated listen-only input modules, then a DIN-rail unit with hardware bypass Ethernet (traffic passes straight through if it loses power), Modbus RTU for older machines, and its own backup power so it keeps recording when the E-stop kills the panel.

## Build and run
QNX SDP 8.0 · target x86_64 in QEMU (`mkqnximage --type=qemu --arch=x86_64`) · toolchain `qcc -Vgcc_ntox86_64` · host WSL2 Ubuntu 24.04 on Windows 11. Steps in the README ("Build and run").

## Built with
QNX SDP 8.0 · C · qcc · QEMU · OpenPLC v3 · Modbus TCP · Python · WSL2
