/*
 * API 28 compatibility shim for Android 8.1 (API 27).
 *
 * Proton 11's Wine ntdll.so / msv1_0.so are built against Android P (API 28)
 * bionic and reference:
 *   posix_spawn, posix_spawnp, posix_spawn_file_actions_* (version LIBC_P)
 *   getrandom (version LIBC_P)
 *   memfd_create (weak, API 30)
 * None of these exist in Android 8.1's libc.so. This preload library provides
 * them so Wine can start on API 27 devices such as vivo Y93.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <sys/mman.h>
#include <dlfcn.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <signal.h>
#include <pthread.h>
#include <ucontext.h>
#include <android/log.h>

#define TAG "API28COMPAT"

static void wine_probe_log(const char *fmt, ...);

/* fd49-r19/r20: wineserver crash diagnostics.
 * Raw syscall-only logging inside the signal handler (no snprintf/malloc/dladdr),
 * because the handler may fire with a corrupted heap. Also covers the case where
 * wineserver forks its daemon child (altstack/sigaction inherited, handled in
 * atfork child) and SIGPIPE/SIGTERM/SIGSYS/SIGTRAP that r19 missed. */
#if defined(__aarch64__)
#define WS_SYS_read 63
#define WS_SYS_write 64
#define WS_SYS_openat 56
#define WS_SYS_close 57
#define WS_SYS_getpid 172
#define WS_SYS_exit_group 94
#else
#define WS_SYS_read __NR_read
#define WS_SYS_write __NR_write
#define WS_SYS_openat __NR_openat
#define WS_SYS_close __NR_close
#define WS_SYS_getpid __NR_getpid
#define WS_SYS_exit_group __NR_exit_group
#endif

static int ws_is_server = 0;

static void ws_raw_puts(int fd, const char *s)
{
    size_t n = 0;
    while (s[n]) n++;
    while (n) {
        ssize_t w = syscall(WS_SYS_write, fd, s, n);
        if (w <= 0) break;
        s += w; n -= (size_t)w;
    }
}

static void ws_raw_dec(int fd, long v)
{
    char b[24];
    int i = sizeof(b) - 1;
    unsigned long u;
    b[i] = 0;
    if (v < 0) u = (unsigned long)(-v); else u = (unsigned long)v;
    if (!u) b[--i] = '0';
    while (u && i > 0) { b[--i] = (char)('0' + (u % 10)); u /= 10; }
    if (v < 0 && i > 0) b[--i] = '-';
    ws_raw_puts(fd, b + i);
}

static void ws_raw_hex(int fd, unsigned long v)
{
    char b[20];
    int i;
    b[0] = '0'; b[1] = 'x';
    for (i = 0; i < 16; i++) {
        int d = (int)((v >> (60 - 4 * i)) & 0xf);
        b[2 + i] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
    }
    b[18] = 0;
    ws_raw_puts(fd, b);
}

static int ws_open_log_raw(void)
{
    const char *path = getenv("WL_DIAG_FILE");
    if (!path || !*path) return -1;
    return (int)syscall(WS_SYS_openat, AT_FDCWD, path,
                        O_WRONLY | O_APPEND | O_CREAT, 0666);
}

static void ws_dump_maps(int fd)
{
    int m = (int)syscall(WS_SYS_openat, AT_FDCWD, "/proc/self/maps", O_RDONLY, 0);
    if (m < 0) return;
    char buf[1024];
    for (;;) {
        long n = syscall(WS_SYS_read, m, buf, sizeof(buf));
        if (n <= 0) break;
        long off = 0;
        while (off < n) {
            long w = syscall(WS_SYS_write, fd, buf + off, (size_t)(n - off));
            if (w <= 0) break;
            off += w;
        }
    }
    syscall(WS_SYS_close, m);
}

/* Log only the /proc/self/maps lines covering fault pc/lr, raw syscalls only. */
static void ws_dump_fault_maps(int fd, unsigned long pc, unsigned long lr)
{
    int m = (int)syscall(WS_SYS_openat, AT_FDCWD, "/proc/self/maps", O_RDONLY, 0);
    if (m < 0) return;
    char chunk[512], line[512];
    int ll = 0;
    for (;;) {
        long n = syscall(WS_SYS_read, m, chunk, sizeof(chunk));
        if (n <= 0) break;
        for (long i = 0; i < n; i++) {
            char c = chunk[i];
            if (c == '\n') {
                line[ll] = 0;
                unsigned long a = 0, b = 0;
                int k = 0;
                while (k < ll && line[k] != '-') { char h = line[k++]; a = (a << 4) | (unsigned long)(h <= '9' ? h - '0' : (h | 32) - 'a' + 10); }
                if (k < ll && line[k] == '-') k++;
                while (k < ll && line[k] != ' ') { char h = line[k++]; b = (b << 4) | (unsigned long)(h <= '9' ? h - '0' : (h | 32) - 'a' + 10); }
                if ((pc >= a && pc < b) || (lr >= a && lr < b)) {
                    ws_raw_puts(fd, "FAULTMAP pc_in="); ws_raw_hex(fd, (pc >= a && pc < b) ? 1 : 0);
                    ws_raw_puts(fd, " lr_in="); ws_raw_hex(fd, (lr >= a && lr < b) ? 1 : 0);
                    ws_raw_puts(fd, " "); ws_raw_puts(fd, line); ws_raw_puts(fd, "\n");
                }
                ll = 0;
            } else if (ll < (int)sizeof(line) - 1) line[ll++] = c;
        }
    }
    syscall(WS_SYS_close, m);
}

static void ws_log_fault(const char *tag, int sig, siginfo_t *si, ucontext_t *uc)
{
    unsigned long pc = 0, sp = 0, lr = 0, fp = 0, far = 0, x0 = 0, x1 = 0, x2 = 0;
    unsigned long x3 = 0, x4 = 0, x5 = 0, x16 = 0, x17 = 0, x21 = 0, x26 = 0, x28 = 0;
#ifdef __aarch64__
    if (uc) {
        pc = (unsigned long)uc->uc_mcontext.pc;
        sp = (unsigned long)uc->uc_mcontext.sp;
        far = (unsigned long)uc->uc_mcontext.fault_address;
        lr = (unsigned long)uc->uc_mcontext.regs[30];
        fp = (unsigned long)uc->uc_mcontext.regs[29];
        x0 = (unsigned long)uc->uc_mcontext.regs[0];
        x1 = (unsigned long)uc->uc_mcontext.regs[1];
        x2 = (unsigned long)uc->uc_mcontext.regs[2];
        x3 = (unsigned long)uc->uc_mcontext.regs[3];
        x4 = (unsigned long)uc->uc_mcontext.regs[4];
        x5 = (unsigned long)uc->uc_mcontext.regs[5];
        x16 = (unsigned long)uc->uc_mcontext.regs[16];
        x17 = (unsigned long)uc->uc_mcontext.regs[17];
        x21 = (unsigned long)uc->uc_mcontext.regs[21];
        x26 = (unsigned long)uc->uc_mcontext.regs[26];
        x28 = (unsigned long)uc->uc_mcontext.regs[28];
    }
#endif
    long pid = syscall(WS_SYS_getpid);
    int fd = ws_open_log_raw();
    if (fd >= 0) {
        ws_raw_puts(fd, "I/WineProbe["); ws_raw_dec(fd, pid);
        ws_raw_puts(fd, "]: "); ws_raw_puts(fd, tag);
        ws_raw_puts(fd, " sig="); ws_raw_dec(fd, sig);
        ws_raw_puts(fd, " code="); ws_raw_dec(fd, si ? si->si_code : -1);
        ws_raw_puts(fd, " addr="); ws_raw_hex(fd, (unsigned long)(si ? si->si_addr : 0));
        ws_raw_puts(fd, " pc="); ws_raw_hex(fd, pc);
        ws_raw_puts(fd, " sp="); ws_raw_hex(fd, sp);
        ws_raw_puts(fd, " lr="); ws_raw_hex(fd, lr);
        ws_raw_puts(fd, " fp="); ws_raw_hex(fd, fp);
        ws_raw_puts(fd, " x0="); ws_raw_hex(fd, x0);
        ws_raw_puts(fd, " x1="); ws_raw_hex(fd, x1);
        ws_raw_puts(fd, " x2="); ws_raw_hex(fd, x2);
        ws_raw_puts(fd, " x3="); ws_raw_hex(fd, x3);
        ws_raw_puts(fd, " x4="); ws_raw_hex(fd, x4);
        ws_raw_puts(fd, " x5="); ws_raw_hex(fd, x5);
        ws_raw_puts(fd, " x16="); ws_raw_hex(fd, x16);
        ws_raw_puts(fd, " x17="); ws_raw_hex(fd, x17);
        ws_raw_puts(fd, " x21="); ws_raw_hex(fd, x21);
        ws_raw_puts(fd, " far="); ws_raw_hex(fd, far);
        ws_raw_puts(fd, "\nWS_MAPS_BEGIN\n");
        ws_dump_maps(fd);
        ws_raw_puts(fd, "\nWS_MAPS_END\n");
        ws_dump_fault_maps(fd, pc, lr);
        syscall(WS_SYS_close, fd);
    }
}

static char ws_altstack[131072];

static void ws_install_altstack(void)
{
    stack_t ss;
    ss.ss_sp = ws_altstack;
    ss.ss_size = sizeof(ws_altstack);
    ss.ss_flags = 0;
    sigaltstack(&ss, NULL);
}

/* fd49-r21: wineserver's own main() installs its own SIGSEGV/SIGABRT/SIGTERM...
 * handlers (via sigaction@LIBC / signal@LIBC), overwriting ours. Its SIGSEGV
 * handler prints "wineserver crashed, please enable coredumps..." then abort(),
 * and its SIGABRT handler just exit(1) -> completely silent for us.
 * So interpose sigaction/signal: let wineserver's handler be installed, but
 * wrap it so we log WS_CRASH + maps first and then chain to its handler. */
typedef void (*ws_sighandler_t)(int);
static int (*ws_real_sigaction)(int, const struct sigaction *, struct sigaction *);
static ws_sighandler_t (*ws_real_signal)(int, ws_sighandler_t);
static void (*ws_real_exit)(int);
static void (*ws_real__exit)(int);
static struct sigaction ws_orig_sa[65];
static unsigned char ws_orig_sa_valid[65];
static ws_sighandler_t ws_orig_simple[65];
static unsigned char ws_orig_simple_valid[65];
/* fd49-r25: client-process crash logger. Wraps SIGSEGV etc. installed by
 * Wine's ntdll (which uses sigaction@LIBC), logs registers + module maps
 * line, then chains to Wine's handler and returns so Wine's syscall-fault
 * recovery still runs. */
static struct sigaction cli_orig_sa[65];
static unsigned char cli_orig_sa_valid[65];
static ws_sighandler_t cli_orig_simple[65];
static unsigned char cli_orig_simple_valid[65];

static int ws_is_fatal_sig(int sig)
{
    switch (sig) {
        case SIGSEGV: case SIGBUS: case SIGABRT: case SIGILL:
        case SIGFPE: case SIGTRAP: case SIGSYS:
            return 1;
        default:
            return 0;
    }
}

static void ws_chain_sa(int sig, siginfo_t *si, void *uctx)
{
    ws_log_fault("WS_CRASH", sig, si, (ucontext_t *)uctx);
    if (sig >= 0 && sig < 65 && ws_orig_sa_valid[sig]) {
        struct sigaction *o = &ws_orig_sa[sig];
        if ((o->sa_flags & SA_SIGINFO) && o->sa_sigaction) {
            o->sa_sigaction(sig, si, uctx);
        } else if (o->sa_handler && o->sa_handler != SIG_IGN && o->sa_handler != SIG_DFL) {
            o->sa_handler(sig);
        }
    }
    syscall(WS_SYS_exit_group, 128 + sig);
    for (;;) {}
}

static void ws_chain_simple(int sig)
{
    ws_log_fault("WS_CRASH_SIMPLE", sig, NULL, NULL);
    if (sig >= 0 && sig < 65 && ws_orig_simple_valid[sig] && ws_orig_simple[sig])
        ws_orig_simple[sig](sig);
    syscall(WS_SYS_exit_group, 128 + sig);
    for (;;) {}
}

static void cli_chain_sa(int sig, siginfo_t *si, void *uctx)
{
    ws_log_fault("CLI_CRASH", sig, si, (ucontext_t *)uctx);
    if (sig >= 0 && sig < 65 && cli_orig_sa_valid[sig]) {
        struct sigaction *o = &cli_orig_sa[sig];
        if ((o->sa_flags & SA_SIGINFO) && o->sa_sigaction) {
            o->sa_sigaction(sig, si, uctx);
        } else if (o->sa_handler && o->sa_handler != SIG_IGN && o->sa_handler != SIG_DFL) {
            o->sa_handler(sig);
        }
    }
    /* return to kernel: Wine's handler has patched ucontext if it recovered */
}

static void cli_chain_simple(int sig)
{
    ws_log_fault("CLI_CRASH_SIMPLE", sig, NULL, NULL);
    if (sig >= 0 && sig < 65 && cli_orig_simple_valid[sig] && cli_orig_simple[sig])
        cli_orig_simple[sig](sig);
}

int sigaction(int sig, const struct sigaction *act, struct sigaction *oldact)
{
    if (!ws_real_sigaction)
        ws_real_sigaction = (int (*)(int, const struct sigaction *, struct sigaction *))dlsym(RTLD_NEXT, "sigaction");
    if (!act || sig < 0 || sig >= 65 || !ws_is_fatal_sig(sig))
        return ws_real_sigaction(sig, act, oldact);
    if (!ws_is_server) {
        cli_orig_sa[sig] = *act;
        cli_orig_sa_valid[sig] = 1;
        struct sigaction mine = *act;
        mine.sa_flags = (mine.sa_flags & ~(SA_RESETHAND | SA_RESTART)) | SA_SIGINFO;
        mine.sa_sigaction = cli_chain_sa;
        sigemptyset(&mine.sa_mask);
        return ws_real_sigaction(sig, &mine, oldact);
    }
    ws_orig_sa[sig] = *act;
    ws_orig_sa_valid[sig] = 1;
    struct sigaction mine = *act;
    mine.sa_flags = (mine.sa_flags & ~(SA_RESETHAND | SA_RESTART)) | SA_SIGINFO | SA_ONSTACK;
    mine.sa_sigaction = ws_chain_sa;
    sigemptyset(&mine.sa_mask);
    return ws_real_sigaction(sig, &mine, oldact);
}

ws_sighandler_t signal(int sig, ws_sighandler_t handler)
{
    if (!ws_real_signal)
        ws_real_signal = (ws_sighandler_t (*)(int, ws_sighandler_t))dlsym(RTLD_NEXT, "signal");
    if (sig < 0 || sig >= 65 || !ws_is_fatal_sig(sig) ||
        handler == SIG_DFL || handler == SIG_IGN)
        return ws_real_signal(sig, handler);
    if (!ws_is_server) {
        cli_orig_simple[sig] = handler;
        cli_orig_simple_valid[sig] = 1;
        return ws_real_signal(sig, cli_chain_simple);
    }
    ws_orig_simple[sig] = handler;
    ws_orig_simple_valid[sig] = 1;
    return ws_real_signal(sig, ws_chain_simple);
}

static void ws_install_one(int sig, struct sigaction *sa)
{
    ws_real_sigaction(sig, sa, NULL);
}

static void ws_install_crash_handlers(void)
{
    ws_install_altstack();
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = ws_chain_sa;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    ws_install_one(SIGSEGV, &sa);
    ws_install_one(SIGBUS, &sa);
    ws_install_one(SIGABRT, &sa);
    ws_install_one(SIGILL, &sa);
    ws_install_one(SIGFPE, &sa);
    ws_install_one(SIGTRAP, &sa);
    ws_install_one(SIGSYS, &sa);
    ws_install_one(SIGPIPE, &sa);
    ws_install_one(SIGTERM, &sa);
    ws_install_one(SIGINT, &sa);
    ws_install_one(SIGQUIT, &sa);
    ws_install_one(SIGHUP, &sa);
    ws_install_one(SIGALRM, &sa);
    ws_install_one(SIGUSR1, &sa);
    ws_install_one(SIGUSR2, &sa);
    wine_probe_log("ws diag: crash handlers installed pid=%d (r21 interpose)", (int)getpid());
}

static void ws_atfork_child(void)
{
    if (!ws_is_server) return;
    ws_install_altstack();
    wine_probe_log("WS_FORKCHILD pid=%d ppid=%d", (int)getpid(), (int)getppid());
}

void exit(int status)
{
    if (ws_is_server) {
        int fd = ws_open_log_raw();
        if (fd >= 0) {
            ws_raw_puts(fd, "I/WineProbe[");
            ws_raw_dec(fd, (long)syscall(WS_SYS_getpid));
            ws_raw_puts(fd, "]: WS_EXIT status=");
            ws_raw_dec(fd, status);
            ws_raw_puts(fd, "\n");
            syscall(WS_SYS_close, fd);
        }
    }
    if (!ws_real_exit) ws_real_exit = (void (*)(int))dlsym(RTLD_NEXT, "exit");
    ws_real_exit(status);
    __builtin_unreachable();
}

void _exit(int status)
{
    if (ws_is_server) {
        int fd = ws_open_log_raw();
        if (fd >= 0) {
            ws_raw_puts(fd, "I/WineProbe[");
            ws_raw_dec(fd, (long)syscall(WS_SYS_getpid));
            ws_raw_puts(fd, "]: WS_EXIT _exit status=");
            ws_raw_dec(fd, status);
            ws_raw_puts(fd, "\n");
            syscall(WS_SYS_close, fd);
        }
    }
    if (!ws_real__exit) ws_real__exit = (void (*)(int))dlsym(RTLD_NEXT, "_exit");
    ws_real__exit(status);
    __builtin_unreachable();
}


/* fd49-r22/r24: wineserver create_msg_queue() failure-site probes.
 * r23 (new proton 11.0-7-a27, unstripped wineserver) still dies in
 * req_set_queue_fd (base+0xb4d5c) dereferencing queue->fd after
 * create_msg_queue(thread,NULL) (base+0xb328c) returned NULL. Patch the CBZ
 * failure checks of all known failure paths so each branch jumps into a near
 * RWX cave containing a faulting LDR with a distinct address; our SIGSEGV
 * wrapper (ws_chain_sa) logs WS_CRASH with pc + far, revealing the site.
 * Diagnostic only: no functional change to wineserver logic.
 *
 * r24 site map (wineserver from proton 11.0-7-a27 / builder release
 * proton-11.0-7-a27-auto-20261222, ELF load offsets):
 *   0xb32a8 create_msg_queue: get_thread_desktop(thread) == NULL
 *   0xb32b4 create_msg_queue: create_thread_input(desktop) == NULL
 *   0xb32cc create_msg_queue: alloc_object(&msg_queue_ops) == NULL
 *   0xb333c create_msg_queue: create_internal_sync(1,0) == NULL
 *   0xb334c create_msg_queue: alloc_shared_object(0x60) == NULL
 *   0xb3ab4 create_thread_input: alloc_object(&thread_input_ops) == NULL
 *   0xb3b34 create_thread_input: alloc_shared_object(0x140) == NULL
 *   0xa3e04 create_inproc_internal_sync: alloc_object(&inproc_sync_ops) == NULL
 */
#if defined(__aarch64__)
struct ws_probe_site {
    unsigned long off;      /* VA offset from wineserver base (RX segment) */
    unsigned int orig;      /* expected original instruction word (CBZ) */
    unsigned int far;       /* fault address encoded in cave LDR */
};
static const struct ws_probe_site ws_sites[] = {
    { 0xb32a8, 0xb4000960u, 0x2010 }, /* create_msg_queue: get_thread_desktop NULL */
    { 0xb32b4, 0xb4000900u, 0x2020 }, /* create_msg_queue: create_thread_input NULL */
    { 0xb32cc, 0xb40007e0u, 0x2030 }, /* create_msg_queue: alloc_object(msg_queue) NULL */
    { 0xb333c, 0xb4000500u, 0x2040 }, /* create_msg_queue: create_internal_sync NULL */
    { 0xb334c, 0xb4000480u, 0x2050 }, /* create_msg_queue: alloc_shared_object(0x60) NULL */
    { 0xb3ab4, 0xb40009c0u, 0x2060 }, /* create_thread_input: alloc_object NULL */
    { 0xb3b34, 0xb4000560u, 0x2070 }, /* create_thread_input: alloc_shared_object(0x140) NULL */
    { 0xa3e04, 0xb40006e0u, 0x2080 }, /* create_inproc_internal_sync: alloc_object NULL */
};
static int ws_range_free(unsigned long s, unsigned long e)
{
    int fd = (int)syscall(WS_SYS_openat, AT_FDCWD, "/proc/self/maps", O_RDONLY, 0);
    if (fd < 0) return 0;
    static char mbuf[32768];
    long total = 0;
    for (;;) {
        long n = syscall(WS_SYS_read, fd, mbuf + total, sizeof(mbuf) - 1 - (size_t)total);
        if (n <= 0) break;
        total += n;
        if ((size_t)total >= sizeof(mbuf) - 1) break;
    }
    syscall(WS_SYS_close, fd);
    mbuf[total] = 0;
    char *p = mbuf;
    while (*p) {
        char *nl = p;
        while (*nl && *nl != '\n') nl++;
        unsigned long a = 0, b = 0;
        char *q = p;
        while (q < nl && *q != '-') { char c = *q++; a = (a << 4) | (unsigned long)(c <= '9' ? c - '0' : (c | 32) - 'a' + 10); }
        if (q < nl && *q == '-') q++;
        while (q < nl && *q != ' ') { char c = *q++; b = (b << 4) | (unsigned long)(c <= '9' ? c - '0' : (c | 32) - 'a' + 10); }
        if (a < e && b > s) return 0; /* overlap */
        p = (*nl == '\n') ? nl + 1 : nl;
    }
    return 1;
}

static int ws_patch_create_queue_probes(void)
{
    /* find wineserver load base: maps line with offset 00000000 for .../bin/wineserver */
    int mfd = open("/proc/self/maps", O_RDONLY);
    if (mfd < 0) return 0;
    char buf[8192];
    ssize_t n = read(mfd, buf, sizeof(buf) - 1);
    close(mfd);
    if (n <= 0) return 0;
    buf[n] = 0;
    unsigned long base = 0;
    char *p = buf;
    while (*p && !base) {
        char *nl = strchr(p, '\n');
        if (!nl) nl = p + strlen(p);
        if (strstr(p, "/bin/wineserver") && strstr(p, " 00000000 ") && nl > p) {
            unsigned long a = 0;
            char *q = p;
            while (q < nl && *q != '-') { char c = *q++; a = (a << 4) | (unsigned long)(c <= '9' ? c - '0' : (c | 32) - 'a' + 10); }
            base = a;
            break;
        }
        p = *nl ? nl + 1 : nl;
    }
    if (!base) { wine_probe_log("WS_PATCH: no wineserver base"); return 0; }
    size_t nsites = sizeof(ws_sites) / sizeof(ws_sites[0]);
    /* verify instructions match this exact wineserver build */
    for (size_t i = 0; i < nsites; i++) {
        volatile unsigned int *ip = (volatile unsigned int *)(uintptr_t)(base + ws_sites[i].off);
        if (*ip != ws_sites[i].orig) {
            wine_probe_log("WS_PATCH: mismatch site=%zu base=%lx got=%x want=%x",
                           i, base, (unsigned)*ip, ws_sites[i].orig);
            return 0;
        }
    }
    /* find free RWX cave within +/-1MB (CBZ imm19 range) of every site */
    unsigned long min_off = ws_sites[0].off, max_off = ws_sites[0].off;
    for (size_t i = 1; i < nsites; i++) {
        if (ws_sites[i].off < min_off) min_off = ws_sites[i].off;
        if (ws_sites[i].off > max_off) max_off = ws_sites[i].off;
    }
    unsigned long lo = (max_off > 0xffffcUL) ? (max_off - 0xffffcUL) : 0;
    unsigned long hi = min_off + 0xffffcUL;
    unsigned long cave = 0;
    lo = (lo + 0xfffUL) & ~0xfffUL;
    for (unsigned long off = lo; off + 0x2000 <= hi; off += 0x1000) {
        unsigned long try_addr = base + off;
        int ok = 1;
        for (size_t i = 0; i < nsites; i++) {
            long d = (long)try_addr - (long)(base + ws_sites[i].off);
            if (d >= 0x100000 || d < -0x100000) { ok = 0; break; }
        }
        if (!ok) continue;
        if (!ws_range_free(try_addr, try_addr + 0x2000)) continue;
        void *r = mmap((void *)(uintptr_t)try_addr, 0x2000, PROT_READ | PROT_WRITE | PROT_EXEC,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        if (r == (void *)(uintptr_t)try_addr) { cave = try_addr; break; }
    }
    if (!cave) { wine_probe_log("WS_PATCH: no free cave base=%lx range=%lx-%lx", base, lo, hi); return 0; }
    unsigned char *cm = (unsigned char *)(uintptr_t)cave;
    /* emit cave: movz x15,#0 ; ldr x0,[x15,#far] -> fault addr = far, pc in cave.
     * (r24 used Rn=31 which is SP, not XZR - the load succeeded.) site0 also
     * dumps thread/process desktop+winstation fields via x0..x3 first. */
    for (size_t i = 0; i < nsites; i++) {
        unsigned int code[6];
        int n = 0;
        if (i == 0) {
            /* x21 = thread; thread->desktop @0x240, thread->process @0x88,
             * process->desktop @0x16c, process->winstation @0x168 */
            code[n++] = 0xB9400000u | ((0x240u / 4u) << 10) | (21u << 5) | 0u;  /* ldr w0,[x21,#0x240] */
            code[n++] = 0xF9400000u | ((0x88u / 8u) << 10) | (21u << 5) | 1u;   /* ldr x1,[x21,#0x88] */
            code[n++] = 0xB9400000u | ((0x16cu / 4u) << 10) | (1u << 5) | 2u;   /* ldr w2,[x1,#0x16c] */
            code[n++] = 0xB9400000u | ((0x168u / 4u) << 10) | (1u << 5) | 3u;   /* ldr w3,[x1,#0x168] */
            code[n++] = 0xD2800000u | (0u << 5) | 4u;                            /* movz x4,#0 */
            code[n++] = 0xF9400000u | (((ws_sites[i].far >> 3) & 0xfff) << 10) | (4u << 5) | 5u; /* ldr x5,[x4,#far] */
        } else {
            code[n++] = 0xD2800000u | (0u << 5) | 15u;                           /* movz x15,#0 */
            code[n++] = 0xF9400000u | (((ws_sites[i].far >> 3) & 0xfff) << 10) | (15u << 5) | 0u; /* ldr x0,[x15,#far] */
        }
        memcpy(cm + i * 0x40, code, (size_t)n * 4);
    }
    /* make the CBZ pages writable */
    uintptr_t page_lo = (uintptr_t)(base + min_off) & ~(uintptr_t)0xfff;
    uintptr_t page_hi = (uintptr_t)(base + max_off) & ~(uintptr_t)0xfff;
    if (mprotect((void *)page_lo, (page_hi - page_lo) + 0x1000, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        wine_probe_log("WS_PATCH: mprotect text failed errno=%d", errno);
        return 0;
    }
    for (size_t i = 0; i < nsites; i++) {
        volatile unsigned int *ip = (volatile unsigned int *)(uintptr_t)(base + ws_sites[i].off);
        long delta = (long)(cave + i * 0x40) - (long)(base + ws_sites[i].off);
        long imm19 = delta >> 2;
        if (imm19 >= 0x40000 || imm19 < -0x40000) { wine_probe_log("WS_PATCH: range site=%zu delta=%ld", i, delta); continue; }
        unsigned int nw = 0xB4000000u | (((unsigned int)imm19 & 0x7ffffu) << 5) | 0u;
        *ip = nw;
        __builtin___clear_cache((char *)ip, (char *)ip + 4);
    }
    __builtin___clear_cache((char *)cm, (char *)cm + nsites * 0x40);
    wine_probe_log("WS_PATCH ok base=%lx cave=%lx sites=%zu", base, cave, nsites);
    return 1;
}
#endif

__attribute__((constructor))
static void api28_compat_ctor(void)
{
    /* fd49-r13: file-logging only. Never call __android_log_print here or from
       wconnec()/wine_probe_log(): liblog itself calls connect(/dev/socket/logdw),
       which re-enters our connect()@LIBC wrapper -> infinite recursion/deadlock. */
    ws_real_sigaction = (int (*)(int, const struct sigaction *, struct sigaction *))dlsym(RTLD_NEXT, "sigaction");
    ws_real_signal = (ws_sighandler_t (*)(int, ws_sighandler_t))dlsym(RTLD_NEXT, "signal");
    ws_real_exit = (void (*)(int))dlsym(RTLD_NEXT, "exit");
    ws_real__exit = (void (*)(int))dlsym(RTLD_NEXT, "_exit");
    const char *disp = getenv("DISPLAY");
    const char *tmp = getenv("TMPDIR");
    char comm[32];
    comm[0] = 0;
    int cfd = open("/proc/self/comm", O_RDONLY);
    if (cfd >= 0) {
        ssize_t cn = read(cfd, comm, sizeof(comm) - 1);
        close(cfd);
        if (cn > 0) {
            comm[cn] = 0;
            while (cn > 0 && (comm[cn-1] == '\n' || comm[cn-1] == '\r')) comm[--cn] = 0;
        }
    }
    wine_probe_log("ctor uid=%d comm=%s pid=%d ppid=%d DISPLAY=%s TMPDIR=%s", (int)getuid(),
                   comm, (int)getpid(), (int)getppid(),
                   disp ? disp : "(null)", tmp ? tmp : "(null)");
    if (strcmp(comm, "wineserver") == 0) {
        ws_is_server = 1;
        pthread_atfork(NULL, NULL, ws_atfork_child);
        ws_install_crash_handlers();
#if defined(__aarch64__)
        ws_patch_create_queue_probes();
#endif
    }
}

/* fd49-r6: file-logged probes for Wine X11/socket troubleshooting. */
static void wine_probe_log(const char *fmt, ...)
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
    int fd = open(path, O_WRONLY | O_APPEND | O_CREAT, 0666);
    if (fd >= 0) {
        ssize_t ignored = write(fd, line, total);
        (void)ignored;
        close(fd);
    }
}

static long probe_syscall3(long n, long a1, long a2, long a3)
{
#if defined(__aarch64__)
    register long x8 __asm__("x8") = n;
    register long x0 __asm__("x0") = a1;
    register long x1 __asm__("x1") = a2;
    register long x2 __asm__("x2") = a3;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory", "cc");
    return x0;
#else
    return syscall(n, a1, a2, a3);
#endif
}

#ifndef __NR_connect
#if defined(__aarch64__)
#define __NR_connect 203
#else
#define __NR_connect 362
#endif
#endif

int wconnec(int fd, const struct sockaddr *addr, socklen_t len)
{
    int saved = errno;
    long r = probe_syscall3(__NR_connect, (long)fd, (long)addr, (long)len);
    int err = r < 0 ? (int)-r : 0;
    const char *disp = getenv("DISPLAY");
    const char *tmp = getenv("TMPDIR");
    if (addr && addr->sa_family == AF_UNIX) {
        char path[160];
        size_t plen = len > (socklen_t)offsetof(struct sockaddr_un, sun_path)
                ? (size_t)(len - offsetof(struct sockaddr_un, sun_path)) : 0;
        if (plen >= sizeof(path)) plen = sizeof(path) - 1;
        if (plen > 0) memcpy(path, ((const struct sockaddr_un *)addr)->sun_path, plen);
        path[plen] = 0;
        if (plen > 0 && path[0] == '\0') path[0] = '@';
        wine_probe_log("wconnec unix(%s) len=%u -> %ld errno=%d DISPLAY=%s TMPDIR=%s",
                       path, (unsigned)len, r, err,
                       disp ? disp : "(null)", tmp ? tmp : "(null)");
    } else if (r < 0) {
        wine_probe_log("wconnec family=%d -> %ld errno=%d", addr ? addr->sa_family : -1, r, err);
    }
    if (r < 0) { errno = err; return -1; }
    errno = saved;
    return (int)r;
}

int connect(int fd, const struct sockaddr *addr, socklen_t len)
{
    return wconnec(fd, addr, len);
}


/* fd49-r8: wrappers for libX11's xcb imports (libX11 binds them from its own
 * dlopen group, so rename the dynamic strings in imagefs/usr/lib/libX11.so.6.4.0
 * to wcb_* and forward to the real libxcb functions). */
static void *get_xcb_handle(void)
{
    static void *handle;
    if (!handle) {
        handle = dlopen("libxcb.so.1", RTLD_NOW | RTLD_NOLOAD);
        if (!handle) {
            handle = dlopen("/data/user/0/com.winlator.cmod/files/imagefs/usr/lib/libxcb.so.1",
                            RTLD_NOW | RTLD_GLOBAL);
        }
        if (!handle) {
            handle = dlopen("/data/data/com.winlator.cmod/files/imagefs/usr/lib/libxcb.so.1",
                            RTLD_NOW | RTLD_GLOBAL);
        }
    }
    return handle;
}

static void *get_xcb_sym(const char *name)
{
    void *h = get_xcb_handle();
    if (!h) {
        wine_probe_log("xcb dlopen failed for %s", name);
        return NULL;
    }
    void *fn = dlsym(h, name);
    if (!fn) wine_probe_log("xcb dlsym failed for %s", name);
    return fn;
}

int wcb_parse_display(const char *name, char **host, char **protocol, int *display, int *screen)
{
    wine_probe_log("xcb_parse_display(name=%s)", name ? name : "(null)");
    int (*real_fn)(const char *, char **, char **, int *, int *) =
            (int (*)(const char *, char **, char **, int *, int *))get_xcb_sym("xcb_parse_display");
    if (!real_fn) return 0;
    errno = 0;
    int ret = real_fn(name, host, protocol, display, screen);
    int err = errno;
    wine_probe_log("xcb_parse_display(%s) -> %d errno=%d host=%s protocol=%s display=%d screen=%d",
                   name ? name : "(null)", ret, err,
                   (ret && host && *host) ? *host : "(null)",
                   (ret && protocol && *protocol) ? *protocol : "(null)",
                   (ret && display) ? *display : -999,
                   (ret && screen) ? *screen : -999);
    errno = err;
    return ret;
}

void *wcb_connect_to_display_with_auth_info(const char *displayname, void *auth_info, int *screenp)
{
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
    wine_probe_log("xcb_connect_to_display_with_auth_info(%s) -> %p errno=%d has_error=%d fd=%d",
                   displayname ? displayname : "(null)", conn, err, has_err, fd);
    errno = err;
    return conn;
}

void *wcb_connect(const char *displayname, int *screenp)
{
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
    wine_probe_log("xcb_connect(%s) -> %p errno=%d has_error=%d fd=%d",
                   displayname ? displayname : "(null)", conn, err, has_err, fd);
    errno = err;
    return conn;
}

/* fd49-r9: winex11.so imports are renamed in its .dynstr (XOpenDisplay -> wOpenDisplay,
 * XInitThreads -> wInitThreads), and libX11's getenv import is renamed (getenv -> wetenv). */
static void *get_x11_handle(void)
{
    static void *handle;
    if (!handle) {
        handle = dlopen("libX11.so.6", RTLD_NOW | RTLD_NOLOAD);
        if (!handle) {
            handle = dlopen("/data/user/0/com.winlator.cmod/files/imagefs/usr/lib/libX11.so.6",
                            RTLD_NOW | RTLD_NOLOAD);
        }
        if (!handle) {
            handle = dlopen("/data/data/com.winlator.cmod/files/imagefs/usr/lib/libX11.so.6",
                            RTLD_NOW | RTLD_NOLOAD);
        }
        if (!handle) {
            handle = dlopen("/data/user/0/com.winlator.cmod/files/imagefs/usr/lib/libX11.so.6.4.0",
                            RTLD_NOW | RTLD_NOLOAD);
        }
        if (!handle) {
            handle = dlopen("/data/data/com.winlator.cmod/files/imagefs/usr/lib/libX11.so.6.4.0",
                            RTLD_NOW | RTLD_NOLOAD);
        }
    }
    return handle;
}

static void *get_x11_sym(const char *name)
{
    void *h = get_x11_handle();
    if (!h) {
        wine_probe_log("x11 dlopen(noload) failed for %s", name);
        return NULL;
    }
    void *fn = dlsym(h, name);
    if (!fn) wine_probe_log("x11 dlsym failed for %s", name);
    return fn;
}

int wInitThreads(void)
{
    int (*real_fn)(void) = (int (*)(void))get_x11_sym("XInitThreads");
    errno = 0;
    int r = real_fn ? real_fn() : -1;
    int err = errno;
    wine_probe_log("wInitThreads -> %d errno=%d", r, err);
    errno = err;
    return r;
}

void *wOpenDisplay(const char *name)
{
    const char *disp = getenv("DISPLAY");
    const char *tmp = getenv("TMPDIR");
    wine_probe_log("wOpenDisplay(name=%s) DISPLAY=%s TMPDIR=%s", name ? name : "(null)",
                   disp ? disp : "(null)", tmp ? tmp : "(null)");
    void *(*real_fn)(const char *) = (void *(*)(const char *))get_x11_sym("XOpenDisplay");
    if (!real_fn) {
        wine_probe_log("wOpenDisplay real symbol not found");
        errno = ELIBBAD;
        return NULL;
    }
    errno = 0;
    void *d = real_fn(name);
    int err = errno;
    wine_probe_log("wOpenDisplay(%s) -> %p errno=%d", name ? name : "(null)", d, err);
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
            wine_probe_log("x11sock probe(%s) -> %d errno=%d", p, r, pe);
            if (r == 0) close(s);
            else close(s);
        } else {
            wine_probe_log("x11sock probe socket() failed errno=%d", errno);
        }
    }
    errno = err;
    return d;
}

char *wetenv(const char *name)
{
    static char *(*real_fn)(const char *);
    if (!real_fn) real_fn = (char *(*)(const char *))dlsym(RTLD_NEXT, "getenv");
    if (!real_fn) return NULL;
    char *v = real_fn(name);
    if (name && (strcmp(name, "DISPLAY") == 0 || strcmp(name, "TMPDIR") == 0 ||
                 strcmp(name, "HOME") == 0 || strcmp(name, "XAUTHORITY") == 0)) {
        wine_probe_log("getenv(%s)=%s", name, v ? v : "(null)");
    }
    return v;
}

void *XOpenDisplay(const char *name)
{
    const char *disp = getenv("DISPLAY");
    const char *tmp = getenv("TMPDIR");
    wine_probe_log("XOpenDisplay(%s) DISPLAY=%s TMPDIR=%s", name ? name : "(null)",
                   disp ? disp : "(null)", tmp ? tmp : "(null)");
    static void *(*real_fn)(const char *);
    if (!real_fn) real_fn = (void *(*)(const char *))dlsym(RTLD_NEXT, "XOpenDisplay");
    if (!real_fn) {
        wine_probe_log("XOpenDisplay real symbol not found");
        errno = ELIBBAD;
        return NULL;
    }
    errno = 0;
    void *d = real_fn(name);
    int err = errno;
    wine_probe_log("XOpenDisplay(%s) -> %p errno=%d", name ? name : "(null)", d, err);
    errno = err;
    return d;
}

/* ------------------------------------------------------------------------- */
/* posix_spawn_file_actions                                                   */
/* Android's spawn.h defines posix_spawn_file_actions_t as an opaque pointer. */
/* ------------------------------------------------------------------------- */

enum compat_action_type {
    COMPAT_ACTION_OPEN = 1,
    COMPAT_ACTION_CLOSE = 2,
    COMPAT_ACTION_DUP2 = 3,
};

struct compat_action {
    enum compat_action_type type;
    int fd;
    int new_fd;
    int flags;
    mode_t mode;
    char *path;
    struct compat_action *next;
};

struct compat_file_actions {
    struct compat_action *head;
    struct compat_action *tail;
};

typedef struct compat_file_actions *posix_spawn_file_actions_t;
typedef void *posix_spawnattr_t;

static struct compat_action *compat_action_alloc(posix_spawn_file_actions_t actions,
                                                 enum compat_action_type type)
{
    if (!actions) {
        errno = EINVAL;
        return NULL;
    }
    struct compat_action *action = calloc(1, sizeof(*action));
    if (!action) return NULL;
    action->type = type;
    if (!actions->head) {
        actions->head = actions->tail = action;
    } else {
        actions->tail->next = action;
        actions->tail = action;
    }
    return action;
}

int posix_spawn_file_actions_init(posix_spawn_file_actions_t *actions)
{
    if (!actions) return EINVAL;
    *actions = calloc(1, sizeof(struct compat_file_actions));
    return *actions ? 0 : ENOMEM;
}

int posix_spawn_file_actions_destroy(posix_spawn_file_actions_t *actions)
{
    if (!actions) return EINVAL;
    posix_spawn_file_actions_t fa = *actions;
    if (fa) {
        struct compat_action *a = fa->head;
        while (a) {
            struct compat_action *next = a->next;
            free(a->path);
            free(a);
            a = next;
        }
        free(fa);
        *actions = NULL;
    }
    return 0;
}

int posix_spawn_file_actions_addopen(posix_spawn_file_actions_t *actions, int fd,
                                     const char *path, int flags, mode_t mode)
{
    if (!actions || fd < 0 || !path) return EINVAL;
    struct compat_action *action = compat_action_alloc(*actions, COMPAT_ACTION_OPEN);
    if (!action) return ENOMEM;
    action->path = strdup(path);
    if (!action->path) {
        errno = ENOMEM;
        return ENOMEM;
    }
    action->fd = fd;
    action->flags = flags;
    action->mode = mode;
    return 0;
}

int posix_spawn_file_actions_addclose(posix_spawn_file_actions_t *actions, int fd)
{
    if (!actions || fd < 0) return EINVAL;
    struct compat_action *action = compat_action_alloc(*actions, COMPAT_ACTION_CLOSE);
    if (!action) return ENOMEM;
    action->fd = fd;
    return 0;
}

int posix_spawn_file_actions_adddup2(posix_spawn_file_actions_t *actions, int fd, int new_fd)
{
    if (!actions || fd < 0 || new_fd < 0) return EINVAL;
    struct compat_action *action = compat_action_alloc(*actions, COMPAT_ACTION_DUP2);
    if (!action) return ENOMEM;
    action->fd = fd;
    action->new_fd = new_fd;
    return 0;
}

static int compat_apply_file_actions(posix_spawn_file_actions_t actions)
{
    if (!actions) return 0;
    for (struct compat_action *a = actions->head; a; a = a->next) {
        switch (a->type) {
        case COMPAT_ACTION_OPEN: {
            int fd = open(a->path, a->flags, a->mode);
            if (fd < 0) return errno;
            if (fd != a->fd) {
                if (dup2(fd, a->fd) < 0) {
                    int err = errno;
                    close(fd);
                    return err;
                }
                close(fd);
            }
            break;
        }
        case COMPAT_ACTION_CLOSE:
            if (close(a->fd) < 0 && errno != EBADF) return errno;
            break;
        case COMPAT_ACTION_DUP2:
            if (a->fd != a->new_fd && dup2(a->fd, a->new_fd) < 0) return errno;
            break;
        default:
            return EINVAL;
        }
    }
    return 0;
}

static const char *compat_env_path(char *const envp[])
{
    if (envp) {
        for (char *const *e = envp; *e; e++) {
            if (strncmp(*e, "PATH=", 5) == 0) return *e + 5;
        }
    }
    const char *path = getenv("PATH");
    return path ? path : "/usr/bin:/bin";
}

static void compat_exec_split(char *const file, char *const argv[], char *const envp[])
{
    execve(file, argv, envp);
}

static void compat_exec_search(char *const file, char *const argv[], char *const envp[])
{
    if (strchr(file, '/')) {
        execve(file, argv, envp);
        return;
    }
    const char *path = compat_env_path(envp);
    char buf[4096];
    int saved_errno = ENOENT;
    const char *p = path;
    while (1) {
        const char *colon = strchr(p, ':');
        size_t dirlen = colon ? (size_t)(colon - p) : strlen(p);
        size_t filelen = strlen(file);
        if (dirlen + 1 + filelen + 1 <= sizeof(buf)) {
            size_t off = 0;
            if (dirlen == 0) {
                buf[off++] = '.';
            } else {
                memcpy(buf, p, dirlen);
                off = dirlen;
            }
            buf[off++] = '/';
            memcpy(buf + off, file, filelen + 1);
            execve(buf, argv, envp);
            if (errno != ENOENT && errno != ENOTDIR) saved_errno = errno;
        } else {
            saved_errno = ENAMETOOLONG;
        }
        if (!colon) break;
        p = colon + 1;
    }
    errno = saved_errno;
}

static int compat_spawn_common(pid_t *pid, const char *path, int search_path,
                               const posix_spawn_file_actions_t *actions,
                               const posix_spawnattr_t *attr,
                               char *const argv[], char *const envp[])
{
    (void)attr; /* msv1_0/ntdll pass NULL attrs */
    if (!pid) return EINVAL;
    if (!path) return EFAULT;

    /* Copy path if it aliases caller memory; path is read before fork in parent. */
    char pathbuf[4096];
    if (strlen(path) + 1 > sizeof(pathbuf)) return ENAMETOOLONG;
    memcpy(pathbuf, path, strlen(path) + 1);

    posix_spawn_file_actions_t fa = actions ? *actions : NULL;

    int errpipe[2];
    if (pipe2(errpipe, O_CLOEXEC) < 0) return errno;

    pid_t child = fork();
    if (child < 0) {
        int err = errno;
        close(errpipe[0]);
        close(errpipe[1]);
        return err;
    }
    if (child == 0) {
        close(errpipe[0]);
        int err = compat_apply_file_actions(fa);
        if (err == 0) {
            if (search_path)
                compat_exec_search(pathbuf, argv, envp);
            else
                compat_exec_split(pathbuf, argv, envp);
            err = errno;
        }
        /* Report exec/action failure to parent through the CLOEXEC pipe. */
        ssize_t ignored = write(errpipe[1], &err, sizeof(err));
        (void)ignored;
        _exit(127);
    }

    close(errpipe[1]);
    int child_errno = 0;
    ssize_t n;
    do {
        n = read(errpipe[0], &child_errno, sizeof(child_errno));
    } while (n < 0 && errno == EINTR);
    close(errpipe[0]);

    if (n > 0) {
        int status;
        while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
        return child_errno ? child_errno : EIO;
    }
    if (n < 0) {
        int err = errno;
        /* The child may already have execed; return the read error only if
         * no exec succeeded, but EOF is the normal success path. */
        return err;
    }
    *pid = child;
    return 0;
}

int posix_spawn(pid_t *pid, const char *path,
                const posix_spawn_file_actions_t *actions,
                const posix_spawnattr_t *attr,
                char *const argv[], char *const envp[])
{
    return compat_spawn_common(pid, path, 0, actions, attr, argv, envp);
}

int posix_spawnp(pid_t *pid, const char *file,
                 const posix_spawn_file_actions_t *actions,
                 const posix_spawnattr_t *attr,
                 char *const argv[], char *const envp[])
{
    return compat_spawn_common(pid, file, 1, actions, attr, argv, envp);
}

/* ------------------------------------------------------------------------- */
/* fd49-r14: remaining API 28 (LIBC_P) / API 29 (LIBC_Q) / API 30 (LIBC_R)   */
/* symbols needed by imagefs libXext/libX11 (reallocarray@LIBC_Q) and glib.  */
/* ------------------------------------------------------------------------- */

struct compat_spawnattr {
    short flags;
    sigset_t sigdefault;
};

int posix_spawnattr_init(posix_spawnattr_t *attr)
{
    if (!attr) return EINVAL;
    struct compat_spawnattr *a = calloc(1, sizeof(*a));
    if (!a) return ENOMEM;
    *attr = a;
    return 0;
}

int posix_spawnattr_destroy(posix_spawnattr_t *attr)
{
    if (!attr) return EINVAL;
    free(*attr);
    *attr = NULL;
    return 0;
}

int posix_spawnattr_setflags(posix_spawnattr_t *attr, short flags)
{
    if (!attr || !*attr) return EINVAL;
    ((struct compat_spawnattr *)*attr)->flags = flags;
    return 0;
}

int posix_spawnattr_setsigdefault(posix_spawnattr_t *attr, const sigset_t *sigset)
{
    if (!attr || !*attr || !sigset) return EINVAL;
    ((struct compat_spawnattr *)*attr)->sigdefault = *sigset;
    return 0;
}

int pthread_attr_setinheritsched(pthread_attr_t *attr, int inheritsched)
{
    (void)attr;
    (void)inheritsched;
    return 0;
}

int pthread_mutexattr_setprotocol(pthread_mutexattr_t *attr, int protocol)
{
    (void)attr;
    (void)protocol;
    return 0;
}

ssize_t getrandom(void *buf, size_t buflen, unsigned int flags);

int getentropy(void *buf, size_t len)
{
    if (len > 256) {
        errno = EIO;
        return -1;
    }
    if (!buf && len) {
        errno = EFAULT;
        return -1;
    }
    ssize_t r = getrandom(buf, len, 0);
    if (r != (ssize_t)len) {
        if (r >= 0) errno = EIO;
        return -1;
    }
    return 0;
}

void endprotoent(void)
{
}

void __fseterr(FILE *fp)
{
    (void)fp;
}

void *reallocarray(void *ptr, size_t nmemb, size_t size)
{
    if (size && nmemb > (size_t)-1 / size) {
        errno = ENOMEM;
        return NULL;
    }
    return realloc(ptr, nmemb * size);
}

/* ------------------------------------------------------------------------- */
/* getrandom (API 28)                                                         */
/* ------------------------------------------------------------------------- */

#ifndef __NR_getrandom
#if defined(__aarch64__)
#define __NR_getrandom 278
#elif defined(__arm__)
#define __NR_getrandom 384
#else
#define __NR_getrandom 318
#endif
#endif

static long compat_syscall3(long n, long a1, long a2, long a3)
{
#if defined(__aarch64__)
    register long x8 __asm__("x8") = n;
    register long x0 __asm__("x0") = a1;
    register long x1 __asm__("x1") = a2;
    register long x2 __asm__("x2") = a3;
    __asm__ volatile("svc #0"
                     : "+r"(x0)
                     : "r"(x8), "r"(x1), "r"(x2)
                     : "memory", "cc");
    return x0;
#else
    return syscall(n, a1, a2, a3);
#endif
}

ssize_t getrandom(void *buf, size_t buflen, unsigned int flags)
{
    if (!buf) {
        errno = EFAULT;
        return -1;
    }
    unsigned char *out = buf;
    size_t done = 0;
    while (done < buflen) {
        long r = compat_syscall3(__NR_getrandom, (long)(out + done),
                                 (long)(buflen - done), (long)flags);
        if (r < 0) {
            long err = -r;
            if (err == EINTR && !(flags & 1 /* GRND_NONBLOCK */)) continue;
            if (err == ENOSYS) goto fallback;
            errno = (int)err;
            return -1;
        }
        if (r == 0) break;
        done += (size_t)r;
        if (flags & 1) break;
    }
    return (ssize_t)done;

fallback: {
        int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
        if (fd < 0) return -1;
        while (done < buflen) {
            ssize_t r = read(fd, out + done, buflen - done);
            if (r < 0) {
                if (errno == EINTR) continue;
                int err = errno;
                close(fd);
                errno = err;
                return -1;
            }
            if (r == 0) break;
            done += (size_t)r;
        }
        close(fd);
        return (ssize_t)done;
    }
}

/* ------------------------------------------------------------------------- */
/* memfd_create (weak reference in Wine, API 30)                              */
/* ------------------------------------------------------------------------- */

#ifndef __NR_memfd_create
#if defined(__aarch64__)
#define __NR_memfd_create 279
#elif defined(__arm__)
#define __NR_memfd_create 385
#else
#define __NR_memfd_create 319
#endif
#endif

static long compat_syscall2(long n, long a1, long a2)
{
#if defined(__aarch64__)
    register long x8 __asm__("x8") = n;
    register long x0 __asm__("x0") = a1;
    register long x1 __asm__("x1") = a2;
    __asm__ volatile("svc #0"
                     : "+r"(x0)
                     : "r"(x8), "r"(x1)
                     : "memory", "cc");
    return x0;
#else
    return syscall(n, a1, a2);
#endif
}

int memfd_create(const char *name, unsigned int flags)
{
    if (!name) {
        errno = EINVAL;
        return -1;
    }
    long r = compat_syscall2(__NR_memfd_create, (long)name, (long)flags);
    if (r < 0) {
        errno = (int)(-r);
        return -1;
    }
    return (int)r;
}