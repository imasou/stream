// stream — entry point.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "compositor.h"
#include "log.h"

#include <signal.h>
#include <stdlib.h>
#include <string.h>

#define STREAM_VERSION "0.1.0"

bool g_verbose = false;

static struct compositor g_comp;

static void on_signal(int sig)
{
    (void)sig;
    g_comp.running = false;
}

static void usage(void)
{
    fputs("usage: stream [options]\n"
          "  --backend=vulkan|xrender  renderer (default: vulkan, falls back to xrender)\n"
          "  --no-vsync                present immediately: lowest latency, may tear\n"
          "  --no-unredirect           always composite, even fullscreen windows\n"
          "  --hold-ms=N               max ms to hold a frame for a WM transaction (default 50)\n"
          "  --background=RRGGBB       colour when no wallpaper is set (default 202020)\n"
          "  -v, --verbose             debug logging\n"
          "  --version                 print version\n"
          "  -h, --help                this help\n",
          stderr);
}

static bool starts_with(const char *s, const char *prefix, const char **rest)
{
    size_t n = strlen(prefix);
    if (strncmp(s, prefix, n) != 0)
        return false;
    *rest = s + n;
    return true;
}

static bool parse_hold_ms(const char *s, int *out)
{
    char *end;
    long n = strtol(s, &end, 10);
    if (end == s || *end || n < 0 || n > 10000)
        return false;
    *out = (int)n;
    return true;
}

static bool parse_colour(const char *s, uint32_t *out)
{
    if (strlen(s) != 6 || strspn(s, "0123456789abcdefABCDEF") != 6)
        return false;
    *out = (uint32_t)strtoul(s, NULL, 16);
    return true;
}

int main(int argc, char **argv)
{
    struct options *opts = &g_comp.opts;
    *opts = (struct options){
        .backend = BACKEND_VULKAN,
        .unredirect_fullscreen = true,
        .vsync = true,
        .hold_ms = 50,
        .background = 0x202020,
    };
    const char *env = getenv("STREAM_BACKEND");
    if (env && strcmp(env, "xrender") == 0)
        opts->backend = BACKEND_XRENDER;

    for (int i = 1; i < argc; ++i) {
        const char *a = argv[i], *v = NULL;
        if (starts_with(a, "--backend=", &v)) {
            if (strcmp(v, "vulkan") == 0)
                opts->backend = BACKEND_VULKAN;
            else if (strcmp(v, "xrender") == 0)
                opts->backend = BACKEND_XRENDER;
            else {
                usage();
                return 2;
            }
        } else if (strcmp(a, "--no-vsync") == 0) {
            opts->vsync = false;
        } else if (strcmp(a, "--vsync") == 0) {
            opts->vsync = true;
        } else if (strcmp(a, "--no-unredirect") == 0) {
            opts->unredirect_fullscreen = false;
        } else if (starts_with(a, "--hold-ms=", &v)) {
            if (!parse_hold_ms(v, &opts->hold_ms)) {
                usage();
                return 2;
            }
        } else if (starts_with(a, "--background=", &v)) {
            if (!parse_colour(v, &opts->background)) {
                usage();
                return 2;
            }
        } else if (strcmp(a, "-v") == 0 || strcmp(a, "--verbose") == 0) {
            g_verbose = true;
        } else if (strcmp(a, "--version") == 0) {
            puts("stream " STREAM_VERSION);
            return 0;
        } else if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
            usage();
            return 0;
        } else {
            usage();
            return 2;
        }
    }

    g_comp.argc = argc;
    g_comp.argv = calloc((size_t)argc + 2, sizeof *g_comp.argv);
    if (!g_comp.argv)
        return 1;
    memcpy(g_comp.argv, argv, (size_t)argc * sizeof *argv);

    struct sigaction sa = {0};
    sa.sa_handler = on_signal;              // no SA_RESTART: poll() must return EINTR
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);

    bool ok = compositor_init(&g_comp);
    if (ok)
        compositor_run(&g_comp);
    compositor_finish(&g_comp);
    return ok && !g_comp.lost ? 0 : 1;
}
