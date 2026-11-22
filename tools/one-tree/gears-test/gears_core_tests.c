/* SPDX-License-Identifier: MIT
 *
 * Host test of the gears test program's portable core (gears_core.c, with
 * ../offscreen-test/otest_core.c linked): one block per logic row of
 * FAILURE-MODES.md marked "host". Rows marked "source" are checks on the text
 * of main.c, window.c and gears_core.c by run-host-tests.sh; rows marked
 * "build" are build.sh's. Written before the code.
 *
 *   gears_core_tests <path of umd/vendor/triton/tritonBlitShaders.h>
 */
#include <math.h> /* the test's own reference only; the core has none */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gears_core.h"

static unsigned g_checks, g_failed;

static void
check(int cond, int row, const char *what)
{
    g_checks++;
    if (!cond) {
        g_failed++;
        printf("FAIL row %d: %s\n", row, what);
    }
}

static int
streq(const char *a, const char *b)
{
    return a != NULL && b != NULL && strcmp(a, b) == 0;
}

/* ------------------------------------------------------------ rows 2, 18: arguments and mode */

static int
parse(const char *const *v, int n, struct gears_args *a, const char **why)
{
    return gears_parse_args(n, (char *const *)v, a, why);
}

static void
rows2_18_args(void)
{
    struct gears_args a;
    const char *why;

    {
        const char *v[] = {"aurora-gears-test.exe"};
        check(parse(v, 1, &a, &why) == 0 && a.mode == GEARS_MODE_WINDOW && why == NULL, 18,
              "no argument at all: mode 2");
    }
    {
        const char *v[] = {"x.exe", "--out", "C:\\r\\run1"};
        check(parse(v, 3, &a, &why) == 0 && a.mode == GEARS_MODE_OFFSCREEN && a.out_index == 2 &&
                  streq(a.out, "C:\\r\\run1") && a.frames == GEARS_FRAMES_DEFAULT &&
                  a.timeout_ms == OTEST_TIMEOUT_DEFAULT_MS && why == NULL,
              2, "--out alone: mode 1 with the defaults (96 frames, 60000 ms)");
    }
    {
        const char *v[] = {"x.exe", "--frames", "9", "--out", "o", "--timeout-ms", "600000"};
        check(parse(v, 7, &a, &why) == 0 && a.frames == 9 && a.timeout_ms == 600000 && a.out_index == 4, 2,
              "every option, any order, at the bounds");
    }
    {
        const char *v[] = {"x.exe", "--out", "o", "--frames", "1000"};
        check(parse(v, 5, &a, &why) == 0 && a.frames == 1000, 2, "--frames 1000 is the top");
    }
    static const char *const bad_frames[] = {"8", "1001", "0", "09", "+10", "-10", "1e2", "", "10 ", "4294967305",
                                             "12a"};
    for (size_t i = 0; i < sizeof bad_frames / sizeof bad_frames[0]; i++) {
        const char *v[] = {"x.exe", "--out", "o", "--frames", bad_frames[i]};
        int rc = parse(v, 5, &a, &why);
        char what[96];
        snprintf(what, sizeof what, "--frames '%s' refused, --out kept, default frames", bad_frames[i]);
        check(rc != 0 && why != NULL && a.out_index == 2 && a.frames == GEARS_FRAMES_DEFAULT &&
                  a.mode == GEARS_MODE_OFFSCREEN,
              2, what);
    }
    static const char *const bad_ms[] = {"999", "600001", "0", "01000", "+1000", "1000.0", ""};
    for (size_t i = 0; i < sizeof bad_ms / sizeof bad_ms[0]; i++) {
        const char *v[] = {"x.exe", "--out", "o", "--timeout-ms", bad_ms[i]};
        char what[96];
        snprintf(what, sizeof what, "--timeout-ms '%s' refused, the default kept", bad_ms[i]);
        check(parse(v, 5, &a, &why) != 0 && why != NULL && a.timeout_ms == OTEST_TIMEOUT_DEFAULT_MS, 2, what);
    }
    {
        const char *v[] = {"x.exe", "--frames", "20"};
        check(parse(v, 3, &a, &why) != 0 && a.out_index == 0 && why != NULL && a.mode == GEARS_MODE_OFFSCREEN, 2,
              "an argument without --out: mode 1, refused (--out is mandatory)");
    }
    {
        const char *v[] = {"x.exe", "--out", "a", "--out", "b"};
        check(parse(v, 5, &a, &why) != 0 && a.out_index == 0 && a.out == NULL, 2,
              "--out twice: refused, no result path");
    }
    {
        const char *v[] = {"x.exe", "--out"};
        check(parse(v, 2, &a, &why) != 0 && a.out_index == 0, 2, "--out without a value");
    }
    {
        const char *v[] = {"x.exe", "--out", "--frames", "20"};
        check(parse(v, 4, &a, &why) != 0 && a.out_index == 0, 2, "--out followed by an option");
    }
    {
        const char *v[] = {"x.exe", "--out", ""};
        check(parse(v, 3, &a, &why) != 0 && a.out_index == 0, 2, "--out empty");
    }
    {
        static char longv[GEARS_OUT_MAX + 2];
        memset(longv, 'a', GEARS_OUT_MAX + 1);
        longv[GEARS_OUT_MAX + 1] = '\0';
        const char *v[] = {"x.exe", "--out", longv};
        check(parse(v, 3, &a, &why) != 0 && a.out_index == 0, 2, "--out of 1025 bytes refused");
        longv[GEARS_OUT_MAX] = '\0';
        check(parse(v, 3, &a, &why) == 0 && a.out_index == 2, 2, "--out of 1024 bytes accepted");
    }
    {
        const char *v[] = {"x.exe", "--out", "o", "--frames", "20", "--frames", "30"};
        check(parse(v, 7, &a, &why) != 0 && a.out_index == 2, 2, "--frames twice refused, --out kept");
    }
    {
        const char *v[] = {"x.exe", "--out", "o", "--window"};
        check(parse(v, 4, &a, &why) != 0 && a.out_index == 2 && a.mode == GEARS_MODE_OFFSCREEN, 18,
              "no flag reaches mode 2: --window is an unknown argument");
    }
    {
        const char *v[] = {"x.exe", "--out", "o", "--frames", "20", "--timeout-ms", "5000", "x"};
        check(parse(v, 8, &a, &why) != 0 && why != NULL, 2, "more than 7 argv entries refused");
    }
    {
        const char *v[] = {"x.exe", "--OUT", "o"};
        check(parse(v, 3, &a, &why) != 0 && a.out_index == 0, 2, "option names are exact (--OUT unknown)");
    }
    {
        check(gears_parse_args(0, NULL, &a, &why) != 0 && why != NULL && a.mode != GEARS_MODE_WINDOW, 18,
              "argc 0 (no image name) is not mode 2");
    }
}

/* ------------------------------------------------------------ row 42: phases and shared outcomes */

static void
row42_phases(void)
{
    static const char *const want[GEARS_PHASE_COUNT] = {
        "args", "output", "image-name", "environment", "load", "shaders", "adapter", "create-device", "identity",
        "resources", "draw", "flush", "wait", "judge", "image", "result", "window-check", "window", "present"};

    for (int p = 0; p < GEARS_PHASE_COUNT; p++) {
        char what[64];
        snprintf(what, sizeof what, "phase %d is %s", p, want[p]);
        check(streq(gears_phase_name(p), want[p]), 42, what);
    }
    check(streq(gears_phase_name(-1), "unknown") && streq(gears_phase_name(GEARS_PHASE_COUNT), "unknown"), 42,
          "outside the list: unknown");
    /* the shared table: the program's words and codes are the off-screen test's */
    check(streq(otest_outcome_word(OTEST_READBACK_DIFFERS), "readback-differs") &&
              otest_outcome_code(OTEST_NO_COMPLETION) == 23,
          42, "outcomes come from otest_core.c");
}

/* ------------------------------------------------------------ row 18: mode 2's refusal */

static void
good_facts(struct gears_window_facts *f)
{
    memset(f, 0, sizeof *f);
    f->argc = 1;
    f->session_known = 1;
    f->session = 1;
    f->console_window = 1;
    f->stdin_console = f->stdout_console = f->stderr_console = 1;
    f->station_known = 1;
    strcpy(f->station, "WinSta0");
    f->station_visible = 1;
    f->desktop_known = 1;
    strcpy(f->desktop, "Default");
}

static void
row18_window_refusal(void)
{
    struct gears_window_facts f;

    good_facts(&f);
    check(gears_window_refusal(&f) == NULL, 18, "a double-click in an interactive session: go");
    good_facts(&f);
    f.session = 3;
    strcpy(f.station, "winsta0");
    strcpy(f.desktop, "DEFAULT");
    check(gears_window_refusal(&f) == NULL, 18, "another user session, names case-folded: go");

    static const struct {
        const char *reason;
    } reasons[] = {{"arguments"}, {"session-unknown"}, {"session-0"}, {"no-console-window"}, {"stdin-redirected"},
                   {"stdout-redirected"}, {"stderr-redirected"}, {"window-station-unknown"},
                   {"window-station-not-winsta0"}, {"window-station-invisible"}, {"desktop-unknown"},
                   {"desktop-not-default"}};
    for (size_t i = 0; i < sizeof reasons / sizeof reasons[0]; i++) {
        good_facts(&f);
        switch (i) {
        case 0: f.argc = 2; break;
        case 1: f.session_known = 0; break;
        case 2: f.session = 0; break;
        case 3: f.console_window = 0; break;
        case 4: f.stdin_console = 0; break;
        case 5: f.stdout_console = 0; break;
        case 6: f.stderr_console = 0; break;
        case 7: f.station_known = 0; break;
        case 8: strcpy(f.station, "Service-0x0-3e7$"); break;
        case 9: f.station_visible = 0; break;
        case 10: f.desktop_known = 0; break;
        case 11: strcpy(f.desktop, "Winlogon"); break;
        }
        char what[96];
        snprintf(what, sizeof what, "refused: %s", reasons[i].reason);
        check(streq(gears_window_refusal(&f), reasons[i].reason), 18, what);
    }
    /* the guest agent's own start: session 0, CreateNoWindow, redirected output */
    good_facts(&f);
    f.session = 0;
    f.console_window = 0;
    f.stdout_console = 0;
    check(streq(gears_window_refusal(&f), "session-0"), 18, "the agent's start is refused at the first fact");
    good_facts(&f);
    strcpy(f.station, "WinSta0x");
    check(streq(gears_window_refusal(&f), "window-station-not-winsta0"), 18, "WinSta0 is matched whole");
    good_facts(&f);
    strcpy(f.desktop, "Default2");
    check(streq(gears_window_refusal(&f), "desktop-not-default"), 18, "Default is matched whole");
    good_facts(&f);
    f.argc = 0;
    check(streq(gears_window_refusal(&f), "arguments"), 18, "argc 0 is refused too");
}

/* ------------------------------------------------------------ row 31: the core's own math */

static void
row31_math(void)
{
    double worst_sin = 0, worst_cos = 0, worst_atan = 0, worst_sqrt = 0;

    for (int i = -20000; i <= 20000; i++) {
        double x = i * 0.00173 * GEARS_PI;
        double e1 = fabs(gm_sin(x) - sin(x)), e2 = fabs(gm_cos(x) - cos(x));
        if (e1 > worst_sin) worst_sin = e1;
        if (e2 > worst_cos) worst_cos = e2;
    }
    for (int i = -300; i <= 300; i++)
        for (int j = -300; j <= 300; j += 7) {
            double y = i * 0.37, x = j * 0.29;
            if (x == 0 && y == 0)
                continue;
            double e = fabs(gm_atan2(y, x) - atan2(y, x));
            if (e > worst_atan) worst_atan = e;
        }
    for (int i = 0; i <= 100000; i++) {
        double x = i * 0.01337;
        double e = fabs(gm_sqrt(x) - sqrt(x)) / (sqrt(x) > 1 ? sqrt(x) : 1);
        if (e > worst_sqrt) worst_sqrt = e;
    }
    check(worst_sin < 1e-12, 31, "gm_sin within 1e-12 of libm over +-110 rad");
    check(worst_cos < 1e-12, 31, "gm_cos within 1e-12 of libm over +-110 rad");
    check(worst_atan < 1e-12, 31, "gm_atan2 within 1e-12 of libm in all four quadrants");
    check(worst_sqrt < 1e-14, 31, "gm_sqrt within 1e-14 (relative) of libm");
    check(gm_atan2(0, -1) > 3.14159 && gm_atan2(-0.0, 1) == 0 && fabs(gm_atan2(1, 0) - GEARS_PI / 2) < 1e-15 &&
              fabs(gm_atan2(-1, 0) + GEARS_PI / 2) < 1e-15,
          31, "gm_atan2 on the axes");
    check(gm_sqrt(0) == 0 && gm_sqrt(1) == 1 && gm_sqrt(4) == 2, 31, "gm_sqrt exact squares");
}

/* ------------------------------------------------------------ main */

int
main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    rows2_18_args();
    row42_phases();
    row18_window_refusal();
    row31_math();
    printf("gears core: %u checks, %u failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
