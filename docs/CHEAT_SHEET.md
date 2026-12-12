# Interceptor: cheat sheet for the video and judge questions

If you freeze, start with one of these three lines:
1. **"It watches the whole machine on one timeline and can never move it."**
2. **"On Windows, the computer decides what runs next. On QNX, I do. A machine monitor can't be the thing that slows the machine down."**
3. **"It proves what isn't the problem, so the tech finds what is."**

---

## The QNX parts, in shop terms
| What the write-up says | Say it like this |
|---|---|
| **ClockCycles()** | "A stopwatch built into the processor. Every event gets stamped to the nanosecond the moment the Interceptor sees it." |
| **Resource manager** (`/dev/interceptor/...`) | "The Interceptor shows up as files on QNX. Any tool, or a person, can type `cat /dev/interceptor/status` and read the machine's state. No special software needed." |
| **SCHED_RR priorities** (28 / 16 / 12 / 8) | "I rank the jobs. Passing the PLC's messages is always number one. The web page is last. QNX guarantees the top job runs first, every time." |
| **POSIX threads** | "Separate workers inside one program. The web page, the disk writer and the self-test each have their own worker, so none of them ever stands in the lane the PLC's messages travel through." |
| **slogger2** | "QNX's own system log. Faults show up there next to the system's messages, so a QNX tech finds them with the tools they already use." |
| **Networking (io-sock)** | "How it sits in the cable between the PLC and the machine's I/O and passes everything through." |
| **Storage on the target** | "What it learned, the usage meters and the black box are saved on the QNX disk and survive power loss." |

## Why it needs QNX (real-time OS)
- Windows and Linux are built to be **fair**: they pause programs whenever they decide to (updates, scans, a busy browser).
- QNX is built to be **predictable**: the highest-ranked job runs the instant it needs to.
- That gives two things: **the machine is never slowed down**, and **the timestamps can be trusted**. "The clamp closed 96 ms late" only means something if the clock isn't being paused at random.
- Bonus if asked: QNX keeps drivers and programs separate, so one crashing doesn't take the whole system down. That's why it's used in cars and medical devices.

## Questions a judge might ask
| Question | Answer |
|---|---|
| Can it control the machine? | "No. Nothing in it, and nothing on its web page, can drive an output. It only reads." |
| What if it fails or loses power? | "The machine runs exactly as before. The real unit would use network ports with hardware bypass, so the cable passes straight through if it's off." |
| How does it know what's normal? | "Teach Mode. The tech operates and names each button and sensor, trips each safety, and lets the machine run 20 cycles. It learns what follows what and how fast, without reading the PLC program." |
| Warning vs fault? | "Warning: drifting from what it learned on this machine. Fault: outside the builder's range, or hard evidence like a welded contact." |
| How is this different from the PLC's own alarms? | "The PLC only knows its own inputs and outputs. Half of what fails on old machines is wired around it: relays, contactors, safety circuits. The Interceptor watches those too." |
| Is it AI? | "The learning is plain statistics: averages and normal ranges, so every alert can be explained. The AI part is how it was built: I'm a field tech, not a programmer, and I directed Claude to write it." |
| Did you write the code? | "No. Claude wrote the code. I designed it and brought the field knowledge, and I ran every test on my own PC." |
| Why a simulated machine? | "So anyone can run it without hardware, and so I didn't use any real company's machine. The same Interceptor works on saws, presses, benders, anything built with a PLC, relays and safety circuits." |
| How does it check itself? | "The self-test reads the machine's I/O directly and checks every value against what the Interceptor saw. It runs by itself every day. The walk test finds dead sensors, and it won't start while the outputs have power." |
| What's the real product? | "First a Raspberry Pi 5 on QNX with isolated listen-only inputs, then a DIN-rail box that clips into the panel." |
| What does it cost? | "It's a prototype; I haven't priced the hardware yet." (Don't guess a number.) |

## Numbers to remember
| | |
|---|---|
| Forwarding (data in → out) | **112 µs average**, 0 chunks over 1 ms under load |
| Modbus run | **614,772 requests, 0 errors** (66 minutes) |
| Welded contactor / safety faults | caught in **0.5 s** |
| Dead solenoid | caught **before the PLC's own 5 s timeout** |
| Teach | **20 cycles, about 4 minutes**, 46 motions learned |
| Self-test | **18 checks**, all PASS on QNX |
| Code | about **5,300 lines of C**, QNX libraries only |
