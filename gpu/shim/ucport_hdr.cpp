// SPDX-License-Identifier: GPL-2.0-or-later
#include "ucport_hdr.h"
#include "ucport_settings.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>

#ifdef _WIN32
#include <windows.h>
#include <dxgi1_6.h>
#endif

namespace UcHdr {

namespace {

std::atomic<bool> active{false};
std::atomic<float> display_peak{0.0f};

bool EnvOn(const char* name) {
    const char* env = std::getenv(name);
    return env && env[0] == '1';
}

#ifdef _WIN32
/// The window's monitor as Windows (DXGI) describes it. False when it was not found.
bool QueryMonitor(void* window, bool& hdr_on, float& peak_nits) {
    const HMONITOR monitor =
        MonitorFromWindow(static_cast<HWND>(window), MONITOR_DEFAULTTONEAREST);
    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) ||
        !factory) {
        return false;
    }
    bool found = false;
    IDXGIAdapter1* adapter = nullptr;
    for (UINT a = 0; !found && factory->EnumAdapters1(a, &adapter) == S_OK; ++a) {
        IDXGIOutput* output = nullptr;
        for (UINT o = 0; !found && adapter->EnumOutputs(o, &output) == S_OK; ++o) {
            IDXGIOutput6* output6 = nullptr;
            if (SUCCEEDED(output->QueryInterface(__uuidof(IDXGIOutput6),
                                                 reinterpret_cast<void**>(&output6))) &&
                output6) {
                DXGI_OUTPUT_DESC1 desc{};
                if (SUCCEEDED(output6->GetDesc1(&desc)) && desc.Monitor == monitor) {
                    found = true;
                    hdr_on = desc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
                    peak_nits = desc.MaxLuminance;
                }
                output6->Release();
            }
            output->Release();
        }
        adapter->Release();
    }
    factory->Release();
    return found;
}
#else
bool QueryMonitor(void*, bool&, float&) {
    return false;
}
#endif

struct Hable {
    float a, cb, de, b, df, ef, scale, gamma;
    bool valid;
};

Hable ReadHable(const float* c) {
    Hable h{c[17], c[18], c[19], c[20], c[21], c[22], c[23], c[35], true};
    for (const float v : {h.a, h.cb, h.de, h.b, h.df, h.ef, h.scale, h.gamma}) {
        h.valid &= std::isfinite(v);
    }
    h.valid = h.valid && h.a > 1e-6f && h.scale > 1e-3f && h.gamma > 0.05f && h.gamma < 20.0f &&
              h.b > 0.0f && h.df > 0.0f;
    return h;
}

double Eval(const Hable& h, double x) {
    const double num = x * (h.a * x + h.cb) + h.de;
    const double den = x * (h.a * x + h.b) + h.df;
    return h.scale * (num / den - h.ef);
}

} // namespace

bool Wanted() {
    return UcSettings::Get().startup_hdr;
}

void Configure(void* window, bool surface_has_hdr10) {
    active = false;
    if (!Wanted()) {
        return;
    }
    if (!surface_has_hdr10) {
        std::printf("HDR: off, SDR output - the graphics driver offers no HDR10 (BT.2020 PQ) "
                    "format for this window. Turn on HDR in Windows (Settings > System > Display "
                    "> Use HDR) and restart the game.\n");
        return;
    }
    bool windows_hdr = false;
    float peak = 0.0f;
    const bool found = window && QueryMonitor(window, windows_hdr, peak);
    if (found && peak > 0.0f) {
        display_peak = peak;
    }
    if (found && !windows_hdr && !EnvOn("UC_HDR_FORCE")) {
        std::printf("HDR: off, SDR output - Windows HDR is off for the display the game is on "
                    "(Settings > System > Display > Use HDR), then restart the game.\n");
        return;
    }
    active = true;
    const Params p = Current();
    std::printf("HDR: on - HDR10 swapchain (A2B10G10R10, BT.2020 PQ); Windows HDR %s, display "
                "peak %s%.0f nits; paper white %.0f nits, peak %.0f nits, highlights %d %%, SDR "
                "part shown as %s\n",
                found ? (windows_hdr ? "on" : "OFF (forced)") : "unknown (display not found)",
                display_peak.load() > 0.0f ? "" : "unknown, using ", display_peak.load() > 0.0f
                                                                        ? display_peak.load()
                                                                        : 1000.0f,
                p.paper_white, p.peak, UcSettings::Get().hdr_highlights.load(),
                p.gamma_22 ? "gamma 2.2" : "sRGB");
}

bool Active() {
    return active.load(std::memory_order_relaxed);
}

float DisplayPeakNits() {
    return display_peak.load(std::memory_order_relaxed);
}

Params Current() {
    const auto& s = UcSettings::Get();
    Params p{};
    p.paper_white = float(std::clamp(s.hdr_paper_white.load(std::memory_order_relaxed), 80, 500));
    const int peak = s.hdr_peak.load(std::memory_order_relaxed);
    const float display = DisplayPeakNits();
    p.peak = peak > 0 ? float(peak) : display > 0.0f ? std::clamp(display, 400.0f, 10000.0f)
                                                     : 1000.0f;
    p.peak = std::max(p.peak, p.paper_white);
    const int highlights = std::clamp(s.hdr_highlights.load(std::memory_order_relaxed), 0, 100);
    p.knee = 1.0f - 0.5f * float(highlights) / 100.0f;
    p.gamma_22 = s.hdr_gamma.load(std::memory_order_relaxed) == 0;
    p.view = s.hdr_view.load(std::memory_order_relaxed);
    return p;
}

bool MakeCurve(const float* c, const Params& params, Curve& out) {
    const Hable h = ReadHable(c);
    if (!h.valid) {
        return false;
    }
    // The knee and the peak are given for the final output; the curve works before the game's
    // gamma constant (1 in every capture).
    const double inv_gamma = 1.0 / h.gamma;
    const double yk = std::pow(double(params.knee), inv_gamma);
    const double peak = std::pow(double(params.peak / params.paper_white), inv_gamma);
    // The curve must reach the knee: its asymptote is scale * (1 - E/F).
    if (h.scale * (1.0 - h.ef) <= yk * 1.001) {
        return false;
    }
    // Inverse at the knee: (x(Ax + CB) + DE) = q (x(Ax + B) + DF), q = yk / scale + E/F.
    const double q = yk / h.scale + h.ef;
    const double qa = h.a * (1.0 - q);
    const double qb = h.cb - q * h.b;
    const double qc = h.de - q * h.df;
    const double disc = qb * qb - 4.0 * qa * qc;
    if (qa <= 0.0 || disc < 0.0) {
        return false;
    }
    const double xk = (-qb + std::sqrt(disc)) / (2.0 * qa);
    const double num = xk * (h.a * xk + h.cb) + h.de;
    const double den = xk * (h.a * xk + h.b) + h.df;
    const double slope = h.scale *
                         ((2.0 * h.a * xk + h.cb) * den - num * (2.0 * h.a * xk + h.b)) /
                         (den * den);
    if (!(xk > 0.0) || !(slope > 0.0) || !std::isfinite(xk) || !std::isfinite(slope)) {
        return false;
    }
    out = {float(xk), float(yk), float(slope), float(std::max(peak, yk))};
    return true;
}

float GameCurve(const float* c, float x) {
    return float(Eval(ReadHable(c), x));
}

float ExtendedCurve(const float* c, const Curve& curve, float x) {
    if (x <= curve.xk) {
        return GameCurve(c, x);
    }
    const double room = std::max(double(curve.peak) - curve.yk, 1e-4);
    return float(curve.yk + room * (1.0 - std::exp(-double(curve.slope) * (x - curve.xk) / room)));
}

} // namespace UcHdr
