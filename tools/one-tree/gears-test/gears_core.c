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

int gears_parse_args(int argc, char *const argv[], struct gears_args *a, const char **why)
{ (void)argc; (void)argv; memset(a, 0, sizeof *a); *why = "stub"; return 1; }
const char *gears_phase_name(int phase) { (void)phase; return "unknown"; }
const char *gears_window_refusal(const struct gears_window_facts *f) { (void)f; return NULL; }
double gm_sqrt(double x) { (void)x; return 0; }
double gm_sin(double x) { (void)x; return 0; }
double gm_cos(double x) { (void)x; return 0; }
double gm_atan2(double y, double x) { (void)y; (void)x; return 0; }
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
