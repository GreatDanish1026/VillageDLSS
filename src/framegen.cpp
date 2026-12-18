// DLSS Frame Generation through NVIDIA Streamline 2.14.16 (manual hooking), or AMD FSR frame
// generation (fsrfg.cpp). Forked from StrayDLSS's (Unreal Engine) for RE Engine games (RE4DLSS,
// RE7DLSS, VillageDLSS): the camera comes from RE Engine's SceneInfo constant buffer, depth and motion vectors
// from the game's TAA / FSR 2 inputs (the motion scale to UV units is given by the caller), the
// picture before the HUD drawn by the upscaler.
//
// Streamline's frame generation lives in a proxy swapchain. When a D3D12 device is created, the
// real DXGI factory's CreateSwapChain / CreateSwapChainForHwnd are hooked. When the game creates
// its swapchain, Streamline is loaded from Win64\streamline\ (signature checked) for the device
// of that swapchain's queue, and the swapchain the game gets is Streamline's proxy.
//
// ReShade loads add-ons per device and unloads them when the last one is destroyed: UE creates
// and destroys a test device at startup, so this add-on is loaded twice. Every hook is removed
// when it unloads, and Streamline is only started for the swapchain (the real device). Its Present is hooked too: that's where each game frame ends (Reflex
// latency markers, the frame token, frame generation on or off).
//
// Per frame, at the game's TAA / FSR 2 upscaling pass (upscaler.cpp), the depth (copied), the game's
// motion vectors and the camera constants (SceneInfo) are prepared; they are handed to Streamline when the command
// list holding them is submitted (OnExecute), which ties them to the right frame. Frames without
// them (menus, loading) are presented without generated frames.
//
// Loading Streamline only happens if frame generation was on at launch: switching it on later
// asks for a restart, switching it off is live.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <d3d12.h>
#include <dxgi1_6.h>
#include <intrin.h>

#include <ctime>

#include "common.hpp"

#include <sl.h>
#include <sl_consts.h>
#include <sl_dlss_g.h>
#include <sl_pcl.h>
#include <sl_reflex.h>
#include <sl_security.h>

#include <atomic>
#include <cmath>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "fsrfg.hpp"
#include "ui_alpha_cs.h"  // kUiAlphaCs: ui_alpha.hlsl compiled by build.ps1
#include "version.h"

namespace rdx {  // rdx_hooks.cpp: the game's swapchain creation (see HookFactory)
void SetSwapchainCreators(HRESULT(STDMETHODCALLTYPE* create)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**),
                          HRESULT(STDMETHODCALLTYPE* createForHwnd)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
                                                                    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**),
                          HRESULT(STDMETHODCALLTYPE** origCreate)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**),
                          HRESULT(STDMETHODCALLTYPE** origCreateForHwnd)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
                                                                         const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*,
                                                                         IDXGISwapChain1**));
}

// NGX's core is one per process, shared by DLSS (dlss.cpp) and Streamline's frame generation, and
// it must see the same kind of D3D12 objects from both: with ReShade installed, Streamline may get
// ReShade's device (through the swapchain's queue), and NGX then mixed it with D3D12's own objects
// handed to DLSS (RE3 with frame generation: crash creating Ray Reconstruction). dlss.cpp unwraps
// ReShade's objects for NGX only when Streamline isn't running or runs on D3D12's own device.
bool rdx_IsD3D12Own(void* obj);  // rdx_api.cpp
static std::atomic<int> s_slDeviceOwn{-1};  // -1: Streamline not started; 1: D3D12's own device; 0: a wrapper
bool rd_NgxGetsD3D12Own() { return s_slDeviceOwn.load() != 0; }

using namespace reshade::api;

namespace rd {
namespace {

constexpr const char* kProjectId = RD_STREAMLINE_PROJECT_ID;  // version.h: one per game

// RE Engine's SceneInfo (row_major matrices, row vector * matrix), as float indices (the layout of
// RE Village's shaders, docs/FRAMEGEN.md): viewProjMat 0, transposeViewMat 16 (3x4),
// transposeViewInvMat 28 (3x4), projElement 40, viewProjInvMat 56, prevViewProjMat 72,
// screenSize 92, cameraNearPlane 98, cameraFarPlane 99.
constexpr int kViewProj = 0, kTransposeViewInv = 28, kViewProjInv = 56, kPrevViewProj = 72, kNear = 98, kFar = 99;

// Frame generation modes, as in The Quarry's add-on: Off, 2x, 3x, 4x (1-3 generated frames per
// rendered frame) and Dynamic (Streamline picks the multiplier to reach the display's refresh rate).
enum Mode : int { kOff, k2x, k3x, k4x, kDynamic, kModeCount };
const char* const kModeNames[kModeCount] = {"Off", "2x", "3x", "4x", "Dynamic"};

// Whose frame generation: NVIDIA's (Streamline, RTX 40/50) or AMD's (FSR, any DirectX 12 GPU).
// Each replaces the game's swapchain, so the one picked at launch is used until a restart.
enum Tech : int { kTechDlss, kTechFsr, kTechCount };
const char* const kTechNames[kTechCount] = {"DLSS (NVIDIA RTX 40/50)", "FSR (any graphics card)"};

struct Settings {
    int tech = kTechDlss;  // ini FrameGenTech
    int mode = kOff;
    bool enabled = false;  // mode != kOff
    // sl::Constants::minRelativeLinearDepthObjectSeparation: how far apart in depth two surfaces
    // must be for DLSS-G to treat them as separate objects (NVIDIA's default 40).
    float separation = 40;
    // FSR: what it compares the back buffer with to find the HUD (fsrfg::HudMode); ini FsrHudMode.
    int fsrHud = 0;
    // NVIDIA Reflex with DLSS frame generation (which needs it on): 0 low latency, 1 low latency +
    // boost (keeps the GPU's clocks up when the CPU limits). ini ReflexMode.
    int reflex = 0;
    // Reflex's wait on the game thread, right before it reads input (the controller poll), instead
    // of on the render thread after each present (latency plan step 2, 2026-11-25). ini ReflexAtInput.
    bool reflexAtInput = true;
} g_set;
const char* const kReflexNames[] = {"On", "On + Boost"};
const char* const kFsrHudNames[] = {"On (recommended)", "On", "Off"};  // RE4: both "on" modes use the picture before the HUD

uint32_t g_maxFrames = 1;  // DLSSGState::numFramesToGenerateMax
bool g_dynamicSupported = false, g_capsKnown = false;
int g_appliedMode = -1;  // what Streamline was last told (-1: nothing yet)

struct SlApi {
    HMODULE mod = nullptr;
    PFun_slInit* init = nullptr;
    PFun_slShutdown* shutdown = nullptr;
    PFun_slIsFeatureSupported* isFeatureSupported = nullptr;
    PFun_slGetFeatureRequirements* getFeatureRequirements = nullptr;
    PFun_slSetTagForFrame* setTagForFrame = nullptr;
    PFun_slSetConstants* setConstants = nullptr;
    PFun_slGetFeatureFunction* getFeatureFunction = nullptr;
    PFun_slGetNewFrameToken* getNewFrameToken = nullptr;
    PFun_slSetD3DDevice* setD3DDevice = nullptr;
    PFun_slUpgradeInterface* upgradeInterface = nullptr;
    PFun_slDLSSGSetOptions* dlssgSetOptions = nullptr;
    PFun_slDLSSGGetState* dlssgGetState = nullptr;
    PFun_slReflexSetOptions* reflexSetOptions = nullptr;
    PFun_slReflexGetState* reflexGetState = nullptr;
    PFun_slReflexSleep* reflexSleep = nullptr;
    PFun_slPCLSetMarker* pclSetMarker = nullptr;
} g_sl;

// Recursive: Streamline calls made under it (its shutdown at exit, which submits a last command
// list) come back into this add-on on the same thread through ReShade's events (OnExecute). A plain
// std::mutex throws there ("resource deadlock would occur") and the game aborted at exit (0.6.0).
std::recursive_mutex g_mutex;
int g_activeTech = kTechDlss;  // g_set.tech at launch
bool Fsr() { return g_activeTech == kTechFsr; }
bool g_initTried = false, g_ready = false;
std::atomic<bool> g_upgraded{false};  // the game's swapchain is Streamline's proxy
std::string g_status = "off";

// Frames: the token of the frame being submitted; it advances after each game present.
sl::FrameToken* g_token = nullptr;
uint32_t g_frame = 0;
std::atomic<uint32_t> g_frameNow{0};  // g_frame, for the game thread (Reflex at input)
// Reflex at input: the frame the game thread last waited for, when, and its wait time this window.
std::atomic<uint32_t> g_gameSleptFrame{UINT32_MAX};
std::atomic<int64_t> g_gameSleptAt{0}, g_gameSleepTicks{0};
bool g_gameReflexOn = false;  // the render thread's view: the game thread is doing the wait
// The last two frames given each kind of input.
struct Tagged {
    uint32_t last = UINT32_MAX, previous = UINT32_MAX;
    bool Has(uint32_t frame) const { return last == frame || previous == frame; }
    void Set(uint32_t frame) { previous = last, last = frame; }
};
Tagged g_inputs, g_hudless;  // depth + motion + constants; the picture before the HUD
Tagged g_hudMask;            // FSR: frames whose HUD mask was recorded

// Inputs are prepared while the game records a frame's command list and handed to Streamline when
// that list is submitted (execute_command_list). Lists are submitted in the order frames are
// presented, so the frame being submitted is the one the next Present shows: g_frame, exactly.
// (0.4.x tagged at record time and had to guess: UE records frame N+1, during hitches N+2, while
// N is still presenting, and the guess left a frame without inputs about three times a minute.)
// Everything tagged is ours and stays valid until the Present: our motion vectors, our copy of the
// depth, our copy of the picture before the HUD and the HUD mask.
struct PendingInputs {
    sl::Constants constants{};
    ID3D12Resource* depth = nullptr;  // our copy
    ID3D12Resource* motion = nullptr;
    unsigned motionState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    float mvScaleX = 1, mvScaleY = 1;  // motion * scale = UV offset (previous minus current)
    uint32_t rw = 0, rh = 0;
};
struct PendingHud {
    bool mask = false;  // the HUD mask was recorded too
};
std::map<uint64_t, PendingInputs> g_pendingInputs;  // by native command list
std::map<uint64_t, PendingHud> g_pendingHud;
// FSR: inputs by the frame they belong to, handed to FSR right before that frame's Present.
std::map<uint32_t, PendingInputs> g_fsrByFrame;

// Frames are being counted: Streamline's frame token exists, or FSR's swapchain runs.
bool Frames() { return Fsr() ? g_ready && g_upgraded : g_token != nullptr; }

// Which frame inputs belong to, decided when they're recorded (kTagAtRecord, UE 5.6): this frame,
// or the next one if this one has them already (UE 5.6 records the next frame while this one is
// presenting; it also submits on a separate thread, so the submission order can't tell). UINT32_MAX
// if both have them.
uint32_t TargetFrame(const Tagged& t) {
    if (!t.Has(g_frame)) return g_frame;
    if (!t.Has(g_frame + 1)) return g_frame + 1;
    return UINT32_MAX;
}

// Streamline's token for <frame> (this frame's, or the next one's).
sl::FrameToken* TokenFor(uint32_t frame) {
    if (frame == g_frame) return g_token;
    sl::FrameToken* t = nullptr;
    return g_sl.getNewFrameToken(t, &frame) == sl::Result::eOk ? t : nullptr;
}

// The order of inputs and presents for the first frames with inputs, in the log (diagnosis).
int g_traceLines = 0;
void Trace(const char* what, uint32_t frame) {
    if (g_traceLines >= 120) return;
    if (++g_traceLines == 120) Log("trace: (last trace line)");
    Log("trace: %s, frame %u (presenting frame %u, thread %lu)", what, frame, g_frame, GetCurrentThreadId());
}
// Our copies of UE's depth (two, alternating), the depth's size and format.
ID3D12Resource* g_depthCopy[2] = {};
int g_depthNext = 0;
D3D12_RESOURCE_DESC g_depthDesc{};
// Our depth copy (same description as the game's: a depth buffer or an r32f texture) is read as a
// shader resource.
constexpr D3D12_RESOURCE_STATES kDepthReadState =
    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

void ReleaseDepthCopies() {
    fsrfg::ForgetInputs();  // FSR frame generation's last inputs point at these
    for (ID3D12Resource*& r : g_depthCopy)
        if (r) r->Release(), r = nullptr;
    g_depthDesc = {};
}

// A texture like <depth> to copy it into (state kDepthReadState), or null.
ID3D12Resource* DepthCopy(ID3D12Resource* depth) {
    const D3D12_RESOURCE_DESC d = depth->GetDesc();
    if (d.Width != g_depthDesc.Width || d.Height != g_depthDesc.Height || d.Format != g_depthDesc.Format ||
        d.Flags != g_depthDesc.Flags)
        ReleaseDepthCopies();
    ID3D12Resource*& slot = g_depthCopy[g_depthNext];
    if (!slot) {
        ID3D12Device* dev = nullptr;
        if (FAILED(depth->GetDevice(IID_PPV_ARGS(&dev)))) return nullptr;
        D3D12_HEAP_PROPERTIES heap = {};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        const HRESULT hr = dev->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, kDepthReadState, nullptr,
                                                        IID_PPV_ARGS(&slot));
        dev->Release();
        if (FAILED(hr)) {
            slot = nullptr;
            Log("frame generation: couldn't create a %llux%u depth copy (0x%08x)", d.Width, d.Height, static_cast<unsigned>(hr));
            return nullptr;
        }
        g_depthDesc = d;
        Log("frame generation: created %llux%u depth copy (format %u)", d.Width, d.Height, static_cast<unsigned>(d.Format));
    }
    ID3D12Resource* r = slot;
    g_depthNext ^= 1;
    return r;
}

D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter = to;
    return b;
}

// Back buffer size and format (ReShade's swapchain), and our copy of the picture before the HUD.
uint32_t g_bbWidth = 0, g_bbHeight = 0;
format g_bbFormat = format::unknown;
swapchain* g_rsSwapchain = nullptr;  // ReShade's view of the game's swapchain (its colour space)
resource g_hudlessTex = {0};
resource_view g_hudlessRtv = {0};  // RE4: the add-on draws the picture before the HUD into it
resource g_uiReadback = {0};  // one row of the HUD layer, for its check
device* g_hudlessDevice = nullptr;
bool g_hudlessFailed = false;
std::atomic<uint64_t> g_hudlessCount{0};

// The HUD mask: ui_alpha.hlsl writes the layer's alpha (flipped if inverted) to an r8 texture.
struct MaskState {
    pipeline_layout layout = {0};
    pipeline pipe = {0};
    bool failed = false;
    resource tex = {0};
    resource_view uav = {0};
    std::vector<std::pair<uint64_t, resource_view>> srvs;  // per HUD layer texture
} g_mask;

void DestroyMask(device* dev) {
    for (auto& [h, v] : g_mask.srvs) dev->destroy_resource_view(v);
    if (g_mask.uav.handle) dev->destroy_resource_view(g_mask.uav);
    if (g_mask.tex.handle) dev->destroy_resource(g_mask.tex);
    if (g_mask.pipe.handle) dev->destroy_pipeline(g_mask.pipe);
    if (g_mask.layout.handle) dev->destroy_pipeline_layout(g_mask.layout);
    g_mask = MaskState();
}

bool g_fgOn = false;                  // what Streamline was last told
std::atomic<uint64_t> g_presents{0}, g_tagged{0};
uint32_t g_untagged = 0;  // game frames in a row without inputs
// Frame generation pauses only after this many frames in a row without inputs (menus, loading,
// upscaling off). Shorter gaps (the game drawing no new main view for a few frames, as while
// raising the biosensor scope: RE4DLSS, 2026-11-24, 8 paused and resumed it several times a second)
// just get no generated frame: each pause and resume can stutter.
constexpr uint32_t kPauseAfterUntagged = 30;
// Diagnostics (upscaler.cpp's diag line): tag calls that returned early, tags set, frames untagged.
std::map<std::string, uint32_t> g_tagWhy;
uint32_t g_tagsSet = 0, g_framesUntagged = 0;
sl::DLSSGState g_state{};  // last read on the presenting thread

// The camera, from this frame's SceneInfo.
struct Camera {
    float viewToClip[16];     // unjittered projection
    float clipToPrevClip[16];
    float pos[3], right[3], up[3], fwd[3];
    float nearZ = 0.01f, farZ = 0;  // metres; far 0 = infinite
    bool valid = false;
} g_camera;
int g_cameraChecks = 0;  // SceneInfo checks logged

// ---------------------------------------------------------------- matrices (row-major, row vector * matrix)

bool Invert(const float* m, float* out) {
    float inv[16];
    inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
    inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
    inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
    inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
    inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
    inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
    inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
    inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
    inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
    inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
    inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
    inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
    inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
    inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
    inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
    inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
    const double det = static_cast<double>(m[0]) * inv[0] + static_cast<double>(m[1]) * inv[4] +
                       static_cast<double>(m[2]) * inv[8] + static_cast<double>(m[3]) * inv[12];
    if (det == 0 || !std::isfinite(det)) return false;
    for (int i = 0; i < 16; ++i) out[i] = static_cast<float>(inv[i] / det);
    return true;
}

void Multiply(const float* a, const float* b, float* out) {
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) {
            double s = 0;
            for (int k = 0; k < 4; ++k) s += static_cast<double>(a[r * 4 + k]) * b[k * 4 + c];
            out[r * 4 + c] = static_cast<float>(s);
        }
}

void ToSl(sl::float4x4& d, const float* s) {
    for (uint32_t r = 0; r < 4; ++r) d.setRow(r, sl::float4(s[r * 4], s[r * 4 + 1], s[r * 4 + 2], s[r * 4 + 3]));
}

// Builds the camera from SceneInfo: the view-to-world matrix from transposeViewInvMat, the
// projection as viewInv * viewProj (a perspective matrix: w = +-view z), the jitter taken out of it,
// and clip-to-previous-clip as viewProjInv * prevViewProj. False if it doesn't look like that.
bool CameraFromScene(const float* s, Camera& c) {
    float viewInv[16] = {};
    const float* t = s + kTransposeViewInv;  // 3x4: row r = column r of viewInv
    for (int col = 0; col < 4; ++col)
        for (int r = 0; r < 3; ++r) viewInv[col * 4 + r] = t[r * 4 + col];
    viewInv[15] = 1;
    float proj[16];
    Multiply(viewInv, s + kViewProj, proj);
    const auto len = [](const float* v) { return std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); };
    const float w = proj[11];  // +1: view looks down +z; -1: down -z
    const bool ok = proj[0] > 0.05f && proj[5] > 0.05f && std::fabs(std::fabs(w) - 1) < 1e-3f && std::fabs(proj[15]) < 1e-3f &&
                    std::fabs(len(viewInv) - 1) < 1e-2f && std::fabs(len(viewInv + 4) - 1) < 1e-2f &&
                    std::fabs(len(viewInv + 8) - 1) < 1e-2f;
    if (g_cameraChecks < 6 || !ok) {
        static int failLogs = 0;
        if (ok || failLogs++ < 10) {
            ++g_cameraChecks;
            Log("frame generation: SceneInfo %s: projection x %.4f y %.4f, w %.4f, jitter terms %.5f %.5f, z %.5f %.5f, "
                "axes %.3f %.3f %.3f, camera %.2f %.2f %.2f, near %.4f far %.1f",
                ok ? "ok" : "REJECTED", proj[0], proj[5], w, proj[8], proj[9], proj[10], proj[14], len(viewInv),
                len(viewInv + 4), len(viewInv + 8), viewInv[12], viewInv[13], viewInv[14], s[kNear], s[kFar]);
        }
    }
    if (!ok) return false;
    proj[8] = proj[9] = 0;  // the jitter (DLSS-G wants the projection without it)
    memcpy(c.viewToClip, proj, 64);
    Multiply(s + kViewProjInv, s + kPrevViewProj, c.clipToPrevClip);
    const float sign = w > 0 ? 1.0f : -1.0f;
    for (int i = 0; i < 3; ++i) {
        c.right[i] = viewInv[i], c.up[i] = viewInv[4 + i], c.fwd[i] = viewInv[8 + i] * sign, c.pos[i] = viewInv[12 + i];
    }
    c.nearZ = s[kNear] > 0 && s[kNear] < 10 ? s[kNear] : 0.01f;
    c.farZ = s[kFar] > c.nearZ && s[kFar] < 1e7f ? s[kFar] : 0;
    return true;
}

// ---------------------------------------------------------------- frames, Reflex and DLSS-G options

void Marker(sl::PCLMarker m) {
    if (g_sl.pclSetMarker && g_token) g_sl.pclSetMarker(m, *g_token);
}

// The mode actually used: 3x/4x need multi-frame generation, Dynamic a recent driver.
int EffectiveMode(int mode) {
    if (Fsr()) return mode == kOff ? kOff : k2x;  // FSR generates one frame per rendered frame
    if (mode == kDynamic && !g_dynamicSupported) return k2x;
    if (mode >= k2x && mode <= k4x && static_cast<uint32_t>(mode) > g_maxFrames) return static_cast<int>(g_maxFrames);
    return mode;
}

void SetFrameGeneration(bool on) {
    if (!g_sl.dlssgSetOptions) return;
    if (!g_capsKnown && g_sl.dlssgGetState) {
        sl::DLSSGState st{};
        if (g_sl.dlssgGetState(sl::ViewportHandle(0), st, nullptr) == sl::Result::eOk) {
            g_capsKnown = true;
            g_maxFrames = st.numFramesToGenerateMax ? st.numFramesToGenerateMax : 1;
            g_dynamicSupported = st.bIsDynamicMFGSupported == sl::Boolean::eTrue;
            Log("frame generation: up to %u generated frames per rendered frame, Dynamic %s", g_maxFrames,
                g_dynamicSupported ? "supported" : "not supported");
        }
    }
    const int mode = on ? EffectiveMode(g_set.mode) : kOff;
    if (mode == g_appliedMode) return;
    sl::DLSSGOptions o{};
    o.mode = mode == kOff ? sl::DLSSGMode::eOff : mode == kDynamic ? sl::DLSSGMode::eDynamic : sl::DLSSGMode::eOn;
    o.numFramesToGenerate = mode >= k2x && mode <= k4x ? static_cast<uint32_t>(mode) : 1;  // ignored by Dynamic
    o.dynamicTargetFrameRate = 0;  // Dynamic: the display's refresh rate
    o.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;
    const sl::Result r = g_sl.dlssgSetOptions(sl::ViewportHandle(0), o);
    if (r != sl::Result::eOk) {
        Log("frame generation: slDLSSGSetOptions(%s) failed: %d", kModeNames[mode], static_cast<int>(r));
    } else if (on != g_fgOn || g_appliedMode != kOff) {
        Log("frame generation %s", mode == kOff ? "paused" : kModeNames[mode]);
    }
    g_appliedMode = mode;
    g_fgOn = mode != kOff;
}

void CheckUiRow();

// FSR: this frame's inputs for FSR (from the frame's submitted command lists), then configure +
// prepare (fsrfg.cpp).
void BeforePresentFsr() {
    ++g_presents;
    while (!g_fsrByFrame.empty() && static_cast<int32_t>(g_fsrByFrame.begin()->first - g_frame) < 0)
        g_fsrByFrame.erase(g_fsrByFrame.begin());  // frames already presented
    auto found = g_fsrByFrame.find(g_frame);
    const bool has = g_inputs.Has(g_frame) && found != g_fsrByFrame.end();
    if (g_tagged) Trace(has ? "present with inputs" : "present WITHOUT inputs", g_frame);
    g_untagged = has ? 0 : g_untagged + 1;
    if (g_untagged) ++g_framesUntagged;
    fsrfg::FrameInputs in;
    if (has) {
        const PendingInputs p = found->second;
        g_fsrByFrame.erase(found);
        const sl::Constants& c = p.constants;
        in.depth = p.depth, in.motion = p.motion, in.renderWidth = p.rw, in.renderHeight = p.rh;
        in.motionState = p.motionState;
        in.motionScaleX = p.mvScaleX * p.rw, in.motionScaleY = p.mvScaleY * p.rh;  // -> render pixels
        in.jitterX = c.jitterOffset.x, in.jitterY = c.jitterOffset.y;
        in.reset = c.reset == sl::Boolean::eTrue;
        in.cameraNear = c.cameraNear, in.cameraFovY = c.cameraFOV;
        in.cameraFar = c.cameraFar < 1e6f ? c.cameraFar : 0;
        in.metersPerUnit = 1.0f;  // RE Engine: metres
        const float pos[3] = {c.cameraPos.x, c.cameraPos.y, c.cameraPos.z}, up[3] = {c.cameraUp.x, c.cameraUp.y, c.cameraUp.z},
                    right[3] = {c.cameraRight.x, c.cameraRight.y, c.cameraRight.z},
                    fwd[3] = {c.cameraFwd.x, c.cameraFwd.y, c.cameraFwd.z};
        memcpy(in.position, pos, 12), memcpy(in.up, up, 12), memcpy(in.right, right, 12), memcpy(in.forward, fwd, 12);
    }
    const bool want = g_set.enabled && g_tagged > 0 && g_untagged < kPauseAfterUntagged;
    ID3D12Resource* hud = g_hudless.Has(g_frame) && g_hudlessTex.handle ? reinterpret_cast<ID3D12Resource*>(g_hudlessTex.handle) : nullptr;
    ID3D12Resource* mask = hud && g_hudMask.Has(g_frame) && g_mask.tex.handle ? reinterpret_cast<ID3D12Resource*>(g_mask.tex.handle) : nullptr;
    CheckUiRow();  // the HUD layer's alpha check (inverted or not), for the mask
    // HDR or SDR: the swapchain's colour space (UE's SDR back buffer is 10-bit too, so the format
    // can't tell). Unknown: UE only makes the picture before the HUD with HDR output (not in every
    // game: True Colors draws its HUD straight in).
    bool hdr = g_hudlessCount > 0;
    if (g_rsSwapchain) {
        const color_space cs = g_rsSwapchain->get_color_space();
        if (cs != color_space::unknown) hdr = cs == color_space::hdr10_pq || cs == color_space::hdr10_hlg || cs == color_space::scrgb;
        static int lastCs = -1;
        if (static_cast<int>(cs) != lastCs) {
            lastCs = static_cast<int>(cs);
            Log("frame generation: swapchain colour space %d (%s)", lastCs, hdr ? "HDR" : "SDR");
        }
    }
    fsrfg::BeforePresent(want, has ? &in : nullptr, hud, mask, g_set.fsrHud, g_bbWidth, g_bbHeight,
                         static_cast<DXGI_FORMAT>(g_bbFormat), hdr);
    const bool running = fsrfg::Running();
    if (running != g_fgOn) g_appliedMode = running ? k2x : kOff;
    g_fgOn = running;
}

void LatencyTick();  // latency measurement, below
bool RefFrames();  // below
double TakeInputLead();  // below: average time from the game's input read to the render thread's frame start

void BeforePresent() {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    if (!g_ready) return;
    if (Fsr()) return BeforePresentFsr();
    ++g_presents;
    Marker(sl::PCLMarker::eRenderSubmitEnd);
    // A frame now and then misses its inputs (another view, a hitch): frame generation only
    // pauses after several in a row (menus, loading, DLSS off), since each switch can stutter.
    if (g_tagged) Trace(g_inputs.Has(g_frame) ? "present with inputs" : "present WITHOUT inputs", g_frame);
    g_untagged = g_inputs.Has(g_frame) ? 0 : g_untagged + 1;
    if (g_untagged) ++g_framesUntagged;
    SetFrameGeneration(g_set.enabled && g_tagged > 0 && g_untagged < kPauseAfterUntagged);
    // The overlay's status, read here: Streamline wants it read on the presenting thread.
    if (g_sl.dlssgGetState && g_presents % 30 == 0) {
        sl::DLSSGState st{};
        if (g_sl.dlssgGetState(sl::ViewportHandle(0), st, nullptr) == sl::Result::eOk) {
            if (st.status != g_state.status || st.numFramesActuallyPresented != g_state.numFramesActuallyPresented ||
                g_presents == 30) {
                sl::ReflexState rs{};
                const bool reflex = g_sl.reflexGetState && g_sl.reflexGetState(rs) == sl::Result::eOk;
                Log("frame generation state: %s, %u frame(s) presented per game frame, status 0x%x%s%s%s%s%s, min size %u, "
                    "max generated %u; Reflex low latency %s",
                    g_fgOn ? "on" : "off", st.numFramesActuallyPresented, static_cast<unsigned>(st.status),
                    (static_cast<unsigned>(st.status) & 1) ? " resolution-too-low" : "",
                    (static_cast<unsigned>(st.status) & 2) ? " reflex-not-detected" : "",
                    (static_cast<unsigned>(st.status) & 4) ? " hdr-format-not-supported" : "",
                    (static_cast<unsigned>(st.status) & 8) ? " constants-invalid" : "",
                    (static_cast<unsigned>(st.status) & 16) ? " GetCurrentBackBufferIndex-not-called" : "",
                    st.minWidthOrHeight, st.numFramesToGenerateMax,
                    !reflex ? "unknown" : rs.lowLatencyAvailable ? "available" : "NOT available");
            }
            g_state = st;
        }
    }
    CheckUiRow();
    LatencyTick();
    Marker(sl::PCLMarker::ePresentStart);
}

// ---------------------------------------------------------------- latency measurement
//
// Every 300 game frames: averages from Reflex's own per-frame reports (slReflexGetState: times in
// microseconds for each marker, the driver, the OS queue and the GPU), how long Reflex held the
// render thread, the frame time, and whether a scope's view ran. Note: the add-on marks the
// game's "simulation" on the render thread right after Reflex's wait (it has no hook in the game
// thread), so "simulation start" is when the render thread starts a frame, not when the game read
// input: the game thread's lead isn't in these numbers (step 2 of the latency plan, 2026-11-25).

LARGE_INTEGER g_qpcFreq{};
int64_t g_sleepTicks = 0;      // in Reflex's wait, this window
int64_t g_lastPresentTick = 0, g_frameTicks = 0;
uint32_t g_latFrames = 0;      // presents this window
std::atomic<uint32_t> g_secondViewFrames{0};
uint64_t g_lastSecondViewPresent = 0, g_scopedFrames = 0;

int64_t Now() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

double TicksMs(int64_t ticks, uint32_t n) {
    if (!g_qpcFreq.QuadPart) QueryPerformanceFrequency(&g_qpcFreq);
    return n ? 1000.0 * static_cast<double>(ticks) / static_cast<double>(g_qpcFreq.QuadPart) / n : 0;
}

// At each present (g_mutex held): frame time, scope views; every 300 frames, the report.
void LatencyTick() {
    const int64_t now = Now();
    if (g_lastPresentTick) g_frameTicks += now - g_lastPresentTick;
    g_lastPresentTick = now;
    if (g_secondViewFrames.exchange(0)) ++g_scopedFrames;
    if (++g_latFrames < 1800) return;
    struct Avg {
        double sum = 0;
        uint32_t n = 0;
        void Add(uint64_t a, uint64_t b) {
            if (a && b > a && b - a < 1000000) sum += static_cast<double>(b - a), ++n;
        }
        double Ms() const { return n ? sum / n / 1000.0 : 0; }
    } simToGpu, submit, present, queue, gpu, inputToGpu, renderToGpu;
    double gpuFrame = 0, gpuActive = 0;
    uint32_t reports = 0;
    static sl::ReflexState rs;  // 64 reports: too big for the stack comfortably
    rs = sl::ReflexState{};
    if (g_sl.reflexGetState && g_sl.reflexGetState(rs) == sl::Result::eOk && rs.latencyReportAvailable) {
        for (const sl::ReflexReport& r : rs.frameReport) {
            if (!r.frameID || !r.gpuRenderEndTime) continue;
            ++reports;
            simToGpu.Add(r.simStartTime, r.gpuRenderEndTime);
            renderToGpu.Add(r.renderSubmitStartTime, r.gpuRenderEndTime);
            submit.Add(r.renderSubmitStartTime, r.renderSubmitEndTime);
            present.Add(r.presentStartTime, r.presentEndTime);
            queue.Add(r.osRenderQueueStartTime, r.osRenderQueueEndTime);
            gpu.Add(r.gpuRenderStartTime, r.gpuRenderEndTime);
            inputToGpu.Add(r.inputSampleTime, r.gpuRenderEndTime);
            gpuFrame += r.gpuFrameTimeUs / 1000.0, gpuActive += r.gpuActiveRenderTimeUs / 1000.0;
        }
    }
    const double frameMs = TicksMs(g_frameTicks, g_latFrames - 1);
    const double gameWait = TicksMs(g_gameSleepTicks.exchange(0), g_latFrames);
    // With the wait on the render thread, Reflex's report starts at the render thread's frame start:
    // the game thread read that frame's input earlier (about a frame in RE4), so that lead is added.
    const double lead = TakeInputLead();
    const bool addLead = !g_gameReflexOn && lead > 0;
    char split[96] = "";
    if (addLead) snprintf(split, sizeof(split), " = input read %.1f ms before the frame start + %.1f", lead, simToGpu.Ms());
    Log("latency: %.0f fps (%.2f ms), Reflex %s waits %.2f ms/frame on the %s thread (frame starts from %s), input -> "
        "GPU done %.1f ms%s (GPU %.1f ms), frame generation %s, scope view in %llu of %u frames",
        frameMs > 0 ? 1000.0 / frameMs : 0.0, frameMs, kReflexNames[g_set.reflex], g_gameReflexOn ? gameWait : TicksMs(g_sleepTicks, g_latFrames),
        g_gameReflexOn ? "game" : "render", RefFrames() ? "REFramework's input update" : g_gameReflexOn ? "the controller poll" : "the render thread",
        simToGpu.Ms() + (addLead ? lead : 0.0), split, gpu.Ms(), kModeNames[g_appliedMode >= 0 ? g_appliedMode : kOff],
        static_cast<unsigned long long>(g_scopedFrames), g_latFrames);
    (void)renderToGpu, (void)submit, (void)present, (void)queue, (void)inputToGpu, (void)reports, (void)gpuFrame, (void)gpuActive;
    g_latFrames = 0, g_sleepTicks = 0, g_frameTicks = 0, g_scopedFrames = 0;
}

// ---------------------------------------------------------------- Reflex at input
//
// Measured 2026-11-25 (RE4DLSS 1.4.6): the game reads input on its game thread right after the
// render thread starts the previous frame, so with Reflex's wait on the render thread the wait sat
// between reading a frame's input and drawing it. The wait now happens on the game thread at the
// start of its frame, right before the engine's input update: the VillageDLSS_Reflex plugin for
// REFramework calls VillageDLSS_GameFrameStart there (every input device); without it, the
// controller poll (re4.exe imports XInputGetState by ordinal: XINPUT1_4 #2, once a game frame)
// stands in; without either, the render thread waits as before. Tested: input -> GPU done about
// 38 -> 24 ms in heavy scenes with frame generation 2x, frame rate unchanged.

using XInputGetStateFn = DWORD(WINAPI*)(DWORD, void*);
XInputGetStateFn g_origXInputGetState = nullptr;
bool g_inputHooksTried = false;

constexpr uint32_t kPollRing = 256;
std::atomic<int64_t> g_pollTimes[kPollRing];
std::atomic<uint32_t> g_pollCount{0};
std::atomic<uint32_t> g_pollThread{0};
std::atomic<int64_t> g_sleepFrom{0}, g_sleepTo{0};  // the current Reflex wait (render thread)
std::atomic<uint32_t> g_pollsInSleep{0};
uint32_t g_renderThread = 0;
// Per latency window (render thread): frames with a poll since the last frame start, the sum of
// (frame start - last poll), polls.
uint32_t g_probeFrames = 0, g_probeFramesWithPoll = 0, g_probePolls = 0, g_lastPollIndex = 0;
double g_probeLeadMs = 0;
int64_t g_lastFrameStart = 0;

// The game thread starts a frame (REFramework's input update, else the controller poll): with
// "Reflex at input", Reflex's wait for the frame it starts (g_frame + 1: measured 2026-11-25, the
// game thread starts right after the render thread starts frame g_frame) and its start marker;
// always, the probe's stamp. Returns the frame's token when it waited (for the input marker).
std::atomic<int64_t> g_refFrameAt{0};  // when REFramework's input update last started a frame
std::atomic<sl::FrameToken*> g_refToken{nullptr};
bool g_refLogged = false;

sl::FrameToken* GameFrameStart() {
    sl::FrameToken* gameToken = nullptr;
    if (g_set.reflexAtInput && g_ready && !Fsr() && g_sl.reflexSleep && g_sl.pclSetMarker &&
        GetCurrentThreadId() != g_renderThread) {
        uint32_t frame = g_frameNow.load() + 1;
        if (g_gameSleptFrame.exchange(frame) != frame && g_sl.getNewFrameToken(gameToken, &frame) == sl::Result::eOk &&
            gameToken) {
            const int64_t from = Now();
            g_sl.reflexSleep(*gameToken);
            const int64_t to = Now();
            g_gameSleepTicks += to - from;
            g_gameSleptAt = to;
            g_sl.pclSetMarker(sl::PCLMarker::eSimulationStart, *gameToken);
        } else {
            gameToken = nullptr;
        }
    }
    const int64_t t = Now();
    const uint32_t i = g_pollCount.fetch_add(1);
    g_pollTimes[i % kPollRing] = t;
    g_pollThread = GetCurrentThreadId();
    if (t >= g_sleepFrom.load() && g_sleepTo.load() < g_sleepFrom.load()) ++g_pollsInSleep;  // during the render wait
    return gameToken;
}

// REFramework's input update is the frame start while it runs (it covers every input device).
bool RefFrames() {
    const int64_t at = g_refFrameAt.load();
    return at && TicksMs(Now() - at, 1) < 50;
}

DWORD WINAPI HookXInputGetState(DWORD user, void* state) {
    sl::FrameToken* gameToken = nullptr;
    if (user == 0 && !RefFrames()) gameToken = GameFrameStart();  // the game polls each slot: once a round
    const DWORD r = g_origXInputGetState(user, state);
    if (gameToken) g_sl.pclSetMarker(sl::PCLMarker::eControllerInputSample, *gameToken);
    return r;
}

// Points one import of the game's exe at <hook> (by name, or by ordinal when name is null).
bool PatchImport(const char* dllName, const char* name, WORD ordinal, void* hook, void** original) {
    auto* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return false;
    for (auto* d = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); d->Name; ++d) {
        if (_stricmp(reinterpret_cast<const char*>(base + d->Name), dllName) != 0) continue;
        auto* names = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + (d->OriginalFirstThunk ? d->OriginalFirstThunk : d->FirstThunk));
        auto* slots = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + d->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++slots) {
            bool match;
            if (IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal)) {
                match = !name && IMAGE_ORDINAL64(names->u1.Ordinal) == ordinal;
            } else {
                auto* byName = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData);
                match = name && strcmp(reinterpret_cast<const char*>(byName->Name), name) == 0;
            }
            if (!match) continue;
            DWORD old = 0;
            if (!VirtualProtect(&slots->u1.Function, sizeof(void*), PAGE_READWRITE, &old)) return false;
            if (original) *original = reinterpret_cast<void*>(slots->u1.Function);  // before any call can reach hook
            slots->u1.Function = reinterpret_cast<ULONGLONG>(hook);
            VirtualProtect(&slots->u1.Function, sizeof(void*), old, &old);
            return true;
        }
    }
    return false;
}

// Once, on the render thread at the first frame start.
void InstallInputProbe() {
    g_inputHooksTried = true;
    g_renderThread = GetCurrentThreadId();
    if (!PatchImport("XINPUT1_4.dll", nullptr, 2, reinterpret_cast<void*>(&HookXInputGetState),
                     reinterpret_cast<void**>(&g_origXInputGetState)))
        g_origXInputGetState = nullptr;
    Log("Reflex at input: controller poll (XInputGetState) %s (fallback frame start); render thread %lu",
        g_origXInputGetState ? "hooked" : "not found", static_cast<unsigned long>(g_renderThread));
}

// The add-on is unloading: the imports point back at the originals.
void RemoveInputProbe() {
    if (g_origXInputGetState) PatchImport("XINPUT1_4.dll", nullptr, 2, reinterpret_cast<void*>(g_origXInputGetState), nullptr);
}

// The average of (render thread frame start - the game's last input read before it) since the last
// call (the latency line), then reset.
double TakeInputLead() {
    const double lead = g_probeFramesWithPoll ? g_probeLeadMs / g_probeFramesWithPoll : 0.0;
    g_probeFrames = g_probeFramesWithPoll = g_probePolls = 0;
    g_probeLeadMs = 0;
    return lead;
}

// At each frame start on the render thread (after Reflex's wait): the polls since the last one.
void ProbeFrameStart(int64_t now) {
    const uint32_t count = g_pollCount.load();
    if (count != g_lastPollIndex) {
        const uint32_t n = count - g_lastPollIndex;
        g_probePolls += n;
        ++g_probeFramesWithPoll;
        const int64_t last = g_pollTimes[(count - 1) % kPollRing].load();
        g_probeLeadMs += TicksMs(now - last, 1);
        g_lastPollIndex = count;
    }
    ++g_probeFrames;
    g_lastFrameStart = now;
}

void AfterPresent() {
    sl::FrameToken* token = nullptr;
    {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        if (!g_ready) return;
        if (Fsr()) {
            ++g_frame;  // FSR has no frame tokens: the next frame starts here
            return;
        }
        Marker(sl::PCLMarker::ePresentEnd);
        const uint32_t next = g_frame + 1;
        if (g_sl.getNewFrameToken(token, &next) != sl::Result::eOk || !token) return;
        g_token = token, g_frame = next;
        g_frameNow = next;
    }
    // The add-on only runs on the render thread: the next frame starts here. Reflex's sleep
    // runs without the lock (the overlay and the TSR hook take it).
    if (!g_inputHooksTried) InstallInputProbe();
    // Reflex at input: the game thread waited for one of the last frames within 50 ms; else (no
    // controller polls, e.g. menus that don't poll) the render thread waits, as before.
    const int64_t sleepStart = Now();
    const int64_t gameAt = g_gameSleptAt.load();
    const bool gameWaits = g_set.reflexAtInput && gameAt && TicksMs(sleepStart - gameAt, 1) < 50;
    if (gameWaits != g_gameReflexOn) {
        g_gameReflexOn = gameWaits;
        Log("Reflex wait: %s", gameWaits ? "on the game thread, before it reads input" : "on the render thread");
    }
    g_sleepFrom = sleepStart;
    if (g_sl.reflexSleep && !gameWaits) g_sl.reflexSleep(*token);
    const int64_t sleepEnd = Now();
    g_sleepTo = sleepEnd;
    {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        g_sleepTicks += sleepEnd - sleepStart;
        ProbeFrameStart(sleepEnd);
    }
    if (!gameWaits) g_sl.pclSetMarker(sl::PCLMarker::eSimulationStart, *token);  // else: the game thread's
    g_sl.pclSetMarker(sl::PCLMarker::eSimulationEnd, *token);
    g_sl.pclSetMarker(sl::PCLMarker::eRenderSubmitStart, *token);
}

// ---------------------------------------------------------------- vtable hooks

struct PatchRecord {
    void** entry;
    void* hook;
    void* original;
};
PatchRecord g_patches[8];
int g_patchCount = 0;

void Write(void** entry, void* value) {
    DWORD old = 0;
    if (!VirtualProtect(entry, sizeof(void*), PAGE_READWRITE, &old)) return;
    *entry = value;
    VirtualProtect(entry, sizeof(void*), old, &old);
}

bool Patch(void* object, int slot, void* hook, void** original) {
    void** entry = &(*static_cast<void***>(object))[slot];
    for (int i = 0; i < g_patchCount; ++i)
        if (g_patches[i].entry == entry && *entry == hook) return true;  // already ours
    if (g_patchCount == 8) return false;
    *original = *entry;
    g_patches[g_patchCount++] = {entry, hook, *original};
    Write(entry, hook);
    return true;
}

// Puts the vtables back (only entries that still point at our hooks).
void Unpatch() {
    for (int i = g_patchCount - 1; i >= 0; --i)
        if (*g_patches[i].entry == g_patches[i].hook) Write(g_patches[i].entry, g_patches[i].original);
    g_patchCount = 0;
}

using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using SetFullscreenFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, BOOL, IDXGIOutput*);
using Present1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
using CreateSwapChainFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
using CreateForHwndFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
                                                    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
PresentFn g_present = nullptr;
SetFullscreenFn g_setFullscreen = nullptr;
Present1Fn g_present1 = nullptr;
CreateSwapChainFn g_createSwapChain = nullptr;
CreateForHwndFn g_createForHwnd = nullptr;

HRESULT STDMETHODCALLTYPE HookPresent(IDXGISwapChain* sc, UINT sync, UINT flags) {
    const bool frame = (flags & DXGI_PRESENT_TEST) == 0;
    if (frame) BeforePresent();
    const HRESULT hr = g_present(sc, sync, flags);
    if (frame) AfterPresent();
    return hr;
}

// Exclusive fullscreen through frame generation's swapchain: at launch (RE7) the game's first
// requests fail with DXGI_ERROR_NOT_CURRENTLY_AVAILABLE (Windows: the window doesn't have focus,
// is covered, or another program holds the screen) and the game gives up and stays in a small
// window, while the same request succeeds a little later. So a failed request is retried with the
// game window brought to the front, for up to 3 s in all, and the log says who had the focus.
std::wstring ProcessName(DWORD pid) {
    std::wstring name = L"?";
    if (HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
        wchar_t path[MAX_PATH] = {};
        DWORD n = MAX_PATH;
        if (QueryFullProcessImageNameW(h, 0, path, &n)) {
            const wchar_t* slash = wcsrchr(path, L'\\');
            name = slash ? slash + 1 : path;
        }
        CloseHandle(h);
    }
    return name;
}

std::wstring WindowInfo(HWND w) {
    if (!w) return L"none";
    wchar_t cls[96] = {}, title[96] = {};
    GetClassNameW(w, cls, 96);
    GetWindowTextW(w, title, 96);
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    return std::wstring(cls) + L" \"" + title + L"\" (" + ProcessName(pid) + L")";
}

int g_fullscreenRetryMs = 3000;  // what's left of the retry budget

HRESULT STDMETHODCALLTYPE HookSetFullscreenState(IDXGISwapChain* sc, BOOL fullscreen, IDXGIOutput* target) {
    HRESULT hr = g_setFullscreen(sc, fullscreen, target);
    if (!fullscreen || hr != DXGI_ERROR_NOT_CURRENTLY_AVAILABLE) {
        if (fullscreen) Log("frame generation: exclusive fullscreen on (0x%08lx)", static_cast<unsigned long>(hr));
        return hr;
    }
    DXGI_SWAP_CHAIN_DESC d = {};
    sc->GetDesc(&d);
    const HWND w = d.OutputWindow;
    Log("frame generation: exclusive fullscreen not available yet; focus on %ls, game window %s%s",
        WindowInfo(GetForegroundWindow()).c_str(), IsWindowVisible(w) ? "visible" : "hidden",
        IsIconic(w) ? ", minimized" : "");
    int tries = 0;
    while (g_fullscreenRetryMs > 0 && FAILED(hr)) {
        if (GetForegroundWindow() != w) {
            if (IsIconic(w)) ShowWindow(w, SW_RESTORE);
            SetForegroundWindow(w);
        }
        Sleep(100);
        g_fullscreenRetryMs -= 100;
        ++tries;
        hr = g_setFullscreen(sc, fullscreen, target);
    }
    Log("frame generation: exclusive fullscreen %s after %d retries (0x%08lx; focus on %ls)", SUCCEEDED(hr) ? "on" : "still not available",
        tries, static_cast<unsigned long>(hr), WindowInfo(GetForegroundWindow()).c_str());
    return hr;
}

HRESULT STDMETHODCALLTYPE HookPresent1(IDXGISwapChain1* sc, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* p) {
    const bool frame = (flags & DXGI_PRESENT_TEST) == 0;
    if (frame) BeforePresent();
    const HRESULT hr = g_present1(sc, sync, flags, p);
    if (frame) AfterPresent();
    return hr;
}

// Streamline creates swapchains of its own through the same factory: those stay as they are.
bool CalledFromStreamline(void* returnAddress) {
    HMODULE mod = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            static_cast<LPCWSTR>(returnAddress), &mod))
        return false;
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(mod, path, MAX_PATH);
    const wchar_t* name = wcsrchr(path, L'\\');
    name = name ? name + 1 : path;
    return _wcsnicmp(name, L"sl.", 3) == 0 || _wcsnicmp(name, L"nvngx", 5) == 0 || _wcsnicmp(name, L"amd_fidelityfx", 14) == 0;
}

thread_local bool t_creating = false;

// True if REFramework (dinput8.dll in the game folder) is on the call stack: its D3D12 hook creates
// a test swapchain of its own, which must stay a plain one.
bool CalledByReFramework() {
    void* frames[48] = {};
    const USHORT n = RtlCaptureStackBackTrace(1, 48, frames, nullptr);
    static const std::wstring self = ExeDir() + L"dinput8.dll";
    for (USHORT i = 0; i < n; ++i) {
        HMODULE mod = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                static_cast<LPCWSTR>(frames[i]), &mod))
            continue;
        wchar_t path[MAX_PATH] = {};
        GetModuleFileNameW(mod, path, MAX_PATH);
        if (_wcsicmp(path, self.c_str()) == 0) return true;
    }
    return false;
}

// ---------------------------------------------------------------- REFramework and Streamline
//
// REFramework (the RE Engine mod loader) hooks linkSwapchainToCmdQueue in Streamline's
// sl.dlss_g.dll when that DLL loads. Its hook first waits until REFramework has finished starting,
// which only happens after the game's first frame; called while the game creates its swapchain
// (on the thread that would render that first frame), it waits forever and the game hangs at
// launch. REFramework's hook does nothing else on that first call, so while the game's swapchain
// is created through Streamline, the patched bytes in sl.dlss_g.dll's code are put back to the
// DLL's own (from the signed file on disk, relocated) and REFramework's patch is restored after.

struct CodePatch {
    uint8_t* at = nullptr;
    std::vector<uint8_t> patched, original;
};

std::vector<uint8_t> ReadFileBytes(const wchar_t* path) {
    std::vector<uint8_t> data;
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return data;
    LARGE_INTEGER size = {};
    if (GetFileSizeEx(f, &size) && size.QuadPart > 0 && size.QuadPart < (64ll << 20)) {
        data.resize(static_cast<size_t>(size.QuadPart));
        DWORD read = 0;
        if (!ReadFile(f, data.data(), static_cast<DWORD>(data.size()), &read, nullptr) || read != data.size()) data.clear();
    }
    CloseHandle(f);
    return data;
}

// The places where <mod>'s code in memory differs from its file (relocations applied).
std::vector<CodePatch> FindCodePatches(HMODULE mod, std::string& why) {
    std::vector<CodePatch> out;
    wchar_t path[MAX_PATH] = {};
    if (!GetModuleFileNameW(mod, path, MAX_PATH)) return (why = "no module path"), out;
    const std::vector<uint8_t> file = ReadFileBytes(path);
    if (file.size() < 4096) return (why = "couldn't read the DLL"), out;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(file.data());
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || size_t(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS64) > file.size())
        return (why = "not a PE file"), out;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(file.data() + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
        return (why = "not a 64-bit PE file"), out;
    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    const unsigned nsec = nt->FileHeader.NumberOfSections;
    const auto rvaToOffset = [&](uint32_t rva) -> int64_t {
        for (unsigned i = 0; i < nsec; ++i)
            if (rva >= sec[i].VirtualAddress && rva < sec[i].VirtualAddress + sec[i].SizeOfRawData)
                return int64_t(sec[i].PointerToRawData) + (rva - sec[i].VirtualAddress);
        return -1;
    };
    const uint64_t delta = reinterpret_cast<uint64_t>(mod) - nt->OptionalHeader.ImageBase;
    const IMAGE_DATA_DIRECTORY relocDir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC];
    for (unsigned s = 0; s < nsec; ++s) {
        if (!(sec[s].Characteristics & IMAGE_SCN_CNT_CODE)) continue;
        const uint32_t va = sec[s].VirtualAddress;
        const uint32_t size = sec[s].Misc.VirtualSize < sec[s].SizeOfRawData ? sec[s].Misc.VirtualSize : sec[s].SizeOfRawData;
        if (size_t(sec[s].PointerToRawData) + size > file.size()) return (why = "truncated code section"), std::vector<CodePatch>();
        std::vector<uint8_t> image(file.begin() + sec[s].PointerToRawData, file.begin() + sec[s].PointerToRawData + size);
        // Base relocations inside this section, as the loader applied them.
        int64_t off = relocDir.VirtualAddress ? rvaToOffset(relocDir.VirtualAddress) : -1;
        const int64_t end = off + relocDir.Size;
        while (off >= 0 && off + int64_t(sizeof(IMAGE_BASE_RELOCATION)) <= end && size_t(end) <= file.size()) {
            const auto* block = reinterpret_cast<const IMAGE_BASE_RELOCATION*>(file.data() + off);
            if (block->SizeOfBlock < sizeof(IMAGE_BASE_RELOCATION)) break;
            const unsigned n = (block->SizeOfBlock - sizeof(IMAGE_BASE_RELOCATION)) / 2;
            const auto* e = reinterpret_cast<const WORD*>(block + 1);
            for (unsigned i = 0; i < n; ++i) {
                if ((e[i] >> 12) != IMAGE_REL_BASED_DIR64) continue;
                const uint32_t rva = block->VirtualAddress + (e[i] & 0xfff);
                if (rva >= va && rva + 8 <= va + size) {
                    uint64_t v;
                    memcpy(&v, &image[rva - va], 8);
                    v += delta;
                    memcpy(&image[rva - va], &v, 8);
                }
            }
            off += block->SizeOfBlock;
        }
        // Runs of differing bytes (gaps of a few equal bytes merged).
        const uint8_t* mem = reinterpret_cast<const uint8_t*>(mod) + va;
        for (uint32_t i = 0; i < size;) {
            if (mem[i] == image[i]) {
                ++i;
                continue;
            }
            uint32_t j = i, lastDiff = i;
            while (j < size && j - lastDiff <= 4) {
                if (mem[j] != image[j]) lastDiff = j;
                ++j;
            }
            CodePatch p;
            p.at = const_cast<uint8_t*>(mem) + i;
            p.patched.assign(mem + i, mem + lastDiff + 1);
            p.original.assign(image.begin() + i, image.begin() + lastDiff + 1);
            out.push_back(std::move(p));
            if (out.size() > 4 || out.back().patched.size() > 32) return (why = "more changes than one hook"), std::vector<CodePatch>();
            i = lastDiff + 1;
        }
    }
    return out;
}

void WriteCode(uint8_t* at, const std::vector<uint8_t>& bytes) {
    DWORD old = 0;
    if (!VirtualProtect(at, bytes.size(), PAGE_EXECUTE_READWRITE, &old)) return;
    memcpy(at, bytes.data(), bytes.size());
    VirtualProtect(at, bytes.size(), old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, bytes.size());
}

// While alive, sl.dlss_g.dll's code is as NVIDIA shipped it (REFramework's hook undone).
struct UnhookedDlssG {
    std::vector<CodePatch> patches;
    UnhookedDlssG() {
        HMODULE mod = GetModuleHandleW(L"sl.dlss_g.dll");
        if (!mod) return;
        std::string why;
        patches = FindCodePatches(mod, why);
        if (!why.empty()) {
            Log("frame generation: sl.dlss_g.dll check: %s (left as is)", why.c_str());
            return;
        }
        if (patches.empty()) return;
        size_t bytes = 0;
        for (const CodePatch& p : patches) bytes += p.patched.size(), WriteCode(p.at, p.original);
        Log("frame generation: another mod (REFramework) hooks sl.dlss_g.dll: its hook (%zu bytes) is skipped while "
            "the game's swapchain is created",
            bytes);
    }
    ~UnhookedDlssG() {
        for (const CodePatch& p : patches) WriteCode(p.at, p.patched);
    }
};

bool InitStreamline(ID3D12Device* device, std::string& error);

// Starts Streamline (once) for the device of the queue the game creates its swapchain on.
bool EnsureStreamline(IUnknown* queueOrDevice) {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    if (g_initTried) return g_ready;
    ID3D12CommandQueue* queue = nullptr;
    if (!queueOrDevice || FAILED(queueOrDevice->QueryInterface(IID_PPV_ARGS(&queue)))) return false;  // not D3D12
    g_initTried = true;
    ID3D12Device* device = nullptr;
    const HRESULT hr = queue->GetDevice(IID_PPV_ARGS(&device));
    queue->Release();
    std::string err;
    if (FAILED(hr) || !device) err = "couldn't get the swapchain's device";
    else if (!InitStreamline(device, err)) device->Release(), device = nullptr;
    if (!device) {
        g_status = err;
        Log("frame generation: %s", err.c_str());
        return false;
    }
    device->Release();  // the game keeps it alive
    g_ready = true;
    g_status = "ready";
    Log("frame generation: Streamline 2.14 started for the game's swapchain");
    return true;
}

// DLSS-G sets itself up while the swapchain is created (its "before CreateSwapChain" hooks), so
// the game's swapchain is created through Streamline's proxy of the factory the game called,
// which returns Streamline's proxy swapchain. The proxy factory creates the real swapchain
// through the same vtable entry: t_creating lets that call through untouched.
void* UpgradeFactory(IUnknown* factory) {
    factory->AddRef();  // the proxy takes this reference
    void* p = factory;
    const sl::Result r = g_sl.upgradeInterface(&p);
    if (r != sl::Result::eOk || !p || p == factory) {
        factory->Release();
        Log("frame generation: slUpgradeInterface(factory) failed: %d", static_cast<int>(r));
        return nullptr;
    }
    return p;
}

void HookProxyPresent(IDXGISwapChain* sc) {
    const bool hooked = Patch(sc, 8, reinterpret_cast<void*>(&HookPresent), reinterpret_cast<void**>(&g_present)) &&
                        Patch(sc, 22, reinterpret_cast<void*>(&HookPresent1), reinterpret_cast<void**>(&g_present1));
    Patch(sc, 10, reinterpret_cast<void*>(&HookSetFullscreenState), reinterpret_cast<void**>(&g_setFullscreen));
    g_upgraded = hooked;
    Log("frame generation: swapchain created through Streamline%s", hooked ? "" : " (present hook FAILED)");
}

// ---------------------------------------------------------------- FSR's swapchain

// Loads AMD's runtime (once) when the game creates its swapchain.
bool EnsureFsr(IUnknown* queueOrDevice) {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    if (g_initTried) return g_ready;
    ID3D12CommandQueue* queue = nullptr;
    if (!queueOrDevice || FAILED(queueOrDevice->QueryInterface(IID_PPV_ARGS(&queue)))) return false;  // not D3D12
    queue->Release();
    g_initTried = true;
    std::string err;
    if (!fsrfg::Load(err)) {
        g_status = err;
        Log("frame generation: %s", err.c_str());
        return false;
    }
    g_ready = true;
    g_status = "ready";
    return true;
}

using ReleaseFn = ULONG(STDMETHODCALLTYPE*)(IUnknown*);
ReleaseFn g_release = nullptr;

// FSR's swapchain: before the game's last reference goes, frame generation and FSR's swapchain
// context are shut down (AMD's order). Its references are counted with AddRef + Release (AddRef
// isn't hooked).
ULONG STDMETHODCALLTYPE HookRelease(IUnknown* o) {
    if (o == fsrfg::Proxy()) {
        o->AddRef();
        const ULONG now = g_release(o);
        if (now <= fsrfg::OwnReferences() + 1) {
            std::lock_guard<std::recursive_mutex> lock(g_mutex);
            g_upgraded = false;
            g_fgOn = false;
            fsrfg::BeforeSwapchainRelease();
        }
    }
    return g_release(o);
}

void HookFsrProxy(IDXGISwapChain* sc) {
    const bool hooked = Patch(sc, 8, reinterpret_cast<void*>(&HookPresent), reinterpret_cast<void**>(&g_present)) &&
                        Patch(sc, 22, reinterpret_cast<void*>(&HookPresent1), reinterpret_cast<void**>(&g_present1)) &&
                        Patch(sc, 2, reinterpret_cast<void*>(&HookRelease), reinterpret_cast<void**>(&g_release));
    Patch(sc, 10, reinterpret_cast<void*>(&HookSetFullscreenState), reinterpret_cast<void**>(&g_setFullscreen));
    g_upgraded = hooked;
    Log("frame generation: swapchain created through FSR%s", hooked ? "" : " (present hook FAILED)");
}

// FSR creates the real swapchain through the same factory method: t_creating lets that through.
HRESULT CreateThroughFsr(IUnknown* dev, const std::function<HRESULT(ID3D12CommandQueue*, std::string&)>& create) {
    ID3D12CommandQueue* queue = nullptr;
    if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&queue)))) return E_NOINTERFACE;
    std::string err;
    t_creating = true;
    const HRESULT hr = create(queue, err);
    t_creating = false;
    queue->Release();
    if (FAILED(hr)) {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        g_status = err;
        Log("frame generation: %s: the game's own swapchain is used", err.c_str());
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE HookCreateSwapChain(IDXGIFactory* f, IUnknown* dev, DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** out) {
    void* caller = _ReturnAddress();
    if (Fsr()) {
        if (t_creating || CalledFromStreamline(caller) || !EnsureFsr(dev)) return g_createSwapChain(f, dev, desc, out);
        const HRESULT hr = CreateThroughFsr(dev, [&](ID3D12CommandQueue* q, std::string& e) {
            return fsrfg::CreateSwapChain(f, q, desc, out, e);
        });
        if (FAILED(hr)) return g_createSwapChain(f, dev, desc, out);
        HookFsrProxy(*out);
        return hr;
    }
    if (t_creating || CalledFromStreamline(caller) || CalledByReFramework() || !EnsureStreamline(dev))
        return g_createSwapChain(f, dev, desc, out);
    void* proxy = UpgradeFactory(f);
    if (!proxy) return g_createSwapChain(f, dev, desc, out);
    t_creating = true;
    HRESULT hr;
    {
        UnhookedDlssG unhooked;
        hr = static_cast<IDXGIFactory*>(proxy)->CreateSwapChain(dev, desc, out);
    }
    t_creating = false;
    static_cast<IUnknown*>(proxy)->Release();
    if (SUCCEEDED(hr) && out && *out) HookProxyPresent(*out);
    else Log("frame generation: CreateSwapChain through Streamline failed: 0x%08lx", static_cast<unsigned long>(hr));
    return hr;
}

HRESULT STDMETHODCALLTYPE HookCreateForHwnd(IDXGIFactory2* f, IUnknown* dev, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1* desc,
                                            const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fs, IDXGIOutput* output, IDXGISwapChain1** out) {
    void* caller = _ReturnAddress();
    if (Fsr()) {
        if (t_creating || CalledFromStreamline(caller) || output || !EnsureFsr(dev))
            return g_createForHwnd(f, dev, hwnd, desc, fs, output, out);
        const HRESULT hr = CreateThroughFsr(dev, [&](ID3D12CommandQueue* q, std::string& e) {
            return fsrfg::CreateSwapChainForHwnd(f, q, hwnd, desc, fs, out, e);
        });
        if (FAILED(hr)) return g_createForHwnd(f, dev, hwnd, desc, fs, output, out);
        HookFsrProxy(*out);
        return hr;
    }
    if (t_creating || CalledFromStreamline(caller) || CalledByReFramework() || !EnsureStreamline(dev))
        return g_createForHwnd(f, dev, hwnd, desc, fs, output, out);
    void* proxy = UpgradeFactory(f);
    if (!proxy) return g_createForHwnd(f, dev, hwnd, desc, fs, output, out);
    t_creating = true;
    HRESULT hr;
    {
        UnhookedDlssG unhooked;
        hr = static_cast<IDXGIFactory2*>(proxy)->CreateSwapChainForHwnd(dev, hwnd, desc, fs, output, out);
    }
    t_creating = false;
    static_cast<IUnknown*>(proxy)->Release();
    if (SUCCEEDED(hr) && out && *out) HookProxyPresent(*out);
    else Log("frame generation: CreateSwapChainForHwnd through Streamline failed: 0x%08lx", static_cast<unsigned long>(hr));
    return hr;
}

// 2.0: the system DXGI factory's swapchain creation is hooked by the rdx layer (rdx_hooks.cpp);
// it hands the game's swapchain creation to these (g_create* get the unhooked creation).
bool HookFactory(std::string&) {
    rdx::SetSwapchainCreators(&HookCreateSwapChain, &HookCreateForHwnd, &g_createSwapChain, &g_createForHwnd);
    return true;
}

// ---------------------------------------------------------------- Streamline

void OnSlLog(sl::LogType type, const char* msg) {
    if (type == sl::LogType::eInfo) return;  // Streamline's own log file has them
    std::string s = msg ? msg : "";
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    // A frame without inputs (the game drew no new main view, e.g. raising the biosensor scope) makes
    // Streamline report the missing tags, 2-3 lines a frame: the first ones are logged, then counted.
    if (s.find("not set for frame") != std::string::npos || s.find("Failed to find global tag") != std::string::npos ||
        s.find("Unable to find 'common' constants") != std::string::npos) {
        static uint32_t seen = 0;
        if (++seen > 12) {
            if (seen == 13) Log("streamline: further 'missing inputs for a frame' messages not logged");
            return;
        }
    }
    Log("streamline %s: %s", type == sl::LogType::eError ? "error" : "warning", s.c_str());
}

template <typename T>
bool Proc(T*& fn, const char* name) {
    fn = reinterpret_cast<T*>(GetProcAddress(g_sl.mod, name));
    return fn != nullptr;
}

template <typename T>
void Feature(sl::Feature f, T*& fn, const char* name) {
    void* p = nullptr;
    fn = g_sl.getFeatureFunction(f, name, p) == sl::Result::eOk ? reinterpret_cast<T*>(p) : nullptr;
    if (!fn) Log("frame generation: %s not available", name);
}

// Tells Streamline the Reflex mode chosen (Streamline started; at start and when the setting changes).
void ApplyReflex() {
    if (!g_sl.reflexSetOptions) return;
    sl::ReflexOptions reflex{};
    reflex.mode = g_set.reflex == 1 ? sl::ReflexMode::eLowLatencyWithBoost : sl::ReflexMode::eLowLatency;
    const sl::Result r = g_sl.reflexSetOptions(reflex);
    if (r != sl::Result::eOk) Log("frame generation: slReflexSetOptions failed: %d", static_cast<int>(r));
    else Log("Reflex: %s", kReflexNames[g_set.reflex]);
}

bool InitStreamline(ID3D12Device* device, std::string& error) {
    static std::wstring dir;
    dir = ExeDir() + L"streamline\\";
    const std::wstring interposer = dir + L"sl.interposer.dll";
    if (GetFileAttributesW(interposer.c_str()) == INVALID_FILE_ATTRIBUTES) {
        error = "streamline\\sl.interposer.dll missing next to the game";
        return false;
    }
    if (!sl::security::verifyEmbeddedSignature(interposer.c_str())) {
        error = "sl.interposer.dll isn't signed by NVIDIA";
        return false;
    }
    g_sl.mod = LoadLibraryW(interposer.c_str());
    if (!g_sl.mod || !Proc(g_sl.init, "slInit") || !Proc(g_sl.shutdown, "slShutdown") ||
        !Proc(g_sl.isFeatureSupported, "slIsFeatureSupported") || !Proc(g_sl.getFeatureRequirements, "slGetFeatureRequirements") ||
        !Proc(g_sl.setTagForFrame, "slSetTagForFrame") || !Proc(g_sl.setConstants, "slSetConstants") ||
        !Proc(g_sl.getFeatureFunction, "slGetFeatureFunction") || !Proc(g_sl.getNewFrameToken, "slGetNewFrameToken") ||
        !Proc(g_sl.setD3DDevice, "slSetD3DDevice") || !Proc(g_sl.upgradeInterface, "slUpgradeInterface")) {
        error = "couldn't load sl.interposer.dll";
        return false;
    }

    sl::Preferences pref{};
    const wchar_t* paths[] = {dir.c_str()};
    pref.pathsToPlugins = paths;
    pref.numPathsToPlugins = 1;
    pref.pathToLogsAndData = dir.c_str();  // sl.log
    pref.logLevel = sl::LogLevel::eDefault;
    pref.logMessageCallback = &OnSlLog;
    // No over-the-air updates: only the DLLs that ship with the add-on are used.
    pref.flags = sl::PreferenceFlags::eDisableCLStateTracking | sl::PreferenceFlags::eUseManualHooking |
                 sl::PreferenceFlags::eUseFrameBasedResourceTagging;
    static const sl::Feature features[] = {sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL};
    pref.featuresToLoad = features;
    pref.numFeaturesToLoad = 3;
    pref.engine = sl::EngineType::eCustom;
    pref.engineVersion = "RE Engine";
    pref.projectId = kProjectId;
    pref.renderAPI = sl::RenderAPI::eD3D12;
    sl::Result r = g_sl.init(pref, sl::kSDKVersion);
    if (r != sl::Result::eOk) {
        error = "slInit failed (" + std::to_string(static_cast<int>(r)) + ")";
        return false;
    }
    r = g_sl.setD3DDevice(device);
    if (r != sl::Result::eOk) {
        error = "slSetD3DDevice failed (" + std::to_string(static_cast<int>(r)) + ")";
        return false;
    }
    s_slDeviceOwn = rdx_IsD3D12Own(device) ? 1 : 0;
    Log("frame generation: Streamline's device is %s (DLSS hands NGX the same kind)",
        s_slDeviceOwn.load() ? "D3D12's own" : "a wrapper (ReShade's)");
    LUID luid = device->GetAdapterLuid();
    sl::AdapterInfo adapter{};
    adapter.deviceLUID = reinterpret_cast<uint8_t*>(&luid);
    adapter.deviceLUIDSizeInBytes = sizeof(luid);
    r = g_sl.isFeatureSupported(sl::kFeatureDLSS_G, adapter);
    if (r != sl::Result::eOk) {
        error = "DLSS Frame Generation not supported here (" + std::to_string(static_cast<int>(r)) +
                "): needs an RTX 40/50, a recent driver and hardware-accelerated GPU scheduling";
        return false;
    }
    sl::FeatureRequirements req{};
    if (g_sl.getFeatureRequirements(sl::kFeatureDLSS_G, req) == sl::Result::eOk)
        Log("frame generation: requirements flags 0x%x", static_cast<unsigned>(req.flags));

    Feature(sl::kFeatureDLSS_G, g_sl.dlssgSetOptions, "slDLSSGSetOptions");
    Feature(sl::kFeatureDLSS_G, g_sl.dlssgGetState, "slDLSSGGetState");
    Feature(sl::kFeatureReflex, g_sl.reflexSetOptions, "slReflexSetOptions");
    Feature(sl::kFeatureReflex, g_sl.reflexSleep, "slReflexSleep");
    Feature(sl::kFeatureReflex, g_sl.reflexGetState, "slReflexGetState");
    Feature(sl::kFeaturePCL, g_sl.pclSetMarker, "slPCLSetMarker");
    if (!g_sl.dlssgSetOptions || !g_sl.reflexSetOptions || !g_sl.pclSetMarker) {
        error = "Streamline features missing (see the log)";
        return false;
    }
    ApplyReflex();  // DLSS-G requires Reflex
    const uint32_t first = 0;
    if (g_sl.getNewFrameToken(g_token, &first) != sl::Result::eOk) {
        error = "slGetNewFrameToken failed";
        return false;
    }
    g_frame = 0;
    return true;
}

bool g_factoryHooked = false;

void OnInitDevice(device* dev) {
    if (dev->get_api() != device_api::d3d12) return;
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    if (g_factoryHooked || !g_set.enabled) return;
    std::string err;
    if (!HookFactory(err)) {
        g_status = err;
        Log("frame generation: %s", err.c_str());
        return;
    }
    g_factoryHooked = true;
    g_status = "waiting for the game's swapchain";
    Log("frame generation: swapchain creation hooked");
}

void OnDestroyDevice(device* dev) {
    if (dev->get_api() != device_api::d3d12) return;
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    if (g_hudlessRtv.handle && g_hudlessDevice == dev) dev->destroy_resource_view(g_hudlessRtv), g_hudlessRtv = {0};
    if (g_hudlessTex.handle && g_hudlessDevice == dev) dev->destroy_resource(g_hudlessTex), g_hudlessTex = {0};
    if (g_uiReadback.handle && g_hudlessDevice == dev) dev->destroy_resource(g_uiReadback), g_uiReadback = {0};
    if (g_hudlessDevice == dev) DestroyMask(dev);
    if (Fsr() && g_ready) fsrfg::Shutdown();  // normally done already, with the swapchain
    ReleaseDepthCopies();
    g_pendingInputs.clear(), g_pendingHud.clear();
    if (!g_ready) return;
    g_ready = false;
    g_status = "shut down";
    if (Fsr()) {
        g_upgraded = false;
        Log("frame generation: FSR shut down");
        return;
    }
    g_sl.shutdown();
    Log("frame generation: Streamline shut down");
}

// The frame index inputs are meant for: this frame, or the next one if this one has them already.
// UINT32_MAX if both have them.


// ---------------------------------------------------------------- the HUD layer
//
// The HUD is drawn into its own back-buffer-sized 8-bit layer, the last one bound before the
// scene copy (below): its alpha says where the HUD is, which frame generation needs to keep the
// HUD from warping. UE may store that alpha inverted, so a row of it is read back once (top
// middle of the screen, normally free of HUD): alpha 0 there means it can be used as is.

struct __declspec(uuid("9a4e0c2b-6d1f-4b83-a5e7-2c8f1b0d3e74")) FgList {
    resource uiLayer = {0};  // last back-buffer-sized 8-bit render target bound on this list
};

enum class UiCheck { pending, reading, usable, inverted, unusable };
UiCheck g_uiCheck = UiCheck::pending;
uint64_t g_uiReadAt = 0;  // present count when the readback copy was recorded
int g_uiTries = 0;
std::atomic<uint64_t> g_uiCount{0};

void OnInitList(command_list* cl) { cl->create_private_data<FgList>(); }

void OnDestroyResource(device* dev, resource r) {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    for (size_t i = 0; i < g_mask.srvs.size(); ++i)
        if (g_mask.srvs[i].first == r.handle) {
            dev->destroy_resource_view(g_mask.srvs[i].second);
            g_mask.srvs.erase(g_mask.srvs.begin() + i);
            return;
        }
}
void OnDestroyList(command_list* cl) { cl->destroy_private_data<FgList>(); }
void OnResetList(command_list* cl) {
    if (FgList* l = cl->get_private_data<FgList>()) l->uiLayer = {0};
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    g_pendingInputs.erase(cl->get_native());
    g_pendingHud.erase(cl->get_native());
}

bool IsUiFormat(format f) {
    return f == format::b8g8r8a8_typeless || f == format::b8g8r8a8_unorm || f == format::r8g8b8a8_typeless ||
           f == format::r8g8b8a8_unorm;
}

void OnBindRenderTargets(command_list* cl, uint32_t count, const resource_view* rtvs, resource_view) {
    if (!g_ready || !g_set.enabled || !g_bbWidth || count == 0 || !rtvs[0].handle) return;
    FgList* l = cl->get_private_data<FgList>();
    if (!l) return;
    device* dev = cl->get_device();
    const resource r = dev->get_resource_from_view(rtvs[0]);
    if (!r.handle) return;
    const resource_desc d = dev->get_resource_desc(r);
    if (d.type == resource_type::texture_2d && d.texture.width == g_bbWidth && d.texture.height == g_bbHeight &&
        IsUiFormat(d.texture.format))
        l->uiLayer = r;
}

// Records a copy of 64 pixels of the HUD layer's top-middle row (state render target).
void ReadUiRow(command_list* cl, resource ui) {
    device* dev = cl->get_device();
    if (!g_uiReadback.handle &&
        !dev->create_resource(resource_desc(256, memory_heap::readback, resource_usage::copy_dest), nullptr,
                              resource_usage::copy_dest, &g_uiReadback)) {
        g_uiCheck = UiCheck::unusable;
        return;
    }
    const subresource_box box = {g_bbWidth / 2 - 32, g_bbHeight / 4, 0, g_bbWidth / 2 + 32, g_bbHeight / 4 + 1, 1};
    cl->barrier(ui, resource_usage::render_target, resource_usage::copy_source);
    cl->copy_texture_to_buffer(ui, 0, &box, g_uiReadback, 0, 64, 1);
    cl->barrier(ui, resource_usage::copy_source, resource_usage::render_target);
    g_uiCheck = UiCheck::reading;
    g_uiReadAt = g_presents;
}

// A few frames later (the GPU is done): alpha 0 everywhere in the row means usable.
void CheckUiRow() {
    if (g_uiCheck != UiCheck::reading || g_presents < g_uiReadAt + 4 || !g_hudlessDevice) return;
    void* data = nullptr;
    if (!g_hudlessDevice->map_buffer_region(g_uiReadback, 0, 256, map_access::read_only, &data) || !data) {
        g_uiCheck = UiCheck::unusable;
        return;
    }
    const uint8_t* px = static_cast<const uint8_t*>(data);
    int zero = 0, full = 0;
    for (int i = 0; i < 64; ++i) zero += px[i * 4 + 3] == 0, full += px[i * 4 + 3] == 255;
    g_hudlessDevice->unmap_buffer_region(g_uiReadback);
    if (zero == 64) {
        g_uiCheck = UiCheck::usable;
        Log("frame generation: HUD layer alpha is 0 where there's no HUD: used as the HUD mask");
    } else if (full == 64) {
        g_uiCheck = UiCheck::inverted;
        Log("frame generation: HUD layer alpha is 1 where there's no HUD (inverted): used as the HUD mask, flipped");
    } else if (++g_uiTries < 5) {
        g_uiCheck = UiCheck::pending;  // maybe HUD there right now: look again later
        Log("frame generation: HUD layer check %d: %d of 64 pixels transparent, %d opaque", g_uiTries, zero, full);
    } else {
        g_uiCheck = UiCheck::unusable;
        Log("frame generation: HUD layer alpha doesn't look like a UI mask (%d of 64 transparent): not used", zero);
    }
}

bool CreateMaskPipeline(device* dev) {
    if (g_mask.pipe.handle) return true;
    if (g_mask.failed) return false;
    constant_range c = {};
    c.count = 4;
    c.visibility = shader_stage::all_compute;
    descriptor_range srv = {};
    srv.count = 1;
    srv.visibility = shader_stage::all_compute;
    srv.type = descriptor_type::shader_resource_view;
    descriptor_range uav = {};
    uav.count = 1;
    uav.visibility = shader_stage::all_compute;
    uav.type = descriptor_type::unordered_access_view;
    const pipeline_layout_param params[3] = {pipeline_layout_param(c), pipeline_layout_param(srv), pipeline_layout_param(uav)};
    shader_desc cs = {};
    cs.code = kUiAlphaCs;
    cs.code_size = sizeof(kUiAlphaCs);
    pipeline_subobject sub = {pipeline_subobject_type::compute_shader, 1, &cs};
    const resource_desc d(g_bbWidth, g_bbHeight, 1, 1, format::r8_unorm, 1, memory_heap::default_,
                          resource_usage::shader_resource | resource_usage::unordered_access);
    if (!dev->create_pipeline_layout(3, params, &g_mask.layout) || !dev->create_pipeline(g_mask.layout, 1, &sub, &g_mask.pipe) ||
        !dev->create_resource(d, nullptr, resource_usage::shader_resource, &g_mask.tex) ||
        !dev->create_resource_view(g_mask.tex, resource_usage::unordered_access, resource_view_desc(format::r8_unorm), &g_mask.uav)) {
        g_mask.failed = true;
        Log("frame generation: couldn't create the HUD mask shader");
        return false;
    }
    return true;
}

format UnormOf(format f) {
    return f == format::b8g8r8a8_typeless ? format::b8g8r8a8_unorm : f == format::r8g8b8a8_typeless ? format::r8g8b8a8_unorm : f;
}

// Records the mask from the HUD layer (state render target) and puts the game's state back.
bool RecordMask(command_list* cl, resource ui) {
    device* dev = cl->get_device();
    if (!CreateMaskPipeline(dev)) return false;
    resource_view srv = {0};
    for (const auto& [h, v] : g_mask.srvs)
        if (h == ui.handle) srv = v;
    if (!srv.handle) {
        const format f = UnormOf(dev->get_resource_desc(ui).texture.format);
        if (g_mask.srvs.size() >= 16 || !dev->create_resource_view(ui, resource_usage::shader_resource, resource_view_desc(f), &srv))
            return false;
        g_mask.srvs.push_back({ui.handle, srv});
    }
    const uint32_t params[4] = {g_bbWidth, g_bbHeight, g_uiCheck == UiCheck::inverted ? 1u : 0u, 0};
    cl->barrier(ui, resource_usage::render_target, resource_usage::shader_resource);
    cl->barrier(g_mask.tex, resource_usage::shader_resource, resource_usage::unordered_access);
    cl->bind_pipeline(pipeline_stage::all_compute, g_mask.pipe);
    cl->push_constants(shader_stage::all_compute, g_mask.layout, 0, 0, 4, params);
    descriptor_table_update u = {};
    u.count = 1;
    u.type = descriptor_type::shader_resource_view;
    u.descriptors = &srv;
    cl->push_descriptors(shader_stage::all_compute, g_mask.layout, 1, u);
    u.type = descriptor_type::unordered_access_view;
    u.descriptors = &g_mask.uav;
    cl->push_descriptors(shader_stage::all_compute, g_mask.layout, 2, u);
    cl->dispatch((g_bbWidth + 7) / 8, (g_bbHeight + 7) / 8, 1);
    cl->barrier(g_mask.tex, resource_usage::unordered_access, resource_usage::shader_resource);
    cl->barrier(ui, resource_usage::shader_resource, resource_usage::render_target);
    RestoreListState(cl);
    return true;
}

// UE's HDR output draws the HUD into separate layers, copies the finished scene out of the back
// buffer and then blends the HUD over that copy. The copy's source is the picture before the
// HUD: it's copied into our own texture and handed to frame generation, so the HUD isn't warped
// with the scene. (Without that copy, as in SDR, frame generation runs without it.)
// Hands one frame's depth, motion vectors and camera to frame <frame>: kept for FSR (taken right
// before that frame's Present), or tagged for Streamline. <list>: the command list they were
// recorded in (when handed over at recording), or null (at submission).
void GiveInputs(uint32_t frame, const PendingInputs& p, ID3D12GraphicsCommandList* list) {
    Trace(list ? "inputs recorded" : "inputs submitted", frame);
    // Two sets for one frame (a hitch, another view): Streamline refuses different constants for
    // the same frame, so the first one stays.
    if (frame == UINT32_MAX || g_inputs.Has(frame)) return void(++g_tagWhy["second set in a frame, skipped"]);
    if (Fsr()) {
        g_fsrByFrame[frame] = p;
        while (g_fsrByFrame.size() > 4) g_fsrByFrame.erase(g_fsrByFrame.begin());
        g_inputs.Set(frame);
        ++g_tagsSet;
        if (++g_tagged == 1) Log("frame generation: first frame's inputs (%ux%u)", p.rw, p.rh);
        return;
    }
    sl::FrameToken* token = TokenFor(frame);
    if (!token) return void(++g_tagWhy["no frame token"]);
    sl::Result r = g_sl.setConstants(p.constants, *token, sl::ViewportHandle(0));
    if (r != sl::Result::eOk) {
        static int logged = 0;
        if (logged++ < 10) Log("frame generation: slSetConstants failed: %d", static_cast<int>(r));
        return;
    }
    sl::Resource depthRes(sl::ResourceType::eTex2d, p.depth, nullptr, nullptr, kDepthReadState);
    sl::Resource motionRes(sl::ResourceType::eTex2d, p.motion, nullptr, nullptr, p.motionState);
    const sl::Extent extent{0, 0, p.rw, p.rh};
    // The back buffer itself comes from the swapchain; only its extent (all of it) is passed.
    const sl::Extent bbExtent{0, 0, g_bbWidth, g_bbHeight};
    const sl::ResourceTag tags[3] = {
        sl::ResourceTag(&depthRes, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilPresent, &extent),
        sl::ResourceTag(&motionRes, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilPresent, &extent),
        sl::ResourceTag(nullptr, sl::kBufferTypeBackbuffer, sl::ResourceLifecycle::eValidUntilPresent, &bbExtent)};
    r = g_sl.setTagForFrame(*token, sl::ViewportHandle(0), tags, g_bbWidth ? 3 : 2, list);
    if (r != sl::Result::eOk) {
        static int logged = 0;
        if (logged++ < 10) Log("frame generation: slSetTagForFrame failed: %d", static_cast<int>(r));
        return;
    }
    g_inputs.Set(frame);
    ++g_tagsSet;
    if (++g_tagged == 1) Log("frame generation: first frame tagged %s (%ux%u)", list ? "at recording" : "at submission", p.rw, p.rh);
}

// Hands the picture before the HUD (and the HUD mask if <mask>) to frame <frame>.
void GiveHud(uint32_t frame, bool mask, ID3D12GraphicsCommandList* list) {
    if (frame == UINT32_MAX || !g_hudlessTex.handle) return;
    mask = mask && g_mask.tex.handle;
    if (Fsr()) {
        g_hudless.Set(frame), ++g_hudlessCount;
        if (mask) g_hudMask.Set(frame), ++g_uiCount;
        return;
    }
    sl::FrameToken* token = TokenFor(frame);
    if (!token) return;
    const sl::Extent extent{0, 0, g_bbWidth, g_bbHeight};
    sl::Resource res(sl::ResourceType::eTex2d, reinterpret_cast<void*>(g_hudlessTex.handle), nullptr, nullptr,
                     D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    sl::Resource maskRes(sl::ResourceType::eTex2d, reinterpret_cast<void*>(g_mask.tex.handle), nullptr, nullptr,
                         D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    const sl::ResourceTag tags[2] = {
        sl::ResourceTag(&res, sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eValidUntilPresent, &extent),
        sl::ResourceTag(&maskRes, sl::kBufferTypeUIAlpha, sl::ResourceLifecycle::eValidUntilPresent, &extent)};
    const uint32_t n = mask ? 2 : 1;
    if (g_sl.setTagForFrame(*token, sl::ViewportHandle(0), tags, n, list) == sl::Result::eOk) {
        g_hudless.Set(frame);
        ++g_hudlessCount;
        if (n == 2) ++g_uiCount;
    } else {
        static int logged = 0;
        if (logged++ < 10) Log("frame generation: tagging the pre-HUD picture failed");
    }
}

bool OnCopyResource(command_list* cl, resource src, resource dst) {
    if (!g_ready || !g_set.enabled || !g_bbWidth) return false;
    device* dev = cl->get_device();
    const resource_desc sd = dev->get_resource_desc(src);
    if (sd.type != resource_type::texture_2d || sd.texture.width != g_bbWidth || sd.texture.height != g_bbHeight ||
        sd.texture.format != g_bbFormat)
        return false;
    const resource_desc dd = dev->get_resource_desc(dst);
    if (dd.texture.width != g_bbWidth || dd.texture.height != g_bbHeight || dd.texture.format != g_bbFormat) return false;
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    if (!Frames()) return false;
    if (!g_hudlessTex.handle) {
        const resource_desc d(g_bbWidth, g_bbHeight, 1, 1, g_bbFormat, 1, memory_heap::default_,
                              resource_usage::shader_resource | resource_usage::copy_dest);
        if (!dev->create_resource(d, nullptr, resource_usage::shader_resource, &g_hudlessTex)) {
            Log("frame generation: couldn't create the %ux%u pre-HUD texture", g_bbWidth, g_bbHeight);
            g_bbWidth = 0;  // don't try again
            return false;
        }
        g_hudlessDevice = dev;
        Log("frame generation: pre-HUD picture found (%ux%u, format %u)", g_bbWidth, g_bbHeight,
            static_cast<uint32_t>(g_bbFormat));
    }
    // The game has the back buffer in the copy-source state for its own copy, recorded after ours.
    cl->barrier(g_hudlessTex, resource_usage::shader_resource, resource_usage::copy_dest);
    cl->copy_resource(src, g_hudlessTex);
    cl->barrier(g_hudlessTex, resource_usage::copy_dest, resource_usage::shader_resource);
    bool mask = false;
    FgList* l = cl->get_private_data<FgList>();
    const resource ui = l ? l->uiLayer : resource{0};
    if (ui.handle) {
        if (g_uiCheck == UiCheck::pending && g_presents > 120) ReadUiRow(cl, ui);  // past the first frames
        if ((g_uiCheck == UiCheck::usable || g_uiCheck == UiCheck::inverted) && RecordMask(cl, ui)) mask = true;
    }
    if (kTagAtRecord)
        GiveHud(TargetFrame(g_hudless), mask, reinterpret_cast<ID3D12GraphicsCommandList*>(cl->get_native()));
    else
        g_pendingHud[cl->get_native()].mask = mask;  // handed over when the list is submitted
    return false;  // the game's copy goes ahead
}

void OnInitSwapchain(swapchain* sc, bool) {
    const resource bb = sc->get_back_buffer(0);
    if (!bb.handle) return;
    const resource_desc d = sc->get_device()->get_resource_desc(bb);
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    if (g_hudlessTex.handle && (d.texture.width != g_bbWidth || d.texture.height != g_bbHeight || d.texture.format != g_bbFormat)) {
        if (g_hudlessRtv.handle) g_hudlessDevice->destroy_resource_view(g_hudlessRtv), g_hudlessRtv = {0};
        g_hudlessDevice->destroy_resource(g_hudlessTex);  // resize: the game waits for the GPU first
        g_hudlessTex = {0};
        DestroyMask(g_hudlessDevice);
    }
    g_bbWidth = d.texture.width, g_bbHeight = d.texture.height, g_bbFormat = d.texture.format;
    g_rsSwapchain = sc;
}

void OnDestroySwapchain(swapchain* sc, bool) {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    g_bbWidth = 0;  // no pre-HUD copies until the swapchain is back
    if (g_rsSwapchain == sc) g_rsSwapchain = nullptr;
}

}  // namespace

std::string FrameGenDiag() {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    if (!g_ready) return "";
    char buf[160];
    snprintf(buf, sizeof(buf), " FG: screen %ux%u, tags set %u, frames untagged %u, pending %zu, %s", g_bbWidth, g_bbHeight,
             g_tagsSet, g_framesUntagged, g_pendingInputs.size(), g_fgOn ? "on" : "paused");
    std::string s = buf;
    for (const auto& [why, n] : g_tagWhy) {
        snprintf(buf, sizeof(buf), " {tag: %s %u}", why.c_str(), n);
        s += buf;
    }
    g_tagWhy.clear(), g_tagsSet = 0, g_framesUntagged = 0;
    return s;
}

bool FrameGenWantsCamera() { return g_set.enabled && g_ready; }

bool FrameGenEnabled() { return g_set.enabled; }

bool FrameGenWantsHudless() {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    return g_set.enabled && g_ready && Frames() && g_bbWidth && !g_hudlessFailed;
}

bool FrameGenHudlessTarget(device* dev, resource* tex, resource_view* rtv) {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    if (!g_ready || !g_bbWidth || g_hudlessFailed) return false;
    if (!g_hudlessTex.handle) {
        const resource_desc d(g_bbWidth, g_bbHeight, 1, 1, g_bbFormat, 1, memory_heap::default_,
                              resource_usage::shader_resource | resource_usage::render_target);
        if (!dev->create_resource(d, nullptr, resource_usage::shader_resource, &g_hudlessTex) ||
            !dev->create_resource_view(g_hudlessTex, resource_usage::render_target, resource_view_desc(g_bbFormat), &g_hudlessRtv)) {
            if (g_hudlessTex.handle) dev->destroy_resource(g_hudlessTex), g_hudlessTex = {0};
            g_hudlessFailed = true;
            Log("frame generation: couldn't create the %ux%u picture-before-the-HUD texture (format %u)", g_bbWidth, g_bbHeight,
                static_cast<uint32_t>(g_bbFormat));
            return false;
        }
        g_hudlessDevice = dev;
        Log("frame generation: picture-before-the-HUD texture %ux%u, format %u", g_bbWidth, g_bbHeight,
            static_cast<uint32_t>(g_bbFormat));
    }
    *tex = g_hudlessTex, *rtv = g_hudlessRtv;
    return true;
}

void FrameGenHudlessDrawn(command_list* cl) {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    if (!g_ready || !Frames()) return;
    if (kTagAtRecord) GiveHud(TargetFrame(g_hudless), false, reinterpret_cast<ID3D12GraphicsCommandList*>(cl->get_native()));
    else g_pendingHud[cl->get_native()].mask = false;  // handed over when the list is submitted
}

bool FrameGenIsScreen(unsigned width, unsigned height) {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    return g_bbWidth && width == g_bbWidth && height == g_bbHeight;
}

void FrameGenSetSceneInfo(const float* scene) {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    if (!g_ready) return;
    Camera c;
    c.valid = CameraFromScene(scene, c);
    if (c.valid) g_camera = c;
}

void FrameGenTag(ID3D12GraphicsCommandList* list, ID3D12Resource* depth, unsigned depthState, ID3D12Resource* motion,
                 unsigned motionState, unsigned rw, unsigned rh, float jitterX, float jitterY, float mvScaleX,
                 float mvScaleY, bool reset) {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    if (!g_ready || !g_set.enabled || !Frames()) return;
    if (!g_camera.valid) return void(++g_tagWhy["no camera"]);
    const Camera cam = g_camera;  // the last good one: a frame without a fresh SceneInfo keeps it
    sl::Constants c{};
    float inv[16], prevToCur[16];
    ToSl(c.cameraViewToClip, cam.viewToClip);
    const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    if (!Invert(cam.viewToClip, inv)) return void(++g_tagWhy["projection"]);
    bool noPrevious = false;  // no previous-frame camera (a camera cut): no camera motion, history reset
    if (!Invert(cam.clipToPrevClip, prevToCur)) {
        noPrevious = true;
        ++g_tagWhy["no previous camera (reset)"];
    }
    ToSl(c.clipToCameraView, inv);
    ToSl(c.clipToLensClip, identity);
    ToSl(c.clipToPrevClip, noPrevious ? identity : cam.clipToPrevClip);
    ToSl(c.prevClipToClip, noPrevious ? identity : prevToCur);
    reset = reset || noPrevious;
    c.jitterOffset = sl::float2(jitterX, jitterY);
    c.mvecScale = sl::float2(mvScaleX, mvScaleY);  // to UV offsets
    c.cameraPinholeOffset = sl::float2(0, 0);
    c.cameraPos = sl::float3(cam.pos[0], cam.pos[1], cam.pos[2]);
    c.cameraRight = sl::float3(cam.right[0], cam.right[1], cam.right[2]);
    c.cameraUp = sl::float3(cam.up[0], cam.up[1], cam.up[2]);
    c.cameraFwd = sl::float3(cam.fwd[0], cam.fwd[1], cam.fwd[2]);
    const float* p = cam.viewToClip;
    c.cameraNear = cam.nearZ;
    c.cameraFar = cam.farZ > 0 ? cam.farZ : 1e7f;  // RE Engine: infinite far plane
    c.cameraFOV = 2 * std::atan(1 / p[5]);
    c.cameraAspectRatio = p[5] / p[0];
    c.depthInverted = sl::Boolean::eTrue;
    c.cameraMotionIncluded = sl::Boolean::eTrue;
    c.motionVectors3D = sl::Boolean::eFalse;
    c.reset = reset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    c.orthographicProjection = sl::Boolean::eFalse;
    c.motionVectorsDilated = sl::Boolean::eFalse;
    c.motionVectorsJittered = sl::Boolean::eFalse;
    c.minRelativeLinearDepthObjectSeparation = g_set.separation;
    // The game reuses its depth later in the frame: copy it (our copy stays valid until the Present).
    ID3D12Resource* copy = DepthCopy(depth);
    if (!copy) return void(++g_tagWhy["depth copy"]);
    if (g_pendingInputs.count(reinterpret_cast<uint64_t>(list))) ++g_tagWhy["two in one list"];
    const D3D12_RESOURCE_STATES st = static_cast<D3D12_RESOURCE_STATES>(depthState);
    const D3D12_RESOURCE_BARRIER before[2] = {Transition(depth, st, D3D12_RESOURCE_STATE_COPY_SOURCE),
                                              Transition(copy, kDepthReadState, D3D12_RESOURCE_STATE_COPY_DEST)};
    const D3D12_RESOURCE_BARRIER after[2] = {Transition(depth, D3D12_RESOURCE_STATE_COPY_SOURCE, st),
                                             Transition(copy, D3D12_RESOURCE_STATE_COPY_DEST, kDepthReadState)};
    list->ResourceBarrier(2, before);
    list->CopyResource(copy, depth);
    list->ResourceBarrier(2, after);
    PendingInputs inputs;
    inputs.constants = c;
    inputs.depth = copy, inputs.motion = motion, inputs.motionState = motionState, inputs.rw = rw, inputs.rh = rh;
    inputs.mvScaleX = mvScaleX, inputs.mvScaleY = mvScaleY;
    if (kTagAtRecord) GiveInputs(TargetFrame(g_inputs), inputs, list);
    else g_pendingInputs[reinterpret_cast<uint64_t>(list)] = inputs;  // handed over when the list is submitted
}

namespace {

// A command list was submitted: what it prepared belongs to the frame the next Present shows.
void OnExecute(command_queue*, command_list* cl) {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    if (g_pendingInputs.empty() && g_pendingHud.empty()) return;
    const uint64_t key = cl->get_native();
    auto in = g_pendingInputs.find(key);
    auto hud = g_pendingHud.find(key);
    if (in == g_pendingInputs.end() && hud == g_pendingHud.end()) return;
    if (!g_ready || !Frames()) {
        if (in != g_pendingInputs.end()) g_pendingInputs.erase(in);
        if (hud != g_pendingHud.end()) g_pendingHud.erase(hud);
        return;
    }
    if (in != g_pendingInputs.end()) {
        const PendingInputs p = in->second;
        g_pendingInputs.erase(in);
        GiveInputs(g_frame, p, nullptr);
    }
    if (hud != g_pendingHud.end()) {
        const bool mask = hud->second.mask;
        g_pendingHud.erase(hud);
        GiveHud(g_frame, mask, nullptr);
    }
}

// REFramework builds from before 2025-03-08 (the stable release v1.5.9.1 of 2025-03-05 and older) keep
// render targets for only three back buffers and index them with the swapchain's current one; frame
// generation's swapchain has six, so REFramework's own present hook reads past its array and the game
// ends ("Fatal D3D error (7)"). Fixed in REFramework 63f3b85c / 7e3df90f (2025-03-06/07), in nightly
// builds only. Such a build (link date before 2025-03-08 and its Dear ImGui older than 1.91, read from
// its cimgui export) keeps frame generation off.
bool g_refwOld = false;
char g_refwDesc[96] = "";

void CheckRefwForFrameGen() {
    HMODULE m = GetModuleHandleW(L"dinput8.dll");
    using GetVersionFn = const char* (*)();
    auto getVersion = m ? reinterpret_cast<GetVersionFn>(GetProcAddress(m, "igGetVersion")) : nullptr;
    if (!getVersion) return;  // not REFramework's dinput8.dll
    auto* base = reinterpret_cast<const uint8_t*>(m);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const DWORD stamp = nt->FileHeader.TimeDateStamp;
    const char* imgui = getVersion();
    int major = 0, minor = 0;
    if (imgui) sscanf_s(imgui, "%d.%d", &major, &minor);
    const bool oldImgui = major == 1 && minor < 91;
    const bool oldBuild = stamp != 0 && stamp < 0x67CB8780u;  // 2025-03-08 00:00 UTC
    g_refwOld = oldImgui && oldBuild;
    const time_t t = stamp;
    tm utc = {};
    char date[16] = "?";
    if (stamp && !gmtime_s(&utc, &t)) strftime(date, sizeof(date), "%Y-%m-%d", &utc);
    snprintf(g_refwDesc, sizeof(g_refwDesc), "built %s, Dear ImGui %s", date, imgui ? imgui : "?");
    Log("REFramework: %s%s", g_refwDesc,
        g_refwOld ? ": too old for frame generation (its present hook crashes with it; fixed in nightly builds), "
                    "frame generation stays off"
                  : "");
}

}  // namespace

void RegisterFrameGen() {
    CheckRefwForFrameGen();
    if (!reshade::get_config_value(nullptr, RD_PRODUCT, "FrameGenMode", g_set.mode)) {
        bool old = false;  // 0.3.x: an on/off switch
        reshade::get_config_value(nullptr, RD_PRODUCT, "FrameGeneration", old);
        g_set.mode = old ? k2x : kOff;
    }
    if (g_set.mode < kOff || g_set.mode >= kModeCount) g_set.mode = kOff;
    reshade::get_config_value(nullptr, RD_PRODUCT, "ObjectSeparation", g_set.separation);
    if (!(g_set.separation >= 1 && g_set.separation <= 100)) g_set.separation = 40;
    reshade::get_config_value(nullptr, RD_PRODUCT, "FrameGenTech", g_set.tech);
    if (g_set.tech < 0 || g_set.tech >= kTechCount) g_set.tech = kTechDlss;
    reshade::get_config_value(nullptr, RD_PRODUCT, "FsrHudMode", g_set.fsrHud);
    if (g_set.fsrHud < 0 || g_set.fsrHud >= fsrfg::kHudModeCount) g_set.fsrHud = fsrfg::kHudComposite;
    reshade::get_config_value(nullptr, RD_PRODUCT, "ReflexMode", g_set.reflex);
    reshade::get_config_value(nullptr, RD_PRODUCT, "ReflexAtInput", g_set.reflexAtInput);
    if (g_set.reflex < 0 || g_set.reflex > 1) g_set.reflex = 0;
    g_activeTech = g_set.tech;  // until the next launch
    g_set.enabled = g_set.mode != kOff && kTsrMapped && !g_refwOld;  // needs the upscaler, which needs TSR mapped
    if (g_set.enabled) Log("frame generation: %s, %s", kTechNames[g_activeTech], kModeNames[EffectiveMode(g_set.mode)]);
    reshade::register_event<reshade::addon_event::init_device>(&OnInitDevice);
    reshade::register_event<reshade::addon_event::destroy_device>(&OnDestroyDevice);
    reshade::register_event<reshade::addon_event::init_swapchain>(&OnInitSwapchain);
    reshade::register_event<reshade::addon_event::destroy_swapchain>(&OnDestroySwapchain);
    if (kHudFromBackBufferCopy) reshade::register_event<reshade::addon_event::copy_resource>(&OnCopyResource);
    reshade::register_event<reshade::addon_event::execute_command_list>(&OnExecute);
    reshade::register_event<reshade::addon_event::init_command_list>(&OnInitList);
    reshade::register_event<reshade::addon_event::destroy_resource>(&OnDestroyResource);
    reshade::register_event<reshade::addon_event::destroy_command_list>(&OnDestroyList);
    reshade::register_event<reshade::addon_event::reset_command_list>(&OnResetList);
    if (kHudFromBackBufferCopy)
        reshade::register_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(&OnBindRenderTargets);
}

void UnregisterFrameGen() {
    reshade::unregister_event<reshade::addon_event::init_device>(&OnInitDevice);
    reshade::unregister_event<reshade::addon_event::destroy_device>(&OnDestroyDevice);
    reshade::unregister_event<reshade::addon_event::init_swapchain>(&OnInitSwapchain);
    reshade::unregister_event<reshade::addon_event::destroy_swapchain>(&OnDestroySwapchain);
    reshade::unregister_event<reshade::addon_event::copy_resource>(&OnCopyResource);
    reshade::unregister_event<reshade::addon_event::execute_command_list>(&OnExecute);
    reshade::unregister_event<reshade::addon_event::init_command_list>(&OnInitList);
    reshade::unregister_event<reshade::addon_event::destroy_resource>(&OnDestroyResource);
    reshade::unregister_event<reshade::addon_event::destroy_command_list>(&OnDestroyList);
    reshade::unregister_event<reshade::addon_event::reset_command_list>(&OnResetList);
    reshade::unregister_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(&OnBindRenderTargets);
    Unpatch();  // this add-on's code is about to go away
    RemoveInputProbe();
}

void DrawFrameGenSettings() {
    ImGui::SeparatorText("Frame generation");
    // One list for both technologies (two dropdowns let the technology be missed): Off, DLSS 2x / 3x /
    // 4x / Dynamic (FrameGenTech 0, FrameGenMode 1-4), FSR 2x (FrameGenTech 1, FrameGenMode 1).
    static const char* const kChoices[] = {"Off", "DLSS 2x", "DLSS 3x", "DLSS 4x", "DLSS Dynamic", "FSR 2x"};
    int choice = g_set.mode == kOff ? 0 : g_set.tech == kTechFsr ? 5 : g_set.mode;
    if (g_refwOld) choice = 0;
    ImGui::BeginDisabled(!kTsrMapped || g_refwOld);
    ImGui::SetNextItemWidth(ControlWidth());
    const bool picked = ImGui::Combo("Frame generation##framegen", &choice, kChoices, 6);
    ImGui::EndDisabled();
    if (g_refwOld) {
        ImGui::TextColored(kWarn, "Frame generation needs a newer REFramework.");
        ImGui::TextColored(kWarn, "The one installed (%s) is the stable release v1.5.9.1", g_refwDesc);
        ImGui::TextColored(kWarn, "or older: with frame generation it crashes the game.");
        ImGui::TextColored(kWarn, "Install the REFramework that comes with " RD_PRODUCT " (dinput8.dll)");
        ImGui::TextColored(kWarn, "or a current nightly build, then restart the game.");
    }
    if (picked) {
        if (choice == 5) g_set.tech = kTechFsr, g_set.mode = k2x;
        else if (choice > 0) g_set.tech = kTechDlss, g_set.mode = choice;
        else g_set.mode = kOff;
        g_set.enabled = g_set.mode != kOff;
        reshade::set_config_value(nullptr, RD_PRODUCT, "FrameGenMode", g_set.mode);
        reshade::set_config_value(nullptr, RD_PRODUCT, "FrameGenTech", g_set.tech);
        Log("settings: frame generation %s", kChoices[choice]);
    }
    Help("DLSS: NVIDIA's frame generation, RTX 40 and 50 series. 2x, 3x and 4x add 1, 2 or 3 generated frames per "
         "rendered frame (3x and 4x need an RTX 50); Dynamic picks the multiplier to reach the display's refresh "
         "rate. Uses NVIDIA Reflex for low latency.\n\nFSR: AMD's frame generation, any DirectX 12 graphics card "
         "(FSR 4 on Radeon RX 9000 under Windows 11, FSR 3.1 elsewhere). 2x; no Reflex, so a little more "
         "latency.\n\nNeeds the game's FSR 2 on (with or without the add-on's DLSS/FSR upscaling) and runs in game "
         "only (not in menus). "
         "Switching it on, or between DLSS and FSR, takes a game restart; DLSS's multipliers switch right away.");

    ImGui::BeginDisabled(!g_set.enabled || g_set.tech != kTechDlss);
    ImGui::SetNextItemWidth(ControlWidth());
    if (ImGui::Combo("NVIDIA Reflex", &g_set.reflex, kReflexNames, 2)) {
        reshade::set_config_value(nullptr, RD_PRODUCT, "ReflexMode", g_set.reflex);
        Log("settings: Reflex %s", kReflexNames[g_set.reflex]);
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        if (g_ready && !Fsr()) ApplyReflex();
    }
    ImGui::EndDisabled();
    Help("NVIDIA Reflex, with DLSS frame generation (which needs it on): it keeps the CPU from running ahead of the "
         "GPU, for lower latency.\n\nOn + Boost: also keeps the GPU's clocks up, which can lower latency a little "
         "more when the CPU is the limit, at some extra power. Switches right away.");

    if (std::unique_lock<std::recursive_mutex> lock(g_mutex, std::try_to_lock); lock.owns_lock()) {  // never waits (FrameGenHeadline)
        if (g_set.enabled && !g_ready && !g_initTried && !g_factoryHooked)
            ImGui::TextColored(kWarn, "Restart the game to start frame generation.");
        else if (g_set.enabled && g_set.tech != g_activeTech)
            ImGui::TextColored(kWarn, "Restart the game to switch to %s frame generation.", g_set.tech == kTechFsr ? "FSR" : "DLSS");
        if (!Fsr() && g_capsKnown && EffectiveMode(g_set.mode) != g_set.mode)
            ImGui::TextColored(kWarn, "%s isn't supported here, so %s.", kModeNames[g_set.mode],
                               kModeNames[EffectiveMode(g_set.mode)]);
    }
}

void DrawFrameGenAdvanced() {
    ImGui::SeparatorText("Frame generation");
    ImGui::SetNextItemWidth(ControlWidth());
    if (ImGui::Combo("FSR: HUD protection", &g_set.fsrHud, kFsrHudNames, fsrfg::kHudModeCount)) {
        reshade::set_config_value(nullptr, RD_PRODUCT, "FsrHudMode", g_set.fsrHud);
        Log("settings: FSR HUD protection %s", kFsrHudNames[g_set.fsrHud]);
    }
    Help("How FSR frame generation keeps the HUD and subtitles from warping: it compares the screen with the same "
         "picture drawn without the HUD (the add-on repeats the game's last pass for it).\n\nOn: recommended.\n"
         "Off: the HUD is generated like the rest of the picture and may wobble.\n\nSwitches right away. (DLSS "
         "frame generation always gets the picture without the HUD.)");
    float sep = g_set.separation;
    ImGui::SetNextItemWidth(ControlWidth());
    if (ImGui::SliderFloat("DLSS: object separation", &sep, 1, 40, "%.0f")) g_set.separation = sep;
    if (ImGui::IsItemDeactivatedAfterEdit()) {
        reshade::set_config_value(nullptr, RD_PRODUCT, "ObjectSeparation", g_set.separation);
        Log("settings: object separation %.0f", g_set.separation);
    }
    Help("How far apart in depth two things must be for DLSS frame generation to move them separately (NVIDIA's "
         "default 40). Lower it if people moving in front of walls ghost.");
    if (ImGui::Checkbox("Reflex: wait before the game reads input", &g_set.reflexAtInput)) {
        reshade::set_config_value(nullptr, RD_PRODUCT, "ReflexAtInput", g_set.reflexAtInput);
        Log("settings: Reflex wait before input %s", g_set.reflexAtInput ? "on" : "off");
    }
    Help("With DLSS frame generation (on by default): Reflex's wait happens on the game's own thread right before it "
         "reads input (keyboard and mouse, controllers), through REFramework (VillageDLSS is its plugin), instead of on "
         "the render thread after the game has already read the frame's input. In testing (Resident Evil 4) it cut the time from input to "
         "the finished frame by about 14 ms. Off: the wait on the render thread, as in earlier versions. Switches right away.");
}

std::string FrameGenHeadlineLocked(bool* warn);  // below

// The overlay never waits for g_mutex: REFramework draws it holding its own lock, and the present
// path holds g_mutex while FSR frame generation waits for its presenter thread, whose present goes
// through REFramework's hook and waits for that lock (deadlock: RE4, Radeon, FSR frame generation,
// frozen in cutscenes). While g_mutex is busy the last headline is shown.
std::string FrameGenHeadline(bool* warn) {
    static std::string lastText = "Frame generation";
    static bool lastWarn = false;
    std::unique_lock<std::recursive_mutex> lock(g_mutex, std::try_to_lock);
    if (!lock.owns_lock()) return (*warn = lastWarn), lastText;
    lastText = FrameGenHeadlineLocked(warn);
    lastWarn = *warn;
    return lastText;
}

std::string FrameGenHeadlineLocked(bool* warn) {
    *warn = false;
    if (g_refwOld && g_set.mode != kOff)
        return (*warn = true), "Frame generation: off, REFramework too old for it (see Settings)";
    if (!g_set.enabled) return "Frame generation: off";
    if (!g_ready) {
        *warn = true;
        return g_initTried || g_factoryHooked ? "Frame generation: " + g_status
                                              : std::string("Frame generation: restart the game to start it");
    }
    if (!g_upgraded) return (*warn = true), "Frame generation not running: the game's swapchain wasn't handed over";
    if (!g_fgOn) return "Frame generation: paused (menu, loading, or FSR 2 off in the game)";
    if (Fsr()) return "Frame generation: " + fsrfg::Version() + " 2x";
    char buf[128];
    snprintf(buf, sizeof(buf), "Frame generation: DLSS %s (%u frames shown per rendered frame)",
             g_appliedMode >= 0 && g_appliedMode < kModeCount ? kModeNames[g_appliedMode] : "on",
             g_state.numFramesActuallyPresented);
    return buf;
}

void DrawFrameGenStatus() {
    ImGui::SeparatorText("Frame generation");
    std::unique_lock<std::recursive_mutex> lock(g_mutex, std::try_to_lock);  // never waits (FrameGenHeadline)
    if (!lock.owns_lock()) {
        ImGui::TextDisabled("(busy presenting)");
        return;
    }
    if (!g_ready) {
        ImGui::TextDisabled("%s: %s", Fsr() ? "FSR" : "Streamline", g_status.c_str());
        return;
    }
    if (Fsr()) {
        ImGui::TextDisabled("%s: %s, %s", fsrfg::Version().c_str(), fsrfg::Status().c_str(), g_fgOn ? "2x" : "paused");
        ImGui::TextDisabled("Game frames %llu: with depth and motion %llu, with the picture before the HUD %llu",
                            static_cast<unsigned long long>(g_presents.load()), static_cast<unsigned long long>(g_tagged.load()),
                            static_cast<unsigned long long>(g_hudlessCount.load()));
        return;
    }
    const unsigned st = static_cast<unsigned>(g_state.status);
    ImGui::TextDisabled("Streamline 2.14: %s; up to %u generated frames, Dynamic %s", g_fgOn ? kModeNames[g_appliedMode] : "paused",
                        g_maxFrames, g_dynamicSupported ? "supported" : "not supported");
    if (st)
        ImGui::TextColored(kWarn, "DLSS-G status 0x%x%s%s%s%s%s", st, (st & 1) ? " resolution too low" : "",
                           (st & 2) ? " Reflex not detected" : "", (st & 4) ? " HDR format not supported" : "",
                           (st & 8) ? " constants invalid" : "", (st & 16) ? " back buffer index not queried" : "");
    ImGui::TextDisabled("Game frames %llu: with depth and motion %llu, with the picture before the HUD %llu",
                        static_cast<unsigned long long>(g_presents.load()), static_cast<unsigned long long>(g_tagged.load()),
                        static_cast<unsigned long long>(g_hudlessCount.load()));
}


// Called by VillageDLSS_Reflex.dll (REFramework plugin) on the game thread around the engine's input
// update: the game's frame starts, and its input has been read.
extern "C" __declspec(dllexport) void VillageDLSS_GameFrameStart() {
    g_refFrameAt = Now();
    if (!g_refLogged) {
        g_refLogged = true;
        Log("Reflex at input: frame start from REFramework's input update, thread %lu",
            static_cast<unsigned long>(GetCurrentThreadId()));
    }
    g_refToken = GameFrameStart();
}

extern "C" __declspec(dllexport) void VillageDLSS_GameInputRead() {
    if (sl::FrameToken* token = g_refToken.exchange(nullptr)) g_sl.pclSetMarker(sl::PCLMarker::eControllerInputSample, *token);
}

}  // namespace rd
