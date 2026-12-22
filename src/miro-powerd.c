#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <grp.h>
#include <limits.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PID_FILE "/tmp/miro-powerd.pid"
#define LOCK_PID_FILE "/tmp/miro-lock.pid"
#define LOCK_STATE_FILE "/tmp/miro-lock.state"
#define LOCK_SLEEP_FILE "/tmp/miro-lock.sleeping"
#define CONF_FILE "/etc/miro-powerd.conf"
#define KEEP_AWAKE_FILE "/etc/miro-keep-awake"
#define BL_PATH "/sys/class/backlight/msmfb_bl0/brightness"
#define LED_PATH "/sys/class/led/fih_led/control"
#define JACK_PATH "/sys/class/switch/h2w/state"
#define BAT_CAP_PATH "/sys/class/power_supply/battery/capacity"
#define BAT_STATUS_PATH "/sys/class/power_supply/battery/status"
#define USB_ONLINE_PATH "/sys/class/power_supply/usb/online"
#define AC_ONLINE_PATH "/sys/class/power_supply/ac/online"
#define SESSION_UID 10000
#define VOL_MIN (-50)
#define VOL_MAX 16
#define VOL_STEP 4
#define BEZEL_Y_THRESHOLD 1030
#define LOCK_TIMEOUT_MS 1500
#define LOCK_POLL_MS 20
#define POWER_HOLD_MS 1000

#define log(...) do { fprintf(stderr, "[miro-powerd] " __VA_ARGS__); fputc('\n', stderr); } while (0)

/* The Miro's 32-bit evdev ABI, regardless of the libc time_t width. */
struct evdev_event {
    uint32_t sec, usec;
    uint16_t type, code;
    int32_t value;
};
_Static_assert(sizeof(struct evdev_event) == 16, "32-bit evdev event layout");

typedef int64_t millis;

struct config {
    int idle_timeout, idle_timeout_usb, dim_before_sleep, dim_brightness;
    int led_battery, vkeys_enabled, blank_when_keep_awake;
};

struct input_device { char path[PATH_MAX], name[128]; };
enum vkey { NO_KEY, BACK, HOME, MENU };
struct touch {
    bool have_x, have_y, have_pressure, dropped;
    int x, y, pressure;
    enum vkey key;
    int key_x, key_y;
    millis started;
};

enum { SIG_FD, POWER_FD, VOLUME_FD, TOUCH_FD, FD_COUNT };
enum { AUDIO_JOB, PRESENTATION_JOB, POWER_MENU_JOB, VKEY_JOB, JOB_COUNT = VKEY_JOB + 12 };
struct child { pid_t pid; int output; millis deadline; };
enum audio_op { ROUTE, DEVICE_VOLUME, READ_PCM, WRITE_PCM };
struct audio {
    enum audio_op op;
    int volume, writing_volume;
    bool jack, routing_jack, route_pending, route_second;
    bool read_started, volume_touched, volume_pending;
};

struct daemon {
    struct config config;
    struct stat config_stat;
    bool keep_awake, allow_blank, sleeping, dimmed, power_pressed, power_held;
    int saved_bl, pre_dim_bl, led_state;
    millis press_time, last_toggle, last_activity, last_vkey;
    millis config_check, idle_check, jack_check, led_check;
    pid_t awaiting_lock;
    millis lock_deadline;
    struct audio audio;
    struct touch touch;
    struct pollfd fds[FD_COUNT];
    struct child children[JOB_COUNT];
};

static volatile sig_atomic_t signal_fd = -1;
static volatile sig_atomic_t quitting;

static millis monotonic_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (millis)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static char *trim(char *s)
{
    while (isspace((unsigned char)*s)) ++s;
    char *end = s + strlen(s);
    while (end > s && isspace((unsigned char)end[-1])) --end;
    *end = '\0';
    return s;
}

static bool number(const char *s, int *out)
{
    char *end;
    errno = 0;
    long n = strtol(s, &end, 10);
    if (end == s || *end || errno || n < INT_MIN || n > INT_MAX) return false;
    *out = (int)n;
    return true;
}

static char *read_text(const char *path, char *buf, size_t size)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
    if (fd < 0) return NULL;
    ssize_t n;
    do { n = read(fd, buf, size - 1); } while (n < 0 && errno == EINTR);
    close(fd);
    if (n < 0 || (size_t)n == size - 1 || memchr(buf, '\0', (size_t)n)) return NULL;
    buf[n] = '\0';
    return trim(buf);
}

static bool text_is(const char *path, const char *want)
{
    char buf[64];
    const char *s = read_text(path, buf, sizeof(buf));
    return s && strcmp(s, want) == 0;
}

static int read_int(const char *path, int fallback)
{
    char buf[64];
    const char *s = read_text(path, buf, sizeof(buf));
    int n;
    return s && number(s, &n) ? n : fallback;
}

static pid_t read_pid(const char *path)
{
    int n = read_int(path, 0);
    return n > 1 ? (pid_t)n : 0;
}

static bool write_text(const char *path, const char *text, int flags)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW | O_TRUNC | flags, 0644);
    if (fd >= 0) {
        size_t len = strlen(text);
        ssize_t n;
        do { n = write(fd, text, len); } while (n < 0 && errno == EINTR);
        int saved = n < 0 ? errno : EIO;
        if (close(fd) == 0 && n >= 0 && (size_t)n == len) return true;
        if (n < 0 || (size_t)n != len) errno = saved;
    }
    log("write %s failed: %s", path, strerror(errno));
    return false;
}

static bool brightness(int value)
{
    char text[32];
    snprintf(text, sizeof(text), "%d\n", value);
    return write_text(BL_PATH, text, 0);
}

static int current_brightness(int fallback)
{
    int value = read_int(BL_PATH, fallback);
    return value > 0 ? value : fallback;
}

static int visible_brightness(int value) { return value >= 10 ? value : 127; }

static struct config load_config(void)
{
    struct config cfg = {120, 300, 15, 18, 1, 1, 0};
    const struct { const char *key; int *value; } options[] = {
        {"IDLE_TIMEOUT", &cfg.idle_timeout}, {"IDLE_TIMEOUT_USB", &cfg.idle_timeout_usb},
        {"DIM_BEFORE_SLEEP", &cfg.dim_before_sleep}, {"DIM_BRIGHTNESS", &cfg.dim_brightness},
        {"LED_BATTERY", &cfg.led_battery}, {"VKEYS_ENABLED", &cfg.vkeys_enabled},
        {"BLANK_WHEN_KEEP_AWAKE", &cfg.blank_when_keep_awake},
    };
    FILE *f = fopen(CONF_FILE, "re");
    if (!f) return cfg;
    char *line = NULL;
    size_t cap = 0;
    while (getline(&line, &cap, f) >= 0) {
        char *end = strchr(line, '#');
        if (end) *end = '\0';
        char *value = strchr(line, '=');
        if (!value) continue;
        *value++ = '\0';
        char *key = trim(line);
        for (size_t i = 0; i < sizeof(options) / sizeof(*options); ++i) {
            if (strcasecmp(key, options[i].key) == 0) {
                number(trim(value), options[i].value);
                break;
            }
        }
    }
    free(line);
    fclose(f);
    return cfg;
}

static bool power_key_capable(char *caps)
{
    unsigned long ring[4];
    size_t n = 0;
    for (char *word = strtok(caps, " \t\r\n"); word; word = strtok(NULL, " \t\r\n")) {
        char *end;
        errno = 0;
        unsigned long bits = strtoul(word, &end, 16);
        if (*end || errno) return false;
        ring[n++ % 4] = bits;
    }
    return n >= 4 && (ring[n % 4] & (1UL << (KEY_POWER % 32)));
}

static struct input_device find_input(const glob_t *events, const char *want, const char *fallback, bool power)
{
    struct input_device dev;
    for (int pass = 0; pass <= power; ++pass) {
        for (size_t i = 0; i < events->gl_pathc; ++i) {
            const char *dir = events->gl_pathv[i];
            char path[PATH_MAX], buf[128];
            snprintf(path, sizeof(path), "%s/device/%s", dir, pass ? "capabilities/key" : "name");
            char *value = read_text(path, buf, sizeof(buf));
            if (!value || !(pass ? power_key_capable(value) : strstr(value, want) != NULL)) continue;
            const char *base = strrchr(dir, '/');
            snprintf(dev.path, sizeof(dev.path), "/dev/input/%s", base + 1);
            if (access(dev.path, F_OK) == 0) {
                snprintf(dev.name, sizeof(dev.name), "%s", pass ? "keycap-116" : value);
                return dev;
            }
        }
    }
    snprintf(dev.path, sizeof(dev.path), "%s", fallback);
    strcpy(dev.name, "fallback");
    return dev;
}

static pid_t proc_pid(const char *name)
{
    int n;
    return isdigit((unsigned char)name[0]) && number(name, &n) && n > 1 ? (pid_t)n : 0;
}

static void signal_refresher(int sig)
{
    DIR *proc = opendir("/proc");
    if (!proc) return;
    struct dirent *entry;
    while ((entry = readdir(proc))) {
        pid_t pid = proc_pid(entry->d_name);
        if (!pid) continue;
        char path[64], exe[PATH_MAX];
        snprintf(path, sizeof(path), "/proc/%ld/exe", (long)pid);
        ssize_t n = readlink(path, exe, sizeof(exe) - 1);
        if (n <= 0 || (size_t)n == sizeof(exe) - 1) continue;
        exe[n] = '\0';
        const char *base = strrchr(exe, '/');
        if (base && strcmp(base + 1, "msm-fb-refresher") == 0) kill(pid, sig);
    }
    closedir(proc);
}

static bool signal_lock(int sig)
{
    pid_t pid = read_pid(LOCK_PID_FILE);
    return pid && kill(pid, sig) == 0;
}

static void update_led(struct daemon *d, bool force)
{
    if (!d->config.led_battery) return;
    enum { OFF, CHG_LOW, CHG_MID, CHG_FULL, DIS_LOW };
    static const char *const labels[] = {"off", "chg_low", "chg_mid", "chg_full", "dis_low"};
    static const char *const cmds[][3] = {
        {"01 0 0\n", "01 1 0\n", "01 2 0\n"},
        {"01 2 0\n", "01 1 0\n", "01 0 1\n"},
        {"01 2 0\n", "01 0 1\n", "01 1 1\n"},
        {"01 2 0\n", "01 0 0\n", "01 1 1\n"},
        {"01 2 0\n", "01 1 0\n", "02 0 1\n"},
    };
    char buf[64];
    int cap = read_int(BAT_CAP_PATH, 100), state = OFF;
    const char *status = read_text(BAT_STATUS_PATH, buf, sizeof(buf));
    if (status && strcmp(status, "Full") == 0) state = CHG_FULL;
    else if (status && strcmp(status, "Charging") == 0)
        state = cap >= 90 ? CHG_FULL : cap < 15 ? CHG_LOW : CHG_MID;
    else if (cap <= 15) state = DIS_LOW;
    if (force || state != d->led_state) {
        for (int i = 0; i < 3; ++i) write_text(LED_PATH, cmds[state][i], 0);
        d->led_state = state;
        log("led battery state -> %s", labels[state]);
    }
}

static bool read_jack(void)
{
    char buf[64];
    const char *state = read_text(JACK_PATH, buf, sizeof(buf));
    return state && strcmp(state, "0") != 0;
}

static bool external_power(void) { return text_is(USB_ONLINE_PATH, "1") || text_is(AC_ONLINE_PATH, "1"); }

/* Only a genuine :0 XFCE session may supply a bus address; never autolaunch. */
static bool set_session_bus(void)
{
    static const char key[] = "DBUS_SESSION_BUS_ADDRESS";
    DIR *proc = opendir("/proc");
    if (!proc) return false;
    struct dirent *entry;
    char *env = NULL;
    size_t cap = 0;
    bool found = false;
    while ((entry = readdir(proc))) {
        pid_t pid = proc_pid(entry->d_name);
        if (!pid) continue;
        char path[64];
        snprintf(path, sizeof(path), "/proc/%ld/comm", (long)pid);
        if (!text_is(path, "xfce4-session")) continue;
        snprintf(path, sizeof(path), "/proc/%ld/environ", (long)pid);
        FILE *f = fopen(path, "re");
        if (!f) continue;
        struct stat st;
        bool display = false, bus = false;
        if (fstat(fileno(f), &st) == 0 && st.st_uid == SESSION_UID) {
            while (getdelim(&env, &cap, '\0', f) >= 0) {
                if (strcmp(env, "DISPLAY=:0") == 0) display = true;
                else if (strncmp(env, key, sizeof(key) - 1) == 0 && env[sizeof(key) - 1] == '=') {
                    const char *address = env + sizeof(key);
                    if (*address && strncmp(address, "autolaunch:", 11) != 0 && !strstr(address, ";autolaunch:"))
                        bus = setenv(key, address, 1) == 0;
                }
                if (display && bus) break;
            }
        }
        fclose(f);
        if (display && bus) { found = true; break; }
    }
    free(env);
    closedir(proc);
    return found;
}

enum command_env { SYSTEM_ENV, X11_ENV, XFCE_ENV };

static bool start_child(struct child *job, char *const argv[], enum command_env env, bool capture, millis limit)
{
    int pipefd[2] = {-1, -1};
    if (capture) {
        if (pipe2(pipefd, O_CLOEXEC) < 0) return false;
        if (fcntl(pipefd[0], F_SETFL, O_NONBLOCK) < 0) {
            close(pipefd[0]);
            close(pipefd[1]);
            return false;
        }
    }
    pid_t pid = fork();
    if (!pid) {
        if (setpgid(0, 0) < 0) _exit(126);
        int null = open("/dev/null", O_RDWR | O_CLOEXEC);
        if (null < 0 || dup2(null, STDIN_FILENO) < 0 || dup2(null, STDERR_FILENO) < 0 ||
            dup2(capture ? pipefd[1] : null, STDOUT_FILENO) < 0) _exit(126);
        close(null);
        if (capture) { close(pipefd[0]); close(pipefd[1]); }
        if (env != SYSTEM_ENV) {
            if (clearenv() < 0 || setenv("DISPLAY", ":0", 1) < 0 || setenv("HOME", "/home/user", 1) < 0 ||
                setenv("USER", "user", 1) < 0 || setenv("LOGNAME", "user", 1) < 0 ||
                setenv("XDG_CONFIG_HOME", "/home/user/.config", 1) < 0 ||
                setenv("XDG_RUNTIME_DIR", "/tmp/runtime-user", 1) < 0 ||
                setenv("PATH", "/usr/local/bin:/usr/bin:/bin", 1) < 0) _exit(126);
            if (env == XFCE_ENV && !set_session_bus()) _exit(125);
            if (setgroups(0, NULL) < 0 || setgid(SESSION_UID) < 0 || setuid(SESSION_UID) < 0) _exit(126);
        }
        execvp(argv[0], argv);
        _exit(127);
    }
    if (capture) close(pipefd[1]);
    if (pid < 0) {
        if (capture) close(pipefd[0]);
        return false;
    }
    /* Also set the group in the parent, so early cancellation can kill it. */
    setpgid(pid, pid);
    *job = (struct child){pid, pipefd[0], limit ? monotonic_ms() + limit : 0};
    return true;
}

static void stop_child(struct child *job)
{
    if (kill(-job->pid, SIGKILL) < 0) kill(job->pid, SIGKILL);
    if (job->output >= 0) close(job->output);
    job->pid = 0;
}

static void run_audio(struct daemon *d)
{
    if (d->children[AUDIO_JOB].pid) return;
    struct audio *a = &d->audio;
    char arg[32];
    char *argv[] = {"amixer", "-c", "0", "cset", NULL, arg, NULL};
    if (a->route_second) {
        a->route_second = false;
        a->op = DEVICE_VOLUME;
        argv[4] = "name=Device Volume";
        snprintf(arg, sizeof(arg), "%d,6", a->routing_jack ? 3 : 6);
    } else if (a->route_pending) {
        a->route_pending = false;
        a->routing_jack = a->jack;
        a->op = ROUTE;
        argv[4] = "name=device";
        snprintf(arg, sizeof(arg), "%d,0,1", a->routing_jack ? 3 : 6);
    } else if (!a->read_started) {
        a->read_started = true;
        a->op = READ_PCM;
        argv[3] = "cget";
        argv[4] = "name=PCM Playback Volume";
        argv[5] = NULL;
    } else if (a->volume_pending) {
        a->volume_pending = false;
        a->writing_volume = a->volume;
        a->op = WRITE_PCM;
        argv[4] = "name=PCM Playback Volume";
        snprintf(arg, sizeof(arg), "%d", a->writing_volume);
    } else return;
    if (!start_child(&d->children[AUDIO_JOB], argv, SYSTEM_ENV, a->op == READ_PCM, 3000))
        log("cannot start amixer: %s", strerror(errno));
}

static int clamp_volume(long value) { return value < VOL_MIN ? VOL_MIN : value > VOL_MAX ? VOL_MAX : (int)value; }

static void audio_result(struct audio *a, bool ok, const char *out)
{
    if (a->op == ROUTE || a->op == DEVICE_VOLUME) {
        if (!ok) log("audio route failed");
        else if (a->op == ROUTE) a->route_second = true;
        else log("audio route -> %s (dev=%d)", a->routing_jack ? "headset" : "speaker", a->routing_jack ? 3 : 6);
    } else if (ok && a->op == READ_PCM && !a->volume_touched) {
        const char *values = strstr(out, "values=");
        if (values) {
            char *end;
            values += strlen("values=");
            long n = strtol(values, &end, 10);
            if (end != values) a->volume = clamp_volume(n);
        }
    } else if (ok && a->op == WRITE_PCM) log("vol=%d dB", a->writing_volume);
}

static void restore_dim(struct daemon *d)
{
    if (!d->dimmed) return;
    brightness(visible_brightness(d->pre_dim_bl));
    d->dimmed = false;
}

static void mark_activity(struct daemon *d, millis now)
{
    d->last_activity = now;
    if (!d->sleeping) restore_dim(d);
}

static void wake_up(struct daemon *d)
{
    bool was_sleeping = d->sleeping;
    bool was_pending = d->awaiting_lock != 0;
    int bl = was_sleeping ? visible_brightness(d->saved_bl) :
        d->dimmed ? visible_brightness(d->pre_dim_bl) : current_brightness(visible_brightness(d->saved_bl));
    d->awaiting_lock = 0;
    d->touch = (struct touch){0};
    if (d->fds[TOUCH_FD].fd >= 0) ioctl(d->fds[TOUCH_FD].fd, EVIOCGRAB, 0);
    signal_refresher(SIGCONT);
    if (!signal_lock(SIGUSR2) && (was_sleeping || was_pending)) log("could not notify PIN locker of wake");
    brightness(bl);
    write_text(LED_PATH, "01 5 1\n", 0);
    update_led(d, true);
    d->sleeping = d->dimmed = false;
    d->last_toggle = d->last_activity = monotonic_ms();
    log("wake (bl=%d)", bl);
}

static void request_sleep(struct daemon *d, millis now)
{
    if (!d->allow_blank || d->sleeping || d->awaiting_lock) return;
    pid_t pid = read_pid(LOCK_PID_FILE);
    if (!pid || (unlink(LOCK_SLEEP_FILE) < 0 && errno != ENOENT) || kill(pid, SIGHUP) < 0) {
        log("sleep canceled: PIN locker unavailable");
        mark_activity(d, now);
        return;
    }
    d->awaiting_lock = pid;
    d->lock_deadline = now + LOCK_TIMEOUT_MS;
}

static void check_sleep_ack(struct daemon *d, millis now)
{
    pid_t pid = d->awaiting_lock;
    if (!pid) return;
    bool same_locker = read_pid(LOCK_PID_FILE) == pid && kill(pid, 0) == 0;
    if (now < d->lock_deadline && same_locker) {
        if (read_pid(LOCK_SLEEP_FILE) != pid || !text_is(LOCK_STATE_FILE, "locked")) return;
        int saved = d->dimmed ? visible_brightness(d->pre_dim_bl) : current_brightness(d->saved_bl);
        if (brightness(0)) {
            d->saved_bl = saved;
            d->awaiting_lock = 0;
            d->dimmed = false;
            d->touch = (struct touch){0};
            signal_refresher(SIGSTOP);
            int touch = d->fds[TOUCH_FD].fd;
            if (touch >= 0 && ioctl(touch, EVIOCGRAB, 1) < 0) log("touch grab failed: %s", strerror(errno));
            write_text(LED_PATH, "01 5 0\n", 0);
            update_led(d, true);
            d->sleeping = true;
            d->last_toggle = monotonic_ms();
            log("sleep (saved_bl=%d)", d->saved_bl);
            return;
        }
        log("sleep canceled: could not blank the backlight");
    } else log("sleep canceled: no PIN locker acknowledgement");
    d->awaiting_lock = 0;
    if (same_locker) kill(pid, SIGUSR2);
    mark_activity(d, now);
}

static void refresh_blank_policy(struct daemon *d, millis now)
{
    struct stat st = {0};
    if (stat(CONF_FILE, &st) < 0) memset(&st, 0, sizeof(st));
    if (d->config_stat.st_ino != st.st_ino || d->config_stat.st_dev != st.st_dev ||
        d->config_stat.st_size != st.st_size || d->config_stat.st_mtim.tv_sec != st.st_mtim.tv_sec ||
        d->config_stat.st_mtim.tv_nsec != st.st_mtim.tv_nsec) {
        d->config.blank_when_keep_awake = load_config().blank_when_keep_awake;
        d->config_stat = st;
    }
    d->keep_awake = access(KEEP_AWAKE_FILE, F_OK) == 0;
    bool allow = !d->keep_awake || d->config.blank_when_keep_awake;
    if (d->allow_blank != allow) {
        d->allow_blank = allow;
        if (!allow && (d->sleeping || d->awaiting_lock)) wake_up(d);
        else mark_activity(d, now);
    }
}

static void idle_policy(struct daemon *d, millis now, bool have_presentation, bool presentation)
{
    if (!d->allow_blank || d->sleeping || d->awaiting_lock || d->children[PRESENTATION_JOB].pid) return;
    int timeout = external_power() ? d->config.idle_timeout_usb : d->config.idle_timeout;
    if (timeout <= 0) return;
    millis idle = now - d->last_activity;
    millis dim_at = ((millis)timeout - d->config.dim_before_sleep) * 1000;
    if (dim_at < 0) dim_at = 0;
    bool sleep = idle >= (millis)timeout * 1000;
    if (!sleep && (idle < dim_at || d->dimmed)) return;
    if (!have_presentation) {
        char *argv[] = {"xfconf-query", "-c", "xfce4-power-manager", "-p", "/xfce4-power-manager/presentation-mode", NULL};
        if (start_child(&d->children[PRESENTATION_JOB], argv, XFCE_ENV, true, 2000)) return;
        log("cannot start xfconf-query: %s", strerror(errno));
    }
    if (presentation) mark_activity(d, now);
    else if (sleep) request_sleep(d, now);
    else {
        d->pre_dim_bl = current_brightness(127);
        int dim = d->config.dim_brightness;
        if (dim > d->pre_dim_bl) dim = d->pre_dim_bl;
        d->dimmed = brightness(dim);
    }
}

static void command_result(struct daemon *d, int index, int status, char *out, millis now)
{
    bool ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
    if (index == AUDIO_JOB) audio_result(&d->audio, ok, out);
    else if (index == PRESENTATION_JOB) idle_policy(d, now, true, ok && strcasecmp(trim(out), "true") == 0);
    else if (!ok) log("%s command failed%s", index == POWER_MENU_JOB ? "power menu" : "vkey",
                     WIFEXITED(status) && WEXITSTATUS(status) == 125 ? ": no XFCE session bus" : "");
}

static void collect_children(struct daemon *d, millis now)
{
    pid_t pid;
    int status;
    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
        for (int i = 0; i < JOB_COUNT; ++i) {
            struct child *job = &d->children[i];
            if (job->pid != pid) continue;
            char buf[1024] = "";
            if (job->output >= 0) {
                ssize_t n;
                do { n = read(job->output, buf, sizeof(buf) - 1); } while (n < 0 && errno == EINTR);
                buf[n > 0 ? n : 0] = '\0';
                close(job->output);
            }
            job->pid = 0;
            command_result(d, i, status, buf, now);
            break;
        }
    }
    for (int i = 0; i < JOB_COUNT; ++i) {
        struct child *job = &d->children[i];
        if (job->pid && job->deadline && now >= job->deadline) {
            stop_child(job);
            char empty[] = "";
            command_result(d, i, SIGKILL, empty, now);
        }
    }
}

static void fire_vkey(struct daemon *d, millis now)
{
    struct touch *t = &d->touch;
    if (!d->config.vkeys_enabled || d->awaiting_lock || now - d->last_vkey < 280 ||
        !text_is(LOCK_STATE_FILE, "unlocked")) return;
    static const char *const names[] = {"", "BACK", "HOME", "MENU"};
    static char *const commands[][2][5] = {
        {{NULL}, {NULL}},
        {{"xdotool", "key", "--clearmodifiers", "alt+Left", NULL},
         {"xdotool", "key", "--clearmodifiers", "Escape", NULL}},
        {{"xfce4-popup-whiskermenu", NULL},
         {"xdotool", "key", "--clearmodifiers", "ctrl+alt+d", NULL}},
        {{"/usr/local/bin/miro-kbd-toggle", NULL},
         {"xdotool", "key", "--clearmodifiers", "Menu", NULL}},
    };
    millis dur = now - t->started;
    bool long_press = dur >= 600;
    d->last_vkey = now;
    log("vkey %s dur=%.2fs x=%d y=%d", names[t->key], dur / 1000.0, t->key_x, t->key_y);
    for (int i = VKEY_JOB; i < JOB_COUNT; ++i) {
        if (!d->children[i].pid) {
            enum command_env env = t->key == HOME && !long_press ? XFCE_ENV : X11_ENV;
            if (!start_child(&d->children[i], commands[t->key][long_press], env, false, 3000))
                log("cannot start vkey command: %s", strerror(errno));
            return;
        }
    }
}

static void touch_event(struct daemon *d, const struct evdev_event *ev, millis now)
{
    struct touch *t = &d->touch;
    if (ev->type == EV_SYN && ev->code == SYN_DROPPED) {
        *t = (struct touch){.dropped = true};
    } else if (ev->type == EV_SYN && ev->code == SYN_REPORT) {
        if (!t->dropped) {
            if (t->have_y && (!t->have_pressure || t->pressure > 0)) {
                if (t->have_x && t->y > BEZEL_Y_THRESHOLD) {
                    if (t->key == NO_KEY) {
                        t->key = t->x < 341 ? BACK : t->x < 683 ? HOME : MENU;
                        t->started = now;
                    }
                    t->key_x = t->x;
                    t->key_y = t->y;
                }
            } else if (t->key != NO_KEY) {
                fire_vkey(d, now);
                t->key = NO_KEY;
            }
        }
        t->have_x = t->have_y = t->have_pressure = t->dropped = false;
    } else if (!t->dropped && ev->type == EV_ABS) {
        switch (ev->code) {
        case ABS_MT_POSITION_X: t->x = ev->value; t->have_x = true; break;
        case ABS_MT_POSITION_Y: t->y = ev->value; t->have_y = true; break;
        case ABS_MT_PRESSURE: t->pressure = ev->value; t->have_pressure = true; break;
        }
    }
}

static void power_hold(struct daemon *d, millis now)
{
    if (!d->power_pressed || d->power_held || now - d->press_time < POWER_HOLD_MS) return;
    d->power_held = true;
    if (d->sleeping || d->awaiting_lock) {
        wake_up(d);
        return;
    }
    if (!text_is(LOCK_STATE_FILE, "unlocked") || d->children[POWER_MENU_JOB].pid) return;
    mark_activity(d, now);
    char *argv[] = {"/usr/local/bin/miro-power-menu", NULL};
    if (!start_child(&d->children[POWER_MENU_JOB], argv, XFCE_ENV, false, 0))
        log("cannot start power menu: %s", strerror(errno));
}

static void power_event(struct daemon *d, const struct evdev_event *ev, millis now)
{
    if (ev->type == EV_SYN && ev->code == SYN_DROPPED) d->power_pressed = false;
    if (ev->type != EV_KEY || ev->code != KEY_POWER) return;
    if (ev->value == 1 && !d->power_pressed) {
        d->power_pressed = true;
        d->power_held = false;
        d->press_time = now;
        if (!d->sleeping && !d->awaiting_lock) mark_activity(d, now);
    } else if (ev->value == 0 && d->power_pressed) {
        power_hold(d, now);
        d->power_pressed = false;
        if (d->power_held || now - d->last_toggle < 350) return;
        refresh_blank_policy(d, now);
        if (d->sleeping || d->awaiting_lock) wake_up(d);
        else if (d->allow_blank) request_sleep(d, now);
        else {
            if (text_is(LOCK_STATE_FILE, "unlocked") && !signal_lock(SIGUSR1)) log("PIN locker unavailable");
            d->last_toggle = now;
        }
    }
}

static bool read_input(struct daemon *d, int index, millis now)
{
    struct evdev_event events[64];
    struct pollfd *fd = &d->fds[index];
    size_t count = index == TOUCH_FD ? 64 : 16;
    ssize_t n = read(fd->fd, events, count * sizeof(*events));
    if (n < 0 && (errno == EAGAIN || errno == EINTR) && !(fd->revents & (POLLERR | POLLHUP | POLLNVAL)))
        return true;
    if (n <= 0) {
        log("%s input lost", index == POWER_FD ? "power" : index == VOLUME_FD ? "volume" : "touch");
        close(fd->fd);
        fd->fd = -1;
        return index != POWER_FD;
    }
    if (index == TOUCH_FD) {
        if (d->sleeping) return true;
        mark_activity(d, now);
    }
    for (size_t i = 0; i < (size_t)n / sizeof(*events); ++i) {
        const struct evdev_event *ev = &events[i];
        now = monotonic_ms();
        if (index == TOUCH_FD) touch_event(d, ev, now);
        else if (index == POWER_FD) power_event(d, ev, now);
        else if (ev->type == EV_KEY && (ev->value == 1 || ev->value == 2)) {
            mark_activity(d, now);
            if (ev->code == KEY_VOLUMEUP || ev->code == KEY_VOLUMEDOWN) {
                d->audio.volume = clamp_volume(d->audio.volume + (ev->code == KEY_VOLUMEUP ? VOL_STEP : -VOL_STEP));
                d->audio.volume_touched = d->audio.volume_pending = true;
            }
        }
    }
    return true;
}

static void handle_signal(int sig)
{
    int saved = errno;
    unsigned char byte = sig == SIGUSR1 ? 'S' : sig == SIGUSR2 ? 'W' : 0;
    if (sig == SIGTERM || sig == SIGINT) quitting = 1;
    (void)write(signal_fd, &byte, 1);
    errno = saved;
}

static bool install_signals(void)
{
    struct sigaction action = {.sa_handler = handle_signal, .sa_flags = SA_NOCLDSTOP};
    sigfillset(&action.sa_mask);
    const int sigs[] = {SIGTERM, SIGINT, SIGUSR1, SIGUSR2, SIGCHLD};
    for (size_t i = 0; i < sizeof(sigs) / sizeof(*sigs); ++i)
        if (sigaction(sigs[i], &action, NULL) < 0) return false;
    return true;
}

static void process_signals(struct daemon *d)
{
    unsigned char bytes[64];
    ssize_t n = read(d->fds[SIG_FD].fd, bytes, sizeof(bytes));
    for (ssize_t i = 0; i < n && !quitting; ++i) {
        millis now = monotonic_ms();
        if (bytes[i] == 'S') {
            refresh_blank_policy(d, now);
            request_sleep(d, now);
        } else if (bytes[i] == 'W') wake_up(d);
    }
}

static int poll_timeout(const struct daemon *d, millis now)
{
    millis deadline = d->config_check;
    if (d->idle_check < deadline) deadline = d->idle_check;
    if (d->jack_check < deadline) deadline = d->jack_check;
    if (d->led_check < deadline) deadline = d->led_check;
    if (d->awaiting_lock) {
        if (d->lock_deadline < deadline) deadline = d->lock_deadline;
        if (now + LOCK_POLL_MS < deadline) deadline = now + LOCK_POLL_MS;
    }
    if (d->power_pressed && !d->power_held && d->press_time + POWER_HOLD_MS < deadline)
        deadline = d->press_time + POWER_HOLD_MS;
    for (int i = 0; i < JOB_COUNT; ++i)
        if (d->children[i].pid && d->children[i].deadline && d->children[i].deadline < deadline)
            deadline = d->children[i].deadline;
    return deadline > now ? (int)(deadline - now) : 0;
}

static int event_loop(struct daemon *d)
{
    run_audio(d);
    update_led(d, true);
    while (!quitting) {
        millis now = monotonic_ms();
        int n = poll(d->fds, FD_COUNT, poll_timeout(d, now));
        if (n < 0 && errno != EINTR) { log("poll: %s", strerror(errno)); return 1; }
        if (quitting) break;
        if (n > 0) {
            if (d->fds[SIG_FD].revents) process_signals(d);
            for (int i = POWER_FD; i < FD_COUNT; ++i)
                if (!quitting && d->fds[i].revents && !read_input(d, i, monotonic_ms())) return 1;
        }
        if (quitting) break;
        now = monotonic_ms();
        if (now >= d->config_check) {
            d->config_check = now + 1000;
            refresh_blank_policy(d, now);
        }
        check_sleep_ack(d, now);
        collect_children(d, now);
        power_hold(d, now);
        if (now >= d->jack_check) {
            d->jack_check = now + 1500;
            bool jack = read_jack();
            if (jack != d->audio.jack) {
                d->audio.jack = jack;
                d->audio.route_pending = true;
            }
        }
        run_audio(d);
        if (now >= d->led_check) {
            d->led_check = now + 15000;
            update_led(d, false);
        }
        if (now >= d->idle_check) {
            d->idle_check = now + 1000;
            idle_policy(d, now, false, false);
        }
    }
    return 0;
}

int main(void)
{
    int sigpipe[2];
    if (pipe2(sigpipe, O_CLOEXEC | O_NONBLOCK) < 0) { log("signal pipe: %s", strerror(errno)); return 1; }
    signal_fd = sigpipe[1];
    if (!install_signals()) { log("signal setup: %s", strerror(errno)); return 1; }

    struct daemon d = {.config = load_config(), .led_state = -1};
    stat(CONF_FILE, &d.config_stat);
    d.keep_awake = access(KEEP_AWAKE_FILE, F_OK) == 0;
    d.allow_blank = !d.keep_awake || d.config.blank_when_keep_awake;
    glob_t events = {0};
    glob("/sys/class/input/event*", 0, NULL, &events);
    struct input_device inputs[] = {
        find_input(&events, "7k_handset", "/dev/input/event7", true),
        find_input(&events, "fih_gpio-keys", "/dev/input/event2", false),
        find_input(&events, "cyttsp_i2c_tma340", "/dev/input/event3", false),
    };
    globfree(&events);
    d.fds[SIG_FD] = (struct pollfd){sigpipe[0], POLLIN, 0};
    for (int i = POWER_FD; i < FD_COUNT; ++i) {
        const char *path = inputs[i - POWER_FD].path;
        int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
        if (fd < 0) {
            log("cannot open %s: %s", path, strerror(errno));
            if (i == POWER_FD) return 1;
        }
        d.fds[i] = (struct pollfd){fd, POLLIN, 0};
    }

    char pid[32];
    snprintf(pid, sizeof(pid), "%ld\n", (long)getpid());
    if (!write_text(PID_FILE, pid, O_CREAT)) return 1;
    log("started pid=%ld power=%s (%s) touch=%s (%s) vol=%s (%s) keep_awake=%d blank_when_keep_awake=%d",
        (long)getpid(), inputs[0].path, inputs[0].name, inputs[2].path, inputs[2].name, inputs[1].path,
        inputs[1].name, d.keep_awake, d.config.blank_when_keep_awake);
    millis now = monotonic_ms();
    d.last_activity = now;
    d.idle_check = d.config_check = now + 1000;
    d.jack_check = now + 1500;
    d.led_check = now + 15000;
    d.saved_bl = current_brightness(127);
    d.audio = (struct audio){.jack = read_jack(), .route_pending = true, .volume = 8};

    int result = event_loop(&d);
    if (d.sleeping || d.awaiting_lock) wake_up(&d);
    else restore_dim(&d);
    for (int i = 0; i < JOB_COUNT; ++i) if (d.children[i].pid) stop_child(&d.children[i]);
    for (int i = POWER_FD; i < FD_COUNT; ++i) if (d.fds[i].fd >= 0) close(d.fds[i].fd);
    if (read_pid(PID_FILE) == getpid()) unlink(PID_FILE);
    log("exited cleanly");
    return result;
}
