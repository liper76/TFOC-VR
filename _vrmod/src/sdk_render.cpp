#include "sdk_render.h"
#include "sdk_mods.h"
#include "common.h"
#include <wincodec.h>
#include <math.h>
#include <string.h>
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

IDirect3DSurface9* g_sceneRT = nullptr;
IDirect3DSurface9* g_sceneDS = nullptr;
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

    IWICImagingFactory* fac = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fac))) || !fac) return nullptr;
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

void SdkRenderNoteSceneSurfaces(IDirect3DSurface9* colorRT, IDirect3DSurface9* depthDS)
{
    if (colorRT && depthDS) {
        g_sceneRT = colorRT;
        g_sceneDS = depthDS;
    }
}

void SdkRenderWorld3D(IDirect3DDevice9* dev)
{
    if (!dev) return;
    static std::vector<SdkRenderInstance> insts;
    SdkCollectRenderInstances(insts);
    float flameOrg[3] = {}, flameDir[3] = {};
    const bool drawRemoteFlame = BodyGetRemoteBruticusFlamePose(flameOrg, flameDir);
    if (insts.empty() && !drawRemoteFlame) return;

    float eye[3] = {}, fov = 90.0f, zn = 30.0f;
    int rot[3] = {};
    if (!CameraGetDrawPov(eye, rot, fov, zn)) return;

    if (!g_stateBlock) dev->CreateStateBlock(D3DSBT_ALL, &g_stateBlock);
    if (g_stateBlock) g_stateBlock->Capture();

    if (g_sceneRT) dev->SetRenderTarget(0, g_sceneRT);
    if (g_sceneDS) dev->SetDepthStencilSurface(g_sceneDS);

    D3DVIEWPORT9 vp = {};
    dev->GetViewport(&vp);
    float aspect = (vp.Height > 0) ? ((float)vp.Width / (float)vp.Height) : 1.7777f;

    D3DMATRIX mView, mProj;
    BuildUe3ViewProj(eye, rot, fov, aspect, zn > 5.0f ? zn : 30.0f, 100000.0f, mView, mProj);

    dev->SetVertexShader(nullptr);
    dev->SetPixelShader(nullptr);
    dev->SetTransform(D3DTS_VIEW, &mView);
    dev->SetTransform(D3DTS_PROJECTION, &mProj);
    dev->SetRenderState(D3DRS_ZENABLE, TRUE);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
    dev->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    dev->SetRenderState(D3DRS_LIGHTING, TRUE);
    dev->SetRenderState(D3DRS_AMBIENT, D3DCOLOR_XRGB(90, 125, 135));
    dev->SetRenderState(D3DRS_NORMALIZENORMALS, TRUE);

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
        GpuMesh* gm = EnsureGpuMesh(dev, inst.mesh);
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

    if (drawRemoteFlame) {
        struct FlameVert { float x, y, z; D3DCOLOR col; };
        constexpr int kSegs = 12;
        FlameVert fv[2 * kSegs * 3 * 2];
        int fn = 0;
        float dl = sqrtf(flameDir[0] * flameDir[0] + flameDir[1] * flameDir[1] + flameDir[2] * flameDir[2]);
        float fx = dl > 1e-4f ? flameDir[0] / dl : 1.0f;
        float fy = dl > 1e-4f ? flameDir[1] / dl : 0.0f;
        float fz = dl > 1e-4f ? flameDir[2] / dl : 0.0f;
        float ux = (fabsf(fz) < 0.9f) ? 0.0f : 1.0f;
        float uy = 0.0f;
        float uz = (fabsf(fz) < 0.9f) ? 1.0f : 0.0f;
        float rx = fy * uz - fz * uy, ry = fz * ux - fx * uz, rz = fx * uy - fy * ux;
        float rl = sqrtf(rx * rx + ry * ry + rz * rz);
        if (rl > 1e-4f) { rx /= rl; ry /= rl; rz /= rl; }
        float vx = ry * fz - rz * fy, vy = rz * fx - rx * fz, vz = rx * fy - ry * fx;

        const float t = (float)GetTickCount() * 0.018f;
        auto addCone = [&](float r0, float r1, float len, D3DCOLOR c0, D3DCOLOR c1, float spinOff) {
            for (int i = 0; i < kSegs; ++i) {
                float a0 = ((float)i / kSegs) * 6.2831853f + t * 0.45f + spinOff;
                float a1 = ((float)(i + 1) / kSegs) * 6.2831853f + t * 0.45f + spinOff;
                float wob0 = 1.0f + 0.16f * sinf(t * 2.3f + (float)i * 1.7f);
                float wob1 = 1.0f + 0.16f * sinf(t * 2.3f + (float)(i + 1) * 1.7f);
                float cA0 = cosf(a0), sA0 = sinf(a0), cA1 = cosf(a1), sA1 = sinf(a1);
                FlameVert p00 = { flameOrg[0] + (rx * cA0 + vx * sA0) * r0,
                                  flameOrg[1] + (ry * cA0 + vy * sA0) * r0,
                                  flameOrg[2] + (rz * cA0 + vz * sA0) * r0, c0 };
                FlameVert p01 = { flameOrg[0] + (rx * cA1 + vx * sA1) * r0,
                                  flameOrg[1] + (ry * cA1 + vy * sA1) * r0,
                                  flameOrg[2] + (rz * cA1 + vz * sA1) * r0, c0 };
                FlameVert p10 = { flameOrg[0] + fx * len + (rx * cA0 + vx * sA0) * (r1 * wob0),
                                  flameOrg[1] + fy * len + (ry * cA0 + vy * sA0) * (r1 * wob0),
                                  flameOrg[2] + fz * len + (rz * cA0 + vz * sA0) * (r1 * wob0), c1 };
                FlameVert p11 = { flameOrg[0] + fx * len + (rx * cA1 + vx * sA1) * (r1 * wob1),
                                  flameOrg[1] + fy * len + (ry * cA1 + vy * sA1) * (r1 * wob1),
                                  flameOrg[2] + fz * len + (rz * cA1 + vz * sA1) * (r1 * wob1), c1 };
                fv[fn++] = p00; fv[fn++] = p01; fv[fn++] = p10;
                fv[fn++] = p01; fv[fn++] = p11; fv[fn++] = p10;
            }
        };
        addCone(24.0f, 195.0f, 1550.0f, D3DCOLOR_ARGB(170, 255, 95, 15), D3DCOLOR_ARGB(0, 180, 30, 0), 0.0f);
        addCone(12.0f, 88.0f, 1080.0f, D3DCOLOR_ARGB(235, 255, 235, 145), D3DCOLOR_ARGB(0, 255, 145, 25), 0.25f);

        D3DMATRIX mId = {};
        mId._11 = mId._22 = mId._33 = mId._44 = 1.0f;
        dev->SetTransform(D3DTS_WORLD, &mId);
        dev->SetTexture(0, nullptr);
        dev->SetRenderState(D3DRS_LIGHTING, FALSE);
        dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
        dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
        dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE);
        dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ONE);
        dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
        dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
        dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
        dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
        dev->SetFVF(D3DFVF_XYZ | D3DFVF_DIFFUSE);
        dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, (UINT)(fn / 3), fv, sizeof(FlameVert));
    }

    if (!g_loggedDraw && totalTris > 0) {
        g_loggedDraw = true;
        Log("sdk_render: drew %u custom 3D triangles in D3D9 world space (stereo/flat Z-tested)", totalTris);
    }

    if (g_stateBlock) g_stateBlock->Apply();
}

void SdkRenderBeforeReset()
{
    if (g_stateBlock) { g_stateBlock->Release(); g_stateBlock = nullptr; }
    g_sceneRT = nullptr;
    g_sceneDS = nullptr;
}

void SdkRenderAfterReset()
{
    g_loggedDraw = false;
}
