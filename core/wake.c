// SPDX-License-Identifier: LGPL-3.0-or-later
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <stdlib.h>
#include <string.h>

#include "gpu.h"

struct gpu_wake {
    IDXGIFactory1 *factory;
    ID3D11Device *device;
    ID3D11DeviceContext *context;
    ID3D11Texture2D *target;
    ID3D11RenderTargetView *rtv;
};

int gpu_wake_start(struct gpu_wake **out, uint16_t device_id)
{
    struct gpu_wake *w = calloc(1, sizeof(*w));
    IDXGIAdapter1 *adapter = NULL;
    IDXGIFactory1 *factory = NULL;
    D3D11_TEXTURE2D_DESC td;
    HRESULT hr;
    UINT i;

    if (!w)
        return -1;
    hr = CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&factory);
    if (FAILED(hr)) {
        free(w);
        return -1;
    }
    for (i = 0;; i++) {
        IDXGIAdapter1 *a = NULL;
        DXGI_ADAPTER_DESC1 desc;
        if (FAILED(IDXGIFactory1_EnumAdapters1(factory, i, &a)))
            break;
        if (SUCCEEDED(IDXGIAdapter1_GetDesc1(a, &desc)) &&
            desc.VendorId == 0x1002 && desc.DeviceId == device_id) {
            adapter = a;
            break;
        }
        IDXGIAdapter1_Release(a);
    }
    if (!adapter) {
        IDXGIFactory1_Release(factory);
        free(w);
        return -1;
    }

    hr = D3D11CreateDevice((IDXGIAdapter *)adapter, D3D_DRIVER_TYPE_UNKNOWN, NULL,
                           D3D11_CREATE_DEVICE_BGRA_SUPPORT, NULL, 0,
                           D3D11_SDK_VERSION, &w->device, NULL, &w->context);
    IDXGIAdapter1_Release(adapter);
    if (FAILED(hr))
        goto fail;

    memset(&td, 0, sizeof(td));
    td.Width = 256;
    td.Height = 256;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (FAILED(ID3D11Device_CreateTexture2D(w->device, &td, NULL, &w->target)))
        goto fail;
    if (FAILED(ID3D11Device_CreateRenderTargetView(w->device,
                                                   (ID3D11Resource *)w->target,
                                                   NULL, &w->rtv)))
        goto fail;
    w->factory = factory;
    *out = w;
    return 0;

fail:
    if (w->rtv)
        ID3D11RenderTargetView_Release(w->rtv);
    if (w->target)
        ID3D11Texture2D_Release(w->target);
    if (w->context)
        ID3D11DeviceContext_Release(w->context);
    if (w->device)
        ID3D11Device_Release(w->device);
    IDXGIFactory1_Release(factory);
    free(w);
    return -1;
}

void gpu_wake_touch(struct gpu_wake *w)
{
    static float n;
    float color[4];
    if (!w || !w->context || !w->rtv)
        return;
    n += 0.125f;
    color[0] = n * 0.01f;
    color[1] = 0.25f;
    color[2] = 0.5f;
    color[3] = 1.0f;
    ID3D11DeviceContext_ClearRenderTargetView(w->context, w->rtv, color);
    ID3D11DeviceContext_Flush(w->context);
}

void gpu_wake_stop(struct gpu_wake *w)
{
    if (!w)
        return;
    if (w->rtv)
        ID3D11RenderTargetView_Release(w->rtv);
    if (w->target)
        ID3D11Texture2D_Release(w->target);
    if (w->context)
        ID3D11DeviceContext_Release(w->context);
    if (w->device)
        ID3D11Device_Release(w->device);
    if (w->factory)
        IDXGIFactory1_Release(w->factory);
    free(w);
}
