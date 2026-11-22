/* SPDX-License-Identifier: MIT
 *
 * gears_core.c -- the portable core of aurora-gears-test.exe. See
 * gears_core.h. STUBS: every function decides nothing yet, so the host test
 * (written before the code) runs and fails.
 */
#include "gears_core.h"

#include <string.h>

const char gears_sem_position[] = "POSITION";
const char gears_sem_normal[] = "NORMAL";
const char gears_result_name[] = "result.txt";
const char gears_last_image_name[] = "last-frame.bmp";
const char gears_bad_image_name[] = "first-bad-frame.bmp";

/* ------------------------------------------------------------ ASCII helpers */

static unsigned char
fold(unsigned char c)
{
    return c >= 'A' && c <= 'Z' ? (unsigned char)(c + ('a' - 'A')) : c;
}

/* Whole-string equality, ASCII letters without case. */
static int
ieq(const char *a, const char *b)
{
    size_t i = 0;

    for (; a[i] != '\0' && b[i] != '\0'; i++)
        if (fold((unsigned char)a[i]) != fold((unsigned char)b[i]))
            return 0;
    return a[i] == b[i];
}

/* ------------------------------------------------------------ arguments */

/* Decimal digits, no sign, no leading zero, at most 6 digits, lo..hi. */
static int
parse_dec(const char *s, uint32_t lo, uint32_t hi, uint32_t *out)
{
    uint32_t v = 0;
    size_t n = 0;

    if (s == NULL || s[0] < '1' || s[0] > '9')
        return 0;
    for (; s[n] != '\0'; n++) {
        if (s[n] < '0' || s[n] > '9' || n >= 6)
            return 0;
        v = v * 10u + (uint32_t)(s[n] - '0');
    }
    if (v < lo || v > hi)
        return 0;
    *out = v;
    return 1;
}

static int
is_option(const char *s)
{
    return s != NULL && s[0] == '-' && s[1] == '-';
}

int
gears_parse_args(int argc, char *const argv[], struct gears_args *a, const char **why)
{
    const char *first = NULL;
    int out_seen = 0, out_dup = 0, frames_seen = 0, timeout_seen = 0;

    a->mode = GEARS_MODE_OFFSCREEN;
    a->out_index = 0;
    a->out = NULL;
    a->timeout_ms = OTEST_TIMEOUT_DEFAULT_MS;
    a->frames = GEARS_FRAMES_DEFAULT;
    *why = NULL;
    if (argc < 1 || argv == NULL) {
        *why = "no arguments";
        return 1;
    }
    if (argc == 1) { /* a double-click: mode 2 (window.c refuses it in the agent's conditions) */
        a->mode = GEARS_MODE_WINDOW;
        return 0;
    }
    if (argc > GEARS_ARGC_MAX) {
        *why = "too many arguments";
        return 1;
    }
    for (int i = 1; i < argc; i++) {
        const char *k = argv[i];
        const char *v = i + 1 < argc ? argv[i + 1] : NULL;

        if (k != NULL && strcmp(k, "--out") == 0) {
            if (v == NULL || is_option(v)) {
                if (!first) first = "--out needs a value";
                continue;
            }
            i++;
            if (out_seen) {
                out_dup = 1;
                if (!first) first = "--out given twice";
                continue;
            }
            out_seen = 1;
            if (v[0] == '\0') {
                if (!first) first = "--out is empty";
            } else if (strlen(v) > GEARS_OUT_MAX) {
                if (!first) first = "--out is longer than 1024 bytes";
            } else {
                a->out_index = i;
                a->out = v;
            }
        } else if (k != NULL && strcmp(k, "--frames") == 0) {
            if (v == NULL || is_option(v)) {
                if (!first) first = "--frames needs a value";
                continue;
            }
            i++;
            if (frames_seen) {
                if (!first) first = "--frames given twice";
                continue;
            }
            frames_seen = 1;
            if (!parse_dec(v, GEARS_FRAMES_MIN, GEARS_FRAMES_MAX, &a->frames)) {
                a->frames = GEARS_FRAMES_DEFAULT;
                if (!first) first = "--frames must be 9..1000 (decimal, no leading zero)";
            }
        } else if (k != NULL && strcmp(k, "--timeout-ms") == 0) {
            if (v == NULL || is_option(v)) {
                if (!first) first = "--timeout-ms needs a value";
                continue;
            }
            i++;
            if (timeout_seen) {
                if (!first) first = "--timeout-ms given twice";
                continue;
            }
            timeout_seen = 1;
            if (!parse_dec(v, OTEST_TIMEOUT_MIN_MS, OTEST_TIMEOUT_MAX_MS, &a->timeout_ms)) {
                a->timeout_ms = OTEST_TIMEOUT_DEFAULT_MS;
                if (!first) first = "--timeout-ms must be 1000..600000 (decimal, no leading zero)";
            }
        } else {
            if (!first) first = "unknown argument";
        }
    }
    if (out_dup) {
        a->out_index = 0;
        a->out = NULL;
    }
    if (!first && a->out == NULL)
        first = "--out <folder> is mandatory";
    *why = first;
    return first != NULL;
}

/* ------------------------------------------------------------ phases */

static const char *const k_phase[GEARS_PHASE_COUNT] = {
    [GEARS_PHASE_ARGS] = "args",
    [GEARS_PHASE_OUTPUT] = "output",
    [GEARS_PHASE_IMAGE_NAME] = "image-name",
    [GEARS_PHASE_ENV] = "environment",
    [GEARS_PHASE_LOAD] = "load",
    [GEARS_PHASE_SHADERS] = "shaders",
    [GEARS_PHASE_ADAPTER] = "adapter",
    [GEARS_PHASE_DEVICE] = "create-device",
    [GEARS_PHASE_IDENTITY] = "identity",
    [GEARS_PHASE_RESOURCES] = "resources",
    [GEARS_PHASE_DRAW] = "draw",
    [GEARS_PHASE_FLUSH] = "flush",
    [GEARS_PHASE_WAIT] = "wait",
    [GEARS_PHASE_JUDGE] = "judge",
    [GEARS_PHASE_IMAGE] = "image",
    [GEARS_PHASE_RESULT] = "result",
    [GEARS_PHASE_WINDOW_CHECK] = "window-check",
    [GEARS_PHASE_WINDOW] = "window",
    [GEARS_PHASE_PRESENT] = "present",
};

const char *
gears_phase_name(int phase)
{
    if (phase < 0 || phase >= GEARS_PHASE_COUNT || k_phase[phase] == NULL)
        return "unknown";
    return k_phase[phase];
}

/* ------------------------------------------------------------ mode 2's refusal */

const char *
gears_window_refusal(const struct gears_window_facts *f)
{
    if (f == NULL || f->argc != 1)
        return "arguments";
    if (!f->session_known)
        return "session-unknown";
    if (f->session == 0)
        return "session-0";
    if (!f->console_window)
        return "no-console-window";
    if (!f->stdin_console)
        return "stdin-redirected";
    if (!f->stdout_console)
        return "stdout-redirected";
    if (!f->stderr_console)
        return "stderr-redirected";
    if (!f->station_known || memchr(f->station, '\0', sizeof f->station) == NULL)
        return "window-station-unknown";
    if (!ieq(f->station, "WinSta0"))
        return "window-station-not-winsta0";
    if (!f->station_visible)
        return "window-station-invisible";
    if (!f->desktop_known || memchr(f->desktop, '\0', sizeof f->desktop) == NULL)
        return "desktop-unknown";
    if (!ieq(f->desktop, "Default"))
        return "desktop-not-default";
    return NULL;
}

/* ------------------------------------------------------------ math (no math.h) */

static uint64_t
dbits(double x)
{
    uint64_t b;

    memcpy(&b, &x, sizeof b);
    return b;
}

static double
bitsd(uint64_t b)
{
    double x;

    memcpy(&x, &b, sizeof x);
    return x;
}

double
gm_sqrt(double x)
{
    uint64_t b;
    int e, scaled = 0;
    double y;

    if (!(x > 0))
        return 0; /* 0, negative or NaN: 0 (callers pass x >= 0) */
    if (x < 1e-300) {
        x *= 0x1p600; /* away from the subnormals */
        scaled = 1;
    }
    b = dbits(x);
    e = (int)((b >> 52) & 0x7ffu) - 1023;
    /* first guess 2^(e/2), within a factor of 2 of the root */
    y = bitsd((uint64_t)(e / 2 + 1023) << 52);
    for (int i = 0; i < 8; i++)
        y = 0.5 * (y + x / y);
    /* settle the last bit: the y (or a neighbour) with the smallest |y*y - x| */
    for (int i = 0; i < 2; i++) {
        double up = bitsd(dbits(y) + 1u), dn = bitsd(dbits(y) - 1u);
        double ey = y * y - x, eu = up * up - x, ed = dn * dn - x;
        if (ey < 0) ey = -ey;
        if (eu < 0) eu = -eu;
        if (ed < 0) ed = -ed;
        if (eu < ey)
            y = up;
        else if (ed < ey)
            y = dn;
    }
    return scaled ? y * 0x1p-300 : y;
}

/* pi/2 in two parts (the first with its low bits clear) for the reduction */
#define GM_PIO2_HI 1.57079632673412561417e+00
#define GM_PIO2_LO 6.07710050650619224932e-11
#define GM_2_PI 0.63661977236758134308

/* sin and cos of r, |r| <= pi/4, by their Taylor series to r^17 and r^18 */
static double
sin_kernel(double r)
{
    double z = r * r, p = 1.0 / 355687428096000.0; /* 1/17! */

    p = p * z - 1.0 / 1307674368000.0; /* 1/15! */
    p = p * z + 1.0 / 6227020800.0;
    p = p * z - 1.0 / 39916800.0;
    p = p * z + 1.0 / 362880.0;
    p = p * z - 1.0 / 5040.0;
    p = p * z + 1.0 / 120.0;
    p = p * z - 1.0 / 6.0;
    return r + r * z * p;
}

static double
cos_kernel(double r)
{
    double z = r * r, p = 1.0 / 6402373705728000.0; /* 1/18! */

    p = p * z - 1.0 / 20922789888000.0; /* 1/16! */
    p = p * z + 1.0 / 87178291200.0;
    p = p * z - 1.0 / 479001600.0;
    p = p * z + 1.0 / 3628800.0;
    p = p * z - 1.0 / 40320.0;
    p = p * z + 1.0 / 720.0;
    p = p * z - 1.0 / 24.0;
    p = p * z + 0.5;
    return 1.0 - z * p;
}

/* x = k * pi/2 + r, |r| <= pi/4 (|x| < 1e6) */
static long
reduce(double x, double *r)
{
    double t = x * GM_2_PI;
    long k = (long)(t + (t >= 0 ? 0.5 : -0.5));

    *r = (x - (double)k * GM_PIO2_HI) - (double)k * GM_PIO2_LO;
    return k;
}

double
gm_sin(double x)
{
    double r;
    long k = reduce(x, &r);

    switch (k & 3) {
    case 0: return sin_kernel(r);
    case 1: return cos_kernel(r);
    case 2: return -sin_kernel(r);
    default: return -cos_kernel(r);
    }
}

double
gm_cos(double x)
{
    double r;
    long k = reduce(x, &r);

    switch (k & 3) {
    case 0: return cos_kernel(r);
    case 1: return -sin_kernel(r);
    case 2: return -cos_kernel(r);
    default: return sin_kernel(r);
    }
}

#define GM_SQRT3 1.73205080756887729353
#define GM_PI_6 0.52359877559829887308
#define GM_TAN_PI_12 0.26794919243112270647

/* atan(t), 0 <= t <= 1 */
static double
atan01(double t)
{
    double base = 0, u = t, z, p;

    if (t > GM_TAN_PI_12) { /* atan t = pi/6 + atan((t sqrt3 - 1) / (t + sqrt3)) */
        base = GM_PI_6;
        u = (t * GM_SQRT3 - 1.0) / (t + GM_SQRT3);
    }
    /* |u| <= tan(pi/12): u - u^3/3 + u^5/5 - ... to u^33, by Horner in u^2 */
    z = u * u;
    p = 0;
    for (int n = 33; n >= 1; n -= 2) {
        double term = 1.0 / n;
        if (((n - 1) / 2) % 2)
            term = -term;
        p = term + z * p;
    }
    return base + u * p;
}

double
gm_atan2(double y, double x)
{
    double ay = y < 0 ? -y : y, ax = x < 0 ? -x : x, a;

    int y_negative = (int)(dbits(y) >> 63), x_negative = (int)(dbits(x) >> 63);

    if (ax == 0 && ay == 0) /* atan2(+-0, +0) = +-0; atan2(+-0, -0) = +-pi */
        return x_negative ? (y_negative ? -GEARS_PI : GEARS_PI) : y;
    if (ay <= ax)
        a = atan01(ay / ax);
    else
        a = GEARS_PI / 2 - atan01(ax / ay);
    if (x_negative)
        a = GEARS_PI - a;
    return y_negative ? -a : a;
}

void gears_scene_init(struct gears_scene *s, int mode, uint32_t w, uint32_t h)
{ memset(s, 0, sizeof *s); s->mode = mode; s->w = w; s->h = h; }
double gears_driver_angle(uint32_t frame) { (void)frame; return 0; }
double gears_gear_angle(const struct gears_scene *s, int gear, double driver) { (void)s; (void)gear; (void)driver; return 0; }
void gears_constants(const struct gears_scene *s, int gear, double driver, float cb[GEARS_CB_FLOATS])
{ (void)s; (void)gear; (void)driver; memset(cb, 0, GEARS_CB_FLOATS * sizeof cb[0]); }
uint32_t gears_mesh_vertices(const struct gears_scene *s, int gear) { (void)s; (void)gear; return 0; }
uint32_t gears_mesh(const struct gears_scene *s, int gear, float *out, uint32_t cap)
{ (void)s; (void)gear; (void)out; (void)cap; return 0; }
int gears_inside(const struct gears_scene *s, int gear, double driver, double x, double y)
{ (void)s; (void)gear; (void)driver; (void)x; (void)y; return 0; }
void gears_pixel_centre(const struct gears_scene *s, uint32_t px, uint32_t py, double *x, double *y)
{ (void)s; (void)px; (void)py; *x = 0; *y = 0; }
int gears_expected_class(const struct gears_scene *s, double driver, uint32_t px, uint32_t py)
{ (void)s; (void)driver; (void)px; (void)py; return GC_BG; }
int gears_class_of(const struct gears_scene *s, const uint8_t rgba[4]) { (void)s; (void)rgba; return GC_BG; }
const char *gears_check_name(int check) { (void)check; return NULL; }
enum gears_judge_status gears_judge_frame(const struct gears_scene *s, uint32_t frame, const uint8_t *data,
                                          uint32_t pitch, struct gears_verdict *v)
{ (void)s; (void)frame; (void)data; (void)pitch; memset(v, 0, sizeof *v); return GEARS_JUDGED; }
uint32_t gears_frame_differ(const struct gears_scene *s, const uint8_t *a, uint32_t pa, const uint8_t *b, uint32_t pb)
{ (void)s; (void)a; (void)pa; (void)b; (void)pb; return 0; }
uint32_t gears_expected_differ(const struct gears_scene *s, uint32_t f1, uint32_t f2) { (void)s; (void)f1; (void)f2; return 0; }
uint32_t gears_still_floor(const struct gears_scene *s, uint32_t f) { (void)s; (void)f; return 0; }
uint32_t gears_crc32_bytes(const uint8_t *p, size_t n) { (void)p; (void)n; return 0; }
uint32_t gears_crc32(const uint8_t *data, uint32_t w, uint32_t h, uint32_t pitch)
{ (void)data; (void)w; (void)h; (void)pitch; return 0; }
size_t gears_bmp_size(uint32_t w, uint32_t h) { (void)w; (void)h; return 0; }
size_t gears_bmp_encode(const uint8_t *rgba, uint32_t w, uint32_t h, uint32_t pitch, uint8_t *out, size_t cap)
{ (void)rgba; (void)w; (void)h; (void)pitch; (void)out; (void)cap; return 0; }
void gears_dxbc_hash(const uint8_t *c, size_t len, uint8_t out[16]) { (void)c; (void)len; memset(out, 0, 16); }
size_t gears_dxbc_vs(uint8_t *out, size_t cap) { (void)out; (void)cap; return 0; }
size_t gears_dxbc_ps(uint8_t *out, size_t cap) { (void)out; (void)cap; return 0; }
const char *gears_dxbc_check(const uint8_t *b, size_t n, uint32_t t) { (void)b; (void)n; (void)t; return NULL; }
int gears_dxbc_tail_checked(size_t n) { (void)n; return 0; }
uint32_t gears_tok_op(uint32_t opcode, uint32_t length, uint32_t bits) { (void)opcode; (void)length; (void)bits; return 0; }
uint32_t gears_tok_mask(uint32_t type, uint32_t mask, uint32_t dims) { (void)type; (void)mask; (void)dims; return 0; }
uint32_t gears_tok_swz(uint32_t type, uint32_t swz, uint32_t dims) { (void)type; (void)swz; (void)dims; return 0; }
uint32_t gears_tok_sel(uint32_t type, uint32_t comp, uint32_t dims) { (void)type; (void)comp; (void)dims; return 0; }
uint32_t gears_tok_imm(uint32_t ncomp) { (void)ncomp; return 0; }
void gears_result_init(struct gears_result *r, enum otest_outcome o, int phase)
{ memset(r, 0, sizeof *r); r->outcome = o; r->phase = phase; }
size_t gears_format(const struct gears_result *r, char *buf, size_t cap) { (void)r; if (cap) buf[0] = '\0'; return 0; }
void gears_shader_rejected(struct gears_result *r, int call, uint32_t hr, uint32_t removed, int got_object,
                           const uint8_t hash[16], char *msg, size_t msg_cap)
{ (void)r; (void)call; (void)hr; (void)removed; (void)got_object; (void)hash; if (msg_cap) msg[0] = '\0'; }
const char *gears_judge_cause(const struct gears_verdict *v) { (void)v; return NULL; }
