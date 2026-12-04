#ifndef COMPANION_H
#define COMPANION_H
int companion_start(int mcp_port);
void companion_poll(void);
void companion_stop(void);
int hydra_start(int mcp_port);
void hydra_stop(void);
void companion_shutdown(void);
int companion_import_folder(const char *folder);
/* Render an invite QR locally; the link is passed on a private stdin pipe,
   never in argv, logs or the environment. Output is for the private view. */
int companion_qr_render(const char *link);
const char *companion_qr_view(void);
void companion_qr_clear(void);
#endif
