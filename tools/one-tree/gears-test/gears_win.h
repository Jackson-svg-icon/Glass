/* SPDX-License-Identifier: MIT
 *
 * gears_win.h -- what main.c shares with window.c (Windows only). main.c
 * owns the process: the claim, the crash handlers, the failure paths, the
 * chain (Microsoft's runtime, our DLL, the device) and the drawing. window.c
 * adds only mode 2's refusal, its window, its swap chain and its loop.
 */
#ifndef GEARS_WIN_H
#define GEARS_WIN_H

#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>

#include "gears_core.h"

/* The device and what both modes draw with. */
struct gears_chain {
    IDXGIAdapter1 *adapter;
    ID3D11Device *dev;
    ID3D11DeviceContext *ctx;
    ID3D11VertexShader *vs;
    ID3D11PixelShader *ps;
    ID3D11InputLayout *layout;
    ID3D11Buffer *vb;
    ID3D11Buffer *cb[GEARS_NGEAR];
    UINT first[GEARS_NGEAR], count[GEARS_NGEAR]; /* each gear's vertices in vb */
    ID3D11RasterizerState *rs;
    ID3D11DepthStencilState *ds;
};

/* window.c: mode 2. Reached only from wmain for an empty command line. */
__attribute__((noreturn)) void gears_run_window(void);

/* main.c, for window.c */
extern int gears_win_argc;
void gears_win_phase(int phase);
/* <System32>\name by full path, the loaded module's path checked; 50 when not. */
HMODULE gears_win_load(const WCHAR *name);
FARPROC gears_win_export(HMODULE h, const char *name);
/* The image name, the environment, the runtime, the shaders, the adapter,
 * the device, its identity and the shared resources, with the shared codes. */
void gears_win_chain(struct gears_chain *c, const struct gears_scene *s);
/* Clears, then draws B, C, A at the driver angle. */
void gears_win_draw(struct gears_chain *c, const struct gears_scene *s, double driver, ID3D11RenderTargetView *rtv,
                    ID3D11DepthStencilView *dsv, UINT w, UINT h);
__attribute__((noreturn)) void gears_win_fail(enum otest_outcome o, int phase, const char *cause, const char *call,
                                              int have_hr, HRESULT hr, const char *message);
/* A failing device call: the removed reason and the submit flag decide. */
__attribute__((noreturn)) void gears_win_fail_dev(int phase, const char *call, HRESULT hr);
/* Mode 2's watchdog: when it wins the claim, prints a timeout and ends the
 * process with 40; returns when another writer already has the claim. */
void gears_win_stalled(const char *message);
void gears_win_submitted(void);   /* Present submits: a later loss is 20 or 24 */
void gears_win_interactive(void); /* mode 2's checks passed: a failure waits for Enter, up to 60 s */
void gears_win_say(const char *line); /* one line on stdout */

#endif /* GEARS_WIN_H */
