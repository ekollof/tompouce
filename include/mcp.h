#ifndef MCP_H
#define MCP_H
#include "common.h"
#include <cjson/cJSON.h>
#define MCP_DEFAULT_PORT 18789

/* Blocks until the UI exits or EOF. The optional callback runs once the UI
   owns the terminal and returns nonzero to continue startup. */
int mcp_run(int ui_mode, int tcp_port, int (*ui_start)(void *), void *arg);
int mcp_run_tcp(int port); /* authenticated MCP over TCP; nonzero on startup failure */
int mcp_run_socket(const char *path); /* authenticated MCP over a named Unix socket */
void mcp_set_init_code(const char *code); /* evaluated once servers are up */
void handle_request(cJSON *req); /* process one JSON-RPC message */
int mcp_read_frame(int fd, char **out); /* read one newline-delimited frame */
/* Accept a loopback client and read one burst of frames. The UI calls
   this only when the service thread is not running. */
void mcp_poll(void);
/* Read and answer MCP off the UI thread, including while terminal
   startup is blocked on query replies. */
void mcp_service_start(void);
void mcp_service_stop(void);
int mcp_service_active(void);
/* "pipe", "127.0.0.1:N", or "off" */
void mcp_status(char *out, size_t n);
/* Foreground UI: current TCP port, or enable a private ephemeral listener.
   Returns 0 for stdio sessions or listen failure. */
int mcp_companion_port(void);
/* Private capability for the launched companion; never print or expose to web. */
const char *mcp_tcp_token(void);
/* Idle foreground wait; wakes for terminal input, MCP activity, or the
   extra descriptor (collab transport: -1 disables it). Waiting on the
   transport instead of polling it keeps pong latency out of the clock
   fit when the UI is otherwise idle. */
void mcp_wait_input(int terminal_fd, int extra_fd, int timeout_ms);
#endif
