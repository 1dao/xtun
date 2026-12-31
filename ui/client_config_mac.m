/* macOS profile storage and AppKit profile editor. */
#import <AppKit/AppKit.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "client_config.h"
#include "process.h"
#include "xtun.h"

static char config_path[PROFILE_PATH];
enum SaveFailure { SAVE_IDENTITY, SAVE_ENCODING, SAVE_TAGS, SAVE_TEMP, SAVE_WRITE, SAVE_FIELDS, SAVE_VALIDATE, SAVE_REPLACE };
static enum SaveFailure save_failure;
static int save_errno;

const char *client_config_path(void) { return config_path; }

static int init_path(void) {
    if (config_path[0]) return 1;
    char directory[PROFILE_PATH];
    if (!getcwd(directory, sizeof(directory))) return 0;
    int n = snprintf(config_path, sizeof(config_path), "%s%s%s", directory,
                     !strcmp(directory, "/") ? "" : "/", XT_CLIENT_CONFIG);
    if (n <= 0 || (size_t)n >= sizeof(config_path)) {
        config_path[0] = 0;
        return 0;
    }
    return 1;
}

static int valid_utf8(const char *text) {
    const unsigned char *p = (const unsigned char *)text;
    while (*p) {
        if (*p < 0x80) { ++p; continue; }
        unsigned value;
        int extra;
        if (*p >= 0xC2 && *p <= 0xDF) { value = *p & 0x1Fu; extra = 1; }
        else if (*p >= 0xE0 && *p <= 0xEF) { value = *p & 0x0Fu; extra = 2; }
        else if (*p >= 0xF0 && *p <= 0xF4) { value = *p & 0x07u; extra = 3; }
        else return 0;
        ++p;
        for (int i = 0; i < extra; ++i) {
            if ((*p & 0xC0) != 0x80) return 0;
            value = (value << 6) | (*p & 0x3Fu);
            ++p;
        }
        if (extra == 2 && (value < 0x800 || (value >= 0xD800 && value <= 0xDFFF))) return 0;
        if (extra == 3 && (value < 0x10000 || value > 0x10FFFF)) return 0;
    }
    return 1;
}

/* Return the file's ordered tag list without retaining xargs state. */
static int load_tags(XtTag tags[XT_TAG_LIMIT]) {
    struct stat st;
    if (lstat(config_path, &st)) return errno == ENOENT ? 0 : -1;
    if (!S_ISREG(st.st_mode)) { errno = EINVAL; return -1; }
    if (xargs_load_config(config_path)) {
        return -1;
    }
    /* Removing the last profile writes tags=; this is a valid empty GUI list. */
    const char *explicit_tags = xargs_get("tags");
    int count = explicit_tags && !*explicit_tags ? 0 : xt_config_tags(config_path, tags);
    xargs_cleanup();
    if (count < 0) errno = 0; /* Parse failures have no system error detail. */
    return count;
}

int client_configs_load(Profile profiles[PROFILE_LIMIT], ProfileInfo info[PROFILE_LIMIT]) {
    if (!init_path()) return -1;
    XtTag tags[XT_TAG_LIMIT];
    int count = load_tags(tags);
    if (count <= 0) return count;
    if (xargs_load_config(config_path)) return -1;
    for (int i = 0; i < count; ++i) {
        const char *tag = tags[i];
        strcpy(profiles[i].tag, tag);
        const char *label = xt_cfg_value(tag, "label");
        if (!label || !*label || strlen(label) >= PROFILE_NAME || !valid_utf8(label)) label = tag;
        strcpy(profiles[i].name, label);

        const char *host = xt_cfg_value(tag, "endpoint"), *port = xt_cfg_value(tag, "port");
        const char *address = xt_cfg_value(tag, "address"), *peer = xt_cfg_value(tag, "peer_address");
        const char *full = xt_cfg_value(tag, "full_tunnel");
        memset(&info[i], 0, sizeof(info[i]));
        if (host && *host)
            snprintf(info[i].endpoint, sizeof(info[i].endpoint), "%s:%s", host, port ? port : "51215");
        if (address) snprintf(info[i].address, sizeof(info[i].address), "%s", address);
        if (peer) snprintf(info[i].peer, sizeof(info[i].peer), "%s", peer);
        /* macOS clients default to split routing when full_tunnel is omitted. */
        info[i].full = full && (!strcmp(full, "true") || !strcmp(full, "1"));
        info[i].available = host && *host;
    }
    xargs_cleanup();
    return count;
}

static const char *assignment(const char *line, size_t *length) {
    while (*line == ' ' || *line == '\t') ++line;
    if (*line == '#' || !*line) return NULL;
    const char *end = strchr(line, '=');
    if (!end) return NULL;
    while (end > line && (end[-1] == ' ' || end[-1] == '\t')) --end;
    if (end == line) return NULL;
    *length = (size_t)(end - line);
    return line;
}
static int matches_tag(const char *key, size_t length, const char *tag) {
    size_t prefix = strlen(tag);
    return length > prefix && key[prefix] == '.' && !memcmp(key, tag, prefix);
}

static int write_tag_fields(FILE *file, const Profile *profile, char *body) {
    if (fprintf(file, "\n%s.label=%s\n", profile->tag, profile->name) < 0) return 0;
    while (*body) {
        char *next = strchr(body, '\n');
        if (next) *next++ = 0;
        size_t length = strlen(body);
        if (length && body[length - 1] == '\r') body[length - 1] = 0;
        while (*body == ' ' || *body == '\t') ++body;
        if (*body == '#' || !*body) {
            if (*body && fprintf(file, "%s\n", body) < 0) return 0;
        } else {
            size_t key_length;
            const char *key = assignment(body, &key_length);
            if (!key || key_length > 64 || (key_length == 5 && !memcmp(key, "label", 5))) return 0;
            for (size_t i = 0; i < key_length; ++i)
                if (!((key[i] >= 'a' && key[i] <= 'z') || key[i] == '_' ||
                      (key[i] >= '0' && key[i] <= '9'))) return 0;
            if (strlen(body) + strlen(profile->tag) + 2 >= 4096 ||
                fprintf(file, "%s.%s\n", profile->tag, body) < 0) return 0;
        }
        if (!next) break;
        body = next;
    }
    return 1;
}

/* Rewrite just the tag list and one section, then validate before replacing. */
static int update_config(const Profile *profile, char *body, int creating) {
    save_failure = SAVE_TAGS;
    save_errno = 0;
    XtTag tags[XT_TAG_LIMIT];
    int count = load_tags(tags);
    if (count < 0) {
        save_errno = errno;
        return 0;
    }
    int index = xt_find_tag(tags, count, profile->tag);
    if (creating ? (index >= 0 || count == XT_TAG_LIMIT) : index < 0) return 0;
    if (creating) strcpy(tags[count++], profile->tag);

    char directory[PROFILE_PATH], temp[PROFILE_PATH];
    strcpy(directory, config_path);
    char *slash = strrchr(directory, '/');
    if (!slash) return 0;
    *slash = 0;
    save_failure = SAVE_TEMP;
    int temp_len = snprintf(temp, sizeof(temp), "%s/.xtun-XXXXXX", directory);
    if (temp_len <= 0 || (size_t)temp_len >= sizeof(temp)) return 0;
    int fd = mkstemp(temp);
    if (fd < 0) {
        save_errno = errno;
        return 0;
    }

    struct stat existing = {0};
    int have_existing = lstat(config_path, &existing) == 0;
    int new_file = !have_existing && errno == ENOENT && creating;
    if ((!have_existing && !new_file) || (have_existing && !S_ISREG(existing.st_mode))) {
        save_errno = have_existing ? EINVAL : errno;
        close(fd);
        unlink(temp);
        return 0;
    }
    /* A profile may contain a PSK. Never copy group/world or special bits. */
    struct stat owner = existing;
    if ((new_file && stat(directory, &owner)) || fchmod(fd, 0600) ||
        (geteuid() == 0 && fchown(fd, owner.st_uid, owner.st_gid))) {
        save_errno = errno;
        close(fd);
        unlink(temp);
        return 0;
    }

    save_failure = SAVE_WRITE;
    FILE *source = have_existing ? fopen(config_path, "rb") : NULL;
    int source_error = !source && have_existing ? errno : 0;
    FILE *target = fdopen(fd, "wb");
    if (!target) {
        save_errno = errno;
        if (source) fclose(source);
        close(fd);
        unlink(temp);
        return 0;
    }
    int ok = source || new_file;
    if (!ok) save_errno = source_error;
    if (ok) ok = fputs("tags=", target) >= 0;
    int written = 0;
    for (int i = 0; i < count && ok; ++i) {
        if (!body && i == index) continue;
        ok = fprintf(target, "%s%s", written++ ? "," : "", tags[i]) >= 0;
    }
    if (ok) ok = fputc('\n', target) != EOF;
    char line[4096];
    while (ok && source && fgets(line, sizeof(line), source)) {
        if (!strchr(line, '\n') && !feof(source)) { ok = 0; break; }
        size_t length;
        const char *key = assignment(line, &length);
        /* An explicit tags list may hide sections. Never replace one on Add. */
        if (creating && key && matches_tag(key, length, profile->tag)) {
            save_failure = SAVE_TAGS;
            ok = 0;
            break;
        }
        if (key && ((length == 4 && !memcmp(key, "tags", 4)) ||
                    matches_tag(key, length, profile->tag))) continue;
        ok = fputs(line, target) >= 0;
    }
    if (source) {
        if (ferror(source)) ok = 0;
        fclose(source);
    }
    if (ok && body) {
        save_failure = SAVE_FIELDS;
        ok = write_tag_fields(target, profile, body);
    }
    if (ok) save_failure = SAVE_WRITE;
    if (ok && fflush(target)) {
        save_errno = errno;
        ok = 0;
    }
    if (ok && fsync(fileno(target))) {
        save_errno = errno;
        ok = 0;
    }
    if (fclose(target) && ok) {
        save_errno = errno;
        ok = 0;
    }
    if (ok && body) {
        save_failure = SAVE_VALIDATE;
        ok = ui_check_config(temp, profile->tag);
    }
    if (ok) {
        save_failure = SAVE_REPLACE;
        struct stat now;
        int exists = lstat(config_path, &now) == 0;
        if (exists != have_existing || (!exists && errno != ENOENT) ||
            (exists && (now.st_dev != existing.st_dev || now.st_ino != existing.st_ino ||
                        now.st_mtimespec.tv_sec != existing.st_mtimespec.tv_sec ||
                        now.st_mtimespec.tv_nsec != existing.st_mtimespec.tv_nsec))) {
            save_errno = EBUSY;
            ok = 0;
        } else if (rename(temp, config_path)) {
            save_errno = errno;
            ok = 0;
        }
    }
    if (!ok) unlink(temp);
    return ok;
}
int client_config_remove(const Profile *profile) { return update_config(profile, NULL, 0); }

enum { CFG_LIMIT = 16384 };
typedef struct {
    Profile *profile;
    char source[CFG_LIMIT];
    int chinese, creating;
} Editor;

static int editor_read(Editor *editor) {
    if (editor->creating) {
        static const char defaults[] =
            "endpoint=\nport=51215\nidentity=xtun_client\n"
            "name=xtun0\naddress=10.77.0.2\npeer_address=10.77.0.1\n";
        strcpy(editor->source, defaults);
        if (!xargs_load_config(config_path)) {
            if (!xargs_get("psk")) strcat(editor->source, "psk=\n");
            xargs_cleanup();
        } else if (errno == ENOENT) strcat(editor->source, "psk=\n");
        return 1;
    }
    FILE *file = fopen(config_path, "rb");
    if (!file) return 0;
    char line[4096];
    size_t used = 0, prefix = strlen(editor->profile->tag) + 1;
    int ok = 1;
    while (fgets(line, sizeof(line), file)) {
        if (!strchr(line, '\n') && !feof(file)) { ok = 0; break; }
        size_t length;
        const char *key = assignment(line, &length);
        if (!key || !matches_tag(key, length, editor->profile->tag) ||
            (length - prefix == 5 && !memcmp(key + prefix, "label", 5))) continue;
        const char *field = key + prefix;
        size_t n = strlen(field);
        while (n && (field[n - 1] == '\r' || field[n - 1] == '\n')) --n;
        if (used + n + 2 >= sizeof(editor->source)) { ok = 0; break; }
        memcpy(editor->source + used, field, n);
        used += n;
        editor->source[used++] = '\n';
    }
    if (ferror(file)) ok = 0;
    fclose(file);
    editor->source[used] = 0;
    return ok;
}

static NSString *editor_string(const char *bytes) {
    size_t length = strlen(bytes);
    NSString *string = [[NSString alloc] initWithBytes:bytes length:length
                                              encoding:NSUTF8StringEncoding];
    if (!string)
        string = [[NSString alloc] initWithBytes:bytes length:length
                                        encoding:NSISOLatin1StringEncoding];
    return string;
}

static NSString *failure_text(Editor *editor) {
    static const char *const zh[] = {
        "配置名称或标签无效。名称不能为空，标签仅允许英文字母、数字、下划线和短横线。",
        "CFG 内容为空，过长，或包含当前系统编码无法表示的字符。",
        "无法读取配置列表，或当前标签不存在（新建时可能与已有标签重复）。",
        "无法在配置目录创建临时文件。请检查目录写入权限。",
        "无法完整读取或写入配置文件。请检查文件权限、磁盘空间和行长度。",
        "CFG 字段格式无效。每行应为 字段=值；编辑框中不要添加标签前缀，也不要填写 label。",
        "生成的配置未通过校验。请检查字段取值、地址、路由及 64 位十六进制密钥。",
        "无法替换 client.cfg。请检查文件是否只读、被占用，或缺少写入权限。"
    };
    static const char *const en[] = {
        "Invalid profile name or tag. Use a nonempty name and an ASCII letter/digit/underscore/hyphen tag.",
        "CFG text is empty, too long, or contains characters unavailable in the system encoding.",
        "Cannot read the profile list, find the current tag, or create a duplicate tag.",
        "Cannot create a temporary file in the configuration directory. Check write permissions.",
        "Cannot fully read or write the configuration. Check permissions, disk space, and line lengths.",
        "Invalid CFG field syntax. Use field=value without a tag prefix or label field.",
        "Configuration validation failed. Check field values, addresses, routes, and the 64-digit hexadecimal PSK.",
        "Cannot replace client.cfg. Check for a read-only file, file locks, or missing write permissions."
    };
    unsigned index = (unsigned)save_failure;
    if (index >= sizeof(zh) / sizeof(*zh)) index = 0;
    NSString *detail = [NSString stringWithUTF8String:editor->chinese ? zh[index] : en[index]];
    if (save_errno) {
        const char *reason = strerror(save_errno);
        if (editor->chinese)
            detail = [NSString stringWithFormat:@"%@\n\n系统错误 %d: %s\n%s", detail,
                      save_errno, reason ? reason : "", config_path];
        else
            detail = [NSString stringWithFormat:@"%@\n\nSystem error %d: %s\n%s", detail,
                      save_errno, reason ? reason : "", config_path];
    }
    return detail;
}

static int editor_save(Editor *editor, NSString *nameValue, NSString *tagValue, NSString *cfgValue) {
    save_failure = SAVE_IDENTITY;
    save_errno = 0;
    const char *name = nameValue.UTF8String;
    const char *tag = tagValue.UTF8String;
    Profile updated = *editor->profile;
    if (!name || !*name || strpbrk(name, "#\r\n") || nameValue.length > 40 ||
        strlen(name) >= sizeof(updated.name) || !valid_utf8(name) ||
        !tag || !xt_tag_valid(tag)) return 0;
    strcpy(updated.name, name);
    strcpy(updated.tag, tag);
    save_failure = SAVE_ENCODING;
    NSData *data = [cfgValue dataUsingEncoding:NSUTF8StringEncoding];
    if (!data || data.length == 0 || data.length >= CFG_LIMIT ||
        memchr(data.bytes, 0, data.length)) return 0;
    char content[CFG_LIMIT];
    memcpy(content, data.bytes, data.length);
    content[data.length] = 0;
    if (!update_config(&updated, content, editor->creating)) return 0;
    *editor->profile = updated;
    return 1;
}

static void show_error(NSWindow *owner, Editor *editor) {
    NSString *title = [NSString stringWithUTF8String:editor->chinese ? "保存失败" : "Save failed"];
    NSAlert *alert = [[NSAlert alloc] init];
    alert.messageText = title;
    alert.informativeText = failure_text(editor);
    alert.alertStyle = NSAlertStyleWarning;
    [alert addButtonWithTitle:[NSString stringWithUTF8String:editor->chinese ? "确定" : "OK"]];
    if (owner) alert.window.appearance = owner.effectiveAppearance;
    [alert runModal];
}

static NSTextField *editor_label(NSString *text, BOOL right) {
    NSTextField *label = [NSTextField labelWithString:text];
    label.font = [NSFont systemFontOfSize:13];
    label.alignment = right ? NSTextAlignmentRight : NSTextAlignmentLeft;
    return label;
}

static NSTextField *editor_field(NSString *value, BOOL editable) {
    NSTextField *field = [[NSTextField alloc] initWithFrame:NSZeroRect];
    field.stringValue = value ? value : @"";
    field.font = [NSFont systemFontOfSize:13];
    field.usesSingleLineMode = YES;
    field.lineBreakMode = NSLineBreakByTruncatingTail;
    field.editable = editable;
    field.selectable = YES;
    field.bezeled = YES;
    field.bezelStyle = NSTextFieldSquareBezel;
    return field;
}

int client_config_edit(Profile *profile, ui_window_owner owner, const void *style, int chinese, int creating) {
    (void)style;
    if (!init_path()) return -1;
    Editor editor = {.profile = profile, .chinese = chinese, .creating = creating};
    if (!editor_read(&editor)) return -1;
    NSString *nameValue = [NSString stringWithUTF8String:profile->name];
    NSString *tagValue = [NSString stringWithUTF8String:profile->tag];
    NSString *cfgValue = editor_string(editor.source);
    if (!nameValue || !tagValue || !cfgValue) return -1;

    NSWindow *ownerWindow = (__bridge NSWindow *)owner;
    NSString *windowTitle = [NSString stringWithUTF8String:chinese ? "XTun 配置编辑" : "XTun profile editor"];
    NSString *nameLabelText = [NSString stringWithUTF8String:chinese ? "配置名称" : "Profile name"];
    NSString *tagLabelText = [NSString stringWithUTF8String:chinese ? "配置标签（Tag）" : "Tag"];
    NSString *cfgLabelText = [NSString stringWithUTF8String:chinese ?
        "客户端配置（CFG）。可设置 psk，或沿用全局密钥。" :
        "Client configuration (CFG). Set psk or inherit the shared key."];
    NSString *saveTitle = [NSString stringWithUTF8String:chinese ? "保存" : "Save"];
    NSString *cancelTitle = [NSString stringWithUTF8String:chinese ? "取消" : "Cancel"];

    for (;;) @autoreleasepool {
        NSView *accessory = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 600, 390)];
        NSTextField *nameField = editor_field(nameValue, YES);
        nameField.frame = NSMakeRect(140, 352, 450, 26);
        NSTextField *tagField = editor_field(tagValue, creating);
        tagField.frame = NSMakeRect(140, 314, 450, 26);
        NSTextField *nameLabel = editor_label(nameLabelText, YES);
        nameLabel.frame = NSMakeRect(0, 355, 130, 20);
        NSTextField *tagLabel = editor_label(tagLabelText, YES);
        tagLabel.frame = NSMakeRect(0, 317, 130, 20);
        NSTextField *cfgLabel = editor_label(cfgLabelText, NO);
        cfgLabel.frame = NSMakeRect(0, 282, 590, 20);
        cfgLabel.font = [NSFont systemFontOfSize:12];
        cfgLabel.textColor = [NSColor secondaryLabelColor];

        NSScrollView *scroll = [[NSScrollView alloc] initWithFrame:NSMakeRect(0, 0, 590, 268)];
        scroll.hasVerticalScroller = YES;
        scroll.hasHorizontalScroller = NO;
        scroll.autohidesScrollers = YES;
        scroll.borderType = NSBezelBorder;
        NSTextView *textView = [[NSTextView alloc] initWithFrame:NSMakeRect(0, 0, 570, 268)];
        textView.minSize = NSMakeSize(0, 0);
        textView.maxSize = NSMakeSize(CGFLOAT_MAX, CGFLOAT_MAX);
        textView.verticallyResizable = YES;
        textView.horizontallyResizable = NO;
        textView.autoresizingMask = NSViewWidthSizable;
        textView.textContainer.containerSize = NSMakeSize(570, CGFLOAT_MAX);
        textView.textContainer.widthTracksTextView = YES;
        textView.font = [NSFont monospacedSystemFontOfSize:12 weight:NSFontWeightRegular];
        textView.richText = NO;
        textView.allowsUndo = YES;
        textView.automaticQuoteSubstitutionEnabled = NO;
        textView.automaticDashSubstitutionEnabled = NO;
        textView.automaticTextReplacementEnabled = NO;
        textView.automaticSpellingCorrectionEnabled = NO;
        textView.string = cfgValue;
        scroll.documentView = textView;

        [accessory addSubview:nameLabel];
        [accessory addSubview:nameField];
        [accessory addSubview:tagLabel];
        [accessory addSubview:tagField];
        [accessory addSubview:cfgLabel];
        [accessory addSubview:scroll];

        NSAlert *alert = [[NSAlert alloc] init];
        alert.messageText = windowTitle;
        alert.informativeText = @"";
        alert.alertStyle = NSAlertStyleInformational;
        [alert addButtonWithTitle:saveTitle];
        [alert addButtonWithTitle:cancelTitle];
        alert.accessoryView = accessory;
        if (ownerWindow) alert.window.appearance = ownerWindow.effectiveAppearance;
        NSModalResponse response = [alert runModal];
        if (response != NSAlertFirstButtonReturn) return 0;

        NSString *enteredName = nameField.stringValue;
        NSString *enteredTag = tagField.stringValue;
        NSString *enteredCfg = textView.string;
        if (editor_save(&editor, enteredName, enteredTag, enteredCfg)) return 1;
        nameValue = enteredName;
        tagValue = enteredTag;
        cfgValue = enteredCfg;
        show_error(ownerWindow, &editor);
    }
}
