/* Clipboard helper selection: fake wl-copy/xclip/xsel prove the payload
   travels on stdin without touching the desktop clipboard or real PATH. */
#include "clipboard.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void fake_helper(const char *path, int status) {
    FILE *f = fopen(path, "w");
    assert(f != NULL);
    if (status == 0)
        assert(fprintf(f, "#!/bin/sh\n/bin/cat > \"$CLIPBOARD_TEST_OUT\"\n") > 0);
    else
        assert(fprintf(f, "#!/bin/sh\nexit %d\n", status) > 0);
    assert(fclose(f) == 0);
    assert(chmod(path, 0700) == 0);
}

static void fake_writer(const char *path, const char *payload) {
    FILE *f = fopen(path, "w");
    assert(f != NULL);
    assert(fprintf(f, "#!/bin/sh\nprintf '%%s' '%s' > \"$CLIPBOARD_TEST_OUT\"\n",
        payload) > 0);
    assert(fclose(f) == 0);
    assert(chmod(path, 0700) == 0);
}

static void expect_copy(const char *path, const char *text) {
    FILE *f = fopen(path, "rb");
    assert(f != NULL);
    char copied[256];
    size_t length = fread(copied, 1, sizeof(copied), f);
    assert(fclose(f) == 0);
    assert(length == strlen(text) && !memcmp(copied, text, length));
}

int main(void) {
    char root[] = "/tmp/tompouce-clipboard-XXXXXX";
    char wl_copy[1200], xclip[1200], xsel[1200], output[1200];
    assert(mkdtemp(root) != NULL);
    assert(snprintf(wl_copy, sizeof(wl_copy), "%s/wl-copy", root) <
        (int)sizeof(wl_copy));
    assert(snprintf(xclip, sizeof(xclip), "%s/xclip", root) <
        (int)sizeof(xclip));
    assert(snprintf(xsel, sizeof(xsel), "%s/xsel", root) <
        (int)sizeof(xsel));
    assert(snprintf(output, sizeof(output), "%s/copied", root) <
        (int)sizeof(output));
    assert(setenv("PATH", root, 1) == 0);
    assert(setenv("CLIPBOARD_TEST_OUT", output, 1) == 0);
    const char *text = "https://example.invalid/j/room#v=1&o=x&e=0\nsecond";

    /* Wayland: wl-copy is preferred and receives the exact payload. */
    assert(setenv("WAYLAND_DISPLAY", "wayland-test", 1) == 0);
    assert(unsetenv("DISPLAY") == 0);
    fake_helper(wl_copy, 0);
    assert(clipboard_copy(text) == 1);
    expect_copy(output, text);
    unlink(output);

    /* X11: without Wayland, xclip is the first candidate. A wl-copy that
       would claim success proves the X11 path never runs it. */
    fake_writer(wl_copy, "wrong");
    fake_helper(xclip, 0);
    assert(unsetenv("WAYLAND_DISPLAY") == 0);
    assert(setenv("DISPLAY", ":0", 1) == 0);
    assert(clipboard_copy(text) == 1);
    expect_copy(output, text);
    unlink(output);

    /* X11 without xclip: xsel is still accepted. */
    unlink(xclip);
    fake_helper(xsel, 0);
    assert(clipboard_copy(text) == 1);
    expect_copy(output, text);
    unlink(output);

    /* A helper that exits without accepting the payload is a failure. */
    fake_helper(wl_copy, 7);
    fake_helper(xsel, 7);
    assert(clipboard_copy(text) == 0);
    unlink(wl_copy);
    unlink(xsel);
    assert(clipboard_copy(NULL) == 0);
    assert(clipboard_copy("") == 0);
    rmdir(root);
    return 0;
}
