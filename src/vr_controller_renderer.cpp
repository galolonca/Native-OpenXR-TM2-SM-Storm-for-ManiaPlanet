#include "vr_controller_renderer.h"
#include "vr_controller_mesh_data.h"
#include "vr_hand_mesh_data.h"
#include "d3d11_hook.h"
#include "log.h"

#include <d3dcompiler.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace {

constexpr float kPi = 3.14159265358979323846f;

const char* g_ctrlVS = R"(
cbuffer CtrlCB : register(b0) {
    row_major float4x4 g_mvp;
    row_major float4x4 g_world;
    float4 g_tint;
    float4 g_eyePos;
    float4 g_lightAndEmissive;
};
struct VSIn {
    float3 pos    : POSITION;
    float3 normal : NORMAL;
    float4 col    : COLOR;
};
struct VSOut {
    float4 pos     : SV_Position;
    float3 normalW : TEXCOORD0;
    float3 posW    : TEXCOORD1;
    float4 col     : COLOR;
};
VSOut main(VSIn v) {
    VSOut o;
    float4 wp = mul(g_world, float4(v.pos, 1.0f));
    o.pos = mul(g_mvp, float4(v.pos, 1.0f));
    o.normalW = normalize(mul((float3x3)g_world, v.normal));
    o.posW = wp.xyz;
    o.col = v.col * g_tint;
    return o;
}
)";

const char* g_ctrlPS = R"(
cbuffer CtrlCB : register(b0) {
    row_major float4x4 g_mvp;
    row_major float4x4 g_world;
    float4 g_tint;
    float4 g_eyePos;
    float4 g_lightAndEmissive;
};
struct PSIn {
    float4 pos     : SV_Position;
    float3 normalW : TEXCOORD0;
    float3 posW    : TEXCOORD1;
    float4 col     : COLOR;
};
float4 main(PSIn i) : SV_Target {
    float a = saturate(i.col.a);
    if (g_lightAndEmissive.w > 0.5f) {
        return float4(saturate(i.col.rgb) * a, a);
    }

    float3 n = normalize(i.normalW);
    float3 lKey = normalize(g_lightAndEmissive.xyz);
    float3 lFill = normalize(float3(-0.6f, -0.35f, 0.72f));
    float3 viewDir = normalize(g_eyePos.xyz - i.posW);

    float ndlKey = saturate(dot(n, lKey));
    float ndlFill = saturate(dot(n, lFill));
    float hemi = 0.5f + 0.5f * n.y;
    float rim = pow(1.0f - saturate(dot(n, viewDir)), 2.5f);

    float3 halfVec = normalize(lKey + viewDir);
    float spec = pow(saturate(dot(n, halfVec)), 28.0f) * 0.22f;

    float3 light = float3(0.18f, 0.21f, 0.27f) * (0.65f + 0.35f * hemi)
                 + float3(0.95f, 0.96f, 1.00f) * (ndlKey * 0.85f)
                 + float3(0.32f, 0.45f, 0.65f) * (ndlFill * 0.32f);

    float3 lit = i.col.rgb * light
               + float3(0.10f, 0.14f, 0.20f) * (rim * 0.35f)
               + float3(spec, spec, spec);

    return float4(saturate(lit) * a, a);
}
)";

struct CtrlVertex {
    float px, py, pz;
    float nx, ny, nz;
    float r, g, b, a;
};
static_assert(sizeof(CtrlVertex) == 40, "CtrlVertex size mismatch");

struct CtrlCB {
    float mvp[4][4];
    float world[4][4];
    float tint[4];
    float eyePos[4];
    float lightAndEmissive[4];
};
static_assert(sizeof(CtrlCB) == 176, "CtrlCB size mismatch");

struct Vec3 {
    float x, y, z;
};

struct Mat4 {
    float m[4][4];
};

Vec3 operator+(const Vec3& a, const Vec3& b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
Vec3 operator-(const Vec3& a, const Vec3& b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
Vec3 operator*(const Vec3& a, float s)       { return { a.x * s, a.y * s, a.z * s }; }

float Dot(const Vec3& a, const Vec3& b) {
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

Vec3 Cross(const Vec3& a, const Vec3& b) {
    return {
        a.y * b.z - a.z * b.y,
        a.z * b.x - a.x * b.z,
        a.x * b.y - a.y * b.x
    };
}

Vec3 Normalize(const Vec3& v, const Vec3& fallback = { 0.0f, 1.0f, 0.0f }) {
    float n2 = Dot(v, v);
    if (n2 < 1e-10f) return fallback;
    float inv = 1.0f / std::sqrt(n2);
    return { v.x * inv, v.y * inv, v.z * inv };
}

XrQuaternionf NormalizeQuat(const XrQuaternionf& q) {
    float n2 = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
    if (n2 < 1e-10f) return { 0.0f, 0.0f, 0.0f, 1.0f };
    float inv = 1.0f / std::sqrt(n2);
    return { q.x * inv, q.y * inv, q.z * inv, q.w * inv };
}

XrQuaternionf MulQuat(const XrQuaternionf& a, const XrQuaternionf& b) {
    return {
        a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
        a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
        a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
        a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z
    };
}

XrQuaternionf QuatFromAxisAngle(Vec3 axis, float rad) {
    Vec3 u = Normalize(axis, { 0.0f, 1.0f, 0.0f });
    float h = 0.5f * rad;
    float s = std::sin(h);
    return { u.x * s, u.y * s, u.z * s, std::cos(h) };
}

Vec3 RotateVec(const XrQuaternionf& qIn, const Vec3& v) {
    XrQuaternionf q = NormalizeQuat(qIn);
    Vec3 u{ q.x, q.y, q.z };
    Vec3 t = Cross(u, v) * 2.0f;
    return v + (t * q.w) + Cross(u, t);
}

Mat4 IdentityMat4() {
    Mat4 r{};
    r.m[0][0] = r.m[1][1] = r.m[2][2] = r.m[3][3] = 1.0f;
    return r;
}

Mat4 MulMat4(const Mat4& a, const Mat4& b) {
    Mat4 r{};
    for (int i = 0; i < 4; ++i) {
        for (int j = 0; j < 4; ++j) {
            r.m[i][j] = a.m[i][0] * b.m[0][j] +
                        a.m[i][1] * b.m[1][j] +
                        a.m[i][2] * b.m[2][j] +
                        a.m[i][3] * b.m[3][j];
        }
    }
    return r;
}

Mat4 BuildModelMatrix(const Vec3& pos, const XrQuaternionf& q, const Vec3& scale = { 1.0f, 1.0f, 1.0f }) {
    Vec3 r = RotateVec(q, { 1.0f, 0.0f, 0.0f }) * scale.x;
    Vec3 u = RotateVec(q, { 0.0f, 1.0f, 0.0f }) * scale.y;
    Vec3 b = RotateVec(q, { 0.0f, 0.0f, 1.0f }) * scale.z;

    Mat4 out = IdentityMat4();
    out.m[0][0] = r.x; out.m[0][1] = u.x; out.m[0][2] = b.x; out.m[0][3] = pos.x;
    out.m[1][0] = r.y; out.m[1][1] = u.y; out.m[1][2] = b.y; out.m[1][3] = pos.y;
    out.m[2][0] = r.z; out.m[2][1] = u.z; out.m[2][2] = b.z; out.m[2][3] = pos.z;
    return out;
}

Mat4 BuildViewMatrix(const XrPosef& eyePose) {
    Vec3 pos{ eyePose.position.x, eyePose.position.y, eyePose.position.z };
    Vec3 r = RotateVec(eyePose.orientation, { 1.0f, 0.0f, 0.0f });
    Vec3 u = RotateVec(eyePose.orientation, { 0.0f, 1.0f, 0.0f });
    Vec3 b = RotateVec(eyePose.orientation, { 0.0f, 0.0f, 1.0f });

    Mat4 out = IdentityMat4();
    out.m[0][0] = r.x; out.m[0][1] = r.y; out.m[0][2] = r.z; out.m[0][3] = -Dot(r, pos);
    out.m[1][0] = u.x; out.m[1][1] = u.y; out.m[1][2] = u.z; out.m[1][3] = -Dot(u, pos);
    out.m[2][0] = b.x; out.m[2][1] = b.y; out.m[2][2] = b.z; out.m[2][3] = -Dot(b, pos);
    return out;
}

Mat4 BuildProjectionMatrix(const XrFovf& fov, float nearZ = 0.02f, float farZ = 50.0f) {
    float tanL = std::tan(fov.angleLeft);
    float tanR = std::tan(fov.angleRight);
    float tanB = std::tan(fov.angleDown);
    float tanT = std::tan(fov.angleUp);

    float invW = 1.0f / (std::max)(tanR - tanL, 1e-4f);
    float invH = 1.0f / (std::max)(tanT - tanB, 1e-4f);

    Mat4 p{};
    p.m[0][0] = 2.0f * invW;
    p.m[0][2] = (tanR + tanL) * invW;

    p.m[1][1] = 2.0f * invH;
    p.m[1][2] = (tanT + tanB) * invH;

    p.m[2][2] = -farZ / (farZ - nearZ);
    p.m[2][3] = -(farZ * nearZ) / (farZ - nearZ);

    p.m[3][2] = -1.0f;
    return p;
}

float SrgbToLinear(float c) {
    c = std::clamp(c, 0.0f, 1.0f);
    return (c <= 0.04045f) ? (c / 12.92f) : std::pow((c + 0.055f) / 1.055f, 2.4f);
}

struct RGBA {
    float r, g, b, a;
};

RGBA SrgbColor(float r, float g, float b, float a = 1.0f) {
    return { SrgbToLinear(r), SrgbToLinear(g), SrgbToLinear(b), a };
}

struct MeshBuilder {
    std::vector<CtrlVertex> verts;
    std::vector<uint32_t> indices;

    uint32_t BeginRange() const {
        return static_cast<uint32_t>(indices.size());
    }

    void EndRange(uint32_t start, uint32_t& outStart, uint32_t& outCount) const {
        outStart = start;
        outCount = static_cast<uint32_t>(indices.size()) - start;
    }

    uint32_t AddVertex(const Vec3& p, const Vec3& n, const RGBA& col) {
        Vec3 nn = Normalize(n, { 0.0f, 1.0f, 0.0f });
        uint32_t idx = static_cast<uint32_t>(verts.size());
        verts.push_back({ p.x, p.y, p.z, nn.x, nn.y, nn.z, col.r, col.g, col.b, col.a });
        return idx;
    }

    void AddTri(uint32_t a, uint32_t b, uint32_t c, bool flipWinding = false) {
        indices.push_back(a);
        if (flipWinding) {
            indices.push_back(c);
            indices.push_back(b);
        } else {
            indices.push_back(b);
            indices.push_back(c);
        }
    }

    void AddQuad(uint32_t a, uint32_t b, uint32_t c, uint32_t d, bool flipWinding = false) {
        AddTri(a, b, c, flipWinding);
        AddTri(a, c, d, flipWinding);
    }

    void AddTransformedLoft(const std::vector<Vec3>& ringPosList,
                            const Mat4& xform,
                            bool closedBottom, bool closedTop,
                            const RGBA& col,
                            bool flipWinding = false) {
        // Not used directly; specialized loft helper handles smooth normals cleanly.
        (void)ringPosList; (void)xform; (void)closedBottom; (void)closedTop; (void)col; (void)flipWinding;
    }
};

Vec3 TransformPoint(const Vec3& p, const Vec3& origin, const XrQuaternionf& q) {
    return origin + RotateVec(q, p);
}

void AppendTaperedCylinder(MeshBuilder& mb,
                           const Vec3& origin, const XrQuaternionf& q,
                           float rBotX, float rBotZ, float rTopX, float rTopZ,
                           float yBot, float yTop,
                           int segs, bool capBot, bool capTop,
                           const RGBA& col,
                           bool mirrorX = false) {
    const float sx = mirrorX ? -1.0f : 1.0f;
    const float dy = yTop - yBot;
    const float avgDr = 0.5f * ((rTopX - rBotX) + (rTopZ - rBotZ));
    const float slopeLen = std::sqrt(dy * dy + avgDr * avgDr);
    const float nrScale = (slopeLen > 1e-5f) ? (dy / slopeLen) : 1.0f;
    const float nyVal   = (slopeLen > 1e-5f) ? (-avgDr / slopeLen) : 0.0f;

    std::vector<uint32_t> botRing(segs + 1);
    std::vector<uint32_t> topRing(segs + 1);

    for (int i = 0; i <= segs; ++i) {
        float ang = (2.0f * kPi * static_cast<float>(i)) / static_cast<float>(segs);
        float cs = std::cos(ang);
        float sn = std::sin(ang);

        Vec3 pb = TransformPoint({ sx * rBotX * cs, yBot, rBotZ * sn }, origin, q);
        Vec3 pt = TransformPoint({ sx * rTopX * cs, yTop, rTopZ * sn }, origin, q);

        Vec3 nLocal = Normalize({
            sx * (cs / (std::max)(0.5f * (rBotX + rTopX), 1e-4f)) * nrScale,
            nyVal,
            (sn / (std::max)(0.5f * (rBotZ + rTopZ), 1e-4f)) * nrScale
        }, { 0.0f, 1.0f, 0.0f });
        Vec3 nW = RotateVec(q, nLocal);

        botRing[i] = mb.AddVertex(pb, nW, col);
        topRing[i] = mb.AddVertex(pt, nW, col);
    }

    for (int i = 0; i < segs; ++i) {
        mb.AddQuad(botRing[i], botRing[i + 1], topRing[i + 1], topRing[i], !mirrorX);
    }

    if (capBot) {
        Vec3 cPos = TransformPoint({ 0.0f, yBot, 0.0f }, origin, q);
        Vec3 cNorm = RotateVec(q, { 0.0f, -1.0f, 0.0f });
        uint32_t cIdx = mb.AddVertex(cPos, cNorm, col);
        uint32_t prevIdx = 0;
        for (int i = 0; i <= segs; ++i) {
            float ang = (2.0f * kPi * static_cast<float>(i)) / static_cast<float>(segs);
            Vec3 p = TransformPoint({ sx * rBotX * std::cos(ang), yBot, rBotZ * std::sin(ang) }, origin, q);
            uint32_t cur = mb.AddVertex(p, cNorm, col);
            if (i > 0) {
                mb.AddTri(cIdx, prevIdx, cur, mirrorX);
            }
            prevIdx = cur;
        }
    }

    if (capTop) {
        Vec3 cPos = TransformPoint({ 0.0f, yTop, 0.0f }, origin, q);
        Vec3 cNorm = RotateVec(q, { 0.0f, 1.0f, 0.0f });
        uint32_t cIdx = mb.AddVertex(cPos, cNorm, col);
        uint32_t prevIdx = 0;
        for (int i = 0; i <= segs; ++i) {
            float ang = (2.0f * kPi * static_cast<float>(i)) / static_cast<float>(segs);
            Vec3 p = TransformPoint({ sx * rTopX * std::cos(ang), yTop, rTopZ * std::sin(ang) }, origin, q);
            uint32_t cur = mb.AddVertex(p, cNorm, col);
            if (i > 0) {
                mb.AddTri(cIdx, prevIdx, cur, !mirrorX);
            }
            prevIdx = cur;
        }
    }
}

void AppendSphere(MeshBuilder& mb,
                  const Vec3& origin,
                  float radius,
                  int stacks, int slices,
                  const RGBA& col) {
    const int stride = slices + 1;
    std::vector<uint32_t> grid(static_cast<size_t>((stacks + 1) * stride));
    for (int i = 0; i <= stacks; ++i) {
        float phi = kPi * static_cast<float>(i) / static_cast<float>(stacks);
        float sp = std::sin(phi);
        float cp = std::cos(phi);
        for (int j = 0; j <= slices; ++j) {
            float theta = 2.0f * kPi * static_cast<float>(j) / static_cast<float>(slices);
            Vec3 n{ sp * std::cos(theta), cp, sp * std::sin(theta) };
            grid[static_cast<size_t>(i * stride + j)] = mb.AddVertex(origin + n * radius, n, col);
        }
    }
    for (int i = 0; i < stacks; ++i) {
        for (int j = 0; j < slices; ++j) {
            uint32_t a = grid[static_cast<size_t>(i * stride + j)];
            uint32_t b = grid[static_cast<size_t>((i + 1) * stride + j)];
            uint32_t c = grid[static_cast<size_t>((i + 1) * stride + (j + 1))];
            uint32_t d = grid[static_cast<size_t>(i * stride + (j + 1))];
            mb.AddQuad(a, b, c, d, true);
        }
    }
}

void AppendTorusArcXY(MeshBuilder& mb,
                      float majorR, float tubeR,
                      float uStart, float uEnd,
                      int uSegs, int vSegs,
                      const RGBA& col) {
    const int stride = vSegs + 1;
    std::vector<uint32_t> grid(static_cast<size_t>((uSegs + 1) * stride));
    for (int i = 0; i <= uSegs; ++i) {
        float u = uStart + (uEnd - uStart) * (static_cast<float>(i) / static_cast<float>(uSegs));
        Vec3 eR{ std::cos(u), std::sin(u), 0.0f };
        for (int j = 0; j <= vSegs; ++j) {
            float v = 2.0f * kPi * static_cast<float>(j) / static_cast<float>(vSegs);
            Vec3 n = eR * std::cos(v) + Vec3{ 0.0f, 0.0f, std::sin(v) };
            Vec3 p = eR * majorR + n * tubeR;
            grid[static_cast<size_t>(i * stride + j)] = mb.AddVertex(p, n, col);
        }
    }
    for (int i = 0; i < uSegs; ++i) {
        for (int j = 0; j < vSegs; ++j) {
            uint32_t a = grid[static_cast<size_t>(i * stride + j)];
            uint32_t b = grid[static_cast<size_t>((i + 1) * stride + j)];
            uint32_t c = grid[static_cast<size_t>((i + 1) * stride + (j + 1))];
            uint32_t d = grid[static_cast<size_t>(i * stride + (j + 1))];
            mb.AddQuad(a, b, c, d, false);
        }
    }
}

void AppendSpokeBar(MeshBuilder& mb,
                    const Vec3& p0, const Vec3& p1,
                    float halfW, float halfH,
                    const RGBA& col) {
    Vec3 dir = Normalize(p1 - p0, { 1.0f, 0.0f, 0.0f });
    Vec3 upRef{ 0.0f, 0.0f, 1.0f };
    Vec3 side = Normalize(Cross(upRef, dir), { 0.0f, 1.0f, 0.0f });
    Vec3 up = Normalize(Cross(dir, side), { 0.0f, 0.0f, 1.0f });

    auto addFace = [&](const Vec3& c0, const Vec3& c1, const Vec3& c2, const Vec3& c3, const Vec3& n) {
        uint32_t i0 = mb.AddVertex(c0, n, col);
        uint32_t i1 = mb.AddVertex(c1, n, col);
        uint32_t i2 = mb.AddVertex(c2, n, col);
        uint32_t i3 = mb.AddVertex(c3, n, col);
        // Ensure CCW matches outward normal
        bool flip = (Dot(Cross(c1 - c0, c2 - c0), n) < 0.0f);
        mb.AddQuad(i0, i1, i2, i3, flip);
    };

    Vec3 a00 = p0 - side * halfW - up * halfH;
    Vec3 a10 = p0 + side * halfW - up * halfH;
    Vec3 a11 = p0 + side * halfW + up * halfH;
    Vec3 a01 = p0 - side * halfW + up * halfH;

    Vec3 b00 = p1 - side * halfW - up * halfH;
    Vec3 b10 = p1 + side * halfW - up * halfH;
    Vec3 b11 = p1 + side * halfW + up * halfH;
    Vec3 b01 = p1 - side * halfW + up * halfH;

    addFace(a01, a11, b11, b01, up);
    addFace(b00, b10, a10, a00, up * -1.0f);
    addFace(a10, b10, b11, a11, side);
    addFace(b00, a00, a01, b01, side * -1.0f);
    addFace(a00, a10, a11, a01, dir * -1.0f);
    addFace(b00, b01, b11, b10, dir);
}

class VRCtrlStateBackup {
public:
    explicit VRCtrlStateBackup(ID3D11DeviceContext* ctx) : m_ctx(ctx) {
        if (!m_ctx) return;
        m_ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, m_rtvs, &m_dsv);
        m_ctx->RSGetViewports(&m_numViewports, m_viewports);
        m_ctx->RSGetState(&m_rs);
        m_ctx->OMGetBlendState(&m_blend, m_blendFactor, &m_sampleMask);
        m_ctx->OMGetDepthStencilState(&m_dss, &m_stencilRef);
        m_ctx->VSGetShader(&m_vs, nullptr, nullptr);
        m_ctx->PSGetShader(&m_ps, nullptr, nullptr);
        m_ctx->GSGetShader(&m_gs, nullptr, nullptr);
        m_ctx->HSGetShader(&m_hs, nullptr, nullptr);
        m_ctx->DSGetShader(&m_ds, nullptr, nullptr);
        m_ctx->IAGetInputLayout(&m_inputLayout);
        m_ctx->IAGetPrimitiveTopology(&m_topology);
        m_ctx->IAGetVertexBuffers(0, 1, &m_vb, &m_vbStride, &m_vbOffset);
        m_ctx->IAGetIndexBuffer(&m_ib, &m_ibFmt, &m_ibOffset);
        m_ctx->VSGetConstantBuffers(0, 1, &m_vsCb);
        m_ctx->PSGetConstantBuffers(0, 1, &m_psCb);
    }

    ~VRCtrlStateBackup() {
        if (!m_ctx) return;
        m_ctx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, m_rtvs, m_dsv);
        for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
            if (m_rtvs[i]) m_rtvs[i]->Release();
        }
        if (m_dsv) m_dsv->Release();

        m_ctx->RSSetViewports(m_numViewports, m_viewports);
        m_ctx->RSSetState(m_rs);
        if (m_rs) m_rs->Release();

        D3D11Hook::CallOriginalOMSetBlendState(m_ctx, m_blend, m_blendFactor, m_sampleMask);
        if (m_blend) m_blend->Release();

        m_ctx->OMSetDepthStencilState(m_dss, m_stencilRef);
        if (m_dss) m_dss->Release();

        m_ctx->VSSetShader(m_vs, nullptr, 0);
        if (m_vs) m_vs->Release();
        m_ctx->PSSetShader(m_ps, nullptr, 0);
        if (m_ps) m_ps->Release();
        m_ctx->GSSetShader(m_gs, nullptr, 0);
        if (m_gs) m_gs->Release();
        m_ctx->HSSetShader(m_hs, nullptr, 0);
        if (m_hs) m_hs->Release();
        m_ctx->DSSetShader(m_ds, nullptr, 0);
        if (m_ds) m_ds->Release();

        m_ctx->IASetInputLayout(m_inputLayout);
        if (m_inputLayout) m_inputLayout->Release();
        m_ctx->IASetPrimitiveTopology(m_topology);
        m_ctx->IASetVertexBuffers(0, 1, &m_vb, &m_vbStride, &m_vbOffset);
        if (m_vb) m_vb->Release();
        m_ctx->IASetIndexBuffer(m_ib, m_ibFmt, m_ibOffset);
        if (m_ib) m_ib->Release();

        m_ctx->VSSetConstantBuffers(0, 1, &m_vsCb);
        if (m_vsCb) m_vsCb->Release();
        m_ctx->PSSetConstantBuffers(0, 1, &m_psCb);
        if (m_psCb) m_psCb->Release();
    }

private:
    ID3D11DeviceContext* m_ctx = nullptr;
    ID3D11RenderTargetView* m_rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* m_dsv = nullptr;
    UINT m_numViewports = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_VIEWPORT m_viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    ID3D11RasterizerState* m_rs = nullptr;
    ID3D11BlendState* m_blend = nullptr;
    FLOAT m_blendFactor[4] = {};
    UINT m_sampleMask = 0xFFFFFFFFu;
    ID3D11DepthStencilState* m_dss = nullptr;
    UINT m_stencilRef = 0;
    ID3D11VertexShader* m_vs = nullptr;
    ID3D11PixelShader* m_ps = nullptr;
    ID3D11GeometryShader* m_gs = nullptr;
    ID3D11HullShader* m_hs = nullptr;
    ID3D11DomainShader* m_ds = nullptr;
    ID3D11InputLayout* m_inputLayout = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY m_topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ID3D11Buffer* m_vb = nullptr;
    UINT m_vbStride = 0;
    UINT m_vbOffset = 0;
    ID3D11Buffer* m_ib = nullptr;
    DXGI_FORMAT m_ibFmt = DXGI_FORMAT_UNKNOWN;
    UINT m_ibOffset = 0;
    ID3D11Buffer* m_vsCb = nullptr;
    ID3D11Buffer* m_psCb = nullptr;
};

} // namespace

bool VRControllerRenderer::Initialize(ID3D11Device* device, ID3D11DeviceContext* context) {
    if (m_initialized) return true;
    if (!device || !context) return false;

    m_device = device;
    m_context = context;

    auto compileShader = [](const char* src, const char* dbgName, const char* target, ID3DBlob** outBlob) -> bool {
        ID3DBlob* errBlob = nullptr;
        HRESULT hr = D3DCompile(src, std::strlen(src), dbgName, nullptr, nullptr,
                                "main", target, 0, 0, outBlob, &errBlob);
        if (FAILED(hr)) {
            LOG("ERROR: %s compile failed: %s", dbgName,
                errBlob ? static_cast<const char*>(errBlob->GetBufferPointer()) : "unknown");
            if (errBlob) errBlob->Release();
            return false;
        }
        if (errBlob) errBlob->Release();
        return true;
    };

    ID3DBlob* vsBlob = nullptr;
    ID3DBlob* psBlob = nullptr;
    if (!compileShader(g_ctrlVS, "TM2VR_CtrlVS", "vs_5_0", &vsBlob)) return false;
    if (!compileShader(g_ctrlPS, "TM2VR_CtrlPS", "ps_5_0", &psBlob)) {
        vsBlob->Release();
        return false;
    }

    HRESULT hr = m_device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &m_vs);
    if (FAILED(hr)) {
        vsBlob->Release();
        psBlob->Release();
        Shutdown();
        return false;
    }

    const D3D11_INPUT_ELEMENT_DESC layoutDesc[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT,    0,  0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "NORMAL",   0, DXGI_FORMAT_R32G32B32_FLOAT,    0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "COLOR",    0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 24, D3D11_INPUT_PER_VERTEX_DATA, 0 },
    };
    hr = m_device->CreateInputLayout(layoutDesc, 3, vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), &m_inputLayout);
    vsBlob->Release();
    if (FAILED(hr)) {
        psBlob->Release();
        Shutdown();
        return false;
    }

    hr = m_device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &m_ps);
    psBlob->Release();
    if (FAILED(hr)) {
        Shutdown();
        return false;
    }

    D3D11_BUFFER_DESC cbDesc{};
    cbDesc.ByteWidth = sizeof(CtrlCB);
    cbDesc.Usage = D3D11_USAGE_DYNAMIC;
    cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(m_device->CreateBuffer(&cbDesc, nullptr, &m_cb))) {
        Shutdown();
        return false;
    }

    D3D11_RASTERIZER_DESC rsDesc{};
    rsDesc.FillMode = D3D11_FILL_SOLID;
    rsDesc.CullMode = D3D11_CULL_BACK;
    rsDesc.FrontCounterClockwise = TRUE;
    rsDesc.DepthClipEnable = TRUE;
    if (FAILED(m_device->CreateRasterizerState(&rsDesc, &m_rs))) {
        Shutdown();
        return false;
    }

    D3D11_DEPTH_STENCIL_DESC dssOp{};
    dssOp.DepthEnable = TRUE;
    dssOp.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    dssOp.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
    if (FAILED(m_device->CreateDepthStencilState(&dssOp, &m_dssOpaque))) {
        Shutdown();
        return false;
    }

    D3D11_DEPTH_STENCIL_DESC dssTr = dssOp;
    dssTr.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    if (FAILED(m_device->CreateDepthStencilState(&dssTr, &m_dssTranslucent))) {
        Shutdown();
        return false;
    }

    D3D11_BLEND_DESC blOp{};
    blOp.RenderTarget[0].BlendEnable = FALSE;
    blOp.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(m_device->CreateBlendState(&blOp, &m_blendOpaque))) {
        Shutdown();
        return false;
    }

    D3D11_BLEND_DESC blTr{};
    blTr.RenderTarget[0].BlendEnable = TRUE;
    blTr.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
    blTr.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    blTr.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    blTr.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    blTr.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    blTr.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    blTr.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(m_device->CreateBlendState(&blTr, &m_blendPremul))) {
        Shutdown();
        return false;
    }

    if (!BuildGeometry()) {
        Shutdown();
        return false;
    }

    m_initialized = true;
    LOG("VRControllerRenderer initialized (3D VR controllers & laser beam overlay ready)");
    return true;
}

bool VRControllerRenderer::BuildGeometry() {
    MeshBuilder mb;
    const RGBA colWhite = SrgbColor(1.00f, 1.00f, 1.00f);

    const RGBA partColors[PART_COUNT] = {
        SrgbColor(0.84f, 0.86f, 0.90f), // PART_BASE (matte silver-white shell)
        SrgbColor(0.18f, 0.20f, 0.25f), // PART_FACEPAD (dark charcoal touchpad + stick base)
        colWhite,                       // PART_TRIGGER (tinted via g_tint)
        colWhite,                       // PART_BUMPER  (tinted via g_tint)
        SrgbColor(0.26f, 0.29f, 0.35f), // PART_THUMBSTICK
        colWhite,                       // PART_BTN_A   (tinted via g_tint)
        colWhite,                       // PART_BTN_B   (tinted via g_tint)
        colWhite                        // PART_BTN_HOME (tinted/glow via g_tint)
    };

    const size_t baseVertCount = sizeof(kUniversalCtrlVerts) / sizeof(kUniversalCtrlVerts[0]);

    for (int h = 0; h < 2; ++h) {
        const bool mirrorX = (h == 1);
        const float sx = mirrorX ? -1.0f : 1.0f;

        for (int p = 0; p < PART_COUNT; ++p) {
            const BakedCtrlPartInfo& info = kUniversalCtrlParts[p];
            const RGBA& col = partColors[p];

            std::vector<int32_t> remap(baseVertCount, -1);
            uint32_t s = mb.BeginRange();

            for (uint32_t k = 0; k + 2 < info.indexCount; k += 3) {
                uint16_t rawIdx[3] = {
                    kUniversalCtrlIndices[info.indexStart + k + 0],
                    kUniversalCtrlIndices[info.indexStart + k + 1],
                    kUniversalCtrlIndices[info.indexStart + k + 2]
                };
                uint32_t dstIdx[3] = {};
                for (int c = 0; c < 3; ++c) {
                    uint16_t vi = rawIdx[c];
                    if (remap[vi] < 0) {
                        const BakedCtrlVert& bv = kUniversalCtrlVerts[vi];
                        remap[vi] = static_cast<int32_t>(mb.AddVertex(
                            { sx * bv.px, bv.py, bv.pz },
                            { sx * bv.nx, bv.ny, bv.nz },
                            col));
                    }
                    dstIdx[c] = static_cast<uint32_t>(remap[vi]);
                }
                mb.AddTri(dstIdx[0], dstIdx[1], dstIdx[2], mirrorX);
            }
            mb.EndRange(s, m_parts[h][p].indexStart, m_parts[h][p].indexCount);
        }
    }

    // 3D Racing Glove Hands (Left + Mirrored Right, Open/Relaxed + Wheel Rim Grip poses)
    const RGBA handCols[3] = {
        SrgbColor(0.16f, 0.18f, 0.22f), // region 0: cuff & palm grip suede
        SrgbColor(0.30f, 0.33f, 0.39f), // region 1: matte charcoal glove & fingers
        SrgbColor(0.76f, 0.24f, 0.18f)  // region 2: subtle motorsport knuckle accent
    };
    auto appendHandMesh = [&](const BakedHandVert* srcVerts, bool mirrorX, MeshRange& outRange) {
        const float sx = mirrorX ? -1.0f : 1.0f;
        std::vector<uint32_t> remap(kHandVertCount);
        for (uint32_t vi = 0; vi < kHandVertCount; ++vi) {
            const BakedHandVert& bv = srcVerts[vi];
            const RGBA& col = handCols[(bv.region < 3u) ? bv.region : 1u];
            remap[vi] = mb.AddVertex(
                { sx * bv.px, bv.py, bv.pz },
                { sx * bv.nx, bv.ny, bv.nz },
                col);
        }
        uint32_t s = mb.BeginRange();
        for (uint32_t k = 0; k + 2 < kHandIndexCount; k += 3) {
            mb.AddTri(remap[kHandIndices[k + 0]],
                      remap[kHandIndices[k + 1]],
                      remap[kHandIndices[k + 2]],
                      mirrorX);
        }
        mb.EndRange(s, outRange.indexStart, outRange.indexCount);
    };
    for (int h = 0; h < 2; ++h) {
        const bool mirrorX = (h == 1);
        appendHandMesh(kHandOpenVerts, mirrorX, m_handOpen[h]);
        appendHandMesh(kHandGripVerts, mirrorX, m_handGrip[h]);
    }

    // Unit Z-aligned cylinder from z=0 to z=-1 (radius=1) for laser beams
    {
        uint32_t s = mb.BeginRange();
        AppendTaperedCylinder(mb, { 0.0f, 0.0f, -0.5f }, QuatFromAxisAngle({ 1.0f, 0.0f, 0.0f }, -0.5f * kPi),
                              1.0f, 1.0f, 1.0f, 1.0f,
                              -0.5f, 0.5f, 12, true, true, colWhite, false);
        mb.EndRange(s, m_unitCylinder.indexStart, m_unitCylinder.indexCount);
    }

    // Unit sphere radius=1 for emitter glow & laser hit dot
    {
        uint32_t s = mb.BeginRange();
        AppendSphere(mb, { 0.0f, 0.0f, 0.0f }, 1.0f, 8, 12, colWhite);
        mb.EndRange(s, m_unitSphere.indexStart, m_unitSphere.indexCount);
    }

    // Unit Air Steering Wheel (R = 1.0m in XY plane, normal +Z toward driver)
    {
        const RGBA colWheelRim   = SrgbColor(0.14f, 0.16f, 0.20f);
        const RGBA colTopStripe  = SrgbColor(0.95f, 0.25f, 0.16f);
        const RGBA colSpokeMetal = SrgbColor(0.58f, 0.62f, 0.68f);
        const RGBA colHubDark    = SrgbColor(0.20f, 0.22f, 0.27f);

        uint32_t s = mb.BeginRange();
        AppendTorusArcXY(mb, 1.0f, 0.115f, 0.0f, 2.0f * kPi, 40, 12, colWheelRim);
        mb.EndRange(s, m_wheelRim.indexStart, m_wheelRim.indexCount);

        s = mb.BeginRange();
        AppendTorusArcXY(mb, 1.0f, 0.123f, 0.5f * kPi - 0.12f, 0.5f * kPi + 0.12f, 6, 12, colTopStripe);
        mb.EndRange(s, m_wheelTopBand.indexStart, m_wheelTopBand.indexCount);

        for (int k = 0; k < kWheelLedCount; ++k) {
            const float uCenter = (0.5f * kPi + 0.44f - 0.055f) - static_cast<float>(k) * 0.11f;
            s = mb.BeginRange();
            AppendTorusArcXY(mb, 1.0f, 0.125f, uCenter - 0.039f, uCenter + 0.039f, 4, 12, colWhite);
            mb.EndRange(s, m_wheelLeds[k].indexStart, m_wheelLeds[k].indexCount);
        }

        s = mb.BeginRange();
        AppendSpokeBar(mb, { -0.22f, -0.02f, -0.04f }, { -0.96f, -0.02f, 0.0f }, 0.085f, 0.036f, colSpokeMetal);
        AppendSpokeBar(mb, {  0.22f, -0.02f, -0.04f }, {  0.96f, -0.02f, 0.0f }, 0.085f, 0.036f, colSpokeMetal);
        AppendSpokeBar(mb, {  0.00f, -0.22f, -0.04f }, {  0.00f, -0.96f, 0.0f }, 0.090f, 0.036f, colSpokeMetal);
        mb.EndRange(s, m_wheelSpokes.indexStart, m_wheelSpokes.indexCount);

        s = mb.BeginRange();
        AppendTaperedCylinder(mb, { 0.0f, 0.0f, -0.06f }, QuatFromAxisAngle({ 1.0f, 0.0f, 0.0f }, 0.5f * kPi),
                              0.27f, 0.27f, 0.23f, 0.23f,
                              -0.12f, 0.10f, 20, true, true, colHubDark, false);
        mb.EndRange(s, m_wheelHub.indexStart, m_wheelHub.indexCount);

        s = mb.BeginRange();
        AppendTorusArcXY(mb, 1.0f, 0.145f, 0.0f, 2.0f * kPi, 36, 10, colWhite);
        mb.EndRange(s, m_wheelGripHalo.indexStart, m_wheelGripHalo.indexCount);
    }

    if (mb.verts.empty() || mb.indices.empty()) {
        LOG("ERROR: Invalid controller geometry counts (v=%zu, i=%zu)", mb.verts.size(), mb.indices.size());
        return false;
    }

    D3D11_BUFFER_DESC vbd{};
    vbd.ByteWidth = static_cast<UINT>(mb.verts.size() * sizeof(CtrlVertex));
    vbd.Usage = D3D11_USAGE_IMMUTABLE;
    vbd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    D3D11_SUBRESOURCE_DATA vsd{};
    vsd.pSysMem = mb.verts.data();
    if (FAILED(m_device->CreateBuffer(&vbd, &vsd, &m_vb))) {
        return false;
    }

    D3D11_BUFFER_DESC ibd{};
    ibd.ByteWidth = static_cast<UINT>(mb.indices.size() * sizeof(uint32_t));
    ibd.Usage = D3D11_USAGE_IMMUTABLE;
    ibd.BindFlags = D3D11_BIND_INDEX_BUFFER;
    D3D11_SUBRESOURCE_DATA isd{};
    isd.pSysMem = mb.indices.data();
    if (FAILED(m_device->CreateBuffer(&ibd, &isd, &m_ib))) {
        return false;
    }

    return true;
}

bool VRControllerRenderer::EnsureDepthTarget(uint32_t width, uint32_t height) {
    if (m_depthTex && m_depthDSV && m_depthW == width && m_depthH == height) {
        return true;
    }
    ReleaseDepthTarget();

    D3D11_TEXTURE2D_DESC td{};
    td.Width = width;
    td.Height = height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_D32_FLOAT;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    if (FAILED(m_device->CreateTexture2D(&td, nullptr, &m_depthTex))) {
        return false;
    }
    if (FAILED(m_device->CreateDepthStencilView(m_depthTex, nullptr, &m_depthDSV))) {
        ReleaseDepthTarget();
        return false;
    }
    m_depthW = width;
    m_depthH = height;
    return true;
}

void VRControllerRenderer::ReleaseDepthTarget() {
    if (m_depthDSV) { m_depthDSV->Release(); m_depthDSV = nullptr; }
    if (m_depthTex) { m_depthTex->Release(); m_depthTex = nullptr; }
    m_depthW = 0;
    m_depthH = 0;
}

void VRControllerRenderer::Shutdown() {
    ReleaseDepthTarget();
    if (m_blendPremul)     { m_blendPremul->Release();     m_blendPremul = nullptr; }
    if (m_blendOpaque)     { m_blendOpaque->Release();     m_blendOpaque = nullptr; }
    if (m_dssTranslucent)  { m_dssTranslucent->Release();  m_dssTranslucent = nullptr; }
    if (m_dssOpaque)       { m_dssOpaque->Release();       m_dssOpaque = nullptr; }
    if (m_rs)              { m_rs->Release();              m_rs = nullptr; }
    if (m_ib)              { m_ib->Release();              m_ib = nullptr; }
    if (m_vb)              { m_vb->Release();              m_vb = nullptr; }
    if (m_cb)              { m_cb->Release();              m_cb = nullptr; }
    if (m_inputLayout)     { m_inputLayout->Release();     m_inputLayout = nullptr; }
    if (m_ps)              { m_ps->Release();              m_ps = nullptr; }
    if (m_vs)              { m_vs->Release();              m_vs = nullptr; }
    m_device = nullptr;
    m_context = nullptr;
    m_initialized = false;
}

bool VRControllerRenderer::RenderEye(ID3D11RenderTargetView* targetRTV,
                                     uint32_t width, uint32_t height,
                                     const XrView& eyeView,
                                     const VRControllerHandVisual hands[2],
                                     const VRSteeringWheelVisual* wheel) {
    if (!m_initialized || !targetRTV || width == 0 || height == 0) return false;
    if (!EnsureDepthTarget(width, height)) return false;

    VRCtrlStateBackup guard(m_context);

    const float clearColor[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    m_context->ClearRenderTargetView(targetRTV, clearColor);
    m_context->ClearDepthStencilView(m_depthDSV, D3D11_CLEAR_DEPTH, 1.0f, 0);
    m_context->OMSetRenderTargets(1, &targetRTV, m_depthDSV);

    D3D11_VIEWPORT vp{};
    vp.Width = static_cast<float>(width);
    vp.Height = static_cast<float>(height);
    vp.MaxDepth = 1.0f;
    m_context->RSSetViewports(1, &vp);
    m_context->RSSetState(m_rs);

    m_context->IASetInputLayout(m_inputLayout);
    m_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    UINT stride = sizeof(CtrlVertex);
    UINT offset = 0;
    m_context->IASetVertexBuffers(0, 1, &m_vb, &stride, &offset);
    m_context->IASetIndexBuffer(m_ib, DXGI_FORMAT_R32_UINT, 0);

    m_context->VSSetShader(m_vs, nullptr, 0);
    m_context->PSSetShader(m_ps, nullptr, 0);
    m_context->GSSetShader(nullptr, nullptr, 0);
    m_context->HSSetShader(nullptr, nullptr, 0);
    m_context->DSSetShader(nullptr, nullptr, 0);
    m_context->VSSetConstantBuffers(0, 1, &m_cb);
    m_context->PSSetConstantBuffers(0, 1, &m_cb);

    const Mat4 viewMat = BuildViewMatrix(eyeView.pose);
    const Mat4 projMat = BuildProjectionMatrix(eyeView.fov, 0.02f, 50.0f);
    const Mat4 viewProj = MulMat4(projMat, viewMat);

    auto drawMesh = [&](const MeshRange& mesh, const Mat4& world, const RGBA& tint, bool emissive) {
        if (mesh.indexCount == 0) return;
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(m_context->Map(m_cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            auto* cb = static_cast<CtrlCB*>(mapped.pData);
            const Mat4 mvp = MulMat4(viewProj, world);
            std::memcpy(cb->mvp, mvp.m, sizeof(cb->mvp));
            std::memcpy(cb->world, world.m, sizeof(cb->world));
            cb->tint[0] = tint.r;
            cb->tint[1] = tint.g;
            cb->tint[2] = tint.b;
            cb->tint[3] = tint.a;
            cb->eyePos[0] = eyeView.pose.position.x;
            cb->eyePos[1] = eyeView.pose.position.y;
            cb->eyePos[2] = eyeView.pose.position.z;
            cb->eyePos[3] = 1.0f;
            cb->lightAndEmissive[0] = 0.35f;
            cb->lightAndEmissive[1] = 0.85f;
            cb->lightAndEmissive[2] = 0.42f;
            cb->lightAndEmissive[3] = emissive ? 1.0f : 0.0f;
            m_context->Unmap(m_cb, 0);
        }
        m_context->DrawIndexed(mesh.indexCount, mesh.indexStart, 0);
    };

    const float bf[4] = { 0, 0, 0, 0 };
    const RGBA colGraphite = SrgbColor(0.32f, 0.35f, 0.42f);
    const RGBA colCyanAct  = SrgbColor(0.28f, 0.86f, 1.00f);

    // ------------------------------------------------------------------------
    // Pass 1: Opaque articulated UniversalController models
    // ------------------------------------------------------------------------
    D3D11Hook::CallOriginalOMSetBlendState(m_context, m_blendOpaque, bf, 0xFFFFFFFFu);
    m_context->OMSetDepthStencilState(m_dssOpaque, 0);

    for (int h = 0; h < 2; ++h) {
        const VRControllerHandVisual& hand = hands[h];
        if (!hand.valid || hand.hideShell) continue;

        const float sx = (h == 1) ? -1.0f : 1.0f;
        const XrPosef& bodyPose = hand.aimValid ? hand.aimPose : hand.gripPose;
        const Vec3 ctrlPos{ bodyPose.position.x, bodyPose.position.y, bodyPose.position.z };
        const XrQuaternionf ctrlQ = NormalizeQuat(bodyPose.orientation);
        const Mat4 ctrlWorld = BuildModelMatrix(ctrlPos, ctrlQ);

        auto partPivot = [&](int partId) -> Vec3 {
            const BakedCtrlPartInfo& info = kUniversalCtrlParts[partId];
            return { sx * info.pivotX, info.pivotY, info.pivotZ };
        };

        // Static controller shell & dark faceplate/stick base
        drawMesh(m_parts[h][PART_BASE],    ctrlWorld, { hand.shellTintR, hand.shellTintG, hand.shellTintB, 1.0f }, false);
        drawMesh(m_parts[h][PART_FACEPAD], ctrlWorld, { 1.0f, 1.0f, 1.0f, 1.0f }, false);

        // Animated Index Trigger (-15 deg squeeze around X)
        const float trigVal = std::clamp(hand.trigger, 0.0f, 1.0f);
        const XrQuaternionf trigQ = MulQuat(ctrlQ, QuatFromAxisAngle({ 1.0f, 0.0f, 0.0f }, -trigVal * 0.2618f));
        const Mat4 trigWorld = BuildModelMatrix(ctrlPos + RotateVec(ctrlQ, partPivot(PART_TRIGGER)), trigQ);
        drawMesh(m_parts[h][PART_TRIGGER], trigWorld, (trigVal > 0.15f) ? colCyanAct : colGraphite, false);

        // Animated Side Grip / Bumper (inward translation toward palm center)
        const float gripVal = std::clamp(hand.grip, 0.0f, 1.0f);
        const Vec3 gripOff = partPivot(PART_BUMPER) + Vec3{ -sx * gripVal * 0.0022f, 0.0f, 0.0f };
        const Mat4 gripWorld = BuildModelMatrix(ctrlPos + RotateVec(ctrlQ, gripOff), ctrlQ);
        drawMesh(m_parts[h][PART_BUMPER], gripWorld, (gripVal > 0.20f) ? colCyanAct : colGraphite, false);

        // Animated Thumbstick (+/-30 deg tilt)
        const float stickX = std::clamp(hand.stickX, -1.0f, 1.0f);
        const float stickY = std::clamp(hand.stickY, -1.0f, 1.0f);
        const XrQuaternionf stickTilt = MulQuat(
            QuatFromAxisAngle({ 1.0f, 0.0f, 0.0f }, -stickY * 0.5236f),
            QuatFromAxisAngle({ 0.0f, 0.0f, 1.0f }, -stickX * 0.5236f));
        const Mat4 stickWorld = BuildModelMatrix(
            ctrlPos + RotateVec(ctrlQ, partPivot(PART_THUMBSTICK)),
            MulQuat(ctrlQ, stickTilt));
        drawMesh(m_parts[h][PART_THUMBSTICK], stickWorld, { 1.0f, 1.0f, 1.0f, 1.0f }, false);

        // Animated Face Buttons (X/Y on Left, A/B on Right)
        const Vec3 btnAOff = partPivot(PART_BTN_A) + Vec3{ 0.0f, hand.btnPrimary ? -0.0018f : 0.0f, 0.0f };
        drawMesh(m_parts[h][PART_BTN_A],
                 BuildModelMatrix(ctrlPos + RotateVec(ctrlQ, btnAOff), ctrlQ),
                 hand.btnPrimary ? colCyanAct : colGraphite, false);

        const Vec3 btnBOff = partPivot(PART_BTN_B) + Vec3{ 0.0f, hand.btnSecondary ? -0.0018f : 0.0f, 0.0f };
        drawMesh(m_parts[h][PART_BTN_B],
                 BuildModelMatrix(ctrlPos + RotateVec(ctrlQ, btnBOff), ctrlQ),
                 hand.btnSecondary ? colCyanAct : colGraphite, false);

        // Home / Menu button (tinted glow on active laser pointer hand)
        const Vec3 btnHOff = partPivot(PART_BTN_HOME) + Vec3{ 0.0f, hand.btnMenu ? -0.0014f : 0.0f, 0.0f };
        const bool homeGlow = hand.isActivePointer || hand.btnMenu;
        RGBA homeCol = colGraphite;
        if (homeGlow) {
            if (hand.laserMode == 5)      homeCol = (hand.trigger > 0.35f) ? SrgbColor(1.00f, 0.45f, 0.12f) : SrgbColor(0.10f, 0.95f, 0.78f);
            else if (hand.laserMode == 2) homeCol = SrgbColor(1.00f, 0.45f, 0.20f);
            else if (hand.laserMode == 3) homeCol = SrgbColor(1.00f, 0.86f, 0.22f);
            else if (hand.laserMode == 4) homeCol = SrgbColor(0.76f, 0.44f, 1.00f);
            else if (hand.laserMode == 1) homeCol = SrgbColor(0.24f, 0.94f, 0.58f);
            else                          homeCol = SrgbColor(0.22f, 0.80f, 1.00f);
        }
        drawMesh(m_parts[h][PART_BTN_HOME],
                 BuildModelMatrix(ctrlPos + RotateVec(ctrlQ, btnHOff), ctrlQ),
                 homeCol, homeGlow);
    }

    // Optional 3D Virtual Air Steering Wheel (strictly rendered ONLY when wheel->visible is true)
    Mat4 wheelWorld = IdentityMat4();
    bool drawWheel = (wheel && wheel->visible);
    if (drawWheel) {
        const Vec3 wPos{ wheel->pose.position.x, wheel->pose.position.y, wheel->pose.position.z };
        const XrQuaternionf wBaseQ = NormalizeQuat(wheel->pose.orientation);
        const XrQuaternionf wTurnQ = QuatFromAxisAngle({ 0.0f, 0.0f, 1.0f }, -wheel->steerAngleRad);
        const XrQuaternionf wQ = MulQuat(wBaseQ, wTurnQ);
        const float r = std::clamp(wheel->radius, 0.08f, 0.35f);
        wheelWorld = BuildModelMatrix(wPos, wQ, { r, r, r });

        const bool anyGrab = wheel->leftGrabbed || wheel->rightGrabbed;
        drawMesh(m_wheelRim,    wheelWorld, { 1.0f, 1.0f, 1.0f, 1.0f }, false);
        drawMesh(m_wheelSpokes, wheelWorld, { 1.0f, 1.0f, 1.0f, 1.0f }, false);
        drawMesh(m_wheelHub,    wheelWorld, { 1.0f, 1.0f, 1.0f, 1.0f }, false);
        if (wheel->showLedStrip) {
            const float r = std::clamp(wheel->rpmRatio, 0.0f, 1.0f);
            const int lit = std::clamp(static_cast<int>(std::lround(r * static_cast<float>(kWheelLedCount))), 0, kWheelLedCount);
            const bool shiftFlashOff = (r > 0.92f) && (((GetTickCount64() / 65ULL) & 1ULL) != 0ULL);
            const RGBA ledOffCol = SrgbColor(0.08f, 0.10f, 0.14f, 1.0f);
            const RGBA ledTurboCol = SrgbColor(0.18f, 0.90f, 1.00f, 1.0f);
            for (int i = 0; i < kWheelLedCount; ++i) {
                const bool isLit = (!shiftFlashOff) && (i < lit);
                if (isLit) {
                    RGBA c{};
                    if (wheel->isTurbo) {
                        c = ledTurboCol;
                    } else if (i < 4) {
                        c = SrgbColor(0.18f, 0.92f, 0.44f, 1.0f);
                    } else if (i < 6) {
                        c = SrgbColor(0.98f, 0.80f, 0.16f, 1.0f);
                    } else {
                        c = SrgbColor(1.00f, 0.24f, 0.16f, 1.0f);
                    }
                    drawMesh(m_wheelLeds[i], wheelWorld, c, true);
                } else {
                    drawMesh(m_wheelLeds[i], wheelWorld, ledOffCol, false);
                }
            }
        } else {
            const bool shiftFlash = anyGrab && (wheel->rpmRatio > 0.85f);
            drawMesh(m_wheelTopBand, wheelWorld,
                     shiftFlash ? SrgbColor(1.00f, 0.35f, 0.12f, 1.0f) : RGBA{ 1.0f, 1.0f, 1.0f, 1.0f },
                     shiftFlash);
        }

        if (wheel->showHands && !wheel->repositioning) {
            constexpr float kDeg2Rad = 0.0174532925f;
            const float rWheel = std::clamp(wheel->radius, 0.08f, 0.35f);
            const float pitchRad = std::clamp(wheel->handPitchDeg, -90.0f, 90.0f) * kDeg2Rad;
            const float yawRad   = std::clamp(wheel->handYawDeg, -90.0f, 90.0f) * kDeg2Rad;
            const float rollRad  = std::clamp(wheel->handRollDeg, -180.0f, 180.0f) * kDeg2Rad;
            for (int h = 0; h < 2; ++h) {
                const VRControllerHandVisual& hand = hands[h];
                if (!hand.valid && !hand.aimValid) continue;
                const bool grabbed = (h == 0) ? wheel->leftGrabbed : wheel->rightGrabbed;
                const bool nearRim = (h == 0) ? wheel->leftNearRim : wheel->rightNearRim;
                if (grabbed) {
                    const float u = wheel->handRimAngle[h];
                    const Vec3 localRimPos{ rWheel * std::cos(u), rWheel * std::sin(u), 0.0f };
                    const Vec3 handWorldPos = wPos + RotateVec(wQ, localRimPos);
                    const XrQuaternionf rimAlignQ = QuatFromAxisAngle({ 0.0f, 0.0f, 1.0f }, u - 0.5f * kPi);
                    const XrQuaternionf handWorldQ = NormalizeQuat(MulQuat(wQ, rimAlignQ));
                    drawMesh(m_handGrip[h], BuildModelMatrix(handWorldPos, handWorldQ), { 1.0f, 1.0f, 1.0f, 1.0f }, false);
                } else {
                    const XrVector3f pos = hand.valid ? hand.gripPose.position : hand.aimPose.position;
                    const XrQuaternionf baseQ = NormalizeQuat(hand.aimValid ? hand.aimPose.orientation : hand.gripPose.orientation);
                    const float yawSign  = (h == 0) ? -1.0f : 1.0f;
                    const float rollSign = (h == 0) ? 1.0f : -1.0f;
                    const XrQuaternionf yawQ   = QuatFromAxisAngle({ 0.0f, 1.0f, 0.0f }, yawSign * yawRad);
                    const XrQuaternionf pitchQ = QuatFromAxisAngle({ 1.0f, 0.0f, 0.0f }, pitchRad);
                    const XrQuaternionf rollQ  = QuatFromAxisAngle({ 0.0f, 0.0f, 1.0f }, rollSign * (0.5f * kPi + rollRad));
                    const XrQuaternionf handQ  = NormalizeQuat(MulQuat(baseQ, MulQuat(yawQ, MulQuat(pitchQ, rollQ))));
                    const RGBA tint = nearRim ? RGBA{ 0.92f, 1.15f, 1.25f, 1.0f } : RGBA{ 1.0f, 1.0f, 1.0f, 1.0f };
                    drawMesh(m_handOpen[h], BuildModelMatrix({ pos.x, pos.y, pos.z }, handQ), tint, false);
                }
            }
        }
    }

    // ------------------------------------------------------------------------
    // Pass 2: Translucent emissive 3D laser beam, hit bead & steering wheel grip halo
    // ------------------------------------------------------------------------
    D3D11Hook::CallOriginalOMSetBlendState(m_context, m_blendPremul, bf, 0xFFFFFFFFu);
    m_context->OMSetDepthStencilState(m_dssTranslucent, 0);

    if (drawWheel && (wheel->repositioning || wheel->leftGrabbed || wheel->rightGrabbed ||
                      wheel->leftNearRim || wheel->rightNearRim)) {
        RGBA haloCol = SrgbColor(0.35f, 0.72f, 1.00f, 0.36f);
        if (wheel->repositioning) {
            haloCol = SrgbColor(0.22f, 0.96f, 0.58f, 0.65f);
        } else if (wheel->leftGrabbed || wheel->rightGrabbed) {
            haloCol = SrgbColor(0.24f, 0.88f, 1.00f, 0.28f);
        }
        drawMesh(m_wheelGripHalo, wheelWorld, haloCol, true);
    }

    for (int h = 0; h < 2; ++h) {
        const VRControllerHandVisual& hand = hands[h];
        if (!hand.valid || !hand.isActivePointer || !hand.aimValid) continue;

        const Vec3 aimPos{ hand.aimPose.position.x, hand.aimPose.position.y, hand.aimPose.position.z };
        const XrQuaternionf aimQ = NormalizeQuat(hand.aimPose.orientation);
        const Vec3 aimFwd = RotateVec(aimQ, { 0.0f, 0.0f, -1.0f });

        const float startOff = -0.015f;
        const bool hasHit = hand.laserHit && (hand.laserDist > 0.05f);
        const float fallbackLen = (hand.laserMode == 5) ? 18.0f : ((hand.laserMode != 0) ? 2.50f : 0.35f);
        const float beamLen = hasHit ? (hand.laserDist - startOff) : fallbackLen;
        const bool clicking = (hand.trigger > 0.65f);
        const bool smFiring = (hand.laserMode == 5) && (hand.trigger > 0.35f);

        const float beamRadius = (hand.laserMode == 5)
            ? (smFiring ? 0.0020f : 0.0014f)
            : (clicking ? 0.0021f : 0.0015f);
        const float beamAlpha = (hand.laserMode == 5)
            ? (smFiring ? 0.92f : 0.72f)
            : (hasHit ? (clicking ? 0.92f : 0.72f) : ((hand.laserMode != 0) ? 0.52f : 0.32f));

        RGBA beamCol{};
        RGBA emitCol{};
        RGBA hitCol{};
        if (hand.laserMode == 5) {
            beamCol = smFiring ? SrgbColor(1.00f, 0.42f, 0.10f, beamAlpha)
                               : SrgbColor(0.10f, 0.95f, 0.80f, beamAlpha);
            emitCol = smFiring ? SrgbColor(1.00f, 0.55f, 0.18f, 0.95f)
                               : SrgbColor(0.22f, 1.00f, 0.88f, 0.92f);
            hitCol  = smFiring ? SrgbColor(1.00f, 0.65f, 0.25f, 0.95f)
                               : SrgbColor(0.45f, 1.00f, 0.92f, 0.95f);
        } else if (hand.laserMode == 1) {
            beamCol = clicking ? SrgbColor(0.72f, 1.00f, 0.84f, beamAlpha)
                               : SrgbColor(0.22f, 0.96f, 0.58f, beamAlpha);
            emitCol = SrgbColor(0.45f, 1.00f, 0.70f, 0.92f);
            hitCol  = SrgbColor(0.80f, 1.00f, 0.88f, 0.95f);
        } else if (hand.laserMode == 2) {
            beamCol = clicking ? SrgbColor(1.00f, 0.68f, 0.35f, beamAlpha)
                               : SrgbColor(1.00f, 0.42f, 0.18f, beamAlpha);
            emitCol = SrgbColor(1.00f, 0.52f, 0.25f, 0.92f);
            hitCol  = SrgbColor(1.00f, 0.78f, 0.45f, 0.95f);
        } else if (hand.laserMode == 3) {
            beamCol = clicking ? SrgbColor(1.00f, 0.95f, 0.55f, beamAlpha)
                               : SrgbColor(1.00f, 0.84f, 0.18f, beamAlpha);
            emitCol = SrgbColor(1.00f, 0.90f, 0.35f, 0.92f);
            hitCol  = SrgbColor(1.00f, 0.96f, 0.62f, 0.95f);
        } else if (hand.laserMode == 4) {
            beamCol = clicking ? SrgbColor(0.88f, 0.72f, 1.00f, beamAlpha)
                               : SrgbColor(0.74f, 0.40f, 1.00f, beamAlpha);
            emitCol = SrgbColor(0.82f, 0.54f, 1.00f, 0.92f);
            hitCol  = SrgbColor(0.92f, 0.78f, 1.00f, 0.95f);
        } else {
            beamCol = clicking ? SrgbColor(0.65f, 0.96f, 1.00f, beamAlpha)
                               : SrgbColor(0.20f, 0.85f, 1.00f, beamAlpha);
            emitCol = SrgbColor(0.45f, 0.92f, 1.00f, 0.90f);
            hitCol  = SrgbColor(0.75f, 0.98f, 1.00f, 0.95f);
        }

        const Mat4 beamWorld = BuildModelMatrix(
            aimPos + aimFwd * startOff,
            aimQ,
            { beamRadius, beamRadius, beamLen });
        drawMesh(m_unitCylinder, beamWorld, beamCol, true);

        // Emitter tip orb at beam start
        const Mat4 emitWorld = BuildModelMatrix(
            aimPos + aimFwd * startOff,
            aimQ,
            { 0.0024f, 0.0024f, 0.0024f });
        drawMesh(m_unitSphere, emitWorld, emitCol, true);

        // Small 3D hit bead just in front of the UI quad or 3D surface intersection
        if (hasHit) {
            const float hitPosDist = (std::max)(0.02f, hand.laserDist - 0.006f);
            const float dotR = (hand.laserMode != 0)
                ? std::clamp(0.005f + 0.004f * hand.laserDist, 0.006f, 0.045f)
                : (clicking ? 0.0085f : 0.0060f);
            const Mat4 hitWorld = BuildModelMatrix(
                aimPos + aimFwd * hitPosDist,
                aimQ,
                { dotR, dotR, dotR });
            drawMesh(m_unitSphere, hitWorld, hitCol, true);
        }
    }

    return true;
}
