#ifndef DIRECTOR_ADMIN_H
#define DIRECTOR_ADMIN_H
/* Permission-gated operator control socket. The socket lives in the
   director's 0700 state directory and is created 0600; there is no TCP
   listener, token or HTTP surface. Requests and responses are one line
   of JSON per connection. */
int director_admin_open(const char *path);
void director_admin_poll(void);
void director_admin_close(void);
/* Protocol handler, exposed for tests. Returns one malloc'd JSON line
   without the trailing newline, or NULL on allocation failure. */
char *director_admin_handle(const char *request);
#endif
