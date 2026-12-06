#ifndef DIRECTOR_NODE_H
#define DIRECTOR_NODE_H
#include <stddef.h>
/* Process-wide LAN node identity and discovery announcer. */
void director_node_init(const char *name);
/* Rename the LAN node in place, re-announcing immediately when discovery
   is active. Fails closed on an invalid name or a record rebuild error. */
int director_node_rename(const char *name, char *err, size_t errlen);
const char *director_node_name(void);
const char *director_node_fp(void);
int director_lan_start(const char *listen_host, unsigned port);
void director_lan_poll(void);
void director_lan_stop(void);
#endif
