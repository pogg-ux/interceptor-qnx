/*
 * Technician checks: self-test and input walk test. See checks.h.
 * Read-only: the self-test's own Modbus requests are reads (FC 1-4) and the
 * walk test only watches. Nothing here can drive an output.
 */
#include "checks.h"
#include "io_map.h"
#include "hrclock.h"
#include "mapper.h"
#include "teach.h"
#include "report.h"
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static struct mb_state *MB;
static struct tap_state *TP;
static char field_host[64];
static int field_port;
static char save_dir[200];

static uint64_t now_ns(void) { return ev_since_start_ns(); }
static double mono_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

static int tap_val(const char *name, int *v) { return taps_digital(TP, name, v); }

/* ------------------------------------------------------------------ */
/* Relay pick-up / drop-out times, always measured (passive).          */
#define NREL N_OF(COIL_CONTACT)
struct relay_t { uint64_t coil_t; int coil_v, waiting; unsigned long n[2]; double mean[2], max[2], last[2]; };
static struct relay_t rel[8];

static void relay_event(const struct event *e)
{
    if (e->src != EV_TAP || e->old_v < 0) return;     /* first value seen (start-up snapshot) is not a switch */
    for (int i = 0; i < NREL; i++) {
        struct relay_t *r = &rel[i];
        if (!strcmp(e->name, COIL_CONTACT[i][0])) { r->coil_t = e->t_ns; r->coil_v = e->new_v; r->waiting = 1; }
        else if (!strcmp(e->name, COIL_CONTACT[i][1]) && r->waiting && e->new_v == r->coil_v) {
            double ms = (e->t_ns - r->coil_t) / 1e6;
            r->waiting = 0;
            if (ms > 500) continue;                      /* not caused by that coil edge */
            int k = e->new_v ? 1 : 0;                     /* 1 = pick-up, 0 = drop-out */
            r->n[k]++;
            r->mean[k] += (ms - r->mean[k]) / r->n[k];
            if (ms > r->max[k]) r->max[k] = ms;
            r->last[k] = ms;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Self-test                                                          */
#define MAX_ITEMS 24
struct item { char name[48]; char status[6]; char detail[400]; };
static struct item items[MAX_ITEMS];
static int nitems;
static enum { ST_IDLE, ST_RUNNING, ST_DONE } st;
static char st_when[32], st_overall[6], st_file[260], st_how[16] = "by hand";
#define AUTO_FIRST_S 60          /* first automatic self-test: a minute after PLC traffic starts */
#define AUTO_EVERY_S (24 * 3600) /* then once a day */
static uint64_t next_auto_ns;
static volatile int thread_done;
static pthread_t th;

/* Direct read results (written by the thread). */
#define ATTEMPTS 5
static struct {
    char err[120];
    int n[MB_NTABLES], ok[MB_NTABLES], unknown[MB_NTABLES];
    char miss[MB_NTABLES][300];
    double hr_s, mono_s;
} dr;

/* Samples during the test window. */
static unsigned long smp_n, rel_bad[8], dual_bad[8], rel_n[8], dual_n[8];
static unsigned long rsp0, pkts0, exc0, bad0;
static uint64_t t_start_ns;

static int mb_call(int fd, uint16_t tid, uint8_t fc, uint16_t addr, uint16_t count, uint8_t *rsp, int max)
{
    uint8_t q[12] = { tid >> 8, tid & 0xff, 0, 0, 0, 6, 1, fc, addr >> 8, addr & 0xff, count >> 8, count & 0xff };
    if (write(fd, q, sizeof q) != (ssize_t)sizeof q) return -1;
    uint8_t h[7];
    int got = 0;
    while (got < 7) { ssize_t r = read(fd, h + got, 7 - got); if (r <= 0) return -1; got += r; }
    int len = (h[4] << 8 | h[5]) - 1;
    if (len <= 0 || len > max) return -1;
    got = 0;
    while (got < len) { ssize_t r = read(fd, rsp + got, len - got); if (r <= 0) return -1; got += r; }
    if (rsp[0] != fc) return -1;                  /* exception */
    return len;
}

static const char *const *names_of(int t, int *n)
{
    switch (t) {
    case MB_DI:   *n = N_OF(DI_NAMES);   return DI_NAMES;
    case MB_COIL: *n = N_OF(COIL_NAMES); return COIL_NAMES;
    case MB_IR:   *n = N_OF(IR_NAMES);   return IR_NAMES;
    default:      *n = N_OF(HR_NAMES);   return HR_NAMES;
    }
}

static void *direct_read(void *arg)
{
    (void)arg;
    memset(&dr, 0, sizeof dr);
    uint64_t h0 = hr_now_ns(); double m0 = mono_s();
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { 0 };
    a.sin_family = AF_INET;
    a.sin_port = htons(field_port);
    struct timeval tv = { 2, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    if (inet_pton(AF_INET, field_host, &a.sin_addr) != 1 || connect(fd, (struct sockaddr *)&a, sizeof a) < 0) {
        snprintf(dr.err, sizeof dr.err, "could not connect to the field I/O at %s:%d", field_host, field_port);
        close(fd);
        usleep(2000000);
        goto out;
    }
    int match[MB_NTABLES][MB_TABLE_SIZE] = { { 0 } };
    int fv[MB_NTABLES][MB_TABLE_SIZE], iv[MB_NTABLES][MB_TABLE_SIZE], seen[MB_NTABLES][MB_TABLE_SIZE] = { { 0 } };
    static const uint8_t fcs[MB_NTABLES] = { 2, 1, 4, 3 };
    uint16_t tid = 0x7000;
    for (int at = 0; at < ATTEMPTS; at++) {
        for (int t = 0; t < MB_NTABLES; t++) {
            int n;
            names_of(t, &n);
            uint8_t rsp[260];
            int len = mb_call(fd, tid++, fcs[t], 0, (uint16_t)n, rsp, sizeof rsp);
            if (len < 2) { snprintf(dr.err, sizeof dr.err, "field I/O did not answer a read (function %d)", fcs[t]); goto done; }
            for (int i = 0; i < n; i++) {
                int f = (t <= MB_COIL) ? (rsp[2 + i / 8] >> (i % 8)) & 1 : (rsp[2 + 2 * i] << 8 | rsp[3 + 2 * i]);
                if (!MB->known[t][i]) continue;
                int v = MB->value[t][i];
                seen[t][i] = 1; fv[t][i] = f; iv[t][i] = v;
                int tol = (t <= MB_COIL) ? 0 : (abs(f) / 33 > 400 ? abs(f) / 33 : 400);   /* ~3% or 400 counts */
                if (abs(f - v) <= tol) match[t][i] = 1;
            }
        }
        usleep(400000);
    }
    for (int t = 0; t < MB_NTABLES; t++) {
        int n;
        const char *const *nm = names_of(t, &n);
        dr.n[t] = n;
        size_t ml = 0;
        for (int i = 0; i < n; i++) {
            if (!seen[t][i]) { dr.unknown[t]++; continue; }
            if (match[t][i]) { dr.ok[t]++; continue; }
            ml += snprintf(dr.miss[t] + ml, ml < sizeof dr.miss[t] ? sizeof dr.miss[t] - ml : 0,
                           "%s%s field %d / Interceptor %d", ml ? "; " : "", nm[i], fv[t][i], iv[t][i]);
            if (ml >= sizeof dr.miss[t]) ml = sizeof dr.miss[t] - 1;
        }
    }
done:
    close(fd);
out:
    dr.hr_s = (hr_now_ns() - h0) / 1e9;
    dr.mono_s = mono_s() - m0;
    thread_done = 1;
    return NULL;
}

static void add(const char *status, const char *name, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void add(const char *status, const char *name, const char *fmt, ...)
{
    if (nitems >= MAX_ITEMS) return;
    struct item *it = &items[nitems++];
    snprintf(it->name, sizeof it->name, "%s", name);
    snprintf(it->status, sizeof it->status, "%s", status);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(it->detail, sizeof it->detail, fmt, ap);
    va_end(ap);
}

static void stamp(char *out, size_t n, const char *fmt)
{
    time_t t = time(NULL); struct tm tm;
    localtime_r(&t, &tm);
    strftime(out, n, fmt, &tm);
}

static void selftest_start(char *msg, size_t n)
{
    if (st == ST_RUNNING) { snprintf(msg, n, "self-test already running"); return; }
    st = ST_RUNNING;
    nitems = 0; thread_done = 0;
    smp_n = 0;
    memset(rel_bad, 0, sizeof rel_bad); memset(dual_bad, 0, sizeof dual_bad);
    memset(rel_n, 0, sizeof rel_n); memset(dual_n, 0, sizeof dual_n);
    rsp0 = MB->frames_rsp; pkts0 = TP->packets; exc0 = MB->exceptions; bad0 = MB->bad_frames;
    t_start_ns = now_ns();
    stamp(st_when, sizeof st_when, "%Y-%m-%d %H:%M:%S");
    if (pthread_create(&th, NULL, direct_read, NULL) != 0) { thread_done = 1; snprintf(dr.err, sizeof dr.err, "could not start"); }
    snprintf(msg, n, "self-test started (about 3 s)");
}

static void selftest_sample(void)
{
    smp_n++;
    for (int i = 0; i < NREL; i++) {
        int c, k;
        if (tap_val(COIL_CONTACT[i][0], &c) && tap_val(COIL_CONTACT[i][1], &k)) { rel_n[i]++; if (c != k) rel_bad[i]++; }
    }
    for (int i = 0; i < N_OF(DUAL_CHANNEL); i++) {
        int a, b;
        if (tap_val(DUAL_CHANNEL[i][0], &a) && tap_val(DUAL_CHANNEL[i][1], &b)) { dual_n[i]++; if (a != b) dual_bad[i]++; }
    }
}

static void save_text(const char *prefix, const char *text, char *path_out, size_t pn)
{
    char d[260], ts[32];
    snprintf(d, sizeof d, "%s/checks", save_dir);
    mkdir(d, 0755);
    stamp(ts, sizeof ts, "%Y%m%d_%H%M%S");
    snprintf(path_out, pn, "%s/%s_%s.txt", d, prefix, ts);
    FILE *f = fopen(path_out, "w");
    if (f) { fputs(text, f); fclose(f); }
}

static void selftest_finish(char *msg, size_t n)
{
    pthread_join(th, NULL);
    static const char *tname[] = { "Inputs match the field I/O", "Outputs match the field I/O",
                                   "Analog inputs match the field I/O", "Analog outputs match the field I/O" };
    unsigned long drsp = MB->frames_rsp - rsp0, dpk = TP->packets - pkts0;
    add(drsp ? "PASS" : "FAIL", "PLC traffic flowing", drsp ? "%lu replies passed through during the test" :
        "no PLC traffic through the Interceptor: is the PLC running and pointed at it?", drsp);
    if (dr.err[0]) add("FAIL", "Direct read of the field I/O", "%s", dr.err);
    else for (int t = 0; t < MB_NTABLES; t++) {
        int bad = dr.n[t] - dr.ok[t] - dr.unknown[t];
        if (bad) add("FAIL", tname[t], "%d of %d differ: %s", bad, dr.n[t], dr.miss[t]);
        else if (dr.unknown[t]) add("WARN", tname[t], "%d match; %d not seen in the PLC's traffic yet", dr.ok[t], dr.unknown[t]);
        else add("PASS", tname[t], "all %d match what the Interceptor read from the PLC's traffic", dr.ok[t]);
    }
    unsigned long dexc = MB->exceptions - exc0, dbad = MB->bad_frames - bad0;
    if (dexc || dbad) add("WARN", "Modbus errors", "%lu exception replies, %lu bad frames during the test", dexc, dbad);
    else add("PASS", "Modbus errors", "none during the test (%lu exceptions, %lu bad frames since start)", MB->exceptions, MB->bad_frames);
    add(dpk ? "PASS" : "FAIL", "Hardwired taps reporting", dpk ? "%lu packets, %d digital + %d analog channels" :
        "no tap packets: is the tap board / simulator sending to the Interceptor?", dpk, TP->n, TP->na);
    for (int i = 0; i < NREL; i++) {
        char nm[48], pk[160] = "";
        snprintf(nm, sizeof nm, "Relay %s", COIL_CONTACT[i][1] + 2);
        char *u = strstr(nm, "_CON"); if (u) *u = 0;
        if (rel[i].n[1]) snprintf(pk, sizeof pk, "; pick-up %.0f ms avg (last %.0f, worst %.0f), drop-out %.0f ms avg",
                                  rel[i].mean[1], rel[i].last[1], rel[i].max[1], rel[i].mean[0]);
        if (!rel_n[i]) { add("SKIP", nm, "coil/contact taps not seen yet"); continue; }
        int c = 0, k = 0;
        tap_val(COIL_CONTACT[i][0], &c); tap_val(COIL_CONTACT[i][1], &k);
        if (rel_bad[i] * 10 >= rel_n[i] * 8)
            add("FAIL", nm, "contact %s while the coil is %s (welded or stuck contact)%s", k ? "CLOSED" : "OPEN", c ? "ON" : "OFF", pk);
        else if (rel[i].n[1] >= 3 && rel[i].last[1] > 2 * rel[i].mean[1] && rel[i].last[1] > rel[i].mean[1] + 10)
            add("WARN", nm, "contact follows the coil, but the last pick-up was slow (weak relay?)%s", pk);
        else add("PASS", nm, "contact follows the coil (now %s)%s", c ? "ON" : "OFF", pk);
    }
    for (int i = 0; i < N_OF(DUAL_CHANNEL); i++) {
        char nm[48];
        snprintf(nm, sizeof nm, "Safety pair %s / %s", DUAL_CHANNEL[i][0] + 2, DUAL_CHANNEL[i][1] + 2);
        if (!dual_n[i]) add("SKIP", nm, "channels not seen yet");
        else if (dual_bad[i] * 10 >= dual_n[i] * 8) add("FAIL", nm, "the two channels disagree");
        else add("PASS", nm, "both channels agree");
    }
    double w = fwd_worst_recent_ns() / 1000.0;
    /* The PLC polls every few tens of ms; a few ms of added delay is invisible to it. */
    add(w < 5000 ? "PASS" : w < 20000 ? "WARN" : "FAIL", "Forwarding delay",
        "worst %.2f ms in the last 5 s (%llu chunks over 1 ms since start; the PLC polls every few tens of ms)", w / 1000.0, fwd_count_over_1ms());
    double drift = dr.mono_s > 0 ? (dr.hr_s - dr.mono_s) / dr.mono_s * 100.0 : 0;
    add(dr.mono_s > 0 && drift < 1 && drift > -1 ? "PASS" : "FAIL", "Clock",
        "%s measured %.4f s against the system clock's %.4f s (%.3f%%)", hr_source(), dr.hr_s, dr.mono_s, drift);
    {
        char p[260]; FILE *f;
        snprintf(p, sizeof p, "%s/.selftest_write", save_dir);
        int ok = (f = fopen(p, "w")) && fputs("ok", f) >= 0 && fclose(f) == 0 && (f = fopen(p, "r")) && fgetc(f) == 'o';
        if (f && ok) fclose(f);
        unlink(p);
        add(ok ? "PASS" : "FAIL", "Disk", ok ? "can write and read back %s" : "cannot write to %s", save_dir);
    }
    int tc = mapper_trusted_count();
    if (tc) add("PASS", "Taught map", "%d motions learned and trusted", tc);
    else add("WARN", "Taught map", "nothing learned yet: run Teach Mode");

    int fails = 0, warns = 0;
    for (int i = 0; i < nitems; i++) { if (!strcmp(items[i].status, "FAIL")) fails++; if (!strcmp(items[i].status, "WARN")) warns++; }
    snprintf(st_overall, sizeof st_overall, "%s", fails ? "FAIL" : warns ? "WARN" : "PASS");
    static char txt[16384];
    size_t l = snprintf(txt, sizeof txt, "Interceptor self-test %s: %s (%d checks, %d failed, %d warnings)\n\n",
                        st_when, st_overall, nitems, fails, warns);
    for (int i = 0; i < nitems && l < sizeof txt; i++)
        l += snprintf(txt + l, sizeof txt - l, "%-5s %-36s %s\n", items[i].status, items[i].name, items[i].detail);
    save_text("selftest", txt, st_file, sizeof st_file);
    st = ST_DONE;
    char failed[160] = "";
    size_t fl = 0;
    for (int i = 0; i < nitems; i++)
        if (!strcmp(items[i].status, "FAIL") && fl < sizeof failed - 1)
            fl += snprintf(failed + fl, sizeof failed - fl, "%s%s", fl ? ", " : "", items[i].name);
    report_selftest(st_overall, failed);
    snprintf(msg, n, "self-test (%s) %s: %d checks, %d failed, %d warnings (%s)", st_how, st_overall, nitems, fails, warns, st_file);
}

/* ------------------------------------------------------------------ */
/* Input walk test                                                    */
#define WALK_MAX 64
struct wp { char name[24]; int tap; int start_v, v, stage, prev_stage; uint64_t t_stage; };
static struct wp wpt[WALK_MAX];
static int nwp;
static int walk_active, walk_paused;
static char walk_reason[120], walk_when[32], walk_file[260], walk_result[200];
static uint64_t walk_t0, ctrl_on_since, ctrl_off_at;
static int ctrl_on;
struct wpair { int a, b; uint64_t t_edge; int edge_from, edge_v, waiting; double worst_ms; int changes, failed; };
static struct wpair wpairs[8];
static int nwpairs;
#define PAIR_MAX_MS 250.0
#define WALK_MAX_S  3600

static int in_list(const char *n, const char *const *l, int k) { for (int i = 0; i < k; i++) if (!strcmp(n, l[i])) return 1; return 0; }
static int find_wp(const char *n) { for (int i = 0; i < nwp; i++) if (!strcmp(wpt[i].name, n)) return i; return -1; }

static int output_power_on(int *known)
{
    int k1, k2;
    *known = tap_val("T_SR1_K1", &k1) && tap_val("T_SR1_K2", &k2);
    return *known && k1 && k2;
}

static int plc_reading(void) { return ctrl_on && now_ns() - ctrl_on_since >= (uint64_t)PLC_BOOT_MS * 1000000ULL; }

static void walk_start(char *msg, size_t n)
{
    int known;
    if (walk_active) { snprintf(msg, n, "walk test already running"); return; }
    if (output_power_on(&known)) {
        snprintf(walk_reason, sizeof walk_reason, "Can't start: the outputs have power. Open the guard door first (safety relay must be off).");
        snprintf(msg, n, "walk test refused: output power is ON. Open the guard door (or don't reset the safety relay) first"); return;
    }
    if (!known) { snprintf(walk_reason, sizeof walk_reason, "Can't start: the safety relay taps aren't reporting yet."); snprintf(msg, n, "walk test refused: can't see the safety relay taps yet"); return; }
    nwp = 0;
    for (int i = 0; i < N_OF(DI_NAMES) && nwp < WALK_MAX; i++) {
        if (in_list(DI_NAMES[i], WALK_SKIP, N_OF(WALK_SKIP))) continue;
        struct wp *p = &wpt[nwp++];
        memset(p, 0, sizeof *p);
        snprintf(p->name, sizeof p->name, "%s", DI_NAMES[i]);
        p->v = p->start_v = MB->known[MB_DI][i] ? MB->value[MB_DI][i] : -1;
    }
    for (int i = 0; i < N_OF(WALK_TAPS) && nwp < WALK_MAX; i++) {
        struct wp *p = &wpt[nwp++];
        memset(p, 0, sizeof *p);
        snprintf(p->name, sizeof p->name, "%s", WALK_TAPS[i]);
        p->tap = 1;
        if (!tap_val(p->name, &p->v)) p->v = -1;
        p->start_v = p->v;
    }
    nwpairs = 0;
    for (int i = 0; i < N_OF(DUAL_CHANNEL) && nwpairs < 8; i++) {
        int a = find_wp(DUAL_CHANNEL[i][0]), b = find_wp(DUAL_CHANNEL[i][1]);
        if (a < 0 || b < 0) continue;
        memset(&wpairs[nwpairs], 0, sizeof wpairs[0]);
        wpairs[nwpairs].a = a; wpairs[nwpairs].b = b;
        nwpairs++;
    }
    int cp = 0;
    ctrl_on = tap_val(CTRL_POWER_TAP, &cp) && cp;
    walk_t0 = now_ns();
    ctrl_on_since = ctrl_on ? walk_t0 - (uint64_t)PLC_BOOT_MS * 1000000ULL : 0;
    ctrl_off_at = 0;
    walk_active = 1; walk_paused = 0; walk_result[0] = walk_file[0] = 0;
    stamp(walk_when, sizeof walk_when, "%Y-%m-%d %H:%M:%S");
    snprintf(msg, n, "walk test started: %d inputs to check", nwp);
}

static void walk_step(struct wp *p, int v, uint64_t t)
{
    if (p->start_v < 0) { p->start_v = p->v = v; return; }     /* first value seen */
    p->v = v;
    int next = p->stage == 0 && v != p->start_v ? 1 : p->stage == 1 && v == p->start_v ? 2 : p->stage;
    if (next != p->stage) { p->prev_stage = p->stage; p->stage = next; p->t_stage = t; }
}

static void walk_event(const struct event *e)
{
    if (!walk_active || e->old_v < 0) return;
    if (e->src == EV_TAP && !strcmp(e->name, CTRL_POWER_TAP)) {
        ctrl_on = e->new_v;
        if (ctrl_on) ctrl_on_since = e->t_ns;
        else {
            ctrl_off_at = e->t_ns;
            /* Inputs the PLC "saw" change in the last 300 ms were the power going, not a person. */
            for (int i = 0; i < nwp; i++)
                if (!wpt[i].tap && wpt[i].stage != wpt[i].prev_stage && e->t_ns - wpt[i].t_stage < 300000000ULL) {
                    wpt[i].stage = wpt[i].prev_stage;
                }
        }
    }
    if (walk_paused) return;
    if (e->src != EV_IN && e->src != EV_TAP) return;
    int i = find_wp(e->name);
    if (i < 0) return;
    if (!wpt[i].tap && !plc_reading()) return;               /* PLC unpowered/booting: not a real change */
    walk_step(&wpt[i], e->new_v, e->t_ns);
    for (int k = 0; k < nwpairs; k++) {                       /* both safety channels must change together */
        struct wpair *pr = &wpairs[k];
        if (i != pr->a && i != pr->b) continue;
        int other = i == pr->a ? pr->b : pr->a;
        if (pr->waiting && pr->edge_from == other && e->new_v == pr->edge_v) {
            double ms = (e->t_ns - pr->t_edge) / 1e6;
            if (ms > pr->worst_ms) pr->worst_ms = ms;
            if (ms > PAIR_MAX_MS) pr->failed++;
            pr->waiting = 0; pr->changes++;
        } else { pr->waiting = 1; pr->edge_from = i; pr->edge_v = e->new_v; pr->t_edge = e->t_ns; }
    }
}

static void walk_finish(const char *why, char *msg, size_t n)
{
    int ok = 0, half = 0, untested = 0;
    static char txt[16384];
    size_t l = 0;
    for (int i = 0; i < nwp; i++) { if (wpt[i].stage == 2) ok++; else if (wpt[i].stage == 1) half++; else untested++; }
    int pfail = 0;
    for (int k = 0; k < nwpairs; k++) if (wpairs[k].failed || (wpairs[k].waiting && wpairs[k].changes == 0 && wpt[wpairs[k].a].stage + wpt[wpairs[k].b].stage)) pfail++;
    snprintf(walk_result, sizeof walk_result, "%s: %d of %d inputs OK, %d changed but never came back, %d not seen to change, %d safety pair problem(s)",
             untested || half || pfail ? "INCOMPLETE" : "PASS", ok, nwp, half, untested, pfail);
    l += snprintf(txt + l, sizeof txt - l, "Interceptor input walk test %s (%s)\n%s\n\n", walk_when, why, walk_result);
    for (int i = 0; i < nwp && l < sizeof txt; i++) {
        const char *lb = teach_label(wpt[i].name);
        l += snprintf(txt + l, sizeof txt - l, "%-14s %-18s %s\n", wpt[i].stage == 2 ? "OK" : wpt[i].stage == 1 ? "CHANGED ONCE" : "NOT SEEN",
                      wpt[i].name, lb ? lb : "");
    }
    for (int k = 0; k < nwpairs && l < sizeof txt; k++)
        l += snprintf(txt + l, sizeof txt - l, "pair %s / %s: %d changes together, worst lag %.0f ms%s\n",
                      wpt[wpairs[k].a].name, wpt[wpairs[k].b].name, wpairs[k].changes, wpairs[k].worst_ms,
                      wpairs[k].failed ? " - TOO SLOW" : "");
    save_text("walk", txt, walk_file, sizeof walk_file);
    walk_active = 0;
    walk_reason[0] = 0;
    snprintf(msg, n, "walk test %s (%s)", walk_result, walk_file);
}

/* ------------------------------------------------------------------ */
void checks_init(struct mb_state *mb, struct tap_state *taps, const char *host, int port, const char *dir)
{
    MB = mb; TP = taps;
    snprintf(field_host, sizeof field_host, "%s", host);
    field_port = port;
    snprintf(save_dir, sizeof save_dir, "%s", dir);
}

void checks_command(const char *cmd, char *msg, size_t n)
{
    if (!strcmp(cmd, "selftest")) { snprintf(st_how, sizeof st_how, "by hand"); selftest_start(msg, n); }
    else if (!strcmp(cmd, "walk start")) walk_start(msg, n);
    else if (!strcmp(cmd, "walk stop")) { if (walk_active) walk_finish("stopped by the technician", msg, n); else snprintf(msg, n, "no walk test running"); }
    else snprintf(msg, n, "unknown check: %s", cmd);
}

void checks_on_event(const struct event *e)
{
    relay_event(e);
    walk_event(e);
}

int checks_tick(char *msg, size_t n)
{
    static uint64_t last_sample;
    uint64_t t = now_ns();
    if (st != ST_RUNNING && !walk_active && t >= next_auto_ns) {      /* automatic self-test */
        if (!next_auto_ns || !MB->frames_rsp) next_auto_ns = t + (uint64_t)AUTO_FIRST_S * 1000000000ULL;
        else {
            next_auto_ns = t + (uint64_t)AUTO_EVERY_S * 1000000000ULL;
            snprintf(st_how, sizeof st_how, "automatic");
            char m[80];
            selftest_start(m, sizeof m);
        }
    }
    if (st == ST_RUNNING) {
        if (t - last_sample >= 100000000ULL) { last_sample = t; selftest_sample(); }
        if (thread_done) { selftest_finish(msg, n); return 1; }
    }
    if (walk_active) {
        int known, on = output_power_on(&known);
        if (on && !walk_paused) { walk_paused = 1; snprintf(walk_reason, sizeof walk_reason, "output power came ON (safety relay reset): open the guard door to continue"); }
        else if (!on && walk_paused) { walk_paused = 0; walk_reason[0] = 0; }
        if (!walk_paused) {
            if (!ctrl_on) snprintf(walk_reason, sizeof walk_reason, "control power off: only the hardwired safety channels can be checked now");
            else if (!plc_reading()) snprintf(walk_reason, sizeof walk_reason, "PLC starting up...");
            else walk_reason[0] = 0;
        }
        if (t - walk_t0 > (uint64_t)WALK_MAX_S * 1000000000ULL) { walk_finish("ended after 60 minutes", msg, n); return 1; }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
static void jstr(char *o, size_t *l, size_t max, const char *s)
{
    if (*l < max) o[(*l)++] = '"';
    for (; *s && *l < max - 2; s++) {
        if (*s == '"' || *s == '\\') o[(*l)++] = '\\';
        o[(*l)++] = (*s == '\n' || *s == '\t') ? ' ' : *s;
    }
    if (*l < max) o[(*l)++] = '"';
}
#define P(...) do { if (l < max) l += snprintf(out + l, max - l, __VA_ARGS__); if (l > max) l = max; } while (0)

size_t checks_json(char *out, size_t max)
{
    size_t l = 0;
    P("{\"selftest\":{\"how\":\"%s\",\"state\":\"%s\",\"when\":", st_how, st == ST_IDLE ? "never" : st == ST_RUNNING ? "running" : "done");
    jstr(out, &l, max, st_when); P(",\"overall\":"); jstr(out, &l, max, st_overall);
    P(",\"file\":"); jstr(out, &l, max, st_file); P(",\"items\":[");
    for (int i = 0; st == ST_DONE && i < nitems; i++) {
        P("%s{\"name\":", i ? "," : ""); jstr(out, &l, max, items[i].name);
        P(",\"status\":\"%s\",\"detail\":", items[i].status); jstr(out, &l, max, items[i].detail); P("}");
    }
    P("]},\"walk\":{\"active\":%d,\"paused\":%d,\"note\":", walk_active, walk_paused);
    jstr(out, &l, max, walk_reason); P(",\"when\":"); jstr(out, &l, max, walk_when);
    P(",\"result\":"); jstr(out, &l, max, walk_result); P(",\"file\":"); jstr(out, &l, max, walk_file);
    int ok = 0;
    for (int i = 0; i < nwp; i++) if (wpt[i].stage == 2) ok++;
    P(",\"ok\":%d,\"total\":%d,\"points\":[", ok, nwp);
    for (int i = 0; i < nwp; i++) {
        const char *lb = teach_label(wpt[i].name);
        P("%s{\"name\":\"%s\",\"label\":", i ? "," : "", wpt[i].name); jstr(out, &l, max, lb ? lb : "");
        P(",\"tap\":%d,\"value\":%d,\"stage\":%d}", wpt[i].tap, wpt[i].v, wpt[i].stage);
    }
    P("],\"pairs\":[");
    for (int k = 0; k < nwpairs; k++)
        P("%s{\"a\":\"%s\",\"b\":\"%s\",\"changes\":%d,\"worst_ms\":%.0f,\"failed\":%d}", k ? "," : "",
          wpt[wpairs[k].a].name, wpt[wpairs[k].b].name, wpairs[k].changes, wpairs[k].worst_ms, wpairs[k].failed);
    P("]}}\n");
    return l;
}

/* Relay health for the shift handover: pick-up times, slowing ones flagged. */
size_t checks_relay_json(char *out, size_t max)
{
    size_t l = 0;
    P("[");
    for (int i = 0; i < NREL; i++) {
        char nm[24];
        snprintf(nm, sizeof nm, "%s", COIL_CONTACT[i][1] + 2);
        char *u = strstr(nm, "_CON"); if (u) *u = 0;
        int slow = rel[i].n[1] >= 3 && rel[i].last[1] > 1.5 * rel[i].mean[1] && rel[i].last[1] > rel[i].mean[1] + 5;
        P("%s{\"relay\":\"%s\",\"n\":%lu,\"avg_ms\":%.1f,\"last_ms\":%.1f,\"worst_ms\":%.1f,\"slow\":%d}",
          i ? "," : "", nm, rel[i].n[1], rel[i].mean[1], rel[i].last[1], rel[i].max[1], slow);
    }
    P("]");
    return l;
}
