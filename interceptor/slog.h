/*
 * QNX system log (slogger2). Alerts and key events also go to the system
 * log, so a QNX engineer sees them with the standard tool:
 *     slog2info -b interceptor
 * Elsewhere (Linux tests) these do nothing.
 */
#ifndef SLOG_H
#define SLOG_H
int  slog_init(void);                                 /* 0 = registered */
void slog_alert(const char *code, const char *text);  /* SLOG2_ERROR for faults, SLOG2_WARNING for warnings */
void slog_info(const char *text);                     /* SLOG2_INFO */
#endif
