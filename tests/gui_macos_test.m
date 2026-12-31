/* Use a temporary working directory and a pipe-only worker. No utun or sudo. */
#include "../ui/client_config_mac.m"
#include <assert.h>

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "--tunnel-worker")) {
        char c;
        puts("READY test");
        fflush(stdout);
        return read(STDIN_FILENO, &c, 1) == 0 ? 0 : 1;
    }
    @autoreleasepool {
        char directory[] = "/tmp/xtun-ui.XXXXXX";
        assert(mkdtemp(directory) && chdir(directory) == 0);
        Profile profiles[PROFILE_LIMIT] = {0};
        ProfileInfo details[PROFILE_LIMIT] = {0};
        assert(client_configs_load(profiles, details) == 0);
        Editor editor = {.profile = profiles, .creating = 1};
        assert(editor_read(&editor) && strstr(editor.source, "psk="));
        NSString *cfg = @"endpoint=192.0.2.1\naddress=10.77.0.2\npeer_address=10.77.0.1\n"
                         "psk=0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\n";
        assert(editor_save(&editor, @"测试", @"test", cfg));
        assert(!editor_save(&editor, @"Duplicate", @"test", cfg));
        editor.creating = 0;
        assert(!editor_save(&editor, @"Invalid", @"test", @"endpoint=invalid"));
        assert(client_configs_load(profiles, details) == 1);
        assert(!strcmp(profiles[0].name, "测试") && !details[0].full);
        assert(chmod("client.cfg", 0644) == 0);
        assert(editor_save(&editor, @"Updated", @"test", cfg));
        struct stat st;
        assert(stat("client.cfg", &st) == 0 && (st.st_mode & 0777) == 0600);
        for (int run = 0; run < 2; ++run) {
            unsigned long error, status = 1;
            assert(ui_start("test", &error));
            int ready = 0, running = 1;
            for (int i = 0; i < 500 && running; ++i) {
                char buf[128];
                running = ui_poll(buf, sizeof(buf), &status);
                if (strstr(buf, "READY test")) {
                    ready = 1;
                    ui_stop();
                }
                usleep(10000);
            }
            assert(ready && !running && !status);
        }
        assert(client_config_remove(profiles));
        assert(client_configs_load(profiles, details) == 0);
        FILE *hidden = fopen("client.cfg", "a");
        assert(hidden && fputs("test.label=Hidden\n", hidden) >= 0 && !fclose(hidden));
        editor.creating = 1;
        assert(!editor_save(&editor, @"Hidden", @"test", cfg));
        assert(save_failure == SAVE_TAGS);
        assert(!unlink("client.cfg") && !chdir("/") && !rmdir(directory));
        puts("PASS macOS profile save, rollback, permissions and worker restart");
    }
    return 0;
}
