#include "host/tr_update.h"
#include "panel/tr_panel_view.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int g_checks = 0;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        ++g_checks;                                                                      \
        if (!(cond)) {                                                                   \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);              \
            exit(1);                                                                     \
        }                                                                                \
    } while (0)

static int64_t now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

static void test_semver_comparisons(void) {
    /* Strict upgrades */
    CHECK(tr_update_semver_is_newer("2.2.0", "2.1.0"));
    CHECK(tr_update_semver_is_newer("v2.2.0", "2.1.0"));
    CHECK(tr_update_semver_is_newer("V2.2.1", "v2.2.0"));
    CHECK(tr_update_semver_is_newer("3.0.0", "2.99.99"));
    CHECK(tr_update_semver_is_newer("2.10.0", "2.2.9"));
    CHECK(tr_update_semver_is_newer("2.1.1", "2.1"));
    CHECK(tr_update_semver_is_newer(" 2.2.0 \n", "2.1.0"));
    CHECK(tr_update_semver_is_newer("2.2.0", "2.2.0-rc1"));

    /* SemVer 2.0 prerelease precedence */
    CHECK(tr_update_semver_is_newer("2.2.0-rc.2", "2.2.0-rc.1"));
    CHECK(tr_update_semver_is_newer("2.2.0-rc.10", "2.2.0-rc.2"));
    CHECK(tr_update_semver_is_newer("2.2.0-rc2", "2.2.0-rc1"));
    CHECK(tr_update_semver_is_newer("2.2.0-alpha.beta", "2.2.0-alpha.1"));
    CHECK(tr_update_semver_is_newer("2.2.0-alpha.1", "2.2.0-alpha"));
    CHECK(tr_update_semver_is_newer("2.2.0-beta", "2.2.0-alpha.9"));
    CHECK(!tr_update_semver_is_newer("2.2.0-rc.1", "2.2.0-rc.2"));
    CHECK(!tr_update_semver_is_newer("2.2.0-rc.2", "2.2.0-rc.10"));
    CHECK(!tr_update_semver_is_newer("2.2.0-alpha.1", "2.2.0-alpha.beta"));
    CHECK(!tr_update_semver_is_newer("2.2.0-alpha", "2.2.0-alpha.1"));
    CHECK(!tr_update_semver_is_newer("2.2.0-rc.1", "2.2.0-rc.1"));

    /* Equal & downgrade rejections */
    CHECK(!tr_update_semver_is_newer("2.1.0", "2.1.0"));
    CHECK(!tr_update_semver_is_newer("v2.1.0", "2.1.0"));
    CHECK(!tr_update_semver_is_newer("2.1", "2.1.0"));
    CHECK(!tr_update_semver_is_newer("2.0.9", "2.1.0"));
    CHECK(!tr_update_semver_is_newer("1.9.9", "2.0.0"));
    CHECK(!tr_update_semver_is_newer("2.2.0-rc1", "2.2.0"));

    /* Malformed inputs */
    CHECK(!tr_update_semver_is_newer("", "2.1.0"));
    CHECK(!tr_update_semver_is_newer("2.2.0", ""));
    CHECK(!tr_update_semver_is_newer(NULL, "2.1.0"));
    CHECK(!tr_update_semver_is_newer("2.2.0", NULL));
    CHECK(!tr_update_semver_is_newer("v", "2.1.0"));
    CHECK(!tr_update_semver_is_newer("2", "1.0.0"));
    CHECK(!tr_update_semver_is_newer("2..0", "2.0.0"));
    CHECK(!tr_update_semver_is_newer("2.2.0.", "2.1.0"));
    CHECK(!tr_update_semver_is_newer("2.2.0abc", "2.1.0"));
    CHECK(!tr_update_semver_is_newer("-2.2.0", "2.1.0"));
    CHECK(!tr_update_semver_is_newer("2.2.0-", "2.1.0"));
    CHECK(!tr_update_semver_is_newer("2.2.0+", "2.1.0"));
    CHECK(!tr_update_semver_is_newer("2.2.0-rc..1", "2.1.0"));
    CHECK(!tr_update_semver_is_newer("2.2.0-.rc1", "2.1.0"));
    CHECK(!tr_update_semver_is_newer("2.2.0-rc1.", "2.1.0"));
    CHECK(!tr_update_semver_is_newer("2.2.0;rm -rf /", "2.1.0"));
}

static void test_manifest_parsing(void) {
    tr_update_info_t info;

    /* Valid full latest.json matching updates.tailremote.com schema */
    const char *full_json =
        "{"
        "  \"version\": \"2.2.0\","
        "  \"notes\": \"Linux update notifications and bug fixes.\","
        "  \"platforms\": {"
        "    \"linux-arch-" TR_UPDATE_PKG_ARCH "\": {"
        "      \"version\": \"2.2.0\","
        "      \"urls\": [\"https://github.com/LewisOrton/tailremote/releases/download/v2.2.0/tailremote-2.2.0-1-" TR_UPDATE_PKG_ARCH ".pkg.tar.zst\"],"
        "      \"sha256\": \"0123456789abcdef\""
        "    }"
        "  }"
        "}";
    CHECK(tr_update_parse_manifest(full_json, strlen(full_json), "2.1.0", &info));
    CHECK(info.available == true);
    CHECK(strcmp(info.current, "2.1.0") == 0);
    CHECK(strcmp(info.latest, "2.2.0") == 0);
    CHECK(strcmp(info.notes, "Linux update notifications and bug fixes.") == 0);
    CHECK(strcmp(info.release_url, "https://github.com/LewisOrton/tailremote/releases/tag/v2.2.0") == 0);
    CHECK(strcmp(info.pkg_url, "https://github.com/LewisOrton/tailremote/releases/download/v2.2.0/tailremote-2.2.0-1-" TR_UPDATE_PKG_ARCH ".pkg.tar.zst") == 0);

    /* Up-to-date and downgrade cases */
    CHECK(tr_update_parse_manifest(full_json, strlen(full_json), "2.2.0", &info));
    CHECK(info.available == false);
    CHECK(strcmp(info.latest, "2.2.0") == 0);

    CHECK(tr_update_parse_manifest(full_json, strlen(full_json), "2.3.0", &info));
    CHECK(info.available == false);

    /* Minimal manifest with custom releaseUrl */
    const char *min_json =
        "{\"version\":\"v2.2.1\",\"releaseUrl\":\"https://tailremote.com/releases/v2.2.1\"}";
    CHECK(tr_update_parse_manifest(min_json, strlen(min_json), "2.1.0", &info));
    CHECK(info.available == true);
    CHECK(strcmp(info.latest, "2.2.1") == 0);
    CHECK(strcmp(info.release_url, "https://tailremote.com/releases/v2.2.1") == 0);

    /* Platform-specific version overrides top-level version */
    const char *plat_override =
        "{\"version\":\"2.1.0\",\"platforms\":{\"linux-arch-" TR_UPDATE_PKG_ARCH "\":{\"version\":\"2.2.3\"}}}";
    CHECK(tr_update_parse_manifest(plat_override, strlen(plat_override), "2.1.0", &info));
    CHECK(info.available == true);
    CHECK(strcmp(info.latest, "2.2.3") == 0);

    /* Unsafe releaseUrl is ignored and falls back to GitHub tag URL */
    const char *unsafe_url_json =
        "{\"version\":\"2.2.0\",\"releaseUrl\":\"javascript:alert(1)\"}";
    CHECK(tr_update_parse_manifest(unsafe_url_json, strlen(unsafe_url_json), "2.1.0", &info));
    CHECK(info.available == true);
    CHECK(strcmp(info.release_url, "https://github.com/LewisOrton/tailremote/releases/tag/v2.2.0") == 0);

    /* Malformed JSON & invalid manifests */
    CHECK(!tr_update_parse_manifest("", 0, "2.1.0", &info));
    CHECK(!tr_update_parse_manifest("{bad json", 9, "2.1.0", &info));
    CHECK(!tr_update_parse_manifest("[]", 2, "2.1.0", &info));
    CHECK(!tr_update_parse_manifest("{}", 2, "2.1.0", &info));
    CHECK(!tr_update_parse_manifest("{\"version\":123}", 15, "2.1.0", &info));
    CHECK(!tr_update_parse_manifest("{\"version\":\"not-a-ver\"}", 23, "2.1.0", &info));
}

static void test_command_formatting(void) {
    char cmd[512];

    /* Trusted GitHub pkg URL is preserved and single-quoted */
    CHECK(tr_update_format_command(
        "2.2.0",
        "https://github.com/LewisOrton/tailremote/releases/download/v2.2.0/tailremote-2.2.0-1-" TR_UPDATE_PKG_ARCH ".pkg.tar.zst?download=1",
        cmd, sizeof(cmd)));
    CHECK(strstr(cmd, "sudo pacman -U 'https://github.com/LewisOrton/tailremote/releases/download/v2.2.0/tailremote-2.2.0-1-" TR_UPDATE_PKG_ARCH ".pkg.tar.zst?download=1'") != NULL);
    CHECK(strstr(cmd, "systemctl --user restart tailremote-host.service") != NULL);

    /* Single quote in pkg URL is rejected and falls back to canonical GitHub URL */
    CHECK(!tr_update_is_safe_url("https://github.com/LewisOrton/tailremote/releases/download/v2.2.0/a'b.pkg.tar.zst"));
    CHECK(tr_update_format_command(
        "2.2.0",
        "https://github.com/LewisOrton/tailremote/releases/download/v2.2.0/a'b.pkg.tar.zst",
        cmd, sizeof(cmd)));
    CHECK(strstr(cmd, "a'b") == NULL);
    CHECK(strstr(cmd, "'https://github.com/LewisOrton/tailremote/releases/download/v2.2.0/tailremote-2.2.0-1-" TR_UPDATE_PKG_ARCH ".pkg.tar.zst'") != NULL);

    /* Untrusted / shell-injection pkg URL falls back to canonical GitHub URL */
    CHECK(tr_update_format_command(
        "2.2.0",
        "https://evil.example.com/pkg;rm -rf /",
        cmd, sizeof(cmd)));
    CHECK(strstr(cmd, "evil.example.com") == NULL);
    CHECK(strstr(cmd, "'https://github.com/LewisOrton/tailremote/releases/download/v2.2.0/tailremote-2.2.0-1-" TR_UPDATE_PKG_ARCH ".pkg.tar.zst'") != NULL);

    /* Invalid version fails */
    CHECK(!tr_update_format_command("2.2.0;id", NULL, cmd, sizeof(cmd)));
    CHECK(!tr_update_format_command("", NULL, cmd, sizeof(cmd)));
}

typedef struct {
    atomic_bool *stop_flag;
    bool result;
} cancel_ctx_t;

static void *fetch_worker(void *arg) {
    cancel_ctx_t *ctx = (cancel_ctx_t *)arg;
    tr_update_info_t info;
    ctx->result = tr_update_fetch("2.1.0", ctx->stop_flag, &info);
    return NULL;
}

static void test_fetch_cancellation(void) {
    /* Pre-cancelled stop flag returns immediately */
    atomic_bool pre_stop = true;
    tr_update_info_t info;
    CHECK(!tr_update_fetch("2.1.0", &pre_stop, &info));

    /* Mid-flight cancellation against a stalled local TCP listener */
    int srv = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(srv >= 0);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    CHECK(bind(srv, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    CHECK(listen(srv, 4) == 0);
    socklen_t alen = sizeof(addr);
    CHECK(getsockname(srv, (struct sockaddr *)&addr, &alen) == 0);

    char url[128];
    snprintf(url, sizeof(url), "http://127.0.0.1:%u/latest.json", (unsigned)ntohs(addr.sin_port));
    CHECK(setenv("TAILREMOTE_UPDATE_URL", url, 1) == 0);

    atomic_bool stop = false;
    cancel_ctx_t ctx = { .stop_flag = &stop, .result = true };
    int64_t t0 = now_ms();
    pthread_t th;
    CHECK(pthread_create(&th, NULL, fetch_worker, &ctx) == 0);

    struct timespec sleep_ts = { 0, 120 * 1000 * 1000 };
    nanosleep(&sleep_ts, NULL);
    atomic_store(&stop, true);
    CHECK(pthread_join(th, NULL) == 0);
    int64_t elapsed = now_ms() - t0;

    unsetenv("TAILREMOTE_UPDATE_URL");
    close(srv);

    CHECK(ctx.result == false);
    CHECK(elapsed < 2000);
}

static void test_terminal_argv_builder(void) {
    const char *argv[8];
    const char *cmd = "sudo pacman -U 'https://dl.tailremote.com/releases/v2.2.0/pkg.zst'";
    const char *script = "sudo pacman -U 'https://dl.tailremote.com/releases/v2.2.0/pkg.zst' || read";

    CHECK(tr_update_build_terminal_argv("omarchy-launch-floating-terminal-with-presentation",
                                        cmd, script, argv));
    CHECK(strcmp(argv[0], "omarchy-launch-floating-terminal-with-presentation") == 0);
    CHECK(strcmp(argv[1], cmd) == 0);
    CHECK(argv[2] == NULL);

    CHECK(tr_update_build_terminal_argv("xdg-terminal-exec", cmd, script, argv));
    CHECK(strcmp(argv[0], "xdg-terminal-exec") == 0);
    CHECK(strcmp(argv[1], "bash") == 0 && strcmp(argv[2], "-c") == 0 && strcmp(argv[3], script) == 0);
    CHECK(argv[4] == NULL);

    CHECK(tr_update_build_terminal_argv("ghostty", cmd, script, argv));
    CHECK(strcmp(argv[0], "ghostty") == 0 && strcmp(argv[1], "-e") == 0 && strcmp(argv[2], "bash") == 0);

    CHECK(tr_update_build_terminal_argv("kitty", cmd, script, argv));
    CHECK(strcmp(argv[0], "kitty") == 0 && strcmp(argv[1], "--") == 0 && strcmp(argv[2], "bash") == 0);

    CHECK(tr_update_build_terminal_argv("wezterm", cmd, script, argv));
    CHECK(strcmp(argv[0], "wezterm") == 0 && strcmp(argv[1], "start") == 0 && strcmp(argv[2], "--") == 0);

    CHECK(tr_update_build_terminal_argv("xfce4-terminal", cmd, script, argv));
    CHECK(strcmp(argv[0], "xfce4-terminal") == 0 && strcmp(argv[1], "-x") == 0);

    CHECK(!tr_update_build_terminal_argv("unknown-term", cmd, script, argv));
    CHECK(!tr_update_build_terminal_argv(NULL, cmd, script, argv));
}

static void write_exec_script(const char *path, const char *body) {
    FILE *f = fopen(path, "w");
    CHECK(f != NULL);
    CHECK(fputs(body, f) >= 0);
    CHECK(fclose(f) == 0);
    CHECK(chmod(path, 0755) == 0);
}

static void test_terminal_launch_fallthrough(void) {
    char tmpdir[] = "/tmp/tr-update-term-XXXXXX";
    CHECK(mkdtemp(tmpdir) != NULL);

    char xdg_path[256];
    char ghostty_path[256];
    char foot_path[256];
    char marker_path[256];
    snprintf(xdg_path, sizeof(xdg_path), "%s/xdg-terminal-exec", tmpdir);
    snprintf(ghostty_path, sizeof(ghostty_path), "%s/ghostty", tmpdir);
    snprintf(foot_path, sizeof(foot_path), "%s/foot", tmpdir);
    snprintf(marker_path, sizeof(marker_path), "%s/launched", tmpdir);

    /* Fake xdg-terminal-exec and ghostty that immediately exit 1 */
    write_exec_script(xdg_path, "#!/bin/sh\nexit 1\n");
    write_exec_script(ghostty_path, "#!/bin/sh\nexit 1\n");

    const char *orig_path = getenv("PATH");
    char *saved_path = orig_path ? strdup(orig_path) : NULL;
    CHECK(setenv("PATH", tmpdir, 1) == 0);

    /* With only failing xdg-terminal-exec and ghostty in PATH, returns false so wl-copy fallback runs */
    CHECK(!tr_update_launch_terminal("2.2.0", NULL));

    /* Adding a working fallback terminal lets launch fall through and succeed */
    char foot_script[384];
    snprintf(foot_script, sizeof(foot_script), "#!/bin/sh\n: > '%s'\nexit 0\n", marker_path);
    write_exec_script(foot_path, foot_script);
    CHECK(tr_update_launch_terminal("2.2.0", NULL));
    bool launched = false;
    for (int i = 0; i < 100; ++i) {
        if (access(marker_path, F_OK) == 0) {
            launched = true;
            break;
        }
        struct timespec nap = { 0, 10 * 1000 * 1000 };
        nanosleep(&nap, NULL);
    }
    CHECK(launched);

    if (saved_path) {
        CHECK(setenv("PATH", saved_path, 1) == 0);
        free(saved_path);
    } else {
        unsetenv("PATH");
    }
    (void)unlink(marker_path);
    (void)unlink(foot_path);
    (void)unlink(ghostty_path);
    (void)unlink(xdg_path);
    (void)rmdir(tmpdir);
}

static void test_panel_footer_update_layout(void) {
    tr_panel_state_t idle_st;
    memset(&idle_st, 0, sizeof(idle_st));
    idle_st.share_tab = TR_TAB_DIRECT;
    idle_st.direct_enabled = true;

    tr_panel_state_t upd_st = idle_st;
    upd_st.update_available = true;
    snprintf(upd_st.update_latest, sizeof(upd_st.update_latest), "2.2.0");

    tr_layout_t l_idle, l_upd;
    tr_panel_compute_layout(TR_PANEL_MIN_W, TR_PANEL_MIN_H, &idle_st, &l_idle);
    tr_panel_compute_layout(TR_PANEL_MIN_W, TR_PANEL_MIN_H, &upd_st, &l_upd);

    /* Top cards stay 100% identical to idle (zero layout shift) */
    CHECK(l_upd.share_title_y == l_idle.share_title_y);
    CHECK(l_upd.share_card.y == l_idle.share_card.y);
    CHECK(l_upd.share_card.h == l_idle.share_card.h);
    CHECK(l_upd.peers_card.y == l_idle.peers_card.y);
    CHECK(l_upd.peers_card.h == l_idle.peers_card.h);

    /* Footer update pill fits with generous breathing room before Launch at Login at min width */
    CHECK(l_upd.footer_version.x + l_upd.footer_version.w + 24.0 < l_upd.launch_login_hit.x);

    /* Hit test dispatches TR_HIT_FOOTER_UPDATE when available, TR_HIT_FOOTER_VERSION when idle */
    double hx = l_upd.footer_version.x + 12.0;
    double hy = l_upd.footer_version.y + 12.0;
    CHECK(tr_panel_hit_test(&l_upd, &upd_st, 0.0, hx, hy).kind == TR_HIT_FOOTER_UPDATE);
    CHECK(tr_panel_hit_test(&l_idle, &idle_st, 0.0, hx, hy).kind == TR_HIT_FOOTER_VERSION);
}

int main(void) {
    test_semver_comparisons();
    test_manifest_parsing();
    test_command_formatting();
    test_terminal_argv_builder();
    test_terminal_launch_fallthrough();
    test_fetch_cancellation();
    test_panel_footer_update_layout();
    printf("[test_update_check] PASS (%d checks)\n", g_checks);
    return 0;
}
