/*
 * TT Play engine test: Direct3D 11 with BC1 and BC3 textures.
 * Prints the feature level, draws a textured quad (BC1 left, BC3 right) on a
 * blue background and prints "RESULT: OK frames=N".
 *
 * Copyright (c) 2026 Top Tutorials. MIT License.
 */
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <stdio.h>

static const char shader_src[] =
    "Texture2D t : register(t0); SamplerState s : register(s0);\n"
    "struct V { float4 p : SV_Position; float2 uv : TEXCOORD0; };\n"
    "V vs(uint id : SV_VertexID) {\n"
    "  V o; float2 c = float2(id & 1, id >> 1);\n"
    "  o.uv = c; o.p = float4(c.x * 2 - 1, 1 - c.y * 2, 0, 1); return o; }\n"
    "float4 ps(V i) : SV_Target { return t.Sample(s, i.uv); }\n";

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProcW(h, m, w, l);
}

static void bc1_blocks(unsigned char *p, int bw, int bh)
{
    for (int by = 0; by < bh; by++)
        for (int bx = 0; bx < bw; bx++) {
            unsigned char *b = p + (by * bw + bx) * 8;
            unsigned short c0 = ((bx + by) & 1) ? 0xF800 : 0x07E0, c1 = 0x001F;
            b[0] = c0 & 0xff; b[1] = c0 >> 8; b[2] = c1 & 0xff; b[3] = c1 >> 8;
            b[4] = 0x00; b[5] = 0xAA; b[6] = 0xFF; b[7] = 0x55;
        }
}

static void bc3_blocks(unsigned char *p, int bw, int bh)
{
    for (int i = 0; i < bw * bh; i++) {
        unsigned char *b = p + i * 16;
        memset(b, 0, 16);
        b[0] = 255;
        b[8] = 0xE0; b[9] = 0xFF; b[10] = 0xE0; b[11] = 0xFF;   /* yellow */
    }
}

int main(int argc, char **argv)
{
    int frames = argc > 1 ? atoi(argv[1]) : 300;
    setvbuf(stdout, NULL, _IONBF, 0);
    WNDCLASSW wc = { 0 };
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"ttplay-d3d11";
    RegisterClassW(&wc);
    RECT r = { 0, 0, 640, 480 };
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    HWND hwnd = CreateWindowW(L"ttplay-d3d11", L"TT Play 3D test (D3D11)", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                              CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, NULL, NULL, wc.hInstance, NULL);

    DXGI_SWAP_CHAIN_DESC sd = { 0 };
    sd.BufferCount = 2;
    sd.BufferDesc.Width = 640;
    sd.BufferDesc.Height = 480;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    IDXGISwapChain *sc = NULL;
    ID3D11Device *dev = NULL;
    ID3D11DeviceContext *ctx = NULL;
    D3D_FEATURE_LEVEL fl = 0;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, NULL, 0, D3D11_SDK_VERSION,
                                               &sd, &sc, &dev, &fl, &ctx);
    if (FAILED(hr)) { printf("RESULT: FAIL D3D11CreateDeviceAndSwapChain 0x%lx\n", hr); return 1; }
    printf("feature level: %x.%x\n", (fl >> 12) & 0xf, (fl >> 8) & 0xf);

    /* the shader compiler is loaded at run time (Wine has its own d3dcompiler_47) */
    HMODULE dc = LoadLibraryA("d3dcompiler_47.dll");
    if (!dc) dc = LoadLibraryA("d3dcompiler_43.dll");
    pD3DCompile compile = dc ? (pD3DCompile)(void *)GetProcAddress(dc, "D3DCompile") : NULL;
    if (!compile) { printf("RESULT: FAIL no shader compiler\n"); return 2; }
    ID3DBlob *vsb = NULL, *psb = NULL, *err = NULL;
    if (FAILED(compile(shader_src, sizeof(shader_src) - 1, NULL, NULL, NULL, "vs", "vs_4_0", 0, 0, &vsb, &err)) ||
        FAILED(compile(shader_src, sizeof(shader_src) - 1, NULL, NULL, NULL, "ps", "ps_4_0", 0, 0, &psb, &err))) {
        printf("RESULT: FAIL shader compile %s\n", err ? (char *)ID3D10Blob_GetBufferPointer(err) : "");
        return 2;
    }
    ID3D11VertexShader *vs = NULL;
    ID3D11PixelShader *ps = NULL;
    ID3D11Device_CreateVertexShader(dev, ID3D10Blob_GetBufferPointer(vsb), ID3D10Blob_GetBufferSize(vsb), NULL, &vs);
    ID3D11Device_CreatePixelShader(dev, ID3D10Blob_GetBufferPointer(psb), ID3D10Blob_GetBufferSize(psb), NULL, &ps);

    static unsigned char bc1[16 * 16 * 8], bc3[16 * 16 * 16];
    bc1_blocks(bc1, 16, 16);
    bc3_blocks(bc3, 16, 16);
    D3D11_TEXTURE2D_DESC td = { 64, 64, 1, 1, DXGI_FORMAT_BC1_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
    D3D11_SUBRESOURCE_DATA init = { bc1, 16 * 8, 0 };
    ID3D11Texture2D *t1 = NULL, *t3 = NULL;
    if (FAILED(ID3D11Device_CreateTexture2D(dev, &td, &init, &t1))) { printf("RESULT: FAIL BC1 texture\n"); return 3; }
    td.Format = DXGI_FORMAT_BC3_UNORM;
    init.pSysMem = bc3;
    init.SysMemPitch = 16 * 16;
    if (FAILED(ID3D11Device_CreateTexture2D(dev, &td, &init, &t3))) { printf("RESULT: FAIL BC3 texture\n"); return 3; }
    ID3D11ShaderResourceView *v1 = NULL, *v3 = NULL;
    ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)t1, NULL, &v1);
    ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)t3, NULL, &v3);
    D3D11_SAMPLER_DESC smp = { D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_TEXTURE_ADDRESS_CLAMP, D3D11_TEXTURE_ADDRESS_CLAMP,
                               D3D11_TEXTURE_ADDRESS_CLAMP, 0, 1, D3D11_COMPARISON_NEVER, { 0 }, 0, D3D11_FLOAT32_MAX };
    ID3D11SamplerState *ss = NULL;
    ID3D11Device_CreateSamplerState(dev, &smp, &ss);

    ID3D11Texture2D *bb = NULL;
    IDXGISwapChain_GetBuffer(sc, 0, &IID_ID3D11Texture2D, (void **)&bb);
    ID3D11RenderTargetView *rtv = NULL;
    ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)bb, NULL, &rtv);

    int shown = 0;
    MSG msg;
    for (int f = 0; f < frames; f++) {
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) f = frames;
            DispatchMessageW(&msg);
        }
        float blue[4] = { 0.08f, 0.16f, 0.47f, 1.0f };
        ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &rtv, NULL);
        ID3D11DeviceContext_ClearRenderTargetView(ctx, rtv, blue);
        ID3D11DeviceContext_IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        ID3D11DeviceContext_VSSetShader(ctx, vs, NULL, 0);
        ID3D11DeviceContext_PSSetShader(ctx, ps, NULL, 0);
        ID3D11DeviceContext_PSSetSamplers(ctx, 0, 1, &ss);
        D3D11_VIEWPORT vp = { 40, 80, 260, 320, 0, 1 };
        ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp);
        ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 1, &v1);
        ID3D11DeviceContext_Draw(ctx, 4, 0);
        vp.TopLeftX = 340;
        ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp);
        ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 1, &v3);
        ID3D11DeviceContext_Draw(ctx, 4, 0);
        if (SUCCEEDED(IDXGISwapChain_Present(sc, 1, 0))) shown++;
    }
    printf("RESULT: %s frames=%d\n", shown ? "OK" : "FAIL", shown);
    return shown ? 0 : 5;
}
