#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <time.h>
#include <unistd.h>
#endif
#include "xui.h"
#include "process.h"
#include "tray.h"
#include "client_config.h"
#include <stdio.h>
#include <string.h>

enum { LOG_LINES = 120, LINE_SIZE = 1024 };
enum ConnectionState { DISCONNECTED, CONNECTING, CONNECTED, RECONNECTING, STOPPING, CLIENT_ERROR };
#ifdef _WIN32
#define START_ERROR_ZH "无法启动 XTun，Windows 错误码：%lu。"
#define START_ERROR_EN "Cannot start XTun (Windows error %lu)."
#else
#define START_ERROR_ZH "无法启动 XTun，系统错误码：%lu。"
#define START_ERROR_EN "Cannot start XTun (system error %lu)."
#endif
#define UI_TEXT(X) \
    X(DISCONNECTED, "未连接", "Disconnected") \
    X(CONNECTING, "正在连接…", "Connecting...") \
    X(CONNECTED, "已连接", "Connected") \
    X(RECONNECTING, "正在重连…", "Reconnecting...") \
    X(STOPPING, "正在断开…", "Disconnecting...") \
    X(CLIENT_ERROR, "客户端错误", "Client error") \
    X(SUBTITLE, "IPv4 隧道客户端", "IPv4 tunnel client") \
    X(CONNECTION, "连接配置", "Connection") \
    X(EDIT, "编辑", "Edit") \
    X(REMOVE, "移除", "Remove") \
    X(REMOVE_HINT, "从 client.cfg 移除此配置？", "Remove this profile from client.cfg?") \
    X(SWITCH, "切换连接", "Switch connection") \
    X(DETAILS, "隧道信息", "Tunnel details") \
    X(UPLOAD, "上行", "Upload") \
    X(DOWNLOAD, "下行", "Download") \
    X(SERVER, "服务器地址", "Server endpoint") \
    X(ADDRESS, "本地隧道地址", "Local tunnel address") \
    X(PEER, "对端隧道地址", "Peer tunnel address") \
    X(MODE, "路由模式", "Routing mode") \
    X(SPLIT, "IPv4 分流", "IPv4 split tunnel") \
    X(FULL, "IPv4 全局", "IPv4 full tunnel") \
    X(AUTORUN, "开机启动", "Start at sign-in") \
    X(AUTORUN_ERROR, "无法保存开机启动设置。", "Could not save the startup setting.") \
    X(TRAY_ERROR, "托盘图标创建失败，关闭窗口将退出 XTun。", "Tray unavailable. Closing the window will exit XTun.") \
    X(AUTORUN_DIR_ERROR, "启动目录不可用，请手动重新打开 XTun。", "Startup directory unavailable. Open XTun manually.") \
    X(EMPTY, "还没有连接配置", "No connection profiles") \
    X(EMPTY_HINT, "点击左侧的 +，新建客户端配置。", "Use + on the left to create a profile.") \
    X(UNAVAILABLE, "配置文件不可用", "Configuration file unavailable") \
    X(INVALID_CFG, "配置校验失败，请检查 CFG 和密钥。", "Configuration check failed. Verify the CFG and PSK.") \
    X(STORE_ERROR, "无法读取或保存 client.cfg。", "Could not read or save client.cfg.") \
    X(LIMIT, "配置列表已满。", "The profile list is full.") \
    X(EDIT_WHILE_ACTIVE, "请先断开当前隧道，再管理配置。", "Disconnect the current tunnel before managing profiles.") \
    X(CONNECT, "连接", "Connect") \
    X(DISCONNECT, "断开连接", "Disconnect") \
    X(LOG, "运行日志", "Client log") \
    X(FOLLOW, "跟随最新日志", "Follow latest") \
    X(COPY, "复制日志", "Copy log") \
    X(ADMIN, "请以管理员身份运行 XTun。", "Run XTun as administrator to connect.") \
    X(ADMIN_STATE, "请以管理员运行", "Run as administrator") \
    X(CHECK_LOG, "请查看运行日志了解详情。", "See the client log for details.") \
    X(FILE_ERROR, "无法读取所选配置文件的路径。", "Cannot use the selected configuration path.") \
    X(START_LOG, "正在启动 XTun 客户端。", "Starting XTun client.") \
    X(EXIT_LOG, "客户端已退出，退出码：%lu。", "Client exited with code %lu.") \
    X(START_ERROR, START_ERROR_ZH, START_ERROR_EN)
#define TEXT_ID(id, zh, en) TXT_##id,
#define TEXT_ZH(id, zh, en) zh,
enum TextId { UI_TEXT(TEXT_ID) };
static const char *const text[] = { UI_TEXT(TEXT_ZH) };
#undef TEXT_ID
#undef TEXT_ZH
#undef UI_TEXT

static Profile profiles[PROFILE_LIMIT];
static ProfileInfo details[PROFILE_LIMIT];
static int profile_count, selected = -1, active = -1, pending = -1, failed = -1;

static double elapsed_seconds(void) {
#ifdef _WIN32
    return GetTickCount64() / 1000.0;
#else
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec + now.tv_nsec / 1000000000.0;
#endif
}
static void sleep_ms(unsigned ms) {
#ifdef _WIN32
    Sleep(ms);
#else
    usleep(ms * 1000);
#endif
}
static char lines[LOG_LINES][LINE_SIZE], partial[LINE_SIZE];
static unsigned next_line, partial_len;
static int pending_lines;
static int line_count;
static bool follow_log = true;
static bool cleanup_failed;
static enum ConnectionState state = DISCONNECTED;
static unsigned long long traffic_ms, traffic_up, traffic_down;
static double upload_rate, download_rate, traffic_received;

static int consume_traffic(const char *line) {
    if (strncmp(line, "GUI_TRAFFIC ", 12)) return 0;
    unsigned long long ms, up, down;
    if (sscanf(line, "GUI_TRAFFIC elapsed_ms=%llu up=%llu down=%llu", &ms, &up, &down) == 3 &&
        ms > traffic_ms && up >= traffic_up && down >= traffic_down) {
        double seconds = (ms - traffic_ms) / 1000.0;
        upload_rate = (up - traffic_up) / seconds;
        download_rate = (down - traffic_down) / seconds;
        traffic_ms = ms; traffic_up = up; traffic_down = down;
        traffic_received = elapsed_seconds();
    }
    return 1;
}

static void traffic_caption(char *output, size_t size, const char *label, double rate) {
    const char *unit = "B/s";
    if (rate >= 1048576) { rate /= 1048576; unit = "MiB/s"; }
    else if (rate >= 1024) { rate /= 1024; unit = "KiB/s"; }
    snprintf(output, size, "%s  %.1f %s", label, rate, unit);
}

static void display_line(const char *line) {
    if (pending_lines < LOG_LINES) ++pending_lines;
    snprintf(lines[next_line], LINE_SIZE, "%s", line);
    next_line = (next_line + 1) % LOG_LINES;
    if (line_count < LOG_LINES) ++line_count;
}
static void log_line(const char *line) {
    static bool warned;
    if (!ui_log_append(line)) {
        if (!warned) display_line("Cannot write client.log");
        warned = true;
    } else warned = false;
    /* Keep periodic counters from evicting connection messages. */
    if (consume_traffic(line) || !strncmp(line, "LIVE_STATS ", 11) ||
        !strncmp(line, "ARQ_STATS ", 10) || !strncmp(line, "ARQ_DELIVERY ", 13)) return;
    display_line(line);
}
static void consume(const char *data, int stopping) {
    for (; *data; ++data) {
        if (*data == '\r') continue;
        if (*data == '\n') {
            partial[partial_len] = 0;
            if (!stopping && !strncmp(partial, "READY ", 6)) state = CONNECTED;
            if (!stopping && !strncmp(partial, "session reset:", 14)) state = RECONNECTING;
            if (!strncmp(partial, "route cleanup failed:", 21)) cleanup_failed = true;
            log_line(partial);
            partial_len = 0;
        } else if (partial_len < sizeof(partial) - 1) {
            partial[partial_len++] = *data;
        }
    }
}
static const char *mode(const ProfileInfo *info) {
    return !info->available ? text[TXT_UNAVAILABLE] : text[info->full ? TXT_FULL : TXT_SPLIT];
}

enum Action { NONE, EDIT, REMOVE, NEW_PROFILE, CONFIRM_REMOVE, CONNECT_PROFILE };
enum Dialog { NO_DIALOG, REMOVE_DIALOG, ERROR_DIALOG };
static bool autorun, autorun_error;

#include "client_xui.inl"
static void start_profile(int index) {
    char output[256];
    unsigned long error = 0;
    partial_len = 0;
    traffic_ms = traffic_up = traffic_down = 0;
    upload_rate = download_rate = traffic_received = 0;
    if (ui_start(profiles[index].tag, &error)) {
        active = index;
        failed = -1;
        state = CONNECTING;
        log_line(text[TXT_START_LOG]);
    } else {
        snprintf(output, sizeof(output), text[TXT_START_ERROR], error);
        log_line(output);
        state = CLIENT_ERROR;
        failed = index;
    }
}
/* src/main.c is compiled a second time with its entry point renamed. */
int xt_cli_main(int argc, char **argv);
static int run_client(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "--tunnel-worker"))
        return xt_cli_main(argc - 1, argv + 1);
    int smoke = argc == 2 && !strcmp(argv[1], "--smoke");
    int boot = argc > 1 && !strcmp(argv[1], "--autostart");
    int directory_ok = !boot || ui_autorun_workdir();
    autorun = smoke ? false : ui_get_autorun();
    int admin = ui_admin(), closing = 0;
    bool log_open = false;
    enum Dialog dialog = NO_DIALOG;
    int error_text = TXT_STORE_ERROR;
    int loaded = smoke || !directory_ok ? 0 : client_configs_load(profiles, details);
    if (!directory_ok) { dialog = ERROR_DIALOG; error_text = TXT_AUTORUN_DIR_ERROR; }
    if (loaded < 0) dialog = ERROR_DIALOG;
    else {
        profile_count = loaded;
        if (profile_count) selected = 0;
    }
    if (smoke) {
        log_open = true;
        strcpy(profiles[0].name, "XTun 测试");
        strcpy(profiles[0].tag, "smoke");
        profile_count = 1;
        selected = 0;
        display_line("XTun smoke test");
    }
    if (!open_xui()) return 1;
    if (!ui_tray_init(owner, true)) log_line(text[TXT_TRAY_ERROR]);
#ifdef __APPLE__
    else if (smoke) {
        NSWindow *native = (__bridge NSWindow *)owner;
        ui_tray_close_to_tray(1);
        [native performClose:nil];
        if (native.visible || xui_window_closed(window)) ui_failed = true;
        ui_tray_show();
        if (!native.visible || xui_window_closed(window)) ui_failed = true;
        ui_tray_close_to_tray(0);
    }
#endif
    for (int frames = 0; !closing || active >= 0; ++frames)
#ifdef __APPLE__
    @autoreleasepool
#endif
    {
        int tray_events = ui_tray_poll();
        if (tray_events & UI_TRAY_SHOW) ui_tray_show();
        bool quit = closing || !step_xui(smoke);
        if (quit || (tray_events & UI_TRAY_EXIT) || (smoke && frames == 3)) {
            closing = 1;
            pending = -1;
            if (active >= 0 && state != STOPPING) { ui_stop(); state = STOPPING; }
            if (active < 0) break;
        }
        if (active >= 0) {
            char output[4096];
            unsigned long exit_code = 0;
            int running;
            /* Drain bursts without starving input or redraws. */
            for (int chunk = 0; chunk < 32; ++chunk) {
                running = ui_poll(output, sizeof(output), &exit_code);
                consume(output, state == STOPPING);
                if (!running || !output[0]) break;
            }
            ui_log_flush();
            if (!running) {
                if (partial_len) consume("\n", state == STOPPING);
                snprintf(output, sizeof(output), text[TXT_EXIT_LOG], exit_code);
                log_line(output);
                ui_log_close();
                state = exit_code || cleanup_failed ? CLIENT_ERROR : DISCONNECTED;
                failed = state == CLIENT_ERROR ? active : -1;
                active = -1;
                if (state == CLIENT_ERROR) {
                    log_open = true;
                    if (!closing) ui_tray_show();
                }
                int next = pending;
                pending = -1;
                if (!closing && next >= 0 && state == DISCONNECTED) start_profile(next);
                cleanup_failed = false;
            }
        }
        if (closing) { sleep_ms(10); continue; }
        enum Action action = update_xui(admin, &log_open, &dialog, error_text);
        if (smoke) {
            const char *name = xui_window_get_text(window, widget("name"));
            if (!name || strcmp(name, profiles[0].name) || !strstr(output_text, "XTun smoke test"))
                ui_failed = true;
            action = NONE;
        }
        if (autorun_error) {
            autorun_error = false;
            error_text = TXT_AUTORUN_ERROR;
            dialog = ERROR_DIALOG;
        }
        if (action == NEW_PROFILE && (loaded < 0 || profile_count == PROFILE_LIMIT || active >= 0)) {
            error_text = loaded < 0 ? TXT_STORE_ERROR :
                         profile_count == PROFILE_LIMIT ? TXT_LIMIT : TXT_EDIT_WHILE_ACTIVE;
            dialog = ERROR_DIALOG;
        } else if (action == REMOVE) dialog = REMOVE_DIALOG;
        else if (action == CONNECT_PROFILE) {
            if (active == selected) { ui_stop(); state = STOPPING; }
            else if (!ui_check_config(client_config_path(), profiles[selected].tag)) {
                error_text = TXT_INVALID_CFG;
                dialog = ERROR_DIALOG;
                log_open = true;
            } else if (active >= 0) {
                pending = selected;
                ui_stop();
                state = STOPPING;
            } else start_profile(selected);
        } else if (action == EDIT || action == NEW_PROFILE || action == CONFIRM_REMOVE) {
            int changed = 0, error = -1;
            XtTag keep = {0};
            if (action == CONFIRM_REMOVE) {
                int next = selected + 1 < profile_count ? selected + 1 : selected - 1;
                if (next >= 0) strcpy(keep, profiles[next].tag);
                changed = client_config_remove(&profiles[selected]);
                if (!changed) error = TXT_STORE_ERROR;
            } else {
                int creating = action == NEW_PROFILE;
                Profile edited = creating ? (Profile){0} : profiles[selected];
                if (creating) {
                    for (int n = 1; n <= PROFILE_LIMIT + 1; ++n) {
                        snprintf(edited.tag, sizeof(edited.tag), "tunnel%d", n);
                        int i = 0;
                        while (i < profile_count && strcmp(edited.tag, profiles[i].tag)) ++i;
                        if (i == profile_count) break;
                    }
                }
                int result = -1;
                if (xui_window_push_shortcuts(window, XUI_INVALID_WIDGET)) {
                    result = client_config_edit(&edited, owner, &form_style, true, creating);
                    xui_window_pop_shortcuts(window);
                }
                if (result < 0) error = TXT_FILE_ERROR;
                else if (result > 0) {
                    strcpy(keep, edited.tag);
                    changed = 1;
                }
            }
            if (changed) {
                loaded = client_configs_load(profiles, details);
                profile_count = loaded > 0 ? loaded : 0;
                selected = profile_count ? 0 : -1;
                for (int i = 0; i < profile_count; ++i)
                    if (!strcmp(keep, profiles[i].tag)) { selected = i; break; }
                failed = -1;
                state = DISCONNECTED;
                if (loaded < 0) error = TXT_STORE_ERROR;
                refresh_profiles();
            }
            if (error >= 0) { error_text = error; dialog = ERROR_DIALOG; }
        }
        ui_tray_close_to_tray(active >= 0 && !closing);
    }
    ui_log_close();
    ui_tray_remove();
    xui_window_destroy(window);
    if (ui_failed) return 1;
    return 0;
}

int main(int argc, char **argv) {
#ifdef __APPLE__
    @autoreleasepool { return run_client(argc, argv); }
#else
    return run_client(argc, argv);
#endif
}
