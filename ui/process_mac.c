#include <crt_externs.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <pwd.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

#include "process.h"
#include "config.h"
#include "xtun.h"

extern char **environ;

static pid_t child_pid = -1;
static int control_fd = -1;
static int output_fd = -1;
static int child_reaped;
static unsigned long child_status;

/* Only the GUI owns the file. Keep disk I/O out of the tunnel worker. */
static FILE *client_log;
static long log_size;
static int log_dirty, log_enabled;

static void secure_clear(void *memory, size_t size) {
    volatile unsigned char *bytes = memory;
    while (size--) *bytes++ = 0;
}

static FILE *open_log(void) {
    int fd = open("client.log", O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC |
                  O_NOFOLLOW | O_NONBLOCK, 0600);
    if (fd < 0) return NULL;
    struct stat st;
    FILE *stream = NULL;
    if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_nlink == 1)
        stream = fdopen(fd, "a");
    if (!stream) close(fd);
    return stream;
}

static void close_log_file(void) {
    if (client_log) fclose(client_log);
    client_log = NULL;
    log_dirty = 0;
}

void ui_log_close(void) {
    close_log_file();
    log_enabled = 0;
}

void ui_log_flush(void) {
    if (log_dirty) {
        if (fflush(client_log)) close_log_file();
        log_dirty = 0;
    }
}

int ui_log_append(const char *line) {
    if (!log_enabled) return 1;
    struct timeval tv;
    struct tm now;
    gettimeofday(&tv, NULL);
    localtime_r(&tv.tv_sec, &now);
    if (!client_log) {
        client_log = open_log();
        if (!client_log) return 0;
        if (fseek(client_log, 0, SEEK_END) || (log_size = ftell(client_log)) < 0)
            goto failed;
    }
    if (log_size + 26 + (long)strlen(line) > 16L * 1024 * 1024) {
        close_log_file();
        if (rename("client.log", "client.log.bak")) return 0;
        client_log = open_log();
        if (!client_log) return 0;
        log_size = 0;
    }
    int n = fprintf(client_log, "%04d-%02d-%02d %02d:%02d:%02d.%03ld %s\r\n",
                    now.tm_year + 1900, now.tm_mon + 1, now.tm_mday,
                    now.tm_hour, now.tm_min, now.tm_sec, (long)(tv.tv_usec / 1000), line);
    if (n < 0) goto failed;
    log_size += n;
    log_dirty = 1;
    return 1;
failed:
    close_log_file();
    return 0;
}

#define AUTORUN_LABEL "com.xtun.gui"
#define AUTORUN_DIR "Library/LaunchAgents"

static int executable_path(char *out, size_t capacity) {
    char raw[PATH_MAX];
    uint32_t size = sizeof(raw);
    if (_NSGetExecutablePath(raw, &size) != 0) return 0;
    char resolved[PATH_MAX];
    const char *path = realpath(raw, resolved) ? resolved : raw;
    if (!path || strlen(path) >= capacity) return 0;
    strcpy(out, path);
    return 1;
}

/* Under `sudo`, manage the invoking user's LaunchAgent rather than root's. */
static void launch_owner(uid_t *owner_uid, gid_t *owner_gid) {
    uid_t uid = getuid();
    gid_t gid = getgid();
    if (geteuid() == 0) {
        const char *name = getenv("SUDO_USER");
        if (name && *name) {
            struct passwd *pw = getpwnam(name);
            if (pw && pw->pw_uid != 0) {
                uid = pw->pw_uid;
                gid = pw->pw_gid;
            }
        }
    }
    if (owner_uid) *owner_uid = uid;
    if (owner_gid) *owner_gid = gid;
}

static int home_directory(char *out, size_t capacity) {
    uid_t uid;
    launch_owner(&uid, NULL);
    struct passwd *pw = getpwuid(uid);
    const char *home = pw ? pw->pw_dir : getenv("HOME");
    if (!home || !*home || strlen(home) >= capacity) return 0;
    strcpy(out, home);
    return 1;
}

static int autorun_path(char *out, size_t capacity) {
    char home[PATH_MAX];
    if (!home_directory(home, sizeof(home))) return 0;
    int n = snprintf(out, capacity, "%s/" AUTORUN_DIR "/" AUTORUN_LABEL ".plist", home);
    return n > 0 && (size_t)n < capacity;
}

static int active_autorun(void) {
    char path[PATH_MAX];
    if (!autorun_path(path, sizeof(path))) return 0;
    FILE *file = fopen(path, "rb");
    if (!file) return 0;
    char content[8192];
    size_t length = fread(content, 1, sizeof(content) - 1, file);
    fclose(file);
    content[length] = 0;
    return strstr(content, "<key>RunAtLoad</key>") &&
           strstr(content, "<true/>") && strstr(content, "--autostart");
}

int ui_get_autorun(void) {
    return active_autorun();
}

static int xml_literal(char *out, size_t capacity, size_t *used, const char *text) {
    size_t length = strlen(text);
    if (*used + length >= capacity) return 0;
    memcpy(out + *used, text, length);
    *used += length;
    out[*used] = 0;
    return 1;
}

static int xml_escape(char *out, size_t capacity, size_t *used, const char *text) {
    for (; *text; ++text) {
        const char *replacement = NULL;
        if (*text == '&') replacement = "&amp;";
        else if (*text == '<') replacement = "&lt;";
        else if (*text == '>') replacement = "&gt;";
        else if (*text == '"') replacement = "&quot;";
        else if (*text == '\'') replacement = "&apos;";
        if (replacement) {
            size_t length = strlen(replacement);
            if (*used + length >= capacity) return 0;
            memcpy(out + *used, replacement, length);
            *used += length;
        } else {
            if (*used + 1 >= capacity) return 0;
            out[(*used)++] = *text;
        }
    }
    out[*used] = 0;
    return 1;
}

int ui_set_autorun(int enable) {
    char path[PATH_MAX];
    if (!autorun_path(path, sizeof(path))) return 0;
    if (!enable) {
        if (!unlink(path)) return 1;
        return errno == ENOENT;
    }
    char exe[PATH_MAX], directory[PATH_MAX], home[PATH_MAX];
    if (!executable_path(exe, sizeof(exe)) || !getcwd(directory, sizeof(directory)) ||
        !home_directory(home, sizeof(home))) return 0;

    uid_t owner_uid;
    gid_t owner_gid;
    launch_owner(&owner_uid, &owner_gid);
    char launch_dir[PATH_MAX];
    int n = snprintf(launch_dir, sizeof(launch_dir), "%s/Library", home);
    if (n <= 0 || (size_t)n >= sizeof(launch_dir)) return 0;
    if (mkdir(launch_dir, 0755)) {
        if (errno != EEXIST) return 0;
    } else if (geteuid() == 0) {
        chown(launch_dir, owner_uid, owner_gid);
    }
    n = snprintf(launch_dir, sizeof(launch_dir), "%s/" AUTORUN_DIR, home);
    if (n <= 0 || (size_t)n >= sizeof(launch_dir)) return 0;
    if (mkdir(launch_dir, 0755)) {
        if (errno != EEXIST) return 0;
    } else if (geteuid() == 0) {
        chown(launch_dir, owner_uid, owner_gid);
    }

    char plist[32768];
    int initial = snprintf(plist, sizeof(plist),
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
        "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<plist version=\"1.0\">\n<dict>\n"
        "  <key>Label</key><string>" AUTORUN_LABEL "</string>\n"
        "  <key>ProgramArguments</key>\n  <array>\n    <string>");
    if (initial < 0 || (size_t)initial >= sizeof(plist)) return 0;
    size_t used = (size_t)initial;
    if (!xml_escape(plist, sizeof(plist), &used, exe)) return 0;
    if (!xml_literal(plist, sizeof(plist), &used,
                     "</string>\n    <string>--autostart</string>\n    <string>")) return 0;
    if (!xml_escape(plist, sizeof(plist), &used, directory)) return 0;
    if (!xml_literal(plist, sizeof(plist), &used,
                     "</string>\n  </array>\n"
                     "  <key>WorkingDirectory</key><string>")) return 0;
    if (!xml_escape(plist, sizeof(plist), &used, directory)) return 0;
    if (!xml_literal(plist, sizeof(plist), &used,
                     "</string>\n"
                     "  <key>LimitLoadToSessionType</key><string>Aqua</string>\n"
                     "  <key>RunAtLoad</key><true/>\n"
                     "  <key>ProcessType</key><string>Interactive</string>\n"
                     "</dict>\n</plist>\n")) return 0;

    char temp[PATH_MAX];
    int length = snprintf(temp, sizeof(temp), "%s.XXXXXX", path);
    if (length <= 0 || (size_t)length >= sizeof(temp)) return 0;
    int fd = mkstemp(temp);
    if (fd < 0) return 0;
    FILE *file = fdopen(fd, "wb");
    if (!file) { close(fd); unlink(temp); return 0; }
    int ok = fputs(plist, file) >= 0;
    if (ok && fchmod(fileno(file), 0644)) ok = 0;
    if (ok && geteuid() == 0 && fchown(fileno(file), owner_uid, owner_gid)) ok = 0;
    if (fclose(file) && ok) ok = 0;
    if (!ok || rename(temp, path)) {
        unlink(temp);
        return 0;
    }
    return 1;
}

int ui_autorun_workdir(void) {
    int *argc = _NSGetArgc();
    char ***argv = _NSGetArgv();
    if (!argc || !argv || *argc != 3 || !*argv) return 0;
    char **args = *argv;
    if (!args[1] || strcmp(args[1], "--autostart") || !args[2]) return 0;
    return chdir(args[2]) == 0;
}

int ui_admin(void) {
    return geteuid() == 0;
}

int ui_check_config(const char *path, const char *tag) {
    XtConfig config = {0};
    int ok = xt_load_config(&config, path, tag);
    secure_clear(config.key, sizeof(config.key));
    return ok;
}

static void close_fd(int *fd) {
    if (*fd >= 0) close(*fd);
    *fd = -1;
}

/* Keep descriptors above stdio so dup2 in the child always clears CLOEXEC. */
static int open_pipe(int fds[2]) {
    int raw[2] = {-1, -1};
    if (pipe(raw)) return -1;
    fds[0] = fds[1] = -1;
    int saved_error = 0;
    for (int i = 0; i < 2; ++i) {
        int fd = raw[i];
        if (fd <= STDERR_FILENO)
            fd = fcntl(raw[i], F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
        else if (fcntl(fd, F_SETFD, FD_CLOEXEC))
            fd = -1;
        if (fd < 0) {
            saved_error = errno;
            goto fail;
        }
        fds[i] = fd;
    }
    for (int i = 0; i < 2; ++i)
        if (raw[i] <= STDERR_FILENO) close(raw[i]);
    return 0;
fail:
    for (int i = 0; i < 2; ++i) {
        if (fds[i] >= 0) close(fds[i]);
        if (raw[i] >= 0 && raw[i] <= STDERR_FILENO) close(raw[i]);
        else if (raw[i] > STDERR_FILENO && raw[i] != fds[0] && raw[i] != fds[1]) close(raw[i]);
    }
    errno = saved_error;
    return -1;
}

int ui_start(const char *tag, unsigned long *error) {
    *error = 0;
    char exe[PATH_MAX];
    if (child_pid > 0 || !xt_tag_valid(tag) || !executable_path(exe, sizeof(exe))) {
        *error = EINVAL;
        return 0;
    }
    XtConfig config = {0};
    int valid = xt_load_config(&config, XT_CLIENT_CONFIG, tag);
    log_enabled = valid && config.client_log;
    secure_clear(config.key, sizeof(config.key));

    if (!valid) { *error = EINVAL; return 0; }
    int input[2] = {-1, -1}, output[2] = {-1, -1};
    int saved_error = 0;
    if (open_pipe(input)) { saved_error = errno; goto bad; }
    if (open_pipe(output)) { saved_error = errno; goto bad; }

    int flags = fcntl(output[0], F_GETFL, 0);
    if (flags < 0 || fcntl(output[0], F_SETFL, flags | O_NONBLOCK) < 0) {
        saved_error = errno;
        goto bad;
    }
    posix_spawn_file_actions_t actions;
    int rc = posix_spawn_file_actions_init(&actions);
    if (rc) { saved_error = rc; goto bad; }
    int action_error = posix_spawn_file_actions_adddup2(&actions, input[0], STDIN_FILENO);
    if (!action_error) action_error = posix_spawn_file_actions_adddup2(&actions, output[1], STDOUT_FILENO);
    if (!action_error) action_error = posix_spawn_file_actions_adddup2(&actions, output[1], STDERR_FILENO);
    if (action_error) {
        posix_spawn_file_actions_destroy(&actions);
        saved_error = action_error;
        goto bad;
    }
    char *argv[] = {exe, "--tunnel-worker", "client", "--tag", (char *)tag, "--gui-child", NULL};
    pid_t pid = -1;
    posix_spawnattr_t attrs;
    rc = posix_spawnattr_init(&attrs);
    if (!rc) {
        rc = posix_spawnattr_setflags(&attrs, POSIX_SPAWN_CLOEXEC_DEFAULT);
        if (!rc) rc = posix_spawn(&pid, exe, &actions, &attrs, argv, environ);
        posix_spawnattr_destroy(&attrs);
    }
    posix_spawn_file_actions_destroy(&actions);
    if (rc) { saved_error = rc; goto bad; }

    close_fd(&input[0]);
    close_fd(&output[1]);
    child_pid = pid;
    control_fd = input[1];
    output_fd = output[0];
    child_reaped = 0;
    child_status = 0;
    return 1;
bad:
    close_fd(&input[0]);
    close_fd(&input[1]);
    close_fd(&output[0]);
    close_fd(&output[1]);
    *error = (unsigned long)(saved_error ? saved_error : EIO);
    log_enabled = 0;
    return 0;
}

void ui_stop(void) {
    if (control_fd >= 0) {
        close(control_fd);
        control_fd = -1;
    }
}

static int reap_child(void) {
    if (child_reaped || child_pid <= 0) return child_reaped;
    int status = 0;
    pid_t result;
    do result = waitpid(child_pid, &status, WNOHANG); while (result < 0 && errno == EINTR);
    if (result == 0) return 0;
    child_reaped = 1;
    if (result == child_pid && WIFEXITED(status)) child_status = (unsigned long)WEXITSTATUS(status);
    else if (result == child_pid && WIFSIGNALED(status)) child_status = 128ul + (unsigned long)WTERMSIG(status);
    else child_status = 1;
    return 1;
}

int ui_poll(char *buffer, size_t size, unsigned long *exit_code) {
    buffer[0] = 0;
    if (child_pid <= 0) return 0;
    if (output_fd >= 0 && size > 1) {
        ssize_t n;
        do n = read(output_fd, buffer, size - 1); while (n < 0 && errno == EINTR);
        if (n > 0) {
            buffer[n] = 0;
            return 1;
        }
        if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) close_fd(&output_fd);
    }
    reap_child();
    if (!child_reaped) return 1;
    if (output_fd >= 0 && size > 1) {
        for (;;) {
            ssize_t n = read(output_fd, buffer, size - 1);
            if (n > 0) {
                buffer[n] = 0;
                return 1;
            }
            if (n < 0 && errno == EINTR) continue;
            break;
        }
        close_fd(&output_fd);
    } else {
        close_fd(&output_fd);
    }
    *exit_code = child_status;
    close_fd(&control_fd);
    child_pid = -1;
    child_reaped = 0;
    child_status = 0;
    return 0;
}
