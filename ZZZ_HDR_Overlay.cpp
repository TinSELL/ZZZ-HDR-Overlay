// ZZZ_HDR_Overlay.cpp (v2.2 - Dedicated Render Thread + Thread-Safe WGC 4-Buf + Hold-Prev + Zero-Stutter)
// Zero DLL injection, zero OpenProcess, zero runtime GPU->CPU stalls,
// true OS-level mouse/cursor pass-through (WS_EX_LAYERED | WS_EX_TRANSPARENT).

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <timeapi.h>
#include <d3d11.h>
#include <d3d10.h>
#include <dxgi1_6.h>
#include <dcomp.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#include <share.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dcomp.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "windowsapp.lib")

using Microsoft::WRL::ComPtr;
namespace wgc   = winrt::Windows::Graphics::Capture;
namespace wgd   = winrt::Windows::Graphics::DirectX;
namespace wgd11 = winrt::Windows::Graphics::DirectX::Direct3D11;

static FILE* g_logFile = nullptr;
static std::mutex g_logMtx;

static void LogMsg(const char* fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    std::lock_guard<std::mutex> lk(g_logMtx);
    fputs(buf, stdout);
    fflush(stdout);
    if (g_logFile)
    {
        SYSTEMTIME st{};
        GetLocalTime(&st);
        fprintf(g_logFile, "[%02u:%02u:%02u.%03u] %s", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, buf);
        fflush(g_logFile);
    }
}

static float HalfToFloat(uint16_t h)
{
    uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
    float v = 0.0f;
    if (e == 0) v = ldexpf((float)m, -24);
    else if (e < 31) v = ldexpf((float)(m | 1024), (int)e - 25);
    return s ? -v : v;
}

static double QpcMs(LARGE_INTEGER t0, LARGE_INTEGER t1, LARGE_INTEGER freq)
{
    return (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)freq.QuadPart;
}

// -----------------------------------------------------------------------------
// HLSL Shaders: Fullscreen Triangle VS + Perceptual Inverse Tone Mapping PS
// -----------------------------------------------------------------------------
static const char* g_hlslSource = R"HLSL(
cbuffer Params : register(b0)
{
    float sdrWhiteScale;     // e.g. 160 / 80 = 2.0
    float paperWhiteNits;    // e.g. 300 nits
    float peakNits;          // e.g. 600 nits
    float rolloffP;          // e.g. 2.70

    float gammaVal;          // e.g. 2.20
    float satScale;          // e.g. 1.20
    float debandStrength;    // e.g. 0.00
    float modeFlags;         // bit0=inputIsLinearScRGB, bit1=splitCompare, bit2=selfTestRed

    float2 invResolution;    // (1/W, 1/H)
    float colorBoostWeight;  // e.g. 0.00
    float shadowLift;        // e.g. 0.0
};

Texture2D<float4> g_srcTex : register(t0);
SamplerState g_pointSamp : register(s0);

struct VSOut
{
    float4 pos : SV_POSITION;
    float2 uv  : TEXCOORD0;
};

VSOut VSMain(uint id : SV_VertexID)
{
    VSOut o;
    o.uv  = float2((id << 1) & 2, id & 2);
    o.pos = float4(o.uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return o;
}

float3 LinearToSRGB(float3 c)
{
    c = max(c, 0.0);
    float3 lo = c * 12.92;
    float3 hi = 1.055 * pow(max(c, 1e-6), 1.0 / 2.4) - 0.055;
    return lerp(lo, hi, step(0.0031308, c));
}

float3 SampleEncodedSDR(float2 uv, bool isScRGB)
{
    float3 raw = g_srcTex.SampleLevel(g_pointSamp, uv, 0).rgb;
    if (isScRGB)
    {
        float3 sdrLin = saturate(raw / max(sdrWhiteScale, 0.25));
        return LinearToSRGB(sdrLin);
    }
    return saturate(raw);
}

float4 PSMain(VSOut inp) : SV_TARGET
{
    uint flags = (uint)(modeFlags + 0.5);
    bool isScRGB  = (flags & 1u) != 0;
    bool splitCmp = (flags & 2u) != 0;
    bool selfTest = (flags & 4u) != 0;

    if (selfTest)
    {
        if (inp.uv.x < 0.15 && inp.uv.y < 0.15)
            return float4(10.0, 0.0, 0.0, 1.0);
    }

    float3 rawCenter = g_srcTex.SampleLevel(g_pointSamp, inp.uv, 0).rgb;
    rawCenter = isfinite(rawCenter) ? max(rawCenter, 0.0) : float3(0.0, 0.0, 0.0);

    if (splitCmp)
    {
        if (abs(inp.uv.x - 0.5) < invResolution.x * 1.5)
            return float4(4.0, 4.0, 4.0, 1.0);
        if (inp.uv.x < 0.5)
        {
            if (isScRGB)
                return float4(rawCenter, 1.0);
            float3 origLin = pow(max(saturate(rawCenter), 1e-6), 2.2) * sdrWhiteScale;
            return float4(origLin, 1.0);
        }
    }

    float3 V = isScRGB ? LinearToSRGB(saturate(rawCenter / max(sdrWhiteScale, 0.25)))
                       : saturate(rawCenter);

    [branch]
    if (debandStrength > 0.001)
    {
        float2 o1 = float2( invResolution.x * 1.5,  invResolution.y * 0.5);
        float2 o2 = float2(-invResolution.x * 1.5, -invResolution.y * 0.5);
        float2 o3 = float2(-invResolution.x * 0.5,  invResolution.y * 1.5);
        float2 o4 = float2( invResolution.x * 0.5, -invResolution.y * 1.5);
        float3 n1 = SampleEncodedSDR(inp.uv + o1, isScRGB);
        float3 n2 = SampleEncodedSDR(inp.uv + o2, isScRGB);
        float3 n3 = SampleEncodedSDR(inp.uv + o3, isScRGB);
        float3 n4 = SampleEncodedSDR(inp.uv + o4, isScRGB);
        float3 avg = 0.25 * (n1 + n2 + n3 + n4);
        float diff = max(max(abs(V.r - avg.r), abs(V.g - avg.g)), abs(V.b - avg.b));
        float thresh = 0.011;
        float w = saturate(1.0 - diff / thresh) * debandStrength;
        V = lerp(V, avg, w * 0.65);
    }

    float3 lin22  = pow(max(V, 1e-6), gammaVal) * step(1e-5, V);
    float3 linLow = pow(max(V, 1e-6), max(gammaVal - 0.55, 1.35)) * step(1e-5, V);
    float3 shMask = 1.0 - smoothstep(0.08, 0.48, V);
    float3 lin    = lerp(lin22, linLow, saturate(shadowLift) * shMask);

    const float3 lumaW = float3(0.2126, 0.7152, 0.0722);
    float Y = dot(lin, lumaW);
    float maxC = max(lin.r, max(lin.g, lin.b));
    float drive = lerp(Y, maxC, colorBoostWeight);

    float R = max(1.0, peakNits / max(paperWhiteNits, 40.0));
    float expansion = 1.0 + (R - 1.0) * pow(max(saturate(drive), 1e-6), rolloffP);
    float3 hdrNits = lin * (paperWhiteNits * expansion);

    float hdrY = dot(hdrNits, lumaW);
    float peakRatio = saturate(hdrY / max(peakNits, 100.0));
    float hlDesat = 1.0 - 0.22 * pow(max(saturate((peakRatio - 0.65) / 0.35), 1e-6), 1.6);
    float effSat = satScale * hlDesat;
    hdrNits = max(lerp(float3(hdrY, hdrY, hdrY), hdrNits, effSat), 0.0);

    float maxOut = max(hdrNits.r, max(hdrNits.g, hdrNits.b));
    float softStart = peakNits * 0.88;
    if (maxOut > softStart)
    {
        float excess = maxOut - softStart;
        float range = max(peakNits - softStart, 1.0);
        float compressed = softStart + range * (excess / (excess + range));
        hdrNits *= (compressed / maxOut);
    }

    return float4(hdrNits / 80.0, 1.0);
}
)HLSL";

struct ShaderParams
{
    float sdrWhiteScale;
    float paperWhiteNits;
    float peakNits;
    float rolloffP;

    float gammaVal;
    float satScale;
    float debandStrength;
    float modeFlags;

    float invResX;
    float invResY;
    float colorBoostWeight;
    float shadowLift;
};

struct Preset
{
    const char* name;
    float paperWhiteNits;
    float peakNits;
    float rolloffP;
    float gammaVal;
    float satScale;
    float debandStrength;
    float colorBoostWeight;
    float shadowLift;
};

static const Preset g_presets[] = {
    // 0: Balanced Anime HDR Default (500 nits peak, 300 nits paper white, clean highlight control, black-preserving shadow lift)
    { "均衡二次元默认",       300.0f,  500.0f, 3.80f, 2.20f, 1.20f, 0.00f, 0.00f, 0.40f },
    // 1: High-Contrast Cinematic HDR
    { "高对比影院风格",       200.0f, 1100.0f, 2.25f, 2.26f, 1.10f, 0.50f, 0.45f, 0.25f },
    // 2: Natural Eye-Care
    { "自然均衡 (护眼)",      220.0f,  950.0f, 2.50f, 2.20f, 1.05f, 0.45f, 0.40f, 0.35f },
    // 3: Vivid MiniLED
    { "鲜艳高亮 (MiniLED)",   250.0f, 1100.0f, 1.95f, 2.20f, 1.18f, 0.45f, 0.50f, 0.30f },
};

enum HotkeyId
{
    HK_TOGGLE_HDR   = 1,
    HK_NEXT_PRESET  = 2,
    HK_PEAK_UP      = 3,
    HK_PEAK_DOWN    = 4,
    HK_PAPER_UP     = 5,
    HK_PAPER_DOWN   = 6,
    HK_SAT_UP       = 7,
    HK_SAT_DOWN     = 8,
    HK_SPLIT_CMP    = 9,
    HK_QUIT         = 10,
    HK_GAMMA_DOWN   = 11, // Ctrl+Alt+1
    HK_GAMMA_UP     = 12, // Ctrl+Alt+2
    HK_ROLL_DOWN    = 13, // Ctrl+Alt+3
    HK_ROLL_UP      = 14, // Ctrl+Alt+4
    HK_DEBAND_DOWN  = 15, // Ctrl+Alt+5
    HK_DEBAND_UP    = 16, // Ctrl+Alt+6
    HK_CBOOST_DOWN  = 17, // Ctrl+Alt+7
    HK_CBOOST_UP    = 18, // Ctrl+Alt+8
    HK_RESET_PRESET = 19, // Ctrl+Alt+R
    HK_TOGGLE_VSYNC = 20, // Ctrl+Alt+V
    HK_TOGGLE_STATS = 21, // Ctrl+Alt+F
    HK_SHADOW_DOWN  = 22, // Ctrl+Alt+9
    HK_SHADOW_UP    = 23, // Ctrl+Alt+0
};

struct AppState
{
    bool hdrEnabled   = true;
    bool splitCompare = false;
    bool showStats    = false;
    UINT syncInterval = 0; // 0 = non-blocking DirectComposition FLIP_DISCARD (tear-free, zero vblank stall)
    int  presetIdx    = 0;

    float paperWhiteNits   = 300.0f;
    float peakNits         = 500.0f;
    float rolloffP         = 3.80f;
    float gammaVal         = 2.20f;
    float satScale         = 1.20f;
    float debandStrength   = 0.00f;
    float colorBoostWeight = 0.00f;
    float shadowLift       = 0.40f;

    float panelMaxNits     = 1000.0f;
    float sdrWhiteNits     = 160.0f;

    void LoadPreset(int idx)
    {
        presetIdx = (idx % 4 + 4) % 4;
        const auto& p = g_presets[presetIdx];
        paperWhiteNits   = p.paperWhiteNits;
        peakNits         = std::min(p.peakNits, std::max(panelMaxNits, 400.0f));
        rolloffP         = p.rolloffP;
        gammaVal         = p.gammaVal;
        satScale         = p.satScale;
        debandStrength   = p.debandStrength;
        colorBoostWeight = p.colorBoostWeight;
        shadowLift       = p.shadowLift;
    }
};

static std::mutex       g_stateMtx;
static AppState         g_state;
static std::atomic<bool> g_running{ true };
static std::atomic<bool> g_paramsDirty{ true };
static std::atomic<bool> g_displayChanged{ false };
static std::atomic<HWND> g_targetHwnd{ nullptr }; // set by UI thread, consumed by Render thread
static std::atomic<bool> g_wantOverlay{ false };
static std::wstring      g_configPath;
static HWND              g_overlayHwnd = nullptr;
static HANDLE            g_wakeRenderEvent = nullptr;

static const UINT WM_APP_SHOW_OVERLAY = WM_APP + 1;
static const UINT WM_APP_HIDE_OVERLAY = WM_APP + 2;

static void SaveConfigLocked(const AppState& s)
{
    if (g_configPath.empty()) return;
    FILE* f = _wfsopen(g_configPath.c_str(), L"w", _SH_DENYNO);
    if (!f) return;
    fprintf(f, "preset=%d\npeak_nits=%.1f\npaper_white=%.1f\nrolloff_p=%.3f\ngamma=%.3f\nsaturation=%.3f\ndeband=%.3f\ncolor_boost=%.3f\nshadow_lift=%.3f\nsync=%u\n",
        s.presetIdx, s.peakNits, s.paperWhiteNits, s.rolloffP, s.gammaVal, s.satScale, s.debandStrength, s.colorBoostWeight, s.shadowLift, s.syncInterval);
    fclose(f);
}

static void LoadConfigLocked(AppState& s)
{
    if (g_configPath.empty()) return;
    FILE* f = _wfsopen(g_configPath.c_str(), L"r", _SH_DENYNO);
    if (!f) return;
    char line[128];
    while (fgets(line, sizeof(line), f))
    {
        int iv = 0; float fv = 0.0f; unsigned uv = 0;
        if (sscanf_s(line, "preset=%d", &iv) == 1) s.presetIdx = std::clamp(iv, 0, 3);
        else if (sscanf_s(line, "peak_nits=%f", &fv) == 1) s.peakNits = std::clamp(fv, 250.0f, 1500.0f);
        else if (sscanf_s(line, "paper_white=%f", &fv) == 1) s.paperWhiteNits = std::clamp(fv, 80.0f, 400.0f);
        else if (sscanf_s(line, "rolloff_p=%f", &fv) == 1) s.rolloffP = std::clamp(fv, 1.0f, 4.0f);
        else if (sscanf_s(line, "gamma=%f", &fv) == 1) s.gammaVal = std::clamp(fv, 1.8f, 2.6f);
        else if (sscanf_s(line, "saturation=%f", &fv) == 1) s.satScale = std::clamp(fv, 0.5f, 1.5f);
        else if (sscanf_s(line, "deband=%f", &fv) == 1) s.debandStrength = std::clamp(fv, 0.0f, 1.0f);
        else if (sscanf_s(line, "color_boost=%f", &fv) == 1) s.colorBoostWeight = std::clamp(fv, 0.0f, 1.0f);
        else if (sscanf_s(line, "shadow_lift=%f", &fv) == 1) s.shadowLift = std::clamp(fv, 0.0f, 1.0f);
        else if (sscanf_s(line, "sync=%u", &uv) == 1) s.syncInterval = (uv == 0 ? 0u : 1u);
    }
    fclose(f);
}

static void PrintStatusCopy(const AppState& s)
{
    LogMsg("[状态] HDR=%s | 分屏=%s | 同步=%u | 预设=%d:%s | 峰值=%.0f | 纸白=%.0f | Gamma=%.2f | 饱和=%.0f%% | 滚降=%.2f | 去色带=%.2f | 彩光=%.2f | 暗字提亮=%.2f\n",
        s.hdrEnabled ? "开" : "关",
        s.splitCompare ? "开" : "关",
        s.syncInterval,
        s.presetIdx + 1, g_presets[s.presetIdx].name,
        s.peakNits, s.paperWhiteNits, s.gammaVal, s.satScale * 100.0f, s.rolloffP, s.debandStrength, s.colorBoostWeight, s.shadowLift);
}

static BOOL WINAPI ConsoleCtrlHandler(DWORD ctrlType)
{
    if (ctrlType == CTRL_C_EVENT || ctrlType == CTRL_CLOSE_EVENT || ctrlType == CTRL_BREAK_EVENT)
    {
        g_running = false;
        if (g_wakeRenderEvent) SetEvent(g_wakeRenderEvent);
        if (g_overlayHwnd) PostMessageW(g_overlayHwnd, WM_CLOSE, 0, 0);
        return TRUE;
    }
    return FALSE;
}

static float QueryPrimarySdrWhiteNits(float fallback = 160.0f)
{
    UINT32 numPaths = 0, numModes = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &numPaths, &numModes) != ERROR_SUCCESS)
        return fallback;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(numPaths);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(numModes);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &numPaths, paths.data(), &numModes, modes.data(), nullptr) != ERROR_SUCCESS)
        return fallback;

    for (UINT32 i = 0; i < numPaths; ++i)
    {
        UINT32 srcIdx = paths[i].sourceInfo.modeInfoIdx;
        if (srcIdx < numModes && modes[srcIdx].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
        {
            auto pos = modes[srcIdx].sourceMode.position;
            if (pos.x == 0 && pos.y == 0)
            {
                DISPLAYCONFIG_SDR_WHITE_LEVEL sdr{};
                sdr.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
                sdr.header.size = sizeof(sdr);
                sdr.header.adapterId = paths[i].targetInfo.adapterId;
                sdr.header.id = paths[i].targetInfo.id;
                if (DisplayConfigGetDeviceInfo(&sdr.header) == ERROR_SUCCESS && sdr.SDRWhiteLevel > 0)
                    return (float)sdr.SDRWhiteLevel * 80.0f / 1000.0f;
            }
        }
    }
    return fallback;
}

static bool IsZzzWindowMatch(HWND h, RECT primaryRect)
{
    if (!h || !IsWindowVisible(h)) return false;
    wchar_t title[256] = {};
    if (GetWindowTextW(h, title, 255) <= 0) return false;
    std::wstring t(title);
    bool nameMatch = (t == L"绝区零") ||
                     (t == L"絕區零") ||
                     (t == L"ゼンレスゾーンゼロ") ||
                     (t.find(L"ZenlessZoneZero") != std::wstring::npos) ||
                     (t == L"Zenless Zone Zero");
    if (!nameMatch) return false;

    RECT r{};
    if (!GetWindowRect(h, &r)) return false;
    int pw = primaryRect.right - primaryRect.left;
    int ph = primaryRect.bottom - primaryRect.top;
    int ww = r.right - r.left;
    int wh = r.bottom - r.top;
    bool onPrimary = (r.left >= primaryRect.left - 16 && r.top >= primaryRect.top - 16 &&
                      r.right <= primaryRect.right + 16 && r.bottom <= primaryRect.bottom + 16);
    bool fullSize  = (ww >= pw - 20 && wh >= ph - 20);
    return onPrimary && fullSize;
}

static HWND FindZzzWindowOnPrimary(RECT primaryRect)
{
    struct Ctx { RECT pr; HWND found; } c{ primaryRect, nullptr };
    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        auto* ctx = (Ctx*)lp;
        if (IsZzzWindowMatch(h, ctx->pr)) { ctx->found = h; return FALSE; }
        return TRUE;
    }, (LPARAM)&c);
    return c.found;
}

static float SampleTextureMax5(ID3D11DeviceContext* ctx, ID3D11Texture2D* src, ID3D11Texture2D* stag1x1, int w, int h, DXGI_FORMAT fmt)
{
    if (!src || !stag1x1) return -1.0f;
    int pts[5][2] = { {w/2, h/2}, {w/4, h/4}, {3*w/4, h/4}, {w/4, 3*h/4}, {3*w/4, 3*h/4} };
    float maxV = 0.0f;
    for (auto& pt : pts)
    {
        D3D11_BOX box{ (UINT)pt[0], (UINT)pt[1], 0, (UINT)(pt[0] + 1), (UINT)(pt[1] + 1), 1 };
        ctx->CopySubresourceRegion(stag1x1, 0, 0, 0, 0, src, 0, &box);
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(ctx->Map(stag1x1, 0, D3D11_MAP_READ, 0, &m)))
        {
            if (fmt == DXGI_FORMAT_R16G16B16A16_FLOAT)
            {
                const uint16_t* p = (const uint16_t*)m.pData;
                maxV = std::max({ maxV, HalfToFloat(p[0]), HalfToFloat(p[1]), HalfToFloat(p[2]) });
            }
            else
            {
                const uint8_t* p = (const uint8_t*)m.pData;
                maxV = std::max({ maxV, p[0] / 255.0f, p[1] / 255.0f, p[2] / 255.0f });
            }
            ctx->Unmap(stag1x1, 0);
        }
    }
    return maxV;
}

static RECT g_primaryRect{};
static ComPtr<IDCompositionDevice> g_dcompDev;
static bool g_uiOverlayShown = false;

static LRESULT CALLBACK OverlayWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
    case WM_NCHITTEST:
        return HTTRANSPARENT;
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_SETCURSOR:
        return FALSE;
    case WM_DISPLAYCHANGE:
        g_displayChanged = true;
        return 0;
    case WM_APP_SHOW_OVERLAY:
        if (!g_uiOverlayShown)
        {
            ShowWindow(hwnd, SW_SHOWNOACTIVATE);
            SetWindowPos(hwnd, HWND_TOPMOST,
                g_primaryRect.left, g_primaryRect.top,
                g_primaryRect.right - g_primaryRect.left,
                g_primaryRect.bottom - g_primaryRect.top,
                SWP_NOACTIVATE | SWP_SHOWWINDOW);
            if (g_dcompDev) g_dcompDev->Commit();
            g_uiOverlayShown = true;
            LogMsg("[覆盖层] 已激活 (独立渲染线程 + 零卡顿模式)\n");
        }
        return 0;
    case WM_APP_HIDE_OVERLAY:
        if (g_uiOverlayShown)
        {
            ShowWindow(hwnd, SW_HIDE);
            g_uiOverlayShown = false;
            LogMsg("[覆盖层] 已隐藏\n");
        }
        return 0;
    case WM_TIMER:
        if (wp == 1)
        {
            bool hdrOn = false;
            { std::lock_guard<std::mutex> lk(g_stateMtx); hdrOn = g_state.hdrEnabled; }
            HWND fg = GetForegroundWindow();
            bool active = hdrOn && IsZzzWindowMatch(fg, g_primaryRect);
            HWND prevTarget = g_targetHwnd.load();
            if (active)
            {
                if (!g_wantOverlay.load() || prevTarget != fg)
                {
                    if (g_displayChanged.exchange(false))
                    {
                        float sdr = QueryPrimarySdrWhiteNits(160.0f);
                        std::lock_guard<std::mutex> lk(g_stateMtx);
                        g_state.sdrWhiteNits = sdr;
                        g_paramsDirty = true;
                    }
                    g_targetHwnd.store(fg);
                    g_wantOverlay.store(true);
                    if (g_wakeRenderEvent) SetEvent(g_wakeRenderEvent);
                }
            }
            else
            {
                if (g_wantOverlay.load())
                {
                    g_wantOverlay.store(false);
                    g_targetHwnd.store(nullptr);
                    if (g_wakeRenderEvent) SetEvent(g_wakeRenderEvent);
                    if (g_uiOverlayShown)
                    {
                        ShowWindow(hwnd, SW_HIDE);
                        g_uiOverlayShown = false;
                        LogMsg("[覆盖层] 已隐藏 (切回桌面/暂停)\n");
                    }
                }
            }
        }
        return 0;
    case WM_HOTKEY:
    {
        AppState snap;
        bool shouldSave = false;
        {
            std::lock_guard<std::mutex> lk(g_stateMtx);
            switch (wp)
            {
            case HK_TOGGLE_HDR:   g_state.hdrEnabled = !g_state.hdrEnabled; break;
            case HK_NEXT_PRESET:  g_state.LoadPreset(g_state.presetIdx + 1); shouldSave = true; break;
            case HK_PEAK_UP:      g_state.peakNits = std::min(1400.0f, g_state.peakNits + 100.0f); shouldSave = true; break;
            case HK_PEAK_DOWN:    g_state.peakNits = std::max(300.0f, g_state.peakNits - 100.0f); shouldSave = true; break;
            case HK_PAPER_UP:     g_state.paperWhiteNits = std::min(380.0f, g_state.paperWhiteNits + 20.0f); shouldSave = true; break;
            case HK_PAPER_DOWN:   g_state.paperWhiteNits = std::max(100.0f, g_state.paperWhiteNits - 20.0f); shouldSave = true; break;
            case HK_SAT_UP:       g_state.satScale = std::min(1.45f, g_state.satScale + 0.05f); shouldSave = true; break;
            case HK_SAT_DOWN:     g_state.satScale = std::max(0.70f, g_state.satScale - 0.05f); shouldSave = true; break;
            case HK_SPLIT_CMP:    g_state.splitCompare = !g_state.splitCompare; break;
            case HK_GAMMA_DOWN:   g_state.gammaVal = std::max(1.90f, g_state.gammaVal - 0.02f); shouldSave = true; break;
            case HK_GAMMA_UP:     g_state.gammaVal = std::min(2.50f, g_state.gammaVal + 0.02f); shouldSave = true; break;
            case HK_ROLL_DOWN:    g_state.rolloffP = std::max(1.20f, g_state.rolloffP - 0.10f); shouldSave = true; break;
            case HK_ROLL_UP:      g_state.rolloffP = std::min(3.80f, g_state.rolloffP + 0.10f); shouldSave = true; break;
            case HK_DEBAND_DOWN:  g_state.debandStrength = std::max(0.00f, g_state.debandStrength - 0.10f); shouldSave = true; break;
            case HK_DEBAND_UP:    g_state.debandStrength = std::min(1.00f, g_state.debandStrength + 0.10f); shouldSave = true; break;
            case HK_CBOOST_DOWN:  g_state.colorBoostWeight = std::max(0.00f, g_state.colorBoostWeight - 0.05f); shouldSave = true; break;
            case HK_CBOOST_UP:    g_state.colorBoostWeight = std::min(0.80f, g_state.colorBoostWeight + 0.05f); shouldSave = true; break;
            case HK_SHADOW_DOWN:  g_state.shadowLift = std::max(0.00f, g_state.shadowLift - 0.05f); shouldSave = true; break;
            case HK_SHADOW_UP:    g_state.shadowLift = std::min(1.00f, g_state.shadowLift + 0.05f); shouldSave = true; break;
            case HK_RESET_PRESET: g_state.LoadPreset(g_state.presetIdx); shouldSave = true; break;
            case HK_TOGGLE_VSYNC: g_state.syncInterval = (g_state.syncInterval == 1u ? 0u : 1u); shouldSave = true; break;
            case HK_TOGGLE_STATS: g_state.showStats = !g_state.showStats; break;
            case HK_QUIT:         g_running = false; PostQuitMessage(0); break;
            }
            snap = g_state;
        }
        g_paramsDirty = true;
        if (g_wakeRenderEvent) SetEvent(g_wakeRenderEvent);
        if (shouldSave) SaveConfigLocked(snap);
        if (wp != HK_QUIT) PrintStatusCopy(snap);
        if (wp == HK_TOGGLE_HDR && !snap.hdrEnabled)
        {
            g_wantOverlay.store(false);
            if (g_uiOverlayShown)
            {
                ShowWindow(hwnd, SW_HIDE);
                g_uiOverlayShown = false;
            }
        }
        return 0;
    }
    case WM_CLOSE:
        g_running = false;
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int main(int argc, char** argv)
{
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    winrt::init_apartment(winrt::apartment_type::multi_threaded);

    timeBeginPeriod(1);
    SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);

    std::wstring baseDir;
    wchar_t exePath[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, exePath, MAX_PATH))
    {
        std::wstring ep(exePath);
        size_t sl = ep.find_last_of(L"\\/");
        if (sl != std::wstring::npos)
        {
            baseDir = ep.substr(0, sl + 1);
            g_configPath = baseDir + L"config.ini";
        }
    }

    bool selfTestMode = false;
    int cliPreset = -1;
    for (int i = 1; i < argc; ++i)
    {
        if (strcmp(argv[i], "--self-test") == 0) selfTestMode = true;
        else if (strcmp(argv[i], "--preset") == 0 && i + 1 < argc) cliPreset = atoi(argv[++i]) - 1;
    }

    if (!selfTestMode && !baseDir.empty())
    {
        std::wstring logPath = baseDir + L"debug.log";
        g_logFile = _wfsopen(logPath.c_str(), L"w", _SH_DENYNO);
    }

    LogMsg("==========================================================================\n");
    LogMsg("  ZZZ Win10 零注入真 HDR10/scRGB 覆盖层 v2.3 (真3缓冲无阻塞 + 尖峰归因)\n");
    LogMsg("==========================================================================\n");

    ComPtr<IDXGIFactory6> factory;
    HRESULT hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&factory));
    if (FAILED(hr)) { LogMsg("[错误] CreateDXGIFactory2 失败: 0x%08X\n", (unsigned)hr); timeEndPeriod(1); return 1; }

    ComPtr<IDXGIAdapter1> targetAdapter;
    ComPtr<IDXGIOutput6>  targetOutput6;
    DXGI_OUTPUT_DESC1     outDesc{};
    bool foundPrimary = false;

    for (UINT ai = 0; ; ++ai)
    {
        ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(ai, &adapter) == DXGI_ERROR_NOT_FOUND) break;
        for (UINT oi = 0; ; ++oi)
        {
            ComPtr<IDXGIOutput> output;
            if (adapter->EnumOutputs(oi, &output) == DXGI_ERROR_NOT_FOUND) break;
            ComPtr<IDXGIOutput6> o6;
            if (SUCCEEDED(output.As(&o6)))
            {
                DXGI_OUTPUT_DESC1 d{};
                if (SUCCEEDED(o6->GetDesc1(&d)) && d.DesktopCoordinates.left == 0 && d.DesktopCoordinates.top == 0)
                {
                    targetAdapter = adapter;
                    targetOutput6 = o6;
                    outDesc = d;
                    foundPrimary = true;
                    break;
                }
            }
        }
        if (foundPrimary) break;
    }

    if (!foundPrimary) { LogMsg("[错误] 未找到主显示器 DXGI 输出。\n"); timeEndPeriod(1); return 1; }

    g_primaryRect = outDesc.DesktopCoordinates;
    int width  = outDesc.DesktopCoordinates.right - outDesc.DesktopCoordinates.left;
    int height = outDesc.DesktopCoordinates.bottom - outDesc.DesktopCoordinates.top;
    bool isHdrDesktop = (outDesc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
    {
        std::lock_guard<std::mutex> lk(g_stateMtx);
        g_state.panelMaxNits = (outDesc.MaxLuminance >= 400.0f && outDesc.MaxLuminance <= 4000.0f)
                               ? std::floor(outDesc.MaxLuminance / 10.0f) * 10.0f : 1000.0f;
        g_state.sdrWhiteNits = QueryPrimarySdrWhiteNits(160.0f);
        g_state.LoadPreset(0);
        if (!selfTestMode) LoadConfigLocked(g_state);
        if (cliPreset >= 0) g_state.LoadPreset(cliPreset);
    }

    LogMsg("[显示] 主屏 %ls | %dx%d | %u-bit | HDR10=%s | EDID峰值=%.1f nits | 系统SDR白=%.0f nits\n",
        outDesc.DeviceName, width, height, outDesc.BitsPerColor,
        isHdrDesktop ? "已开启" : "未开启!", outDesc.MaxLuminance, g_state.sdrWhiteNits);
    if (!isHdrDesktop && !selfTestMode)
    {
        LogMsg("[警告] 当前主屏未开启 Windows HDR！请先按 Win+Alt+B 打开系统 HDR。\n");
        timeEndPeriod(1);
        return 1;
    }

    D3D_FEATURE_LEVEL flOut{};
    const D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    hr = D3D11CreateDevice(targetAdapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT, fls, _countof(fls),
        D3D11_SDK_VERSION, &device, &flOut, &ctx);
    if (FAILED(hr)) { LogMsg("[错误] D3D11CreateDevice 失败: 0x%08X\n", (unsigned)hr); timeEndPeriod(1); return 1; }

    // CRITICAL for WGC CreateFreeThreaded: enable D3D11 multithread protection!
    ComPtr<ID3D10Multithread> d3dMt;
    if (SUCCEEDED(device.As(&d3dMt)))
    {
        d3dMt->SetMultithreadProtected(TRUE);
        LogMsg("[线程] ID3D10Multithread::SetMultithreadProtected(TRUE) 已启用\n");
    }

    ComPtr<IDXGIDevice1> dxgiDevice;
    device.As(&dxgiDevice);
    if (dxgiDevice)
    {
        HRESULT hrPrio = dxgiDevice->SetGPUThreadPriority(7);
        dxgiDevice->SetMaximumFrameLatency(3);
        LogMsg("[调度] GPU 优先级 SetGPUThreadPriority(7) = 0x%08X | MaxFrameLatency = 3\n", (unsigned)hrPrio);
    }

    winrt::com_ptr<::IInspectable> winrtInsp;
    hr = CreateDirect3D11DeviceFromDXGIDevice(dxgiDevice.Get(), winrtInsp.put());
    if (FAILED(hr)) { LogMsg("[错误] CreateDirect3D11DeviceFromDXGIDevice 失败: 0x%08X\n", (unsigned)hr); timeEndPeriod(1); return 1; }
    auto winrtDev = winrtInsp.as<wgd11::IDirect3DDevice>();
    auto captureInterop = winrt::get_activation_factory<wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = OverlayWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = nullptr;
    wc.lpszClassName = L"ZZZ_HDR_Overlay_Wnd2";
    RegisterClassExW(&wc);

    DWORD exStyle = WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_NOREDIRECTIONBITMAP;
    HWND hwnd = CreateWindowExW(exStyle, wc.lpszClassName, L"ZZZ_HDR_Overlay", WS_POPUP,
        outDesc.DesktopCoordinates.left, outDesc.DesktopCoordinates.top,
        width, height, nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) { LogMsg("[错误] CreateWindowExW 失败: %lu\n", GetLastError()); timeEndPeriod(1); return 1; }
    g_overlayHwnd = hwnd;

    DXGI_SWAP_CHAIN_DESC1 scd{};
    scd.Width = (UINT)width;
    scd.Height = (UINT)height;
    scd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    scd.SampleDesc.Count = 1;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.BufferCount = 3;
    scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    scd.Scaling = DXGI_SCALING_STRETCH;
    scd.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;

    ComPtr<IDXGISwapChain1> sc1;
    hr = factory->CreateSwapChainForComposition(device.Get(), &scd, nullptr, &sc1);
    if (FAILED(hr)) { LogMsg("[错误] CreateSwapChainForComposition 失败: 0x%08X\n", (unsigned)hr); timeEndPeriod(1); return 1; }

    ComPtr<IDCompositionTarget> dcompTarget;
    ComPtr<IDCompositionVisual> dcompVisual;
    hr = DCompositionCreateDevice(dxgiDevice.Get(), IID_PPV_ARGS(&g_dcompDev));
    if (SUCCEEDED(hr)) hr = g_dcompDev->CreateTargetForHwnd(hwnd, TRUE, &dcompTarget);
    if (SUCCEEDED(hr)) hr = g_dcompDev->CreateVisual(&dcompVisual);
    if (SUCCEEDED(hr)) hr = dcompVisual->SetContent(sc1.Get());
    if (SUCCEEDED(hr)) hr = dcompTarget->SetRoot(dcompVisual.Get());
    if (SUCCEEDED(hr)) hr = g_dcompDev->Commit();
    if (FAILED(hr)) { LogMsg("[错误] DirectComposition 初始化失败: 0x%08X\n", (unsigned)hr); timeEndPeriod(1); return 1; }

    ComPtr<IDXGISwapChain3> sc3;
    sc1.As(&sc3);
    hr = sc3->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709);
    LogMsg("[色彩] SwapChain 3-Buffer FP16 scRGB (PREMULTIPLIED, G10_NONE_P709) 设置: 0x%08X\n", (unsigned)hr);

    ComPtr<ID3D11Texture2D> backBuf;
    ComPtr<ID3D11RenderTargetView> rtv;
    sc1->GetBuffer(0, IID_PPV_ARGS(&backBuf));
    device->CreateRenderTargetView(backBuf.Get(), nullptr, &rtv);

    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = FALSE;
    ComPtr<ID3D11RasterizerState> rastState;
    device->CreateRasterizerState(&rd, &rastState);

    ComPtr<ID3DBlob> vsBlob, psBlob, errBlob;
    hr = D3DCompile(g_hlslSource, strlen(g_hlslSource), "hdr.hlsl", nullptr, nullptr, "VSMain", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vsBlob, &errBlob);
    if (FAILED(hr)) { LogMsg("[错误] VS编译失败: %s\n", errBlob ? (const char*)errBlob->GetBufferPointer() : ""); timeEndPeriod(1); return 1; }
    hr = D3DCompile(g_hlslSource, strlen(g_hlslSource), "hdr.hlsl", nullptr, nullptr, "PSMain", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &psBlob, &errBlob);
    if (FAILED(hr)) { LogMsg("[错误] PS编译失败: %s\n", errBlob ? (const char*)errBlob->GetBufferPointer() : ""); timeEndPeriod(1); return 1; }

    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader>  ps;
    device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &vs);
    device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &ps);

    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = sizeof(ShaderParams);
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ComPtr<ID3D11Buffer> cbuf;
    device->CreateBuffer(&cbd, nullptr, &cbuf);

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    ComPtr<ID3D11SamplerState> pointSamp;
    device->CreateSamplerState(&sd, &pointSamp);

    D3D11_VIEWPORT vp{ 0.0f, 0.0f, (float)width, (float)height, 0.0f, 1.0f };
    ctx->RSSetState(rastState.Get());
    ctx->RSSetViewports(1, &vp);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->IASetInputLayout(nullptr);
    ctx->VSSetShader(vs.Get(), nullptr, 0);
    ctx->PSSetShader(ps.Get(), nullptr, 0);
    ID3D11Buffer* cbs[] = { cbuf.Get() };
    ctx->PSSetConstantBuffers(0, 1, cbs);
    ID3D11SamplerState* samps[] = { pointSamp.Get() };
    ctx->PSSetSamplers(0, 1, samps);

    HANDLE frameEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_wakeRenderEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    auto uploadParamsIfNeeded = [&](const AppState& st, DXGI_FORMAT fmt) {
        if (!g_paramsDirty.exchange(false)) return;
        D3D11_MAPPED_SUBRESOURCE cbMap{};
        if (SUCCEEDED(ctx->Map(cbuf.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &cbMap)))
        {
            ShaderParams sp{};
            sp.sdrWhiteScale    = std::max(st.sdrWhiteNits / 80.0f, 0.5f);
            sp.paperWhiteNits   = st.paperWhiteNits;
            sp.peakNits         = st.peakNits;
            sp.rolloffP         = st.rolloffP;
            sp.gammaVal         = st.gammaVal;
            sp.satScale         = st.satScale;
            sp.debandStrength   = st.debandStrength;
            uint32_t flags = 0;
            if (fmt == DXGI_FORMAT_R16G16B16A16_FLOAT) flags |= 1u;
            if (st.splitCompare) flags |= 2u;
            if (selfTestMode) flags |= 4u;
            sp.modeFlags        = (float)flags;
            sp.invResX          = 1.0f / (float)width;
            sp.invResY          = 1.0f / (float)height;
            sp.colorBoostWeight = st.colorBoostWeight;
            sp.shadowLift       = st.shadowLift;
            memcpy(cbMap.pData, &sp, sizeof(sp));
            ctx->Unmap(cbuf.Get(), 0);
        }
    };

    // Self-test mode: 1.5s live pacing + pixel + mouse passthrough verification
    if (selfTestMode)
    {
        HWND zzz = FindZzzWindowOnPrimary(outDesc.DesktopCoordinates);
        if (!zzz)
        {
            LogMsg("[自检] 未检测到全屏《绝区零》窗口，跳过在线自检。\n");
            DestroyWindow(hwnd); CloseHandle(frameEvent); CloseHandle(g_wakeRenderEvent); timeEndPeriod(1);
            return 0;
        }
        wgc::GraphicsCaptureItem item{ nullptr };
        captureInterop->CreateForWindow(zzz, winrt::guid_of<ABI::Windows::Graphics::Capture::IGraphicsCaptureItem>(), winrt::put_abi(item));
        auto sz = item.Size();
        auto pool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(winrtDev, wgd::DirectXPixelFormat::R16G16B16A16Float, 4, sz);
        auto sess = pool.CreateCaptureSession(item);
        sess.IsCursorCaptureEnabled(false);
        auto tok = pool.FrameArrived([frameEvent](auto&&, auto&&) { SetEvent(frameEvent); });
        sess.StartCapture();

        ComPtr<ID3D11Texture2D> stag1x1;
        D3D11_TEXTURE2D_DESC stDesc{ 1, 1, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0}, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0 };
        device->CreateTexture2D(&stDesc, nullptr, &stag1x1);

        ShowWindow(hwnd, SW_SHOWNOACTIVATE);
        SetWindowPos(hwnd, HWND_TOPMOST, g_primaryRect.left, g_primaryRect.top, width, height, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        g_dcompDev->Commit();

        LARGE_INTEGER freq{}, tStart{}, tPrev{}, tNow{};
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&tStart);
        tPrev = tStart;

        std::vector<double> dts;
        int rendered = 0;
        float lastIn = 0.0f, lastOut = 0.0f;
        HWND hitHwnd = nullptr;
        wgc::Direct3D11CaptureFrame heldPrev{ nullptr };
        ComPtr<ID3D11ShaderResourceView> heldSrv;

        while (true)
        {
            QueryPerformanceCounter(&tNow);
            if (QpcMs(tStart, tNow, freq) >= 1200.0) break;
            WaitForSingleObject(frameEvent, 16);
            wgc::Direct3D11CaptureFrame latest{ nullptr };
            while (true)
            {
                auto f = pool.TryGetNextFrame();
                if (!f) break;
                if (latest) latest.Close();
                latest = std::move(f);
            }
            if (!latest) continue;

            auto surf = latest.Surface();
            auto acc = surf.as<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
            ComPtr<ID3D11Texture2D> tex;
            if (SUCCEEDED(acc->GetInterface(IID_PPV_ARGS(&tex))))
            {
                ComPtr<ID3D11ShaderResourceView> srv;
                device->CreateShaderResourceView(tex.Get(), nullptr, &srv);
                AppState snap; { std::lock_guard<std::mutex> lk(g_stateMtx); snap = g_state; }
                uploadParamsIfNeeded(snap, DXGI_FORMAT_R16G16B16A16_FLOAT);
                ID3D11RenderTargetView* rtvs[] = { rtv.Get() };
                ctx->OMSetRenderTargets(1, rtvs, nullptr);
                ID3D11ShaderResourceView* srvs[] = { srv.Get() };
                ctx->PSSetShaderResources(0, 1, srvs);
                ctx->Draw(3, 0);
                ID3D11ShaderResourceView* nullS[] = { nullptr };
                ctx->PSSetShaderResources(0, 1, nullS);
                sc1->Present(snap.syncInterval, 0);

                if (rendered == 10)
                {
                    POINT pt{ g_primaryRect.left + width / 2, g_primaryRect.top + height / 2 };
                    hitHwnd = WindowFromPoint(pt);
                    lastIn  = SampleTextureMax5(ctx.Get(), tex.Get(), stag1x1.Get(), width, height, DXGI_FORMAT_R16G16B16A16_FLOAT);
                    lastOut = SampleTextureMax5(ctx.Get(), backBuf.Get(), stag1x1.Get(), width, height, DXGI_FORMAT_R16G16B16A16_FLOAT);
                }

                if (heldPrev) heldPrev.Close();
                heldSrv = srv;
                heldPrev = std::move(latest);

                LARGE_INTEGER tEnd{}; QueryPerformanceCounter(&tEnd);
                if (rendered > 12) dts.push_back(QpcMs(tPrev, tEnd, freq));
                tPrev = tEnd;
                ++rendered;
            }
            else
            {
                latest.Close();
            }
        }
        if (heldPrev) heldPrev.Close();
        heldSrv.Reset();
        ShowWindow(hwnd, SW_HIDE);
        pool.FrameArrived(tok);
        sess.Close(); pool.Close();
        DestroyWindow(hwnd); CloseHandle(frameEvent); CloseHandle(g_wakeRenderEvent); timeEndPeriod(1);

        std::sort(dts.begin(), dts.end());
        double p99 = dts.empty() ? 0.0 : dts[std::min(dts.size() - 1, (size_t)(dts.size() * 0.99))];
        double mx  = dts.empty() ? 0.0 : dts.back();
        int sp16 = 0; for (auto x : dts) if (x > 16.7) ++sp16;
        bool passMouse = (hitHwnd != hwnd);
        bool passCap   = (rendered >= 30 && lastIn > 0.001f && lastIn < 5.0f);
        LogMsg("[自检结果] 1.2s渲染 %d 帧 (%.0f FPS) | dt p99=%.2fms max=%.2fms (>16.7ms:%d) | 输入=%.4f -> 输出=%.4f (%.0f nits)\n",
            rendered, rendered / 1.2, p99, mx, sp16, lastIn, lastOut, lastOut * 80.0f);
        LogMsg("[鼠标穿透] WindowFromPoint(中心)=0x%p (Overlay=0x%p, ZZZ=0x%p) -> %s\n",
            hitHwnd, hwnd, zzz, passMouse ? "PASS" : "WARN");
        LogMsg("[综合判定] %s\n", (passMouse && passCap) ? "ALL PASS" : "CHECK WARNINGS");
        return (passMouse && passCap) ? 0 : 2;
    }

    // Register global hotkeys on UI thread
    RegisterHotKey(hwnd, HK_TOGGLE_HDR,   MOD_CONTROL | MOD_ALT, 'H');
    RegisterHotKey(hwnd, HK_NEXT_PRESET,  MOD_CONTROL | MOD_ALT, 'P');
    RegisterHotKey(hwnd, HK_PEAK_UP,      MOD_CONTROL | MOD_ALT, VK_UP);
    RegisterHotKey(hwnd, HK_PEAK_DOWN,    MOD_CONTROL | MOD_ALT, VK_DOWN);
    RegisterHotKey(hwnd, HK_PAPER_UP,     MOD_CONTROL | MOD_ALT, VK_RIGHT);
    RegisterHotKey(hwnd, HK_PAPER_DOWN,   MOD_CONTROL | MOD_ALT, VK_LEFT);
    RegisterHotKey(hwnd, HK_SAT_UP,       MOD_CONTROL | MOD_ALT, VK_OEM_6);
    RegisterHotKey(hwnd, HK_SAT_DOWN,     MOD_CONTROL | MOD_ALT, VK_OEM_4);
    RegisterHotKey(hwnd, HK_SPLIT_CMP,    MOD_CONTROL | MOD_ALT, 'S');
    RegisterHotKey(hwnd, HK_GAMMA_DOWN,   MOD_CONTROL | MOD_ALT, '1');
    RegisterHotKey(hwnd, HK_GAMMA_UP,     MOD_CONTROL | MOD_ALT, '2');
    RegisterHotKey(hwnd, HK_ROLL_DOWN,    MOD_CONTROL | MOD_ALT, '3');
    RegisterHotKey(hwnd, HK_ROLL_UP,      MOD_CONTROL | MOD_ALT, '4');
    RegisterHotKey(hwnd, HK_DEBAND_DOWN,  MOD_CONTROL | MOD_ALT, '5');
    RegisterHotKey(hwnd, HK_DEBAND_UP,    MOD_CONTROL | MOD_ALT, '6');
    RegisterHotKey(hwnd, HK_CBOOST_DOWN,  MOD_CONTROL | MOD_ALT, '7');
    RegisterHotKey(hwnd, HK_CBOOST_UP,    MOD_CONTROL | MOD_ALT, '8');
    RegisterHotKey(hwnd, HK_SHADOW_DOWN,  MOD_CONTROL | MOD_ALT, '9');
    RegisterHotKey(hwnd, HK_SHADOW_UP,    MOD_CONTROL | MOD_ALT, '0');
    RegisterHotKey(hwnd, HK_RESET_PRESET, MOD_CONTROL | MOD_ALT, 'R');
    RegisterHotKey(hwnd, HK_TOGGLE_VSYNC, MOD_CONTROL | MOD_ALT, 'V');
    RegisterHotKey(hwnd, HK_TOGGLE_STATS, MOD_CONTROL | MOD_ALT, 'F');
    RegisterHotKey(hwnd, HK_QUIT,         MOD_CONTROL | MOD_ALT, 'Q');

    LogMsg("\n快捷键说明 (v2.2 独立高优渲染线程，调色实时保存至 config.ini):\n");
    LogMsg("  Ctrl + Alt + S          : 分屏对比模式 (左原画 / 右真HDR)\n");
    LogMsg("  Ctrl + Alt + H          : 开关 HDR 覆盖层\n");
    LogMsg("  Ctrl + Alt + P          : 切换预设 (1:均衡二次元默认 / 2:高对比影院 / 3:自然护眼 / 4:鲜艳高亮)\n");
    LogMsg("  Ctrl + Alt + Up / Down  : 峰值亮度 (±100 nits)\n");
    LogMsg("  Ctrl + Alt + Left/Right : 纸白亮度 (±20 nits)\n");
    LogMsg("  Ctrl + Alt + [ / ]      : 色彩饱和度 (±5%%)\n");
    LogMsg("  Ctrl + Alt + 1 / 2      : Gamma 对比度 (±0.02)\n");
    LogMsg("  Ctrl + Alt + 3 / 4      : 高光滚降 rolloff_p (±0.10)\n");
    LogMsg("  Ctrl + Alt + 5 / 6      : 去色带强度 deband (±0.10)\n");
    LogMsg("  Ctrl + Alt + 7 / 8      : 彩光权重 color_boost (±0.05)\n");
    LogMsg("  Ctrl + Alt + 9 / 0      : 暗部/过场低亮字幕提亮 shadow_lift (±0.05, 纯黑不发灰)\n");
    LogMsg("  Ctrl + Alt + V          : 切换同步模式 (0:无阻塞直推[推荐] / 1:刷新率同步)\n");
    LogMsg("  Ctrl + Alt + F          : 开关帧率与四段延迟拆分统计 (wait/draw/pres/close)\n");
    LogMsg("  Ctrl + Alt + R          : 恢复当前预设默认值\n");
    LogMsg("  Ctrl + Alt + Q          : 退出程序\n\n");
    {
        std::lock_guard<std::mutex> lk(g_stateMtx);
        PrintStatusCopy(g_state);
    }

    // Dedicated high-priority render thread (zero UI message / file I/O / focus polling jitter!)
    std::thread renderThread([&]() {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

        HWND capturedHwnd = nullptr;
        wgc::GraphicsCaptureItem captureItem{ nullptr };
        wgc::Direct3D11CaptureFramePool framePool{ nullptr };
        wgc::GraphicsCaptureSession captureSession{ nullptr };
        winrt::event_token frameToken{};
        winrt::event_token closedToken{};
        std::atomic<bool> captureClosed{ false };

        // Hold previous frame alive for 1 frame so GPU never races with WGC overwriting srcTex!
        wgc::Direct3D11CaptureFrame heldPrevFrame{ nullptr };
        ComPtr<ID3D11ShaderResourceView> heldPrevSrv;
        bool overlayPostedShown = false;

        auto stopWgc = [&]() {
            if (heldPrevFrame) { try { heldPrevFrame.Close(); } catch (...) {} heldPrevFrame = nullptr; }
            heldPrevSrv.Reset();
            if (framePool && frameToken.value) { try { framePool.FrameArrived(frameToken); } catch (...) {} frameToken = {}; }
            if (captureItem && closedToken.value) { try { captureItem.Closed(closedToken); } catch (...) {} closedToken = {}; }
            if (captureSession) { try { captureSession.Close(); } catch (...) {} captureSession = nullptr; }
            if (framePool) { try { framePool.Close(); } catch (...) {} framePool = nullptr; }
            captureItem = nullptr;
            capturedHwnd = nullptr;
            captureClosed = false;
            overlayPostedShown = false;
        };

        auto startWgc = [&](HWND target) -> bool {
            stopWgc();
            try
            {
                wgc::GraphicsCaptureItem item{ nullptr };
                HRESULT chr = captureInterop->CreateForWindow(
                    target,
                    winrt::guid_of<ABI::Windows::Graphics::Capture::IGraphicsCaptureItem>(),
                    winrt::put_abi(item));
                if (FAILED(chr) || !item) return false;
                auto sz = item.Size();
                if (sz.Width <= 0 || sz.Height <= 0) return false;

                // 4 buffers: 1 held by GPU previous frame + 3 free for DWM/WGC!
                auto pool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(
                    winrtDev, wgd::DirectXPixelFormat::R16G16B16A16Float, 4, sz);
                auto session = pool.CreateCaptureSession(item);
                session.IsCursorCaptureEnabled(false);

                frameToken = pool.FrameArrived([frameEvent](auto&&, auto&&) { SetEvent(frameEvent); });
                closedToken = item.Closed([&captureClosed](auto&&, auto&&) { captureClosed = true; });
                session.StartCapture();

                captureItem    = item;
                framePool      = pool;
                captureSession = session;
                capturedHwnd   = target;
                LogMsg("[捕获] WGC 4缓冲单窗口捕获就绪 (HWND=0x%p, %dx%d, FP16 scRGB)\n", target, sz.Width, sz.Height);
                return true;
            }
            catch (winrt::hresult_error const& e)
            {
                LogMsg("[捕获] WGC 异常 0x%08X: %ls\n", (unsigned)e.code(), e.message().c_str());
                stopWgc();
                return false;
            }
        };

        HANDLE waits[2] = { frameEvent, g_wakeRenderEvent };
        LARGE_INTEGER freq{}, tPrev{}, tStatStart{};
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&tPrev);
        tStatStart = tPrev;
        std::vector<double> statDts;
        double maxWaitMs = 0.0, maxDrawMs = 0.0, maxPresMs = 0.0, maxCloseMs = 0.0;
        int statDropped = 0;

        while (g_running)
        {
            if (!g_wantOverlay.load())
            {
                if (overlayPostedShown)
                {
                    PostMessageW(hwnd, WM_APP_HIDE_OVERLAY, 0, 0);
                    overlayPostedShown = false;
                }
                if (captureClosed || (capturedHwnd && !IsWindow(capturedHwnd)))
                    stopWgc();
                WaitForSingleObject(g_wakeRenderEvent, 50);
                QueryPerformanceCounter(&tPrev);
                continue;
            }

            HWND tgt = g_targetHwnd.load();
            if (!tgt)
            {
                WaitForSingleObject(g_wakeRenderEvent, 20);
                continue;
            }

            if (captureClosed || capturedHwnd != tgt || !framePool)
            {
                if (overlayPostedShown)
                {
                    PostMessageW(hwnd, WM_APP_HIDE_OVERLAY, 0, 0);
                    overlayPostedShown = false;
                }
                if (!startWgc(tgt))
                {
                    Sleep(200);
                    continue;
                }
                QueryPerformanceCounter(&tPrev);
            }

            LARGE_INTEGER tW0{}; QueryPerformanceCounter(&tW0);
            WaitForMultipleObjects(2, waits, FALSE, 16);
            if (!g_running || !g_wantOverlay.load()) continue;

            // Drain WGC pool to latest frame
            wgc::Direct3D11CaptureFrame latest{ nullptr };
            int localDropped = 0;
            while (framePool)
            {
                wgc::Direct3D11CaptureFrame next{ nullptr };
                try { next = framePool.TryGetNextFrame(); }
                catch (...) { captureClosed = true; break; }
                if (!next) break;
                if (latest) { latest.Close(); ++statDropped; ++localDropped; }
                latest = std::move(next);
            }
            LARGE_INTEGER tW1{}; QueryPerformanceCounter(&tW1);

            AppState snap;
            { std::lock_guard<std::mutex> lk(g_stateMtx); snap = g_state; }

            if (latest)
            {
                auto csz = latest.ContentSize();
                auto surf = latest.Surface();
                auto acc = surf.as<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
                ComPtr<ID3D11Texture2D> tex;
                if (SUCCEEDED(acc->GetInterface(IID_PPV_ARGS(&tex))))
                {
                    ComPtr<ID3D11ShaderResourceView> srv;
                    if (SUCCEEDED(device->CreateShaderResourceView(tex.Get(), nullptr, &srv)))
                    {
                        uploadParamsIfNeeded(snap, DXGI_FORMAT_R16G16B16A16_FLOAT);
                        ID3D11RenderTargetView* rtvs[] = { rtv.Get() };
                        ctx->OMSetRenderTargets(1, rtvs, nullptr);
                        ID3D11ShaderResourceView* srvs[] = { srv.Get() };
                        ctx->PSSetShaderResources(0, 1, srvs);
                        ctx->Draw(3, 0);
                        ID3D11ShaderResourceView* nullS[] = { nullptr };
                        ctx->PSSetShaderResources(0, 1, nullS);
                        LARGE_INTEGER tD1{}; QueryPerformanceCounter(&tD1);

                        HRESULT phr = sc1->Present(snap.syncInterval, 0);
                        LARGE_INTEGER tP1{}; QueryPerformanceCounter(&tP1);

                        if (SUCCEEDED(phr))
                        {
                            if (!overlayPostedShown)
                            {
                                PostMessageW(hwnd, WM_APP_SHOW_OVERLAY, 0, 0);
                                overlayPostedShown = true;
                            }
                        }

                        if (heldPrevFrame) heldPrevFrame.Close();
                        heldPrevSrv = srv;
                        heldPrevFrame = std::move(latest);
                        LARGE_INTEGER tC1{}; QueryPerformanceCounter(&tC1);

                        if (snap.showStats)
                        {
                            double dt  = QpcMs(tPrev, tC1, freq);
                            double wm  = QpcMs(tW0, tW1, freq);
                            double dm  = QpcMs(tW1, tD1, freq);
                            double pm  = QpcMs(tD1, tP1, freq);
                            double cm  = QpcMs(tP1, tC1, freq);
                            if (dt < 500.0)
                            {
                                statDts.push_back(dt);
                                maxWaitMs  = std::max(maxWaitMs, wm);
                                maxDrawMs  = std::max(maxDrawMs, dm);
                                maxPresMs  = std::max(maxPresMs, pm);
                                maxCloseMs = std::max(maxCloseMs, cm);
                                if (dt >= 25.0)
                                {
                                    LogMsg("[尖峰] dt=%.1fms = wait(%.1f) + draw(%.2f) + pres(%.1f) + close(%.2f) | 丢弃=%d\n",
                                        dt, wm, dm, pm, cm, localDropped);
                                }
                            }
                            tPrev = tC1;
                            if (QpcMs(tStatStart, tC1, freq) >= 2000.0 && !statDts.empty())
                            {
                                std::sort(statDts.begin(), statDts.end());
                                double p99 = statDts[std::min(statDts.size() - 1, (size_t)(statDts.size() * 0.99))];
                                LogMsg("[帧率] %.1f FPS | p99=%.1f max=%.1f | waitMax=%.1f drawMax=%.2f presMax=%.1f closeMax=%.2f | 丢弃=%d | Sync=%u\n",
                                    statDts.size() / 2.0, p99, statDts.back(),
                                    maxWaitMs, maxDrawMs, maxPresMs, maxCloseMs, statDropped, snap.syncInterval);
                                statDts.clear();
                                maxWaitMs = maxDrawMs = maxPresMs = maxCloseMs = 0.0;
                                statDropped = 0;
                                tStatStart = tC1;
                            }
                        }
                        else
                        {
                            tPrev = tC1;
                        }
                    }
                    else
                    {
                        latest.Close();
                    }
                }
                else
                {
                    latest.Close();
                }

                if (csz.Width > 0 && csz.Height > 0 && (csz.Width != width || csz.Height != height))
                {
                    if (heldPrevFrame) { heldPrevFrame.Close(); heldPrevFrame = nullptr; }
                    heldPrevSrv.Reset();
                    try { framePool.Recreate(winrtDev, wgd::DirectXPixelFormat::R16G16B16A16Float, 4, csz); }
                    catch (...) {}
                }
            }
            else if (g_paramsDirty.load() && heldPrevSrv && overlayPostedShown)
            {
                // Instant hotkey refresh even on a static pause screen using heldPrevSrv!
                uploadParamsIfNeeded(snap, DXGI_FORMAT_R16G16B16A16_FLOAT);
                ID3D11RenderTargetView* rtvs[] = { rtv.Get() };
                ctx->OMSetRenderTargets(1, rtvs, nullptr);
                ID3D11ShaderResourceView* srvs[] = { heldPrevSrv.Get() };
                ctx->PSSetShaderResources(0, 1, srvs);
                ctx->Draw(3, 0);
                ID3D11ShaderResourceView* nullS[] = { nullptr };
                ctx->PSSetShaderResources(0, 1, nullS);
                sc1->Present(snap.syncInterval, 0);
            }
        }

        stopWgc();
    });

    // UI / Focus / Hotkey message loop (pure event-driven GetMessageW + 80ms focus timer, ~0% CPU!)
    SetTimer(hwnd, 1, 80, nullptr);
    MSG msg{};
    while (g_running && GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    KillTimer(hwnd, 1);

    g_running = false;
    SetEvent(g_wakeRenderEvent);
    if (renderThread.joinable()) renderThread.join();

    if (IsWindow(hwnd))
    {
        ShowWindow(hwnd, SW_HIDE);
        DestroyWindow(hwnd);
    }
    g_dcompDev.Reset();
    CloseHandle(frameEvent);
    CloseHandle(g_wakeRenderEvent);
    timeEndPeriod(1);
    LogMsg("[退出] 覆盖层已清理完毕。\n");
    if (g_logFile) fclose(g_logFile);
    return 0;
}
