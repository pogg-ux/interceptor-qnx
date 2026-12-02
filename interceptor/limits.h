/*
 * Human-set acceptable ranges ("the builder's range"). Separate from what
 * Teach Mode learned: the machine builder or plant engineering states what
 * is acceptable, and going outside it raises a SPEC alert.
 *
 * Kept on the QNX disk in a plain text file the builder can ship with the
 * machine (one line each, "-" = no limit on that side):
 *     chain:Y_CLAMP_CLOSE:1:LS_CLAMP_CLOSED:1  300  500  OEM spec 0.4 s +/- 0.1, manual 4.2
 *     metric:press_peak_psi                    1500 1800 Pump curve, data sheet rev C
 * Also editable on the technician page (login required).
 */
#ifndef LIMITS_H
#define LIMITS_H
#include <stddef.h>

void limits_init(const char *path);
int  limits_load(void);                 /* number of limits read */
/* 1 if a limit exists; min/max are NAN when that side is open. */
int  limits_get(const char *key, double *min, double *max, const char **note);
/* "limit <key> <min|-> <max|-> [note]" or "unlimit <key>"; saves the file. */
int  limits_command(const char *line, char *msg, size_t msglen);
const char *limits_path(void);
#endif
