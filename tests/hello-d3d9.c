/*
 * TT Play engine test: Direct3D 9 with DXT (BC) textures.
 * Draws a blue background, a DXT1 checker (left) and a DXT5 square (right),
 * then prints "RESULT: OK frames=N". Through DXVK this tests Vulkan, TT Vulkan
 * (presenting + BC decoding) and TT Display together.
 *
 * Copyright (c) 2026 Top Tutorials. MIT License.
 */
#include <windows.h>
#include <d3d9.h>
#include <stdio.h>

typedef struct { float x, y, z, rhw, u, v; } vertex;
#define FVF (D3DFVF_XYZRHW | D3DFVF_TEX1)

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProcW(h, m, w, l);
}

/* DXT1: red/green checker per 4x4 block, rows fading to blue */
static void fill_dxt1(unsigned char *p, int pitch, int bw, int bh)
{
    for (int by = 0; by < bh; by++) {
        unsigned char *row = p + by * pitch;
        for (int bx = 0; bx < bw; bx++) {
            unsigned short c0 = ((bx + by) & 1) ? 0xF800 : 0x07E0, c1 = 0x001F;
            unsigned char *b = row + bx * 8;
            b[0] = c0 & 0xff; b[1] = c0 >> 8; b[2] = c1 & 0xff; b[3] = c1 >> 8;
            b[4] = 0x00; b[5] = 0xAA; b[6] = 0xFF; b[7] = 0x55;   /* rows: c0, 2/3c0, c1, 1/3c0 */
        }
    }
}

/* DXT5: opaque yellow */
static void fill_dxt5(unsigned char *p, int pitch, int bw, int bh)
{
    for (int by = 0; by < bh; by++) {
        unsigned char *row = p + by * pitch;
        for (int bx = 0; bx < bw; bx++) {
            unsigned char *b = row + bx * 16;
            memset(b, 0, 16);
            b[0] = 255; b[1] = 0;                  /* alpha endpoints, all indices 0 -> 255 */
            unsigned short c0 = 0xFFE0, c1 = 0xFFE0;
            b[8] = c0 & 0xff; b[9] = c0 >> 8; b[10] = c1 & 0xff; b[11] = c1 >> 8;
        }
    }
}

int main(int argc, char **argv)
{
    int frames = argc > 1 ? atoi(argv[1]) : 300;
    setvbuf(stdout, NULL, _IONBF, 0);
    WNDCLASSW wc = { 0 };
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"ttplay-d3d9";
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    RegisterClassW(&wc);
    RECT r = { 0, 0, 640, 480 };
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    HWND hwnd = CreateWindowW(L"ttplay-d3d9", L"TT Play 3D test", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                              CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top,
                              NULL, NULL, wc.hInstance, NULL);
    if (!hwnd) { printf("RESULT: FAIL no window\n"); return 1; }

    IDirect3D9 *d3d = Direct3DCreate9(D3D_SDK_VERSION);
    if (!d3d) { printf("RESULT: FAIL Direct3DCreate9\n"); return 2; }
    D3DADAPTER_IDENTIFIER9 id;
    if (SUCCEEDED(IDirect3D9_GetAdapterIdentifier(d3d, 0, 0, &id)))
        printf("GPU: %s (%s)\n", id.Description, id.Driver);
    HRESULT dxt1 = IDirect3D9_CheckDeviceFormat(d3d, 0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, 0, D3DRTYPE_TEXTURE, D3DFMT_DXT1);
    HRESULT dxt5 = IDirect3D9_CheckDeviceFormat(d3d, 0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, 0, D3DRTYPE_TEXTURE, D3DFMT_DXT5);
    printf("DXT1: %s, DXT5: %s\n", SUCCEEDED(dxt1) ? "yes" : "no", SUCCEEDED(dxt5) ? "yes" : "no");

    D3DPRESENT_PARAMETERS pp = { 0 };
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    pp.BackBufferWidth = 640;
    pp.BackBufferHeight = 480;
    pp.hDeviceWindow = hwnd;
    pp.PresentationInterval = D3DPRESENT_INTERVAL_ONE;
    IDirect3DDevice9 *dev = NULL;
    HRESULT hr = IDirect3D9_CreateDevice(d3d, 0, D3DDEVTYPE_HAL, hwnd, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &dev);
    if (FAILED(hr)) { printf("RESULT: FAIL CreateDevice 0x%lx\n", hr); return 3; }

    IDirect3DTexture9 *t1 = NULL, *t5 = NULL;
    D3DLOCKED_RECT lr;
    if (FAILED(IDirect3DDevice9_CreateTexture(dev, 64, 64, 1, 0, D3DFMT_DXT1, D3DPOOL_MANAGED, &t1, NULL)) ||
        FAILED(IDirect3DDevice9_CreateTexture(dev, 64, 64, 1, 0, D3DFMT_DXT5, D3DPOOL_MANAGED, &t5, NULL))) {
        printf("RESULT: FAIL DXT textures\n");
        return 4;
    }
    IDirect3DTexture9_LockRect(t1, 0, &lr, NULL, 0);
    fill_dxt1(lr.pBits, lr.Pitch, 16, 16);
    IDirect3DTexture9_UnlockRect(t1, 0);
    IDirect3DTexture9_LockRect(t5, 0, &lr, NULL, 0);
    fill_dxt5(lr.pBits, lr.Pitch, 16, 16);
    IDirect3DTexture9_UnlockRect(t5, 0);

    vertex left[4] = { { 40, 80, 0, 1, 0, 0 }, { 300, 80, 0, 1, 1, 0 }, { 40, 400, 0, 1, 0, 1 }, { 300, 400, 0, 1, 1, 1 } };
    vertex right[4] = { { 340, 80, 0, 1, 0, 0 }, { 600, 80, 0, 1, 1, 0 }, { 340, 400, 0, 1, 0, 1 }, { 600, 400, 0, 1, 1, 1 } };
    IDirect3DDevice9_SetFVF(dev, FVF);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_LIGHTING, FALSE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_CULLMODE, D3DCULL_NONE);
    IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
    IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);

    int shown = 0;
    MSG msg;
    for (int f = 0; f < frames; f++) {
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) f = frames;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET, D3DCOLOR_XRGB(20, 40, 120), 1.0f, 0);
        IDirect3DDevice9_BeginScene(dev);
        IDirect3DDevice9_SetTexture(dev, 0, (IDirect3DBaseTexture9 *)t1);
        IDirect3DDevice9_DrawPrimitiveUP(dev, D3DPT_TRIANGLESTRIP, 2, left, sizeof(vertex));
        IDirect3DDevice9_SetTexture(dev, 0, (IDirect3DBaseTexture9 *)t5);
        IDirect3DDevice9_DrawPrimitiveUP(dev, D3DPT_TRIANGLESTRIP, 2, right, sizeof(vertex));
        IDirect3DDevice9_EndScene(dev);
        if (SUCCEEDED(IDirect3DDevice9_Present(dev, NULL, NULL, NULL, NULL))) shown++;
    }
    printf("RESULT: %s frames=%d\n", shown ? "OK" : "FAIL", shown);
    IDirect3DTexture9_Release(t1);
    IDirect3DTexture9_Release(t5);
    IDirect3DDevice9_Release(dev);
    IDirect3D9_Release(d3d);
    DestroyWindow(hwnd);
    return shown ? 0 : 5;
}
