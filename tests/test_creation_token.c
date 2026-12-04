/* Invite-only creation tokens: strict file parsing, single-use consumption
   and rejected malformed/duplicate/empty files. */
#include "../director/creation_token.c"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
static const char TOKEN_A[]=
    "00112233445566778899aabbccddeeff"
    "00112233445566778899aabbccddeeff";
static const char TOKEN_B[]=
    "ffeeddccbbaa99887766554433221100"
    "ffeeddccbbaa99887766554433221100";
static const char TOKEN_C[]=
    "0123456789abcdef0123456789abcdef"
    "0123456789abcdef0123456789abcdef";
static const char TOKEN_D[]=
    "fedcba9876543210fedcba9876543210"
    "fedcba9876543210fedcba9876543210";
static void write_file(char *path, const char *text) {
    char local[]="/tmp/tompouce-tokens-XXXXXX";
    int fd=mkstemp(local);
    size_t n=strlen(text);
    assert(fd>=0);
    assert(write(fd,text,n)==(ssize_t)n);
    close(fd);
    snprintf(path,64,"%s",local);
}
int main(void) {
    char path[64];
    char err[256];
    printf("tokens a=%zu b=%zu\n",strlen(TOKEN_A),strlen(TOKEN_B));
    {
        char text[256];
        snprintf(text,sizeof(text),"# creation tokens\n\n%s\n%s\n",
            TOKEN_A,TOKEN_B);
        write_file(path,text);
    }
    assert(director_creation_tokens_load(path,err,sizeof(err)));
    assert(director_creation_tokens_remaining()==2);
    assert(director_creation_token_consume(TOKEN_A));
    assert(director_creation_tokens_remaining()==1);
    assert(!director_creation_token_consume(TOKEN_A));
    assert(!director_creation_token_consume("not-a-token"));
    assert(director_creation_token_consume(TOKEN_B));
    assert(director_creation_tokens_remaining()==0);
    assert(!director_creation_token_consume(TOKEN_B));
    assert(unlink(path)==0);

    write_file(path,"# no tokens\n");
    assert(!director_creation_tokens_load(path,err,sizeof(err)));
    assert(err[0]!=0);
    assert(unlink(path)==0);

    write_file(path,"001122\n");
    assert(!director_creation_tokens_load(path,err,sizeof(err)));
    assert(unlink(path)==0);

    {
        char text[256];
        snprintf(text,sizeof(text),"%s\n%s\n",TOKEN_A,TOKEN_A);
        write_file(path,text);
    }
    assert(!director_creation_tokens_load(path,err,sizeof(err)));
    assert(unlink(path)==0);

    /* SIGHUP-style reload: used bits survive for unchanged tokens, a
       malformed file leaves the old list intact, and a rotated file
       replaces the list. */
    {
        char text[256];
        snprintf(text,sizeof(text),"%s\n%s\n%s\n",TOKEN_A,TOKEN_B,TOKEN_C);
        write_file(path,text);
    }
    assert(director_creation_tokens_load(path,err,sizeof(err)));
    assert(director_creation_token_consume(TOKEN_A));
    assert(director_creation_tokens_reload(path,err,sizeof(err)));
    assert(!director_creation_token_consume(TOKEN_A));
    assert(director_creation_token_consume(TOKEN_B));
    write_file(path,"zz\n");
    assert(!director_creation_tokens_reload(path,err,sizeof(err)));
    assert(err[0]!=0);
    assert(director_creation_token_consume(TOKEN_C));
    write_file(path,TOKEN_D);
    assert(director_creation_tokens_reload(path,err,sizeof(err)));
    assert(!director_creation_token_consume(TOKEN_C));
    assert(director_creation_token_consume(TOKEN_D));
    /* A token removed from the file and later re-added stays consumed:
       the history is process-wide, not just the current generation. */
    write_file(path,TOKEN_A);
    assert(director_creation_tokens_reload(path,err,sizeof(err)));
    assert(!director_creation_token_consume(TOKEN_A));
    write_file(path,TOKEN_B);
    assert(director_creation_tokens_reload(path,err,sizeof(err)));
    assert(!director_creation_token_consume(TOKEN_B));
    write_file(path,TOKEN_C);
    assert(director_creation_tokens_reload(path,err,sizeof(err)));
    assert(!director_creation_token_consume(TOKEN_C));
    assert(unlink(path)==0);
    director_creation_tokens_reset();
    printf("creation tokens ok\n");
    return 0;
}
