#ifndef DIRECTOR_CREATION_TOKEN_H
#define DIRECTOR_CREATION_TOKEN_H
#include <stddef.h>
/* Load one 64-hex creation token per line (blank lines and # comments
   allowed). Tokens are single-use for this process. */
int director_creation_tokens_load(const char *path, char *err, size_t errlen);
/* Reload a rotated token file without losing used bits. Consumed tokens
   stay consumed even if removed and re-added later. On failure the
   previous list is unchanged. */
int director_creation_tokens_reload(const char *path, char *err,
    size_t errlen);
int director_creation_token_consume(const char *token);
void director_creation_tokens_reset(void);
unsigned director_creation_tokens_remaining(void);
#endif
