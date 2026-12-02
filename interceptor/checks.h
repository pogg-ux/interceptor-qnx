/*
 * Technician checks (logged-in web page only). Neither check drives anything.
 *
 * 1. Self-test: "is the Interceptor reading this machine right?"
 *    - reads the field I/O directly (its own read-only Modbus requests) and
 *      compares every input, output and analog value with what it parsed
 *      from the PLC's traffic,
 *    - relay contacts follow their coils, both safety channels agree,
 *    - traffic flowing, no Modbus errors, forwarding delay, clock, disk,
 *      taught map, and each relay's pick-up time (a slowing relay is a weak one).
 * 2. Input walk test: with output power off (safety relay open), the
 *    technician actuates each sensor, switch and safety channel by hand.
 *    Each one ticks when it is seen to change and change back; paired safety
 *    channels must change together. Anything left unticked is a dead input
 *    or a wiring fault.
 */
#ifndef CHECKS_H
#define CHECKS_H
#include <stddef.h>
#include <stdint.h>
#include "modbus.h"
#include "taps.h"
#include "events.h"

void checks_init(struct mb_state *mb, struct tap_state *taps, const char *field_host, int field_port,
                 const char *save_dir);
/* "selftest", "walk start", "walk stop"; msg gets a one-line answer. */
void checks_command(const char *cmd, char *msg, size_t n);
/* Call from the main loop; returns 1 when a check just finished (msg filled). */
int checks_tick(char *msg, size_t n);
void checks_on_event(const struct event *e);
/* JSON for the web page: { "selftest": {...}, "walk": {...} } */
size_t checks_json(char *out, size_t max);
/* Relay pick-up times (JSON array) for the shift handover. */
size_t checks_relay_json(char *out, size_t max);

/* Provided by the main program: forwarding delay figures. */
uint64_t fwd_worst_recent_ns(void);
unsigned long long fwd_count_over_1ms(void);

#endif
