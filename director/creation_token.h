#ifndef DIRECTOR_CREATION_TOKEN_H
#define DIRECTOR_CREATION_TOKEN_H
#include <stddef.h>
/* Load one 64-hex creation token per line (blank lines and # comments
   allowed). Tokens are single-use for this process. */
int director_creation_tokens_load(const char *path, char *err, size_t errlen);
int director_creation_token_consume(const char *token);
void director_creation_tokens_reset(void);
unsigned director_creation_tokens_remaining(void);
#endif
