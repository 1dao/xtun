/* Windows presentation for the shared client controller. */
static xui_window *window;
static HWND owner;
static bool ui_failed;
static char output_text[LOG_LINES * (LINE_SIZE + 2)];

static xui_widget_id widget(const char *id) {
    return xui_window_find(window, id);
}

static void caption(const char *id, const char *value) {
    xui_widget_id control = widget(id);
    const char *old = xui_window_get_text(window, control);
    if (!old || strcmp(old, value)) xui_window_set_text(window, control, value);
}

static void enable(const char *id, bool value) {
    xui_widget_id control = widget(id);
    if (xui_window_is_enabled(window, control) != value)
        xui_window_set_enabled(window, control, value);
}

static void style_window(void) {
    xui_theme theme;
    xui_window_get_theme(window, &theme);
    const xui_color ink = {24,35,39,255}, light = {248,250,250,255};
    const xui_color side = {244,247,247,255}, selected = {220,239,235,255};
    const xui_color teal = {12,105,97,255}, hover = {226,240,237,255};
    theme.tree = (xui_tree_style){side, hover, selected, ink, teal, 46, 12, 13, {0}};
    theme.button = (xui_button_style){light, hover, selected, teal, 12};
    theme.control.outline = (xui_color){194,208,209,255};
    if (!xui_window_set_theme(window, &theme)) ui_failed = true;
    xui_button_style primary = {teal, {15,126,116,255}, {8,83,77,255}, light, 13};
    xui_button_style add = {side, hover, selected, teal, 20};
    xui_button_style menu = {selected, {200,225,221,255}, hover, ink, 16};
    xui_window_set_button_style(window, widget("connect"), &primary);
    xui_window_set_button_style(window, widget("add"), &add);
    xui_window_set_button_style(window, widget("menu"), &menu);
}

static void refresh_profiles(void) {
    xui_tree_node nodes[PROFILE_LIMIT];
    char labels[PROFILE_LIMIT][PROFILE_NAME + 80], count[12];
    snprintf(count, sizeof(count), "%d", profile_count);
    caption("count", count);
    for (int i = 0; i < profile_count; ++i) {
        snprintf(labels[i], sizeof(labels[i]), "%s\n%s", profiles[i].name, mode(&details[i]));
        nodes[i] = (xui_tree_node){profiles[i].tag, labels[i], 0, false};
    }
    if (!xui_window_set_nodes(window, widget("list"), nodes, profile_count, false))
        ui_failed = true;
    if (selected >= 0)
        xui_window_set_tree_selection(window, widget("list"), profiles[selected].tag);
}

static bool open_xui(void) {
    HRSRC layout = FindResourceW(NULL, MAKEINTRESOURCEW(101), MAKEINTRESOURCEW(10));
    if (!layout) return false;
    window = xui_window_open(736, 464, "XTun");
    if (!window) return false;
    owner = xui_window_native_handle(window);
    char error[512] = {0};
    if (!owner || !xui_window_load_layout(window, LockResource(LoadResource(NULL, layout)),
                                           SizeofResource(NULL, layout), error, sizeof(error))) {
        fprintf(stderr, "XTun layout: %s\n", error);
        xui_window_destroy(window);
        return false;
    }
    if (!xui_window_set_size_limits(window, 680, 450, 0, 0) ||
        !xui_window_attach_tree_action(window, widget("list"), widget("menu"), 2)) ui_failed = true;
    HICON icon = LoadIconW(GetModuleHandleW(NULL), L"XTUN_ICON");
    if (icon) xui_window_set_icon(window, icon);
    style_window();
    caption("details", text[TXT_DETAILS]);
    caption("menu", "⋮");
    caption("subtitle", text[TXT_SUBTITLE]);
    caption("profiles", text[TXT_CONNECTION]);
    caption("add", "+");
    caption("serverKey", text[TXT_SERVER]);
    caption("addressKey", text[TXT_ADDRESS]);
    caption("peerKey", text[TXT_PEER]);
    caption("modeKey", text[TXT_MODE]);
    caption("copy", text[TXT_COPY]);
    xui_window_set_value(window, widget("autorun"), autorun);
    xui_window_set_value(window, widget("follow"), follow_log);
    refresh_profiles();
    return true;
}

static bool step_xui(bool smoke) {
    char error[256] = {0};
    if (!xui_window_step(window, smoke ? 0 : active >= 0 ? 32 : 200, error, sizeof(error))) {
        fprintf(stderr, "XTun: %s\n", error);
        ui_failed = true;
    }
    return !ui_failed && !xui_window_closed(window);
}

static void refresh_log(bool force) {
    xui_widget_id output = widget("output");
    float scroll, limit;
    if (!force && follow_log && xui_window_get_scroll(window, output, &scroll, &limit) &&
        scroll + 0.5f < limit) {
        follow_log = false;
        xui_window_set_value(window, widget("follow"), false);
    }
    if (!force && !pending_lines) return;
    const char *rows[LOG_LINES];
    size_t length = 0;
    for (int i = 0; i < line_count; ++i) {
        rows[i] = lines[(next_line + LOG_LINES - line_count + i) % LOG_LINES];
        length += snprintf(output_text + length, sizeof(output_text) - length,
                           "%s%s", i ? "\r\n" : "", rows[i]);
    }
    xui_window_scroll_mode mode = follow_log ? XUI_WINDOW_SCROLL_END : XUI_WINDOW_SCROLL_PRESERVE;
    if (!xui_window_append_lines(window, output, rows + line_count - pending_lines,
                                 pending_lines, LOG_LINES, mode)) ui_failed = true;
    pending_lines = 0;
    enable("copy", line_count > 0);
}

static enum Action update_xui(int admin, bool *log_open, enum Dialog *dialog, int error_text) {
    enum Action action = NONE;
    if (*dialog != NO_DIALOG) {
        wchar_t message[512];
        bool remove = *dialog == REMOVE_DIALOG;
        MultiByteToWideChar(CP_UTF8, 0, text[remove ? TXT_REMOVE_HINT : error_text], -1, message, 512);
        int result = MessageBoxW(owner, message, L"XTun", remove ?
            MB_YESNO | MB_DEFBUTTON2 | MB_ICONQUESTION : MB_OK | MB_ICONERROR);
        *dialog = NO_DIALOG;
        if (remove && result == IDYES) return CONFIRM_REMOVE;
    }
    xui_window_event event;
    while (xui_window_poll_event(window, &event)) {
        if (event.kind != XUI_WINDOW_WIDGET) continue;
        xui_widget_id id = event.data.widget;
        if (id == widget("list") && event.data.node_id) {
            for (int i = 0; i < profile_count; ++i)
                if (!strcmp(profiles[i].tag, event.data.node_id)) selected = i;
        } else if (id == widget("autorun")) {
            bool requested = event.data.value != 0;
            if (ui_set_autorun(requested)) autorun = requested;
            else {
                autorun_error = true;
                xui_window_set_value(window, id, autorun);
            }
        } else if (id == widget("follow")) {
            follow_log = event.data.value != 0;
            refresh_log(true);
        } else if (id == widget("log")) *log_open = !*log_open;
        else if (id == widget("copy")) {
            refresh_log(false);
            xui_window_set_clipboard(window, output_text);
        } else if (id == widget("add")) action = NEW_PROFILE;
        else if (selected >= 0 && active < 0 && id == widget("menu")) {
            xui_popup_item items[] = {{text[TXT_EDIT], true, false}, {text[TXT_REMOVE], true, false}};
            size_t choice = 0;
            if (xui_window_popup_menu_at(window, id, XUI_POPUP_ALIGN_RIGHT, items, 2, &choice) == XUI_WINDOW_OK)
                action = choice == 1 ? EDIT : REMOVE;
        }
        else if (selected >= 0 && state != STOPPING && id == widget("connect") &&
                 (selected == active || (admin && details[selected].available))) action = CONNECT_PROFILE;
        if (action != NONE) break;
    }

    const ProfileInfo *info = selected >= 0 ? &details[selected] : NULL;
    bool current = info && active == selected;
    bool live = current && state == CONNECTED && elapsed_seconds() - traffic_received < 3;
    enable("menu", info && active < 0);
    caption("route", info ? mode(info) : "");
    static int last_state = -1;
    int visible = !admin ? -2 : current ? (int)state : info && selected == failed ? CLIENT_ERROR : DISCONNECTED;
    if (visible != last_state) {
        last_state = visible;
        xui_color dot = visible == CONNECTED ? (xui_color){26,129,82,255} :
                        visible == CLIENT_ERROR ? (xui_color){180,56,56,255} :
                        visible == DISCONNECTED ? (xui_color){81,97,103,255} : (xui_color){173,113,24,255};
        xui_window_set_color(window, widget("dot"), dot);
        xui_window_set_color(window, widget("banner"), visible == CONNECTED ?
            (xui_color){226,242,237,255} : (xui_color){241,246,247,255});
    }
    enable("add", active < 0);
    enable("connect", info && state != STOPPING && (current || (admin && info->available)));
    caption("name", info ? profiles[selected].name : text[TXT_EMPTY]);
    caption("connect", text[current ? TXT_DISCONNECT : active >= 0 ? TXT_SWITCH : TXT_CONNECT]);
    caption("status", !info ? text[TXT_EMPTY_HINT] : !admin ? text[TXT_ADMIN_STATE] :
            text[current ? state : selected == failed ? CLIENT_ERROR : DISCONNECTED]);
    caption("server", info ? info->endpoint : "—");
    caption("address", info ? info->address : "—");
    caption("peer", info ? info->peer : "—");
    caption("mode", info ? mode(info) : "—");
    char buffer[256];
    traffic_caption(buffer, sizeof(buffer), text[TXT_UPLOAD], live ? upload_rate : 0);
    caption("upload", buffer);
    traffic_caption(buffer, sizeof(buffer), text[TXT_DOWNLOAD], live ? download_rate : 0);
    caption("download", buffer);
    snprintf(buffer, sizeof(buffer), "%s   %s", text[state], active >= 0 ? profiles[active].name : "");
    caption("footer", !admin ? text[TXT_ADMIN] : buffer);
    static int expanded = -1;
    if (expanded != *log_open) {
        expanded = *log_open;
        caption("logTitle", expanded ? "⌄  运行日志" : ">  运行日志");
        xui_window_set_visible(window, widget("logArea"), expanded);
        if (expanded) refresh_log(true);
    } else if (expanded) refresh_log(false);
    return action;
}
