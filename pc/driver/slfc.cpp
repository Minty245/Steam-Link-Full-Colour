// Steam Link Full Colour - SteamVR driver (driver_slfc.dll) that reshapes vrlink's HEVC stream.
// SPDX-License-Identifier: MIT
//
// Goal: full-colour (4:2:2, later 4:4:4) HEVC for the Steam Frame, whose hardware decoder only does 4:2:0. The extra
// colour samples travel in a taller 4:2:0 picture and the headset unpacks them.
//
// Phase 0 ("tall" test, this file): only makes vrlink's HEVC picture taller (H -> H*4/3, e.g. 768x3072 -> 768x4096).
// vrlink's own 4:2:0 picture is copied into the top, the rest is black. Answers whether the Frame (vrlink client +
// vrcompositor) still shows the picture correctly when the stream is taller than the atlas.
//
// Hooking is the Steam Link Pyrowave backend's (pc/encoder/slp_nvenc_hook.cpp, same author/licence): patch
// driver_vrlink.dll's imports of NvEncodeAPICreateInstance / GetProcAddress, then swap entries of the NVENC function
// list. Kill switch: %TEMP%\slfc_off (checked at SteamVR start). Does nothing while the Pyrowave backend is loaded.
// Log: %LOCALAPPDATA%\SteamLinkFullColour\logs\slfc.log

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <psapi.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "nvEncodeAPI.h"
#include "openvr_driver.h"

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
// Picture geometry
// ---------------------------------------------------------------------------------------------------------------
// Phase 0: a third more rows (what packed 4:2:2 needs), rounded up to 16.
static uint32_t tall_height(uint32_t h) { return ((h + h / 3) + 15u) & ~15u; }

// HEVC level limit on picture size (MaxLumaPs, table A.8): vrlink sets a level for its own size; a taller picture can
// exceed it (0.0.1: 1344x7168 > level 5.x's 8,912,896 samples -> NV_ENC_ERR_INVALID_PARAM).
static uint64_t hevc_max_luma_ps(uint32_t level)
{
	if (level == NV_ENC_LEVEL_AUTOSELECT) return ~0ull;
	if (level < NV_ENC_LEVEL_HEVC_4) return 1114112;
	if (level < NV_ENC_LEVEL_HEVC_5) return 2228224;
	if (level < NV_ENC_LEVEL_HEVC_6) return 8912896;
	return 35651584;
}

// ---------------------------------------------------------------------------------------------------------------
// NVENC originals
// ---------------------------------------------------------------------------------------------------------------
static std::atomic<FARPROC> g_orig_create{nullptr}, g_orig_gpa{nullptr};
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
// Our tall pictures (D3D11 on vrlink's device)
// ---------------------------------------------------------------------------------------------------------------
struct Slot {
	ID3D11Texture2D *tex = nullptr;
	ID3D11RenderTargetView *rtv_y = nullptr, *rtv_uv = nullptr;
	NV_ENC_REGISTERED_PTR reg = nullptr;
	NV_ENC_INPUT_PTR mapped = nullptr;
	NV_ENC_OUTPUT_PTR out = nullptr;   // bitstream buffer of the encode that uses it (unmapped when locked)
	uint64_t used_at = 0;
};

struct Gpu {
	ID3D11Device *dev = nullptr;
	ID3D11Device1 *dev1 = nullptr;
	ID3D11DeviceContext1 *ctx1 = nullptr;
	ID3DDeviceContextState *state = nullptr;
	ID3D11VertexShader *vs = nullptr;
	ID3D11PixelShader *ps_y = nullptr, *ps_uv = nullptr;
	ID3D11Buffer *cb = nullptr;
	ID3D11Texture2D *src = nullptr;               // copy of vrlink's picture (SRV-able)
	ID3D11ShaderResourceView *srv_y = nullptr, *srv_uv = nullptr;
	uint32_t w = 0, h = 0, th = 0;                // vrlink's size, our height
	void *encoder = nullptr;                      // NVENC session our slots are registered with
	Slot slot[8];
	bool failed = false;
};
static Gpu g;
static uint64_t g_frames = 0, g_tall = 0, g_fail = 0;
// The last reconfigure that set the tall size: which session, for which vrlink height (pictures are only made tall
// while the encoder is configured for it).
static void *g_cfg_encoder = nullptr;
static uint32_t g_cfg_h = 0;
static double g_ms_sum = 0, g_ms_max = 0;

static const char kHlsl[] = R"(
cbuffer C : register(b0) { uint srcH; uint3 pad; };
Texture2D<float>  srcY  : register(t0);
Texture2D<float2> srcUV : register(t1);
float4 vs(uint id : SV_VertexID) : SV_Position
{
    float2 p = float2((id << 1) & 2, id & 2);
    return float4(p * float2(2, -2) + float2(-1, 1), 0, 1);
}
float  ps_y (float4 p : SV_Position) : SV_Target { uint2 c = uint2(p.xy); return c.y < srcH ? srcY.Load(int3(c, 0)) : 0.0; }
float2 ps_uv(float4 p : SV_Position) : SV_Target { uint2 c = uint2(p.xy); return c.y < srcH / 2 ? srcUV.Load(int3(c, 0)) : float2(0.5, 0.5); }
)";

template <typename T> static void rel(T *&p) { if (p) { p->Release(); p = nullptr; } }

static void release_slots(bool unregister)
{
	for (Slot &s : g.slot) {
		if (unregister && g.encoder) {
			if (s.mapped) g_unmap(g.encoder, s.mapped);
			if (s.reg) g_unregister(g.encoder, s.reg);
		}
		rel(s.rtv_y); rel(s.rtv_uv); rel(s.tex);
		s = Slot{};
	}
	rel(g.srv_y); rel(g.srv_uv); rel(g.src);
	g.w = g.h = g.th = 0;
	g.encoder = nullptr;
}

static bool compile(const char *entry, const char *target, ID3DBlob **out)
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

// Device-level objects (once per vrlink device).
static bool init_device(ID3D11Device *dev)
{
	if (g.dev == dev && g.state) return true;
	if (g.dev) return false;   // a second device: not expected, stay out of it
	g.dev = dev;
	if (FAILED(dev->QueryInterface(__uuidof(ID3D11Device1), (void **)&g.dev1))) return false;
	ID3D11DeviceContext *ctx = nullptr;
	dev->GetImmediateContext(&ctx);
	HRESULT hr = ctx->QueryInterface(__uuidof(ID3D11DeviceContext1), (void **)&g.ctx1);
	ctx->Release();
	if (FAILED(hr)) return false;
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
	if (!compile("ps_y", "ps_5_0", &b) || FAILED(dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g.ps_y))) return false;
	rel(b);
	if (!compile("ps_uv", "ps_5_0", &b) || FAILED(dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g.ps_uv))) return false;
	rel(b);
	D3D11_BUFFER_DESC cd = {16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
	if (FAILED(dev->CreateBuffer(&cd, nullptr, &g.cb))) return false;
	slfc_log("[SLFC] D3D11 ready on vrlink's device (feature level 0x%x, context state flags 0x%x)", fl, flags);
	return true;
}

// Size-dependent objects + NVENC registration (per encoder session and size).
static bool init_size(void *encoder, uint32_t w, uint32_t h)
{
	uint32_t th = tall_height(h);
	if (g.encoder == encoder && g.w == w && g.h == h) return true;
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
	d.Height = th; d.BindFlags = D3D11_BIND_RENDER_TARGET;
	for (Slot &s : g.slot) {
		if (FAILED(g.dev->CreateTexture2D(&d, nullptr, &s.tex))) { slfc_log("[SLFC] tall texture failed"); return false; }
		D3D11_RENDER_TARGET_VIEW_DESC rd = {};
		rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
		rd.Format = DXGI_FORMAT_R16_UNORM;
		if (FAILED(g.dev->CreateRenderTargetView(s.tex, &rd, &s.rtv_y))) { slfc_log("[SLFC] luma RTV failed"); return false; }
		rd.Format = DXGI_FORMAT_R16G16_UNORM;
		if (FAILED(g.dev->CreateRenderTargetView(s.tex, &rd, &s.rtv_uv))) { slfc_log("[SLFC] chroma RTV failed"); return false; }
		NV_ENC_REGISTER_RESOURCE rr = {};
		rr.version = NV_ENC_REGISTER_RESOURCE_VER;
		rr.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
		rr.width = w; rr.height = th;
		rr.resourceToRegister = s.tex;
		rr.bufferFormat = NV_ENC_BUFFER_FORMAT_YUV420_10BIT;
		rr.bufferUsage = NV_ENC_INPUT_IMAGE;
		NVENCSTATUS st = g_register(encoder, &rr);
		if (st != NV_ENC_SUCCESS) { slfc_log("[SLFC] NvEncRegisterResource (our %ux%u) failed: %d", w, th, st); return false; }
		s.reg = rr.registeredResource;
	}
	g.encoder = encoder; g.w = w; g.h = h; g.th = th;
	slfc_log("[SLFC] tall pictures ready: vrlink's %ux%u -> %ux%u (%zu slots)", w, h, w, th, sizeof(g.slot) / sizeof(g.slot[0]));
	return true;
}

// Fill a slot from vrlink's picture. Runs on vrlink's encoder thread with vrlink's immediate context.
static Slot *build(ID3D11Texture2D *vr)
{
	Slot *s = nullptr;
	for (Slot &c : g.slot) if (!c.mapped && (!s || c.used_at < s->used_at)) s = &c;
	if (!s) {   // all still mapped (should not happen): reuse the oldest
		for (Slot &c : g.slot) if (!s || c.used_at < s->used_at) s = &c;
		g_unmap(g.encoder, s->mapped); s->mapped = nullptr;
	}
	ID3DDeviceContextState *prev = nullptr;
	g.ctx1->SwapDeviceContextState(g.state, &prev);
	g.ctx1->CopyResource(g.src, vr);
	uint32_t cb[4] = {g.h, 0, 0, 0};
	g.ctx1->UpdateSubresource(g.cb, 0, nullptr, cb, 0, 0);
	g.ctx1->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	g.ctx1->VSSetShader(g.vs, nullptr, 0);
	g.ctx1->PSSetConstantBuffers(0, 1, &g.cb);
	ID3D11ShaderResourceView *srvs[2] = {g.srv_y, g.srv_uv};
	g.ctx1->PSSetShaderResources(0, 2, srvs);
	D3D11_VIEWPORT vp = {0, 0, (float)g.w, (float)g.th, 0, 1};
	g.ctx1->RSSetViewports(1, &vp);
	g.ctx1->OMSetRenderTargets(1, &s->rtv_y, nullptr);
	g.ctx1->PSSetShader(g.ps_y, nullptr, 0);
	g.ctx1->Draw(3, 0);
	vp.Width = (float)(g.w / 2); vp.Height = (float)(g.th / 2);
	g.ctx1->RSSetViewports(1, &vp);
	g.ctx1->OMSetRenderTargets(1, &s->rtv_uv, nullptr);
	g.ctx1->PSSetShader(g.ps_uv, nullptr, 0);
	g.ctx1->Draw(3, 0);
	ID3D11RenderTargetView *none = nullptr;
	g.ctx1->OMSetRenderTargets(1, &none, nullptr);
	ID3D11ShaderResourceView *nsrv[2] = {};
	g.ctx1->PSSetShaderResources(0, 2, nsrv);
	g.ctx1->SwapDeviceContextState(prev, nullptr);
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
static uint32_t failed_w = 0, failed_h = 0;   // a size NVENC refused tall: left stock

static NVENCSTATUS NVENCAPI hook_Reconfigure(void *encoder, NV_ENC_RECONFIGURE_PARAMS *p)
{
	if (!g_active.load() || g.failed || !p || p->version != NV_ENC_RECONFIGURE_PARAMS_VER)
		return g_reconf(encoder, p);
	NV_ENC_RECONFIGURE_PARAMS q = *p;
	NV_ENC_INITIALIZE_PARAMS &ip = q.reInitEncodeParams;
	uint32_t th = tall_height(ip.encodeHeight);
	if (ip.encodeHeight == 0 || th > ip.maxEncodeHeight || (ip.encodeWidth == failed_w && ip.encodeHeight == failed_h))
		return g_reconf(encoder, p);
	static uint32_t logged_h = 0;
	if (logged_h != ip.encodeHeight) {
		logged_h = ip.encodeHeight;
		slfc_log("[SLFC] reconfigure %ux%u -> %ux%u (dar %ux%u)", ip.encodeWidth, ip.encodeHeight, ip.encodeWidth, th,
		         ip.darWidth, ip.darHeight);
	}
	if (ip.darHeight == ip.encodeHeight) ip.darHeight = th;
	ip.encodeHeight = th;
	// raise the HEVC level if vrlink's is too low for the taller picture (copy of vrlink's config, theirs untouched)
	static NV_ENC_CONFIG cfg;
	if (ip.encodeConfig) {
		uint32_t lvl = ip.encodeConfig->encodeCodecConfig.hevcConfig.level;
		if ((uint64_t)ip.encodeWidth * th > hevc_max_luma_ps(lvl)) {
			cfg = *ip.encodeConfig;
			cfg.encodeCodecConfig.hevcConfig.level = NV_ENC_LEVEL_AUTOSELECT;
			ip.encodeConfig = &cfg;
			static uint32_t logged_lvl = 0;
			if (logged_lvl != lvl + th) {
				logged_lvl = lvl + th;
				slfc_log("[SLFC] HEVC level %u.%u is too low for %ux%u: NVENC picks the level", lvl / 30, (lvl % 30) / 3,
				         ip.encodeWidth, th);
			}
		}
	}
	NVENCSTATUS r = g_reconf(encoder, &q);
	if (r == NV_ENC_SUCCESS) { g_cfg_encoder = encoder; g_cfg_h = p->reInitEncodeParams.encodeHeight; }
	if (r != NV_ENC_SUCCESS) {
		// this size stays stock (vrlink's own reconfigure); other sizes are tried again
		if (failed_w != ip.encodeWidth || failed_h != p->reInitEncodeParams.encodeHeight) {
			failed_w = ip.encodeWidth; failed_h = p->reInitEncodeParams.encodeHeight;
			slfc_log("[SLFC] reconfigure to %ux%u failed (%d: %s): stock picture at this size", ip.encodeWidth, th, r,
			         g_lasterr ? g_lasterr(encoder) : "?");
		}
		g_cfg_encoder = nullptr;
		return g_reconf(encoder, p);
	}
	return r;
}

static NVENCSTATUS NVENCAPI hook_Encode(void *encoder, NV_ENC_PIC_PARAMS *p)
{
	if (!g_active.load() || g.failed || !p || p->version != NV_ENC_PIC_PARAMS_VER || !p->inputBuffer || !p->inputHeight ||
	    g_cfg_encoder != encoder || g_cfg_h != p->inputHeight)
		return g_encode(encoder, p);
	double t0 = now_ms();
	g_frames++;
	void *vr = nullptr;
	{
		std::lock_guard<std::mutex> lk(g_mx);
		for (auto &t : g_vrtex) if (t.mapped == p->inputBuffer) { vr = t.tex; break; }
	}
	Slot *s = nullptr;
	if (vr && p->bufferFmt == NV_ENC_BUFFER_FORMAT_YUV420_10BIT) {
		ID3D11Device *dev = nullptr;
		static_cast<ID3D11Texture2D *>(vr)->GetDevice(&dev);
		bool ok = dev && init_device(dev) && init_size(encoder, p->inputWidth, p->inputHeight);
		if (dev) dev->Release();
		if (ok) s = build(static_cast<ID3D11Texture2D *>(vr));
	}
	if (!s) {
		// The encoder is set to the tall size: a vrlink-sized picture would fail. Give up on this stream for good.
		if (g_fail++ < 5)
			slfc_log("[SLFC] could not build the tall picture (texture %s, format 0x%x); stock stream from the next "
			         "reconfigure", vr ? "found" : "NOT found", p->bufferFmt);
		g.failed = true;
		return g_encode(encoder, p);
	}
	NV_ENC_PIC_PARAMS q = *p;
	q.inputBuffer = s->mapped;
	q.inputHeight = g.th;
	q.inputPitch = 0;
	// QP delta map (Steam Link's foveation): same rows on top, the black strip at +0.
	static std::vector<int8_t> qmap;
	if (p->qpDeltaMap && p->qpDeltaMapSize) {
		for (uint32_t c : {16u, 32u, 64u}) {
			uint32_t cw = (p->inputWidth + c - 1) / c, ch = (p->inputHeight + c - 1) / c;
			if (cw * ch != p->qpDeltaMapSize) continue;
			uint32_t tch = (g.th + c - 1) / c;
			qmap.assign((size_t)cw * tch, 0);
			memcpy(qmap.data(), p->qpDeltaMap, p->qpDeltaMapSize);
			q.qpDeltaMap = qmap.data();
			q.qpDeltaMapSize = (uint32_t)qmap.size();
			break;
		}
		if (q.qpDeltaMap == p->qpDeltaMap) { q.qpDeltaMap = nullptr; q.qpDeltaMapSize = 0; }
	}
	s->out = p->outputBitstream;
	NVENCSTATUS r = g_encode(encoder, &q);
	double dt = now_ms() - t0;
	g_tall++; g_ms_sum += dt; g_ms_max = std::max(g_ms_max, dt);
	if (r != NV_ENC_SUCCESS && r != NV_ENC_ERR_NEED_MORE_INPUT && g_fail++ < 5)
		slfc_log("[SLFC] EncodePicture (tall) returned %d", r);
	if (g_frames % 1440 == 0) {
		slfc_log("[SLFC] %llu frames, %llu tall; our part of EncodePicture avg %.3f ms max %.3f ms",
		         (unsigned long long)g_frames, (unsigned long long)g_tall, g_ms_sum / 1440.0, g_ms_max);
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
	if (ip && ip->version == NV_ENC_INITIALIZE_PARAMS_VER)
		slfc_log("[SLFC] NvEncInitializeEncoder %ux%u (max %ux%u)%s", ip->encodeWidth, ip->encodeHeight,
		         ip->maxEncodeWidth, ip->maxEncodeHeight, g_active.load() ? "" : " - inactive");
	g.failed = false;   // a new stream: try again
	failed_w = failed_h = 0;
	g_cfg_encoder = nullptr;
	return g_init(encoder, ip);
}

static NVENCSTATUS NVENCAPI hook_Destroy(void *encoder)
{
	if (g.encoder == encoder) {
		release_slots(true);
		slfc_log("[SLFC] encoder destroyed: our pictures released");
	}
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
	slfc_log("[SLFC] NVENC function list patched (%s): phase 0, tall pictures", g_active.load() ? "active" : "INCOMPLETE, inactive");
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
				slfc_log("[SLFC] driver_vrlink.dll found: patched imports CreateInstance=%d GetProcAddress=%d", a, b);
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
		slfc_log("[SLFC] Steam Link Full Colour driver loaded (phase 0: tall-picture test)");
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
