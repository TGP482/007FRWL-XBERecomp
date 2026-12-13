#include "d3d/backend_common.h"

#include <d3d12.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <cwchar>

#include "app/app.h"
#include "common/aspect.h"
#include "common/options.h"
#include "core/log.h"
#include "d3d/pipeline_cache.h"
#include "gpu/spirv.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"

using Microsoft::WRL::ComPtr;

namespace gpu {

namespace {

constexpr float kSdrWhiteUnit = 0.08f;  // Windows' SDR white level: 1000 is 80 nits

constexpr uint32_t kFmtD16 = 0x2C;     // D3DFMT_D16
constexpr uint32_t kFmtLinD16 = 0x30;  // D3DFMT_LIN_D16

// MemSig hashes a surface up to kSigWholeMax bytes whole, a bigger one as evenly spaced samples
constexpr uint32_t kSigWholeMax = 65536;
constexpr uint32_t kSigSamples = 64;
constexpr uint32_t kSigSampleBytes = 64;

// stage 0 of a kTexAtlasClamp draw sampled again inside the bounds UploadConstants puts in ext
struct AtlasHooks final : ShaderHooks {
    std::string Fetched(const TexInfo& t, int i) const override {
        if (i != 0 || !(t.flags & kTexAtlasClamp)) return {};
        return "t0 = tex0.Sample(smp0, clamp(tc0.xy / tc0.w, ext.xy, ext.zw) + texsize[0].zw);\n";
    }
};
const AtlasHooks kAtlasHooks;

constexpr uint64_t kSourceCheck = 0x007F0002C0FFEE11ull;  // seed of the second source hash the disk cache keeps

ComPtr<ID3DBlob> CompileHlsl(const std::string& src, const std::string& entry, const std::string& profile,
                             uint64_t hash, uint64_t check) {
    ComPtr<ID3DBlob> code;
    std::string errors;
    if (profile.starts_with(kSpirvPrefix)) {
        code = CompileSpirv(src, entry, profile.substr(std::strlen(kSpirvPrefix)), errors);
    } else {
        ComPtr<ID3DBlob> err;
        HRESULT hr = D3DCompile(src.data(), src.size(), nullptr, nullptr, nullptr, entry.c_str(), profile.c_str(),
                                D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &code, &err);
        if (FAILED(hr)) {
            code = nullptr;
            errors = err ? static_cast<const char*>(err->GetBufferPointer()) : "?";
        }
    }
    if (!code) {
        LOGE("shaders: %s compile failed: %s", profile.c_str(), errors.c_str());
        LOGE("%s", src.c_str());
        return nullptr;
    }
    cache::AddShader(hash, check, code.Get());
    return code;
}

// D3DCMP_LESSEQUAL
constexpr uint32_t kZFuncLessEqual = 0x203;

// depth tested LESSEQUAL with no depth write: a pass laid over geometry drawn before, such as the shadow projection
bool OverlayPass(const State& s) {
    bool zwrite = SimpleState(s, kMZWriteEnable) != 0;
    return s.rs[kRsZEnable] && !zwrite && SimpleState(s, kMZFunc) == kZFuncLessEqual;
}

// vertex shader cache key salts
constexpr uint64_t kDeclarationSalt = 0x10000;    // fixed function seed, above the 16 bit register mask
constexpr uint64_t kPretransformedSalt = 0x5A5A;  // screen space fixed function vertices, apart from untransformed
constexpr uint64_t kQuadSalt = 0xC3C30000;        // the QuadHlsl variant, apart from the plain shader
constexpr uint64_t kOverlaySalt = 0x3C3C0000;     // the OverlayHlsl variant

// world units of view depth an overlay pass is pulled toward the camera by (1/256): positions from different
// transforms round apart by up to 3e-4 of them near the camera, past what the 16 unit depth bias covers there
constexpr const char* kOverlayPull = "0.00390625";

// moves z by (1 - z) * pull / w, a pull along view depth: it grows near the camera as the rounding gap does,
// while x, y and w stay as they were
std::string OverlayHlsl(std::string s) {
    auto pull = [&](const char* at, const std::string& v) {
        size_t p = s.find(at);
        if (p == std::string::npos) return;
        std::string pulled = "(" + v + ".w - " + v + ".z) / " + v + ".w * " + kOverlayPull;
        s.insert(p, "    if (" + v + ".w > 0) " + v + ".z -= " + pulled + ";\n");
    };
    pull("    o.pos = q;\n", "q");
    return s;
}

// fixed function clip position: the world times the view projection row by row, as a program's dp4 chain runs
constexpr const char* kFixedClip = "    float4 cp = mul(ip, wvp);\n";
constexpr const char* kProgramClip = R"(    precise float4 cp = mac_mul(ip.xxxx, wvp[0]);
    cp = mac_mul(ip.yyyy, wvp[1]) + cp;
    cp = mac_mul(ip.zzzz, wvp[2]) + cp;
    cp = mac_mul(ip.wwww, wvp[3]) + cp;
)";

// to the screen through c-38 and c-37 as the library's program epilogue does, then the vertex program epilogue
constexpr const char* kFixedScreen = R"(    // like the pretransformed ones, target sized passes end half a console pixel short of the far edges
    float2 sp = (float2(cp.x, -cp.y) / cp.w + 1) * 0.5 * surf.xy;
    if (surf.w == 0 && abs(sp.x - (surf.x - 0.5)) < 1e-3) cp.x = cp.w;
    if (surf.w == 0 && abs(sp.y - (surf.y - 0.5)) < 1e-3) cp.y = -cp.w;
    o.pos = cp;
)";
constexpr const char* kProgramScreen = R"(    precise float4 rw = ilu_rcc(cp.w);
    oPos.xyz = mac_mul(cp.xyzz, c[58].xyzz).xyz;
    oPos.xyz = (mac_mul(oPos.xyzz, rw.xxxx) + c[59].xyzz).xyz;
    oPos.w = cp.w;
    precise float4 p = oPos;
    p.w = magclamp(p.w);
    precise float4 q;
    if (surf.w == 0 && abs(p.x - (surf.x - 0.5)) < 1e-3) p.x = surf.x;
    if (surf.w == 0 && abs(p.y - (surf.y - 0.5)) < 1e-3) p.y = surf.y;
    q.x = p.x * 2 / surf.x - 1;
    q.y = 1 - p.y * 2 / surf.y;
    q.z = p.z * surf.z;
    q.xyz *= p.w;
    q.w = p.w;
    o.pos = q;
)";

// fog took the depth after the viewport's z range
constexpr const char* kFixedFog = "    o.fogamt = fogfactor(abs(cp.z));\n";
constexpr const char* kProgramFog = "    o.fogamt = fogfactor(abs((cp.z * c[58].z + cp.w * c[59].z) * surf.z));\n";

// The shadow projection programs redraw the fixed function world with LESSEQUAL and no depth write. Their view
// projection (c4 to c7) is the game's view times its projection, summed in the order MatMul sums, and the world is
// identity, so a fixed function position computed as a program computes it lands on the same depth bit for bit
std::string ProgramPositionHlsl(std::string s) {
    bool applied = true;
    auto swap = [&](const char* from, const char* to) {
        size_t p = s.find(from);
        if (p == std::string::npos) {
            applied = false;
            return;
        }
        s.replace(p, std::strlen(from), to);
    };
    swap(kFixedClip, kProgramClip);
    swap(kFixedScreen, kProgramScreen);
    swap(kFixedFog, kProgramFog);
    static bool reported = false;
    if (!applied && !reported) {
        reported = true;
        LOGE("shaders: the fixed function position no longer matches ProgramPositionHlsl");
    }
    return s;
}

// The game blends and alpha tests its whole world, so only a texture that carries alpha makes a surface see through
bool AlphaTexture(const State& s) {
    constexpr uint32_t kAlphaFormats[] = {0x02, 0x04, 0x06, 0x0B, 0x10, 0x12, 0x19, 0x1D};  // ARGB, P8, A8
    TextureDesc d;
    if (!s.textures[0] || !Describe(s.textures[0], d)) return false;
    Host host = Format(d.format).host;
    if (host == Host::BC2 || host == Host::BC3) return true;
    return std::find(std::begin(kAlphaFormats), std::end(kAlphaFormats), d.format) != std::end(kAlphaFormats);
}

// D3DRS_FOGTABLEMODE values
constexpr uint32_t kFogTableNone = 0;
constexpr float kFogTableLinear = 3.0f;

constexpr float kGlowBoxTexels = 3.0f;  // console texels across the box each wide tap averages

void FillTexelConstants(int i, const TextureDesc& d, const StageInfo& stages, DrawConstants& c) {
    c.texsize[i][0] = float(d.width);
    c.texsize[i][1] = float(d.height);
    if (!stages.rt[i]) return;
    float k = stages.k[i];
    // a 3 console texel box per tap keeps the console chain's glow width and brightness
    if (stages.wide[i] > 0) {
        float n = std::ceil(kGlowBoxTexels * stages.wide[i] * 0.5f);
        c.spread[i][0] = kGlowBoxTexels / (n * float(d.width) * k);
        c.spread[i][1] = kGlowBoxTexels / (n * float(d.height) * k);
        c.spread[i][2] = n;
    }
}

// sums left to right as the game's own multiply 0x3FE670 does, see ProgramPositionHlsl
void MatMul(const float* x, const float* y, float* o) {
    for (int r = 0; r < 4; r++) {
        for (int col = 0; col < 4; col++) {
            o[r * 4 + col] = x[r * 4] * y[col] + x[r * 4 + 1] * y[4 + col] + x[r * 4 + 2] * y[8 + col] +
                             x[r * 4 + 3] * y[12 + col];
        }
    }
}

// HLSL mul(row vector, matrix) with column major packing wants the transpose
void Transpose(const float* m, float* o) {
    for (int r = 0; r < 4; r++) {
        for (int col = 0; col < 4; col++) o[col * 4 + r] = m[r * 4 + col];
    }
}

void InverseTranspose3x3(const float* wv, float* n) {
    float det = wv[0] * (wv[5] * wv[10] - wv[6] * wv[9]) - wv[1] * (wv[4] * wv[10] - wv[6] * wv[8]) +
                wv[2] * (wv[4] * wv[9] - wv[5] * wv[8]);
    float id = det != 0 ? 1.0f / det : 0.0f;
    for (int r = 0; r < 3; r++) {
        for (int col = 0; col < 3; col++) {
            int r1 = (r + 1) % 3;
            int r2 = (r + 2) % 3;
            int c1 = (col + 1) % 3;
            int c2 = (col + 2) % 3;
            n[r * 4 + col] = (wv[r1 * 4 + c1] * wv[r2 * 4 + c2] - wv[r1 * 4 + c2] * wv[r2 * 4 + c1]) * id;
        }
    }
}

// D3DTRANSFORMSTATETYPE indices into s.transforms
constexpr size_t kTsView = 2;
constexpr size_t kTsProjection = 3;
constexpr size_t kTsTexture0 = 16;
constexpr size_t kTsWorld = 256;

// D3DLIGHT8 as floats: Type, Diffuse[4], Specular[4], Ambient[4], Position[3], Direction[3], Range, Falloff,
// Attenuation0 to 2, Theta, Phi
constexpr int kLightFloats = 26;
constexpr int kLightDiffuse = 1;
constexpr int kLightSpecular = 5;
constexpr int kLightAmbient = 9;
constexpr int kLightPosition = 13;
constexpr int kLightDirection = 16;
constexpr int kLightRange = 19;
constexpr int kLightFalloff = 20;
constexpr int kLightAttenuation0 = 21;
constexpr int kLightAttenuation1 = 22;
constexpr int kLightAttenuation2 = 23;
constexpr int kLightTheta = 24;
constexpr int kLightPhi = 25;

void LightToView(const std::array<uint32_t, kLightFloats>& l, const float* vm, float (&o)[7][4]) {
    float f[kLightFloats];
    std::memcpy(f, l.data(), sizeof(f));
    for (int j = 0; j < 4; j++) {
        o[0][j] = f[kLightDiffuse + j];
        o[1][j] = f[kLightSpecular + j];
        o[2][j] = f[kLightAmbient + j];
    }
    const float* pos = f + kLightPosition;
    const float* dir = f + kLightDirection;
    for (int j = 0; j < 3; j++) {
        o[3][j] = pos[0] * vm[j] + pos[1] * vm[4 + j] + pos[2] * vm[8 + j] + vm[12 + j];
        o[4][j] = dir[0] * vm[j] + dir[1] * vm[4 + j] + dir[2] * vm[8 + j];
    }
    o[3][3] = f[kLightRange];
    o[4][3] = f[kLightFalloff];
    o[5][0] = f[kLightAttenuation0];
    o[5][1] = f[kLightAttenuation1];
    o[5][2] = f[kLightAttenuation2];
    o[6][0] = std::cos(f[kLightTheta] * 0.5f);
    o[6][1] = std::cos(f[kLightPhi] * 0.5f);
}

// s.vsc holds the 192 vertex shader constants in hardware order: D3D register + 96
constexpr int kVsConstants = 192;
constexpr int kVsConstantBias = 96;

// floats in a DXGI vertex format, 0 for any other
uint32_t FloatCount(uint8_t format) {
    switch (format) {
        case DXGI_FORMAT_R32_FLOAT: return 1;
        case DXGI_FORMAT_R32G32_FLOAT: return 2;
        case DXGI_FORMAT_R32G32B32_FLOAT: return 3;
        case DXGI_FORMAT_R32G32B32A32_FLOAT: return 4;
        default: return 0;
    }
}

// a draw read straight from the title's buffers: the float inputs of its first vertices, by register
void CaptureRawInputs(CaptureLog& cap, const Assembled& a) {
    uint32_t shown = std::min<uint32_t>(a.vertex_count, kQuadVertices);
    for (int r = 0; r < 16; r++) {
        const VertexElement& e = a.elements[size_t(r)];
        uint32_t floats = FloatCount(e.format);
        if (!(a.regs >> r & 1) || !floats) continue;
        const VertexBuffer& vb = a.buffers[e.buffer];
        if (!vb.src || !vb.stride) continue;
        fprintf(cap.file, "\n     v%d", r);
        for (uint32_t v = 0; v < shown; v++) {
            uint64_t at = uint64_t(v) * vb.stride + e.offset;
            if (at + floats * 4 > vb.bytes) break;
            float x[4];
            std::memcpy(x, vb.src + at, floats * 4);
            fprintf(cap.file, " [");
            for (uint32_t k = 0; k < floats; k++) fprintf(cap.file, " %g", x[k]);
            fprintf(cap.file, " ]");
        }
    }
}

void CaptureInputs(CaptureLog& cap, const State& s, const Assembled& a, const DrawConstants& c) {
    fprintf(cap.file, "\n     verts");
    uint32_t n = 0;
    for (int r = 0; r < 16; r++) n += (a.regs >> r) & 1;
    for (size_t v = 0; v < std::min<size_t>(4, n ? a.vertices.size() / (n * 4) : 0); v++) {
        fprintf(cap.file, " [");
        for (uint32_t k = 0; k < n * 4; k++) fprintf(cap.file, " %g", a.vertices[v * n * 4 + k]);
        fprintf(cap.file, " ]");
    }
    if (a.vertices.empty()) CaptureRawInputs(cap, a);
    for (int r = 0; r < kVsConstants; r++) {
        const auto& v = s.vsc[r];
        if (v[0] || v[1] || v[2] || v[3]) {
            fprintf(cap.file, "\n     c%d %g %g %g %g", r - kVsConstantBias, v[0], v[1], v[2], v[3]);
        }
    }
    fprintf(cap.file, "\n     pc");
    for (size_t r = 0; r < std::size(c.pc); r++) {
        fprintf(cap.file, " (%.3f %.3f %.3f %.3f)", c.pc[r][0], c.pc[r][1], c.pc[r][2], c.pc[r][3]);
    }
}

// each shader once, as translated
void CaptureShader(CaptureLog& cap, const char* kind, uint64_t key, const std::string& src) {
    if (!cap.shaders.insert(key).second) return;
    char name[48];
    snprintf(name, sizeof(name), "%s_%016llX.hlsl", kind, (unsigned long long)key);
    if (FILE* f = _wfopen((cap.dir / name).c_str(), L"w")) {
        fwrite(src.data(), 1, src.size(), f);
        fclose(f);
    }
    fprintf(cap.file, "     %s\n", name);
}

// BMP file and info header: byte offsets of the fields WriteBmp writes
constexpr int kBmpHeaderBytes = 54;
constexpr int kBmpFileSize = 2;
constexpr int kBmpPixelOffset = 10;
constexpr int kBmpInfoSize = 14;
constexpr int kBmpWidth = 18;
constexpr int kBmpHeight = 22;  // negative: rows top down
constexpr int kBmpPlanes = 26;
constexpr int kBmpBitCount = 28;
constexpr int kBmpImageSize = 34;
constexpr uint32_t kBmpInfoBytes = 40;

// The sniper scope's mask: a quad in screen positions over the whole 640x480 screen, its program passes v0 and v9
// through (the library's own 2D quads read texture coordinates from register 2). On widescreen its u is spread about
// the middle, so the circle keeps its shape and the clamped black edge fills the sides
constexpr int kPositionReg = 0;
constexpr int kMaskTexcoordReg = 9;
constexpr int kIm2DTexcoordReg = 2;
constexpr uint32_t kQuadCorners = 4;
constexpr float kScreenWidth = 640;
constexpr float kScreenHeight = 480;

// the mask reads 0..1; the glow and flash passes over the screen read render targets in pixels
bool UnitCoordinates(const Assembled& a, int reg) {
    const VertexElement& e = a.elements[size_t(reg)];
    const VertexBuffer& vb = a.buffers[e.buffer];
    if (FloatCount(e.format) < 2 || !vb.src || !vb.stride) return false;
    if (uint64_t(a.vertex_count) * vb.stride > vb.bytes) return false;
    for (uint32_t v = 0; v < a.vertex_count; v++) {
        float uv[2];
        std::memcpy(uv, vb.src + size_t(v) * vb.stride + e.offset, sizeof(uv));
        bool unit = uv[0] >= 0 && uv[0] <= 1 && uv[1] >= 0 && uv[1] <= 1;
        if (!unit) return false;
    }
    return true;
}

// The float2 input's bounds when a small direct draw has exactly one and stage 0 reads it as it is: the part of the
// texture the draw shows, a sprite of a sheet for HUD and menu pieces
bool TexcoordBounds(const State& s, const Assembled& a, float lo[2], float hi[2]) {
    constexpr float kLo = -1e-4f;
    constexpr float kHi = 1.0001f;
    constexpr uint32_t kSmallDrawVertices = 4096;
    const auto& stage = s.tss[0];
    if (stage[kTssTexCoordIndex] || stage[kTssTextureTransformFlags]) return false;
    if (!a.vertices.empty() || !a.vertex_count || a.vertex_count > kSmallDrawVertices) return false;
    int found = -1;
    for (int r = 0; r < 16; r++) {
        if (!(a.regs >> r & 1) || a.elements[size_t(r)].format != DXGI_FORMAT_R32G32_FLOAT) continue;
        if (found >= 0) return false;
        found = r;
    }
    if (found < 0) return false;
    const VertexElement& e = a.elements[size_t(found)];
    const VertexBuffer& vb = a.buffers[e.buffer];
    if (!vb.src || !vb.stride || uint64_t(a.vertex_count) * vb.stride > vb.bytes) return false;
    lo[0] = lo[1] = kHi;
    hi[0] = hi[1] = kLo;
    for (uint32_t v = 0; v < a.vertex_count; v++) {
        float uv[2];
        std::memcpy(uv, vb.src + size_t(v) * vb.stride + e.offset, sizeof(uv));
        for (int i = 0; i < 2; i++) {
            if (!(uv[i] >= kLo && uv[i] <= kHi)) return false;
            lo[i] = std::min(lo[i], uv[i]);
            hi[i] = std::max(hi[i], uv[i]);
        }
    }
    return true;
}

// CopyRects' guest lists: src_rects RECTs, dst_points POINTs, all int32
constexpr uint32_t kGuestRectBytes = 16;
constexpr uint32_t kRectLeft = 0;
constexpr uint32_t kRectTop = 4;
constexpr uint32_t kRectRight = 8;
constexpr uint32_t kRectBottom = 12;
constexpr uint32_t kGuestPointBytes = 8;
constexpr uint32_t kPointX = 0;
constexpr uint32_t kPointY = 4;

// Brightness and contrast from 0 to 100, 50 each leaves the picture alone. Black and white stay put: contrast is an
// S curve about mid grey (slope 0.5 to 2), brightness a gamma from 2 to 0.5
void PictureCurve(uint32_t brightness, uint32_t contrast, uint8_t (&curve)[256]) {
    float k = std::exp2((float(contrast) - 50.0f) / 50.0f);
    float g = std::exp2((50.0f - float(brightness)) / 50.0f);
    for (int i = 0; i < 256; i++) {
        float x = float(i) / 255.0f;
        float y = x < 0.5f ? 0.5f * std::pow(2.0f * x, k) : 1.0f - 0.5f * std::pow(2.0f - 2.0f * x, k);
        float v = std::pow(y, g);
        curve[i] = uint8_t(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f));
    }
}

// Colour blind modes: Machado 2009 simulation at full severity, then Fidaner's daltonize, which moves the difference
// the eye loses into channels it still sees. Rows of protanopia, deuteranopia, tritanopia.
constexpr float kColourBlindSimulate[3][9] = {
    {0.152286f, 1.052583f, -0.204868f, 0.114503f, 0.786281f, 0.099216f, -0.003882f, -0.048116f, 1.051998f},
    {0.367322f, 0.860646f, -0.227968f, 0.280085f, 0.672501f, 0.047413f, -0.011820f, 0.042940f, 0.968881f},
    {1.255528f, -0.076749f, -0.178779f, -0.078411f, 0.930809f, 0.147602f, 0.004733f, 0.691367f, 0.303900f},
};
constexpr float kColourBlindShift[3][9] = {
    {0, 0, 0, 0.7f, 1, 0, 0.7f, 0, 1},
    {0, 0, 0, 0.7f, 1, 0, 0.7f, 0, 1},
    {1, 0, 0.7f, 0, 1, 0.7f, 0, 0, 0},
};

}  // namespace

double PerfMs(PerfClock::time_point t) {
    return std::chrono::duration<double, std::milli>(PerfClock::now() - t).count();
}

Perf g_perf;

// F3 captures only with diag::CaptureDir set
bool CaptureOn() {
    if (diag::CaptureDir().empty()) LOG_FIRST(1, "capture: set XBE_CAPTURE_DIR");
    return !diag::CaptureDir().empty();
}

void LogPerf() {
    static PerfClock::time_point perf_start = PerfClock::now();
    static uint64_t perf_frames = 0;
    perf_frames++;
    double el = PerfMs(perf_start);
    if (el >= 1000.0) {
        Perf& p = g_perf;
        double n = double(perf_frames);
        double host = p.draw + p.clear + p.copy + p.present + p.sync;
        LOGI("perf: %.1f fps %.2f ms/frame | host %.2f (draw %.2f: assemble %.2f bind %.2f [check %.2f, upload %.2f] "
             "compile %.2f; clear %.2f copy %.2f sync %.2f present %.2f [swap %.2f wait %.2f]) other %.2f",
             n * 1000.0 / el, el / n, host / n, p.draw / n, p.assemble / n, p.bind / n, p.sig / n, p.texup / n,
             p.compile / n, p.clear / n, p.copy / n, p.sync / n, p.present / n, p.swap / n, p.wait / n,
             (el - host) / n);
        LOGI("perf: title thread per frame: recording %.2f ms, waiting %.2f ms (%.1f waits: read-back %.2f "
             "resource %.2f fence %.2f flush %.2f copy %.2f, next frame %.2f) | read-backs waited for: %.1f lock, "
             "%.1f NOOVERWRITE",
             g_perf_capture_ns.exchange(0) / n / 1e6, g_perf_wait_ns.exchange(0) / n / 1e6,
             g_perf_waits.exchange(0) / n, g_perf_wait_kind_ns[0].exchange(0) / n / 1e6,
             g_perf_wait_kind_ns[1].exchange(0) / n / 1e6, g_perf_wait_kind_ns[2].exchange(0) / n / 1e6,
             g_perf_wait_kind_ns[3].exchange(0) / n / 1e6, g_perf_wait_kind_ns[4].exchange(0) / n / 1e6,
             g_perf_wait_kind_ns[5].exchange(0) / n / 1e6, g_perf_sync_block.exchange(0) / n,
             g_perf_sync_late.exchange(0) / n);
        LOGI("perf: per frame %.0f draws (%.0f raw) %.0fk verts %.1f MB upload %.1f overflow | %.0f checks %.2f MB "
             "hashed | %.1f tex uploads %.2f MB, %.1f new tex, %.1f new targets, %.1f target uploads, %.1f shrinks, "
             "%.1f read-backs %.1f late | %llu shaders %llu psos this second",
             p.draws / n, p.raw / n, p.verts / n / 1000.0, p.upload / n / 1048576.0, p.overflow / n, p.sigs / n,
             p.sig_bytes / n / 1048576.0, p.texups / n, p.texup_bytes / n / 1048576.0, p.newtex / n,
             p.targets / n, p.rtups / n, p.shrinks / n, p.syncs / n, p.lates / n,
             (unsigned long long)p.shaders, (unsigned long long)p.psos);
        g_perf = Perf{};
        perf_start = PerfClock::now();
        perf_frames = 0;
    }
}

// the output showing monitor mon, false when no adapter has it
bool FindOutput(IDXGIFactory4* factory, HMONITOR mon, DXGI_OUTPUT_DESC1& desc) {
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT a = 0; factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; a++) {
        ComPtr<IDXGIOutput> output;
        for (UINT o = 0; adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND; o++) {
            ComPtr<IDXGIOutput6> output6;
            if (FAILED(output.As(&output6)) || FAILED(output6->GetDesc1(&desc))) continue;
            if (desc.Monitor == mon) return true;
        }
    }
    return false;
}

// Windows' SDR content brightness on monitor mon, in nits
float SdrWhiteNits(HMONITOR mon) {
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    UINT32 path_count = 0;
    UINT32 mode_count = 0;
    if (!GetMonitorInfoW(mon, &info)) return kDefaultPaperNits;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) != ERROR_SUCCESS) {
        return kDefaultPaperNits;
    }
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
    LONG queried = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count, modes.data(),
                                      nullptr);
    if (queried != ERROR_SUCCESS) return kDefaultPaperNits;
    for (UINT32 i = 0; i < path_count; i++) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
        source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        source.header.size = sizeof(source);
        source.header.adapterId = paths[i].sourceInfo.adapterId;
        source.header.id = paths[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS) continue;
        if (std::wcscmp(source.viewGdiDeviceName, info.szDevice) != 0) continue;
        DISPLAYCONFIG_SDR_WHITE_LEVEL white{};
        white.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
        white.header.size = sizeof(white);
        white.header.adapterId = paths[i].targetInfo.adapterId;
        white.header.id = paths[i].targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&white.header) != ERROR_SUCCESS) break;
        return float(white.SDRWhiteLevel) * kSdrWhiteUnit;
    }
    return kDefaultPaperNits;
}

float Bits(uint32_t v) {
    float f;
    std::memcpy(&f, &v, 4);
    return f;
}

void Color(uint32_t argb, float* o) {
    o[0] = ((argb >> 16) & 255) / 255.0f;
    o[1] = ((argb >> 8) & 255) / 255.0f;
    o[2] = (argb & 255) / 255.0f;
    o[3] = (argb >> 24) / 255.0f;
}

// D3DBLEND constant alpha weighs every channel by the blend colour's alpha
bool UsesConstantAlpha(uint32_t blend) { return blend == kBlendConstantAlpha || blend == kBlendInvConstantAlpha; }

uint32_t CmpFunc(uint32_t v) {
    uint32_t n = v >= 0x200 && v <= 0x207 ? v - 0x200 : 7;
    return n + 1;
}

DXGI_FORMAT HostFormat(Host h) {
    switch (h) {
        case Host::BC1: return DXGI_FORMAT_BC1_UNORM;
        case Host::BC2: return DXGI_FORMAT_BC2_UNORM;
        case Host::BC3: return DXGI_FORMAT_BC3_UNORM;
        case Host::R32F: return DXGI_FORMAT_R32_FLOAT;
        default: return DXGI_FORMAT_B8G8R8A8_UNORM;
    }
}

// TexInfo::shadow of a depth texture
uint8_t ShadowDepthKind(uint32_t format) { return format == kFmtD16 || format == kFmtLinD16 ? 2 : 1; }

// bytes per row of a 32 bit surface in guest memory, rounded to 64
uint32_t GuestPitch(uint32_t width) { return (width * 4 + 63) & ~63u; }

uint32_t SimpleState(const State& s, uint32_t method) {
    return s.simple[method >> 2];
}

TexKind TextureKind(const TextureDesc& d) {
    if (d.cube) return kTexCube;
    if (d.depth > 1) return kTex3D;
    return kTex2D;
}

// a P8 texture is decoded with the stage's palette: 256 colours, fewer by the size code in the top two bits
void ReadStagePalette(const State& s, int stage, const TextureDesc& d, StagePalette& palette) {
    constexpr uint32_t kFmtP8 = 0x0B;          // D3DFMT_P8
    constexpr uint32_t kPaletteCommon = 0;     // D3DPalette: Common, its top two bits the size code
    constexpr uint32_t kPaletteData = 4;       // D3DPalette: Data, physical address of the colours
    constexpr uint32_t kPaletteSizeShift = 30;
    if (d.format != kFmtP8 || !s.palettes[size_t(stage)]) return;
    uint32_t header = s.palettes[size_t(stage)];
    palette.va = mem::VirtualFromPhysical(kernel::R32(header + kPaletteData));
    uint32_t size_code = kernel::R32(header + kPaletteCommon) >> kPaletteSizeShift;
    size_t bytes = (std::size(palette.colours) >> size_code) * sizeof(uint32_t);
    std::memcpy(palette.colours, kernel::HostPtr(palette.va), bytes);
    palette.hash = Hash(palette.colours, sizeof(palette.colours));
}

void InstallAtlasHooks() {
    if (!g_shader_hooks) g_shader_hooks = &kAtlasHooks;
}

uint64_t MemSig(uint32_t data, uint32_t total) {
    const uint8_t* p = static_cast<const uint8_t*>(kernel::HostPtr(data));
    uint64_t sig = Hash(&total, sizeof(total));
    g_perf.sigs++;
    g_perf.sig_bytes += total <= kSigWholeMax ? total : kSigSamples * kSigSampleBytes;
    if (total <= kSigWholeMax) return Hash(p, total, sig);
    for (uint32_t i = 0; i < kSigSamples; i++) {
        const uint8_t* sample = p + uint64_t(total - kSigSampleBytes) * i / (kSigSamples - 1);
        sig = Hash(sample, kSigSampleBytes, sig);
    }
    return sig;
}

// MemSig samples a big surface and misses small writes (XFONT text): after a Sync every byte is compared
bool Changed(const TargetBase& t) {
    if (t.drawn || t.read.empty()) return false;
    uint32_t row = t.gw * 4;
    uint32_t pitch = GuestPitch(t.gw);
    const uint8_t* p = static_cast<const uint8_t*>(kernel::HostPtr(t.data));
    for (uint32_t y = 0; y < t.gh; y++) {
        if (std::memcmp(p + size_t(y) * pitch, &t.read[size_t(y) * row], row)) return true;
    }
    return false;
}

// a lock alone proves nothing, reads lock too: only changed bytes mean the CPU wrote it
bool LatchCpuWrite(TargetBase& t) {
    uint64_t e = DirtyEpoch(t.data);
    if (e <= t.epoch) return false;
    t.epoch = e;
    uint64_t sig = MemSig(t.data, t.bytes);
    if (sig == t.sig && !Changed(t)) return false;
    t.sig = sig;
    return true;
}

// the pixels the CPU changed since the last Sync, opaque, the rest 0; t.read takes them
std::vector<uint8_t> LatchCpuChanges(TargetBase& t) {
    std::vector<uint8_t> px(t.read.size(), 0);
    uint32_t guest_pitch = GuestPitch(t.gw);
    const uint8_t* guest = static_cast<const uint8_t*>(kernel::HostPtr(t.data));
    for (uint32_t y = 0; y < t.gh; y++) {
        for (uint32_t x = 0; x < t.gw; x++) {
            const uint8_t* c = guest + size_t(y) * guest_pitch + x * 4;
            size_t i = (size_t(y) * t.gw + x) * 4;
            if (!std::memcmp(c, &t.read[i], 4)) continue;
            std::memcpy(&t.read[i], c, 4);
            std::memcpy(&px[i], c, 3);
            px[i + 3] = 255;
        }
    }
    return px;
}

// targets_ key of a surface's colour or depth target
uint64_t TargetMapKey(uint32_t data, bool depth) { return uint64_t(data) << 1 | (depth ? 1 : 0); }

// a guest rect scaled to the target and clamped to it
RECT ScaledRect(const TargetBase& t, int x0, int y0, int x1, int y1) {
    float sc = float(t.w) / t.gw;
    return {std::clamp<LONG>(LONG(x0 * sc), 0, t.w), std::clamp<LONG>(LONG(y0 * sc), 0, t.h),
            std::clamp<LONG>(LONG(x1 * sc), 0, t.w), std::clamp<LONG>(LONG(y1 * sc), 0, t.h)};
}

// the viewport in target pixels
RECT ViewRect(const Viewport& v, const TargetBase& t) {
    float sc = float(t.w) / t.gw;
    RECT r;
    r.left = std::clamp<LONG>(LONG(v.x * sc), 0, t.w);
    r.top = std::clamp<LONG>(LONG(v.y * sc), 0, t.h);
    r.right = std::clamp<LONG>(LONG((v.x + v.w) * sc), 0, t.w);
    r.bottom = std::clamp<LONG>(LONG((v.y + v.h) * sc), 0, t.h);
    return r;
}

uint64_t ShaderStore::Register(std::string src, const char* entry, const char* profile) {
    // one source can hold several entry points
    uint64_t profile_seed = Hash(profile, std::strlen(profile));
    uint64_t entry_seed = Hash(entry, std::strlen(entry), profile_seed);
    uint64_t hash = Hash(src.data(), src.size(), entry_seed);
    std::lock_guard lock(lock_);
    auto [it, fresh] = shaders_.try_emplace(hash);
    if (fresh) {
        it->second.check = Hash(src.data(), src.size(), kSourceCheck);
        it->second.text = std::move(src);
        it->second.entry = entry;
        it->second.profile = profile;
    }
    return hash;
}

ID3DBlob* ShaderStore::EnsureCode(uint64_t hash, bool compile, bool& pending) {
    std::unique_lock lock(lock_);
    Source& s = shaders_[hash];
    if (s.state == 0) {
        s.code = cache::FindShader(hash, s.check);
        if (s.code) {
            s.state = 2;
            s.text = {};
        }
    }
    while (s.state == 1) {
        if (!compile) {
            pending = true;
            return nullptr;
        }
        done_.wait(lock);
    }
    if (s.state == 2) return s.code.Get();
    if (!compile) {
        pending = true;
        return nullptr;
    }
    s.state = 1;
    std::string text = std::move(s.text);
    lock.unlock();
    ComPtr<ID3DBlob> code = CompileHlsl(text, s.entry, s.profile, hash, s.check);
    lock.lock();
    s.code = std::move(code);
    s.state = 2;
    done_.notify_all();
    return s.code.Get();
}

ID3DBlob* ShaderStore::Compile(const std::string& src, const char* entry, const char* profile) {
    uint64_t hash = Register(src, entry, profile);
    bool pending = false;
    return EnsureCode(hash, true, pending);
}

uint64_t ShaderStore::Check(uint64_t hash) {
    std::lock_guard lock(lock_);
    return shaders_[hash].check;
}

DrawShaders ClassifyShaders(const State& s, const Assembled& a, uint32_t count) {
    DrawShaders sh;
    // a shader made from a declaration alone (no program) is the fixed function pipeline on those inputs
    sh.prog = (s.vs_handle & 1) && s.vs && !s.vs->program.empty();
    // up to a quad with no depth test: it may be a pass over the whole target, see QuadHlsl; points never are
    bool points = a.topology == Topology::Points;
    sh.quad = count <= kQuadVertices && !s.rs[kRsZEnable] && !points;
    sh.fixed_transform = !sh.prog && !a.pretransformed;
    sh.overlay = (sh.prog || sh.fixed_transform) && OverlayPass(s);
    if (!sh.prog) sh.fk = MakeFixedKey(s);
    return sh;
}

// the program's hash is cached in the guest shader object
void EnsureProgramHash(const State& s) {
    if (!s.vs->hash) s.vs->hash = Hash(s.vs->program.data(), s.vs->program.size() * 4) | 1;
}

uint64_t VertexKey(const State& s, const Assembled& a, const DrawShaders& sh) {
    uint64_t seed = sh.prog ? s.vs->hash ^ a.regs : Hash(&s.vs_handle, 4, a.regs | kDeclarationSalt);
    uint64_t vkey = Hash(&a.decode, 8, seed);
    if (!sh.prog && a.pretransformed) vkey ^= kPretransformedSalt;
    if (sh.quad) vkey ^= kQuadSalt;
    if (sh.overlay) vkey ^= kOverlaySalt;
    if (!sh.prog) vkey = Hash(&sh.fk, sizeof(sh.fk), vkey);
    return vkey;
}

std::string VertexHlsl(const State& s, const Assembled& a, const DrawShaders& sh) {
    std::string src = sh.prog ? VertexProgramHlsl(s.vs->program, a.regs, a.decode)
                              : FixedVertexHlsl(a.regs, a.pretransformed, a.decode, sh.fk);
    if (sh.fixed_transform) src = ProgramPositionHlsl(std::move(src));
    if (sh.quad) return QuadHlsl(std::move(src));
    if (sh.overlay) return OverlayHlsl(std::move(src));
    return src;
}

void KeyBlend(const State& s, PsoKey& k) {
    k.blend = SimpleState(s, kMBlendEnable) != 0;
    if (k.blend) {
        k.src = SimpleState(s, kMSrcBlend);
        k.dst = SimpleState(s, kMDestBlend);
        k.op = SimpleState(s, kMBlendOp);
    }
    uint32_t cw = SimpleState(s, kMColorWriteEnable);
    // console ARGB bytes to D3D12 RGBA bits
    k.wmask = ((cw >> 16) & 1) | ((cw >> 8) & 1) << 1 | (cw & 1) << 2 | ((cw >> 24) & 1) << 3;
}

void KeyDepthStencil(const State& s, const Assembled& a, float ds_scale, PsoKey& k) {
    k.zen = s.rs[kRsZEnable] != 0;
    if (k.zen) {
        k.zwrite = SimpleState(s, kMZWriteEnable) != 0;
        k.zfunc = SimpleState(s, kMZFunc);
    }
    k.sten = s.rs[kRsStencilEnable] != 0;
    if (k.sten) {
        k.sfunc = SimpleState(s, kMStencilFunc);
        k.smask = SimpleState(s, kMStencilMask) & 0xFF;
        k.swmask = SimpleState(s, kMStencilWriteMask) & 0xFF;
        k.sfail = s.rs[kRsStencilFail];
        k.szfail = SimpleState(s, kMStencilZFail);
        k.spass = SimpleState(s, kMStencilPass);
    }
    // polygon offset: bias in depth buffer units, the target is always 24 bit; the slope is per console pixel,
    // and an upscaled target's pixels are smaller
    if (a.topology == Topology::Triangles && SimpleState(s, kMSolidOffsetEnable)) {
        k.zbias = int32_t(std::lround(Bits(SimpleState(s, kMDepthOffset)) * kDepth24Max / s.zscale));
        k.zslope = Bits(SimpleState(s, kMSlopeScale)) * ds_scale;
    }
}

void KeyOcclusionMark(PsoKey& k) {
    k.ao_mark = 1;
    k.sten = 1;
    k.sfunc = kStencilAlways;
    k.swmask = kAoStencilBit | kAoCharacterBit;
    k.sfail = kStencilKeep;
    k.szfail = kStencilKeep;
    k.spass = kStencilReplace;
}

bool Translucent(const State& s, const PsoKey& k) {
    for (int i = 0; i < 4; i++) {
        if (s.textures[i] && s.tss[size_t(i)][kTssAlphaKill] == kAlphaKillEnable) return true;
    }
    bool see_through = k.blend || SimpleState(s, kMAlphaTestEnable);
    return see_through && AlphaTexture(s);
}

// A vertex program pass laid over geometry drawn before (the shadow projection redraws the fixed function world
// with LESSEQUAL and no depth write). The console runs both through one transform unit with the same matrix, so
// the depths match bit for bit, as ProgramPositionHlsl makes them here for the identity world. Passes over geometry
// placed another way still round apart and lose rows of pixels to the depth test, which flickers as the camera
// moves, so they keep a small bias toward the camera and OverlayHlsl's pull near it.
void ApplyOverlayBias(const DrawShaders& sh, PsoKey& k) {
    if (!sh.overlay || k.zbias || k.zslope) return;
    k.zbias = kOverlayBias;
    k.zslope = kOverlaySlope;
}

void KeyRasterizer(const State& s, const Assembled& a, PsoKey& k) {
    uint32_t cull = s.rs[kRsCullMode];
    k.cull = cull != 0 && a.topology == Topology::Triangles;
    k.ccw = cull == kCullCw;  // culling clockwise leaves counter clockwise as the front
    k.fill = s.rs[kRsFillMode];
}

bool IsScopeMask(const State& s, const Assembled& a) {
    if (!game::Wide() || !s.textures[0]) return false;
    if (!a.vertices.empty() || a.vertex_count != kQuadCorners) return false;
    bool mask_texcoords = (a.regs >> kMaskTexcoordReg & 1) && !(a.regs >> kIm2DTexcoordReg & 1);
    if (!mask_texcoords || !UnitCoordinates(a, kMaskTexcoordReg)) return false;
    const VertexElement& e = a.elements[kPositionReg];
    const VertexBuffer& vb = a.buffers[e.buffer];
    if (FloatCount(e.format) < 2 || !vb.src || !vb.stride) return false;
    if (uint64_t(a.vertex_count) * vb.stride > vb.bytes) return false;
    float lo[2] = {kScreenWidth, kScreenHeight};
    float hi[2] = {0, 0};
    for (uint32_t v = 0; v < a.vertex_count; v++) {
        float p[2];
        std::memcpy(p, vb.src + size_t(v) * vb.stride + e.offset, sizeof(p));
        for (int i = 0; i < 2; i++) {
            lo[i] = std::min(lo[i], p[i]);
            hi[i] = std::max(hi[i], p[i]);
        }
    }
    return lo[0] == 0 && lo[1] == 0 && hi[0] == kScreenWidth && hi[1] == kScreenHeight;
}

// A small draw whose every float2 input lies in 0..1: sprites, HUD pieces, text, full screen passes. The console's
// pixel centres sample such a quad from its first texel to half a texel short of its far edge; upscaled, the far
// edge's last half texel is drawn too, and wrapped it blends in the opposite edge (thin dark lines on HUD sprites).
// Clamped, it takes the edge texel instead, which a wrapped texture used once over 0..1 has there anyway.
bool UnitTexcoords(const Assembled& a) {
    constexpr float kLo = -1e-4f;
    constexpr float kHi = 1.0001f;
    constexpr uint32_t kSmallDrawVertices = 4096;  // most vertices a small draw has
    if (!a.vertices.empty() || !a.vertex_count || a.vertex_count > kSmallDrawVertices) return false;
    bool any = false;
    for (int r = 0; r < 16; r++) {
        const VertexElement& e = a.elements[size_t(r)];
        if (!(a.regs >> r & 1) || e.format != DXGI_FORMAT_R32G32_FLOAT) continue;
        const VertexBuffer& vb = a.buffers[e.buffer];
        if (!vb.src || !vb.stride || uint64_t(a.vertex_count) * vb.stride > vb.bytes) return false;
        for (uint32_t v = 0; v < a.vertex_count; v++) {
            float uv[2];
            std::memcpy(uv, vb.src + size_t(v) * vb.stride + e.offset, sizeof(uv));
            if (!(uv[0] >= kLo && uv[0] <= kHi && uv[1] >= kLo && uv[1] <= kHi)) return false;
        }
        any = true;
    }
    return any;
}

// UnitTexcoords only changes stages that wrap
bool AnyStageWraps(const State& s) {
    for (const auto& t : s.tss) {
        if (t[kTssAddressU] == kTaddressWrap || t[kTssAddressV] == kTaddressWrap) return true;
    }
    return false;
}

// The console's pixel centres keep a sprite's samples about half a texel inside its part of the sheet. Upscaled,
// edge pixels sample nearer the part's border and blend in the next sprite: thin lines along HUD and menu pieces.
// Stage 0 is clamped half a texel inside the part instead.
void ApplyAtlasClamp(const State& s, const Assembled& a, StageInfo& stages) {
    TexInfo& info = stages.info[0];
    if (info.kind != kTex2D || info.rect || info.shadow || (info.flags & kTexWide)) return;
    TextureDesc d;
    if (!s.textures[0] || !Describe(s.textures[0], d) || !d.width || !d.height) return;
    float lo[2];
    float hi[2];
    if (!TexcoordBounds(s, a, lo, hi)) return;
    float half[2] = {0.5f / float(d.width), 0.5f / float(d.height)};
    for (int i = 0; i < 2; i++) {
        stages.atlas[i] = lo[i] + half[i];
        stages.atlas[2 + i] = std::max(hi[i] - half[i], stages.atlas[i]);
    }
    info.flags |= kTexAtlasClamp;
}

// u = 0.5 + (u - 0.5) / narrow on a copy of the vertices, the guest's own are left as they are
void SpreadScopeMask(Assembled& a, std::vector<uint8_t>& copy) {
    const VertexElement& e = a.elements[kMaskTexcoordReg];
    VertexBuffer& vb = a.buffers[e.buffer];
    copy.assign(vb.src, vb.src + vb.bytes);
    float narrow = game::Narrow();
    for (uint32_t v = 0; v < a.vertex_count; v++) {
        uint8_t* at = copy.data() + size_t(v) * vb.stride + e.offset;
        float u;
        std::memcpy(&u, at, sizeof(u));
        u = 0.5f + (u - 0.5f) / narrow;
        std::memcpy(at, &u, sizeof(u));
    }
    vb.src = copy.data();
}

// u clamped half a texel inside the mask, v left free
void ClampScopeMask(const State& s, StageInfo& stages) {
    constexpr float kFree = 1e9f;
    TextureDesc d;
    if (!Describe(s.textures[0], d) || !d.width) return;
    float half = 0.5f / float(d.width);
    stages.atlas[0] = half;
    stages.atlas[1] = -kFree;
    stages.atlas[2] = 1 - half;
    stages.atlas[3] = kFree;
    stages.info[0].flags |= kTexAtlasClamp;
}

D3D_PRIMITIVE_TOPOLOGY PrimitiveTopology(const Assembled& a) {
    if (a.topology == Topology::Points) return D3D_PRIMITIVE_TOPOLOGY_POINTLIST;
    if (a.topology == Topology::Lines) {
        return a.strip ? D3D_PRIMITIVE_TOPOLOGY_LINESTRIP : D3D_PRIMITIVE_TOPOLOGY_LINELIST;
    }
    return a.strip ? D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP : D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
}

void FillSurfaceConstants(const State& s, GuestExtent size, DrawConstants& c) {
    c.surf[0] = float(size.w);
    c.surf[1] = float(size.h);
    c.surf[2] = 1.0f / s.zscale;
    Color(s.rs[kRsFogColor], c.fog_color);
    c.misc[0] = float(SimpleState(s, kMAlphaRef) & 0xFF);
    c.misc[1] = SimpleState(s, kMAlphaTestEnable) ? float(CmpFunc(SimpleState(s, kMAlphaFunc)) - 1) : kAlphaTestAlways;
    c.misc[2] = float(CmpFunc(s.rs[kRsShadowFunc]) - 1);
    c.misc[3] = s.rs[kRsSpecularEnable] ? 1.0f : 0.0f;
}

// table mode none under a vertex program: oFog is the blend factor, passed on as linear fog from 1 to 0
void FillFogConstants(const State& s, bool vertex_program, DrawConstants& c) {
    if (!s.rs[kRsFogEnable]) return;
    if (vertex_program && s.rs[kRsFogTableMode] == kFogTableNone) {
        c.fog[0] = 1.0f;
        c.fog[1] = 0.0f;
        c.fog[2] = 0.0f;
        c.fog[3] = kFogTableLinear;
        return;
    }
    c.fog[0] = Bits(s.rs[kRsFogStart]);
    c.fog[1] = Bits(s.rs[kRsFogEnd]);
    c.fog[2] = Bits(s.rs[kRsFogDensity]);
    c.fog[3] = float(s.rs[kRsFogTableMode]);
}

void FillCombinerConstants(const State& s, DrawConstants& c) {
    for (int i = 0; i < 8; i++) {
        Color(SimpleState(s, kMPsConstant0 + i * 4), c.pc[i * 2]);
        Color(SimpleState(s, kMPsConstant1 + i * 4), c.pc[i * 2 + 1]);
    }
    Color(SimpleState(s, kMPsFinalConstant0), c.pc[16]);
    Color(SimpleState(s, kMPsFinalConstant1), c.pc[17]);
    Color(s.rs[kRsTextureFactor], c.tfactor);
}

// the XDK's screen space offset puts the console's positions half a pixel right and down of the host's, unless a
// program writes them without c-37; render target reads move back that far (TexUv)
float RenderTargetShift(const State& s, const DrawShaders& sh, float target_scale) {
    bool offset = !sh.prog || ReadsViewportOffset(s.vs->program);
    return offset ? -0.5f * target_scale : 0.0f;
}

void FillTextureConstants(const State& s, const StageInfo& stages, float rt_shift, DrawConstants& c) {
    for (int i = 0; i < 4; i++) {
        TextureDesc d;
        if (s.textures[size_t(i)] && Describe(s.textures[size_t(i)], d)) FillTexelConstants(i, d, stages, c);
        if (stages.rt[i]) c.rtshift[i] = rt_shift;
        const auto& t = s.tss[size_t(i)];
        c.bump[i][0] = Bits(t[kTssBumpEnvMat00]);
        c.bump[i][1] = Bits(t[kTssBumpEnvMat01]);
        c.bump[i][2] = Bits(t[kTssBumpEnvMat10]);
        c.bump[i][3] = Bits(t[kTssBumpEnvMat11]);
        c.bumpl[i][0] = Bits(t[kTssBumpEnvLScale]);
        c.bumpl[i][1] = Bits(t[kTssBumpEnvLOffset]);
    }
}

// world, view, projection; ProgramPositionHlsl takes it to the viewport
void FillTransformConstants(const State& s, DrawConstants& c) {
    float wv[16];
    float wvp[16];
    MatMul(s.transforms[kTsWorld].data(), s.transforms[kTsView].data(), wv);
    MatMul(wv, s.transforms[kTsProjection].data(), wvp);
    Transpose(wvp, c.wvp);
    Transpose(wv, c.wv);
    // normals take the inverse transpose of the upper 3x3
    float n[16] = {};
    InverseTranspose3x3(wv, n);
    Transpose(n, c.wvn);
    for (int t = 0; t < 4; t++) Transpose(s.transforms[kTsTexture0 + size_t(t)].data(), c.tm[t]);
}

void FillLightConstants(const State& s, const FixedKey& fk, DrawConstants& c) {
    std::memcpy(c.mat, s.material.data(), sizeof(float) * 16);
    c.mat[4][0] = s.material[16];
    Color(s.rs[kRsAmbient], c.amb);
    // lights to view space
    const float* vm = s.transforms[kTsView].data();
    for (int i = 0; i < 8; i++) {
        if (!((fk.types >> (i * 2)) & 3)) continue;
        LightToView(s.lights[size_t(i)], vm, c.lt[i]);
    }
}

// A fading model draws with constant alpha, which ignores its textures' alpha: cut out parts (the dinner jacket's
// flower) would show their transparent texels black, so texels under half alpha are left out instead
void CutFadeCoverage(DrawConstants& c) {
    constexpr float kHalfAlpha = 127.0f;
    constexpr uint32_t kCmpGreater = 0x204;  // D3DCMP_GREATER
    c.misc[0] = kHalfAlpha;
    c.misc[1] = float(CmpFunc(kCmpGreater) - 1);
}

void OcclusionConstants(const Viewport& v, const RECT& r, const float p[4 * kOcclusionRects], float c[kAoConstants]) {
    float zr = v.max_z - v.min_z;
    float w = float(r.right - r.left);
    float h = float(r.bottom - r.top);
    const float out[kAoConstants] = {p[0], p[1], p[2], p[3], p[4] * zr, v.min_z + p[5] * zr, 0, 0,
                                     float(r.left), float(r.top), w, h, kAoRadius, kAoMaxSpan * h, 0, 0,
                                     p[8], p[9], p[10], 0, p[12], p[13], p[14], 0};
    std::memcpy(c, out, sizeof(out));
}

GuestRect ReadGuestRect(uint32_t rects, uint32_t i) {
    uint32_t r = rects + i * kGuestRectBytes;
    GuestRect g;
    g.left = int32_t(kernel::R32(r + kRectLeft));
    g.top = int32_t(kernel::R32(r + kRectTop));
    g.right = int32_t(kernel::R32(r + kRectRight));
    g.bottom = int32_t(kernel::R32(r + kRectBottom));
    return g;
}

GuestPoint ReadGuestPoint(uint32_t points, uint32_t i) {
    uint32_t p = points + i * kGuestPointBytes;
    GuestPoint g;
    g.x = int32_t(kernel::R32(p + kPointX));
    g.y = int32_t(kernel::R32(p + kPointY));
    return g;
}

// without dst_points the rect lands where it is
DrawnRect ReadDrawnRect(uint32_t src_rects, uint32_t dst_points, uint32_t i) {
    GuestRect g = ReadGuestRect(src_rects, i);
    DrawnRect r;
    r.x0 = float(g.left);
    r.y0 = float(g.top);
    r.x1 = float(g.right);
    r.y1 = float(g.bottom);
    r.dx = r.x0;
    r.dy = r.y0;
    if (dst_points) {
        GuestPoint p = ReadGuestPoint(dst_points, i);
        r.dx = float(p.x);
        r.dy = float(p.y);
    }
    return r;
}

// a guest coordinate read as unsigned, times the host scale
UINT ScaleUnsigned(int32_t v, float sc) { return UINT(uint32_t(v) * sc); }

uint32_t PictureSetting() { return game::Opt().brightness << 8 | game::Opt().contrast; }

// the game's ramp from its brightness screen, then the brightness and contrast settings over it
bool FillGammaRamp(const uint8_t* game, uint8_t (&bgra)[256 * 4]) {
    uint8_t curve[256];
    PictureCurve(game::Opt().brightness, game::Opt().contrast, curve);
    auto shown = [&](int channel, int i) { return curve[game ? game[channel + i] : i]; };
    bool identity = true;
    for (int i = 0; i < 256; i++) {
        uint8_t* p = bgra + i * 4;
        p[0] = shown(kRampBlue, i);
        p[1] = shown(kRampGreen, i);
        p[2] = shown(kRampRed, i);
        p[3] = 255;
        identity &= p[0] == i && p[1] == i && p[2] == i;
    }
    return !identity;
}

// mode 1 to 3: identity + shift * (identity - simulate)
std::array<float, 9> ColourBlindMatrix(uint32_t mode) {
    const float* sim = kColourBlindSimulate[mode - 1];
    const float* shift = kColourBlindShift[mode - 1];
    std::array<float, 9> m{};
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) {
            float lost = 0;
            for (int k = 0; k < 3; k++) lost += shift[r * 3 + k] * (float(k == c) - sim[k * 3 + c]);
            m[r * 3 + c] = float(r == c) + lost;
        }
    }
    return m;
}

void StartCapture(CaptureLog& cap) {
    SYSTEMTIME tm;
    GetLocalTime(&tm);
    char stamp[32];
    snprintf(stamp, sizeof(stamp), "%02u%02u%02u", tm.wHour, tm.wMinute, tm.wSecond);
    std::error_code ec;
    cap.dir = std::filesystem::weakly_canonical(app::ExeDir() / diag::CaptureDir() / stamp, ec);
    std::filesystem::create_directories(cap.dir, ec);
    cap.file = _wfopen((cap.dir / "frame.txt").c_str(), L"w");
    cap.i = cap.rt = 0;
    cap.seen.clear();
    cap.shaders.clear();
}

void WriteDrawLine(CaptureLog& cap, const State& s, const DrawCall& d, const PsoKey& k, const DrawConstants& c) {
    fprintf(cap.file,
            "%04u draw rt %08X ds %08X prim %u count %u vs %08X ps %08X blend %u %X %X zen %u %X zwrite %u "
            "zbias %d %.2f cull %u cw %X c0 %.3f %.3f %.3f %.3f",
            cap.i++, s.rt.data, d.ds, d.prim, d.count, s.vs_handle, s.ps ? s.ps->handle : 0, k.blend,
            k.src, k.dst, k.zen, k.zfunc, k.zwrite, k.zbias, k.zslope, k.cull, k.wmask, c.pc[0][0], c.pc[0][1],
            c.pc[0][2], c.pc[0][3]);
    fprintf(cap.file, " fog %.0f %g %g %.3f %.3f %.3f", c.fog[3], c.fog[0], c.fog[1], c.fog_color[0], c.fog_color[1],
            c.fog_color[2]);
}

// small draws: their inputs and constants; then ends the draw's line
void EndDrawLine(CaptureLog& cap, const State& s, const Assembled& a, uint32_t count, const DrawConstants& c) {
    if (count <= kQuadVertices) CaptureInputs(cap, s, a, c);
    fputc('\n', cap.file);
}

void CaptureShaders(CaptureLog& cap, const State& s, const Assembled& a, const DrawShaders& sh, const PixelKey& pk) {
    CaptureShader(cap, "vs", sh.vkey, VertexHlsl(s, a, sh));
    CaptureShader(cap, "ps", sh.pkey, PixelHlsl(pk));
}

void WriteBmp(const CaptureLog& cap, const char* name, const std::vector<uint8_t>& px, uint32_t w, uint32_t h) {
    FILE* f = _wfopen((cap.dir / (std::string(name) + ".bmp")).c_str(), L"wb");
    if (!f) return;
    uint8_t hd[kBmpHeaderBytes] = {'B', 'M'};  // BITMAPFILEHEADER and BITMAPINFOHEADER, top down 32 bit
    auto put = [&](int o, uint32_t v) { std::memcpy(hd + o, &v, 4); };
    put(kBmpFileSize, kBmpHeaderBytes + uint32_t(px.size()));
    put(kBmpPixelOffset, kBmpHeaderBytes);
    put(kBmpInfoSize, kBmpInfoBytes);
    put(kBmpWidth, w);
    put(kBmpHeight, uint32_t(-int32_t(h)));
    hd[kBmpPlanes] = 1;
    hd[kBmpBitCount] = 32;
    put(kBmpImageSize, uint32_t(px.size()));
    fwrite(hd, 1, kBmpHeaderBytes, f);
    fwrite(px.data(), 1, px.size(), f);
    fclose(f);
}

app::Renderer Renderer(app::Renderer setting) { return setting; }

std::unique_ptr<Backend> CreateRenderer(app::Renderer setting) {
    if (setting == app::Renderer::Vulkan) return CreateVulkanBackend();
    if (setting == app::Renderer::D3D11) return CreateD3D11Backend();
    return CreateBackend();
}

bool D3D12Supported() {
    Microsoft::WRL::ComPtr<IDXGIFactory6> f6;
    Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&f6)))) return false;
    // the adapter the renderer asks for first: the dedicated GPU on hybrid laptops
    HRESULT found = f6->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter));
    if (FAILED(found)) return false;
    DXGI_ADAPTER_DESC1 ad{};
    adapter->GetDesc1(&ad);
    if (ad.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) return false;
    // no device out: the runtime only checks
    return SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), nullptr));
}

}  // namespace gpu
