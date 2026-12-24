/*
 * mst2-cluster-nav - phone navigation on the MQB instrument cluster.
 * Copyright (c) 2026 Anton Perk. CC BY-NC-SA 4.0, see LICENSE and NOTICE.
 *
 * Shared plumbing of the pass-through hooks (include/mcn_hook.h): finding the real function and
 * logging to the service's stdout, which the unit's launcher logs under the service name, and
 * the datagram link to the HMI bundle, and the switch that turns every hook into a pass-through.
 */
#include "mcn_qnx.h"
#include "mcn_hook.h"

static int own_process(void);

static volatile int mcn_on; /* the last mcn_active verdict: the log goes to storage too */

/* One finished line into the log files: RAM always (MCN_LOG_MAX), storage while the mod is on. */
static void put_line(const char *line, int n)
{
    int fd = open(MCN_LOG_FILE, O_WRONLY | O_CREAT | O_APPEND, 0666);

    if (fd >= 0) {
        if (lseek(fd, 0, SEEK_END) < MCN_LOG_MAX) {
            write(fd, line, (size_t)n);
        }
        close(fd);
    }
    if (!mcn_on) {
        return;
    }
    fd = open(MCN_PLOG_MARK, O_WRONLY | O_CREAT | O_EXCL, 0666);
    if (fd >= 0) {
        /* First on this boot: the boot so far, this line included, from the RAM log. */
        char buf[512];
        int in, out, got, total = 0;

        close(fd);
        unlink(MCN_PLOG ".old.1");
        rename(MCN_PLOG ".1", MCN_PLOG ".old.1");
        rename(MCN_PLOG, MCN_PLOG ".old");
        in = open(MCN_LOG_FILE, O_RDONLY);
        out = open(MCN_PLOG, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        while (in >= 0 && out >= 0 && total < MCN_PLOG_MAX &&
               (got = (int)read(in, buf, sizeof(buf))) > 0) {
            write(out, buf, (size_t)got);
            total += got;
        }
        if (in >= 0) {
            close(in);
        }
        if (out >= 0) {
            close(out);
        }
        if (in >= 0) {
            return;
        }
    }
    fd = open(MCN_PLOG, O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd >= 0 && lseek(fd, 0, SEEK_END) >= MCN_PLOG_MAX) {
        /* Full: it becomes ".1" (the one before goes), the newest lines go on in a new file.
         * ponytail: two parts rotating at once may lose one ".1"; a lock if that ever matters. */
        close(fd);
        rename(MCN_PLOG, MCN_PLOG ".1");
        fd = open(MCN_PLOG, O_WRONLY | O_CREAT | O_APPEND, 0666);
    }
    if (fd >= 0) {
        write(fd, line, (size_t)n);
        close(fd);
    }
}


static void put(const char *a, const char *b)
{
    char line[320];
    int n = snprintf(line, sizeof(line), "%u %s: %s%s\n", mcn_now_ms(), mcn_component, a, b);

    if (n <= 0) {
        return;
    }
    if (n >= (int)sizeof(line)) {
        n = sizeof(line) - 1;
        line[n - 1] = '\n';
    }
    put_line(line, n);
}

static void log_line(const char *a, const char *b)
{
    if (!own_process()) {
        return; /* a child's stdout may be a pipe its parent parses */
    }
    write(1, "[mst2-cluster-nav] ", 19);
    write(1, a, strlen(a));
    write(1, b, strlen(b));
    write(1, "\n", 1);
    put(a, b);
}

void mcn_capture(const char *a, const char *b)
{
    if (own_process()) {
        put(a, b);
    }
}

void mcn_log(const char *msg)
{
    log_line(msg, "");
}

void mcn_log2(const char *a, const char *b)
{
    log_line(a, b);
}

void (*mcn_first_call)(void);
static int first_called;

void *mcn_hook_enter(struct mcn_hook *hook)
{
    /* The worker only for a running mod, in its own service: a spawn reaches SAL's hooks with
     * no phone, and every child of SAL inherits its LD_PRELOAD. */
    if (mcn_first_call && !first_called && mcn_active() &&
        !__sync_lock_test_and_set(&first_called, 1)) {
        mcn_first_call();
    }
    if (!hook->real) {
        void *lib = dlopen(hook->lib, RTLD_LAZY | RTLD_GLOBAL);
        hook->real = lib ? dlsym(lib, hook->name) : NULL;
        if (!hook->real) {
            mcn_log2("cannot resolve the real ", hook->name);
            abort();
        }
    }
    if (hook->calls < 3) {
        hook->calls++;
        mcn_log2("call ", hook->name);
    }
    return hook->real;
}

void mcn_link_send(const char *text)
{
    static int fd = -1;
    struct sockaddr_in to;

    if (fd < 0) {
        fd = socket(AF_INET, SOCK_DGRAM, 0);
    }
    memset(&to, 0, sizeof(to));
    to.sin_len = sizeof(to);
    to.sin_family = AF_INET;
    to.sin_port = mcn_htons(MCN_LINK_PORT);
    to.sin_addr = 0x0100007fu; /* 127.0.0.1, network order on little-endian ARM */
    if (fd >= 0) {
        sendto(fd, text, strlen(text), 0, &to, sizeof(to));
    }
}

static int exists(const char *path)
{
    int fd = open(path, O_RDONLY);

    if (fd < 0) {
        return 0;
    }
    close(fd);
    return 1;
}

#ifndef O_TRUNC
#define O_TRUNC 0x0200 /* QNX <fcntl.h> */
#endif
#define CLOCK_WALL 0       /* CLOCK_REALTIME */
#define FIRST_SET_CLOCK 1388534400L /* 2014 UTC, past QNX's cold-start year (runHMI.block) */
#define CRASH_WINDOW_S 180 /* a busy mark younger than this at start: the last run died busy */
#define STRIKES_OFF 3 /* in a row: a reset loop gets there in minutes, quick switch-offs not */

static int component_off, busy_count;
static unsigned busy_ms;

static long wall_s(void)
{
    struct timespec t;

    clock_gettime(CLOCK_WALL, &t);
    return t.tv_sec;
}

/* MCN_DIR/<what>-<component>: one decimal number, 0 when missing. */
static void state_path(char *buf, unsigned n, const char *what)
{
    snprintf(buf, n, "%s/%s-%s", MCN_DIR, what, mcn_component);
}

static long state_read(const char *what)
{
    char path[96], text[16] = { 0 };
    long v = 0;
    int fd, i;

    state_path(path, sizeof(path), what);
    fd = open(path, O_RDONLY);
    if (fd < 0) {
        return 0;
    }
    read(fd, text, sizeof(text) - 1);
    close(fd);
    for (i = 0; text[i] >= '0' && text[i] <= '9'; i++) {
        v = v * 10 + (text[i] - '0');
    }
    return v;
}

static void state_write(const char *what, long v)
{
    char path[96], text[16];
    int fd, n;

    state_path(path, sizeof(path), what);
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd >= 0) {
        n = snprintf(text, sizeof(text), "%ld\n", v);
        write(fd, text, (size_t)n);
        close(fd);
    }
}

/* One line in MCN_DIR/history, which survives a reset (runHMI.block rotates it, GEM shows it). */
static void history(const char *what, long n)
{
    char line[96];
    int fd = open(MCN_DIR "/history", O_WRONLY | O_CREAT | O_APPEND, 0666), len;

    if (fd >= 0) {
        len = snprintf(line, sizeof(line), "%ld %s: %s %ld\n", wall_s(), mcn_component, what, n);
        if (len > 0 && len < (int)sizeof(line)) {
            write(fd, line, (size_t)len);
        }
        close(fd);
    }
}

void mcn_guard_init(void)
{
    long busy, now, strikes;

    if (state_read("off")) {
        component_off = 1;
        mcn_log("off after repeated crashes; GEM Install turns it on again");
        return;
    }
    busy = state_read("busy");
    now = wall_s();
    if (busy >= FIRST_SET_CLOCK && now > busy && now - busy < CRASH_WINDOW_S) {
        /* The service died while the mod was working and the unit came straight back. */
        strikes = state_read("strikes") + 1;
        state_write("strikes", strikes);
        mcn_log("the last run ended while busy (crash suspected)");
        history("ended while busy, in a row:", strikes);
        if (strikes >= STRIKES_OFF) {
            history("off after repeated crashes, strikes", strikes);
            state_write("off", 1);
            component_off = 1;
            mcn_log("off after repeated crashes; GEM Install turns it on again");
        }
    } else if (state_read("strikes")) {
        /* A stale mark or an unset clock breaks the sequence of suspected crashes. */
        state_write("strikes", 0);
    }
    state_write("busy", 0);
}

/*
 * Nesting-safe: several callers (SAL's CarPlay stream, Android Auto, mm-ipod's library) bracket
 * their work in pairs; the mark is written on 0 -> 1 and cleared on 1 -> 0, an unmatched end is
 * ignored. ponytail: the two file writes are not ordered against each other, so a 1 -> 0 racing
 * a new 0 -> 1 may clear a fresh mark; mcn_busy_tick writes it again within a minute.
 */
void mcn_busy(int on)
{
    int n;

    if (on) {
        if (__sync_fetch_and_add(&busy_count, 1) == 0) {
            busy_ms = mcn_now_ms();
            state_write("busy", wall_s());
        }
        return;
    }
    do {
        n = busy_count;
        if (n <= 0) {
            return;
        }
    } while (!__sync_bool_compare_and_swap(&busy_count, n, n - 1));
    if (n == 1) {
        /* A clean end: earlier suspicions were not ours. */
        state_write("busy", 0);
        state_write("strikes", 0);
    }
}

void mcn_busy_tick(void)
{
    if (busy_count > 0 && mcn_now_ms() - busy_ms >= 60000) {
        busy_ms = mcn_now_ms();
        state_write("busy", wall_s());
    }
}

/*
 * Whether runHMI.sh still carries the mod's block. A tool that copies an older runHMI.sh back
 * (the MIB STD2 Toolbox's "Disable dual navigation") or a firmware update drops it while
 * cpu.conf keeps preloading us: the mod is then off, as after Uninstall.
 */
static int hmi_block(void)
{
    static const char mark[] = "\n" MCN_HMI_BLOCK;
    enum { KEEP = sizeof(mark) - 2, CHUNK = 512 };
    char buf[KEEP + CHUNK];
    int fd = open(MCN_HMI_SH, O_RDONLY), n, i, have = 1;

    if (fd < 0) {
        return 0;
    }
    buf[0] = '\n'; /* the marker may start the file */
    while ((n = read(fd, buf + have, CHUNK)) > 0) {
        have += n;
        for (i = 0; i + KEEP + 1 <= have; i++) {
            if (!memcmp(buf + i, mark, KEEP + 1)) {
                close(fd);
                return 1;
            }
        }
        if (have > KEEP) {
            memcpy(buf, buf + have - KEEP, KEEP);
            have = KEEP;
        }
    }
    close(fd);
    return 0;
}

/* MCN_DIR/trial turned into MCN_TRIAL_MARK by the first part that sees it (mcn_hook.h). */
static int trial_boot(void)
{
    int fd;

    if (exists(MCN_TRIAL_MARK)) {
        return 1;
    }
    if (!exists(MCN_DIR "/trial") || exists(MCN_ARMED_MARK)) {
        return 0;
    }
    fd = open(MCN_TRIAL_MARK, O_WRONLY | O_CREAT, 0666);
    if (fd >= 0) {
        close(fd);
        unlink(MCN_DIR "/trial");
        mcn_log("trial boot: the trial is taken");
    }
    return 1;
}

/*
 * Whether this process is the service the library was made for (mcn_own_process, each part).
 * cpu.conf's LD_PRELOAD is inherited by every child the service starts (popen shells, helpers);
 * there the hooks pass every call through and write nothing at all. Decided once, on the first
 * use; a log line from inside the decision is dropped.
 */
static int own_process(void)
{
    static volatile int own = -1;

    if (own < 0) {
        own = 0;
        own = mcn_own_process() ? 1 : 0;
    }
    return own;
}

int mcn_main_exports(const char *symbol)
{
    /* A real handle: QNX's special dlsym handles are caller-sensitive. procfs is no way to
     * tell: /proc/<pid>/exefile reads empty on this unit (mQbEMU). */
    void *main_image = dlopen(NULL, RTLD_LAZY);

    return main_image && dlsym(main_image, symbol);
}

/*
 * What DT_INIT may not do (it runs in every child too): the load note and the crash guard. Any
 * other thread arriving meanwhile waits for the guard's verdict (component_off).
 */
static void start_once(void)
{
    static int started;
    static volatile int ready;

    if (!__sync_lock_test_and_set(&started, 1)) {
        mcn_log2(mcn_component, " hooks loaded");
        mcn_guard_init();
        ready = 1;
    }
    while (!ready) {
        usleep(1000);
    }
}

int mcn_active(void)
{
    static unsigned checked_ms;
    static int active, said = -1, registered = -1;
    unsigned now = mcn_now_ms();

    if (!own_process()) {
        return 0;
    }
    start_once();
    if (component_off) {
        return 0;
    }
    if (registered < 0) {
        registered = hmi_block();
        if (!registered) {
            mcn_log("off: " MCN_HMI_SH " has no mod block (uninstalled, restored by another tool "
                    "or updated): stock behaviour");
        }
    }
    if (!registered) {
        return 0;
    }
    if (said < 0 || now - checked_ms >= 2000) {
        checked_ms = now;
        char kill[] = "/media/mp000/mst2-cluster-nav-disable";
        int i;

        active = 1;
        for (i = 0; i < 10 && active; i++) {
            kill[11] = (char)('0' + i); /* the card mounter's /media/mp000 .. mp009 */
            active = !exists(kill);
        }
        /* The kill switch and the guard first: neither may use up the trial. */
        active = active && !exists(MCN_OFF_MARK) &&
                 (exists(MCN_DIR "/enabled") || exists(MCN_BOOT_MARK) || trial_boot());
        mcn_on = active;
        if (active != said) {
            said = active;
            mcn_log(active ? "active" : "off: disabled or SD card kill switch, stock behaviour");
        }
    }
    return active;
}
