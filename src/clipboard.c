#define _GNU_SOURCE
#include "clipboard.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CLIPBOARD_MAX_BYTES (64U * 1024U)

extern char **environ;

static int clipboard_write(int fd, const char *text, size_t length) {
    sigset_t block, old, pending;
    sigemptyset(&block);
    sigaddset(&block, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &block, &old);
    int ok = 1;
    while (length) {
        ssize_t written = write(fd, text, length);
        if (written < 0) {
            if (errno == EINTR) continue;
            ok = 0;
            break;
        }
        if (!written) {
            ok = 0;
            break;
        }
        text += written;
        length -= (size_t)written;
    }
    if (!ok || (sigpending(&pending) == 0 && sigismember(&pending, SIGPIPE))) {
        struct timespec zero = {0, 0};
        while (sigtimedwait(&block, NULL, &zero) == SIGPIPE) {}
    }
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    return ok;
}

static int clipboard_run(const char *program, char *const argv[],
    const char *text, size_t length) {
    int input[2];
    if (pipe2(input, O_CLOEXEC)) return 0;
    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions)) {
        close(input[0]);
        close(input[1]);
        return 0;
    }
    int error = posix_spawn_file_actions_adddup2(&actions, input[0], STDIN_FILENO);
    if (!error)
        error = posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO,
            "/dev/null", O_WRONLY, 0);
    if (!error)
        error = posix_spawn_file_actions_addopen(&actions, STDERR_FILENO,
            "/dev/null", O_WRONLY, 0);
    if (!error)
        error = posix_spawn_file_actions_addclosefrom_np(&actions, 3);
    pid_t child = 0;
    if (!error)
        error = posix_spawnp(&child, program, &actions, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&actions);
    close(input[0]);
    if (error) {
        close(input[1]);
        return 0;
    }
    int written = clipboard_write(input[1], text, length);
    close(input[1]);
    int status = 0;
    pid_t waited;
    do waited = waitpid(child, &status, 0); while (waited < 0 && errno == EINTR);
    if (waited != child) return 0;
    return written && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static int clipboard_session(const char *env) {
    const char *value = getenv(env);
    return value && *value;
}

int clipboard_copy(const char *text) {
    if (!text || !*text) return 0;
    size_t length = strlen(text);
    if (length > CLIPBOARD_MAX_BYTES) return 0;
    char *wl_copy[] = {"wl-copy", NULL};
    char *xclip[] = {"xclip", "-selection", "clipboard", NULL};
    char *xsel[] = {"xsel", "--clipboard", "--input", NULL};
    char *pbcopy[] = {"pbcopy", NULL};
    int wayland = clipboard_session("WAYLAND_DISPLAY");
    int x11 = clipboard_session("DISPLAY");
    if (wayland && clipboard_run("wl-copy", wl_copy, text, length)) return 1;
    if (x11 && clipboard_run("xclip", xclip, text, length)) return 1;
    if (x11 && clipboard_run("xsel", xsel, text, length)) return 1;
    if (!wayland && !x11) {
        if (clipboard_run("wl-copy", wl_copy, text, length)) return 1;
        if (clipboard_run("xclip", xclip, text, length)) return 1;
        if (clipboard_run("xsel", xsel, text, length)) return 1;
    }
    return clipboard_run("pbcopy", pbcopy, text, length);
}
