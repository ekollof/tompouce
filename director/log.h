#ifndef DIRECTOR_LOG_H
#define DIRECTOR_LOG_H
#include <stddef.h>
/* Redact secrets and network identifiers from one log line. Room ids and
   member ids stay readable; keys, tokens, labeled secrets, URLs/fragments
   and IP literals become [redacted]. Returns the output length. */
size_t director_log_redact(const char *in, char *out, size_t cap);
/* Format, redact and write one prefixed event line to stderr (which the
   OpenBSD service wires to syslog). */
void director_log(const char *fmt, ...);
#endif
