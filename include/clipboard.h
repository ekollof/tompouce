#ifndef CLIPBOARD_H
#define CLIPBOARD_H

/* Copy UTF-8 text to the desktop clipboard through the first available
   helper (wl-copy, xclip, xsel, pbcopy). Text travels on stdin, never as a
   command argument. Returns 1 on success and 0 when no helper accepted it. */
int clipboard_copy(const char *text);

#endif
