// d3d11-triangle.cpp — minimal D3D11CreateDeviceAndSwapChain triangle, for
// exercising an app-local DXVK d3d11.dll + dxgi.dll on Windows-ARM64.
//
// SPDX-License-Identifier: MIT
// Copyright (c) 2026 this project (windows-on-apple-silicon)
//
// Why this file exists instead of DXVK's own in-tree test: DXVK used to ship
// tests/d3d11/test_d3d11_triangle.cpp (confirmed present through tag v1.9.4),
// but it is gone from the tree at our pin (doitsujin/dxvk commit
// 1a5919b7edd111887648d1e8bf0c32733e2e00d3, and even the older tag v2.4.1 has
// no tests/ directory at all — VERIFIED via the GitHub trees API, both
// checked during this build). directx-layer-plan.md §6/D2 anticipates this
// exact fork in the road: "d3d11-triangle (or a ~200-line
// D3D11CreateDeviceAndSwapChain sample built with the same mingw)". This is
// that fallback: a clean-room rewrite, not derived from DXVK's old test file,
// so it carries our own MIT license rather than DXVK's zlib one.
//
// Design notes:
//  - Links against the *standard* mingw import libraries for d3d11, dxgi,
//    and d3dcompiler (libd3d11.a / libdxgi.a / libd3dcompiler.a from
//    llvm-mingw's aarch64-w64-mingw32 sysroot) — i.e. the normal ABI a game
//    would link against. The DXVK deployment model (plan §3.2) is: app-local
//    d3d11.dll + dxgi.dll sit next to the .exe and satisfy those *same*
//    import names at load time, so nothing here is DXVK-specific at the
//    source level. That's the point — this is what "does a normal D3D11 app
//    work against our drop-in DXVK" actually tests.
//  - Shaders are compiled at runtime with D3DCompile() from embedded HLSL
//    source, exactly like the classic MS D3D11 tutorials and DXVK's own old
//    test did. This is a genuine *runtime* dependency on d3dcompiler_47.dll
//    being resolvable (system-inbox on desktop Windows since Win8; NOT
//    verified present on Windows-on-ARM64 by this build — flagged in
//    BUILD-STATUS.md as an open question for the execution rung, not this
//    build rung). No attempt was made to precompile DXBC bytecode offline:
//    no dxc/fxc is available in this macOS toolchain (checked: not in
//    llvm-mingw, not in Homebrew) and hand-authoring a DXBC blob is not a
//    reliable substitute for a real compiler.
//  - No WASAPI/XInput/etc — deliberately the smallest program that opens a
//    window, gets a swapchain, clears it, and draws one triangle.

#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>

#include <cstdio>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")

namespace {

const char kShaderSrc[] = R"hlsl(
struct VsOut {
  float4 pos   : SV_POSITION;
  float3 color : COLOR0;
};

VsOut VSMain(float2 pos : POSITION, float3 color : COLOR0) {
  VsOut o;
  o.pos = float4(pos, 0.0, 1.0);
  o.color = color;
  return o;
}

float4 PSMain(VsOut i) : SV_TARGET {
  return float4(i.color, 1.0);
}
)hlsl";

struct Vertex {
  float x, y;
  float r, g, b;
};

const Vertex kTriangle[3] = {
  {  0.0f,  0.5f, 1.0f, 0.0f, 0.0f },
  {  0.5f, -0.5f, 0.0f, 1.0f, 0.0f },
  { -0.5f, -0.5f, 0.0f, 0.0f, 1.0f },
};

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
  if (msg == WM_DESTROY) {
    PostQuitMessage(0);
    return 0;
  }
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}

bool Fail(const char *what, HRESULT hr) {
  char buf[256];
  std::snprintf(buf, sizeof(buf), "%s failed: hr=0x%08lx\n", what,
                static_cast<unsigned long>(hr));
  OutputDebugStringA(buf);
  std::fputs(buf, stderr);
  return false;
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int nCmdShow) {
  WNDCLASSW wc = {};
  wc.lpfnWndProc = WndProc;
  wc.hInstance = hInstance;
  wc.lpszClassName = L"DxvkD3D11TriangleWndClass";
  RegisterClassW(&wc);

  HWND hwnd = CreateWindowExW(
      0, wc.lpszClassName, L"DXVK D3D11 triangle (aarch64-w64-mingw32)",
      WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 800, 600,
      nullptr, nullptr, hInstance, nullptr);
  if (!hwnd) {
    return Fail("CreateWindowExW", HRESULT_FROM_WIN32(GetLastError())) ? 0 : 1;
  }
  ShowWindow(hwnd, nCmdShow);

  DXGI_SWAP_CHAIN_DESC scd = {};
  scd.BufferCount = 2;
  scd.BufferDesc.Width = 800;
  scd.BufferDesc.Height = 600;
  scd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  scd.BufferDesc.RefreshRate.Numerator = 60;
  scd.BufferDesc.RefreshRate.Denominator = 1;
  scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  scd.OutputWindow = hwnd;
  scd.SampleDesc.Count = 1;
  scd.Windowed = TRUE;
  scd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

  D3D_FEATURE_LEVEL requested[] = { D3D_FEATURE_LEVEL_11_0 };
  D3D_FEATURE_LEVEL obtained;

  ID3D11Device *device = nullptr;
  ID3D11DeviceContext *context = nullptr;
  IDXGISwapChain *swapchain = nullptr;

  UINT flags = 0;
#ifndef NDEBUG
  flags |= D3D11_CREATE_DEVICE_DEBUG;
#endif

  HRESULT hr = D3D11CreateDeviceAndSwapChain(
      nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
      requested, 1, D3D11_SDK_VERSION, &scd, &swapchain, &device,
      &obtained, &context);
  if (FAILED(hr)) {
    return Fail("D3D11CreateDeviceAndSwapChain", hr) ? 0 : 1;
  }

  ID3D11Texture2D *backbuffer = nullptr;
  hr = swapchain->GetBuffer(0, __uuidof(ID3D11Texture2D),
                             reinterpret_cast<void **>(&backbuffer));
  if (FAILED(hr)) return Fail("GetBuffer", hr) ? 0 : 1;

  ID3D11RenderTargetView *rtv = nullptr;
  hr = device->CreateRenderTargetView(backbuffer, nullptr, &rtv);
  backbuffer->Release();
  if (FAILED(hr)) return Fail("CreateRenderTargetView", hr) ? 0 : 1;

  ID3DBlob *vsBlob = nullptr, *psBlob = nullptr, *errBlob = nullptr;
  hr = D3DCompile(kShaderSrc, sizeof(kShaderSrc) - 1, "triangle.hlsl",
                   nullptr, nullptr, "VSMain", "vs_4_0", 0, 0, &vsBlob,
                   &errBlob);
  if (FAILED(hr)) {
    if (errBlob) {
      std::fputs(static_cast<const char *>(errBlob->GetBufferPointer()),
                 stderr);
      errBlob->Release();
    }
    return Fail("D3DCompile(VSMain)", hr) ? 0 : 1;
  }

  hr = D3DCompile(kShaderSrc, sizeof(kShaderSrc) - 1, "triangle.hlsl",
                   nullptr, nullptr, "PSMain", "ps_4_0", 0, 0, &psBlob,
                   &errBlob);
  if (FAILED(hr)) {
    if (errBlob) {
      std::fputs(static_cast<const char *>(errBlob->GetBufferPointer()),
                 stderr);
      errBlob->Release();
    }
    return Fail("D3DCompile(PSMain)", hr) ? 0 : 1;
  }

  ID3D11VertexShader *vs = nullptr;
  ID3D11PixelShader *ps = nullptr;
  device->CreateVertexShader(vsBlob->GetBufferPointer(),
                              vsBlob->GetBufferSize(), nullptr, &vs);
  device->CreatePixelShader(psBlob->GetBufferPointer(),
                             psBlob->GetBufferSize(), nullptr, &ps);

  D3D11_INPUT_ELEMENT_DESC layoutDesc[] = {
    { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0,
      D3D11_INPUT_PER_VERTEX_DATA, 0 },
    { "COLOR", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 8,
      D3D11_INPUT_PER_VERTEX_DATA, 0 },
  };
  ID3D11InputLayout *inputLayout = nullptr;
  device->CreateInputLayout(layoutDesc, 2, vsBlob->GetBufferPointer(),
                             vsBlob->GetBufferSize(), &inputLayout);
  vsBlob->Release();
  psBlob->Release();

  D3D11_BUFFER_DESC vbd = {};
  vbd.ByteWidth = sizeof(kTriangle);
  vbd.Usage = D3D11_USAGE_IMMUTABLE;
  vbd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
  D3D11_SUBRESOURCE_DATA vinit = {};
  vinit.pSysMem = kTriangle;
  ID3D11Buffer *vbuf = nullptr;
  device->CreateBuffer(&vbd, &vinit, &vbuf);

  D3D11_VIEWPORT vp = { 0.0f, 0.0f, 800.0f, 600.0f, 0.0f, 1.0f };

  bool running = true;
  while (running) {
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
      if (msg.message == WM_QUIT) running = false;
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
    if (!running) break;

    const float clear[4] = { 0.05f, 0.05f, 0.08f, 1.0f };
    context->OMSetRenderTargets(1, &rtv, nullptr);
    context->ClearRenderTargetView(rtv, clear);
    context->RSSetViewports(1, &vp);

    UINT stride = sizeof(Vertex), offset = 0;
    context->IASetInputLayout(inputLayout);
    context->IASetVertexBuffers(0, 1, &vbuf, &stride, &offset);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(vs, nullptr, 0);
    context->PSSetShader(ps, nullptr, 0);
    context->Draw(3, 0);

    swapchain->Present(1, 0);
  }

  vbuf->Release();
  inputLayout->Release();
  vs->Release();
  ps->Release();
  rtv->Release();
  swapchain->Release();
  context->Release();
  device->Release();
  return 0;
}
