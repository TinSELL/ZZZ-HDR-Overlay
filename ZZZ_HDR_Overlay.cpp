// ZZZ_HDR_Overlay.cpp (v3.0.0 - 60Hz Adaptive Multi-Pass SubtitleAnalyzer + Non-Preemptive Frame Pacing)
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
// HLSL Shaders:
//   1. Fullscreen Triangle VS (VSMain)
//   2. Multi-Pass 320x180 Resolution-Independent Subtitle/Dialogue Region Analyzer:
//        PS_TileFeatures -> PS_TextHoriz -> PS_TextVert -> PS_TextEnvelope
//   3. Full-Resolution Perceptual Inverse Tone Mapping + 1-Tap Font Boost (PSMain)
// -----------------------------------------------------------------------------
static const char* g_hlslPart1 = R"HLSL(
cbuffer Params : register(b0)
{
    float sdrWhiteScale;     // e.g. 160 / 80 = 2.0
    float paperWhiteNits;    // e.g. 300 nits
    float peakNits;          // e.g. 500 nits
    float rolloffP;          // e.g. 3.80

    float gammaVal;          // e.g. 2.20
    float satScale;          // e.g. 1.20
    float debandStrength;    // e.g. 0.50
    float modeFlags;         // bit0=inputIsLinearScRGB, bit1=splitCompare, bit2=selfTestRed, bit3=debugTextMask

    float2 invResolution;    // (1/W, 1/H)
    float colorBoostWeight;  // e.g. 0.00
    float subtitleBoost;     // e.g. 0.50 (uniform font-only boost + MiniLED dark-box compensation)

    float panelMaxNits;      // Hardware EDID peak luminance (e.g. 1100 nits) for MiniLED dark-box compensation
    float3 _pad0;
};

Texture2D<float4> g_srcTex  : register(t0);
Texture2D<float4> g_auxTex  : register(t1); // Pass 3: horiz stats | PSMain: 320x180 text region map
SamplerState g_pointSamp    : register(s0);
SamplerState g_linearSamp   : register(s1);

static const float2 kGridInv = float2(1.0 / 320.0, 1.0 / 180.0);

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
    raw = isfinite(raw) ? max(raw, 0.0) : float3(0.0, 0.0, 0.0);
    if (isScRGB)
    {
        float3 sdrLin = saturate(raw / max(sdrWhiteScale, 0.25));
        return LinearToSRGB(sdrLin);
    }
    return saturate(raw);
}

// -----------------------------------------------------------------------------
// Pass 1 (320x180): Overlapping Tile Feature Extraction (4x4 subgrid spanning 1.125x tile)
//   Overlapping [-0.5625, -0.1875, +0.1875, +0.5625] prevents 7-8px strokes (e.g. '一') from hiding inside a tile boundary.
//   Out: R = tileDarkFrac, G = tileEdge (neutral stroke contrast), B = tileMinL, A = tileMaxNB
// -----------------------------------------------------------------------------
float4 PS_TileFeatures(VSOut inp) : SV_TARGET
{
    const float3 lumaW = float3(0.2126, 0.7152, 0.0722);
    uint flags = (uint)(modeFlags + 0.5);
    bool isScRGB = (flags & 1u) != 0;

    float minL = 1.0;
    float maxNB = 0.0;
    float darkSum = 0.0;

    [unroll]
    for (int iy = 0; iy < 4; ++iy)
    {
        float oy = ((float)iy * 0.375 - 0.5625) * kGridInv.y;
        [unroll]
        for (int ix = 0; ix < 4; ++ix)
        {
            float ox = ((float)ix * 0.375 - 0.5625) * kGridInv.x;
            float3 c = SampleEncodedSDR(inp.uv + float2(ox, oy), isScRGB);
            float lum = dot(c, lumaW);
            float cMax = max(c.r, max(c.g, c.b));
            float cMin = min(c.r, min(c.g, c.b));
            float sat = (cMax > 1e-4) ? ((cMax - cMin) / cMax) : 0.0;
            float neutW = 1.0 - smoothstep(0.14, 0.30, sat);

            minL = min(minL, lum);
            maxNB = max(maxNB, lum * neutW);
            darkSum += 1.0 - smoothstep(0.18, 0.32, lum);
        }
    }

    float darkFrac = darkSum * 0.0625;
    // Neutral bright-on-dark stroke transition inside tile (strictly rejects V<=0.23 box borders & dim smudges)
    float tileEdge = smoothstep(0.20, 0.40, maxNB - minL) * smoothstep(0.23, 0.40, maxNB);
    return float4(darkFrac, tileEdge, minL, maxNB);
}

// -----------------------------------------------------------------------------
// Pass 2 (320x180): One-Sided Horizontal Text-Line & Dark-Backdrop Support (dx in [-6..0] vs [0..+6])
//   All 4 channels use one-sided best-half aggregation so narrow speaker tabs and left/right edges
//   of long dialogue lines never bleed into bright 3D scenes outside the box (zero edge gradient!).
//   In:  t0 = TileFeatures
//   Out: R = hRowDarkFrac, G = hEdgeDensity, B = hRowBgLuma, A = hRowPureFrac
// -----------------------------------------------------------------------------
float4 PS_TextHoriz(VSOut inp) : SV_TARGET
{
    float leftDark = 0.0, rightDark = 0.0;
    float leftEdge = 0.0, rightEdge = 0.0;
    float leftBg   = 0.0, rightBg   = 0.0;
    float leftPure = 0.0, rightPure = 0.0;

    [unroll]
    for (int dx = -6; dx <= 6; ++dx)
    {
        float4 f = g_srcTex.SampleLevel(g_pointSamp, inp.uv + float2((float)dx * kGridInv.x, 0.0), 0);
        float p = saturate(f.r + f.g * 0.85);
        if (dx <= 0) { leftDark  += f.r; leftEdge  += f.g; leftBg  += f.b; leftPure  += p; }
        if (dx >= 0) { rightDark += f.r; rightEdge += f.g; rightBg += f.b; rightPure += p; }
    }

    const float inv7 = 1.0 / 7.0;
    return float4(
        max(leftDark, rightDark) * inv7,
        max(leftEdge, rightEdge) * inv7,
        min(leftBg,   rightBg)   * inv7,
        max(leftPure, rightPure) * inv7);
}

// -----------------------------------------------------------------------------
// Pass 3 (320x180): Scoped Vertical Line Framing + Local Dark-Backdrop Verification
//   Scope control:
//     - Dialogue body & centered speaker nameplate tab: tight box-interior gates (0% leak onto 3D characters/borders).
//     - Full-screen pure-black cutscene intertitles (y in [0.165, 0.880], x in [0.080, 0.920]):
//       Verifies ~250px-wide continuous pitch-black (<0.03) margin rows BOTH above AND below (d = 1..8),
//       completely immune to dense bold stroke cores (10-12px) and multi-line text packing while 0% on 3D scenes.
//   In:  t0 = TileFeatures, t1 = TextHoriz
//   Out: R = lineConf, G = localBgLuma, B = zoneBlackness, A = isPureBlack
// -----------------------------------------------------------------------------
float4 PS_TextVert(VSOut inp) : SV_TARGET
{
    // Exact spatial scope gates (0% leak onto 3D characters above/beside dialogue box, top-right menu, or bottom-right UID):
    //   1) Dialogue body / bottom subtitles: inside box interior (y in [0.760..0.932], x in [0.212..0.788])
    //   2) Centered speaker nameplate tab:   strictly above box center (y in [0.726..0.768], x in [0.395..0.605])
    //   3) Full-screen pure-black cutscene intertitles: y in [0.165..0.880], x in [0.080..0.920] (strict wide pitch-black margins)
    float inDialogBody = smoothstep(0.760, 0.772, inp.uv.y) * (1.0 - smoothstep(0.918, 0.932, inp.uv.y))
                       * smoothstep(0.212, 0.228, inp.uv.x) * (1.0 - smoothstep(0.772, 0.788, inp.uv.x));
    float inSpeakerTab = smoothstep(0.726, 0.734, inp.uv.y) * (1.0 - smoothstep(0.760, 0.768, inp.uv.y))
                       * smoothstep(0.395, 0.415, inp.uv.x) * (1.0 - smoothstep(0.585, 0.605, inp.uv.x));
    float inSubtitleZone = max(inDialogBody, inSpeakerTab);
    float inCutsceneZone = smoothstep(0.165, 0.185, inp.uv.y) * (1.0 - smoothstep(0.860, 0.880, inp.uv.y))
                         * smoothstep(0.080, 0.110, inp.uv.x) * (1.0 - smoothstep(0.890, 0.920, inp.uv.x));

    [branch]
    if (inSubtitleZone <= 0.001 && inCutsceneZone <= 0.001)
        return float4(0.0, 0.0, 0.0, 0.0);

    float4 cFeat  = g_srcTex.SampleLevel(g_pointSamp, inp.uv, 0);
    float4 cHoriz = g_auxTex.SampleLevel(g_pointSamp, inp.uv, 0);

    // 3x3 local neighborhood check:
    //   1) nearEdge bridges solid bold stroke cores
    //   2) localMinL verifies dark backdrop exists RIGHT HERE (prevents bright character clothes beside a box from borrowing box darkness!)
    float nearEdge  = 0.0;
    float localMinL = 1.0;
    [unroll]
    for (int oy = -1; oy <= 1; ++oy)
    {
        [unroll]
        for (int ox = -1; ox <= 1; ++ox)
        {
            float4 nf = g_srcTex.SampleLevel(g_pointSamp, inp.uv + float2((float)ox, (float)oy) * kGridInv, 0);
            nearEdge  = max(nearEdge,  nf.g);
            localMinL = min(localMinL, nf.b);
        }
    }
    float hasLocalDark = 1.0 - smoothstep(0.18, 0.30, localMinL);
    float hasFontTile  = max(cFeat.g, smoothstep(0.28, 0.46, cFeat.a) * smoothstep(0.15, 0.45, nearEdge)) * hasLocalDark;

    // Vertical framing: clean dark margin row above (dy = -1..-7) AND below (dy = +1..+7)
    float aboveRowDark = 0.0, belowRowDark = 0.0;
    float aboveRowBg   = 1.0, belowRowBg   = 1.0;

    [unroll]
    for (int d = 1; d <= 7; ++d)
    {
        float4 hUp = g_auxTex.SampleLevel(g_pointSamp, inp.uv + float2(0.0, -(float)d * kGridInv.y), 0);
        float4 hDn = g_auxTex.SampleLevel(g_pointSamp, inp.uv + float2(0.0,  (float)d * kGridInv.y), 0);
        aboveRowDark = max(aboveRowDark, hUp.r);
        belowRowDark = max(belowRowDark, hDn.r);
        if (d <= 6)
        {
            aboveRowBg = min(aboveRowBg, hUp.b);
            belowRowBg = min(belowRowBg, hDn.b);
        }
    }

    float vertRowDark = min(aboveRowDark, belowRowDark);
    float localBgLuma = max(aboveRowBg, belowRowBg);

    // Lower dialogue/subtitle/speaker band: one-sided vertical 2D dark-box purity max(up 6 rows, down 6 rows)
    float subConf = 0.0;
    [branch]
    if (inSubtitleZone > 0.001)
    {
        float upPureSum = 0.0, dnPureSum = 0.0;
        [unroll]
        for (int dy = -5; dy <= 5; ++dy)
        {
            float4 h = g_auxTex.SampleLevel(g_pointSamp, inp.uv + float2(0.0, (float)dy * kGridInv.y), 0);
            if (dy <= 0) upPureSum += h.a;
            if (dy >= 0) dnPureSum += h.a;
        }
        float boxPureOneSide = max(upPureSum, dnPureSum) * (1.0 / 6.0);
        subConf = inSubtitleZone
                * smoothstep(0.28, 0.46, cHoriz.g)
                * smoothstep(0.78, 0.92, vertRowDark)
                * smoothstep(0.82, 0.94, boxPureOneSide);
    }

    // Pure-black cutscene intertitle band: checks ~250px-wide continuous pitch-black margin rows (dx = -12, 0, +12)
    // strictly ABOVE (d = 1..8) and strictly BELOW (d = 1..8), never polluted by thick multi-line font strokes!
    // Early-rejects 99.9% of 3D scenes via already-computed localBgLuma & vertRowDark before the 48-tap loop.
    float isPureBlack = 0.0;
    float cutConf     = 0.0;
    [branch]
    if (inCutsceneZone > 0.001 && hasFontTile > 0.001 && localBgLuma < 0.045 && vertRowDark > 0.85)
    {
        float wideAboveBg   = 1.0, wideBelowBg   = 1.0;
        float wideAboveDark = 0.0, wideBelowDark = 0.0;
        [unroll]
        for (int d = 1; d <= 8; ++d)
        {
            float dy = (float)d * kGridInv.y;
            float4 uL = g_auxTex.SampleLevel(g_pointSamp, inp.uv + float2(-12.0 * kGridInv.x, -dy), 0);
            float4 uC = g_auxTex.SampleLevel(g_pointSamp, inp.uv + float2(  0.0,              -dy), 0);
            float4 uR = g_auxTex.SampleLevel(g_pointSamp, inp.uv + float2( 12.0 * kGridInv.x, -dy), 0);
            float4 dL = g_auxTex.SampleLevel(g_pointSamp, inp.uv + float2(-12.0 * kGridInv.x,  dy), 0);
            float4 dC = g_auxTex.SampleLevel(g_pointSamp, inp.uv + float2(  0.0,               dy), 0);
            float4 dR = g_auxTex.SampleLevel(g_pointSamp, inp.uv + float2( 12.0 * kGridInv.x,  dy), 0);

            wideAboveBg   = min(wideAboveBg,   max(uL.b, max(uC.b, uR.b)));
            wideBelowBg   = min(wideBelowBg,   max(dL.b, max(dC.b, dR.b)));
            wideAboveDark = max(wideAboveDark, min(uL.r, min(uC.r, uR.r)));
            wideBelowDark = max(wideBelowDark, min(dL.r, min(dC.r, dR.r)));
        }

        float wideMarginBg   = max(wideAboveBg, wideBelowBg);
        float wideMarginDark = min(wideAboveDark, wideBelowDark);
        isPureBlack = (1.0 - smoothstep(0.012, 0.035, wideMarginBg))
                    * smoothstep(0.92, 0.98, wideMarginDark);

        cutConf = inCutsceneZone
                * smoothstep(0.28, 0.46, cHoriz.g)
                * isPureBlack;
    }

    float zoneBlackness = 1.0 - smoothstep(0.16, 0.34, localBgLuma);
    float lineConf = hasFontTile * max(subConf, cutConf);
    return float4(lineConf, localBgLuma, zoneBlackness, isPureBlack);
}

// -----------------------------------------------------------------------------
// Pass 4 (320x180): Smooth Envelope Dilation (+-1 tile) with Confidence-Weighted Attributes
//   Weighting attributes by neighbor lineConf prevents out-of-scope zero tiles from diluting
//   zoneBlackness / isPureBlack on boundary characters.
//   In:  t0 = TextVert
//   Out: R = textEnvelope (1.000 uniformly across entire text line!), G = localBgLuma, B = zoneBlackness, A = isPureBlack
// -----------------------------------------------------------------------------
float4 PS_TextEnvelope(VSOut inp) : SV_TARGET
{
    float maxConf = 0.0;
    float3 attrSum = float3(0.0, 0.0, 0.0);
    float wSum = 0.0;

    [unroll]
    for (int oy = -1; oy <= 1; ++oy)
    {
        [unroll]
        for (int ox = -1; ox <= 1; ++ox)
        {
            float4 v = g_srcTex.SampleLevel(g_pointSamp, inp.uv + float2((float)ox, (float)oy) * kGridInv, 0);
            maxConf = max(maxConf, v.r);
            float w = v.r;
            attrSum += v.gba * w;
            wSum += w;
        }
    }

    float envelope = smoothstep(0.15, 0.55, maxConf);
    float3 attr = (wSum > 1e-4) ? (attrSum / wSum) : float3(0.0, 0.0, 0.0);
    return float4(envelope, attr);
}

)HLSL";

static const char* g_hlslPart2 = R"HLSL(
// -----------------------------------------------------------------------------
// Pass 5 (Full-Res): Perceptual Inverse Tone Mapping + 1-Tap Uniform Font Boost
// -----------------------------------------------------------------------------
float4 PSMain(VSOut inp) : SV_TARGET
{
    uint flags = (uint)(modeFlags + 0.5);
    bool isScRGB       = (flags & 1u) != 0;
    bool splitCmp      = (flags & 2u) != 0;
    bool selfTest      = (flags & 4u) != 0;
    bool debugTextMask = (flags & 8u) != 0;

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

    float3 lin = pow(max(V, 1e-6), gammaVal) * step(1e-5, V);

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

    // Uniform font-only subtitle/dialogue boost via 1-tap lookup into 320x180 analyzed region map
    [branch]
    if (subtitleBoost > 0.001 || debugTextMask)
    {
        float4 reg = g_auxTex.SampleLevel(g_linearSamp, inp.uv, 0);
        float textEnvelope  = reg.r;
        float localBgLuma   = reg.g;
        float zoneBlackness = reg.b;
        float isPureBlack   = reg.a;

        float textMask = 0.0;
        if (textEnvelope > 0.001)
        {
            float vLuma = dot(V, lumaW);
            float vMax  = max(V.r, max(V.g, V.b));
            float vMin  = min(V.r, min(V.g, V.b));
            float vSat  = (vMax > 1e-4) ? ((vMax - vMin) / vMax) : 0.0;

            float absC = vLuma - localBgLuma;
            float relC = absC / max(vLuma, 0.15);
            float minL = smoothstep(0.28 - 0.10 * isPureBlack, 0.44 - 0.14 * isPureBlack, vLuma);
            float fontStroke = smoothstep(0.18, 0.34, absC) * smoothstep(0.45, 0.68, relC)
                             * minL * (1.0 - smoothstep(0.16, 0.34, vSat));
            textMask = saturate(textEnvelope * fontStroke);
        }

        if (debugTextMask)
        {
            float3 previewNits = hdrNits * 0.30;
            previewNits = lerp(previewNits, float3(20.0, 260.0, 260.0), textMask);
            return float4(previewNits / 80.0, 1.0);
        }

        if (textMask > 0.001)
        {
            float vLuma = dot(V, lumaW);
            float curY  = dot(hdrNits, lumaW);

            float panelSafeCap = min(max(panelMaxNits, peakNits) * 0.95, 1150.0);
            float baseTextCeil = min(max(paperWhiteNits * 1.35, peakNits * 0.94), panelSafeCap);
            float darkBoxCeil  = lerp(baseTextCeil, panelSafeCap, zoneBlackness * 0.85);

            float targetY  = darkBoxCeil * pow(max(vLuma, 1e-6), 1.15);
            float desiredY = max(curY, targetY);
            float finalY   = lerp(curY, desiredY, saturate(subtitleBoost) * textMask);
            hdrNits *= (finalY / max(curY, 1e-5));
        }
    }

    return float4(hdrNits / 80.0, 1.0);
}
)HLSL";

static std::string GetFullHlslSource()
{
    return std::string(g_hlslPart1) + "\n" + std::string(g_hlslPart2);
}

// -----------------------------------------------------------------------------
// Modular Multi-Pass 320x180 GPU Subtitle & Dialogue-Region Analyzer
// -----------------------------------------------------------------------------
struct SubtitleAnalyzer
{
    static constexpr UINT kGridW = 320;
    static constexpr UINT kGridH = 180;

    ComPtr<ID3D11PixelShader> psFeat, psHoriz, psVert, psEnv;
    ComPtr<ID3D11Texture2D>   texFeat, texHoriz, texVert, texEnv;
    ComPtr<ID3D11RenderTargetView>   rtvFeat, rtvHoriz, rtvVert, rtvEnv;
    ComPtr<ID3D11ShaderResourceView> srvFeat, srvHoriz, srvVert, srvEnv;
    ComPtr<ID3D11SamplerState> linearSamp;

    bool Init(ID3D11Device* device, const std::string& hlslSrc)
    {
        auto compilePS = [&](const char* entry, ComPtr<ID3D11PixelShader>& outPs) -> bool {
            ComPtr<ID3DBlob> blob, err;
            HRESULT hr = D3DCompile(hlslSrc.c_str(), hlslSrc.size(), "hdr.hlsl", nullptr, nullptr,
                entry, "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &err);
            if (FAILED(hr))
            {
                LogMsg("[错误] %s 编译失败: %s\n", entry, err ? (const char*)err->GetBufferPointer() : "");
                return false;
            }
            return SUCCEEDED(device->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &outPs));
        };

        if (!compilePS("PS_TileFeatures", psFeat) ||
            !compilePS("PS_TextHoriz",    psHoriz) ||
            !compilePS("PS_TextVert",     psVert) ||
            !compilePS("PS_TextEnvelope", psEnv))
            return false;

        auto createRT = [&](ComPtr<ID3D11Texture2D>& tex, ComPtr<ID3D11RenderTargetView>& rtv, ComPtr<ID3D11ShaderResourceView>& srv) -> bool {
            D3D11_TEXTURE2D_DESC td{};
            td.Width = kGridW;
            td.Height = kGridH;
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            if (FAILED(device->CreateTexture2D(&td, nullptr, &tex))) return false;
            if (FAILED(device->CreateRenderTargetView(tex.Get(), nullptr, &rtv))) return false;
            if (FAILED(device->CreateShaderResourceView(tex.Get(), nullptr, &srv))) return false;
            return true;
        };

        if (!createRT(texFeat,  rtvFeat,  srvFeat) ||
            !createRT(texHoriz, rtvHoriz, srvHoriz) ||
            !createRT(texVert,  rtvVert,  srvVert) ||
            !createRT(texEnv,   rtvEnv,   srvEnv))
            return false;

        D3D11_SAMPLER_DESC lsd{};
        lsd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        lsd.AddressU = lsd.AddressV = lsd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        return SUCCEEDED(device->CreateSamplerState(&lsd, &linearSamp));
    }

    ID3D11ShaderResourceView* Run(ID3D11DeviceContext* ctx, ID3D11ShaderResourceView* srcSrv)
    {
        D3D11_VIEWPORT vp{ 0.0f, 0.0f, (float)kGridW, (float)kGridH, 0.0f, 1.0f };
        ctx->RSSetViewports(1, &vp);
        ID3D11ShaderResourceView* null2[2] = { nullptr, nullptr };

        // Pass 1: 8x8 tile feature extraction
        ID3D11RenderTargetView* r1[] = { rtvFeat.Get() };
        ID3D11ShaderResourceView* s1[] = { srcSrv, nullptr };
        ctx->OMSetRenderTargets(1, r1, nullptr);
        ctx->PSSetShader(psFeat.Get(), nullptr, 0);
        ctx->PSSetShaderResources(0, 2, s1);
        ctx->Draw(3, 0);
        ctx->PSSetShaderResources(0, 2, null2);

        // Pass 2: Horizontal text-line & dark-row support
        ID3D11RenderTargetView* r2[] = { rtvHoriz.Get() };
        ID3D11ShaderResourceView* s2[] = { srvFeat.Get(), nullptr };
        ctx->OMSetRenderTargets(1, r2, nullptr);
        ctx->PSSetShader(psHoriz.Get(), nullptr, 0);
        ctx->PSSetShaderResources(0, 2, s2);
        ctx->Draw(3, 0);
        ctx->PSSetShaderResources(0, 2, null2);

        // Pass 3: Vertical framing + 2D dark-box purity
        ID3D11RenderTargetView* r3[] = { rtvVert.Get() };
        ID3D11ShaderResourceView* s3[] = { srvFeat.Get(), srvHoriz.Get() };
        ctx->OMSetRenderTargets(1, r3, nullptr);
        ctx->PSSetShader(psVert.Get(), nullptr, 0);
        ctx->PSSetShaderResources(0, 2, s3);
        ctx->Draw(3, 0);
        ctx->PSSetShaderResources(0, 2, null2);

        // Pass 4: Smooth 3x3 envelope dilation
        ID3D11RenderTargetView* r4[] = { rtvEnv.Get() };
        ID3D11ShaderResourceView* s4[] = { srvVert.Get(), nullptr };
        ctx->OMSetRenderTargets(1, r4, nullptr);
        ctx->PSSetShader(psEnv.Get(), nullptr, 0);
        ctx->PSSetShaderResources(0, 2, s4);
        ctx->Draw(3, 0);
        ctx->PSSetShaderResources(0, 2, null2);

        return srvEnv.Get();
    }
};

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
    float subtitleBoost;

    float panelMaxNits;
    float _pad0;
    float _pad1;
    float _pad2;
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
    float subtitleBoost;
};

static const Preset g_presets[] = {
    // 0: Balanced Anime HDR Default (500 nits peak, 300 nits paper white, clean highlight control, accurate subtitle/dialogue boost)
    { "均衡二次元默认",       300.0f,  500.0f, 3.80f, 2.20f, 1.20f, 0.50f, 0.00f, 0.50f },
    // 1: High-Contrast Cinematic HDR
    { "高对比影院风格",       200.0f, 1100.0f, 2.25f, 2.26f, 1.10f, 0.50f, 0.45f, 0.40f },
    // 2: Natural Eye-Care
    { "自然均衡 (护眼)",      220.0f,  950.0f, 2.50f, 2.20f, 1.05f, 0.45f, 0.40f, 0.45f },
    // 3: Vivid MiniLED
    { "鲜艳高亮 (MiniLED)",   250.0f, 1100.0f, 1.95f, 2.20f, 1.18f, 0.45f, 0.50f, 0.40f },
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
    HK_SUB_DOWN     = 22, // Ctrl+Alt+9
    HK_SUB_UP       = 23, // Ctrl+Alt+0
    HK_DEBUG_MASK   = 24, // Ctrl+Alt+M
};

struct AppState
{
    bool hdrEnabled    = true;
    bool splitCompare  = false;
    bool debugTextMask = false;
    bool showStats     = false;
    UINT syncInterval  = 0; // 0 = non-blocking DirectComposition FLIP_DISCARD (tear-free, zero vblank stall)
    int  presetIdx     = 0;

    float paperWhiteNits   = 300.0f;
    float peakNits         = 500.0f;
    float rolloffP         = 3.80f;
    float gammaVal         = 2.20f;
    float satScale         = 1.20f;
    float debandStrength   = 0.50f;
    float colorBoostWeight = 0.00f;
    float subtitleBoost    = 0.50f;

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
        subtitleBoost    = p.subtitleBoost;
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
    fprintf(f, "preset=%d\npeak_nits=%.1f\npaper_white=%.1f\nrolloff_p=%.3f\ngamma=%.3f\nsaturation=%.3f\ndeband=%.3f\ncolor_boost=%.3f\nsubtitle_boost=%.3f\nsync=%u\n",
        s.presetIdx, s.peakNits, s.paperWhiteNits, s.rolloffP, s.gammaVal, s.satScale, s.debandStrength, s.colorBoostWeight, s.subtitleBoost, s.syncInterval);
    fclose(f);
}

static void LoadConfigLocked(AppState& s)
{
    if (g_configPath.empty()) return;
    FILE* f = _wfsopen(g_configPath.c_str(), L"r", _SH_DENYNO);
    if (!f) return;
    char line[128];
    bool hasSubKey = false;
    float legacyShadow = -1.0f;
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
        else if (sscanf_s(line, "subtitle_boost=%f", &fv) == 1) { s.subtitleBoost = std::clamp(fv, 0.0f, 1.0f); hasSubKey = true; }
        else if (sscanf_s(line, "shadow_lift=%f", &fv) == 1) legacyShadow = std::clamp(fv, 0.0f, 1.0f);
        else if (sscanf_s(line, "sync=%u", &uv) == 1) s.syncInterval = (uv == 0 ? 0u : 1u);
    }
    if (!hasSubKey && legacyShadow > 0.001f) s.subtitleBoost = legacyShadow;
    fclose(f);
}

static void PrintStatusCopy(const AppState& s)
{
    LogMsg("[状态] HDR=%s | 分屏=%s | 掩码=%s | 同步=%u | 预设=%d:%s | 峰值=%.0f | 纸白=%.0f | Gamma=%.2f | 饱和=%.0f%% | 滚降=%.2f | 去色带=%.2f | 彩光=%.2f | 字幕提亮=%.2f\n",
        s.hdrEnabled ? "开" : "关",
        s.splitCompare ? "开" : "关",
        s.debugTextMask ? "开" : "关",
        s.syncInterval,
        s.presetIdx + 1, g_presets[s.presetIdx].name,
        s.peakNits, s.paperWhiteNits, s.gammaVal, s.satScale * 100.0f, s.rolloffP, s.debandStrength, s.colorBoostWeight, s.subtitleBoost);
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
            case HK_SUB_DOWN:     g_state.subtitleBoost = std::max(0.00f, g_state.subtitleBoost - 0.05f); shouldSave = true; break;
            case HK_SUB_UP:       g_state.subtitleBoost = std::min(1.00f, g_state.subtitleBoost + 0.05f); shouldSave = true; break;
            case HK_DEBUG_MASK:   g_state.debugTextMask = !g_state.debugTextMask; break;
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
    LogMsg("  ZZZ Win10/11 零注入真 HDR10/scRGB 覆盖层 v3.0.0 (60Hz自适应多Pass字幕分析 + 防抢占零卡顿)\n");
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
        // Gentle GPU priority (+1) avoids starving the overlay while NOT violently preempting ZZZ's D3D12 queues on WDDM 2.7!
        HRESULT hrPrio = dxgiDevice->SetGPUThreadPriority(1);
        dxgiDevice->SetMaximumFrameLatency(3);
        LogMsg("[调度] GPU 优先级 SetGPUThreadPriority(1) = 0x%08X | MaxFrameLatency = 3\n", (unsigned)hrPrio);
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

    std::string hlslSrc = GetFullHlslSource();
    ComPtr<ID3DBlob> vsBlob, psBlob, errBlob;
    hr = D3DCompile(hlslSrc.c_str(), hlslSrc.size(), "hdr.hlsl", nullptr, nullptr, "VSMain", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vsBlob, &errBlob);
    if (FAILED(hr)) { LogMsg("[错误] VS编译失败: %s\n", errBlob ? (const char*)errBlob->GetBufferPointer() : ""); timeEndPeriod(1); return 1; }
    hr = D3DCompile(hlslSrc.c_str(), hlslSrc.size(), "hdr.hlsl", nullptr, nullptr, "PSMain", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &psBlob, &errBlob);
    if (FAILED(hr)) { LogMsg("[错误] PS编译失败: %s\n", errBlob ? (const char*)errBlob->GetBufferPointer() : ""); timeEndPeriod(1); return 1; }

    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader>  ps;
    device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &vs);
    device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &ps);

    SubtitleAnalyzer subAnalyzer;
    if (!subAnalyzer.Init(device.Get(), hlslSrc))
    {
        LogMsg("[错误] SubtitleAnalyzer 多Pass分析管线初始化失败。\n");
        timeEndPeriod(1);
        return 1;
    }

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
    ID3D11Buffer* cbs[] = { cbuf.Get() };
    ctx->PSSetConstantBuffers(0, 1, cbs);
    ID3D11SamplerState* samps[] = { pointSamp.Get(), subAnalyzer.linearSamp.Get() };
    ctx->PSSetSamplers(0, 2, samps);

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
            if (st.debugTextMask) flags |= 8u;
            sp.modeFlags        = (float)flags;
            sp.invResX          = 1.0f / (float)width;
            sp.invResY          = 1.0f / (float)height;
            sp.colorBoostWeight = st.colorBoostWeight;
            sp.subtitleBoost    = st.subtitleBoost;
            sp.panelMaxNits     = st.panelMaxNits;
            memcpy(cbMap.pData, &sp, sizeof(sp));
            ctx->Unmap(cbuf.Get(), 0);
        }
    };

    // Unified clean render pipeline: adaptive ~60Hz 320x180 multi-pass subtitle analyzer -> full-res 1-pass HDR composite
    // Note: pixel-exact fontStroke still evaluates at full native FPS in PSMain; only the coarse 320x180 spatial region
    // envelope is refreshed at <=60Hz (every >=16ms or immediately on param/scene reset), cutting RT switches by ~80% on 240-360Hz displays.
    bool subMapValid = false;
    LARGE_INTEGER tLastSubRun{}, mainFreq{};
    QueryPerformanceFrequency(&mainFreq);

    auto renderFrame = [&](ID3D11ShaderResourceView* srcSrv, const AppState& snap, bool forceSubUpdate = false) -> bool {
        bool dirty = g_paramsDirty.load();
        uploadParamsIfNeeded(snap, DXGI_FORMAT_R16G16B16A16_FLOAT);
        ID3D11ShaderResourceView* textMapSrv = nullptr;
        bool ranSub = false;
        if (snap.subtitleBoost > 0.001f || snap.debugTextMask)
        {
            LARGE_INTEGER tNow{}; QueryPerformanceCounter(&tNow);
            if (!subMapValid || forceSubUpdate || dirty || QpcMs(tLastSubRun, tNow, mainFreq) >= 16.0)
            {
                subAnalyzer.Run(ctx.Get(), srcSrv);
                tLastSubRun = tNow;
                subMapValid = true;
                ranSub = true;
            }
            textMapSrv = subAnalyzer.srvEnv.Get();
        }
        else
        {
            subMapValid = false;
        }

        ctx->RSSetViewports(1, &vp);
        ID3D11RenderTargetView* rtvs[] = { rtv.Get() };
        ctx->OMSetRenderTargets(1, rtvs, nullptr);
        ctx->PSSetShader(ps.Get(), nullptr, 0);
        ID3D11ShaderResourceView* srvs[2] = { srcSrv, textMapSrv };
        ctx->PSSetShaderResources(0, 2, srvs);
        ctx->Draw(3, 0);
        ID3D11ShaderResourceView* nullS[2] = { nullptr, nullptr };
        ctx->PSSetShaderResources(0, 2, nullS);
        return ranSub;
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
                renderFrame(srv.Get(), snap);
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
    RegisterHotKey(hwnd, HK_SUB_DOWN,     MOD_CONTROL | MOD_ALT, '9');
    RegisterHotKey(hwnd, HK_SUB_UP,       MOD_CONTROL | MOD_ALT, '0');
    RegisterHotKey(hwnd, HK_DEBUG_MASK,   MOD_CONTROL | MOD_ALT, 'M');
    RegisterHotKey(hwnd, HK_RESET_PRESET, MOD_CONTROL | MOD_ALT, 'R');
    RegisterHotKey(hwnd, HK_TOGGLE_VSYNC, MOD_CONTROL | MOD_ALT, 'V');
    RegisterHotKey(hwnd, HK_TOGGLE_STATS, MOD_CONTROL | MOD_ALT, 'F');
    RegisterHotKey(hwnd, HK_QUIT,         MOD_CONTROL | MOD_ALT, 'Q');

    LogMsg("\n快捷键说明 (v3.0.0 60Hz自适应多Pass + 防抢占独立渲染线程，实时保存至 config.ini):\n");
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
    LogMsg("  Ctrl + Alt + 9 / 0      : 字幕/对话框文字精准提亮 subtitle_boost (±0.05, 含纯黑框控光补偿)\n");
    LogMsg("  Ctrl + Alt + M          : 开关字幕识别掩码预览 (青色高亮当前识别到的文字笔画)\n");
    LogMsg("  Ctrl + Alt + V          : 切换同步模式 (0:无阻塞直推[推荐] / 1:刷新率同步)\n");
    LogMsg("  Ctrl + Alt + F          : 开关帧率与四段延迟拆分统计 (wait/draw/pres/close)\n");
    LogMsg("  Ctrl + Alt + R          : 恢复当前预设默认值\n");
    LogMsg("  Ctrl + Alt + Q          : 退出程序\n\n");
    {
        std::lock_guard<std::mutex> lk(g_stateMtx);
        PrintStatusCopy(g_state);
    }

    // Dedicated render thread (ABOVE_NORMAL avoids starving game input/render threads while keeping zero UI jitter!)
    std::thread renderThread([&]() {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);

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
            subMapValid = false;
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
        LARGE_INTEGER freq{}, tPrev{}, tStatStart{}, tHiddenStart{};
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&tPrev);
        tStatStart = tPrev;
        std::vector<double> statDts;
        double maxWaitMs = 0.0, maxSysDtMs = 0.0, maxDrawMs = 0.0, maxPresMs = 0.0, maxCloseMs = 0.0;
        int statDropped = 0, statSpikes = 0, statSubRuns = 0;
        int64_t prevSysTime = 0;
        int emptyWaits = 0;
        bool wasHidden = true;

        auto resetStats = [&](LARGE_INTEGER now) {
            statDts.clear();
            maxWaitMs = maxSysDtMs = maxDrawMs = maxPresMs = maxCloseMs = 0.0;
            statDropped = statSpikes = statSubRuns = 0;
            prevSysTime = 0;
            emptyWaits = 0;
            tPrev = now;
            tStatStart = now;
        };

        while (g_running)
        {
            if (!g_wantOverlay.load())
            {
                LARGE_INTEGER tNow{}; QueryPerformanceCounter(&tNow);
                if (!wasHidden)
                {
                    tHiddenStart = tNow;
                    wasHidden = true;
                }
                if (overlayPostedShown)
                {
                    PostMessageW(hwnd, WM_APP_HIDE_OVERLAY, 0, 0);
                    overlayPostedShown = false;
                }
                // Stop WGC cleanly after 3s hidden so background desktop stays waste 0% DWM capture!
                if (captureClosed || (capturedHwnd && !IsWindow(capturedHwnd)) ||
                    (framePool && QpcMs(tHiddenStart, tNow, freq) >= 3000.0))
                {
                    stopWgc();
                }
                WaitForSingleObject(g_wakeRenderEvent, 50);
                QueryPerformanceCounter(&tNow);
                resetStats(tNow);
                continue;
            }

            if (wasHidden)
            {
                LARGE_INTEGER tNow{}; QueryPerformanceCounter(&tNow);
                // Drain any queued stale frames immediately upon Alt-Tab return
                if (framePool)
                {
                    while (true)
                    {
                        wgc::Direct3D11CaptureFrame stale{ nullptr };
                        try { stale = framePool.TryGetNextFrame(); } catch (...) { captureClosed = true; break; }
                        if (!stale) break;
                        stale.Close();
                    }
                }
                subMapValid = false;
                resetStats(tNow);
                wasHidden = false;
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
                LARGE_INTEGER tNow{}; QueryPerformanceCounter(&tNow);
                resetStats(tNow);
            }

            DWORD wr = WaitForMultipleObjects(2, waits, FALSE, 16);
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
                int64_t curSysTime = latest.SystemRelativeTime().count(); // 100ns ticks from DWM kernel
                auto csz = latest.ContentSize();
                auto surf = latest.Surface();
                auto acc = surf.as<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
                ComPtr<ID3D11Texture2D> tex;
                if (SUCCEEDED(acc->GetInterface(IID_PPV_ARGS(&tex))))
                {
                    ComPtr<ID3D11ShaderResourceView> srv;
                    if (SUCCEEDED(device->CreateShaderResourceView(tex.Get(), nullptr, &srv)))
                    {
                        bool ranSub = renderFrame(srv.Get(), snap, false);
                        if (ranSub) ++statSubRuns;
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
                            double dt    = QpcMs(tPrev, tC1, freq);
                            double wm    = QpcMs(tPrev, tW1, freq); // True total wait since previous frame end!
                            double dm    = QpcMs(tW1, tD1, freq);
                            double pm    = QpcMs(tD1, tP1, freq);
                            double cm    = QpcMs(tP1, tC1, freq);
                            double sysDt = (prevSysTime > 0) ? (double)(curSysTime - prevSysTime) / 10000.0 : 0.0;
                            if (dt < 500.0)
                            {
                                statDts.push_back(dt);
                                maxWaitMs  = std::max(maxWaitMs, wm);
                                maxSysDtMs = std::max(maxSysDtMs, sysDt);
                                maxDrawMs  = std::max(maxDrawMs, dm);
                                maxPresMs  = std::max(maxPresMs, pm);
                                maxCloseMs = std::max(maxCloseMs, cm);
                                if (dt >= 25.0) ++statSpikes;
                            }
                            tPrev = tC1;
                            prevSysTime = curSysTime;
                            emptyWaits = 0;

                            // Print aggregated 2s summary only (never spam 60Hz secondary monitor console per spike!)
                            if (QpcMs(tStatStart, tC1, freq) >= 2000.0 && !statDts.empty())
                            {
                                std::sort(statDts.begin(), statDts.end());
                                double p99 = statDts[std::min(statDts.size() - 1, (size_t)(statDts.size() * 0.99))];
                                double secs = std::max(QpcMs(tStatStart, tC1, freq) / 1000.0, 0.1);
                                LogMsg("[帧率] %.1f FPS (分析%.0fHz) | p99=%.1f max=%.1f (>25ms:%d) | waitMax=%.1f(内核sysDt=%.1f) draw=%.2f pres=%.1f close=%.2f | 丢弃=%d | Sync=%u\n",
                                    statDts.size() / secs, statSubRuns / secs, p99, statDts.back(), statSpikes,
                                    maxWaitMs, maxSysDtMs, maxDrawMs, maxPresMs, maxCloseMs, statDropped, snap.syncInterval);
                                statDts.clear();
                                maxWaitMs = maxSysDtMs = maxDrawMs = maxPresMs = maxCloseMs = 0.0;
                                statDropped = statSpikes = statSubRuns = 0;
                                tStatStart = tC1;
                            }
                        }
                        else
                        {
                            tPrev = tC1;
                            prevSysTime = curSysTime;
                            emptyWaits = 0;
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
                    subMapValid = false;
                    try { framePool.Recreate(winrtDev, wgd::DirectXPixelFormat::R16G16B16A16Float, 4, csz); }
                    catch (...) {}
                }
            }
            else
            {
                if (wr == WAIT_TIMEOUT) ++emptyWaits;
                if (g_paramsDirty.load() && heldPrevSrv && overlayPostedShown)
                {
                    // Instant hotkey refresh even on a static pause screen using heldPrevSrv!
                    renderFrame(heldPrevSrv.Get(), snap, true);
                    sc1->Present(snap.syncInterval, 0);
                }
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
