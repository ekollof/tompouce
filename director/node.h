#ifndef DIRECTOR_NODE_H
#define DIRECTOR_NODE_H
/* Process-wide LAN node identity and discovery announcer. */
void director_node_init(const char *name);
const char *director_node_name(void);
const char *director_node_fp(void);
int director_lan_start(const char *listen_host, unsigned port);
void director_lan_poll(void);
void director_lan_stop(void);
#endif
