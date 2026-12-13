#include "sdk_render.h"
#include "sdk_mods.h"
#include "common.h"
#include <wincodec.h>
#include <math.h>
#include <string.h>
#include <atomic>
#include <unordered_map>
#include <vector>

namespace {

struct GpuMesh {
    IDirect3DVertexBuffer9* vb = nullptr;
    IDirect3DTexture9* tex = nullptr;
    uint32_t vertCount = 0;
    const SdkVertex* srcPtr = nullptr;
};

constexpr DWORD kSdkFvf = D3DFVF_XYZ | D3DFVF_NORMAL | D3DFVF_TEX1;

IDirect3DSurface9* g_sceneDS = nullptr;
UINT g_sceneDSW = 0;
UINT g_sceneDSH = 0;
IDirect3DStateBlock9* g_stateBlock = nullptr;
std::unordered_map<std::string, GpuMesh> g_gpuMeshes;
bool g_loggedDraw = false;

IDirect3DTexture9* LoadPngTextureD3D9(IDirect3DDevice9* dev, const std::string& path)
{
    if (!dev || path.empty()) return nullptr;
    int wn = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), (int)path.size(), nullptr, 0);
    if (wn <= 0) return nullptr;
    std::wstring wpath((size_t)wn, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), (int)path.size(), &wpath[0], wn);

    const HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool coInit = SUCCEEDED(hrCo);
    IWICImagingFactory* fac = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fac))) || !fac) {
        if (coInit) CoUninitialize();
        return nullptr;
    }
    IWICBitmapDecoder* dec = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* conv = nullptr;
    IDirect3DTexture9* tex = nullptr;

    if (SUCCEEDED(fac->CreateDecoderFromFilename(wpath.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, &dec)) && dec &&
        SUCCEEDED(dec->GetFrame(0, &frame)) && frame &&
        SUCCEEDED(fac->CreateFormatConverter(&conv)) && conv &&
        SUCCEEDED(conv->Initialize(frame, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        UINT w = 0, h = 0;
        if (SUCCEEDED(conv->GetSize(&w, &h)) && w > 0 && h > 0 && w <= 4096 && h <= 4096) {
            if (SUCCEEDED(dev->CreateTexture(w, h, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &tex, nullptr)) && tex) {
                D3DLOCKED_RECT lr = {};
                if (SUCCEEDED(tex->LockRect(0, &lr, nullptr, 0))) {
                    conv->CopyPixels(nullptr, (UINT)lr.Pitch, (UINT)(lr.Pitch * h), (BYTE*)lr.pBits);
                    tex->UnlockRect(0);
                }
            }
        }
    }
    if (conv) conv->Release();
    if (frame) frame->Release();
    if (dec) dec->Release();
    fac->Release();
    if (coInit) CoUninitialize();
    return tex;
}

GpuMesh* EnsureGpuMesh(IDirect3DDevice9* dev, const SdkMeshData* m)
{
    if (!dev || !m || !m->loaded || m->verts.empty()) return nullptr;
    auto& gm = g_gpuMeshes[m->id];
    if (gm.vb && gm.vertCount == (uint32_t)m->verts.size() && gm.srcPtr == m->verts.data()) return &gm;
    if (gm.vb) { gm.vb->Release(); gm.vb = nullptr; }
    if (gm.tex) { gm.tex->Release(); gm.tex = nullptr; }

    UINT bytes = (UINT)(m->verts.size() * sizeof(SdkVertex));
    if (FAILED(dev->CreateVertexBuffer(bytes, D3DUSAGE_WRITEONLY, kSdkFvf, D3DPOOL_MANAGED, &gm.vb, nullptr)) || !gm.vb)
        return nullptr;
    void* dst = nullptr;
    if (SUCCEEDED(gm.vb->Lock(0, bytes, &dst, 0)) && dst) {
        memcpy(dst, m->verts.data(), bytes);
        gm.vb->Unlock();
    }
    gm.vertCount = (uint32_t)m->verts.size();
    gm.srcPtr = m->verts.data();
    if (!m->texturePath.empty()) gm.tex = LoadPngTextureD3D9(dev, m->texturePath);
    return &gm;
}

void BuildUe3ViewProj(const float eye[3], const int rot[3], float fovDeg, float aspect, float zn, float zf,
                      D3DMATRIX& outView, D3DMATRIX& outProj)
{
    const float kToRad = 6.28318530718f / 65536.0f;
    const float p = (float)rot[0] * kToRad;
    const float y = (float)rot[1] * kToRad;
    const float r = (float)rot[2] * kToRad;
    const float cp = cosf(p), sp = sinf(p);
    const float cy = cosf(y), sy = sinf(y);
    const float cr = cosf(r), sr = sinf(r);

    // UE3 LH Z-up basis: Forward (+X), Right (+Y), Up (+Z)
    float fx = cp * cy, fy = cp * sy, fz = sp;
    float rx = sr * sp * cy - cr * sy, ry = sr * sp * sy + cr * cy, rz = -sr * cp;
    float ux = -(cr * sp * cy + sr * sy), uy = cy * sr - cr * sp * sy, uz = cr * cp;

    memset(&outView, 0, sizeof(outView));
    outView._11 = rx; outView._12 = ux; outView._13 = fx; outView._14 = 0.0f;
    outView._21 = ry; outView._22 = uy; outView._23 = fy; outView._24 = 0.0f;
    outView._31 = rz; outView._32 = uz; outView._33 = fz; outView._34 = 0.0f;
    outView._41 = -(eye[0] * rx + eye[1] * ry + eye[2] * rz);
    outView._42 = -(eye[0] * ux + eye[1] * uy + eye[2] * uz);
    outView._43 = -(eye[0] * fx + eye[1] * fy + eye[2] * fz);
    outView._44 = 1.0f;

    float halfFovX = (fovDeg > 10.0f && fovDeg < 170.0f ? fovDeg : 90.0f) * 0.5f * 0.0174532925f;
    float sx = 1.0f / tanf(halfFovX);
    float syP = sx * (aspect > 0.1f ? aspect : 1.7777f);
    memset(&outProj, 0, sizeof(outProj));
    outProj._11 = sx;
    outProj._22 = syP;
    outProj._33 = zf / (zf - zn);
    outProj._34 = 1.0f;
    outProj._43 = -zn * zf / (zf - zn);
}

} // namespace

bool SdkHasActiveRenderInstances()
{
    return SdkHasActiveCharacterMod();
}

void SdkRenderNoteSceneSurfaces(IDirect3DSurface9* colorRT, IDirect3DSurface9* depthDS)
{
    (void)colorRT;
    if (!depthDS || g_sceneDS == depthDS) return;
    D3DSURFACE_DESC dd = {};
    if (FAILED(depthDS->GetDesc(&dd))) return;
    if (dd.Width < 640 || dd.Height < 480) return;
    if (!g_sceneDS || (dd.Width >= g_sceneDSW && dd.Height >= g_sceneDSH)) {
        if (g_sceneDS) g_sceneDS->Release();
        g_sceneDS = depthDS;
        g_sceneDS->AddRef();
        g_sceneDSW = dd.Width;
        g_sceneDSH = dd.Height;
    }
}

void SdkRenderWorld3D(IDirect3DDevice9* dev)
{
    if (!dev) return;
    static std::vector<SdkRenderInstance> insts;
    SdkCollectRenderInstances(insts);
    if (insts.empty()) return;

    float eye[3] = {}, fov = 90.0f, zn = 30.0f;
    int rot[3] = {};
    if (!CameraGetDrawPov(eye, rot, fov, zn)) return;

    IDirect3DSurface9* curRT = nullptr;
    D3DSURFACE_DESC curDesc = {};
    if (FAILED(dev->GetRenderTarget(0, &curRT)) || !curRT) return;
    const bool gotRTDesc = SUCCEEDED(curRT->GetDesc(&curDesc));
    curRT->Release();
    if (!gotRTDesc || curDesc.Width < 64 || curDesc.Height < 64) return;

    if (!g_stateBlock) dev->CreateStateBlock(D3DSBT_ALL, &g_stateBlock);
    if (g_stateBlock) g_stateBlock->Capture();

    D3DVIEWPORT9 fullVp = { 0, 0, curDesc.Width, curDesc.Height, 0.0f, 1.0f };
    dev->SetViewport(&fullVp);

    IDirect3DSurface9* prevDS = nullptr;
    HRESULT hrPrevDS = dev->GetDepthStencilSurface(&prevDS);
    const bool haveMatchDepth = (g_sceneDS && curDesc.Width == g_sceneDSW && curDesc.Height == g_sceneDSH);
    if (haveMatchDepth) dev->SetDepthStencilSurface(g_sceneDS);

    float aspect = (curDesc.Height > 0) ? ((float)curDesc.Width / (float)curDesc.Height) : 1.7777f;

    D3DMATRIX mView, mProj;
    BuildUe3ViewProj(eye, rot, fov, aspect, zn > 5.0f ? zn : 30.0f, 100000.0f, mView, mProj);

    dev->SetVertexShader(nullptr);
    dev->SetPixelShader(nullptr);
    dev->SetTransform(D3DTS_VIEW, &mView);
    dev->SetTransform(D3DTS_PROJECTION, &mProj);
    dev->SetRenderState(D3DRS_ZENABLE, haveMatchDepth ? TRUE : FALSE);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, haveMatchDepth ? TRUE : FALSE);
    dev->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
    dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0x0Fu);
    dev->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_CLIPPING, TRUE);
    dev->SetRenderState(D3DRS_SPECULARENABLE, FALSE);
    dev->SetRenderState(D3DRS_LIGHTING, TRUE);
    dev->SetRenderState(D3DRS_AMBIENT, D3DCOLOR_XRGB(90, 125, 135));
    dev->SetRenderState(D3DRS_NORMALIZENORMALS, TRUE);
    dev->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    dev->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);

    D3DLIGHT9 sun = {};
    sun.Type = D3DLIGHT_DIRECTIONAL;
    sun.Diffuse = { 0.92f, 0.98f, 1.0f, 1.0f };
    sun.Ambient = { 0.30f, 0.42f, 0.46f, 1.0f };
    sun.Direction = { 0.45f, 0.35f, -0.82f };
    dev->SetLight(0, &sun);
    dev->LightEnable(0, TRUE);

    D3DMATERIAL9 mat = {};
    mat.Diffuse = { 0.85f, 0.96f, 0.96f, 1.0f };
    mat.Ambient = { 0.50f, 0.68f, 0.72f, 1.0f };
    dev->SetMaterial(&mat);
    dev->SetFVF(kSdkFvf);

    uint32_t totalTris = 0;
    for (const auto& inst : insts) {
        GpuMesh* gm = EnsureGpuMesh(dev, inst.mesh.get());
        if (!gm || !gm->vb || gm->vertCount < 3) continue;
        D3DMATRIX mWorld;
        memcpy(&mWorld, inst.worldMat, sizeof(mWorld));
        dev->SetTransform(D3DTS_WORLD, &mWorld);
        dev->SetTexture(0, gm->tex);
        dev->SetTextureStageState(0, D3DTSS_COLOROP, gm->tex ? D3DTOP_MODULATE : D3DTOP_SELECTARG2);
        dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
        dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
        dev->SetStreamSource(0, gm->vb, 0, sizeof(SdkVertex));
        dev->DrawPrimitive(D3DPT_TRIANGLELIST, 0, gm->vertCount / 3);
        totalTris += gm->vertCount / 3;
    }

    if (!g_loggedDraw && totalTris > 0) {
        g_loggedDraw = true;
        Log("sdk_render: drew %u custom 3D triangles in D3D9 world space (stereo/flat Z-tested)", totalTris);
    }

    if (haveMatchDepth) dev->SetDepthStencilSurface(SUCCEEDED(hrPrevDS) ? prevDS : nullptr);
    if (prevDS) prevDS->Release();
    if (g_stateBlock) g_stateBlock->Apply();
}

void SdkRenderBeforeReset()
{
    if (g_stateBlock) { g_stateBlock->Release(); g_stateBlock = nullptr; }
    if (g_sceneDS) { g_sceneDS->Release(); g_sceneDS = nullptr; }
    g_sceneDSW = 0;
    g_sceneDSH = 0;
}

void SdkRenderAfterReset()
{
    g_loggedDraw = false;
}
