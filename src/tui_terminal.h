/* Notcurses terminal adapter. The editor keeps logical color roles and byte
 * offsets; all backing cells, Unicode layout and screen diffs live in ncplane.
 * Legacy draw names below keep the renderer independent of the backend API. */
#ifndef TOMPOUCE_TUI_TERMINAL_H
#define TOMPOUCE_TUI_TERMINAL_H
#include <notcurses/notcurses.h>
#include <locale.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <unistd.h>
#include <time.h>
#include <termios.h>
#include <sys/ioctl.h>

static struct notcurses *terminal_nc;
static struct ncplane *terminal_plane;
static FILE *terminal_output;
static int terminal_event_pipe[2]={-1,-1};
static pthread_t terminal_input_thread;
static int terminal_input_thread_active;
/* Notcurses 3.0.17 queues BUFSIZ ncinputs and drops the rest while it is
 * still reading the tty (upstream #2948, open, not in a release). A single
 * bracketed paste of ~10k codepoints loses its closing bracket, and
 * read_paste cancels. The library also will not take a larger queue. Keep
 * the real tty bytes here and release one small chunk only after the pump
 * has drained Notcurses. Startup replies bypass the throttle: init is
 * blocked in the library before this pump exists. The event ring is what
 * the UI reads; the pipe only wakes it. A 64KB pipe of ncinput structs
 * blocked the pump after about a thousand keys, which filled the library
 * queue on its own. */
enum { TERMINAL_EVENT_CAP=32768, TERMINAL_FEED_CAP=262144, TERMINAL_FEED_CHUNK=2048 };
static ncinput *terminal_events;
static unsigned terminal_event_head, terminal_event_tail, terminal_event_count;
static pthread_mutex_t terminal_event_mu=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t terminal_event_space=PTHREAD_COND_INITIALIZER;
static int terminal_real_in=-1, terminal_feed_master=-1;
static unsigned char *terminal_feed_bytes;
static unsigned terminal_feed_head, terminal_feed_tail, terminal_feed_count;
static int terminal_feed_throttle, terminal_feed_open, terminal_feed_stop, terminal_feed_eof;
static unsigned terminal_feed_budget;
static pthread_t terminal_feed_thread, terminal_pump_watch;
static int terminal_feed_active, terminal_pump_watch_active;
static pthread_mutex_t terminal_feed_mu=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t terminal_feed_cv=PTHREAD_COND_INITIALIZER;
/* A blocking notcurses_get that has not returned is the only public signal
 * that the library queue is empty. Timed reads and getvec() both report a
 * literal NUL as a timeout, and the readiness pipe is drained on every pop
 * while events remain. Arm one chunk only after the pump has been inside
 * that read; Ctrl+Space still arrives as a real event. */
enum { TERMINAL_FEED_IDLE_NS=4000000 };
static pthread_mutex_t terminal_pump_mu=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t terminal_pump_cv;
static int terminal_pump_cv_ready, terminal_pump_in_get, terminal_pump_stop;
static unsigned terminal_pump_epoch;
static void terminal_event_unlock(void *unused) {
    (void)unused;
    pthread_mutex_unlock(&terminal_event_mu);
}
static void terminal_feed_unlock(void *unused) {
    (void)unused;
    pthread_mutex_unlock(&terminal_feed_mu);
}
static void terminal_pump_unlock(void *unused) {
    (void)unused;
    pthread_mutex_unlock(&terminal_pump_mu);
}
static void terminal_feed_arm(void) {
    pthread_mutex_lock(&terminal_pump_mu);
    pthread_cleanup_push(terminal_pump_unlock,NULL);
    if (terminal_pump_in_get && !terminal_pump_stop) {
        pthread_mutex_lock(&terminal_feed_mu);
        terminal_feed_open=1;
        if (terminal_feed_budget<TERMINAL_FEED_CHUNK)
            terminal_feed_budget=TERMINAL_FEED_CHUNK;
        pthread_cond_signal(&terminal_feed_cv);
        pthread_mutex_unlock(&terminal_feed_mu);
    }
    pthread_cleanup_pop(1);
}
static void terminal_feed_close(void) {
    if (terminal_real_in<0) return;
    pthread_mutex_lock(&terminal_feed_mu);
    terminal_feed_open=0;
    terminal_feed_budget=0;
    pthread_cond_signal(&terminal_feed_cv);
    pthread_mutex_unlock(&terminal_feed_mu);
}
static int terminal_event_enqueue(const ncinput *event) {
    int stop=event->id==UINT32_MAX || event->id==NCKEY_EOF;
    pthread_mutex_lock(&terminal_event_mu);
    pthread_cleanup_push(terminal_event_unlock,NULL);
    while (terminal_event_count==TERMINAL_EVENT_CAP)
        pthread_cond_wait(&terminal_event_space,&terminal_event_mu);
    terminal_events[terminal_event_tail]=*event;
    terminal_event_tail=(terminal_event_tail+1)%TERMINAL_EVENT_CAP;
    int wake=terminal_event_count++==0;
    if (wake) {
        char token=1;
        ssize_t sent;
        do { sent=write(terminal_event_pipe[1],&token,1); } while (sent<0 && errno==EINTR);
    }
    pthread_cleanup_pop(1);
    return stop;
}
static void *terminal_input_pump(void *unused) {
    (void)unused;
    for (;;) {
        ncinput event={0};
        pthread_mutex_lock(&terminal_pump_mu);
        pthread_cleanup_push(terminal_pump_unlock,NULL);
        terminal_pump_in_get=1;
        terminal_pump_epoch++;
        pthread_cond_signal(&terminal_pump_cv);
        pthread_cleanup_pop(1);
        event.id=notcurses_get_blocking(terminal_nc,&event);
        pthread_mutex_lock(&terminal_pump_mu);
        pthread_cleanup_push(terminal_pump_unlock,NULL);
        terminal_pump_in_get=0;
        pthread_cond_signal(&terminal_pump_cv);
        pthread_cleanup_pop(1);
        terminal_feed_close();
        if (terminal_event_enqueue(&event)) return NULL;
    }
}
static void *terminal_feed_watch(void *unused) {
    (void)unused;
    pthread_mutex_lock(&terminal_pump_mu);
    while (!terminal_pump_stop) {
        while (!terminal_pump_in_get && !terminal_pump_stop)
            pthread_cond_wait(&terminal_pump_cv,&terminal_pump_mu);
        if (terminal_pump_stop) break;
        /* Epoch identifies this blocked read. Arming it must not also count
         * as arming the next read: close() drops the budget when the event
         * arrives, and Ctrl+Q would then sit in the ring forever. */
        unsigned epoch=terminal_pump_epoch;
        struct timespec deadline;
        clock_gettime(CLOCK_MONOTONIC,&deadline);
        deadline.tv_nsec+=TERMINAL_FEED_IDLE_NS;
        if (deadline.tv_nsec>=1000000000L) {
            deadline.tv_sec++;
            deadline.tv_nsec-=1000000000L;
        }
        int stalled=0;
        while (terminal_pump_in_get && terminal_pump_epoch==epoch && !terminal_pump_stop) {
            int rc=pthread_cond_timedwait(&terminal_pump_cv,&terminal_pump_mu,&deadline);
            if (rc==ETIMEDOUT) { stalled=terminal_pump_in_get && terminal_pump_epoch==epoch; break; }
        }
        if (!stalled || terminal_pump_stop) continue;
        pthread_mutex_unlock(&terminal_pump_mu);
        terminal_feed_arm();
        pthread_mutex_lock(&terminal_pump_mu);
        while (terminal_pump_in_get && terminal_pump_epoch==epoch && !terminal_pump_stop)
            pthread_cond_wait(&terminal_pump_cv,&terminal_pump_mu);
    }
    pthread_mutex_unlock(&terminal_pump_mu);
    return NULL;
}
/* Hold back a trailing partial UTF-8 sequence. Notcurses 3.0.17 spins in its
 * input thread if a read ends inside one, and then never accepts the rest. */
static unsigned terminal_feed_complete(const unsigned char *buf, unsigned n) {
    unsigned i=0, last=0;
    while (i<n) {
        unsigned char c=buf[i];
        unsigned need=1;
        if ((c&0x80)==0) need=1;
        else if ((c&0xe0)==0xc0) need=2;
        else if ((c&0xf0)==0xe0) need=3;
        else if ((c&0xf8)==0xf0) need=4;
        else { i++; last=i; continue; }
        if (i+need>n) break;
        i+=need;
        last=i;
    }
    return last;
}
static void *terminal_feed_main(void *unused) {
    (void)unused;
    unsigned char buf[TERMINAL_FEED_CHUNK+4];
    for (;;) {
        int stop=0, eof=0;
        unsigned take=0, room=0;
        pthread_mutex_lock(&terminal_feed_mu);
        pthread_cleanup_push(terminal_feed_unlock,NULL);
        for (;;) {
            stop=terminal_feed_stop;
            if (stop) break;
            eof=terminal_feed_eof;
            int allow=!terminal_feed_throttle || eof ||
                (terminal_feed_open && terminal_feed_budget);
            if (terminal_feed_count && allow) {
                take=terminal_feed_count;
                unsigned limit=TERMINAL_FEED_CHUNK+3;
                /* Three extra bytes finish a codepoint the budget would split.
                 * Leaving that byte at the head otherwise blocks the feeder in
                 * read() while the rest of the paste sits behind it. */
                if (terminal_feed_throttle && !eof) {
                    unsigned cap=terminal_feed_budget+3;
                    if (cap<terminal_feed_budget) cap=limit;
                    if (cap<limit) limit=cap;
                }
                if (take>limit) take=limit;
                break;
            }
            if (eof || !terminal_feed_count || terminal_feed_count==TERMINAL_FEED_CAP) break;
            pthread_cond_wait(&terminal_feed_cv,&terminal_feed_mu);
        }
        if (take) {
            for (unsigned i=0;i<take;i++) {
                buf[i]=terminal_feed_bytes[terminal_feed_head];
                terminal_feed_head=(terminal_feed_head+1)%TERMINAL_FEED_CAP;
            }
            terminal_feed_count-=take;
            unsigned whole=eof?take:terminal_feed_complete(buf,take);
            if (whole<take) {
                unsigned back=take-whole;
                terminal_feed_head=(terminal_feed_head+TERMINAL_FEED_CAP-back)%TERMINAL_FEED_CAP;
                terminal_feed_count+=back;
                take=whole;
            }
            if (terminal_feed_throttle && !eof && take) {
                if (take>=terminal_feed_budget) terminal_feed_budget=0;
                else terminal_feed_budget-=take;
            }
        }
        eof=terminal_feed_eof;
        room=TERMINAL_FEED_CAP-terminal_feed_count;
        pthread_cleanup_pop(1);
        if (stop) return NULL;
        if (take) {
            unsigned off=0;
            while (off<take) {
                ssize_t wrote=write(terminal_feed_master,buf+off,take-off);
                if (wrote<0 && errno==EINTR) continue;
                if (wrote<=0) return NULL;
                off+=(unsigned)wrote;
            }
            continue;
        }
        if (eof) {
            if (terminal_feed_master>=0) close(terminal_feed_master);
            terminal_feed_master=-1;
            return NULL;
        }
        if (!room) {
            pthread_mutex_lock(&terminal_feed_mu);
            pthread_cleanup_push(terminal_feed_unlock,NULL);
            while (!terminal_feed_stop && terminal_feed_count==TERMINAL_FEED_CAP)
                pthread_cond_wait(&terminal_feed_cv,&terminal_feed_mu);
            stop=terminal_feed_stop;
            pthread_cleanup_pop(1);
            if (stop) return NULL;
            continue;
        }
        if (room>TERMINAL_FEED_CHUNK) room=TERMINAL_FEED_CHUNK;
        ssize_t got=read(terminal_real_in,buf,room);
        if (got<0 && errno==EINTR) continue;
        if (got<=0) {
            pthread_mutex_lock(&terminal_feed_mu);
            terminal_feed_eof=1;
            pthread_cond_signal(&terminal_feed_cv);
            pthread_mutex_unlock(&terminal_feed_mu);
            continue;
        }
        pthread_mutex_lock(&terminal_feed_mu);
        for (ssize_t i=0;i<got;i++) {
            terminal_feed_bytes[terminal_feed_tail]=buf[i];
            terminal_feed_tail=(terminal_feed_tail+1)%TERMINAL_FEED_CAP;
        }
        terminal_feed_count+=(unsigned)got;
        pthread_cond_signal(&terminal_feed_cv);
        pthread_mutex_unlock(&terminal_feed_mu);
    }
}
static int terminal_input_fd(void) { return terminal_event_pipe[0]; }
static int terminal_rows = 24, terminal_cols = 80;
static int terminal_y, terminal_x;
static int terminal_last_y=-1, terminal_last_x=-1;
static uint64_t terminal_colors[256];
static uint64_t terminal_inverse;
static unsigned terminal_styles[256];
static uint32_t terminal_ansi[16]={0x000000,0x800000,0x008000,0x808000,
    0x000080,0x800080,0x008080,0xc0c0c0,0x808080,0xff0000,0x00ff00,
    0xffff00,0x0000ff,0xff00ff,0x00ffff,0xffffff};
static int terminal_color;
static int terminal_reverse;
typedef struct { uint32_t wchars[2]; int color, nchars; } terminal_cell;

static void terminal_dimensions(void) {
    if (!terminal_nc) return;
    unsigned y,x;
    ncplane_dim_yx(notcurses_stdplane(terminal_nc),&y,&x);
    terminal_rows=(int)y; terminal_cols=(int)x;
}
static void terminal_sync_winsize(void) {
    if (terminal_real_in<0) return;
    struct winsize real, shim;
    if (ioctl(terminal_real_in,TIOCGWINSZ,&real)) return;
    if (ioctl(STDIN_FILENO,TIOCGWINSZ,&shim)==0 && real.ws_row==shim.ws_row &&
        real.ws_col==shim.ws_col && real.ws_xpixel==shim.ws_xpixel &&
        real.ws_ypixel==shim.ws_ypixel) return;
    ioctl(STDIN_FILENO,TIOCSWINSZ,&real);
}
static void terminal_feed_restore_stdin(void) {
    if (terminal_real_in<0) return;
    dup2(terminal_real_in,STDIN_FILENO);
    close(terminal_real_in);
    terminal_real_in=-1;
}
static int terminal_prepare_feed(struct termios *saved) {
    if (!isatty(STDIN_FILENO)) return 0;
    int real=dup(STDIN_FILENO);
    if (real<0) return -1;
    fcntl(real,F_SETFD,FD_CLOEXEC);
    if (tcgetattr(real,saved)) { close(real); return -1; }
    struct termios raw=*saved;
    cfmakeraw(&raw);
    raw.c_cc[VMIN]=1;
    raw.c_cc[VTIME]=0;
    int master=posix_openpt(O_RDWR|O_NOCTTY|O_CLOEXEC);
    int slave=-1;
    if (master>=0 && !grantpt(master) && !unlockpt(master)) {
        char *name=ptsname(master);
        if (name) slave=open(name,O_RDWR|O_NOCTTY|O_CLOEXEC);
    }
    if (slave<0 || tcsetattr(real,TCSANOW,&raw)) {
        if (slave>=0) close(slave);
        if (master>=0) close(master);
        close(real);
        return -1;
    }
    struct termios slave_raw;
    if (!tcgetattr(slave,&slave_raw)) {
        cfmakeraw(&slave_raw);
        slave_raw.c_cc[VMIN]=1;
        slave_raw.c_cc[VTIME]=0;
        tcsetattr(slave,TCSANOW,&slave_raw);
    }
    struct winsize ws;
    if (!ioctl(real,TIOCGWINSZ,&ws)) ioctl(slave,TIOCSWINSZ,&ws);
    terminal_feed_bytes=calloc(TERMINAL_FEED_CAP,1);
    if (!terminal_feed_bytes || dup2(slave,STDIN_FILENO)<0) {
        free(terminal_feed_bytes); terminal_feed_bytes=NULL;
        tcsetattr(real,TCSANOW,saved);
        close(slave); close(master); close(real);
        return -1;
    }
    close(slave);
    terminal_real_in=real;
    terminal_feed_master=master;
    terminal_feed_head=terminal_feed_tail=terminal_feed_count=0;
    terminal_feed_throttle=terminal_feed_open=terminal_feed_stop=terminal_feed_eof=0;
    terminal_feed_budget=0;
    if (pthread_create(&terminal_feed_thread,NULL,terminal_feed_main,NULL)) {
        terminal_feed_restore_stdin();
        tcsetattr(STDIN_FILENO,TCSANOW,saved);
        close(master); terminal_feed_master=-1;
        free(terminal_feed_bytes); terminal_feed_bytes=NULL;
        return -1;
    }
    terminal_feed_active=1;
    return 0;
}
static void terminal_startup_fail(struct termios *saved, int saved_valid);
static int terminal_startup(void) {
    notcurses_options opts={.loglevel=NCLOGLEVEL_SILENT,
        .flags=NCOPTION_SUPPRESS_BANNERS|NCOPTION_NO_QUIT_SIGHANDLERS|
               NCOPTION_NO_WINCH_SIGHANDLER|NCOPTION_NO_CLEAR_BITMAPS};
    /* stdin/stdout commonly share one open-file description. Notcurses makes
       stdin nonblocking; a separately opened output tty keeps large RGBA and
       screen writes blocking without changing its input thread's flags. */
    char path[4096];
    if (ttyname_r(fileno(stdout),path,sizeof(path))) return -1;
    int output_fd=open(path,O_WRONLY|O_NOCTTY|O_CLOEXEC);
    if (output_fd<0) return -1;
    terminal_output=fdopen(output_fd,"w");
    if (!terminal_output) { close(output_fd); return -1; }
    struct termios saved_tty;
    int saved_tty_valid=0;
    if (terminal_prepare_feed(&saved_tty)) {
        fclose(terminal_output); terminal_output=stdout; return -1;
    }
    saved_tty_valid=terminal_real_in>=0;
    terminal_nc=notcurses_core_init(&opts,terminal_output);
    if (!terminal_nc) {
        if (terminal_feed_active) {
            pthread_cancel(terminal_feed_thread); pthread_join(terminal_feed_thread,NULL);
            terminal_feed_active=0;
        }
        if (terminal_feed_master>=0) { close(terminal_feed_master); terminal_feed_master=-1; }
        if (saved_tty_valid) tcsetattr(terminal_real_in,TCSANOW,&saved_tty);
        terminal_feed_restore_stdin();
        free(terminal_feed_bytes); terminal_feed_bytes=NULL;
        fclose(terminal_output); terminal_output=stdout; return -1;
    }
    pthread_mutex_lock(&terminal_feed_mu);
    terminal_feed_throttle=1;
    terminal_feed_open=0;
    terminal_feed_budget=0;
    pthread_cond_signal(&terminal_feed_cv);
    pthread_mutex_unlock(&terminal_feed_mu);
    terminal_pump_stop=terminal_pump_in_get=0;
    terminal_pump_epoch=0;
    pthread_condattr_t pump_attr;
    if (pthread_condattr_init(&pump_attr)) {
        terminal_startup_fail(&saved_tty,saved_tty_valid); return -1;
    }
    int pump_clock=pthread_condattr_setclock(&pump_attr,CLOCK_MONOTONIC);
    if (pump_clock || pthread_cond_init(&terminal_pump_cv,&pump_attr)) {
        pthread_condattr_destroy(&pump_attr);
        terminal_startup_fail(&saved_tty,saved_tty_valid); return -1;
    }
    pthread_condattr_destroy(&pump_attr);
    terminal_pump_cv_ready=1;
    terminal_event_head=terminal_event_tail=terminal_event_count=0;
    terminal_events=calloc(TERMINAL_EVENT_CAP,sizeof *terminal_events);
    if (!terminal_events || pipe(terminal_event_pipe)<0 ||
        fcntl(terminal_event_pipe[0],F_SETFD,FD_CLOEXEC)<0 ||
        fcntl(terminal_event_pipe[1],F_SETFD,FD_CLOEXEC)<0 ||
        fcntl(terminal_event_pipe[0],F_SETFL,O_NONBLOCK)<0 ||
        pthread_create(&terminal_input_thread,NULL,terminal_input_pump,NULL)) {
        terminal_startup_fail(&saved_tty,saved_tty_valid); return -1;
    }
    terminal_input_thread_active=1;
    if (pthread_create(&terminal_pump_watch,NULL,terminal_feed_watch,NULL)) {
        terminal_startup_fail(&saved_tty,saved_tty_valid); return -1;
    }
    terminal_pump_watch_active=1;
    terminal_plane=notcurses_stdplane(terminal_nc);
    ncpalette *palette=ncpalette_new(terminal_nc);
    if (palette) {
        for (int i=0;i<16;i++) {
            uint32_t rgb; ncpalette_get(palette,i,&rgb);
            if (rgb || !i) terminal_ansi[i]=rgb;
        }
        ncpalette_free(palette);
    }
    uint32_t foreground=terminal_ansi[7], background=terminal_ansi[0];
    notcurses_default_foreground(terminal_nc,&foreground);
    notcurses_default_background(terminal_nc,&background);
    ncchannels_set_fg_rgb(&terminal_colors[0],foreground);
    ncchannels_set_fg_rgb(&terminal_inverse,background);
    ncchannels_set_bg_rgb(&terminal_inverse,foreground);
    terminal_dimensions();
    return 0;
}
static void terminal_startup_fail(struct termios *saved, int saved_valid) {
    pthread_mutex_lock(&terminal_pump_mu);
    terminal_pump_stop=1;
    if (terminal_pump_cv_ready) pthread_cond_broadcast(&terminal_pump_cv);
    pthread_mutex_unlock(&terminal_pump_mu);
    if (terminal_pump_watch_active) {
        pthread_join(terminal_pump_watch,NULL);
        terminal_pump_watch_active=0;
    }
    if (terminal_input_thread_active) {
        pthread_cancel(terminal_input_thread); pthread_join(terminal_input_thread,NULL);
        terminal_input_thread_active=0;
    }
    if (terminal_feed_active) {
        pthread_cancel(terminal_feed_thread); pthread_join(terminal_feed_thread,NULL);
        terminal_feed_active=0;
    }
    if (terminal_event_pipe[0]>=0) close(terminal_event_pipe[0]);
    if (terminal_event_pipe[1]>=0) close(terminal_event_pipe[1]);
    terminal_event_pipe[0]=terminal_event_pipe[1]=-1;
    free(terminal_events); terminal_events=NULL;
    if (terminal_nc) { notcurses_stop(terminal_nc); terminal_nc=NULL; }
    if (terminal_feed_master>=0) { close(terminal_feed_master); terminal_feed_master=-1; }
    if (saved_valid && terminal_real_in>=0) tcsetattr(terminal_real_in,TCSANOW,saved);
    terminal_feed_restore_stdin();
    free(terminal_feed_bytes); terminal_feed_bytes=NULL;
    if (terminal_output && terminal_output!=stdout) fclose(terminal_output);
    terminal_output=stdout;
    if (terminal_pump_cv_ready) {
        pthread_cond_destroy(&terminal_pump_cv);
        terminal_pump_cv_ready=0;
    }
}
static void terminal_shutdown(void) {
    pthread_mutex_lock(&terminal_pump_mu);
    terminal_pump_stop=1;
    if (terminal_pump_cv_ready) pthread_cond_broadcast(&terminal_pump_cv);
    pthread_mutex_unlock(&terminal_pump_mu);
    if (terminal_pump_watch_active) {
        pthread_join(terminal_pump_watch,NULL);
        terminal_pump_watch_active=0;
    }
    if (terminal_feed_active) {
        pthread_cancel(terminal_feed_thread); pthread_join(terminal_feed_thread,NULL);
        terminal_feed_active=0;
    }
    if (terminal_input_thread_active) {
        pthread_cancel(terminal_input_thread); pthread_join(terminal_input_thread,NULL);
        terminal_input_thread_active=0;
    }
    if (terminal_pump_cv_ready) {
        pthread_cond_destroy(&terminal_pump_cv);
        terminal_pump_cv_ready=0;
    }
    if (terminal_event_pipe[0]>=0) close(terminal_event_pipe[0]);
    if (terminal_event_pipe[1]>=0) close(terminal_event_pipe[1]);
    terminal_event_pipe[0]=terminal_event_pipe[1]=-1;
    free(terminal_events); terminal_events=NULL;
    terminal_event_head=terminal_event_tail=terminal_event_count=0;
    if (terminal_nc) notcurses_stop(terminal_nc);
    if (terminal_feed_master>=0) { close(terminal_feed_master); terminal_feed_master=-1; }
    free(terminal_feed_bytes); terminal_feed_bytes=NULL;
    terminal_feed_restore_stdin();
    if (terminal_output && terminal_output!=stdout) fclose(terminal_output);
    terminal_output=stdout;
    terminal_nc=NULL; terminal_plane=NULL;
}
static void terminal_move(int y,int x) {
    terminal_y=y; terminal_x=x; terminal_last_y=terminal_last_x=-1;
}
static void terminal_apply_style(void) {
    uint64_t ch=terminal_colors[terminal_color];
    if (terminal_reverse) ch=terminal_inverse;
    ncplane_set_channels(terminal_plane,ch);
    ncplane_set_styles(terminal_plane,terminal_styles[terminal_color]);
}
static void terminal_use_role(int color) {
    terminal_color=color >= 0 && color < 256 ? color : 0;
    terminal_reverse=0;
}
static void terminal_style_reset(void) { terminal_color=terminal_reverse=0; }
static void terminal_style_reverse(void) { terminal_color=0; terminal_reverse=1; }
static void terminal_channel(uint64_t *ch,const char *name,int fg) {
    static const char *names[]={"black","red","green","brown","blue","magenta","cyan","gray",
        "brightblack","brightred","brightgreen","yellow","brightblue","brightmagenta","brightcyan","white"};
    /* Syntax roles use the terminal background, including its transparency. */
    if (!fg && !strcmp(name,"black")) return;
    if (name[0]=='#') {
        unsigned rgb=(unsigned)strtoul(name+1,NULL,16);
        if (fg) ncchannels_set_fg_rgb(ch,rgb); else ncchannels_set_bg_rgb(ch,rgb);
    } else {
        for (unsigned i=0;i<16;i++) if (!strcmp(name,names[i])) {
            /* RGB channels avoid 3.x palette-index rendition cache errors
               when switching between inverse cursor cells and syntax ink. */
            if (fg) ncchannels_set_fg_rgb(ch,terminal_ansi[i]); else ncchannels_set_bg_rgb(ch,terminal_ansi[i]);
            return;
        }
    }
}
static void terminal_define_role(int role,const char *unused,const char *fg,const char *bg) {
    (void)unused;
    if (role<0 || role>=256) return;
    uint64_t ch=0;
    terminal_channel(&ch,fg,1); terminal_channel(&ch,bg,0);
    terminal_colors[role]=ch; terminal_styles[role]=0;
}
static void terminal_role_attr(int role,unsigned attributes) {
    if (role>=0 && role<256) terminal_styles[role]|=attributes;
}
static void terminal_write_n(const char *s,unsigned n) {
    if (!terminal_plane) return;
    terminal_apply_style();
    unsigned height,width; ncplane_dim_yx(terminal_plane,&height,&width);
    const char *end=s+n;
    while (s<end && *s) {
        /* ncplane_putegc consumes exactly one complete grapheme. The caller
         * passes whole UTF-8 glyphs; bound it with a temporary terminated copy. */
        char glyph[128]; size_t len=0;
        mbstate_t state={0}; wchar_t cp='?';
        size_t take=mbrtowc(&cp,s,(size_t)(end-s),&state);
        if (take==(size_t)-1 || take==(size_t)-2 || take==0) take=1;
        if (take>=sizeof(glyph)) break;
        memcpy(glyph,s,take); len=take; glyph[len]=0;
        int span=wcwidth(cp); if (span<0) span=1;
        if (!span && terminal_last_y==terminal_y && terminal_last_x>=0) {
            char *previous=ncplane_at_yx(terminal_plane,terminal_last_y,terminal_last_x,NULL,NULL);
            if (previous) {
                char combined[256];
                size_t prior_len=strlen(previous);
                if (prior_len+len<sizeof(combined)) {
                    memcpy(combined,previous,prior_len);
                    memcpy(combined+prior_len,glyph,len+1);
                    ncplane_putegc_yx(terminal_plane,terminal_last_y,terminal_last_x,combined,NULL);
                }
                free(previous);
            }
        } else if (terminal_y>=0 && terminal_y<(int)height && terminal_x>=0 && terminal_x+span<=(int)width) {
            ncplane_putegc_yx(terminal_plane,terminal_y,terminal_x,glyph,NULL);
            terminal_last_y=terminal_y; terminal_last_x=terminal_x;
        }
        terminal_x+=span; s+=take;
    }
}
static void terminal_write_padded(const char *s,unsigned n) {
    size_t len=strnlen(s,n); terminal_write_n(s,(unsigned)len);
    while (len++<n) terminal_write_n(" ",1);
}
static void terminal_write(const char *s) { terminal_write_n(s,(unsigned)strlen(s)); }
static void terminal_putc(uint32_t cp) {
    char glyph[5]={0}; mbstate_t state={0};
    size_t n=wcrtomb(glyph,(wchar_t)cp,&state);
    if (n!=(size_t)-1) terminal_write_n(glyph,(unsigned)n);
}
static void terminal_clear(void) { if (terminal_plane) ncplane_erase(terminal_plane); }
static void terminal_box(int y,int x,int h,int w) {
    if (h<2 || w<2) return;
    terminal_move(y,x); terminal_write("┌");
    for (int c=1;c<w-1;c++) terminal_write("─");
    terminal_write("┐");
    for (int r=1;r<h-1;r++) {
        terminal_move(y+r,x); terminal_write("│");
        terminal_move(y+r,x+w-1); terminal_write("│");
    }
    terminal_move(y+h-1,x); terminal_write("└");
    for (int c=1;c<w-1;c++) terminal_write("─");
    terminal_write("┘");
}
static void terminal_present(void) { if (terminal_nc) notcurses_render(terminal_nc); }
static void terminal_cursor(int y,int x) { if (terminal_nc) notcurses_cursor_enable(terminal_nc,y,x); }
static void terminal_init_locale(void) { setlocale(LC_ALL,""); }
static void terminal_resync_size(void) { terminal_dimensions(); }
static int terminal_utf8(void) { return MB_CUR_MAX>1; }
static int terminal_input[256], terminal_input_count;
static int terminal_input_closed;
static int terminal_mouse_down;
enum { KEY_STRUDEL_EVALUATE=2120, KEY_STRUDEL_STOP, KEY_STRUDEL_NEXT, KEY_STRUDEL_PREVIOUS, KEY_REFERENCE,
       KEY_VOLUME_UP, KEY_VOLUME_DOWN };
static void terminal_unget(unsigned int key) {
    if (terminal_input_count<256) terminal_input[terminal_input_count++]=(int)key;
}
static void terminal_push_bytes(const char *s) {
    for (size_t i=strlen(s);i>0;i--) terminal_unget((unsigned char)s[i-1]);
}
static void terminal_event_drain_wake(void) {
    char token;
    ssize_t count;
    while ((count=read(terminal_event_pipe[0],&token,1))>0) {}
    if (!count || (count<0 && errno!=EAGAIN && errno!=EINTR)) terminal_input_closed=1;
}
static int terminal_event(void) {
    ncinput ni={0};
    if (!terminal_events) { terminal_input_closed=1; return -1; }
    pthread_mutex_lock(&terminal_event_mu);
    if (!terminal_event_count) terminal_event_drain_wake();
    if (!terminal_event_count) { pthread_mutex_unlock(&terminal_event_mu); return -1; }
    ni=terminal_events[terminal_event_head];
    terminal_event_head=(terminal_event_head+1)%TERMINAL_EVENT_CAP;
    int was_full=terminal_event_count==TERMINAL_EVENT_CAP;
    terminal_event_count--;
    if (was_full) pthread_cond_signal(&terminal_event_space);
    if (!terminal_event_count) terminal_event_drain_wake();
    pthread_mutex_unlock(&terminal_event_mu);
    uint32_t key=ni.id;
    if (key==UINT32_MAX || key==NCKEY_EOF) { terminal_input_closed=1; return -1; }
    if (key==NCKEY_RESIZE || key==NCKEY_SIGNAL) return -1;
    if (nckey_mouse_p(key)) {
        unsigned b;
        if (key==NCKEY_BUTTON4 || key==NCKEY_BUTTON5) b=64+(key==NCKEY_BUTTON5);
        else if (key==NCKEY_BUTTON1) {
            b=terminal_mouse_down && ni.evtype!=NCTYPE_RELEASE ? 32 : 0;
            terminal_mouse_down=ni.evtype!=NCTYPE_RELEASE;
        }
        else if (key==NCKEY_MOTION && terminal_mouse_down) b=32;
        else return -1;
        if (ni.evtype==NCTYPE_REPEAT && b==0) b=32;
        if (ncinput_shift_p(&ni) || ni.shift) b|=4;
        if (ncinput_alt_p(&ni) || ni.alt) b|=8;
        if (ncinput_ctrl_p(&ni) || ni.ctrl) b|=16;
        char report[64];
        snprintf(report,sizeof(report),"\033[<%u;%d;%d%c",b,ni.x+1,ni.y+1,
                 ni.evtype==NCTYPE_RELEASE ? 'm' : 'M');
        terminal_push_bytes(report);
        return terminal_input[--terminal_input_count];
    }
    if (ni.evtype==NCTYPE_RELEASE) return -1;
    int ctrl=ncinput_ctrl_p(&ni) || ni.ctrl;
    int alt=ncinput_alt_p(&ni) || ni.alt;
    int shift=ncinput_shift_p(&ni) || ni.shift;
    if (alt && !ctrl && !shift) {
        if (key==NCKEY_UP) return KEY_VOLUME_UP;
        if (key==NCKEY_DOWN) return KEY_VOLUME_DOWN;
    }
    if(shift && !ctrl && !alt && key==NCKEY_F00+1) return KEY_REFERENCE;
    /* Legacy terminfo reports Shift+F1 as F13 rather than a modifier. */
    if(!ctrl && !alt && key==NCKEY_F00+13) return KEY_REFERENCE;
    if (!shift && (ctrl || alt)) {
        if (key==NCKEY_ENTER || key=='\r' || key=='\n') return KEY_STRUDEL_EVALUATE;
        if (key=='.') return KEY_STRUDEL_STOP;
        if (alt && !ctrl && key=='w') return KEY_STRUDEL_NEXT;
        if (alt && !ctrl && key=='q') return KEY_STRUDEL_PREVIOUS;
        if (alt && !ctrl && key=='h') return KEY_REFERENCE;
    }
    /* 3.0.x legacy escapes set the deprecated booleans without modifiers. */
    if (ncinput_ctrl_p(&ni) || ni.ctrl) {
        if (key==NCKEY_LEFT) return 2001;
        if (key==NCKEY_RIGHT) return 2002;
        if (key>='a' && key<='z') return (int)key-'a'+1;
        if (key>='A' && key<='Z') return (int)key-'A'+1;
        if (key==' ' || key=='@') return 0;
    }
    if (ncinput_shift_p(&ni) || ni.shift) {
        if (key=='\t') return 2102;
        static const uint32_t shifted[]={NCKEY_UP,NCKEY_DOWN,NCKEY_LEFT,NCKEY_RIGHT,NCKEY_HOME,NCKEY_END};
        for (int i=0;i<6;i++) if (key==shifted[i]) return 2110+i;
    }
    if (key>=PRETERUNICODEBASE) return (int)key;
    /* Kitty reports the physical key separately from the text produced by
       Shift, the keyboard layout, or composition. utf8 encodes only id. */
    char bytes[NCINPUT_MAX_EFF_TEXT_CODEPOINTS*4+1]={0};
    unsigned text_count=0;
    while (text_count<NCINPUT_MAX_EFF_TEXT_CODEPOINTS && ni.eff_text[text_count]) text_count++;
    if (text_count) {
        if (notcurses_ucs32_to_utf8(ni.eff_text,text_count,(unsigned char *)bytes,sizeof(bytes)-1)<0) return -1;
    }
    else if (ni.utf8[0]) snprintf(bytes,sizeof(bytes),"%s",ni.utf8);
    else if (key<128) { bytes[0]=(char)key; bytes[1]=0; }
    terminal_push_bytes(bytes);
    if (ncinput_alt_p(&ni) || ni.alt) return 27;
    if (terminal_input_count) return terminal_input[--terminal_input_count];
    return (int)key;
}
static int terminal_poll(int tenth) {
    if (terminal_input_count) return 1;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC,&now);
    long long deadline=(long long)now.tv_sec*1000000000+now.tv_nsec+(long long)tenth*100000000;
    for (;;) {
        int key=terminal_event();
        if (key>=0) { terminal_unget((unsigned)key); return 1; }
        if (terminal_input_closed) return 0;
        /* Resize, signal and key-release events carry no editor key. Drain
           them without reporting a gap in text already queued behind them. */
        int timeout=0;
        if (tenth>0) {
            clock_gettime(CLOCK_MONOTONIC,&now);
            long long left=deadline-((long long)now.tv_sec*1000000000+now.tv_nsec);
            if (left<=0) return 0;
            timeout=(int)((left+999999)/1000000);
        }
        struct pollfd pfd={.fd=terminal_input_fd(),.events=POLLIN};
        int ready=poll(&pfd,1,timeout);
        if (ready<0 && errno==EINTR) continue;
        if (ready<=0) return 0;
    }
}
static unsigned int terminal_get(void) {
    if (!terminal_input_count && !terminal_poll(1)) return 0xffff;
    return (unsigned)terminal_input[--terminal_input_count];
}
typedef struct { const char *sequence; int key; } TerminalKey;
static TerminalKey terminal_keys[64];
static int terminal_key_count;
static void terminal_bind_key(const char *sequence,int key) {
    if (terminal_key_count<64) terminal_keys[terminal_key_count++]=(TerminalKey){sequence,key};
}
static int terminal_get_key(void) {
    int first=(int)terminal_get();
    if (first!=27) return first;
    char sequence[32]={27,0}; int n=1;
    while (n<(int)sizeof(sequence)-1) {
        int prefix=0;
        for (int i=0;i<terminal_key_count;i++) {
            if (!strncmp(terminal_keys[i].sequence,sequence,(size_t)n)) {
                if (!terminal_keys[i].sequence[n]) return terminal_keys[i].key;
                prefix=1;
            }
        }
        if (!prefix || !terminal_poll(1)) break;
        int key=(int)terminal_get();
        if (key>255) { terminal_unget((unsigned)key); break; }
        sequence[n++]=(char)key; sequence[n]=0;
    }
    for (int i=n-1;i>0;i--) terminal_unget((unsigned char)sequence[i]);
    return 27;
}
static int __attribute__((unused)) terminal_cell_at(terminal_cell *cell) {
    uint16_t style; uint64_t channels;
    char *egc=ncplane_at_yx(terminal_plane,terminal_y,terminal_x,&style,&channels);
    if (!egc) return -1;
    mbstate_t state={0}; wchar_t cp=0;
    mbrtowc(&cp,egc,strlen(egc),&state); free(egc);
    cell->wchars[0]=(uint32_t)cp; cell->wchars[1]=0; cell->color=0; cell->nchars=cp ? 1 : 0;
    for (int i=1;i<256;i++) if (channels==terminal_colors[i] && style==terminal_styles[i]) { cell->color=i; break; }
    return 0;
}
#endif
