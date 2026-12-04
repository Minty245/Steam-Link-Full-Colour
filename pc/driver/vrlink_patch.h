// vrlink_patch.h - optional patches to Steam Link's own pacing in driver_vrlink.dll (vrserver process).
// Shared by Steam Link Pyrowave (pc/encoder) and Steam Link Full Colour (pc/driver); keep the two copies identical.
//
// Both are off by default and switched live from settings. Each site is found by a byte pattern in the loaded
// driver_vrlink.dll, never by a fixed address, and is written only when it holds exactly Steam Link's original
// bytes. Turning a setting off puts the original bytes back, but only if the bytes are still the ones we wrote.
// If something else (qaLink, the other of our two drivers) already changed a site, it is left alone. The file on
// disk is never touched: SteamVR restarting always gives Steam Link's stock behaviour back.
//
//   faster_recovery  Steam Link's pacing offset (the "degate" value at [obj+0x944]) falls back at 1/4 of its stock
//                    rate after a stall: the imm32 -5,000,000 in  mov eax,-5000000; cdq; idiv r15d  becomes -1,250,000.
//   no_slow_reset    Steam Link resets NVENC (with a keyframe) when a submit to nvEncEncodePicture takes over 10 ms.
//                    The  seta al  that sets that flag becomes  xor al,al; nop  so the flag is never set.
//
// Checked against driver_vrlink.dll of 2026-11 (SHA-256 a7f29852...); the second site moved between Steam Link
// builds (0xa2d8b7 -> 0xa2debc), which the pattern search handles. A Steam Link update that changes the code makes
// the search fail: the patch then reports "not found" and Steam Link runs stock.
#pragma once
#include <windows.h>
#include <cstdint>
#include <cstring>

namespace vrl_patch {

enum Id { kFasterRecovery = 0, kNoSlowReset = 1, kCount = 2 };

struct Site {
	const char *name;
	const char *pattern;   // hex bytes, "??" = any
	int off, len;
	uint8_t orig[4], ours[4];
	// state
	uint8_t *addr;
	bool searched, applied;
};

inline Site *sites()
{
	static Site s[kCount] = {
	    {"faster recovery", "45 85 c9 7f 22 b8 c0 b4 b3 ff 99 41 f7 ff", 6, 4,
	     {0xc0, 0xb4, 0xb3, 0xff}, {0x30, 0xed, 0xec, 0xff}, nullptr, false, false},
	    {"no slow reset", "66 0f 2f f7 48 8d 8d ?? ?? ?? ?? 0f 97 c0 88 85", 11, 3,
	     {0x0f, 0x97, 0xc0}, {0x30, 0xc0, 0x90}, nullptr, false, false},
	};
	return s;
}

inline int parse(const char *p, uint8_t *b, bool *any)
{
	int n = 0;
	while (*p) {
		while (*p == ' ') p++;
		if (!*p) break;
		if (p[0] == '?') { b[n] = 0; any[n] = true; }
		else {
			auto h = [](char c) { return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10; };
			b[n] = (uint8_t)(h(p[0]) << 4 | h(p[1])); any[n] = false;
		}
		n++;
		p += 2;
	}
	return n;
}

// Every match of the pattern in the module's executable sections; returns the count, the first one in *at.
inline int find(HMODULE m, const char *pattern, uint8_t **at)
{
	uint8_t pb[64]; bool any[64];
	int n = parse(pattern, pb, any);
	auto *base = reinterpret_cast<uint8_t *>(m);
	auto *dos = reinterpret_cast<IMAGE_DOS_HEADER *>(base);
	if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
	auto *nt = reinterpret_cast<IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
	auto *sec = IMAGE_FIRST_SECTION(nt);
	int count = 0;
	for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
		if (!(sec->Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
		uint8_t *s = base + sec->VirtualAddress;
		size_t len = sec->Misc.VirtualSize;
		for (size_t j = 0; j + n <= len; ++j) {
			int k = 0;
			while (k < n && (any[k] || s[j + k] == pb[k])) k++;
			if (k == n) { if (!count++) *at = s + j; }
		}
	}
	return count;
}

inline bool write(uint8_t *dst, const uint8_t *src, int len)
{
	DWORD old;
	if (!VirtualProtect(dst, len, PAGE_EXECUTE_READWRITE, &old)) return false;
	if (len == 4 && ((uintptr_t)dst & 63) <= 60) {   // one store inside a cache line: never seen half-written
		uint32_t v; memcpy(&v, src, 4);
		*reinterpret_cast<volatile uint32_t *>(dst) = v;
	} else {
		memcpy(dst, src, len);
	}
	VirtualProtect(dst, len, old, &old);
	FlushInstructionCache(GetCurrentProcess(), dst, len);
	return true;
}

// Bring site `id` to the wanted state. Cheap when nothing changes; call it from the encode thread (the thread that
// runs the patched code for no_slow_reset). log is printf-style.
template <typename Log> inline void set(int id, bool want, Log log)
{
	Site &s = sites()[id];
	if (want == s.applied) return;
	HMODULE m = GetModuleHandleW(L"driver_vrlink.dll");
	if (!m) return;   // not loaded yet: try again next frame
	if (!s.searched) {
		s.searched = true;
		uint8_t *at = nullptr;
		int c = find(m, s.pattern, &at);
		if (c != 1) {
			log("[vrlink patch] %s: Steam Link's code %s - left stock", s.name,
			    c ? "matches more than once" : "not found (other Steam Link version, or already changed by another tool)");
			return;
		}
		s.addr = at + s.off;
	}
	if (!s.addr) return;
	if (want) {
		if (memcmp(s.addr, s.orig, s.len)) {
			log("[vrlink patch] %s: already changed by something else - left alone", s.name);
			s.addr = nullptr;
			return;
		}
		if (write(s.addr, s.ours, s.len)) { s.applied = true; log("[vrlink patch] %s: on", s.name); }
		else log("[vrlink patch] %s: could not write (%lu) - left stock", s.name, GetLastError());
	} else {
		if (!memcmp(s.addr, s.ours, s.len) && write(s.addr, s.orig, s.len)) log("[vrlink patch] %s: off (Steam Link's own)", s.name);
		s.applied = false;
	}
}

} // namespace vrl_patch
