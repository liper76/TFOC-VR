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

IDirect3DSurface9* g_sceneDS = nullptr;
UINT g_sceneDSW = 0;
UINT g_sceneDSH = 0;
IDirect3DStateBlock9* g_stateBlock = nullptr;
std::unordered_map<std::string, GpuMesh> g_gpuMeshes;
bool g_loggedDraw = false;
bool g_loggedFlameDraw = false;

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
    (void)colorRT;
    if (!depthDS) return;
    D3DSURFACE_DESC dd = {};
    if (FAILED(depthDS->GetDesc(&dd))) return;
    if (dd.Width < 640 || dd.Height < 480) return;
    if (g_sceneDS == depthDS) {
        g_sceneDSW = dd.Width;
        g_sceneDSH = dd.Height;
        return;
    }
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
    float flameOrg[3] = {}, flameDir[3] = {};
    const bool drawRemoteFlame = BodyGetRemoteBruticusFlamePose(flameOrg, flameDir);
    if (insts.empty() && !drawRemoteFlame) return;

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
        constexpr int kSegs = 14;
        FlameVert fv[512];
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
            for (int i = 0; i < kSegs && fn + 6 <= 512; ++i) {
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
        addCone(32.0f, 240.0f, 1600.0f, D3DCOLOR_ARGB(175, 255, 75, 10),  D3DCOLOR_ARGB(0, 175, 25, 0),  0.0f);
        addCone(20.0f, 145.0f, 1320.0f, D3DCOLOR_ARGB(215, 255, 145, 25), D3DCOLOR_ARGB(0, 235, 70, 5),  0.22f);
        addCone(10.0f, 65.0f,  950.0f,  D3DCOLOR_ARGB(245, 255, 245, 175), D3DCOLOR_ARGB(0, 255, 175, 40), 0.45f);

        auto addQuad = [&](float cx, float cy, float cz,
                           float ax, float ay, float az,
                           float bx, float by, float bz, D3DCOLOR col) {
            if (fn + 6 > 512) return;
            FlameVert v0 = { cx - ax - bx, cy - ay - by, cz - az - bz, col };
            FlameVert v1 = { cx + ax - bx, cy + ay - by, cz + az - bz, col };
            FlameVert v2 = { cx + ax + bx, cy + ay + by, cz + az + bz, col };
            FlameVert v3 = { cx - ax + bx, cy - ay + by, cz - az + bz, col };
            fv[fn++] = v0; fv[fn++] = v1; fv[fn++] = v2;
            fv[fn++] = v0; fv[fn++] = v2; fv[fn++] = v3;
        };
        for (int k = 0; k < 8; ++k) {
            float frac = fmodf(t * 0.14f + (float)k * 0.125f, 1.0f);
            float dist = 35.0f + frac * 1450.0f;
            float rad = 28.0f + frac * 105.0f;
            float fade = (frac < 0.12f) ? (frac / 0.12f) : (1.0f - (frac - 0.12f) / 0.88f);
            if (fade < 0.0f) fade = 0.0f;
            int alpha = (int)(fade * 225.0f);
            int gcol = (int)(245.0f - frac * 165.0f);
            int bcol = (int)(160.0f * (1.0f - frac) * (1.0f - frac));
            D3DCOLOR fcol = D3DCOLOR_ARGB(alpha, 255, gcol, bcol);
            float swirl = frac * 4.5f + (float)k * 1.1f;
            float latR = sinf(swirl) * (12.0f + frac * 34.0f);
            float latV = cosf(swirl * 0.85f) * (12.0f + frac * 34.0f);
            float cx = flameOrg[0] + fx * dist + rx * latR + vx * latV;
            float cy = flameOrg[1] + fy * dist + ry * latR + vy * latV;
            float cz = flameOrg[2] + fz * dist + rz * latR + vz * latV;
            addQuad(cx, cy, cz, rx * rad, ry * rad, rz * rad, vx * rad, vy * rad, vz * rad, fcol);
            addQuad(cx, cy, cz, fx * rad, fy * rad, fz * rad, rx * rad, ry * rad, rz * rad, fcol);
            addQuad(cx, cy, cz, fx * rad, fy * rad, fz * rad, vx * rad, vy * rad, vz * rad, fcol);
        }

        D3DMATRIX mId = {};
        mId._11 = mId._22 = mId._33 = mId._44 = 1.0f;
        dev->SetTransform(D3DTS_WORLD, &mId);
        dev->SetTexture(0, nullptr);
        dev->SetRenderState(D3DRS_LIGHTING, FALSE);
        dev->SetRenderState(D3DRS_SHADEMODE, D3DSHADE_GOURAUD);
        dev->SetRenderState(D3DRS_ZENABLE, haveMatchDepth ? TRUE : FALSE);
        dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
        dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
        dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
        dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ONE);
        dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
        dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
        dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
        dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
        dev->SetFVF(D3DFVF_XYZ | D3DFVF_DIFFUSE);
        dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, (UINT)(fn / 3), fv, sizeof(FlameVert));
        if (!g_loggedFlameDraw) {
            g_loggedFlameDraw = true;
            Log("sdk_render: drawing remote Bruticus 3D flame jet (rt=%ux%u dsMatch=%d org=%.0f,%.0f,%.0f)",
                curDesc.Width, curDesc.Height, haveMatchDepth ? 1 : 0, flameOrg[0], flameOrg[1], flameOrg[2]);
        }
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
    g_loggedFlameDraw = false;
}
