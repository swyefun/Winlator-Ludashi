/*
 * fd49-r10: unversioned X11 hook library.
 *
 * Android bionic resolves the *unversioned* imports of libX11 (xcb_parse_display,
 * xcb_connect, ...) and winex11.so (XOpenDisplay, XInitThreads) only against
 * unversioned definitions in the global group. libapi28compat.so exports its
 * symbols as @@LIBC (needed for versioned refs like connect@LIBC/getenv@LIBC),
 * so those unversioned refs never bound to it. This library is built without a
 * version script so its exports are unversioned.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static void hook_log(const char *fmt, ...)
{
    const char *path = getenv("WL_DIAG_FILE");
    if (!path || !*path) return;
    char line[1024];
    int n = snprintf(line, sizeof(line), "I/WineProbe[%d]: ", getpid());
    if (n < 0 || (size_t)n >= sizeof(line)) return;
    va_list ap;
    va_start(ap, fmt);
    int m = vsnprintf(line + n, sizeof(line) - (size_t)n, fmt, ap);
    va_end(ap);
    if (m < 0) return;
    size_t total = (size_t)n + (size_t)m;
    if (total >= sizeof(line) - 1) total = sizeof(line) - 2;
    line[total++] = '\n';
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd >= 0) {
        ssize_t unused = write(fd, line, total);
        (void)unused;
        close(fd);
    }
}

int wInitThreads(void);
void *wOpenDisplay(const char *name);
int wcb_parse_display(const char *name, char **host, int *display, int *screen);
void *wcb_connect(const char *displayname, int *screenp);

__attribute__((constructor))
static void x11hooks_ctor(void)
{
    hook_log("x11hooks ctor pid=%d", (int)getpid());
    hook_log("x11hooks exports: wInitThreads=%p wOpenDisplay=%p wcb_parse_display=%p wcb_connect=%p",
             (void *)wInitThreads, (void *)wOpenDisplay, (void *)wcb_parse_display, (void *)wcb_connect);
}

static void *get_x11_handle(void)
{
    static void *handle;
    if (!handle) {
        handle = dlopen("libX11.so.6", RTLD_NOW | RTLD_NOLOAD);
        if (!handle) handle = dlopen("/data/user/0/com.winlator.cmod/files/imagefs/usr/lib/libX11.so.6", RTLD_NOW | RTLD_NOLOAD);
        if (!handle) handle = dlopen("/data/data/com.winlator.cmod/files/imagefs/usr/lib/libX11.so.6", RTLD_NOW | RTLD_NOLOAD);
        if (!handle) handle = dlopen("/data/user/0/com.winlator.cmod/files/imagefs/usr/lib/libX11.so.6.4.0", RTLD_NOW | RTLD_NOLOAD);
        if (!handle) handle = dlopen("/data/data/com.winlator.cmod/files/imagefs/usr/lib/libX11.so.6.4.0", RTLD_NOW | RTLD_NOLOAD);
    }
    return handle;
}

static void *get_x11_sym(const char *name)
{
    void *h = get_x11_handle();
    if (!h) {
        hook_log("x11 dlopen(noload) failed for %s", name);
        return NULL;
    }
    void *fn = dlsym(h, name);
    if (!fn) hook_log("x11 dlsym failed for %s", name);
    return fn;
}

static void *get_xcb_handle(void)
{
    static void *handle;
    if (!handle) {
        handle = dlopen("libxcb.so.1", RTLD_NOW | RTLD_NOLOAD);
        if (!handle) handle = dlopen("/data/user/0/com.winlator.cmod/files/imagefs/usr/lib/libxcb.so.1", RTLD_NOW | RTLD_GLOBAL);
        if (!handle) handle = dlopen("/data/data/com.winlator.cmod/files/imagefs/usr/lib/libxcb.so.1", RTLD_NOW | RTLD_GLOBAL);
    }
    return handle;
}

static void *get_xcb_sym(const char *name)
{
    void *h = get_xcb_handle();
    if (!h) {
        hook_log("xcb dlopen failed for %s", name);
        return NULL;
    }
    void *fn = dlsym(h, name);
    if (!fn) hook_log("xcb dlsym failed for %s", name);
    return fn;
}

int wInitThreads(void)
{
    int (*real_fn)(void) = (int (*)(void))get_x11_sym("XInitThreads");
    errno = 0;
    int r = real_fn ? real_fn() : -1;
    int err = errno;
    hook_log("wInitThreads -> %d errno=%d", r, err);
    errno = err;
    return r;
}

void *wOpenDisplay(const char *name)
{
    const char *disp = getenv("DISPLAY");
    const char *tmp = getenv("TMPDIR");
    hook_log("wOpenDisplay(name=%s) DISPLAY=%s TMPDIR=%s", name ? name : "(null)",
             disp ? disp : "(null)", tmp ? tmp : "(null)");
    void *(*real_fn)(const char *) = (void *(*)(const char *))get_x11_sym("XOpenDisplay");
    if (!real_fn) {
        hook_log("wOpenDisplay real symbol not found");
        errno = ELIBBAD;
        return NULL;
    }
    errno = 0;
    void *d = real_fn(name);
    int err = errno;
    hook_log("wOpenDisplay(%s) -> %p errno=%d", name ? name : "(null)", d, err);
    if (!d) {
        char p[256];
        snprintf(p, sizeof(p), "%s/.X11-unix/X0", (tmp && *tmp) ? tmp : "/tmp");
        int s = socket(AF_UNIX, SOCK_STREAM, 0);
        if (s >= 0) {
            struct sockaddr_un su;
            memset(&su, 0, sizeof(su));
            su.sun_family = AF_UNIX;
            strncpy(su.sun_path, p, sizeof(su.sun_path) - 1);
            errno = 0;
            int r = connect(s, (struct sockaddr *)&su, sizeof(su));
            int pe = errno;
            hook_log("x11sock probe(%s) -> %d errno=%d", p, r, pe);
            close(s);
        } else {
            hook_log("x11sock probe socket() failed errno=%d", errno);
        }
    }
    errno = err;
    return d;
}

int wcb_parse_display(const char *name, char **host, int *display, int *screen)
{
    /* fd49-r18: this imagefs libxcb exports the 4-arg form
     * (name, host, displayp, screenp) -- libX11's call site passes 4 regs.
     * The old 5-arg hook treated &display as a char** and dereferenced
     * stack garbage as %s, crashing vsnprintf. */
    hook_log("xcb_parse_display(name=%s) hostp=%p displayp=%p screenp=%p",
             name ? name : "(null)", (void *)host, (void *)display, (void *)screen);
    int (*real_fn)(const char *, char **, int *, int *) =
            (int (*)(const char *, char **, int *, int *))get_xcb_sym("xcb_parse_display");
    if (!real_fn) return 0;
    errno = 0;
    int ret = real_fn(name, host, display, screen);
    int err = errno;
    const char *hs = "(null)";
    if (ret && host && *host) hs = *host;
    int dv = (ret && display) ? *display : -999;
    int sv = (ret && screen) ? *screen : -999;
    hook_log("xcb_parse_display(%s) -> %d errno=%d host=%s display=%d screen=%d",
             name ? name : "(null)", ret, err, hs, dv, sv);
    errno = err;
    return ret;
}

void *wcb_connect_to_display_with_auth_info(const char *displayname, void *auth_info, int *screenp)
{
    hook_log("xcb_connect_to_display_with_auth_info enter name=%s auth=%p[namesz=%d datasz=%d] screenp=%p",
             displayname ? displayname : "(null)", auth_info,
             auth_info ? ((int *)auth_info)[0] : -1, auth_info ? ((int *)auth_info)[1] : -1,
             (void *)screenp);
    void *(*real_fn)(const char *, void *, int *) =
            (void *(*)(const char *, void *, int *))get_xcb_sym("xcb_connect_to_display_with_auth_info");
    errno = 0;
    void *conn = real_fn ? real_fn(displayname, auth_info, screenp) : NULL;
    int err = errno;
    int has_err = -1, fd = -1;
    if (conn) {
        int (*has_err_fn)(void *) = (int (*)(void *))get_xcb_sym("xcb_connection_has_error");
        int (*fd_fn)(void *) = (int (*)(void *))get_xcb_sym("xcb_get_file_descriptor");
        if (has_err_fn) has_err = has_err_fn(conn);
        if (fd_fn) fd = fd_fn(conn);
    }
    hook_log("xcb_connect_to_display_with_auth_info(%s) -> %p errno=%d has_error=%d fd=%d",
             displayname ? displayname : "(null)", conn, err, has_err, fd);
    errno = err;
    return conn;
}

void *wcb_connect(const char *displayname, int *screenp)
{
    hook_log("xcb_connect enter name=%s screenp=%p", displayname ? displayname : "(null)", (void *)screenp);
    void *(*real_fn)(const char *, int *) =
            (void *(*)(const char *, int *))get_xcb_sym("xcb_connect");
    errno = 0;
    void *conn = real_fn ? real_fn(displayname, screenp) : NULL;
    int err = errno;
    int has_err = -1, fd = -1;
    if (conn) {
        int (*has_err_fn)(void *) = (int (*)(void *))get_xcb_sym("xcb_connection_has_error");
        int (*fd_fn)(void *) = (int (*)(void *))get_xcb_sym("xcb_get_file_descriptor");
        if (has_err_fn) has_err = has_err_fn(conn);
        if (fd_fn) fd = fd_fn(conn);
    }
    hook_log("xcb_connect(%s) -> %p errno=%d has_error=%d fd=%d",
             displayname ? displayname : "(null)", conn, err, has_err, fd);
    errno = err;
    return conn;
}