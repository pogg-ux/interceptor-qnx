/*
 * Interceptor v7 - for QNX 8.0.
 *
 * 1. Passthrough: the PLC connects here (default :5020). The Interceptor
 *    opens its own connection to the field side (default 192.168.122.1:5021)
 *    and copies bytes both ways, unchanged. It never creates, changes or
 *    drops traffic.
 * 2. Copy side: AFTER each chunk is forwarded, a copy goes to the Modbus
 *    parser, which keeps a live table of every PLC input and output.
 * 3. Taps: hardwired signals the PLC can't see (relay coils/contacts, both
 *    safety channels, owner-added sensors) arrive on UDP :6000.
 * 4. Timeline: every change from 2 and 3 goes into ONE event queue, stamped
 *    with ClockCycles() the moment the Interceptor sees it.
 *
 * 5. Resource manager (QNX): the views are files any tool can read:
 *      cat /dev/interceptor/live | events | status | map | map.json   (root)
 * 6. Mapper: learns output -> result -> time chains from normal running.
 * 7. Rules: timing drift, coil/contact mismatch, safety channel discrepancy,
 *    slow safety response, broken chain -> alerts (/dev/interceptor/alerts).
 * 8. Teach Mode: start / label / finish; taught map saved and reloaded.
 * 9. Analog/count rules (F5-F7, F10, F16, F18), black box freeze on every
 *    alert, usage meters kept on disk (/dev/interceptor/meters).
 * 10. Read-only web dashboard on :8081 (GET only) with desktop alerts.
 *
 * Outputs (on QNX):
 *   stdout                     every event as it happens
 *   /dev/interceptor/...         live table, event timeline, status
 *   /tmp/interceptor_live      copy of the live table, 4x per second
 *   /tmp/interceptor_events    copy of the timeline, 4x per second
 *
 * Build (in WSL):  bash deploy.sh
 * Run (on QNX):    ./interceptor [listen_port] [field_host] [field_port] [tap_port] [cmd_port] [web_port]
 */
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include <poll.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>

#include "modbus.h"
#include "io_map.h"
#include "events.h"
#include "taps.h"
#include "hrclock.h"
#include "views.h"
#include "mapper.h"
#include "rules.h"
#include "teach.h"
#include "analog.h"
#include "meters.h"
#include "blackbox.h"
#include "points.h"
#include "httpd.h"
#include "prio.h"
#include "slog.h"
#include "auth.h"
#include "limits.h"
#include "report.h"
#include "checks.h"

#define MAX_PAIRS 8
#define BUF_SIZE  4096
/* Output files go in /tmp; if /tmp isn't writable, the current folder. */
static char LIVE_PATH[256] = "/tmp/interceptor_live";
static char EVENTS_PATH[256] = "/tmp/interceptor_events";
static char STATUS_PATH[256] = "/tmp/interceptor_status";
static char MAP_PATH[256] = "/tmp/interceptor_map";
static char MAPJSON_PATH[256] = "/tmp/interceptor_map.json";
static char ALERTS_PATH[256] = "/tmp/interceptor_alerts";
static char ALERTS_TMP[264];
static char TEACH_PATH[256] = "/tmp/interceptor_teach";
static char TEACH_TMP[264];
/* Taught map: kept on the persistent disk so it survives a power cycle. */
#define TEACH_SAVE_QNX   "/data/home/qnxuser/interceptor_map.json"
#define TEACH_SAVE_OTHER "./interceptor_map_taught.json"
#define METERS_SAVE_QNX  "/data/home/qnxuser/interceptor_meters.txt"
#define METERS_SAVE_OTHER "./interceptor_meters.txt"
#define BLACKBOX_QNX     "/data/home/qnxuser/blackbox"
#define BLACKBOX_OTHER   "./blackbox"
static char METERS_PATH[256] = "/tmp/interceptor_meters";
static char METERS_TMP[264];
static char LIVE_TMP[264], EVENTS_TMP[264], STATUS_TMP[264], MAP_TMP[264], MAPJSON_TMP[264];

static void pick_output_dir(void)
{
    if (access("/tmp", W_OK) != 0) {
        snprintf(LIVE_PATH, sizeof LIVE_PATH, "./interceptor_live");
        snprintf(EVENTS_PATH, sizeof EVENTS_PATH, "./interceptor_events");
        snprintf(STATUS_PATH, sizeof STATUS_PATH, "./interceptor_status");
        snprintf(MAP_PATH, sizeof MAP_PATH, "./interceptor_map");
        snprintf(MAPJSON_PATH, sizeof MAPJSON_PATH, "./interceptor_map.json");
        snprintf(ALERTS_PATH, sizeof ALERTS_PATH, "./interceptor_alerts");
    }
    snprintf(ALERTS_TMP, sizeof ALERTS_TMP, "%s.tmp", ALERTS_PATH);
    snprintf(TEACH_TMP, sizeof TEACH_TMP, "%s.tmp", TEACH_PATH);
    if (access("/tmp", W_OK) != 0) snprintf(METERS_PATH, sizeof METERS_PATH, "./interceptor_meters_view");
    snprintf(METERS_TMP, sizeof METERS_TMP, "%s.tmp", METERS_PATH);
    snprintf(MAP_TMP, sizeof MAP_TMP, "%s.tmp", MAP_PATH);
    snprintf(MAPJSON_TMP, sizeof MAPJSON_TMP, "%s.tmp", MAPJSON_PATH);
    snprintf(STATUS_TMP, sizeof STATUS_TMP, "%s.tmp", STATUS_PATH);
    snprintf(LIVE_TMP, sizeof LIVE_TMP, "%s.tmp", LIVE_PATH);
    snprintf(EVENTS_TMP, sizeof EVENTS_TMP, "%s.tmp", EVENTS_PATH);
}

struct pair {
    int plc;            /* socket to the PLC (Modbus master) */
    int field;          /* socket to the field side (Modbus slave) */
    unsigned long long to_field, to_plc;
};

static struct pair pairs[MAX_PAIRS];
static volatile sig_atomic_t running = 1;
static struct mb_state mb;
static struct tap_state taps;

static void on_signal(int s) { (void)s; running = 0; }

static void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void note(const char *fmt, ...)
{
    char msg[320];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    slog_info(msg);
    unsigned long long t = ev_since_start_ns();
    printf("%6llu.%06llu  -- %s\n", t / 1000000000ULL, (t % 1000000000ULL) / 1000, msg);
}

static const char *point_name(enum mb_table t, int i)
{
    static char tmp[16];
    switch (t) {
    case MB_DI:   if (i < N_OF(DI_NAMES))   return DI_NAMES[i];   break;
    case MB_COIL: if (i < N_OF(COIL_NAMES)) return COIL_NAMES[i]; break;
    case MB_IR:   if (i < N_OF(IR_NAMES))   return IR_NAMES[i];   break;
    case MB_HR:   if (i < N_OF(HR_NAMES))   return HR_NAMES[i];   break;
    default: break;
    }
    snprintf(tmp, sizeof tmp, "?%d", i);
    return tmp;
}

int point_digital(const char *name, int *v)
{
    for (int i = 0; i < N_OF(DI_NAMES); i++)
        if (!strcmp(DI_NAMES[i], name)) { if (!mb.known[MB_DI][i]) return 0; *v = mb.value[MB_DI][i]; return 1; }
    for (int i = 0; i < N_OF(COIL_NAMES); i++)
        if (!strcmp(COIL_NAMES[i], name)) { if (!mb.known[MB_COIL][i]) return 0; *v = mb.value[MB_COIL][i]; return 1; }
    return taps_digital(&taps, name, v);
}

int point_analog(const char *name, double *v)
{
    for (int i = 0; i < N_OF(IR_NAMES); i++)
        if (!strcmp(IR_NAMES[i], name)) { if (!mb.known[MB_IR][i]) return 0; *v = mb.value[MB_IR][i]; return 1; }
    for (int i = 0; i < N_OF(HR_NAMES); i++)
        if (!strcmp(HR_NAMES[i], name)) { if (!mb.known[MB_HR][i]) return 0; *v = mb.value[MB_HR][i]; return 1; }
    return taps_analog(&taps, name, v);
}

static void on_change(enum mb_table t, int i, int old_v, int new_v)
{
    enum ev_src src = t == MB_DI ? EV_IN : t == MB_COIL ? EV_OUT : EV_AO;
    ev_push(src, point_name(t, i), old_v, new_v);
}

/* Small string builder for the views. */
struct sbuf { char *p; size_t len, max; };
static void sb_printf(struct sbuf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void sb_printf(struct sbuf *b, const char *fmt, ...)
{
    if (b->len >= b->max) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b->p + b->len, b->max - b->len, fmt, ap);
    va_end(ap);
    if (n > 0) b->len += (size_t)n < b->max - b->len ? (size_t)n : b->max - b->len - 1;
}

static void save_file(const char *path, const char *tmp, const char *text, size_t len)
{
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fwrite(text, 1, len, f);
    fclose(f);
    rename(tmp, path);
}

static int links_open(void)
{
    int n = 0;
    for (int i = 0; i < MAX_PAIRS; i++) if (pairs[i].plc >= 0) n++;
    return n;
}

/* Forwarding time: data in -> data out, per chunk (the only delay the
 * Interceptor adds to the PLC's traffic). Copy-side parsing is after this. */
static uint64_t fwd_n, fwd_sum_ns, fwd_max_ns, fwd_max_recent_ns, fwd_last5_ns, fwd_over_1ms;
static uint64_t fwd_hist[6];   /* <10us, <50us, <100us, <500us, <1ms, >=1ms */

static void fwd_record(uint64_t ns)
{
    fwd_n++; fwd_sum_ns += ns;
    if (ns > fwd_max_ns) fwd_max_ns = ns;
    if (ns > fwd_max_recent_ns) fwd_max_recent_ns = ns;
    int b = ns < 10000 ? 0 : ns < 50000 ? 1 : ns < 100000 ? 2 : ns < 500000 ? 3 : ns < 1000000 ? 4 : 5;
    fwd_hist[b]++;
    if (ns >= 1000000) fwd_over_1ms++;
}

uint64_t fwd_worst_recent_ns(void) { return fwd_max_recent_ns > fwd_last5_ns ? fwd_max_recent_ns : fwd_last5_ns; }
unsigned long long fwd_count_over_1ms(void) { return fwd_over_1ms; }

static char vbuf[VIEW_MAX];
static struct event recent[300];
static char resmgr_msg[160];
static unsigned long links_opened;

static void build_views(void)
{
    struct sbuf b;
    unsigned long long up = ev_since_start_ns() / 1000000000ULL;

    /* ---- live ---- */
    b = (struct sbuf){ vbuf, 0, sizeof vbuf };
    sb_printf(&b, "Interceptor live   up %llus   events %llu   clock %s\n",
              up, (unsigned long long)ev_count(), hr_source());
    sb_printf(&b, "Modbus  %lu req / %lu rsp  exc %lu  bad %lu      Taps  %lu pkts  bad %lu\n",
              mb.frames_req, mb.frames_rsp, mb.exceptions, mb.bad_frames, taps.packets, taps.bad);
    static const char *title[] = { "INPUTS (PLC reads)", "OUTPUTS (PLC writes)", "ANALOG IN", "ANALOG OUT" };
    int counts[] = { N_OF(DI_NAMES), N_OF(COIL_NAMES), N_OF(IR_NAMES), N_OF(HR_NAMES) };
    for (int t = 0; t < 4; t++) {
        sb_printf(&b, "\n%s\n", title[t]);
        for (int i = 0; i < counts[t]; i++) {
            const char *nm = point_name((enum mb_table)t, i);
            const char *lb = teach_label(nm);
            if (!lb) lb = "";
            if (!mb.known[t][i])                 sb_printf(&b, "  %-20s   -     %s\n", nm, lb);
            else if (t == MB_DI || t == MB_COIL) sb_printf(&b, "  %-20s %s     %s\n", nm, mb.value[t][i] ? "ON" : " .", lb);
            else                                 sb_printf(&b, "  %-20s %6d %s\n", nm, mb.value[t][i], lb);
        }
    }
    sb_printf(&b, "\nHARDWIRED TAPS (PLC can't see these)\n");
    for (int i = 0; i < taps.n; i++)
        sb_printf(&b, "  %-20s %s     %s\n", taps.name[i], taps.value[i] ? "ON" : " .",
                  teach_label(taps.name[i]) ? teach_label(taps.name[i]) : "");
    sb_printf(&b, "\nTAPPED ANALOG\n");
    for (int i = 0; i < taps.na; i++)
        sb_printf(&b, "  %-20s %10.2f\n", taps.aname[i], taps.avalue[i]);
    views_set(VIEW_LIVE, b.p, b.len);
    save_file(LIVE_PATH, LIVE_TMP, b.p, b.len);

    /* ---- events ---- */
    b = (struct sbuf){ vbuf, 0, sizeof vbuf };
    sb_printf(&b, "Interceptor event timeline (newest last)   seconds since start, clock %s\n", hr_source());
    int n = ev_recent(recent, 300);
    char line[200];
    for (int i = 0; i < n; i++) { ev_format(&recent[i], line, sizeof line); sb_printf(&b, "%s\n", line); }
    views_set(VIEW_EVENTS, b.p, b.len);
    save_file(EVENTS_PATH, EVENTS_TMP, b.p, b.len);

    /* ---- status ---- */
    b = (struct sbuf){ vbuf, 0, sizeof vbuf };
    sb_printf(&b, "Interceptor v7 status\n");
    sb_printf(&b, "  mode            passthrough, read-and-log only (never drives an output)\n");
    sb_printf(&b, "  uptime          %llu s\n", up);
    sb_printf(&b, "  clock           %s\n", hr_source());
    sb_printf(&b, "  PLC links       %d open (%lu opened since start)\n", links_open(), links_opened);
    for (int i = 0; i < MAX_PAIRS; i++)
        if (pairs[i].plc >= 0)
            sb_printf(&b, "  link %d          PLC->field %llu bytes, field->PLC %llu bytes\n",
                      i, pairs[i].to_field, pairs[i].to_plc);
    if (fwd_n)
        sb_printf(&b, "  forwarding      avg %.1f us, max %.1f us (last 5 s: %.1f us), %llu chunks, %llu over 1 ms\n"
                      "                  <10us %llu  <50us %llu  <100us %llu  <500us %llu  <1ms %llu  >=1ms %llu\n",
                  (double)fwd_sum_ns / fwd_n / 1000.0, fwd_max_ns / 1000.0, fwd_max_recent_ns / 1000.0,
                  (unsigned long long)fwd_n, (unsigned long long)fwd_over_1ms,
                  (unsigned long long)fwd_hist[0], (unsigned long long)fwd_hist[1], (unsigned long long)fwd_hist[2],
                  (unsigned long long)fwd_hist[3], (unsigned long long)fwd_hist[4], (unsigned long long)fwd_hist[5]);
    sb_printf(&b, "  modbus frames   %lu requests, %lu replies, %lu exceptions, %lu bad\n",
              mb.frames_req, mb.frames_rsp, mb.exceptions, mb.bad_frames);
    sb_printf(&b, "  taps            %lu packets (%lu digital, %lu analog frames), %d digital + %d analog channels, %lu bad\n",
              taps.packets, taps.digital_msgs, taps.analog_frames, taps.n, taps.na, taps.bad);
    sb_printf(&b, "  events          %llu total\n", (unsigned long long)ev_count());
    sb_printf(&b, "  alerts          %lu\n", rules_alert_count());
    sb_printf(&b, "  teach mode      %s   (map: %s)\n", teach_active() ? "LEARNING" : "off", teach_save_path());
    sb_printf(&b, "  black box       %lu freezes, last %s\n", blackbox_count(), blackbox_last());
    sb_printf(&b, "  reports         to Jira every %s (monthly always); outbox %lu in %s/outbox\n",
              report_every(), report_outbox_seq(), report_dir());
    if (n > 0) { ev_format(&recent[n - 1], line, sizeof line); sb_printf(&b, "  last event      %s\n", line); }
    sb_printf(&b, "  /dev            %s\n", resmgr_msg);
    views_set(VIEW_STATUS, b.p, b.len);
    save_file(STATUS_PATH, STATUS_TMP, b.p, b.len);

    /* ---- map ---- */
    size_t ml = mapper_format(vbuf, sizeof vbuf);
    views_set(VIEW_MAP, vbuf, ml);
    save_file(MAP_PATH, MAP_TMP, vbuf, ml);
    ml = mapper_json(vbuf, sizeof vbuf);
    views_set(VIEW_MAPJSON, vbuf, ml);
    save_file(MAPJSON_PATH, MAPJSON_TMP, vbuf, ml);

    /* ---- alerts ---- */
    ml = rules_format(vbuf, sizeof vbuf);
    views_set(VIEW_ALERTS, vbuf, ml);
    save_file(ALERTS_PATH, ALERTS_TMP, vbuf, ml);

    /* ---- meters ---- */
    ml = meters_format(vbuf, sizeof vbuf);
    views_set(VIEW_METERS, vbuf, ml);
    save_file(METERS_PATH, METERS_TMP, vbuf, ml);

    /* ---- expected vs actual ---- */
    {
        int first = 1;
        size_t el = 0;
        el += (size_t)snprintf(vbuf, sizeof vbuf, "{\"rows\":[");
        el += rules_expect_json(vbuf + el, sizeof vbuf - el, &first);
        el += analog_expect_json(vbuf + el, sizeof vbuf - el, &first);
        if (el < sizeof vbuf - 4) el += (size_t)snprintf(vbuf + el, sizeof vbuf - el, "\n]}\n");
        views_set(VIEW_EXPECT, vbuf, el);
    }

    /* ---- technician checks ---- */
    ml = checks_json(vbuf, sizeof vbuf);
    views_set(VIEW_CHECKS, vbuf, ml);

    /* ---- shift handover ---- */
    {
        size_t sl = (size_t)snprintf(vbuf, sizeof vbuf, "{\"shift\":");
        sl += report_shift_json(vbuf + sl, sizeof vbuf - sl);
        sl += (size_t)snprintf(vbuf + sl, sizeof vbuf - sl, ",\"relays\":");
        sl += checks_relay_json(vbuf + sl, sizeof vbuf - sl);
        sl += (size_t)snprintf(vbuf + sl, sizeof vbuf - sl, ",\"alerts_total\":%lu}\n", rules_alert_count());
        views_set(VIEW_SHIFT, vbuf, sl);
    }

    /* ---- teach ---- */
    ml = teach_format(vbuf, sizeof vbuf);
    views_set(VIEW_TEACH, vbuf, ml);
    save_file(TEACH_PATH, TEACH_TMP, vbuf, ml);
}

static void set_nodelay(int fd)
{
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
}

static int connect_field(const char *host, int port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    if (inet_pton(AF_INET, host, &a.sin_addr) != 1) { close(fd); return -1; }
    if (connect(fd, (struct sockaddr *)&a, sizeof a) < 0) { close(fd); return -1; }
    set_nodelay(fd);
    return fd;
}

static int write_all(int fd, const char *buf, ssize_t n)
{
    while (n > 0) {
        ssize_t w = write(fd, buf, n);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        buf += w; n -= w;
    }
    return 0;
}

static void close_pair(int i, const char *why)
{
    note("link %d closed (%s): PLC->field %llu bytes, field->PLC %llu bytes",
         i, why, pairs[i].to_field, pairs[i].to_plc);
    close(pairs[i].plc);
    close(pairs[i].field);
    pairs[i].plc = pairs[i].field = -1;
    int any = 0;
    for (int k = 0; k < MAX_PAIRS; k++) if (pairs[k].plc >= 0) any = 1;
    if (!any) mapper_set_paused(PAUSE_NO_PLC, 1);     /* outputs frozen: not a chain break */
}

static int open_listen(int port)
{
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(ls, (struct sockaddr *)&a, sizeof a) < 0 || listen(ls, 4) < 0) return -1;
    return ls;
}

static int open_udp(int port)
{
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(s, (struct sockaddr *)&a, sizeof a) < 0) return -1;
    return s;
}

#define WEBPASS_QNX   "/data/home/qnxuser/interceptor_webpass"
#define LIMITS_QNX    "/data/home/qnxuser/interceptor_limits.conf"
#define LIMITS_OTHER  "./interceptor_limits.conf"
#define REPORTS_QNX   "/data/home/qnxuser/reports"
#define REPORTS_OTHER "./reports"
#define WEBPASS_OTHER "./interceptor_webpass"

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "--set-password"))
        return auth_set_password_interactive(access("/data/home/qnxuser", W_OK) == 0 ? WEBPASS_QNX : WEBPASS_OTHER);

    int listen_port = argc > 1 ? atoi(argv[1]) : 5020;
    const char *field_host = argc > 2 ? argv[2] : "192.168.122.1";
    int field_port = argc > 3 ? atoi(argv[3]) : 5021;
    int tap_port = argc > 4 ? atoi(argv[4]) : 6000;
    int cmd_port = argc > 5 ? atoi(argv[5]) : 6002;
    int web_port = argc > 6 ? atoi(argv[6]) : 8081;

    int slog_ok = slog_init() == 0;
    /* Passthrough first: highest real-time priority in this process. */
    int prio_ok = prio_set(PRIO_PASSTHROUGH) == 0;
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);
    setvbuf(stdout, NULL, _IOLBF, 0);
    for (int i = 0; i < MAX_PAIRS; i++) pairs[i].plc = pairs[i].field = -1;
    ev_init();
    pick_output_dir();
    mb_init(&mb, on_change);
    taps_init(&taps);
    mapper_init();
    rules_init();
    int on_qnx_disk = access("/data/home/qnxuser", W_OK) == 0;
    teach_init(on_qnx_disk ? TEACH_SAVE_QNX : TEACH_SAVE_OTHER);
    analog_init();
    taps_on_analog_frame(analog_on_frame);
    meters_init(on_qnx_disk ? METERS_SAVE_QNX : METERS_SAVE_OTHER);
    meters_load();
    blackbox_init(on_qnx_disk ? BLACKBOX_QNX : BLACKBOX_OTHER);
    limits_init(on_qnx_disk ? LIMITS_QNX : LIMITS_OTHER);
    report_init(on_qnx_disk ? REPORTS_QNX : REPORTS_OTHER);
    checks_init(&mb, &taps, field_host, field_port, on_qnx_disk ? "/data/home/qnxuser" : ".");
    int nlim = limits_load();

    int ls = open_listen(listen_port);
    if (ls < 0) { perror("listen"); return 1; }
    int us = open_udp(tap_port);
    if (us < 0) { perror("tap port"); return 1; }
    int cs = open_udp(cmd_port);      /* Teach Mode commands only; can't drive anything */
    if (cs < 0) { perror("command port"); return 1; }

    note("Interceptor v7 up. PLC side :%d -> field %s:%d. Taps on UDP :%d. Clock %s",
         listen_port, field_host, field_port, tap_port, hr_source());
    resmgr_start(resmgr_msg, sizeof resmgr_msg);
    note("/dev: %s", resmgr_msg);
    note("system log: %s", slog_ok ? "slogger2 buffer set 'interceptor' (slog2info -b interceptor)" : "not available");
    note("priorities: passthrough %d, resmgr %d, black box %d, web %d (SCHED_RR)%s",
         PRIO_PASSTHROUGH, PRIO_RESMGR, PRIO_BLACKBOX, PRIO_WEB, prio_ok ? "" : " - could not set (run as root)");
    note("Also written to %s and %s", LIVE_PATH, EVENTS_PATH);
    note("builder's ranges: %d loaded from %s", nlim, limits_path());
    {
        time_t t = time(NULL); struct tm tm; char tz[64];
        localtime_r(&t, &tm);
        strftime(tz, sizeof tz, "%Y-%m-%d %H:%M %Z", &tm);
        note("reports: daily files in %s (local time now %s)", report_dir(), tz);
    }
    int loaded = teach_load();
    if (loaded >= 0) note("Taught map loaded: %d motion baselines from %s", loaded, teach_save_path());
    else note("No taught map yet (%s): baselines will come from the first cycles", teach_save_path());
    note("Teach commands: echo start > /dev/interceptor/teach, or UDP :%d", cmd_port);
    char web_msg[120], new_pw[32];
    if (auth_init(on_qnx_disk ? WEBPASS_QNX : WEBPASS_OTHER, new_pw, sizeof new_pw) != 0)
        note("technician login: could not set up the password file");
    httpd_start(web_port, web_msg, sizeof web_msg);
    note("%s", web_msg);
    if (new_pw[0]) {   /* shown once, on this console only (not in any log) */
        printf("\n  *** Technician web password (first start): %s ***\n"
               "  *** Change it any time: %s --set-password ***\n\n", new_pw, argv[0]);
        fflush(stdout);
    }

    long long last_live_ms = 0, last_recent_reset_ms = 0, last_report_ms = 0;
    char buf[BUF_SIZE + 1];

    while (running) {
        struct pollfd pf[3 + 2 * MAX_PAIRS];
        int map[3 + 2 * MAX_PAIRS];   /* -1 listen, -2 taps, -3 commands, else pair index */
        int n = 0;
        pf[n].fd = ls; pf[n].events = POLLIN; map[n++] = -1;
        pf[n].fd = us; pf[n].events = POLLIN; map[n++] = -2;
        pf[n].fd = cs; pf[n].events = POLLIN; map[n++] = -3;
        for (int i = 0; i < MAX_PAIRS; i++) {
            if (pairs[i].plc < 0) continue;
            pf[n].fd = pairs[i].plc;   pf[n].events = POLLIN; map[n++] = i;
            pf[n].fd = pairs[i].field; pf[n].events = POLLIN; map[n++] = i;
        }

        int r = poll(pf, n, 250);
        if (r < 0) { if (errno == EINTR) continue; perror("poll"); break; }

        for (int k = 0; k < n && r > 0; k++) {
            if (!pf[k].revents) continue;
            r--;
            if (map[k] == -3) {
                ssize_t got = recv(cs, buf, BUF_SIZE, 0);
                if (got > 0) { buf[got] = 0; views_push_cmd(buf); }
                continue;
            }
            if (map[k] == -2) {
                ssize_t got = recv(us, buf, BUF_SIZE, 0);
                if (got > 0) { buf[got] = 0; taps_feed(&taps, buf, (int)got); }
                continue;
            }
            if (map[k] == -1) {
                int c = accept(ls, NULL, NULL);
                if (c < 0) continue;
                set_nodelay(c);
                int slot = -1;
                for (int i = 0; i < MAX_PAIRS; i++) if (pairs[i].plc < 0) { slot = i; break; }
                int f = slot >= 0 ? connect_field(field_host, field_port) : -1;
                if (f < 0) {
                    note("PLC connected but field side %s:%d is not reachable; dropping", field_host, field_port);
                    close(c);
                    continue;
                }
                memset(&pairs[slot], 0, sizeof pairs[slot]);
                pairs[slot].plc = c;
                pairs[slot].field = f;
                mb_reset_streams(&mb);
                links_opened++;
                mapper_set_paused(PAUSE_NO_PLC, 0);
                note("link %d open: PLC <-> Interceptor <-> field", slot);
                continue;
            }
            int i = map[k];
            if (pairs[i].plc < 0) continue;
            int from_plc = (pf[k].fd == pairs[i].plc);
            int src = from_plc ? pairs[i].plc : pairs[i].field;
            int dst = from_plc ? pairs[i].field : pairs[i].plc;
            uint64_t t_in = hr_now_ns();
            ssize_t got = read(src, buf, BUF_SIZE);
            if (got <= 0) { close_pair(i, from_plc ? "PLC hung up" : "field hung up"); continue; }
            if (write_all(dst, buf, got) < 0) { close_pair(i, "write failed"); continue; }
            fwd_record(hr_now_ns() - t_in);
            /* Forwarded. Now read the copy. */
            if (from_plc) { pairs[i].to_field += got; mb_feed_request(&mb, (uint8_t *)buf, got); }
            else          { pairs[i].to_plc   += got; mb_feed_response(&mb, (uint8_t *)buf, got); }
        }

        long long now_ms = (long long)(ev_since_start_ns() / 1000000ULL);
        char cmd[128];
        while (views_pop_cmd(cmd, sizeof cmd)) {
            if (cmd[0] == '\x01' && !strncmp(cmd + 1, "report-every ", 13)) {
                note(report_set_every(cmd + 14) == 0 ? "reports to Jira: every %s (monthly always)" : "bad report setting: %s", cmd + 14);
                last_report_ms = 0;
            } else if (cmd[0] == '\x01' && !strncmp(cmd + 1, "check ", 6)) {
                char msg[300];
                checks_command(cmd + 7, msg, sizeof msg);
                note("%s", msg);
            } else if (cmd[0] == '\x01') {            /* from the logged-in technician page */
                char msg[120];
                limits_command(cmd + 1, msg, sizeof msg);
                note("%s", msg);
            } else if (!strncmp(cmd, "limit", 5) || !strncmp(cmd, "unlimit", 7)) {
                note("ranges can only be changed on the technician page (login) or in %s", limits_path());
            } else {
                note("teach command: %s", cmd);
                teach_command(cmd);
            }
        }
        mapper_tick(ev_since_start_ns());
        rules_tick(ev_since_start_ns());
        meters_tick(ev_since_start_ns());
        report_tick();
        {
            char cmsg[300];
            if (checks_tick(cmsg, sizeof cmsg)) note("%s", cmsg);
        }
        if (now_ms - last_report_ms >= 60000 || last_report_ms == 0) {   /* reports: once a minute */
            static char rb[VIEW_MAX];
            last_report_ms = now_ms;
            views_set(VIEW_REPORT_DAY, rb, report_build("day", rb, sizeof rb));
            views_set(VIEW_REPORT_WEEK, rb, report_build("week", rb, sizeof rb));
            views_set(VIEW_REPORT_MONTH, rb, report_build("month", rb, sizeof rb));
        }
        if (now_ms - last_live_ms >= 250) { last_live_ms = now_ms; build_views(); }
        if (now_ms - last_recent_reset_ms >= 5000) { last_recent_reset_ms = now_ms; fwd_last5_ns = fwd_max_recent_ns; fwd_max_recent_ns = 0; }
    }

    for (int i = 0; i < MAX_PAIRS; i++) if (pairs[i].plc >= 0) close_pair(i, "shutdown");
    close(ls);
    close(us);
    close(cs);
    meters_save();
    report_save();
    build_views();
    note("Interceptor stopped");
    return 0;
}
