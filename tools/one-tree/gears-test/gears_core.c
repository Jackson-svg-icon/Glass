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

/* ------------------------------------------------------------ the shader containers
 *
 * No HLSL compiler runs on this Mac, so the two shaders are hand-assembled
 * Shader Model 5.0 programs in DXBC containers, built here at run time. The
 * HLSL each one implements is written above its tokens. The token format is
 * D3D12TokenizedProgramFormat.hpp's (MIT, in the toolchain's DirectX-Headers);
 * the encoder below is checked word for word against fxc's encoding of the
 * same forms, and the hash against two containers fxc made (host test). */

/* MD5 (RFC 1321), its 64-byte block step. */
static const uint32_t k_md5[64] = {
    0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu, 0xf57c0fafu, 0x4787c62au, 0xa8304613u, 0xfd469501u,
    0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu, 0x6b901122u, 0xfd987193u, 0xa679438eu, 0x49b40821u,
    0xf61e2562u, 0xc040b340u, 0x265e5a51u, 0xe9b6c7aau, 0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u,
    0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu, 0xa9e3e905u, 0xfcefa3f8u, 0x676f02d9u, 0x8d2a4c8au,
    0xfffa3942u, 0x8771f681u, 0x6d9d6122u, 0xfde5380cu, 0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u,
    0x289b7ec6u, 0xeaa127fau, 0xd4ef3085u, 0x04881d05u, 0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u,
    0xf4292244u, 0x432aff97u, 0xab9423a7u, 0xfc93a039u, 0x655b59c3u, 0x8f0ccc92u, 0xffeff47du, 0x85845dd1u,
    0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u, 0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u};
static const uint8_t k_md5_shift[16] = {7, 12, 17, 22, 5, 9, 14, 20, 4, 11, 16, 23, 6, 10, 15, 21};

static uint32_t
le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void
put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void
md5_block(uint32_t st[4], const uint8_t block[64])
{
    uint32_t a = st[0], b = st[1], c = st[2], d = st[3];

    for (unsigned i = 0; i < 64; i++) {
        uint32_t f, g;
        if (i < 16) {
            f = (b & c) | (~b & d);
            g = i;
        } else if (i < 32) {
            f = (d & b) | (~d & c);
            g = (5u * i + 1u) % 16u;
        } else if (i < 48) {
            f = b ^ c ^ d;
            g = (3u * i + 5u) % 16u;
        } else {
            f = c ^ (b | ~d);
            g = (7u * i) % 16u;
        }
        f += a + k_md5[i] + le32(block + 4u * g);
        a = d;
        d = c;
        c = b;
        {
            unsigned s = k_md5_shift[(i / 16u) * 4u + i % 4u];
            b += (f << s) | (f >> (32u - s));
        }
    }
    st[0] += a;
    st[1] += b;
    st[2] += c;
    st[3] += d;
}

/* DXBC's hash: MD5's block step over bytes 20..len, ended its own way: the
 * bit count first and (bits >> 2) | 1 last in the final block. */
void
gears_dxbc_hash(const uint8_t *container, size_t len, uint8_t out[16])
{
    uint32_t st[4] = {0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u};
    const uint8_t *p = container + 20;
    size_t n = len > 20 ? len - 20 : 0, whole = n / 64u * 64u, rest = n - whole;
    uint32_t bits = (uint32_t)(n * 8u);
    uint8_t block[64];

    for (size_t off = 0; off < whole; off += 64)
        md5_block(st, p + off);
    memset(block, 0, sizeof block);
    if (rest < 56) { /* the ending fxc's containers take (checked by the host test) */
        put_le32(block, bits);
        memcpy(block + 4, p + whole, rest);
        block[4 + rest] = 0x80u;
        put_le32(block + 60, (bits >> 2) | 1u);
        md5_block(st, block);
    } else { /* the other ending: never taken by our containers (gears_dxbc_tail_checked) */
        memcpy(block, p + whole, rest);
        block[rest] = 0x80u;
        md5_block(st, block);
        memset(block, 0, sizeof block);
        put_le32(block, bits);
        put_le32(block + 60, (bits >> 2) | 1u);
        md5_block(st, block);
    }
    for (int i = 0; i < 4; i++)
        put_le32(out + 4 * i, st[i]);
}

int
gears_dxbc_tail_checked(size_t n)
{
    return n >= 20 && (n - 20) % 64u < 56u;
}

/* ---- the token encoder ----
 * Macros, so the program tables below are constant; the gears_tok_*
 * functions (for the host test) are the same macros. */

#define OPERAND_4_COMPONENT 2u
/* operand type << 12, index dimension << 20; every index an immediate32 (0) */
#define OPERAND(type, dims) ((((uint32_t)(type)) & 0xffu) << 12 | (((uint32_t)(dims)) & 3u) << 20)
#define TOK_OP(opcode, length, bits) \
    ((((uint32_t)(opcode)) & 0x7ffu) | (((uint32_t)(bits)) & 0x00fff800u) | (((uint32_t)(length)) & 0x7fu) << 24)
#define TOK_MASK(type, mask, dims) (OPERAND_4_COMPONENT | 0u << 2 | (((uint32_t)(mask)) & 0xfu) << 4 | OPERAND(type, dims))
#define TOK_SWZ(type, swz, dims) (OPERAND_4_COMPONENT | 1u << 2 | (((uint32_t)(swz)) & 0xffu) << 4 | OPERAND(type, dims))
#define TOK_SEL(type, comp, dims) (OPERAND_4_COMPONENT | 2u << 2 | (((uint32_t)(comp)) & 3u) << 4 | OPERAND(type, dims))
#define TOK_IMM(ncomp) (((ncomp) == 1u ? 1u : OPERAND_4_COMPONENT) | OPERAND(4u, 0))

uint32_t gears_tok_op(uint32_t opcode, uint32_t length, uint32_t bits) { return TOK_OP(opcode, length, bits); }
uint32_t gears_tok_mask(uint32_t type, uint32_t mask, uint32_t dims) { return TOK_MASK(type, mask, dims); }
uint32_t gears_tok_swz(uint32_t type, uint32_t swz, uint32_t dims) { return TOK_SWZ(type, swz, dims); }
uint32_t gears_tok_sel(uint32_t type, uint32_t comp, uint32_t dims) { return TOK_SEL(type, comp, dims); }
uint32_t gears_tok_imm(uint32_t ncomp) { return TOK_IMM(ncomp); }

/* opcodes */
enum {
    OP_DP3 = 0x10, OP_DP4 = 0x11, OP_MAD = 0x32, OP_MAX = 0x34, OP_MOV = 0x36, OP_MUL = 0x38, OP_RET = 0x3e,
    OP_DCL_CONSTANT_BUFFER = 0x59, OP_DCL_INPUT = 0x5f, OP_DCL_INPUT_PS = 0x62, OP_DCL_OUTPUT = 0x65,
    OP_DCL_OUTPUT_SIV = 0x67, OP_DCL_TEMPS = 0x68, OP_DCL_GLOBAL_FLAGS = 0x6a
};
/* operand types */
enum { T_TEMP = 0, T_INPUT = 1, T_OUTPUT = 2, T_CB = 8 };
#define REFACTORING_ALLOWED (1u << 11)
#define INTERPOLATION_CONSTANT (1u << 11)
#define SATURATE (1u << 13)
#define NAME_POSITION 1u
#define F_ONE 0x3f800000u /* 1.0f */
#define XYZW GEARS_SWZ(0, 1, 2, 3)
#define XYZX GEARS_SWZ(0, 1, 2, 0)
#define XXXX GEARS_SWZ(0, 0, 0, 0)

/* The vertex shader, as HLSL:
 *
 *   cbuffer Gear : register(b0) {
 *       float4 mvp[4];   // rows: world -> clip
 *       float4 nrm[3];   // rows: world normal -> view normal
 *       float4 base;     // linear base colour
 *       float4 light;    // view-space light direction, unit
 *       float4 terms;    // x ambient, y diffuse
 *   };
 *   struct VSOut { float4 pos : SV_Position; float4 col : COLOR; };
 *   VSOut main(float3 p : POSITION, float3 n : NORMAL) {
 *       VSOut o;
 *       float4 p1 = float4(p, 1);
 *       o.pos = float4(dot(mvp[0], p1), dot(mvp[1], p1), dot(mvp[2], p1), dot(mvp[3], p1));
 *       float3 v = float3(dot(nrm[0].xyz, n), dot(nrm[1].xyz, n), dot(nrm[2].xyz, n));
 *       float k = max(dot(v, light.xyz), 0) * terms.y + terms.x;
 *       o.col = float4(saturate(base.xyz * k), 1);
 *       return o;
 *   }
 */
static const uint32_t k_vs_code[] = {
    0x00010050u, 0, /* vs_5_0, length (set when built) */
    TOK_OP(OP_DCL_GLOBAL_FLAGS, 1, REFACTORING_ALLOWED),
    /* dcl_constantbuffer cb0[10], immediateIndexed */
    TOK_OP(OP_DCL_CONSTANT_BUFFER, 4, 0), TOK_SWZ(T_CB, XYZW, 2), 0, 10,
    /* dcl_input v0.xyz ; dcl_input v1.xyz */
    TOK_OP(OP_DCL_INPUT, 3, 0), TOK_MASK(T_INPUT, 0x7, 1), 0,
    TOK_OP(OP_DCL_INPUT, 3, 0), TOK_MASK(T_INPUT, 0x7, 1), 1,
    /* dcl_output_siv o0.xyzw, position ; dcl_output o1.xyzw */
    TOK_OP(OP_DCL_OUTPUT_SIV, 4, 0), TOK_MASK(T_OUTPUT, 0xf, 1), 0, NAME_POSITION,
    TOK_OP(OP_DCL_OUTPUT, 3, 0), TOK_MASK(T_OUTPUT, 0xf, 1), 1,
    /* dcl_temps 2 */
    TOK_OP(OP_DCL_TEMPS, 2, 0), 2,
    /* mov r0.xyz, v0.xyzx */
    TOK_OP(OP_MOV, 5, 0), TOK_MASK(T_TEMP, 0x7, 1), 0, TOK_SWZ(T_INPUT, XYZX, 1), 0,
    /* mov r0.w, l(1.0) */
    TOK_OP(OP_MOV, 5, 0), TOK_MASK(T_TEMP, 0x8, 1), 0, TOK_IMM(1), F_ONE,
    /* dp4 o0.x, cb0[0].xyzw, r0.xyzw ; .y cb0[1] ; .z cb0[2] ; .w cb0[3] */
    TOK_OP(OP_DP4, 8, 0), TOK_MASK(T_OUTPUT, 0x1, 1), 0, TOK_SWZ(T_CB, XYZW, 2), 0, 0,
    TOK_SWZ(T_TEMP, XYZW, 1), 0,
    TOK_OP(OP_DP4, 8, 0), TOK_MASK(T_OUTPUT, 0x2, 1), 0, TOK_SWZ(T_CB, XYZW, 2), 0, 1,
    TOK_SWZ(T_TEMP, XYZW, 1), 0,
    TOK_OP(OP_DP4, 8, 0), TOK_MASK(T_OUTPUT, 0x4, 1), 0, TOK_SWZ(T_CB, XYZW, 2), 0, 2,
    TOK_SWZ(T_TEMP, XYZW, 1), 0,
    TOK_OP(OP_DP4, 8, 0), TOK_MASK(T_OUTPUT, 0x8, 1), 0, TOK_SWZ(T_CB, XYZW, 2), 0, 3,
    TOK_SWZ(T_TEMP, XYZW, 1), 0,
    /* dp3 r1.x, cb0[4].xyzx, v1.xyzx ; r1.y cb0[5] ; r1.z cb0[6] */
    TOK_OP(OP_DP3, 8, 0), TOK_MASK(T_TEMP, 0x1, 1), 1, TOK_SWZ(T_CB, XYZX, 2), 0, 4,
    TOK_SWZ(T_INPUT, XYZX, 1), 1,
    TOK_OP(OP_DP3, 8, 0), TOK_MASK(T_TEMP, 0x2, 1), 1, TOK_SWZ(T_CB, XYZX, 2), 0, 5,
    TOK_SWZ(T_INPUT, XYZX, 1), 1,
    TOK_OP(OP_DP3, 8, 0), TOK_MASK(T_TEMP, 0x4, 1), 1, TOK_SWZ(T_CB, XYZX, 2), 0, 6,
    TOK_SWZ(T_INPUT, XYZX, 1), 1,
    /* dp3 r1.x, r1.xyzx, cb0[8].xyzx */
    TOK_OP(OP_DP3, 8, 0), TOK_MASK(T_TEMP, 0x1, 1), 1, TOK_SWZ(T_TEMP, XYZX, 1), 1,
    TOK_SWZ(T_CB, XYZX, 2), 0, 8,
    /* max r1.x, r1.x, l(0.0) */
    TOK_OP(OP_MAX, 7, 0), TOK_MASK(T_TEMP, 0x1, 1), 1, TOK_SEL(T_TEMP, 0, 1), 1,
    TOK_IMM(1), 0,
    /* mad r1.x, r1.x, cb0[9].y, cb0[9].x */
    TOK_OP(OP_MAD, 11, 0), TOK_MASK(T_TEMP, 0x1, 1), 1, TOK_SEL(T_TEMP, 0, 1), 1,
    TOK_SEL(T_CB, 1, 2), 0, 9, TOK_SEL(T_CB, 0, 2), 0, 9,
    /* mul_sat o1.xyz, cb0[7].xyzx, r1.xxxx */
    TOK_OP(OP_MUL, 8, SATURATE), TOK_MASK(T_OUTPUT, 0x7, 1), 1, TOK_SWZ(T_CB, XYZX, 2), 0, 7,
    TOK_SWZ(T_TEMP, XXXX, 1), 1,
    /* mov o1.w, l(1.0) */
    TOK_OP(OP_MOV, 5, 0), TOK_MASK(T_OUTPUT, 0x8, 1), 1, TOK_IMM(1), F_ONE,
    TOK_OP(OP_RET, 1, 0),
};

/* The pixel shader, as HLSL (flat shading: the colour is not interpolated):
 *
 *   float4 main(float4 pos : SV_Position, nointerpolation float4 col : COLOR) : SV_Target {
 *       return col;
 *   }
 */
static const uint32_t k_ps_code[] = {
    0x00000050u, 0, /* ps_5_0, length (set when built) */
    TOK_OP(OP_DCL_GLOBAL_FLAGS, 1, REFACTORING_ALLOWED),
    /* dcl_input_ps constant v1.xyzw */
    TOK_OP(OP_DCL_INPUT_PS, 3, INTERPOLATION_CONSTANT), TOK_MASK(T_INPUT, 0xf, 1), 1,
    /* dcl_output o0.xyzw */
    TOK_OP(OP_DCL_OUTPUT, 3, 0), TOK_MASK(T_OUTPUT, 0xf, 1), 0,
    /* mov o0.xyzw, v1.xyzw */
    TOK_OP(OP_MOV, 5, 0), TOK_MASK(T_OUTPUT, 0xf, 1), 0, TOK_SWZ(T_INPUT, XYZW, 1), 1,
    TOK_OP(OP_RET, 1, 0),
};

/* A signature element: name, register, mask, and the read/written byte (an
 * input's "used" mask; an output's "never written" mask). */
struct sig_elem {
    const char *name;
    uint32_t sysval; /* 0 none, 1 position */
    uint32_t reg;
    uint8_t mask, rw;
};

static const struct sig_elem k_vs_in[] = {{"POSITION", 0, 0, 0x7, 0x7}, {"NORMAL", 0, 1, 0x7, 0x7}};
static const struct sig_elem k_vs_out[] = {{"SV_Position", NAME_POSITION, 0, 0xf, 0x0}, {"COLOR", 0, 1, 0xf, 0x0}};
static const struct sig_elem k_ps_in[] = {{"SV_Position", NAME_POSITION, 0, 0xf, 0x0}, {"COLOR", 0, 1, 0xf, 0xf}};
static const struct sig_elem k_ps_out[] = {{"SV_Target", 0, 0, 0xf, 0x0}};

struct out_buf {
    uint8_t *p;
    size_t n, cap;
    int over;
};

static void
emit(struct out_buf *o, const void *src, size_t n)
{
    if (o->over || o->n + n > o->cap) {
        o->over = 1;
        return;
    }
    memcpy(o->p + o->n, src, n);
    o->n += n;
}

static void
emit32(struct out_buf *o, uint32_t v)
{
    uint8_t b[4];

    put_le32(b, v);
    emit(o, b, 4);
}

/* A signature chunk: count, 8, 24-byte elements, the names, 0xab padding to 4. */
static void
emit_sig(struct out_buf *o, const char *fourcc, const struct sig_elem *e, uint32_t count)
{
    uint32_t names = 8u + 24u * count, size = names;
    static const uint8_t pad[4] = {0xab, 0xab, 0xab, 0xab};

    for (uint32_t i = 0; i < count; i++)
        size += (uint32_t)strlen(e[i].name) + 1u;
    size = (size + 3u) & ~3u;
    emit(o, fourcc, 4);
    emit32(o, size);
    emit32(o, count);
    emit32(o, 8);
    for (uint32_t i = 0, at = names; i < count; i++) {
        uint8_t tail[4] = {e[i].mask, e[i].rw, 0, 0};
        emit32(o, at);
        emit32(o, 0); /* semantic index */
        emit32(o, e[i].sysval);
        emit32(o, 3); /* float32 */
        emit32(o, e[i].reg);
        emit(o, tail, 4);
        at += (uint32_t)strlen(e[i].name) + 1u;
    }
    {
        uint32_t used = names;
        for (uint32_t i = 0; i < count; i++) {
            emit(o, e[i].name, strlen(e[i].name) + 1u);
            used += (uint32_t)strlen(e[i].name) + 1u;
        }
        emit(o, pad, size - used);
    }
}

static uint32_t
sig_size(const struct sig_elem *e, uint32_t count)
{
    uint32_t size = 8u + 24u * count;

    for (uint32_t i = 0; i < count; i++)
        size += (uint32_t)strlen(e[i].name) + 1u;
    return 8u + ((size + 3u) & ~3u);
}

/* "DXBC", hash, version 1, total, 3 chunks (ISGN, OSGN, SHEX), their offsets. */
static size_t
build(uint8_t *out, size_t cap, const struct sig_elem *in, uint32_t nin, const struct sig_elem *outs, uint32_t nout,
      const uint32_t *code, uint32_t nwords)
{
    struct out_buf o = {out, 0, cap, 0};
    uint32_t off_in = 32u + 3u * 4u, off_out = off_in + sig_size(in, nin), off_code = off_out + sig_size(outs, nout);
    uint32_t total = off_code + 8u + 4u * nwords;
    uint8_t zero[16] = {0};

    if (total > cap)
        return 0;
    emit(&o, "DXBC", 4);
    emit(&o, zero, 16); /* the hash, below */
    emit32(&o, 1);
    emit32(&o, total);
    emit32(&o, 3);
    emit32(&o, off_in);
    emit32(&o, off_out);
    emit32(&o, off_code);
    emit_sig(&o, "ISGN", in, nin);
    emit_sig(&o, "OSGN", outs, nout);
    emit(&o, "SHEX", 4);
    emit32(&o, 4u * nwords);
    emit32(&o, code[0]);
    emit32(&o, nwords); /* the program's length in words */
    for (uint32_t i = 2; i < nwords; i++)
        emit32(&o, code[i]);
    if (o.over || o.n != total)
        return 0;
    gears_dxbc_hash(out, total, out + 4);
    return total;
}

size_t
gears_dxbc_vs(uint8_t *out, size_t cap)
{
    return build(out, cap, k_vs_in, 2, k_vs_out, 2, k_vs_code, (uint32_t)(sizeof k_vs_code / sizeof k_vs_code[0]));
}

size_t
gears_dxbc_ps(uint8_t *out, size_t cap)
{
    return build(out, cap, k_ps_in, 2, k_ps_out, 1, k_ps_code, (uint32_t)(sizeof k_ps_code / sizeof k_ps_code[0]));
}

/* The rules of integration/j813-native-triton/dxbc.py, and the hash. */
const char *
gears_dxbc_check(const uint8_t *b, size_t n, uint32_t program_type)
{
    uint32_t count, starts[64], ends[64], shaders = 0;
    uint8_t h[16];

    if (b == NULL || n < 32 || n > 1048576u || memcmp(b, "DXBC", 4) != 0)
        return "header";
    if (le32(b + 20) != 1u || le32(b + 24) != n)
        return "version or size";
    count = le32(b + 28);
    if (count == 0 || count > 64u || 32u + 4u * count > n)
        return "chunk table";
    for (uint32_t i = 0; i < count; i++) {
        uint32_t off = le32(b + 32 + 4 * i), size, end;
        if (off < 32u + 4u * count || (size_t)off + 8u > n)
            return "chunk offset";
        size = le32(b + off + 4);
        end = off + 8u + size;
        if (end < off || end > n)
            return "chunk size";
        for (uint32_t k = 0; k < i; k++)
            if (!(end <= starts[k] || off >= ends[k]))
                return "overlapping chunks";
        starts[i] = off;
        ends[i] = end;
        if (memcmp(b + off, "SHEX", 4) == 0 || memcmp(b + off, "SHDR", 4) == 0) {
            uint32_t token, words;
            if (size < 8 || size % 4u)
                return "shader length";
            token = le32(b + off + 8);
            words = le32(b + off + 12);
            if (token >> 16 != program_type || (token & 0xffu) != 0x50u || words * 4u != size)
                return "shader type, version or length";
            shaders++;
        }
    }
    if (shaders != 1)
        return "not exactly one shader";
    gears_dxbc_hash(b, n, h);
    if (memcmp(h, b + 4, 16) != 0)
        return "hash";
    return NULL;
}

/* ------------------------------------------------------------ a shader refused (row 27) */

static void
msg_put(char *msg, size_t cap, size_t *at, const char *s)
{
    while (*s && *at + 1u < cap)
        msg[(*at)++] = *s++;
    if (cap)
        msg[*at < cap ? *at : cap - 1u] = '\0';
}

void
gears_shader_rejected(struct gears_result *r, int call, uint32_t hr, uint32_t removed, int got_object,
                      const uint8_t hash[16], char *msg, size_t msg_cap)
{
    static const char *const calls[3] = {"CreateVertexShader", "CreatePixelShader", "CreateInputLayout"};
    static const char *const what[3] = {"the vertex shader", "the pixel shader",
                                        "the vertex shader's input signature (input layout)"};
    static const char hex[] = "0123456789abcdef";
    char h[33];
    size_t at = 0;
    int c = call >= 0 && call < 3 ? call : 0;

    for (int i = 0; i < 16; i++) {
        h[2 * i] = hex[hash[i] >> 4];
        h[2 * i + 1] = hex[hash[i] & 15u];
    }
    h[32] = '\0';
    r->outcome = otest_classify_failure(hr, removed, 0); /* before any Flush */
    r->phase = GEARS_PHASE_RESOURCES;
    r->cause = "shader-rejected";
    r->call = calls[c];
    r->have_hr = 1;
    r->hr = hr;
    r->have_removed = 1;
    r->removed = removed;
    if (msg_cap) {
        msg[0] = '\0';
        msg_put(msg, msg_cap, &at, what[c]);
        msg_put(msg, msg_cap, &at, " (embedded DXBC, hash ");
        msg_put(msg, msg_cap, &at, h);
        msg_put(msg, msg_cap, &at, got_object ? ") was refused" : ") returned no object");
    }
    r->message = msg;
}

const char *
gears_judge_cause(const struct gears_verdict *v)
{
    return v->count[GC_A] + v->count[GC_B] + v->count[GC_C] == 0 ? "nothing-drawn" : "checks-failed";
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
void gears_result_init(struct gears_result *r, enum otest_outcome o, int phase)
{ memset(r, 0, sizeof *r); r->outcome = o; r->phase = phase; }
size_t gears_format(const struct gears_result *r, char *buf, size_t cap) { (void)r; if (cap) buf[0] = '\0'; return 0; }
