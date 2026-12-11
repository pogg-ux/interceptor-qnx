# QNX video: narration script and shot list — DRAFT

**Target length:** 2:50 (hard limit: under 3:00). About 400 words of narration at a calm pace.
**Rules:** public on YouTube; shows the project running on QNX 8.0 (QEMU counts); no unlicensed trademarks or copyrighted music. Use no music, or a free-license track.

## Before recording (one time)
1. `bash ~/interceptor-qnx/stop.sh; cd ~/interceptor-qnx && git pull && bash start.sh teach` (teach once, ~2.5 min), then `bash stop.sh; bash start.sh`
2. Chrome at http://localhost:8090, logged in, zoom **125%**, bookmarks bar hidden (Ctrl+Shift+B), only this tab open.
3. OBS Studio: 1920×1080, 30 fps, one scene for the browser, one for the WSL terminal.
4. Clear old alerts so the page starts clean: restart once more right before recording.
5. Record each scene as its own clip. Record the narration separately afterward, reading this script against the clips.

---

## Scene 1 — Hook (0:00–0:15)
**Screen:** title card (dark background): **THE INTERCEPTOR** · *QNXcellence* · "A read-only black box for old factory machines, on QNX 8.0"
**Say:**
> "When a twenty-year-old machine stops, the PLC usually can't tell you why. Half of what fails is wired around it: relays, contactors, safety circuits. So the technician starts guessing. I'm a field tech, and I built this so I'd stop guessing."

## Scene 2 — What it is (0:15–0:35)
**Screen:** architecture diagram: Operator panel / PLC ↔ **Interceptor (QNX 8.0)** ↔ machine I/O, with tap lines to the relay cabinet and safety circuits. Big label: **READ-ONLY**.
**Say:**
> "The Interceptor sits between the PLC and the machine. Every message passes straight through, untouched. It also listens to the relays and safety channels the PLC can't see, and puts everything on one timeline, timestamped by QNX. It never drives an output. If it fails, the machine runs exactly as before."

## Scene 3 — It learns the machine (0:35–0:55)
**Screen:** Machine map tab with the learned chains (clamp valve → closed switch +395 ms, etc.). Then Expected vs actual tab.
**Say:**
> "In Teach Mode, the technician walks the machine once: runs each motion, trips each safety. The Interceptor learns what every output should cause and how long it takes, without reading the PLC program. Here's what it expects, next to what's actually happening."

## Scene 4 — It catches faults (0:55–1:35)
**Screen, in order:**
1. Terminal: `python3 ~/interceptor-qnx/sim/simctl.py fault F1_rate 0.03` (sticking clamp valve; gets worse each cycle). Cut to Overview: **[WARNING] F1** "clamp close took 594 ms; baseline 411 ms".
2. Expected vs actual: click **Set range** on clamp close, max 480 ms. Next slow cycle → **[FAULT] SPEC**. Then clear it: `simctl.py fault F1_rate 0`.
3. Terminal: `demo.py --only 3` (welded pump contactor + E-stop). Overview: **[FAULT] F2** "coil off but main contact stays ON: welded contact", 0.5 s.
4. Black box tab: open the frozen file for that alert.
**Say:**
> "Now a clamp valve starts sticking. The PLC sees nothing wrong. The Interceptor sees the clamp getting slower and raises a warning: drifting from normal. The machine builder can set an acceptable range. Cross it, and it becomes a fault. Here's a welded pump contactor. The E-stop drops the coil, but the contact stays closed. Caught in half a second. Every alert freezes the last sixty seconds to disk, like a flight recorder."

## Scene 5 — It checks itself (1:35–2:00)
**Screen:** Checks tab: self-test all PASS (scroll the list). Then walk test: refused with the guard closed (red message); terminal `simctl.py guard 0`; Start walk test; `simctl.py trip LS_CLAMP_OPEN` and `press PB_START` ticking green.
**Say:**
> "How do you know the monitor itself is right? The self-test reads the machine's I/O directly and checks every value against what the Interceptor saw. It runs by itself every day. The walk test finds dead sensors: open the guard, actuate each input by hand, and watch it tick green. With the outputs powered, it won't even start."

## Scene 6 — The tech's view (2:00–2:20)
**Screen:** Overview: shift handover (this shift / last shift, relay pick-up times). Reports tab: today's report. (Optional: one frame of a Jira work order, if the Forge app is deployed by then.)
**Say:**
> "A tech walking up to the machine gets a shift handover, relay health, and daily, weekly and monthly reports. Those reports can go straight into Jira as work orders."

## Scene 7 — Why QNX (2:20–2:40)
**Screen:** Terminal on the QNX VM (ssh): `cat /dev/interceptor/status`, then `pidin -p interceptor` (or `pidin | grep interceptor`) showing priorities, then `slog2info -b interceptor | tail -3`. Overlay text: **112 µs average forwarding · 0 chunks over 1 ms under load · 614,772 Modbus requests, 0 errors**.
**Say:**
> "QNX is why the timing can be trusted. The passthrough runs at the highest priority, so nothing that reads can slow the machine. A resource manager exposes the machine's state as files any tool can read, and alerts land in the system log. Average forwarding: a hundred and twelve microseconds."

## Scene 8 — Close (2:40–2:50)
**Screen:** title card: tagline + `github.com/pogg-ux/interceptor-qnx` · MIT
**Say:**
> "The Interceptor. You'll never know it's there. But eventually, you'll know if it isn't."

---

## Checks before uploading
- Length under 3:00 (aim 2:50).
- Every screen readable at 1080p on a phone.
- No passwords visible (the login page, the QNX console's first-start line).
- YouTube: Public, title "The Interceptor: a read-only black box for factory machines on QNX 8.0", repo link in the description.
