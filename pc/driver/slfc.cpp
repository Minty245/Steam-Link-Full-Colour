// Steam Link Full Colour - SteamVR driver (driver_slfc.dll): full-colour HEVC for the Steam Frame.
// SPDX-License-Identifier: MIT
//
// The Frame's hardware decoder only decodes 4:2:0 HEVC, so the extra colour samples travel inside a taller 4:2:0
// picture (layouts: see "Picture geometry" below) and the headset's layer (Steam Link Pyrowave's Frame layer, v7.26+,
// full colour armed) rebuilds the full-colour picture for vrcompositor. Each picture carries an SEI marker with the
// layout. The colour comes from vrlink's RGB atlas (as in Steam Link Pyrowave), converted the way vrlink does it
// (BT.709 full range; 4:2:2 chroma with vrlink's 8-tap filter and luma adjustment).
//
// Hooking is the Steam Link Pyrowave backend's (pc/encoder/slp_nvenc_hook.cpp, same author/licence): patch
// driver_vrlink.dll's imports of NvEncodeAPICreateInstance / GetProcAddress / D3D11CreateDevice, then swap entries of
// the NVENC function list and ID3D11Device::CreateTexture2D (to find the atlas). Kill switch: %TEMP%\slfc_off
// (checked at SteamVR start). Does nothing while the Pyrowave backend is loaded.
// Settings: %LOCALAPPDATA%\SteamLinkFullColour\settings.txt. Log: %LOCALAPPDATA%\SteamLinkFullColour\logs\slfc.log

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <psapi.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <map>
#include <mutex>
#include <cmath>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "nvEncodeAPI.h"
#include "openvr_driver.h"
#include "vrlink_patch.h"

#ifndef SLFC_VERSION
#define SLFC_VERSION "dev"
#endif

// ---------------------------------------------------------------------------------------------------------------
// Log (from slp_nvenc_hook.cpp)
// ---------------------------------------------------------------------------------------------------------------
static std::mutex g_log_mutex;
static HANDLE g_log_file = INVALID_HANDLE_VALUE;

static void slfc_log(const char *fmt, ...)
{
	char buf[1200];
	SYSTEMTIME st;
	GetLocalTime(&st);
	int n = snprintf(buf, sizeof(buf), "%02d:%02d:%02d.%03d ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
	va_list ap;
	va_start(ap, fmt);
	n += vsnprintf(buf + n, sizeof(buf) - n - 2, fmt, ap);
	va_end(ap);
	if (n > (int)sizeof(buf) - 3) n = sizeof(buf) - 3;
	buf[n++] = '\r';
	buf[n++] = '\n';
	buf[n] = 0;
	OutputDebugStringA(buf);
	std::lock_guard<std::mutex> lk(g_log_mutex);
	if (g_log_file == INVALID_HANDLE_VALUE) {
		wchar_t dir[MAX_PATH];
		DWORD l = GetEnvironmentVariableW(L"LOCALAPPDATA", dir, MAX_PATH);
		if (!l || l > MAX_PATH - 60) return;
		wcscat(dir, L"\\SteamLinkFullColour");
		CreateDirectoryW(dir, nullptr);
		wcscat(dir, L"\\logs");
		CreateDirectoryW(dir, nullptr);
		wcscat(dir, L"\\slfc.log");
		g_log_file = CreateFileW(dir, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
		                         FILE_ATTRIBUTE_NORMAL, nullptr);
		if (g_log_file == INVALID_HANDLE_VALUE) return;
	}
	DWORD w = 0;
	WriteFile(g_log_file, buf, (DWORD)n, &w, nullptr);
}

static bool temp_flag(const char *name)
{
	char path[MAX_PATH + 64];
	DWORD n = GetTempPathA(MAX_PATH, path);
	if (!n || n >= MAX_PATH) return false;
	strcat(path, name);
	return GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES;
}

static bool pyrowave_present() { return GetModuleHandleW(L"SteamFramePyrowaveBackend.dll") != nullptr; }

static double now_ms()
{
	using namespace std::chrono;
	return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

// ---------------------------------------------------------------------------------------------------------------
// Settings: %LOCALAPPDATA%\SteamLinkFullColour\settings.txt, re-read about once a second
//   mode=422 | 444 | 444f | off   colour layout (default 422); 444f = 4:4:4 in the gaze insets only (0.4.0)
//   luma_adjust=1             4:2:2: Steam Link's luma adjustment for our horizontal chroma reconstruction
//   colour_qp=0               QP offset for the packed colour planes (positive = fewer bits for colour)
//   faster_recovery=0         0.4.0: Steam Link's pacing recovers 4x faster after a stall (vrlink_patch.h), live
//   no_slow_reset=0           0.4.0: no NVENC reset + keyframe when a submit takes over 10 ms (vrlink_patch.h), live
//   two_pass=0                0.4.0: NVENC two-pass rate control (quarter-resolution first pass), from the next stream
//   adaptive=0                0.4.0: SLFC's own adaptive quantisation (detail-based QP offsets in the QP map), live
//   adaptive_strength=1.0     0.4.0: its strength (0.2-3; x264-like scale: 1.0 = about 1 QP per 2x detail)
//   preset=0                  0.5.0: NVENC preset 1-7 instead of Steam Link's (P2); 0 = Steam Link's. Next stream
//   tuning=0                  0.5.0: ull / ll / hq instead of Steam Link's tuning; 0 = Steam Link's. Next stream
//   gpu_priority=0            0.5.0: GPU thread priority of Steam Link's D3D11 device, -7..7; 0 = leave it. Live
//   aq=0, aq_strength=0       0.4.0: NVENC spatial adaptive quantisation, strength 1-15 (0 = NVENC's auto), next stream
// ---------------------------------------------------------------------------------------------------------------
// Layout codes (the SEI marker's mode byte). 2 was 0.1.x's 4:4:4 (Cr split into left / right halves in the chroma
// planes); 0.2.0 sends 3, the tiled 4:4:4 (see ps_uv). Frame layer v7.32+ reads both. 0.4.0 adds 4: 4:4:4 in the
// gaze insets only, the wide views as Steam Link's own 4:2:0 (Frame layer v7.34+, Pyrowave Frame package 1.2.0+).
enum { kModeCopy = 0, kMode422 = 1, kMode444 = 3, kMode444f = 4 };
static const char *mode_name(int m)
{
	return m == kMode444f ? "4:4:4 in the gaze insets" : m == kMode444 ? "4:4:4" : m == kMode422 ? "4:2:2" : m == kModeCopy ? "copy" : "off";
}
struct Settings {
	int mode = kMode422; int luma_adjust = 1; int colour_qp = 0;
	int faster_recovery = 0, no_slow_reset = 0, two_pass = 0, aq = 0, aq_strength = 0;
	int adaptive = 0; float adaptive_strength = 1.0f;
	int preset = 0, tuning = 0, gpu_priority = 0;
};
static Settings g_set;

static void settings_poll()
{
	static double last = -1e9;
	static FILETIME last_wt = {};
	static bool had = false;
	double now = now_ms();
	if (now - last < 1000.0) return;
	last = now;
	wchar_t path[MAX_PATH];
	DWORD l = GetEnvironmentVariableW(L"LOCALAPPDATA", path, MAX_PATH);
	if (!l || l > MAX_PATH - 64) return;
	wcscat(path, L"\\SteamLinkFullColour\\settings.txt");
	WIN32_FILE_ATTRIBUTE_DATA fa;
	bool has = GetFileAttributesExW(path, GetFileExInfoStandard, &fa) != 0;
	if (has == had && (!has || CompareFileTime(&fa.ftLastWriteTime, &last_wt) == 0)) return;
	had = has;
	if (has) last_wt = fa.ftLastWriteTime;
	Settings s;
	if (has) {
		FILE *f = _wfopen(path, L"rb");
		char line[256];
		while (f && fgets(line, sizeof(line), f)) {
			char *eq = strchr(line, '=');
			if (!eq) continue;
			*eq = 0;
			char *k = line, *v = eq + 1;
			while (*k == ' ' || *k == '\t') k++;
			for (char *e = eq - 1; e >= k && (*e == ' ' || *e == '\t'); --e) *e = 0;
			while (*v == ' ' || *v == '\t') v++;
			if (!strcmp(k, "mode"))
				s.mode = !strncmp(v, "444f", 4) || !strncmp(v, "444F", 4) ? kMode444f : !strncmp(v, "444", 3) ? kMode444
				       : !strncmp(v, "off", 3) ? -1 : kMode422;
			else if (!strcmp(k, "luma_adjust")) s.luma_adjust = atoi(v) != 0;
			else if (!strcmp(k, "colour_qp") || !strcmp(k, "color_qp")) s.colour_qp = std::max(-10, std::min(20, atoi(v)));
			else if (!strcmp(k, "faster_recovery")) s.faster_recovery = atoi(v) != 0;
			else if (!strcmp(k, "no_slow_reset")) s.no_slow_reset = atoi(v) != 0;
			else if (!strcmp(k, "adaptive")) s.adaptive = atoi(v) != 0;
			else if (!strcmp(k, "preset")) { int n = atoi(v + (v[0] == 'p' || v[0] == 'P')); s.preset = n >= 1 && n <= 7 ? n : 0; }
			else if (!strcmp(k, "tuning")) s.tuning = !strncmp(v, "ull", 3) ? 3 : !strncmp(v, "ll", 2) ? 2 : !strncmp(v, "hq", 2) ? 1 : 0;
			else if (!strcmp(k, "gpu_priority")) s.gpu_priority = std::max(-7, std::min(7, atoi(v)));
			else if (!strcmp(k, "adaptive_strength")) s.adaptive_strength = std::max(0.2f, std::min(3.0f, (float)atof(v)));
			else if (!strcmp(k, "two_pass")) s.two_pass = atoi(v) != 0;
			else if (!strcmp(k, "aq")) s.aq = atoi(v) != 0;
			else if (!strcmp(k, "aq_strength")) s.aq_strength = std::max(0, std::min(15, atoi(v)));
		}
		if (f) fclose(f);
	}
	g_set = s;
	slfc_log("[SLFC] settings%s: mode %s, luma adjustment %s, colour QP offset %+d", has ? "" : " (no settings.txt: defaults)",
	         s.mode < 0 ? "off (stock 4:2:0)" : mode_name(s.mode), s.luma_adjust ? "on" : "off",
	         s.colour_qp);
	if (s.adaptive) slfc_log("[SLFC]   SLFC adaptive quantisation on, strength %.2f", s.adaptive_strength);
	if (s.preset || s.tuning || s.gpu_priority) {
		char pr[16], gp[16];
		snprintf(pr, sizeof(pr), s.preset ? "P%d" : "Steam Link's", s.preset);
		snprintf(gp, sizeof(gp), s.gpu_priority ? "%+d" : "unchanged", s.gpu_priority);
		slfc_log("[SLFC]   NVENC preset %s, tuning %s (both from the next stream), GPU priority %s", pr,
		         s.tuning == 3 ? "ultra-low latency" : s.tuning == 2 ? "low latency" : s.tuning == 1 ? "high quality" : "Steam Link's", gp);
	}
	if (s.faster_recovery || s.no_slow_reset || s.two_pass || s.aq)
		slfc_log("[SLFC]   faster recovery %s, no slow reset %s, two-pass %s, spatial AQ %s (strength %d; two-pass and AQ from the next stream)",
		         s.faster_recovery ? "on" : "off", s.no_slow_reset ? "on" : "off", s.two_pass ? "on" : "off",
		         s.aq ? "on" : "off", s.aq_strength);
}

// ---------------------------------------------------------------------------------------------------------------
// Picture geometry. The packed picture is a normal 4:2:0 picture W x Hp; vrlink's W x H picture sits on top.
//   4:2:2 (Hp = H + E, E >= H/3): luma top = Y'. Chroma planes top (W/2 x H/2) = the even rows of the 4:2:2 chroma
//     (so the top is also a plain 4:2:0 picture). The odd rows, side by side as O = [Cb odd | Cr odd] (W x H/2):
//     O rows 0..E-1 in the luma strip (rows H..H+E-1), O rows E..H/2-1 in the chroma planes below the top
//     (Cb rows -> Cb plane, Cr rows -> Cr plane, from chroma row H/2).
//   4:4:4 (Hp = 2H): luma top = Y', luma bottom = Cb (W x H), Cb plane = Cr's left half, Cr plane = Cr's right half.
//   4:4:4 in the insets (mode 4, Hp = 1.5H, needs H = 4W): the atlas is four W x W views; tiles 0 / 2 are the gaze
//     insets, 1 / 3 the wide views. Wide views: Steam Link's own Y' and 4:2:0 chroma. Each inset k (tile 2k) is
//     mode 3 on its own: its Cb in the luma strip (rows H + kW), Cr in 32x32 quarters in the chroma planes: top
//     quarters over the inset (chroma rows from tW/2), bottom quarters over its Cb block (chroma rows 2W + kW/2).
//   copy (fallback, no atlas): vrlink's own 4:2:0 picture on top, black below.
// 4:2:2 chroma sample i of a row sits between pixels 2i and 2i+1; the headset rebuilds a pixel's chroma linearly from
// the two nearest samples (3/4, 1/4), which the luma adjustment assumes.
// ---------------------------------------------------------------------------------------------------------------
static uint32_t packed_height(uint32_t h, int mode)
{
	if (mode == kMode444) return 2 * h;
	if (mode == kMode444f) return h + h / 2;
	return ((h + h / 3) + 15u) & ~15u;
}

static const uint32_t kFrameMaxHeight = 8192;   // the Frame's decoder (probe, 2026-11-15)

// In-band marker for the headset (SEI user_data_unregistered on every picture).
static const uint8_t kUuid[16] = {'S', 'L', 'F', 'C', '-', 'p', 'a', 'c', 'k', 'e', 'd', '-', 'v', '1', '.', '1'};

// ---------------------------------------------------------------------------------------------------------------
// NVENC originals
// ---------------------------------------------------------------------------------------------------------------
static std::atomic<FARPROC> g_orig_create{nullptr}, g_orig_gpa{nullptr}, g_orig_d3d{nullptr};
static PNVENCINITIALIZEENCODER g_init;
static PNVENCRECONFIGUREENCODER g_reconf;
static PNVENCENCODEPICTURE g_encode;
static PNVENCLOCKBITSTREAM g_lock;
static PNVENCREGISTERRESOURCE g_register;
static PNVENCUNREGISTERRESOURCE g_unregister;
static PNVENCMAPINPUTRESOURCE g_map;
static PNVENCUNMAPINPUTRESOURCE g_unmap;
static PNVENCDESTROYENCODER g_destroy;
static PNVENCGETLASTERROR g_lasterr;
static std::atomic<bool> g_active{false};   // decided when the function list is patched

// vrlink's input textures: registered -> mapped handle -> texture
struct VrTex { void *tex, *reg, *mapped; };
static std::mutex g_mx;
static std::vector<VrTex> g_vrtex;

// ---------------------------------------------------------------------------------------------------------------
// vrlink's RGB atlas (RGBA16F, W x 4W, gamma-encoded): found when vrlink creates it (as Steam Link Pyrowave does)
// ---------------------------------------------------------------------------------------------------------------
static std::atomic<ID3D11Texture2D *> g_atlas{nullptr};
static std::atomic<uint64_t> g_atlas_gen{0};
using PFN_CreateTex2D = HRESULT(STDMETHODCALLTYPE *)(ID3D11Device *, const D3D11_TEXTURE2D_DESC *,
                                                     const D3D11_SUBRESOURCE_DATA *, ID3D11Texture2D **);
static PFN_CreateTex2D g_orig_ct2d;

static HRESULT STDMETHODCALLTYPE hook_CreateTexture2D(ID3D11Device *d, const D3D11_TEXTURE2D_DESC *desc,
                                                      const D3D11_SUBRESOURCE_DATA *init, ID3D11Texture2D **out)
{
	HRESULT hr = g_orig_ct2d(d, desc, init, out);
	// vrlink's atlas: R16G16B16A16_FLOAT, height 4 x width, bind SRV|RTV only, no misc flags, one mip (Pyrowave v27)
	if (SUCCEEDED(hr) && desc && out && *out && desc->Width >= 256 && desc->Height == 4 * desc->Width &&
	    desc->Format == DXGI_FORMAT_R16G16B16A16_FLOAT && desc->MiscFlags == 0 &&
	    desc->BindFlags == (D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET) && desc->MipLevels <= 1 &&
	    desc->Usage == D3D11_USAGE_DEFAULT) {
		(*out)->AddRef();
		if (ID3D11Texture2D *old = g_atlas.exchange(*out)) old->Release();
		g_atlas_gen.fetch_add(1);
		slfc_log("[SLFC] vrlink's RGB atlas: %ux%u", desc->Width, desc->Height);
	}
	return hr;
}

static void precompile_shaders();   // 0.2.4

// Patches CreateTexture2D in the device's vtable (shared by all devices of the D3D11 runtime).
static void watch_device(ID3D11Device *dev, const char *how)
{
	void **vt = *reinterpret_cast<void ***>(dev);
	if (vt[5] == reinterpret_cast<void *>(hook_CreateTexture2D)) return;
	if (!g_orig_ct2d) g_orig_ct2d = reinterpret_cast<PFN_CreateTex2D>(vt[5]);
	DWORD old = 0;
	VirtualProtect(&vt[5], sizeof(void *), PAGE_READWRITE, &old);
	vt[5] = reinterpret_cast<void *>(hook_CreateTexture2D);
	VirtualProtect(&vt[5], sizeof(void *), old, &old);
	slfc_log("[SLFC] watching vrlink's D3D11 device for its RGB atlas (%s)", how);
	precompile_shaders();   // 0.2.4
}

using PFN_D3D11CreateDevice = HRESULT(WINAPI *)(IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL *,
                                                UINT, UINT, ID3D11Device **, D3D_FEATURE_LEVEL *, ID3D11DeviceContext **);
static HRESULT WINAPI hook_D3D11CreateDevice(IDXGIAdapter *adapter, D3D_DRIVER_TYPE dt, HMODULE sw, UINT flags,
                                             const D3D_FEATURE_LEVEL *fl, UINT nfl, UINT sdk, ID3D11Device **dev,
                                             D3D_FEATURE_LEVEL *outfl, ID3D11DeviceContext **ctx)
{
	auto orig = reinterpret_cast<PFN_D3D11CreateDevice>(g_orig_d3d.load());
	if (!orig) return E_FAIL;
	HRESULT hr = orig(adapter, dt, sw, flags, fl, nfl, sdk, dev, outfl, ctx);
	// ID3D11Device vtable slot 5 = CreateTexture2D (IUnknown 0-2, CreateBuffer 3, CreateTexture1D 4)
	if (SUCCEEDED(hr) && dev && *dev && !pyrowave_present()) watch_device(*dev, "from its creation");
	return hr;
}

// ---------------------------------------------------------------------------------------------------------------
// Our packed pictures (D3D11 on vrlink's device)
// ---------------------------------------------------------------------------------------------------------------
struct Slot {
	ID3D11Texture2D *tex = nullptr;
	ID3D11RenderTargetView *rtv_y = nullptr, *rtv_uv = nullptr;
	ID3D11ShaderResourceView *srv_y = nullptr;   // 0.4.0: luma for the adaptive-quantisation pass
	NV_ENC_REGISTERED_PTR reg = nullptr;
	NV_ENC_INPUT_PTR mapped = nullptr;
	NV_ENC_OUTPUT_PTR out = nullptr;   // bitstream buffer of the encode that uses it (unmapped when locked)
	uint64_t used_at = 0;
};

struct Gpu {
	ID3D11Device *dev = nullptr;
	ID3D11Device1 *dev1 = nullptr;
	ID3D11DeviceContext1 *ctx1 = nullptr;
	ID3D11Multithread *mt = nullptr;   // 0.2.5: the immediate context's lock (vrlink's other threads use the context too)
	ID3DDeviceContextState *state = nullptr;
	ID3D11VertexShader *vs = nullptr;
	ID3D11PixelShader *ps_c2 = nullptr, *ps_y = nullptr, *ps_uv = nullptr, *ps_y0 = nullptr, *ps_uv0 = nullptr;
	ID3D11Buffer *cb = nullptr;
	// fallback copy of vrlink's picture (no atlas)
	ID3D11Texture2D *src = nullptr;
	ID3D11ShaderResourceView *srv_y = nullptr, *srv_uv = nullptr;
	// 4:2:2 chroma, W/2 x H
	ID3D11Texture2D *c2 = nullptr;
	ID3D11RenderTargetView *c2_rtv = nullptr;
	ID3D11ShaderResourceView *c2_srv = nullptr;
	// atlas view
	ID3D11ShaderResourceView *atlas_srv = nullptr;
	ID3D11Texture2D *atlas_tex = nullptr;
	uint32_t atlas_w = 0, atlas_h = 0;
	uint32_t w = 0, h = 0, ph = 0;                // vrlink's size, our height (the larger of the two modes' heights)
	void *encoder = nullptr;                      // NVENC session our slots are registered with
	Slot slot[8];
	bool failed = false;
	// 0.4.0: adaptive quantisation. Per QP-map cell, the detail (log2 of the mean 8x8 luma variance) of the packed
	// picture, read back a frame or two later without waiting.
	ID3D11ComputeShader *cs_act = nullptr;
	ID3D11Buffer *act_cb = nullptr, *act_buf = nullptr, *act_stage[3] = {};
	ID3D11UnorderedAccessView *act_uav = nullptr;
	uint32_t act_cell = 0, act_cw = 0, act_ch = 0, act_ph = 0;   // layout of act_buf
	bool act_busy[3] = {}, act_failed = false;
	int act_next = 0;
};
static Gpu g;
static uint64_t g_frames = 0, g_packed = 0, g_fail = 0;
// The last reconfigure we changed: which session, vrlink's height, our mode and height. Pictures are only packed
// while the encoder is configured for exactly that.
static void *g_cfg_encoder = nullptr;
static uint32_t g_cfg_h = 0, g_cfg_ph = 0;
static int g_cfg_mode = -1, g_applied_mode = -1;
static double g_ms_sum = 0, g_ms_max = 0;

static const char kHlsl[] = R"(
cbuffer C : register(b0) { uint W, H, Hp, E; uint mode, ladj, pad0, pad1; };
Texture2D<float4> atlas : register(t0);
Texture2D<float2> c2    : register(t1);
Texture2D<float>  srcY  : register(t2);
Texture2D<float2> srcUV : register(t3);
static const float3 K = float3(0.2126, 0.7152, 0.0722);

float4 vs(uint id : SV_VertexID) : SV_Position
{
    float2 p = float2((id << 1) & 2, id & 2);
    return float4(p * float2(2, -2) + float2(-1, 1), 0, 1);
}

float3 rgb(int x, int y) { return saturate(atlas.Load(int3(x, y, 0)).rgb); }
// BT.709 full range, midpoint 0.5 (what vrlink's encode shaders do)
float2 cbcr(float3 c) { float y = dot(c, K); return saturate(float2((c.b - y) / 1.8556, (c.r - y) / 1.5748) + 0.5); }
float s2l(float x) { return x <= 0.04045 ? x / 12.92 : pow((x + 0.055) / 1.055, 2.4); }
float3 s2l3(float3 c) { return float3(s2l(c.r), s2l(c.g), s2l(c.b)); }
float2 C(int i, int y) { return c2.Load(int3(clamp(i, 0, int(W / 2) - 1), y, 0)); }

// 4:2:2 chroma: Steam Link's 8-tap filter (-9 -16 32 122 122 32 -16 -9)/258 on gamma-encoded RGB, horizontal only
float2 ps_c2(float4 p : SV_Position) : SV_Target
{
    static const float w[8] = {-9.0, -16.0, 32.0, 122.0, 122.0, 32.0, -16.0, -9.0};
    int i = int(p.x), y = int(p.y);
    float3 a = 0;
    [unroll] for (int k = 0; k < 8; k++) a += rgb(clamp(2 * i - 3 + k, 0, int(W) - 1), y) * w[k];
    return cbcr(a / 258.0);
}

// chroma the headset rebuilds at pixel x (linear between the two nearest samples)
float2 chroma_at(int x, int y)
{
    float t = (x - 0.5) * 0.5;
    int i0 = int(floor(t));
    return lerp(C(i0, y), C(i0 + 1, y), t - i0);
}

// Y' such that the rebuilt pixel has the source's linear luminance (Steam Link's luma adjustment, 12 steps)
float luma_adjust(float3 c, float2 cc)
{
    float target = dot(s2l3(c), K), lo = 0, hi = 1, cb = cc.x - 0.5, cr = cc.y - 0.5;
    [loop] for (int it = 0; it < 12; it++) {
        float m = 0.5 * (lo + hi);
        float r = m + 1.5748 * cr, b = m + 1.8556 * cb, g = (m - 0.2126 * r - 0.0722 * b) / 0.7152;
        if (dot(s2l3(saturate(float3(r, g, b))), K) < target) lo = m; else hi = m;
    }
    return 0.5 * (lo + hi);
}

float ps_y(float4 p : SV_Position) : SV_Target
{
    int x = int(p.x), yp = int(p.y);
    if (yp < int(H)) {
        if (mode == 4 && ((yp / int(W)) & 1)) return srcY.Load(int3(x, yp, 0));   // wide view: Steam Link's Y'
        float3 c = rgb(x, yp);
        return (mode == 1 && ladj != 0) ? luma_adjust(c, chroma_at(x, yp)) : dot(c, K);
    }
    int r = yp - int(H), hw = int(W / 2);
    if (mode == 1) return r < int(E) ? (x < hw ? C(x, 2 * r + 1).x : C(x - hw, 2 * r + 1).y) : 0.0;
    if (mode == 3) return r < int(H) ? cbcr(rgb(x, r)).x : 0.0;
    // mode 4: the strip holds inset k's Cb at rows kW..kW+W-1 (inset k = tile 2k, picture rows 2kW..)
    if (mode == 4) return r < 2 * int(W) ? cbcr(rgb(x, (r / int(W)) * 2 * int(W) + r % int(W))).x : 0.0;
    return 0.0;
}

float2 ps_uv(float4 p : SV_Position) : SV_Target
{
    int i = int(p.x), j = int(p.y), hh = int(H / 2);
    if (mode == 1) {
        if (j < hh) return C(i, 2 * j);
        int r = int(E) + (j - hh);
        return r < hh ? C(i, 2 * r + 1) : float2(0.5, 0.5);
    }
    // 4:4:4 (mode 3, tiled): HEVC gives a chroma sample the QP of the luma it sits on, and Steam Link's foveation QP
    // varies across the picture. Cr is cut into 64x64 blocks; each block's four 32x32 quarters go to the chroma
    // samples over that block: left quarters to the Cb plane, right to the Cr plane, top quarters to the planes' top
    // half (over Y), bottom quarters to their bottom half (over Cb, which is 1:1 with the picture). Every Cr pixel is
    // coded at its own area's QP, and each quarter stays a smooth piece of picture. (0.1.x split Cr into left / right
    // halves: central reds were coded at the QP of pixels twice as far out, i.e. noisy reds. x265 with a foveated QP
    // map: reds in the sharp area +1.4..5.8 dB, edges -1.5..2 dB, +2.5% size.) Needs W, H multiples of 64.
    if (mode == 3) {
        if (j >= int(H)) return float2(0.5, 0.5);
        bool top = j < hh;
        int jj = top ? j : j - hh;
        int x = (i & ~31) * 2 + (i & 31), y = (jj & ~31) * 2 + (jj & 31) + (top ? 0 : 32);
        return float2(cbcr(rgb(x, y)).y, cbcr(rgb(x + 32, y)).y);
    }
    // 4:4:4 in the gaze insets (mode 4): chroma rows 0..2W-1 lie over the picture (W/2 rows per view), 2W..3W-1 over
    // the insets' Cb blocks (W/2 rows per inset).
    if (mode == 4) {
        int hw = int(W / 2), x = (i & ~31) * 2 + (i & 31);
        if (j < 2 * int(W)) {
            int t = j / hw, jj = j - t * hw;
            if (t & 1) return srcUV.Load(int3(i, j, 0));   // wide view: Steam Link's chroma
            int y = t * int(W) + (jj & ~31) * 2 + (jj & 31);
            return float2(cbcr(rgb(x, y)).y, cbcr(rgb(x + 32, y)).y);
        }
        int q = j - 2 * int(W), k = q / hw, jj = q - k * hw;
        if (k > 1) return float2(0.5, 0.5);
        int y = 2 * k * int(W) + (jj & ~31) * 2 + (jj & 31) + 32;
        return float2(cbcr(rgb(x, y)).y, cbcr(rgb(x + 32, y)).y);
    }
    return float2(0.5, 0.5);
}

// 0.4.0 adaptive quantisation: one group per QP-map cell (16, 32 or 64 px); each thread takes one 8x8 patch of the
// packed luma and its variance (10-bit codes); the cell's value is log2(mean patch variance + 1). Patch variances
// rather than the whole cell's, so a smooth gradient counts as flat.
cbuffer A : register(b1) { uint AW, AH, cell, cw; };
Texture2D<float> pk : register(t4);
RWStructuredBuffer<float> act : register(u0);
groupshared float gv[64];
groupshared uint gn[64];
[numthreads(64, 1, 1)]
void cs_act(uint3 gid : SV_GroupID, uint t : SV_GroupIndex)
{
    uint n = cell / 8;
    float v = 0;
    uint ok = 0;
    if (t < n * n) {
        uint2 o = gid.xy * cell + uint2(t % n, t / n) * 8;
        if (o.x < AW && o.y < AH) {
            float s = 0, s2 = 0;
            for (uint y = 0; y < 8; ++y)
                for (uint x = 0; x < 8; ++x) {
                    float a = pk.Load(int3(min(o + uint2(x, y), uint2(AW - 1, AH - 1)), 0)) * 1023.0;
                    s += a; s2 += a * a;
                }
            v = max(s2 / 64.0 - (s / 64.0) * (s / 64.0), 0.0);
            ok = 1;
        }
    }
    gv[t] = v; gn[t] = ok;
    GroupMemoryBarrierWithGroupSync();
    if (t == 0) {
        float sum = 0; uint cnt = 0;
        for (uint i = 0; i < 64; ++i) { sum += gv[i]; cnt += gn[i]; }
        act[gid.y * cw + gid.x] = cnt ? log2(sum / cnt + 1.0) : 0.0;
    }
}

// fallback: vrlink's own picture on top, black below
float  ps_y0 (float4 p : SV_Position) : SV_Target { uint2 c = uint2(p.xy); return c.y < H ? srcY.Load(int3(c, 0)) : 0.0; }
float2 ps_uv0(float4 p : SV_Position) : SV_Target { uint2 c = uint2(p.xy); return c.y < H / 2 ? srcUV.Load(int3(c, 0)) : float2(0.5, 0.5); }
)";

template <typename T> static void rel(T *&p) { if (p) { p->Release(); p = nullptr; } }

static void release_slots(bool unregister)
{
	for (Slot &s : g.slot) {
		if (unregister && g.encoder) {
			if (s.mapped) g_unmap(g.encoder, s.mapped);
			if (s.reg) g_unregister(g.encoder, s.reg);
		}
		rel(s.rtv_y); rel(s.rtv_uv); rel(s.srv_y); rel(s.tex);
		s = Slot{};
	}
	rel(g.srv_y); rel(g.srv_uv); rel(g.src);
	rel(g.c2_rtv); rel(g.c2_srv); rel(g.c2);
	g.w = g.h = g.ph = 0;
	g.encoder = nullptr;
}

static bool compile_now(const char *entry, const char *target, ID3DBlob **out);

// 0.2.4: the shaders are compiled in the background as soon as vrlink's device is seen, not on the stream's first
// frame (that compile was most of a ~110 ms stall at stream start, while vrlink waited on its first encode)
static std::mutex g_sh_mx;
static std::map<std::string, ID3DBlob *> g_sh_cache;
static std::atomic<bool> g_sh_started{false};
static void precompile_shaders()
{
	if (g_sh_started.exchange(true)) return;
	std::thread([] {
		double t0 = now_ms();
		static const char *const ents[][2] = {{"vs", "vs_5_0"}, {"ps_c2", "ps_5_0"}, {"ps_y", "ps_5_0"},
		                                      {"ps_uv", "ps_5_0"}, {"ps_y0", "ps_5_0"}, {"ps_uv0", "ps_5_0"}};
		for (auto &e : ents) {
			ID3DBlob *b = nullptr;
			if (!compile_now(e[0], e[1], &b)) continue;
			std::lock_guard<std::mutex> lk(g_sh_mx);
			if (!g_sh_cache.count(e[0])) g_sh_cache[e[0]] = b; else rel(b);
		}
		slfc_log("[SLFC] shaders compiled ahead of the stream (%.0f ms)", now_ms() - t0);
	}).detach();
}

static bool compile(const char *entry, const char *target, ID3DBlob **out)
{
	{
		std::lock_guard<std::mutex> lk(g_sh_mx);
		auto it = g_sh_cache.find(entry);
		if (it != g_sh_cache.end()) { it->second->AddRef(); *out = it->second; return true; }
	}
	return compile_now(entry, target, out);
}

static bool compile_now(const char *entry, const char *target, ID3DBlob **out)
{
	static HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
	if (!dc) return false;
	auto fn = reinterpret_cast<pD3DCompile>(reinterpret_cast<void *>(GetProcAddress(dc, "D3DCompile")));
	if (!fn) return false;
	ID3DBlob *err = nullptr;
	HRESULT hr = fn(kHlsl, sizeof(kHlsl) - 1, "slfc", nullptr, nullptr, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
	                out, &err);
	if (FAILED(hr)) {
		slfc_log("[SLFC] shader %s failed: %s", entry, err ? (const char *)err->GetBufferPointer() : "?");
		rel(err);
		return false;
	}
	rel(err);
	return true;
}

static bool make_ps(const char *entry, ID3D11PixelShader **ps)
{
	ID3DBlob *b = nullptr;
	bool ok = compile(entry, "ps_5_0", &b) && SUCCEEDED(g.dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, ps));
	rel(b);
	return ok;
}

// Device-level objects (once per vrlink device).
// 0.5.0: GPU thread priority of Steam Link's D3D11 device (setting gpu_priority, -7..7). Its work (colour conversion,
// copies, our packing) waits behind the game when the GPU is busy; a higher priority lets it go first. 0 = leave it
// (or put back what it was). Windows may refuse values above 0 for a process without the "increase scheduling
// priority" right; the log says so.
static void gpu_priority_apply(ID3D11Device *dev)
{
	static int applied = 0, original = 0;
	static bool have_original = false, refused = false;
	const int want = g_set.gpu_priority;
	if (!dev || want == applied || (refused && want != 0)) return;
	IDXGIDevice *d = nullptr;
	if (FAILED(dev->QueryInterface(__uuidof(IDXGIDevice), (void **)&d))) return;
	INT before = 0;
	d->GetGPUThreadPriority(&before);
	if (!have_original) { original = before; have_original = true; }
	const int target = want ? want : original;
	HRESULT hr = d->SetGPUThreadPriority(target);
	INT after = before;
	d->GetGPUThreadPriority(&after);
	d->Release();
	if (SUCCEEDED(hr)) {
		applied = want;
		slfc_log("[SLFC] GPU priority of Steam Link's device: %d -> %d%s", before, after, want ? "" : " (its own)");
	} else {
		refused = true;
		slfc_log("[SLFC] GPU priority %+d refused by Windows (0x%08lx); left at %d", target, (unsigned long)hr, after);
	}
}

static bool init_device(ID3D11Device *dev)
{
	if (g.dev == dev && g.state) return true;
	if (g.dev) return false;   // a second device: not expected, stay out of it
	g.dev = dev;
	if (FAILED(dev->QueryInterface(__uuidof(ID3D11Device1), (void **)&g.dev1))) return false;
	ID3D11DeviceContext *ctx = nullptr;
	dev->GetImmediateContext(&ctx);
	HRESULT hr = ctx->QueryInterface(__uuidof(ID3D11DeviceContext1), (void **)&g.ctx1);
	// 0.2.5: hold the immediate context's lock while our state is swapped in, so a vrlink thread cannot issue calls on
	// the context in the middle of our work (a keyed-mutex / NVENC "device invalid" failure at stream start pointed at it)
	if (FAILED(ctx->QueryInterface(__uuidof(ID3D11Multithread), (void **)&g.mt))) g.mt = nullptr;
	ctx->Release();
	if (FAILED(hr)) return false;
	slfc_log("[SLFC] vrlink's immediate context: multithread protection %s", !g.mt ? "unknown (no ID3D11Multithread)"
	         : g.mt->GetMultithreadProtected() ? "on (its lock is held around our work)" : "off (its lock is still held around our work)");
	// Our own pipeline state: SwapDeviceContextState in and out, so vrlink's bindings are left exactly as they were.
	D3D_FEATURE_LEVEL fl = dev->GetFeatureLevel(), got;
	UINT flags = (dev->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED)
	                 ? D3D11_1_CREATE_DEVICE_CONTEXT_STATE_SINGLETHREADED : 0;
	if (FAILED(g.dev1->CreateDeviceContextState(flags, &fl, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device1), &got,
	                                            &g.state)))
		return false;
	ID3DBlob *b = nullptr;
	if (!compile("vs", "vs_5_0", &b) || FAILED(dev->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g.vs))) return false;
	rel(b);
	if (!make_ps("ps_c2", &g.ps_c2) || !make_ps("ps_y", &g.ps_y) || !make_ps("ps_uv", &g.ps_uv) || !make_ps("ps_y0", &g.ps_y0) ||
	    !make_ps("ps_uv0", &g.ps_uv0))
		return false;
	D3D11_BUFFER_DESC cd = {32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
	if (FAILED(dev->CreateBuffer(&cd, nullptr, &g.cb))) return false;
	slfc_log("[SLFC] D3D11 ready on vrlink's device (feature level 0x%x, context state flags 0x%x)", fl, flags);
	return true;
}

// Size-dependent objects + NVENC registration (per encoder session, size and packed height).
static bool init_size(void *encoder, uint32_t w, uint32_t h, uint32_t ph)
{
	if (g.encoder == encoder && g.w == w && g.h == h && g.ph == ph) return true;
	release_slots(g.encoder == encoder);
	D3D11_TEXTURE2D_DESC d = {};
	d.Width = w; d.Height = h; d.MipLevels = 1; d.ArraySize = 1; d.Format = DXGI_FORMAT_P010;
	d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	if (FAILED(g.dev->CreateTexture2D(&d, nullptr, &g.src))) { slfc_log("[SLFC] source copy texture failed"); return false; }
	D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
	sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; sd.Texture2D.MipLevels = 1;
	sd.Format = DXGI_FORMAT_R16_UNORM;
	if (FAILED(g.dev->CreateShaderResourceView(g.src, &sd, &g.srv_y))) { slfc_log("[SLFC] luma SRV failed"); return false; }
	sd.Format = DXGI_FORMAT_R16G16_UNORM;
	if (FAILED(g.dev->CreateShaderResourceView(g.src, &sd, &g.srv_uv))) { slfc_log("[SLFC] chroma SRV failed"); return false; }
	D3D11_TEXTURE2D_DESC cd = d;
	cd.Width = w / 2; cd.Format = DXGI_FORMAT_R16G16_UNORM; cd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
	if (FAILED(g.dev->CreateTexture2D(&cd, nullptr, &g.c2)) || FAILED(g.dev->CreateRenderTargetView(g.c2, nullptr, &g.c2_rtv)) ||
	    FAILED(g.dev->CreateShaderResourceView(g.c2, nullptr, &g.c2_srv))) {
		slfc_log("[SLFC] 4:2:2 chroma texture failed");
		return false;
	}
	d.Height = ph; d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;   // 0.4.0: read by the AQ pass
	for (Slot &s : g.slot) {
		if (FAILED(g.dev->CreateTexture2D(&d, nullptr, &s.tex))) { slfc_log("[SLFC] packed texture failed"); return false; }
		D3D11_RENDER_TARGET_VIEW_DESC rd = {};
		rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
		rd.Format = DXGI_FORMAT_R16_UNORM;
		if (FAILED(g.dev->CreateRenderTargetView(s.tex, &rd, &s.rtv_y))) { slfc_log("[SLFC] luma RTV failed"); return false; }
		rd.Format = DXGI_FORMAT_R16G16_UNORM;
		if (FAILED(g.dev->CreateRenderTargetView(s.tex, &rd, &s.rtv_uv))) { slfc_log("[SLFC] chroma RTV failed"); return false; }
		D3D11_SHADER_RESOURCE_VIEW_DESC yd = {};
		yd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; yd.Texture2D.MipLevels = 1; yd.Format = DXGI_FORMAT_R16_UNORM;
		if (FAILED(g.dev->CreateShaderResourceView(s.tex, &yd, &s.srv_y))) s.srv_y = nullptr;   // AQ just stays off
		NV_ENC_REGISTER_RESOURCE rr = {};
		rr.version = NV_ENC_REGISTER_RESOURCE_VER;
		rr.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
		rr.width = w; rr.height = ph;
		rr.resourceToRegister = s.tex;
		rr.bufferFormat = NV_ENC_BUFFER_FORMAT_YUV420_10BIT;
		rr.bufferUsage = NV_ENC_INPUT_IMAGE;
		NVENCSTATUS st = g_register(encoder, &rr);
		if (st != NV_ENC_SUCCESS) { slfc_log("[SLFC] NvEncRegisterResource (our %ux%u) failed: %d", w, ph, st); return false; }
		s.reg = rr.registeredResource;
	}
	g.encoder = encoder; g.w = w; g.h = h; g.ph = ph;
	slfc_log("[SLFC] packed pictures ready: vrlink's %ux%u -> %ux%u (%zu slots)", w, h, w, ph, sizeof(g.slot) / sizeof(g.slot[0]));
	return true;
}

// The atlas view; false if there is no atlas covering the picture.
static bool atlas_view(uint32_t w, uint32_t h)
{
	ID3D11Texture2D *a = g_atlas.load();
	if (!a) return false;
	if (a != g.atlas_tex) {
		rel(g.atlas_srv);
		g.atlas_tex = a;
		D3D11_TEXTURE2D_DESC d;
		a->GetDesc(&d);
		g.atlas_w = d.Width; g.atlas_h = d.Height;
		if (FAILED(g.dev->CreateShaderResourceView(a, nullptr, &g.atlas_srv))) { g.atlas_srv = nullptr; slfc_log("[SLFC] atlas SRV failed"); }
	}
	return g.atlas_srv && g.atlas_w >= w && g.atlas_h >= h;
}

static void draw(ID3D11RenderTargetView *rtv, ID3D11PixelShader *ps, uint32_t vw, uint32_t vh)
{
	D3D11_VIEWPORT vp = {0, 0, (float)vw, (float)vh, 0, 1};
	g.ctx1->RSSetViewports(1, &vp);
	g.ctx1->OMSetRenderTargets(1, &rtv, nullptr);
	g.ctx1->PSSetShader(ps, nullptr, 0);
	g.ctx1->Draw(3, 0);
	ID3D11RenderTargetView *none = nullptr;
	g.ctx1->OMSetRenderTargets(1, &none, nullptr);
}

// ---- 0.4.0 adaptive quantisation ----
static uint32_t g_aq_cell = 0;               // QP-map cell size of this frame (0 = no map from Steam Link: AQ off)
static struct {
	std::vector<float> e;                     // detail per cell, last frame read back
	uint32_t cell = 0, cw = 0, ch = 0, ph = 0;
	uint64_t frame = 0;
} g_act;

static bool aq_resources(uint32_t cell, uint32_t cw, uint32_t ch)
{
	if (g.act_failed) return false;
	if (!g.cs_act) {
		ID3DBlob *b = nullptr;
		bool ok = compile("cs_act", "cs_5_0", &b) && SUCCEEDED(g.dev->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g.cs_act));
		rel(b);
		D3D11_BUFFER_DESC cd = {16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
		if (!ok || FAILED(g.dev->CreateBuffer(&cd, nullptr, &g.act_cb))) {
			slfc_log("[SLFC] adaptive quantisation: compute shader unavailable - off");
			g.act_failed = true;
			return false;
		}
	}
	if (g.act_buf && g.act_cell == cell && g.act_cw == cw && g.act_ch == ch) return true;
	rel(g.act_uav); rel(g.act_buf);
	for (auto &st : g.act_stage) rel(st);
	for (bool &b : g.act_busy) b = false;
	D3D11_BUFFER_DESC bd = {};
	bd.ByteWidth = cw * ch * 4; bd.Usage = D3D11_USAGE_DEFAULT; bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
	bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED; bd.StructureByteStride = 4;
	D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
	ud.Format = DXGI_FORMAT_UNKNOWN; ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; ud.Buffer.NumElements = cw * ch;
	bool ok = SUCCEEDED(g.dev->CreateBuffer(&bd, nullptr, &g.act_buf)) && SUCCEEDED(g.dev->CreateUnorderedAccessView(g.act_buf, &ud, &g.act_uav));
	D3D11_BUFFER_DESC sd = {};
	sd.ByteWidth = cw * ch * 4; sd.Usage = D3D11_USAGE_STAGING; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	for (auto &st : g.act_stage) ok = ok && SUCCEEDED(g.dev->CreateBuffer(&sd, nullptr, &st));
	if (!ok) { slfc_log("[SLFC] adaptive quantisation: buffers failed - off"); g.act_failed = true; return false; }
	g.act_cell = cell; g.act_cw = cw; g.act_ch = ch;
	slfc_log("[SLFC] adaptive quantisation ready: %ux%u cells of %u px", cw, ch, cell);
	return true;
}

// With our state swapped in and the context lock held: collect a finished measurement (never waits), then measure
// this frame's packed luma.
static void aq_pass(Slot *s)
{
	if (!g_set.adaptive || !g_aq_cell || !s->srv_y) return;
	uint32_t c = g_aq_cell, cw = (g.w + c - 1) / c, ch = (g.ph + c - 1) / c;
	if (!aq_resources(c, cw, ch)) return;
	for (int k = 0; k < 3; ++k) {
		if (!g.act_busy[k]) continue;
		D3D11_MAPPED_SUBRESOURCE m;
		if (g.ctx1->Map(g.act_stage[k], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m) != S_OK) continue;
		g_act.e.assign(static_cast<const float *>(m.pData), static_cast<const float *>(m.pData) + cw * ch);
		g.ctx1->Unmap(g.act_stage[k], 0);
		g.act_busy[k] = false;
		g_act.cell = c; g_act.cw = cw; g_act.ch = ch; g_act.ph = g.act_ph; g_act.frame = g_frames;
	}
	int k = g.act_next;
	if (g.act_busy[k]) return;   // all three still in flight: skip measuring this frame
	uint32_t cb[4] = {g.w, g.ph, c, cw};
	g.ctx1->UpdateSubresource(g.act_cb, 0, nullptr, cb, 0, 0);
	g.ctx1->CSSetShader(g.cs_act, nullptr, 0);
	g.ctx1->CSSetConstantBuffers(1, 1, &g.act_cb);
	g.ctx1->CSSetShaderResources(4, 1, &s->srv_y);
	g.ctx1->CSSetUnorderedAccessViews(0, 1, &g.act_uav, nullptr);
	g.ctx1->Dispatch(cw, ch, 1);
	ID3D11ShaderResourceView *ns = nullptr;
	ID3D11UnorderedAccessView *nu = nullptr;
	g.ctx1->CSSetShaderResources(4, 1, &ns);
	g.ctx1->CSSetUnorderedAccessViews(0, 1, &nu, nullptr);
	g.ctx1->CopyResource(g.act_stage[k], g.act_buf);
	g.act_busy[k] = true;
	g.act_ph = g.ph;
	g.act_next = (k + 1) % 3;
}

// Add the offsets to a QP map of cw x ch cells (cell c). Mean-centred (bits move, the average QP stays), x264's
// variance AQ scale (about 1 QP per doubling of detail at strength 1), clamped to +-8. Where Steam Link's map already
// makes an area cheaper (foveation, delta > 0), flat areas get half the boost so the periphery stays cheap.
static void aq_apply(int8_t *map, const int8_t *vr, uint32_t c, uint32_t cw, uint32_t ch)
{
	if (!g_set.adaptive) return;
	if (g_act.cell != c || g_act.cw != cw || g_act.ch != ch || g_act.ph != g.ph || g_act.e.empty() || g_frames - g_act.frame > 8)
		return;   // nothing measured for this layout yet (first frames, or after a size change)
	// Cells with almost no detail (variance under ~1 code: the black area outside the lens view, padding) are left
	// alone and kept out of the average: they cost nearly nothing either way and would pull every real area worse.
	double sum = 0;
	size_t n = 0;
	for (float v : g_act.e) if (v >= 1.0f) { sum += v; n++; }
	if (!n) return;
	const float mean = (float)(sum / n), k = 1.0397f * g_set.adaptive_strength;
	for (uint32_t i = 0; i < cw * ch; ++i) {
		if (g_act.e[i] < 1.0f) continue;
		float d = k * (g_act.e[i] - mean);
		if (d < 0 && vr && vr[i] > 0) d *= 0.5f;
		int v = map[i] + (int)std::lround(std::max(-8.0f, std::min(8.0f, d)));
		map[i] = (int8_t)std::max(-51, std::min(51, v));
	}
}

// Fill a slot. Runs on vrlink's encoder thread with vrlink's immediate context. mode kModeCopy uses vrlink's picture.
static Slot *build(ID3D11Texture2D *vr, int mode)
{
	Slot *s = nullptr;
	for (Slot &c : g.slot) if (!c.mapped && (!s || c.used_at < s->used_at)) s = &c;
	if (!s) {   // all still mapped (should not happen): reuse the oldest
		for (Slot &c : g.slot) if (!s || c.used_at < s->used_at) s = &c;
		g_unmap(g.encoder, s->mapped); s->mapped = nullptr;
	}
	ID3DDeviceContextState *prev = nullptr;
	if (g.mt) g.mt->Enter();   // 0.2.5
	g.ctx1->SwapDeviceContextState(g.state, &prev);
	uint32_t e = g.ph - g.h;
	uint32_t cb[8] = {g.w, g.h, g.ph, e, (uint32_t)mode, (uint32_t)g_set.luma_adjust, 0, 0};
	g.ctx1->UpdateSubresource(g.cb, 0, nullptr, cb, 0, 0);
	g.ctx1->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	g.ctx1->VSSetShader(g.vs, nullptr, 0);
	g.ctx1->PSSetConstantBuffers(0, 1, &g.cb);
	if (mode == kModeCopy) {
		g.ctx1->CopyResource(g.src, vr);
		ID3D11ShaderResourceView *srvs[2] = {g.srv_y, g.srv_uv};
		g.ctx1->PSSetShaderResources(2, 2, srvs);
		draw(s->rtv_y, g.ps_y0, g.w, g.ph);
		draw(s->rtv_uv, g.ps_uv0, g.w / 2, g.ph / 2);
	} else {
		g.ctx1->PSSetShaderResources(0, 1, &g.atlas_srv);
		if (mode == kMode444f) {   // the wide views are Steam Link's own picture
			g.ctx1->CopyResource(g.src, vr);
			ID3D11ShaderResourceView *srvs[2] = {g.srv_y, g.srv_uv};
			g.ctx1->PSSetShaderResources(2, 2, srvs);
		}
		if (mode == kMode422) {
			draw(g.c2_rtv, g.ps_c2, g.w / 2, g.h);
			g.ctx1->PSSetShaderResources(1, 1, &g.c2_srv);
		}
		draw(s->rtv_y, g.ps_y, g.w, g.ph);
		draw(s->rtv_uv, g.ps_uv, g.w / 2, g.ph / 2);
	}
	ID3D11ShaderResourceView *nsrv[4] = {};
	g.ctx1->PSSetShaderResources(0, 4, nsrv);
	aq_pass(s);   // 0.4.0
	g.ctx1->SwapDeviceContextState(prev, nullptr);
	if (g.mt) g.mt->Leave();   // 0.2.5
	rel(prev);
	NV_ENC_MAP_INPUT_RESOURCE mr = {};
	mr.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
	mr.registeredResource = s->reg;
	NVENCSTATUS st = g_map(g.encoder, &mr);
	if (st != NV_ENC_SUCCESS) { slfc_log("[SLFC] NvEncMapInputResource failed: %d", st); return nullptr; }
	s->mapped = mr.mappedResource;
	s->used_at = g_frames;
	return s;
}

// ---------------------------------------------------------------------------------------------------------------
// NVENC hooks
// ---------------------------------------------------------------------------------------------------------------
// Sizes NVENC refused packed (at reconfigure or at an encode): left stock until the encoder is destroyed.
static struct { uint32_t w, h; } g_failed[16];
static bool size_failed(uint32_t w, uint32_t h)
{
	for (auto &f : g_failed) if (f.w == w && f.h == h) return true;
	return false;
}
static bool mark_failed(uint32_t w, uint32_t h)   // true the first time
{
	if (size_failed(w, h)) return false;
	static unsigned next;
	g_failed[next++ % 16] = {w, h};
	return true;
}
// 0.1.2: vrlink's own reconfigure for the current size (deep copy), to go back to its picture if a packed encode fails
static NV_ENC_RECONFIGURE_PARAMS g_vr_reconf;
static NV_ENC_CONFIG g_vr_cfg;
static bool g_vr_saved = false;

// The mode for a vrlink picture size: the setting, if the atlas covers the picture and the packed height fits.
static int mode_for(uint32_t w, uint32_t h, uint32_t max_h)
{
	int m = g_set.mode;
	if (m < 0) return -1;
	ID3D11Texture2D *a = g_atlas.load();
	if (!a) return -1;
	D3D11_TEXTURE2D_DESC d;
	a->GetDesc(&d);
	if (d.Width < w || d.Height < h) return -1;
	uint32_t lim = std::min(max_h ? max_h : kFrameMaxHeight, kFrameMaxHeight);
	if (m == kMode444f && (h != 4 * w || (w & 63) || packed_height(h, kMode444f) > lim)) m = kMode444;   // four square views
	if (m == kMode444 && (packed_height(h, kMode444) > lim || (w & 63) || (h & 63))) m = kMode422;   // tiles: 64x64
	if (packed_height(h, m) > lim) return -1;
	return m;
}

static const char *codec_name(const GUID &g)
{
	if (!memcmp(&g, &NV_ENC_CODEC_HEVC_GUID, sizeof(GUID))) return "HEVC";
	if (!memcmp(&g, &NV_ENC_CODEC_H264_GUID, sizeof(GUID))) return "H.264";
	return "other-codec";
}

// 0.2.3: vrlink's reconfigure parameters, for the log (a reconfigure that NVENC refuses with "Internal Error" at stream
// start left the encoder unusable: "Frame N not in expected state" in vrlink and a SteamVR restart)
// 0.2.4: vrlink reconfigures almost every frame to retune frame rate and bitrate; only the first one and those that
// change anything else are logged (at most 200 per process).
// 0.2.5: whether the GPU device behind vrlink's encoder was lost (driver reset / TDR) when NVENC starts failing
static void log_device_state(const char *when)
{
	static int n;
	if (n++ >= 3 || !g.dev) return;
	HRESULT hr = g.dev->GetDeviceRemovedReason();
	slfc_log("[SLFC] %s: vrlink's D3D11 device %s (0x%08lx)", when, hr == S_OK ? "is fine" : "was REMOVED", (unsigned long)hr);
}

static void log_reconf(const char *tag, const NV_ENC_RECONFIGURE_PARAMS *p)
{
	static int n;
	static uint64_t last_key[3] = {~0ull, ~0ull, ~0ull};
	const NV_ENC_INITIALIZE_PARAMS &ip = p->reInitEncodeParams;
	const NV_ENC_CONFIG *c = ip.encodeConfig;
	const uint64_t key[3] = {
	    (uint64_t)ip.encodeWidth << 48 ^ (uint64_t)ip.encodeHeight << 32 ^ (uint64_t)ip.darWidth << 16 ^ ip.darHeight,
	    (uint64_t)ip.maxEncodeWidth << 40 ^ (uint64_t)ip.maxEncodeHeight << 16 ^ ip.enableEncodeAsync << 3 ^ ip.enablePTD << 2 ^
	        p->resetEncoder << 1 ^ p->forceIDR,
	    c ? ((uint64_t)c->rcParams.rateControlMode << 56 ^ (uint64_t)c->gopLength << 24 ^ (uint64_t)(uint32_t)c->frameIntervalP << 16 ^
	         (uint64_t)c->encodeCodecConfig.hevcConfig.level << 8 ^ (uint64_t)c->rcParams.qpMapMode)
	      : 0};
	if (!memcmp(key, last_key, sizeof(key))) return;
	memcpy(last_key, key, sizeof(key));
	if (n++ >= 200) return;
	slfc_log("[SLFC] %s: %ux%u (dar %ux%u, max %ux%u) %u/%u fps, async %u, ptd %u, reset %u, idr %u%s", tag, ip.encodeWidth,
	         ip.encodeHeight, ip.darWidth, ip.darHeight, ip.maxEncodeWidth, ip.maxEncodeHeight, ip.frameRateNum,
	         ip.frameRateDen, ip.enableEncodeAsync, ip.enablePTD, p->resetEncoder, p->forceIDR, c ? "" : ", no config");
	if (c)
		slfc_log("[SLFC]   rc mode %d, avg %u, max %u, vbv %u/%u, gop %u, P interval %d, level %u, idr %u, qp map %d",
		         (int)c->rcParams.rateControlMode, c->rcParams.averageBitRate, c->rcParams.maxBitRate,
		         c->rcParams.vbvBufferSize, c->rcParams.vbvInitialDelay, c->gopLength, c->frameIntervalP,
		         c->encodeCodecConfig.hevcConfig.level, c->encodeCodecConfig.hevcConfig.idrPeriod, (int)c->rcParams.qpMapMode);
}

// 0.4.0: NVENC two-pass and spatial AQ (settings two_pass, aq, aq_strength), HEVC streams only. Latched when a
// stream starts (NVENC may refuse a rate-control change mid-stream) and put on every config of that stream.
// 0.5.0: also the preset and tuning (settings preset, tuning), the same way.
static struct { bool on; int two_pass, aq, aq_strength, preset, tuning; } g_rc;
static const GUID *preset_guid(int n)
{
	static const GUID *g[8] = {nullptr, &NV_ENC_PRESET_P1_GUID, &NV_ENC_PRESET_P2_GUID, &NV_ENC_PRESET_P3_GUID, &NV_ENC_PRESET_P4_GUID,
	                           &NV_ENC_PRESET_P5_GUID, &NV_ENC_PRESET_P6_GUID, &NV_ENC_PRESET_P7_GUID};
	return n >= 1 && n <= 7 ? g[n] : nullptr;
}
static const char *preset_name(const GUID &id)
{
	static const char *nm[8] = {"?", "P1", "P2", "P3", "P4", "P5", "P6", "P7"};
	for (int n = 1; n <= 7; ++n)
		if (!memcmp(&id, preset_guid(n), sizeof(GUID))) return nm[n];
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"   // only to name them in the log
	if (!memcmp(&id, &NV_ENC_PRESET_LOW_LATENCY_HQ_GUID, sizeof(GUID))) return "low-latency HQ (legacy)";
	if (!memcmp(&id, &NV_ENC_PRESET_LOW_LATENCY_HP_GUID, sizeof(GUID))) return "low-latency HP (legacy)";
#pragma GCC diagnostic pop
	return "other";
}
static const char *tuning_name(int t)
{
	return t == 3 ? "ultra-low latency" : t == 2 ? "low latency" : t == 1 ? "high quality" : t == 4 ? "lossless" : "undefined";
}
static bool rc_apply(NV_ENC_INITIALIZE_PARAMS &ip, NV_ENC_CONFIG &store)
{
	if (!g_rc.on || memcmp(&ip.encodeGUID, &NV_ENC_CODEC_HEVC_GUID, sizeof(GUID))) return false;
	bool changed = false;
	if (ip.encodeConfig && (g_rc.two_pass || g_rc.aq)) {
		if (ip.encodeConfig != &store) store = *ip.encodeConfig;
		if (g_rc.two_pass) store.rcParams.multiPass = NV_ENC_TWO_PASS_QUARTER_RESOLUTION;
		if (g_rc.aq) { store.rcParams.enableAQ = 1; store.rcParams.aqStrength = (uint32_t)g_rc.aq_strength; }
		ip.encodeConfig = &store;
		changed = true;
	}
	if (g_rc.preset) { ip.presetGUID = *preset_guid(g_rc.preset); changed = true; }
	if (g_rc.tuning) { ip.tuningInfo = (NV_ENC_TUNING_INFO)g_rc.tuning; changed = true; }
	return changed;
}

// 0.5.0: Steam Link's own encoder settings at stream start, for latency work
static void log_encoder_settings(const NV_ENC_INITIALIZE_PARAMS &ip)
{
	const NV_ENC_CONFIG *c = ip.encodeConfig;
	slfc_log("[SLFC] Steam Link's encoder: preset %s, tuning %s, async %u, ptd %u%s", preset_name(ip.presetGUID),
	         tuning_name((int)ip.tuningInfo), ip.enableEncodeAsync, ip.enablePTD, c ? "" : ", no config (preset defaults)");
	if (c)
		slfc_log("[SLFC]   rc mode %d, multi-pass %d, lookahead %u (depth %u), AQ %u/%u (strength %u), P interval %d, gop %u, "
		         "vbv %u bits, zero reorder delay %u (split-frame encoding: driver's automatic mode)",
		         (int)c->rcParams.rateControlMode, (int)c->rcParams.multiPass, c->rcParams.enableLookahead,
		         c->rcParams.lookaheadDepth, c->rcParams.enableAQ, c->rcParams.enableTemporalAQ, c->rcParams.aqStrength,
		         c->frameIntervalP, c->gopLength, c->rcParams.vbvBufferSize, c->rcParams.zeroReorderDelay);
}
// a reconfigure that would otherwise go to Steam Link's encoder as it is: same, plus two-pass / AQ when latched
static NVENCSTATUS reconf_rc(void *encoder, NV_ENC_RECONFIGURE_PARAMS *p)
{
	static NV_ENC_CONFIG cfg;
	if (!g_rc.on || !p || p->version != NV_ENC_RECONFIGURE_PARAMS_VER) return g_reconf(encoder, p);
	NV_ENC_RECONFIGURE_PARAMS q = *p;
	if (!rc_apply(q.reInitEncodeParams, cfg)) return g_reconf(encoder, p);
	return g_reconf(encoder, &q);
}

static NVENCSTATUS NVENCAPI hook_Reconfigure(void *encoder, NV_ENC_RECONFIGURE_PARAMS *p)
{
	if (!g_active.load() || g.failed || !p || p->version != NV_ENC_RECONFIGURE_PARAMS_VER)
		return reconf_rc(encoder, p);
	settings_poll();
	NV_ENC_RECONFIGURE_PARAMS q = *p;
	NV_ENC_INITIALIZE_PARAMS &ip = q.reInitEncodeParams;
	const uint32_t vh = ip.encodeHeight;
	// 0.2.1: only HEVC streams are packed (the layout, level and marker are HEVC's). H.264 (qaLink's H.264 mode, for
	// one) and anything else go to Steam Link untouched.
	const bool hevc = !memcmp(&ip.encodeGUID, &NV_ENC_CODEC_HEVC_GUID, sizeof(GUID));
	if (!hevc) {
		static int told;
		if (told++ < 3) slfc_log("[SLFC] %ux%u %s stream: left as it is (full colour is HEVC only)", ip.encodeWidth, vh,
		                         codec_name(ip.encodeGUID));
		g_cfg_encoder = nullptr;
		g_applied_mode = -1;
		return reconf_rc(encoder, p);
	}
	int mode = (vh && !size_failed(ip.encodeWidth, vh)) ? mode_for(ip.encodeWidth, vh, ip.maxEncodeHeight) : -1;
	if (mode < 0) {
		if (g_cfg_encoder == encoder && g_applied_mode >= 0) {
			slfc_log("[SLFC] %ux%u: stock 4:2:0 picture", ip.encodeWidth, vh);
			q.resetEncoder = 1; q.forceIDR = 1;   // back to vrlink's size
		}
		g_cfg_encoder = nullptr;
		g_applied_mode = -1;
		NVENCSTATUS r = reconf_rc(encoder, &q);
		return r;
	}
	g_vr_reconf = *p;
	g_vr_saved = false;
	if (p->reInitEncodeParams.encodeConfig) {
		g_vr_cfg = *p->reInitEncodeParams.encodeConfig;
		g_vr_reconf.reInitEncodeParams.encodeConfig = &g_vr_cfg;
		g_vr_saved = true;
	}
	uint32_t ph = packed_height(vh, mode);
	static uint32_t logged_key = 0;
	if (logged_key != (ip.encodeWidth << 16 ^ vh ^ (uint32_t)mode << 30)) {
		logged_key = ip.encodeWidth << 16 ^ vh ^ (uint32_t)mode << 30;
		slfc_log("[SLFC] reconfigure %ux%u -> %ux%u, %s", ip.encodeWidth, vh, ip.encodeWidth, ph, mode_name(mode));
	}
	if (ip.darHeight == vh) ip.darHeight = ph;
	ip.encodeHeight = ph;
	// HEVC level: vrlink's is chosen for its own picture. A taller one can exceed both the level's picture size
	// (MaxLumaPs, 0.0.1: 1344x7168) and its sample rate at Steam Link's frame rate (0.1.0: 1280x6832 and 960x7680 at
	// 4:2:2 / 4:4:4 failed with "Invalid Level" although under MaxLumaPs). NVENC picks the level for every packed
	// picture (copy of vrlink's config, theirs untouched); the Frame decodes up to level 6.2.
	static NV_ENC_CONFIG cfg;
	if (ip.encodeConfig) {
		cfg = *ip.encodeConfig;
		cfg.encodeCodecConfig.hevcConfig.level = NV_ENC_LEVEL_AUTOSELECT;
		ip.encodeConfig = &cfg;
		rc_apply(ip, cfg);
	}
	// a layout change mid-stream: new sequence (the size changes) and a keyframe
	if (g_cfg_encoder == encoder && (g_applied_mode != mode || g_cfg_ph != ph)) { q.resetEncoder = 1; q.forceIDR = 1; }
	const bool was_packed = g_cfg_encoder == encoder && g_applied_mode >= 0;
	log_reconf("vrlink reconfigure", p);
	NVENCSTATUS r = g_reconf(encoder, &q);
	if (r != NV_ENC_SUCCESS && !(q.resetEncoder && q.forceIDR)) {
		// 0.2.3: once more as a fresh sequence (reset + keyframe) before giving up on the packed picture
		const char *e1 = g_lasterr ? g_lasterr(encoder) : "?";
		slfc_log("[SLFC] packed reconfigure %ux%u refused (%d: %s); trying again with an encoder reset", ip.encodeWidth, ph, r, e1);
		log_device_state("reconfigure refused");
		q.resetEncoder = 1; q.forceIDR = 1;
		r = g_reconf(encoder, &q);
		if (r == NV_ENC_SUCCESS) slfc_log("[SLFC] packed reconfigure %ux%u: ok after the reset", ip.encodeWidth, ph);
	}
	if (r == NV_ENC_SUCCESS) {
		g_cfg_encoder = encoder; g_cfg_h = vh; g_cfg_ph = ph; g_cfg_mode = mode; g_applied_mode = mode;
		return r;
	}
	// this size stays stock (vrlink's own reconfigure); other sizes are tried again
	if (mark_failed(ip.encodeWidth, vh)) {
		slfc_log("[SLFC] reconfigure to %ux%u failed (%d: %s): stock picture at this size", ip.encodeWidth, ph, r,
		         g_lasterr ? g_lasterr(encoder) : "?");
	}
	g_cfg_encoder = nullptr;
	g_applied_mode = -1;
	// 0.2.3: the encoder may still be at the packed size from before: back to vrlink's size as a new sequence
	NV_ENC_RECONFIGURE_PARAMS b = *p;
	if (was_packed) { b.resetEncoder = 1; b.forceIDR = 1; }
	NVENCSTATUS rs = reconf_rc(encoder, &b);
	slfc_log("[SLFC] back to Steam Link's own %ux%u%s: %s (%d%s%s)", ip.encodeWidth, vh, was_packed ? " (reset)" : "",
	         rs == NV_ENC_SUCCESS ? "ok" : "FAILED - the stream will likely stop", rs, rs == NV_ENC_SUCCESS ? "" : ": ",
	         rs == NV_ENC_SUCCESS ? "" : (g_lasterr ? g_lasterr(encoder) : "?"));
	return rs;
}

// 0.4.0: the cell size of Steam Link's QP map for this picture (16, 32 or 64), 0 if it sent none
static uint32_t qmap_cell(const NV_ENC_PIC_PARAMS *p)
{
	if (!p->qpDeltaMap || !p->qpDeltaMapSize) return 0;
	for (uint32_t c : {16u, 32u, 64u})
		if (((p->inputWidth + c - 1) / c) * ((p->inputHeight + c - 1) / c) == p->qpDeltaMapSize) return c;
	return 0;
}

// QP delta map for the packed picture: every row takes the value of the source pixel its contents come from, so
// Steam Link's foveation applies to the colour planes too; colour_qp is added on the colour rows.
static std::vector<int8_t> g_qmap;
static bool packed_qmap(const NV_ENC_PIC_PARAMS *p, int mode, NV_ENC_PIC_PARAMS *q)
{
	if (!p->qpDeltaMap || !p->qpDeltaMapSize) return false;
	for (uint32_t c : {16u, 32u, 64u}) {
		uint32_t cw = (p->inputWidth + c - 1) / c, ch = (p->inputHeight + c - 1) / c;
		if (cw * ch != p->qpDeltaMapSize) continue;
		uint32_t tch = (g.ph + c - 1) / c;
		g_qmap.assign((size_t)cw * tch, 0);
		memcpy(g_qmap.data(), p->qpDeltaMap, p->qpDeltaMapSize);
		for (uint32_t ry = ch; ry < tch; ++ry)
			for (uint32_t rx = 0; rx < cw; ++rx) {
				uint32_t py = ry * c + c / 2, px = rx * c + c / 2, sx = px, sy = 0;
				if (py < g.h) continue;
				uint32_t r = py - g.h;
				if (mode == kMode444) sy = r;
				else if (mode == kMode444f) sy = (r / g.w) * 2 * g.w + r % g.w;   // the inset the Cb block belongs to
				else if (mode == kMode422) { sy = 2 * r + 1; sx = (px % (g.w / 2)) * 2; }
				else continue;
				sy = std::min(sy, g.h - 1); sx = std::min(sx, g.w - 1);
				int v = p->qpDeltaMap[(sy / c) * cw + sx / c] + g_set.colour_qp;
				g_qmap[(size_t)ry * cw + rx] = (int8_t)std::max(-51, std::min(51, v));
			}
		if (g_set.adaptive) {   // 0.4.0
			static std::vector<int8_t> base;
			base = g_qmap;
			aq_apply(g_qmap.data(), base.data(), c, cw, tch);
		}
		q->qpDeltaMap = g_qmap.data();
		q->qpDeltaMapSize = (uint32_t)g_qmap.size();
		return true;
	}
	return false;
}

// Once per picture size: does our luma (from the atlas) line up with vrlink's own picture? Both are copied to the CPU a
// few frames apart from the encode (no stall: the maps are polled), compared on the top W x H. A mismatch (the atlas
// does not hold the picture 1:1, e.g. after a mid-stream size change) switches that size to vrlink's own 4:2:0 picture.
static struct {
	uint32_t w = 0, h = 0, ph = 0;
	int stage = 0;               // 0 waiting, 1 copies queued, 2 done
	uint64_t at = 0;
	ID3D11Texture2D *vr = nullptr, *ours = nullptr;
	uint32_t bad_w = 0, bad_h = 0;
} g_chk;

static void check_alignment(ID3D11Texture2D *vr, Slot *s, int mode)
{
	if (mode == kModeCopy) return;
	if (g_chk.w != g.w || g_chk.h != g.h || g_chk.ph != g.ph) {
		rel(g_chk.vr); rel(g_chk.ours);
		g_chk.w = g.w; g_chk.h = g.h; g_chk.ph = g.ph; g_chk.stage = 0; g_chk.at = g_frames;
	}
	if (g_chk.stage == 0 && g_frames - g_chk.at >= 120) {
		D3D11_TEXTURE2D_DESC d = {};
		d.Width = g.w; d.Height = g.h; d.MipLevels = 1; d.ArraySize = 1; d.Format = DXGI_FORMAT_P010;
		d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_STAGING; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		bool ok = SUCCEEDED(g.dev->CreateTexture2D(&d, nullptr, &g_chk.vr));
		d.Height = g.ph;
		ok = ok && SUCCEEDED(g.dev->CreateTexture2D(&d, nullptr, &g_chk.ours));
		if (!ok) { g_chk.stage = 2; return; }
		if (g.mt) g.mt->Enter();   // 0.2.5
		g.ctx1->CopyResource(g_chk.vr, vr);
		g.ctx1->CopyResource(g_chk.ours, s->tex);
		if (g.mt) g.mt->Leave();
		g_chk.stage = 1;
		return;
	}
	if (g_chk.stage != 1) return;
	D3D11_MAPPED_SUBRESOURCE a, b;
	if (g.mt) g.mt->Enter();   // 0.2.5
	if (FAILED(g.ctx1->Map(g_chk.vr, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &a))) { if (g.mt) g.mt->Leave(); return; }
	if (FAILED(g.ctx1->Map(g_chk.ours, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &b))) {
		g.ctx1->Unmap(g_chk.vr, 0);
		if (g.mt) g.mt->Leave();
		return;
	}
	double sum = 0;
	uint64_t n = 0;
	for (uint32_t y = 0; y < g.h; y += 2) {
		auto ra = reinterpret_cast<const uint16_t *>(static_cast<const uint8_t *>(a.pData) + (size_t)y * a.RowPitch);
		auto rb = reinterpret_cast<const uint16_t *>(static_cast<const uint8_t *>(b.pData) + (size_t)y * b.RowPitch);
		for (uint32_t x = 0; x < g.w; x += 2, ++n) sum += std::abs((int)(ra[x] >> 6) - (int)(rb[x] >> 6));
	}
	g.ctx1->Unmap(g_chk.vr, 0);
	g.ctx1->Unmap(g_chk.ours, 0);
	if (g.mt) g.mt->Leave();
	rel(g_chk.vr); rel(g_chk.ours);
	g_chk.stage = 2;
	double mae = n ? sum / (double)n : 0;
	bool bad = mae > 12.0;   // of 1023; a real offset or scale gives tens, conversion differences about 1
	slfc_log("[SLFC] check at %ux%u: our luma vs Steam Link's differs by %.2f of 1023 on average -> %s", g.w, g.h, mae,
	         bad ? "NOT aligned: Steam Link's own 4:2:0 picture at this size" : "aligned");
	if (bad) { g_chk.bad_w = g.w; g_chk.bad_h = g.h; }
}

static NVENCSTATUS NVENCAPI hook_Encode(void *encoder, NV_ENC_PIC_PARAMS *p)
{
	// 0.4.0: Steam Link pacing patches, switched live (runs on Steam Link's encode thread, which runs the patched code)
	settings_poll();
	vrl_patch::set(vrl_patch::kFasterRecovery, g_set.faster_recovery != 0, slfc_log);
	vrl_patch::set(vrl_patch::kNoSlowReset, g_set.no_slow_reset != 0, slfc_log);
	// The atlas watch is normally set up when vrlink creates its device; if that happened before this driver was
	// ready, set it up now (the atlas of the next stream will be found).
	if (!g_orig_ct2d && g_active.load() && p && p->inputBuffer && !pyrowave_present()) {
		void *vr = nullptr;
		{
			std::lock_guard<std::mutex> lk(g_mx);
			for (auto &t : g_vrtex) if (t.mapped == p->inputBuffer) { vr = t.tex; break; }
		}
		if (vr) {
			ID3D11Device *dev = nullptr;
			static_cast<ID3D11Texture2D *>(vr)->GetDevice(&dev);
			if (dev) {
				watch_device(dev, "late: no full colour until the stream restarts");
				dev->Release();
			}
		}
	}
	if (!g_active.load() || g.failed || !p || p->version != NV_ENC_PIC_PARAMS_VER || !p->inputBuffer || !p->inputHeight ||
	    g_cfg_encoder != encoder || g_cfg_h != p->inputHeight) {
		NVENCSTATUS rs = g_encode(encoder, p);
		if (rs != NV_ENC_SUCCESS && rs != NV_ENC_ERR_NEED_MORE_INPUT) {   // 0.2.3: stock encodes that fail
			static int n;
			if (n++ < 10)
				slfc_log("[SLFC] Steam Link's own encode %ux%u failed (%d: %s)", p ? p->inputWidth : 0, p ? p->inputHeight : 0, rs,
				         g_lasterr ? g_lasterr(encoder) : "?");
			log_device_state("encode failed");
		}
		return rs;
	}
	double t0 = now_ms();
	g_frames++;
	void *vr = nullptr;
	{
		std::lock_guard<std::mutex> lk(g_mx);
		for (auto &t : g_vrtex) if (t.mapped == p->inputBuffer) { vr = t.tex; break; }
	}
	int mode = g_cfg_mode;
	Slot *s = nullptr;
	if (vr && p->bufferFmt == NV_ENC_BUFFER_FORMAT_YUV420_10BIT) {
		ID3D11Device *dev = nullptr;
		static_cast<ID3D11Texture2D *>(vr)->GetDevice(&dev);
		const bool first = !g.state || g.encoder != encoder || g.ph != g_cfg_ph;   // 0.2.4: time the setup
		const double ts = now_ms();
		bool ok = dev && init_device(dev);
		if (ok) gpu_priority_apply(dev);   // 0.5.0
		const double td = now_ms();
		ok = ok && init_size(encoder, p->inputWidth, p->inputHeight, g_cfg_ph);
		if (first) slfc_log("[SLFC] setup on the first packed frame: device %.1f ms, pictures %.1f ms", td - ts, now_ms() - td);
		if (dev) dev->Release();
		if (ok && !atlas_view(p->inputWidth, p->inputHeight)) {
			static int warned;
			if (warned++ < 3)
				slfc_log("[SLFC] no RGB atlas for %ux%u: Steam Link's own 4:2:0 picture this frame", p->inputWidth, p->inputHeight);
			mode = kModeCopy;
		}
		if (ok && g_chk.bad_w == p->inputWidth && g_chk.bad_h == p->inputHeight) mode = kModeCopy;
		g_aq_cell = qmap_cell(p);   // 0.4.0
		if (g_set.adaptive && !g_aq_cell) {
			static bool told;
			if (!told) { told = true; slfc_log("[SLFC] adaptive quantisation: Steam Link sent no QP map, so it has nothing to add to - off"); }
		}
		if (ok) s = build(static_cast<ID3D11Texture2D *>(vr), mode);
		if (s) check_alignment(static_cast<ID3D11Texture2D *>(vr), s, mode);
	}
	if (!s) {
		// No packed picture (0.2.1 log: 8-bit NV12 input, format 0x1, from a stream that isn't 10-bit). The encoder is
		// set to the packed size, so 0.2.2 puts it back to vrlink's own parameters now (reset + keyframe) and leaves
		// the rest of this stream alone, instead of waiting for vrlink's next reconfigure.
		NVENCSTATUS rr = NV_ENC_ERR_INVALID_CALL;
		if (g_vr_saved) {
			NV_ENC_RECONFIGURE_PARAMS b = g_vr_reconf;
			b.resetEncoder = 1; b.forceIDR = 1;
			rr = g_reconf(encoder, &b);
		}
		if (g_fail++ < 5)
			slfc_log("[SLFC] could not build the packed picture (texture %s, %s); back to Steam Link's own picture (%s), "
			         "stock for the rest of this stream", vr ? "found" : "NOT found",
			         p->bufferFmt == NV_ENC_BUFFER_FORMAT_NV12 ? "8-bit NV12 input: full colour needs 10-bit" : "unexpected input format",
			         rr == NV_ENC_SUCCESS ? "done" : "reconfigure failed");
		g_cfg_encoder = nullptr;
		g_applied_mode = -1;
		g.failed = true;
		return g_encode(encoder, p);
	}
	NV_ENC_PIC_PARAMS q = *p;
	q.inputBuffer = s->mapped;
	q.inputHeight = g.ph;
	q.inputPitch = 0;
	if (!packed_qmap(p, mode, &q)) { q.qpDeltaMap = nullptr; q.qpDeltaMapSize = 0; }
	// marker for the headset: layout and sizes
	static uint8_t sei[28];
	memcpy(sei, kUuid, 16);
	sei[16] = (uint8_t)mode;
	sei[17] = (uint8_t)g_set.luma_adjust;
	const uint16_t f[5] = {(uint16_t)g.w, (uint16_t)g.h, (uint16_t)g.ph, (uint16_t)(g.ph - g.h), 0x5a5a};
	memcpy(sei + 18, f, sizeof(f));
	static std::vector<NV_ENC_SEI_PAYLOAD> seis;
	seis.clear();
	const NV_ENC_PIC_PARAMS_HEVC &hv = p->codecPicParams.hevcPicParams;
	for (uint32_t i = 0; hv.seiPayloadArray && i < hv.seiPayloadArrayCnt; ++i) seis.push_back(hv.seiPayloadArray[i]);
	seis.push_back({sizeof(sei), 5, sei});
	q.codecPicParams.hevcPicParams.seiPayloadArray = seis.data();
	q.codecPicParams.hevcPicParams.seiPayloadArrayCnt = (uint32_t)seis.size();
	s->out = p->outputBitstream;
	NVENCSTATUS r = g_encode(encoder, &q);
	double dt = now_ms() - t0;
	g_packed++; g_ms_sum += dt; g_ms_max = std::max(g_ms_max, dt);
	if (r != NV_ENC_SUCCESS && r != NV_ENC_ERR_NEED_MORE_INPUT) {
		// 0.1.2: NVENC took the packed size at reconfigure but refuses to encode it (0.1.0 at 1024x8192 after 704 wide:
		// 4; Steam Link then failed to free its buffers and stopped the stream). Back to vrlink's own picture for this
		// size, and this frame encoded as vrlink sent it, so Steam Link never sees the failure.
		const uint32_t fw = p->inputWidth, fh = p->inputHeight;
		mark_failed(fw, fh);
		NVENCSTATUS rr = NV_ENC_ERR_INVALID_CALL, re = r;
		if (g_vr_saved) {
			NV_ENC_RECONFIGURE_PARAMS b = g_vr_reconf;
			b.resetEncoder = 1; b.forceIDR = 1;
			rr = g_reconf(encoder, &b);
		}
		g_cfg_encoder = nullptr;
		g_applied_mode = -1;
		if (rr == NV_ENC_SUCCESS) {
			s->out = nullptr;
			re = g_encode(encoder, p);
		}
		slfc_log("[SLFC] EncodePicture (packed %ux%u) failed (%d: %s); back to Steam Link's own picture at %ux%u: %s (%d)",
		         g.w, g.ph, r, g_lasterr ? g_lasterr(encoder) : "?", fw, fh,
		         rr != NV_ENC_SUCCESS ? "reconfigure failed" : re == NV_ENC_SUCCESS || re == NV_ENC_ERR_NEED_MORE_INPUT ? "ok" : "encode failed",
		         rr != NV_ENC_SUCCESS ? rr : re);
		return re;
	}
	if (g_frames % 1440 == 0) {
		slfc_log("[SLFC] %llu frames, %llu packed (%s); our part of EncodePicture avg %.3f ms max %.3f ms",
		         (unsigned long long)g_frames, (unsigned long long)g_packed,
		         mode_name(mode), g_ms_sum / 1440.0, g_ms_max);
		g_ms_sum = 0; g_ms_max = 0;
	}
	return r;
}

static NVENCSTATUS NVENCAPI hook_Lock(void *encoder, NV_ENC_LOCK_BITSTREAM *lb)
{
	NVENCSTATUS r = g_lock(encoder, lb);
	if (lb && g.encoder == encoder)
		for (Slot &s : g.slot)
			if (s.mapped && s.out == lb->outputBitstream) {
				g_unmap(encoder, s.mapped);
				s.mapped = nullptr; s.out = nullptr;
			}
	return r;
}

static NVENCSTATUS NVENCAPI hook_Register(void *encoder, NV_ENC_REGISTER_RESOURCE *rr)
{
	NVENCSTATUS r = g_register(encoder, rr);
	if (r == NV_ENC_SUCCESS && rr && rr->resourceType == NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX) {
		std::lock_guard<std::mutex> lk(g_mx);
		bool found = false;
		for (auto &t : g_vrtex) if (t.tex == rr->resourceToRegister) { t.reg = rr->registeredResource; found = true; }
		if (!found) g_vrtex.push_back({rr->resourceToRegister, rr->registeredResource, nullptr});
	}
	return r;
}

static NVENCSTATUS NVENCAPI hook_Map(void *encoder, NV_ENC_MAP_INPUT_RESOURCE *mr)
{
	NVENCSTATUS r = g_map(encoder, mr);
	if (r == NV_ENC_SUCCESS && mr) {
		std::lock_guard<std::mutex> lk(g_mx);
		for (auto &t : g_vrtex) if (t.reg == mr->registeredResource) t.mapped = mr->mappedResource;
	}
	return r;
}

static NVENCSTATUS NVENCAPI hook_Init(void *encoder, NV_ENC_INITIALIZE_PARAMS *ip)
{
	settings_poll();
	if (ip && ip->version == NV_ENC_INITIALIZE_PARAMS_VER)
		slfc_log("[SLFC] NvEncInitializeEncoder %s %ux%u (max %ux%u)%s", codec_name(ip->encodeGUID), ip->encodeWidth,
		         ip->encodeHeight, ip->maxEncodeWidth, ip->maxEncodeHeight, g_active.load() ? "" : " - inactive");
	g.failed = false;   // a new stream: try again
	memset(g_failed, 0, sizeof(g_failed));
	g_vr_saved = false;
	g_cfg_encoder = nullptr;
	g_applied_mode = -1;
	if (ip && ip->version == NV_ENC_INITIALIZE_PARAMS_VER) log_encoder_settings(*ip);
	// 0.4.0: two-pass / spatial AQ for this stream; 0.5.0: preset, tuning
	g_rc = {g_active.load() && (g_set.two_pass || g_set.aq || g_set.preset || g_set.tuning), g_set.two_pass, g_set.aq,
	        g_set.aq_strength, g_set.preset, g_set.tuning};
	if (g_rc.on && ip && ip->version == NV_ENC_INITIALIZE_PARAMS_VER) {
		static NV_ENC_CONFIG cfg;
		NV_ENC_INITIALIZE_PARAMS q = *ip;
		if (rc_apply(q, cfg)) {
			NVENCSTATUS r = g_init(encoder, &q);
			if (r == NV_ENC_SUCCESS) {
				slfc_log("[SLFC] NVENC for this stream: preset %s, tuning %s%s%s", preset_name(q.presetGUID),
				         tuning_name((int)q.tuningInfo), q.encodeConfig && g_rc.two_pass ? ", two-pass (quarter resolution)" : "",
				         q.encodeConfig && g_rc.aq ? ", spatial AQ" : "");
				if ((g_rc.two_pass || g_rc.aq) && !ip->encodeConfig)
					slfc_log("[SLFC]   two-pass / AQ: Steam Link gave no encoder config to change - left stock");
				return r;
			}
			slfc_log("[SLFC] NVENC refused our preset / tuning / two-pass / AQ (%d: %s): Steam Link's own settings for this stream",
			         r, g_lasterr ? g_lasterr(encoder) : "?");
		}
		g_rc.on = false;
	}
	return g_init(encoder, ip);
}

static NVENCSTATUS NVENCAPI hook_Destroy(void *encoder)
{
	if (g.encoder == encoder) {
		release_slots(true);
		slfc_log("[SLFC] encoder destroyed: our pictures released");
	}
	if (g_cfg_encoder == encoder) g_cfg_encoder = nullptr;
	{
		std::lock_guard<std::mutex> lk(g_mx);
		g_vrtex.clear();
	}
	return g_destroy(encoder);
}

template <typename F> static void swap_entry(F &slot, F &orig, F hook)
{
	if (!slot || slot == hook) return;
	orig = slot;
	DWORD old = 0;
	VirtualProtect(&slot, sizeof(void *), PAGE_READWRITE, &old);
	slot = hook;
	VirtualProtect(&slot, sizeof(void *), old, &old);
}

static NVENCSTATUS NVENCAPI hook_CreateInstance(NV_ENCODE_API_FUNCTION_LIST *list)
{
	auto orig = reinterpret_cast<NVENCSTATUS(NVENCAPI *)(NV_ENCODE_API_FUNCTION_LIST *)>(g_orig_create.load());
	if (!orig) return NV_ENC_ERR_INVALID_CALL;
	NVENCSTATUS r = orig(list);
	if (r != NV_ENC_SUCCESS || !list) return r;
	if (pyrowave_present()) {
		slfc_log("[SLFC] Steam Link Pyrowave is loaded in SteamVR: staying out (disable one of the two)");
		return r;
	}
	if (list->version != NV_ENCODE_API_FUNCTION_LIST_VER) {
		slfc_log("[SLFC] NVENC function list version 0x%08x (expected 0x%08x): staying out", list->version,
		         NV_ENCODE_API_FUNCTION_LIST_VER);
		return r;
	}
	g_unregister = list->nvEncUnregisterResource;
	g_lasterr = list->nvEncGetLastErrorString;
	g_unmap = list->nvEncUnmapInputResource;
	swap_entry(list->nvEncInitializeEncoder, g_init, (PNVENCINITIALIZEENCODER)hook_Init);
	swap_entry(list->nvEncReconfigureEncoder, g_reconf, (PNVENCRECONFIGUREENCODER)hook_Reconfigure);
	swap_entry(list->nvEncEncodePicture, g_encode, (PNVENCENCODEPICTURE)hook_Encode);
	swap_entry(list->nvEncLockBitstream, g_lock, (PNVENCLOCKBITSTREAM)hook_Lock);
	swap_entry(list->nvEncRegisterResource, g_register, (PNVENCREGISTERRESOURCE)hook_Register);
	swap_entry(list->nvEncMapInputResource, g_map, (PNVENCMAPINPUTRESOURCE)hook_Map);
	swap_entry(list->nvEncDestroyEncoder, g_destroy, (PNVENCDESTROYENCODER)hook_Destroy);
	g_active.store(g_init && g_reconf && g_encode && g_lock && g_register && g_map && g_unmap && g_unregister && g_destroy);
	slfc_log("[SLFC] NVENC function list patched (%s)", g_active.load() ? "active" : "INCOMPLETE, inactive");
	return r;
}

static FARPROC WINAPI hook_GetProcAddress(HMODULE m, LPCSTR name)
{
	auto orig = reinterpret_cast<FARPROC(WINAPI *)(HMODULE, LPCSTR)>(g_orig_gpa.load());
	if (!orig) return nullptr;
	FARPROC r = orig(m, name);
	if (r && reinterpret_cast<uintptr_t>(name) > 0xFFFF && strcmp(name, "NvEncodeAPICreateInstance") == 0 &&
	    r != reinterpret_cast<FARPROC>(hook_CreateInstance)) {
		g_orig_create.store(r);
		return reinterpret_cast<FARPROC>(hook_CreateInstance);
	}
	return r;
}

// ---------------------------------------------------------------------------------------------------------------
// IAT patching of driver_vrlink.dll (from slp_nvenc_hook.cpp)
// ---------------------------------------------------------------------------------------------------------------
static bool istarts(const char *s, const char *prefix) { return _strnicmp(s, prefix, strlen(prefix)) == 0; }

template <typename DllFilter>
static int patch_import(HMODULE mod, const char *proc, FARPROC fn, std::atomic<FARPROC> *orig_out, DllFilter dll_ok)
{
	auto base = reinterpret_cast<uint8_t *>(mod);
	auto dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
	if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
	auto nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
	if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;
	const auto &dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
	if (!dir.VirtualAddress) return 0;
	int patched = 0;
	for (auto desc = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR *>(base + dir.VirtualAddress); desc->Name; ++desc) {
		if (!dll_ok(reinterpret_cast<const char *>(base + desc->Name)) || !desc->OriginalFirstThunk) continue;
		auto nt_ = reinterpret_cast<const IMAGE_THUNK_DATA *>(base + desc->OriginalFirstThunk);
		auto iat = reinterpret_cast<FARPROC *>(base + desc->FirstThunk);
		for (; nt_->u1.AddressOfData; ++nt_, ++iat) {
			if (nt_->u1.Ordinal & IMAGE_ORDINAL_FLAG) continue;
			auto ibn = reinterpret_cast<const IMAGE_IMPORT_BY_NAME *>(base + nt_->u1.AddressOfData);
			if (strcmp(reinterpret_cast<const char *>(ibn->Name), proc) != 0 || *iat == fn) continue;
			FARPROC expected = nullptr;
			orig_out->compare_exchange_strong(expected, *iat);
			DWORD old = 0;
			if (VirtualProtect(iat, sizeof(FARPROC), PAGE_READWRITE, &old)) {
				*iat = fn;
				VirtualProtect(iat, sizeof(FARPROC), old, &old);
				++patched;
			}
		}
	}
	return patched;
}

static std::atomic<bool> g_stop{false};

static DWORD WINAPI scan_thread(LPVOID)
{
	std::set<HMODULE> seen;
	while (!g_stop.load()) {
		HMODULE m = GetModuleHandleW(L"driver_vrlink.dll");
		if (m && !seen.count(m)) {
			seen.insert(m);
			if (pyrowave_present()) {
				slfc_log("[SLFC] Steam Link Pyrowave is loaded in SteamVR: not hooking (disable one of the two)");
			} else {
				int a = patch_import(m, "NvEncodeAPICreateInstance", reinterpret_cast<FARPROC>(hook_CreateInstance),
				                     &g_orig_create, [](const char *d) { return istarts(d, "nvencodeapi"); });
				int b = patch_import(m, "GetProcAddress", reinterpret_cast<FARPROC>(hook_GetProcAddress), &g_orig_gpa,
				                     [](const char *d) {
					                     return istarts(d, "kernel32") || istarts(d, "kernelbase") ||
					                            istarts(d, "api-ms-win-core-libraryloader");
				                     });
				int c = patch_import(m, "D3D11CreateDevice", reinterpret_cast<FARPROC>(hook_D3D11CreateDevice), &g_orig_d3d,
				                     [](const char *d) { return istarts(d, "d3d11"); });
				slfc_log("[SLFC] driver_vrlink.dll found: patched imports CreateInstance=%d GetProcAddress=%d D3D11CreateDevice=%d",
				         a, b, c);
			}
		}
		Sleep(500);
	}
	return 0;
}

// ---------------------------------------------------------------------------------------------------------------
// SteamVR driver (from driver_slp.cpp)
// ---------------------------------------------------------------------------------------------------------------
class SlfcProvider : public vr::IServerTrackedDeviceProvider
{
public:
	vr::EVRInitError Init(vr::IVRDriverContext *ctx) override
	{
		VR_INIT_SERVER_DRIVER_CONTEXT(ctx);
		if (temp_flag("slfc_off")) {
			slfc_log("[SLFC] %%TEMP%%\\slfc_off present: inactive");
			return vr::VRInitError_None;
		}
		slfc_log("[SLFC] Steam Link Full Colour driver %s loaded", SLFC_VERSION);
		if (!m_thread) m_thread = CreateThread(nullptr, 0, scan_thread, nullptr, 0, nullptr);
		return vr::VRInitError_None;
	}
	void Cleanup() override
	{
		g_stop.store(true);   // hooks stay installed for the life of vrserver (unpatching under vrlink is unsafe)
		VR_CLEANUP_SERVER_DRIVER_CONTEXT();
	}
	const char *const *GetInterfaceVersions() override { return vr::k_InterfaceVersions; }
	void RunFrame() override {}
	bool ShouldBlockStandbyMode() override { return false; }
	void EnterStandby() override {}
	void LeaveStandby() override {}

private:
	HANDLE m_thread = nullptr;
};

static SlfcProvider g_provider;

extern "C" __declspec(dllexport) void *HmdDriverFactory(const char *interface_name, int *return_code)
{
	if (interface_name && strcmp(interface_name, vr::IServerTrackedDeviceProvider_Version) == 0) {
		if (return_code) *return_code = vr::VRInitError_None;
		return &g_provider;
	}
	if (return_code) *return_code = vr::VRInitError_Init_InterfaceNotFound;
	return nullptr;
}

BOOL WINAPI DllMain(HINSTANCE hmod, DWORD reason, LPVOID)
{
	if (reason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls(hmod);
	return TRUE;
}
