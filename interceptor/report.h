/*
 * Machine reports: daily / weekly / monthly.
 * All day, the Interceptor keeps for every motion and measurement the count,
 * average, min and max; every warning and fault; and the usage added that day.
 * One small file per day on the QNX disk (reports/day_YYYYMMDD.txt), saved
 * every minute. A report for a period adds the days up. Days follow local
 * time (set TZ for the Interceptor; the launcher does).
 */
#ifndef REPORT_H
#define REPORT_H
#include <stddef.h>
#include <stdint.h>

void report_init(const char *dir);
/* One sample of a row. expected/lo/hi/spec_* may be NAN. */
void report_row(const char *key, const char *label, const char *unit, double value,
                double expected, double lo, double hi, double spec_min, double spec_max);
void report_alert(const char *code, const char *severity);
/* Call often from the main loop: day rollover + save once a minute. */
void report_tick(void);
void report_save(void);
/* Build a report (JSON) for "day", "week" or "month", ending today.
 * Reads only the saved day files, so it is safe from another thread. */
size_t report_build(const char *period, char *out, size_t max);
const char *report_dir(void);
/* Owner setting: how often finished reports go to Jira ("day", "week",
 * "month"). A monthly report is always produced, whatever the setting. */
const char *report_every(void);
int report_set_every(const char *v);
/* Finished reports waiting for the uplink: reports/outbox/NNNNNN_period.json */
unsigned long report_outbox_seq(void);
/* Self-test result for today's report and the shift handover. */
void report_selftest(const char *overall, const char *failed_names);
/* Shift handover: {"now":{...},"last":{...}|null}. Shift hours in settings.conf. */
size_t report_shift_json(char *out, size_t max);
#endif
