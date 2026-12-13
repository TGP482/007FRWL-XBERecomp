#pragma once
// What the Direct3D 11 and 12 renderers share: formats and sizes, guest state read into draw constants and pipeline
// keys, target bookkeeping, shader sources, the perf diagnostic and the frame capture's log
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3dcommon.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "core/diag.h"
#include "d3d/occlusion.h"
#include "d3d/pass_hlsl.h"
#include "gpu/backend.h"
#include "gpu/shaders.h"
#include "gpu/target.h"
#include "gpu/texture.h"
#include "gpu/vertex.h"

namespace gpu {

constexpr DXGI_FORMAT kBgra = DXGI_FORMAT_B8G8R8A8_UNORM;
// HDR10 output: back buffers in PQ over BT.2020; SDR white and peak in nits when Windows can't tell
constexpr DXGI_FORMAT kHdr10Format = DXGI_FORMAT_R10G10B10A2_UNORM;
constexpr DXGI_FORMAT kOutFrameFormat = DXGI_FORMAT_R16G16B16A16_UNORM;  // the frame before PQ
constexpr float kDefaultPaperNits = 200.0f;
constexpr float kDefaultPeakNits = 1000.0f;
constexpr float kMaxPeakNits = 4000.0f;  // brighter is a display without calibration reporting PQ's 10000
// longest a frame missing draws still on the build threads keeps the last whole frame on screen instead
constexpr auto kHoldMax = std::chrono::milliseconds(50);

// perf diagnostic: where a frame's time goes, logged once a second with diag::Perf
using PerfClock = std::chrono::steady_clock;
double PerfMs(PerfClock::time_point t);
struct Perf {
    // milliseconds
    double draw = 0;
    double assemble = 0;
    double bind = 0;
    double sig = 0;
    double texup = 0;
    double compile = 0;
    double clear = 0;
    double copy = 0;
    double present = 0;
    double wait = 0;
    double swap = 0;
    double sync = 0;
    // counts and bytes
    uint64_t draws = 0;
    uint64_t verts = 0;
    uint64_t upload = 0;
    uint64_t overflow = 0;
    uint64_t sigs = 0;
    uint64_t sig_bytes = 0;
    uint64_t texups = 0;
    uint64_t texup_bytes = 0;
    uint64_t newtex = 0;
    uint64_t targets = 0;
    uint64_t rtups = 0;
    uint64_t shrinks = 0;
    uint64_t syncs = 0;
    uint64_t psos = 0;
    uint64_t shaders = 0;
    uint64_t raw = 0;
    uint64_t lates = 0;
};
extern Perf g_perf;
struct PerfScope {
    double& acc;
    bool on = diag::Perf();
    PerfClock::time_point t = on ? PerfClock::now() : PerfClock::time_point{};
    ~PerfScope() {
        if (on) acc += PerfMs(t);
    }
};

// ambient occlusion
constexpr int kAoConstants = 24;  // kAoHlsl's b1
constexpr DXGI_FORMAT kAoFormat = DXGI_FORMAT_R16G16_FLOAT;
constexpr float kAoRadius = 0.8f;    // world units, the engine's are metres
constexpr float kAoMaxSpan = 0.15f;  // of the view's height, the most one pixel's samples may cover

// D3DBLEND, the console uses GL values
constexpr uint32_t kBlendDestColor = 0x306;  // D3DBLEND_DESTCOLOR
constexpr uint32_t kBlendConstantAlpha = 0x8003;
constexpr uint32_t kBlendInvConstantAlpha = 0x8004;

struct PsoKey {
    uint64_t vs;
    uint64_t ps;
    uint32_t regs;
    uint32_t topo;
    uint32_t has_rt;
    uint32_t has_ds;
    uint32_t elements[16];  // per register: DXGI format, buffer << 8, offset << 16
    uint32_t blend;
    uint32_t src;
    uint32_t dst;
    uint32_t op;
    uint32_t wmask;
    uint32_t zen;
    uint32_t zwrite;
    uint32_t zfunc;
    uint32_t sten;
    uint32_t sfunc;
    uint32_t smask;
    uint32_t swmask;
    uint32_t sfail;
    uint32_t szfail;
    uint32_t spass;
    uint32_t cull;
    uint32_t ccw;
    uint32_t fill;
    int32_t zbias;
    float zslope;
    uint32_t rtfmt;
    uint32_t msaa;     // samples of a multisampled target, 0 without
    uint32_t ao_mark;  // the stencil holds ambient occlusion's mark, not the game's state
};

// Blit's settings past the source and its rectangle
struct BlitOptions {
    bool gamma = false;       // through the gamma lookup
    bool alpha = false;       // the source's alpha, else 1
    uint32_t taps = 1;        // n x n box filter per pixel
    float mul = 1;            // colour scale
    DXGI_FORMAT rtv = kBgra;  // the target's format
    bool over = false;        // premultiplied over the target, which keeps its alpha
    uint32_t samples = 1;     // the target's
    const float* colour = nullptr;  // 3x3 colour matrix by rows, nullptr leaves colours alone
};

// TexInfo flag bit 0, an extension's bit, free while none is installed
constexpr uint8_t kTexAtlasClamp = 1;

// what the constants and the pixel shader read of a draw's four texture stages
struct StageInfo {
    TexInfo info[4];
    bool rt[4] = {};            // stage samples a render target
    float k[4] = {1, 1, 1, 1};  // Extension::Sample's k
    float wide[4] = {};         // host texels per console texel of a target read into a smaller one, 0 otherwise
    float atlas[4] = {};        // kTexAtlasClamp: stage 0's sample bounds, u and v low then high
};

// a draw's shaders: what they are made from, their cache keys and their source hashes
struct DrawShaders {
    bool prog = false;  // a vertex program, else the fixed function pipeline
    bool quad = false;
    bool fixed_transform = false;  // fixed function on untransformed vertices: the shader reads matrices and lights
    bool overlay = false;  // a transformed pass over geometry drawn before: OverlayHlsl and ApplyOverlayBias
    FixedKey fk;
    uint64_t vkey = 0;
    uint64_t vh = 0;
    uint64_t pkey = 0;
    uint64_t ph = 0;
};

// the render target's console size in pixels, or the depth buffer's without one
struct GuestExtent {
    uint32_t w;
    uint32_t h;
};

constexpr uint64_t kOtherSizeKey = 1ull << 33;  // above the address and depth bits

// a P8 texture's palette: its colours, their address (part of the texture's key) and their hash, all 0 without one
struct StagePalette {
    uint32_t colours[256] = {};
    uint32_t va = 0;
    uint64_t hash = 0;
};

constexpr float kUpscaledMin = 1.01f;  // host texels per console texel past rounding: the target is upscaled

// D3DTEXF: 1 point, 2 linear, 3 anisotropic
constexpr uint32_t kTexfLinear = 2;
constexpr uint32_t kTexfAnisotropic = 3;
// D3DTADDRESS values the samplers test
constexpr uint32_t kTaddressWrap = 1;
constexpr uint32_t kTaddressClamp = 3;

constexpr uint32_t kQuadVertices = 6;  // a quad drawn as two triangles

constexpr uint64_t kPixelKeySalt = 0x9E3779B97F4A7C15ull;

constexpr uint32_t kFillWireframe = 0x1B01;  // D3DFILL_WIREFRAME
constexpr uint32_t kCullCw = 0x900;          // D3DCULL_CW

constexpr float kDepth24Max = 16777215.0f;  // 2^24 minus 1: a 24 bit depth buffer's units per 1.0

// stencil bit 7 marks a blended or alpha tested surface for the occlusion pass, bit 6 a character; the game never
// tests stencil
constexpr uint32_t kAoStencilBit = 0x80;
constexpr uint32_t kAoCharacterBit = 0x40;
constexpr uint32_t kStencilAlways = 0x207;    // D3DCMP_ALWAYS
constexpr uint32_t kStencilKeep = 0x1E00;     // D3DSTENCILOP_KEEP
constexpr uint32_t kStencilReplace = 0x1E01;  // D3DSTENCILOP_REPLACE
constexpr uint32_t kAlphaKillEnable = 4;      // D3DTALPHAKILL_ENABLE

// pulls an overlay pass toward the camera: 16 units of a 24 bit depth buffer, a quarter of the depth slope
constexpr int32_t kOverlayBias = -16;
constexpr float kOverlaySlope = -0.25f;

// alpha test off: compare always, in CmpFunc() minus 1 terms like the enabled test
constexpr float kAlphaTestAlways = 7.0f;

struct GuestRect {
    int32_t left;
    int32_t top;
    int32_t right;
    int32_t bottom;
};

struct GuestPoint {
    int32_t x;
    int32_t y;
};

// a drawn copy's rect in guest pixels: the source corners and where it lands
struct DrawnRect {
    float x0 = 0;
    float y0 = 0;
    float x1 = 0;
    float y1 = 0;
    float dx = 0;
    float dy = 0;
};

// a drawn copy's taps round down a ratio a hair over a whole number
constexpr float kTapsSlack = 1e-3f;

// a gamma ramp holds the red, green and blue ramps, 256 entries each
constexpr int kRampRed = 0;
constexpr int kRampGreen = 256;
constexpr int kRampBlue = 512;

// SMAA's own targets: edges, then blend weights, then the blended frame in the frame's format
constexpr DXGI_FORMAT kSmaaEdgeFormat = DXGI_FORMAT_R8G8_UNORM;
constexpr DXGI_FORMAT kSmaaWeightFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
// a lookup texture's format, size and bytes
struct SmaaLookup {
    DXGI_FORMAT fmt;
    uint32_t w;
    uint32_t h;
    uint32_t bpp;  // bytes per texel
    const uint8_t* data;
};

// a ShaderStore profile with this in front compiles to SPIR-V for the Vulkan renderer
inline constexpr const char* kSpirvPrefix = "spirv:";
inline constexpr const char* kSpirvVs = "spirv:vs_6_0";
inline constexpr const char* kSpirvGs = "spirv:gs_6_0";
inline constexpr const char* kSpirvPs = "spirv:ps_6_0";

// shaders by source hash: Register keeps the source, EnsureCode finds the bytecode on disk or compiles it; with
// compile false it only looks, and sets pending where the compiler is needed. Compile does both
class ShaderStore {
public:
    uint64_t Register(std::string src, const char* entry, const char* profile);
    ID3DBlob* EnsureCode(uint64_t hash, bool compile, bool& pending);
    ID3DBlob* Compile(const std::string& src, const char* entry, const char* profile);
    uint64_t Check(uint64_t hash);  // the second source hash the disk cache keeps

private:
    struct Source {
        std::string text;
        std::string entry;
        std::string profile;
        Microsoft::WRL::ComPtr<ID3DBlob> code;
        uint64_t check = 0;
        uint8_t state = 0;  // 0 source only, 1 compiling, 2 done (no code: it failed)
    };
    std::unordered_map<uint64_t, Source> shaders_;  // build threads too, under lock_
    std::mutex lock_;
    std::condition_variable done_;
};

// one F3 frame capture: every draw in a text file, each target as the frame leaves it, the textures it read
struct CaptureLog {
    FILE* file = nullptr;
    std::filesystem::path dir;
    uint32_t i = 0;   // the next line's number
    uint32_t rt = 0;  // surface data of the target the frame is drawing to
    std::unordered_set<uint32_t> seen;     // textures saved
    std::unordered_set<uint64_t> shaders;  // shaders written
};
// a draw as its capture line has it: ds the depth surface bound, 0 without
struct DrawCall {
    uint32_t prim;
    uint32_t count;
    uint32_t ds;
};

// diagnostics
bool CaptureOn();  // F3 captures only with diag::CaptureDir set
void LogPerf();    // once a second with diag::Perf

// HDR10 output
bool FindOutput(IDXGIFactory4* factory, HMONITOR mon, DXGI_OUTPUT_DESC1& desc);
float SdrWhiteNits(HMONITOR mon);

// guest values
float Bits(uint32_t v);
void Color(uint32_t argb, float* o);
bool UsesConstantAlpha(uint32_t blend);
// D3DCMP_NEVER 0x200 to D3DCMP_ALWAYS 0x207 as Direct3D 11 and 12 number them, from 1
uint32_t CmpFunc(uint32_t v);
DXGI_FORMAT HostFormat(Host h);
uint8_t ShadowDepthKind(uint32_t format);
uint32_t GuestPitch(uint32_t width);
uint32_t SimpleState(const State& s, uint32_t method);
TexKind TextureKind(const TextureDesc& d);
void ReadStagePalette(const State& s, int stage, const TextureDesc& d, StagePalette& palette);
void InstallAtlasHooks();  // stage 0's atlas clamp in the pixel shaders, unless an extension brought its own

// targets
uint64_t MemSig(uint32_t data, uint32_t total);
bool Changed(const TargetBase& t);
bool LatchCpuWrite(TargetBase& t);
std::vector<uint8_t> LatchCpuChanges(TargetBase& t);
uint64_t TargetMapKey(uint32_t data, bool depth);
RECT ScaledRect(const TargetBase& t, int x0, int y0, int x1, int y1);
RECT ViewRect(const Viewport& v, const TargetBase& t);

// shaders and pipeline keys
DrawShaders ClassifyShaders(const State& s, const Assembled& a, uint32_t count);
void EnsureProgramHash(const State& s);
uint64_t VertexKey(const State& s, const Assembled& a, const DrawShaders& sh);
std::string VertexHlsl(const State& s, const Assembled& a, const DrawShaders& sh);
void KeyBlend(const State& s, PsoKey& k);
// ds_scale: host pixels per console pixel of the depth target
void KeyDepthStencil(const State& s, const Assembled& a, float ds_scale, PsoKey& k);
void KeyOcclusionMark(PsoKey& k);
bool Translucent(const State& s, const PsoKey& k);
void ApplyOverlayBias(const DrawShaders& sh, PsoKey& k);
void KeyRasterizer(const State& s, const Assembled& a, PsoKey& k);
bool IsScopeMask(const State& s, const Assembled& a);
bool UnitTexcoords(const Assembled& a);
bool AnyStageWraps(const State& s);
void ApplyAtlasClamp(const State& s, const Assembled& a, StageInfo& stages);
// copy: the vertices the draw then reads
void SpreadScopeMask(Assembled& a, std::vector<uint8_t>& copy);
void ClampScopeMask(const State& s, StageInfo& stages);
D3D_PRIMITIVE_TOPOLOGY PrimitiveTopology(const Assembled& a);

// draw constants
void FillSurfaceConstants(const State& s, GuestExtent size, DrawConstants& c);
void FillFogConstants(const State& s, bool vertex_program, DrawConstants& c);
void FillCombinerConstants(const State& s, DrawConstants& c);
// target_scale: host pixels per console pixel of the bound target
float RenderTargetShift(const State& s, const DrawShaders& sh, float target_scale);
// rt_shift: RenderTargetShift, for the stages that read a target
void FillTextureConstants(const State& s, const StageInfo& stages, float rt_shift, DrawConstants& c);
void FillTransformConstants(const State& s, DrawConstants& c);
void FillLightConstants(const State& s, const FixedKey& fk, DrawConstants& c);
void CutFadeCoverage(DrawConstants& c);
// b1 of kAoHlsl: proj, zp with the viewport's depth range, vp, opt (its step written per pass), fog, fog colour
void OcclusionConstants(const Viewport& v, const RECT& r, const float p[4 * kOcclusionRects], float c[kAoConstants]);

// CopyRects' guest lists
GuestRect ReadGuestRect(uint32_t rects, uint32_t i);
GuestPoint ReadGuestPoint(uint32_t points, uint32_t i);
DrawnRect ReadDrawnRect(uint32_t src_rects, uint32_t dst_points, uint32_t i);
UINT ScaleUnsigned(int32_t v, float sc);

// the picture: brightness << 8 | contrast, and the lookup the gamma ramp and both make
uint32_t PictureSetting();
// game: its red, green and blue ramps, null for none; false when bgra is the identity
bool FillGammaRamp(const uint8_t* game, uint8_t (&bgra)[256 * 4]);
std::array<float, 9> ColourBlindMatrix(uint32_t mode);

// the frame capture's log
void StartCapture(CaptureLog& cap);
// the draw's state, without its newline: the renderer adds its textures, EndDrawLine ends it
void WriteDrawLine(CaptureLog& cap, const State& s, const DrawCall& d, const PsoKey& k, const DrawConstants& c);
void EndDrawLine(CaptureLog& cap, const State& s, const Assembled& a, uint32_t count, const DrawConstants& c);
void CaptureShaders(CaptureLog& cap, const State& s, const Assembled& a, const DrawShaders& sh, const PixelKey& pk);
// BGRA rows w x h as name.bmp
void WriteBmp(const CaptureLog& cap, const char* name, const std::vector<uint8_t>& px, uint32_t w, uint32_t h);

}  // namespace gpu
