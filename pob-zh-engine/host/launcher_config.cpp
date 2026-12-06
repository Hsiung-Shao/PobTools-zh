#include "launcher_config.h"
#include "error_log.h"
#include "pob_frame_cap.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <algorithm>
#include <cwchar>
#include <cwctype>
#include <initializer_list>
#include "win_util.h"

// Config section name after the PobCharm -> PobTools rename. Old pob-zh.ini files
// store their keys under [PoeCharm]; we read that as a one-time migration fallback
// but always write the new section, so the file upgrades itself on first save.
static const wchar_t* kSection    = L"PobTools";
static const wchar_t* kSectionOld = L"PoeCharm";

const wchar_t* const kDefaultFontFile = L"NotoSansTC-Regular.ttf";

// Index-aligned with DictSlot. One table so the folder name, the ini key and the
// UI order cannot drift apart.
static const wchar_t* const kDictSlotFolders[kDictSlotCount] = { L"poe1", L"poe2", L"launcher" };
static const wchar_t* const kDataDirKeys[kDictSlotCount] = { L"DataDirPoe1", L"DataDirPoe2",
                                                             L"DataDirLauncher" };

const wchar_t* DictSlotFolder(DictSlot slot)
{
	const int i = (int)slot;
	return (i >= 0 && i < kDictSlotCount) ? kDictSlotFolders[i] : kDictSlotFolders[0];
}

// path helpers

// One trailing backslash, no leading/trailing spaces. The trailing separator is
// load-bearing for PathIsInside: without it "…\Data" prefix-matches "…\Data2".
static std::wstring with_trailing_sep(std::wstring p)
{
	while (!p.empty() && (p.front() == L' ' || p.front() == L'"')) p.erase(p.begin());
	while (!p.empty() && (p.back() == L' ' || p.back() == L'"')) p.pop_back();
	for (wchar_t& c : p) if (c == L'/') c = L'\\';
	while (p.size() > 1 && p.back() == L'\\' && p[p.size() - 2] == L'\\') p.pop_back();
	if (!p.empty() && p.back() != L'\\') p.push_back(L'\\');
	return p;
}

static std::wstring lower(std::wstring s)
{
	for (wchar_t& c : s) c = (wchar_t)towlower(c);
	return s;
}

bool PathIsInside(const std::wstring& parentDir, const std::wstring& path)
{
	if (parentDir.empty() || path.empty()) return false;
	const std::wstring p = lower(with_trailing_sep(parentDir));
	const std::wstring c = lower(with_trailing_sep(path));
	return c.size() >= p.size() && c.compare(0, p.size(), p) == 0;
}

// Read a string key from [PobTools]; if it is absent, fall back to the legacy
// [PoeCharm] section (a sentinel default distinguishes "absent" from "empty").
static void read_ini_str(const std::wstring& iniPath, const wchar_t* key,
                         const wchar_t* fallbackDefault, wchar_t* buf, DWORD bufSize)
{
	static const wchar_t* kSentinel = L"\x01\x7f";
	GetPrivateProfileStringW(kSection, key, kSentinel, buf, bufSize, iniPath.c_str());
	if (wcscmp(buf, kSentinel) == 0)
		GetPrivateProfileStringW(kSectionOld, key, fallbackDefault, buf, bufSize, iniPath.c_str());
}

// Read an int key from [PobTools], falling back to legacy [PoeCharm].
static int read_ini_int(const std::wstring& iniPath, const wchar_t* key, int fallbackDefault)
{
	const int kSentinel = INT_MIN;
	int v = GetPrivateProfileIntW(kSection, key, kSentinel, iniPath.c_str());
	if (v == kSentinel) v = GetPrivateProfileIntW(kSectionOld, key, fallbackDefault, iniPath.c_str());
	return v;
}

// Read a key whose value is a PATH. The fixed 64/128-wchar buffers the other keys
// use TRUNCATE longer values and GetPrivateProfileStringW cannot report that.
static std::wstring read_ini_path(const std::wstring& iniPath, const wchar_t* key)
{
	std::vector<wchar_t> buf(2048, L'\0');
	read_ini_str(iniPath, key, L"", buf.data(), (DWORD)buf.size());
	return std::wstring(buf.data());
}

// pob-zh.ini carries no BOM, so WritePrivateProfileStringW encodes with the system
// ANSI codepage; switching the machine to the UTF-8 ACP turns a non-ASCII path
// into mojibake silently. A non-ASCII path therefore also gets a pure-ASCII hex
// copy that the reader prefers; ASCII paths skip it so the ini stays hand-editable.
static bool is_ascii(const std::wstring& w)
{
	for (wchar_t c : w) if (c >= 0x80) return false;
	return true;
}

static std::wstring hex_of_utf8(const std::wstring& w)
{
	static const wchar_t* kHex = L"0123456789abcdef";
	std::string bytes = narrow(w);
	std::wstring out;
	out.reserve(bytes.size() * 2);
	for (unsigned char b : bytes) { out.push_back(kHex[b >> 4]); out.push_back(kHex[b & 0xF]); }
	return out;
}

static std::wstring utf8_of_hex(const std::wstring& hex)
{
	auto nib = [](wchar_t c) -> int {
		if (c >= L'0' && c <= L'9') return c - L'0';
		if (c >= L'a' && c <= L'f') return c - L'a' + 10;
		if (c >= L'A' && c <= L'F') return c - L'A' + 10;
		return -1;
	};
	if (hex.size() % 2) return std::wstring();
	std::string bytes;
	bytes.reserve(hex.size() / 2);
	for (size_t i = 0; i + 1 < hex.size(); i += 2) {
		int hi = nib(hex[i]), lo = nib(hex[i + 1]);
		if (hi < 0 || lo < 0) return std::wstring(); // garbage: fall back to the raw key
		bytes.push_back((char)((hi << 4) | lo));
	}
	return widen(bytes);
}

const wchar_t* ModernUiPage(int uiMode) { return uiMode == 2 ? L"theme2.html" : L"index.html"; }

LauncherConfig LoadLauncherConfig(const std::wstring& iniPath)
{
	LauncherConfig c;
	wchar_t buf[64];

	// Environment variables (long-lived user setup) take priority as defaults;
	// the UI's final choice overwrites them via set_env_both before launch.
	DWORD n = GetEnvironmentVariableW(L"POB_GAME", buf, 64);
	if (n > 0 && n < 64) {
		c.game = buf;
	} else {
		read_ini_str(iniPath, L"Game", L"poe1", buf, 64);
		c.game = buf;
	}

	n = GetEnvironmentVariableW(L"POB_LOCALE", buf, 64);
	if (n > 0 && n < 64) {
		c.locale = buf;
	} else {
		read_ini_str(iniPath, L"Locale", L"zh-rTW", buf, 64);
		c.locale = buf;
	}

	// ExitMode replaced the ReturnToLauncher boolean: absent key = older ini, migrate
	// from it; out-of-range values fall back to the historical behaviour.
	{
		int em = read_ini_int(iniPath, L"ExitMode", INT_MIN);
		if (em == INT_MIN)
			em = read_ini_int(iniPath, L"ReturnToLauncher", 0) != 0 ? 1 : 0;
		if (em < 0 || em > 2) em = 0;
		c.exitMode = (LaunchExitMode)em;

		const int st = read_ini_int(iniPath, L"StartupTab", 0);
		c.startupTab = (st == 1) ? StartupTab::Versions : StartupTab::Home;

		// Anything that is not exactly 1 means Separate, so a hand-edited or
		// future value can never leave someone stuck in the new path.
		c.windowMode = (read_ini_int(iniPath, L"WindowMode", 0) == 1)
		             ? WindowMode::Tabbed : WindowMode::Separate;

		// Remembered window sizes. A pair is only meaningful whole: a width with
		// no usable height is "default".
		auto readPair = [&](const wchar_t* wKey, const wchar_t* hKey, int& w, int& h) {
			w = ClampWindowDim(read_ini_int(iniPath, wKey, 0));
			h = ClampWindowDim(read_ini_int(iniPath, hKey, 0));
			if (w == 0 || h == 0) w = h = 0;
		};
		readPair(L"WindowW", L"WindowH", c.winW, c.winH);
		readPair(L"TabbedWindowW", L"TabbedWindowH", c.tabWinW, c.tabWinH);
		readPair(L"ModernWindowW", L"ModernWindowH", c.modernWinW, c.modernWinH);
		c.modernZoom = ClampModernZoom(read_ini_int(iniPath, L"ModernZoom", kModernZoomDefault));
		c.modernFontSize = ClampModernFontSize(read_ini_int(iniPath, L"ModernFontSize", kModernFontSizeDefault));
		c.modernTheme = NormalizeModernTheme(read_ini_path(iniPath, L"ModernTheme"));
		c.modernAccent = NormalizeModernAccent(read_ini_path(iniPath, L"ModernAccent"));
		c.modernFont = NormalizeModernFont(read_ini_path(iniPath, L"ModernFont"));
		// Same rule as WindowMode: anything but the known values is the default.
		const int um = read_ini_int(iniPath, L"UiMode", 0);
		c.uiMode = (um == 1 || um == 2) ? um : 0;
	}

	wchar_t fbuf[128];
	read_ini_str(iniPath, L"Font", kDefaultFontFile, fbuf, 128);
	c.fontFile = fbuf;
	if (c.fontFile.empty()) c.fontFile = kDefaultFontFile;
	c.fontApplyAll = read_ini_int(iniPath, L"FontApplyAll", 1) != 0;
	for (int i = 0; i < kOptionalDictCount; i++)
		c.optionalDictOn[i] = read_ini_int(iniPath, kOptionalDicts[i].iniKey, 1) != 0 ? 1 : 0;
	// Appearance, per game. Legacy suffix-less keys (one shared set) seed BOTH
	// games when a per-game key is absent and are deleted on the next save.
	for (int g = 0; g < 2; g++) {
		AppearanceConfig& a = c.look[g];
		const std::wstring sfx = GameKeySuffix(g);
		auto intKey = [&](const wchar_t* base, int def, int fb) {
			const std::wstring k = base + sfx;
			// -1 sentinel: "absent" must be told apart from a legitimate 0.
			int v = read_ini_int(iniPath, k.c_str(), -1);
			if (v < 0) v = read_ini_int(iniPath, base, def);
			return ClampPercent(v, fb);
		};
		a.windowOpacity = ClampWindowOpacity(intKey(L"WindowOpacity", kWindowOpacityDefault, kWindowOpacityDefault));
		a.bgBright = intKey(L"BackgroundBright", kBgBrightDefault, kBgBrightDefault);
		a.glassBlur = intKey(L"GlassBlur", 0, 0);
		a.treeBg = intKey(L"TreeBackdrop", 100, 100);
		// Hex copy first, same reason as the dictionary folders below.
		std::wstring decoded = utf8_of_hex(read_ini_path(iniPath, (L"BackgroundHex" + sfx).c_str()));
		a.background = decoded.empty() ? read_ini_path(iniPath, (L"Background" + sfx).c_str()) : decoded;
		if (a.background.empty()) {
			decoded = utf8_of_hex(read_ini_path(iniPath, L"BackgroundHex"));
			a.background = decoded.empty() ? read_ini_path(iniPath, L"Background") : decoded;
		}
	}
	for (int g = 0; g < 2; g++) {
		ModernLookConfig& m = c.modernLook[g];
		const std::wstring sfx = GameKeySuffix(g);
		auto key = [&](const wchar_t* base) { return std::wstring(base) + sfx; };
		m.follow = read_ini_int(iniPath, key(L"ModernLookFollow").c_str(), 1) != 0;
		m.look.windowOpacity = ClampWindowOpacity(read_ini_int(iniPath, key(L"ModernPanelOpacity").c_str(), kWindowOpacityDefault));
		m.look.bgBright = ClampPercent(read_ini_int(iniPath, key(L"ModernBgBright").c_str(), kBgBrightDefault), kBgBrightDefault);
		m.look.glassBlur = ClampPercent(read_ini_int(iniPath, key(L"ModernGlassBlur").c_str(), 0), 0);
		m.look.treeBg = ClampPercent(read_ini_int(iniPath, key(L"ModernTreeBg").c_str(), 100), 100);
		std::wstring decoded = utf8_of_hex(read_ini_path(iniPath, key(L"ModernBackgroundHex").c_str()));
		m.look.background = NormalizeBackgroundFile(decoded.empty() ? read_ini_path(iniPath, key(L"ModernBackground").c_str()) : decoded, true);
		m.bgScope = read_ini_int(iniPath, key(L"ModernBgScope").c_str(), 0) == 1 ? 1 : 0;
	}
	c.fontSize = ClampLauncherFontSize(read_ini_int(iniPath, L"FontSize", kLauncherFontSizeDefault));

	// Hex copy first (see hex_of_utf8): it is the codepage-proof spelling. A
	// malformed one decodes to empty and we fall through to the raw key rather
	// than losing the setting.
	for (int i = 0; i < kDictSlotCount; i++) {
		const std::wstring key = kDataDirKeys[i];
		std::wstring decoded = utf8_of_hex(read_ini_path(iniPath, (key + L"Hex").c_str()));
		c.dataDir[i] = decoded.empty() ? read_ini_path(iniPath, key.c_str()) : decoded;
	}

	c.updateTranslations = read_ini_int(iniPath, L"UpdateTranslations", 1) != 0;
	// Default 0: never install a new version, close and reopen the program on a
	// user who did not ask for that.
	c.autoApplyAppUpdate = read_ini_int(iniPath, L"AutoApplyAppUpdate", 0) != 0;
	// Default 0: a prerelease is a test build, so nobody joins the beta line by
	// accident (or by a corrupt ini).
	c.betaChannel = read_ini_int(iniPath, L"BetaChannel", 0) != 0;
	// Undocumented on purpose: the escape hatch for a machine the watchdog
	// misbehaves on, not a setting to browse. Anything but 0 means on.
	c.hangWatch = read_ini_int(iniPath, L"HangWatch", 1) != 0;
	// Frame caps: anything outside 0..1000 is "no cap" rather than garbage.
	c.pobFpsForeground = PobFrameCap::ClampFps(read_ini_int(iniPath, L"PobFpsForeground", PobFrameCap::kDefaultForegroundFps));
	c.pobFpsBackground = PobFrameCap::ClampFps(read_ini_int(iniPath, L"PobFpsBackground", PobFrameCap::kDefaultBackgroundFps));
	c.perfLog = read_ini_int(iniPath, L"PerfLog", 0) != 0;
	c.pobProtocol = read_ini_int(iniPath, L"PobProtocol", 0) != 0;
	c.pobLinkMode = read_ini_int(iniPath, L"PobLinkMode", 0) == 1 ? 1 : 0;

	c.proxy = read_ini_path(iniPath, L"Proxy");

	if (c.game != L"poe1" && c.game != L"poe2") c.game = L"poe1";
	// Deliberately NOT clamped to known language codes: this function only sees an
	// ini path. Validation belongs where the disk is visible (ListInstalledLocales
	// / PickLocaleIndex), as for the dictionary folders.
	if (c.locale.empty()) c.locale = L"zh-rTW";
	return c;
}

// An entry missing from optionalDictOn (a config built before the row existed)
// counts as on, the same as an absent ini key.
static bool optional_dict_on(const LauncherConfig& cfg, int i)
{
	return i >= (int)cfg.optionalDictOn.size() || cfg.optionalDictOn[i] != 0;
}

std::wstring DictSwitchesEnv(const LauncherConfig& cfg)
{
	std::wstring out;
	for (int i = 0; i < kOptionalDictCount; i++) {
		if (!out.empty()) out += L';';
		for (const char* p = kOptionalDicts[i].file; *p; p++) out += (wchar_t)(unsigned char)*p;
		out += optional_dict_on(cfg, i) ? L"=1" : L"=0";
	}
	return out;
}

void SaveLauncherConfigKeepModern(const std::wstring& iniPath, LauncherConfig& cfg)
{
	const LauncherConfig disk = LoadLauncherConfig(iniPath);
	cfg.modernWinW = disk.modernWinW;
	cfg.modernWinH = disk.modernWinH;
	cfg.modernZoom = disk.modernZoom;
	cfg.modernFontSize = disk.modernFontSize;
	cfg.modernTheme = disk.modernTheme;
	cfg.modernAccent = disk.modernAccent;
	cfg.modernFont = disk.modernFont;
	for (int g = 0; g < 2; g++) cfg.modernLook[g] = disk.modernLook[g];
	SaveLauncherConfig(iniPath, cfg);
}

void SaveLauncherConfig(const std::wstring& iniPath, const LauncherConfig& cfg)
{
	// Only the first write is checked: every line below goes to the same file
	// through the same API, so they fail together (read-only install, folder gone).
	if (!WritePrivateProfileStringW(kSection, L"Game", cfg.game.c_str(), iniPath.c_str())) {
		PobLog::Error("config", "pob-zh.ini could not be written, GetLastError=" +
		                            std::to_string((unsigned long)GetLastError()) +
		                            " (settings will not survive a restart)");
	}
	WritePrivateProfileStringW(kSection, L"Locale", cfg.locale.c_str(), iniPath.c_str());
	WritePrivateProfileStringW(kSection, L"ExitMode",
		std::to_wstring((int)cfg.exitMode).c_str(), iniPath.c_str());
	// Mirrored for older builds: someone who downgrades keeps their "return to
	// launcher" choice instead of silently losing it.
	WritePrivateProfileStringW(kSection, L"ReturnToLauncher",
		cfg.exitMode == LaunchExitMode::ReturnAfterExit ? L"1" : L"0", iniPath.c_str());
	WritePrivateProfileStringW(kSection, L"StartupTab",
		std::to_wstring((int)cfg.startupTab).c_str(), iniPath.c_str());
	WritePrivateProfileStringW(kSection, L"WindowMode",
		std::to_wstring((int)cfg.windowMode).c_str(), iniPath.c_str());
	WritePrivateProfileStringW(kSection, L"WindowW",
		std::to_wstring(cfg.winW).c_str(), iniPath.c_str());
	WritePrivateProfileStringW(kSection, L"WindowH",
		std::to_wstring(cfg.winH).c_str(), iniPath.c_str());
	WritePrivateProfileStringW(kSection, L"TabbedWindowW",
		std::to_wstring(cfg.tabWinW).c_str(), iniPath.c_str());
	WritePrivateProfileStringW(kSection, L"TabbedWindowH",
		std::to_wstring(cfg.tabWinH).c_str(), iniPath.c_str());
	WritePrivateProfileStringW(kSection, L"ModernWindowW",
		std::to_wstring(cfg.modernWinW).c_str(), iniPath.c_str());
	WritePrivateProfileStringW(kSection, L"ModernWindowH",
		std::to_wstring(cfg.modernWinH).c_str(), iniPath.c_str());
	WritePrivateProfileStringW(kSection, L"ModernZoom",
		std::to_wstring(ClampModernZoom(cfg.modernZoom)).c_str(), iniPath.c_str());
	WritePrivateProfileStringW(kSection, L"ModernFontSize",
		std::to_wstring(ClampModernFontSize(cfg.modernFontSize)).c_str(), iniPath.c_str());
	WritePrivateProfileStringW(kSection, L"ModernTheme", NormalizeModernTheme(cfg.modernTheme).c_str(), iniPath.c_str());
	WritePrivateProfileStringW(kSection, L"ModernAccent", NormalizeModernAccent(cfg.modernAccent).c_str(), iniPath.c_str());
	WritePrivateProfileStringW(kSection, L"ModernFont", NormalizeModernFont(cfg.modernFont).c_str(), iniPath.c_str());
	WritePrivateProfileStringW(kSection, L"UiMode",
		std::to_wstring(cfg.uiMode).c_str(), iniPath.c_str());
	WritePrivateProfileStringW(kSection, L"Font", cfg.fontFile.c_str(), iniPath.c_str());
	WritePrivateProfileStringW(kSection, L"FontApplyAll",
		cfg.fontApplyAll ? L"1" : L"0", iniPath.c_str());
	for (int i = 0; i < kOptionalDictCount; i++)
		WritePrivateProfileStringW(kSection, kOptionalDicts[i].iniKey,
			optional_dict_on(cfg, i) ? L"1" : L"0", iniPath.c_str());
	WritePrivateProfileStringW(kSection, L"HangWatch",
		cfg.hangWatch ? L"1" : L"0", iniPath.c_str());
	WritePrivateProfileStringW(kSection, L"PobFpsForeground",
		std::to_wstring(PobFrameCap::ClampFps(cfg.pobFpsForeground)).c_str(), iniPath.c_str());
	WritePrivateProfileStringW(kSection, L"PobFpsBackground",
		std::to_wstring(PobFrameCap::ClampFps(cfg.pobFpsBackground)).c_str(), iniPath.c_str());
	WritePrivateProfileStringW(kSection, L"PerfLog",
		cfg.perfLog ? L"1" : L"0", iniPath.c_str());
	WritePrivateProfileStringW(kSection, L"PobProtocol",
		cfg.pobProtocol ? L"1" : L"0", iniPath.c_str());
	WritePrivateProfileStringW(kSection, L"PobLinkMode",
		cfg.pobLinkMode == 1 ? L"1" : L"0", iniPath.c_str());
	for (int g = 0; g < 2; g++) {
		const AppearanceConfig& a = cfg.look[g];
		const std::wstring sfx = GameKeySuffix(g);
		auto writeInt = [&](const wchar_t* base, int v) {
			WritePrivateProfileStringW(kSection, (base + sfx).c_str(), std::to_wstring(v).c_str(), iniPath.c_str());
		};
		writeInt(L"WindowOpacity", ClampWindowOpacity(a.windowOpacity));
		writeInt(L"BackgroundBright", ClampPercent(a.bgBright, kBgBrightDefault));
		writeInt(L"GlassBlur", ClampPercent(a.glassBlur, 0));
		writeInt(L"TreeBackdrop", ClampPercent(a.treeBg, 100));
		WritePrivateProfileStringW(kSection, (L"Background" + sfx).c_str(), a.background.c_str(), iniPath.c_str());
		if (a.background.empty() || is_ascii(a.background))
			WritePrivateProfileStringW(kSection, (L"BackgroundHex" + sfx).c_str(), nullptr, iniPath.c_str());
		else
			WritePrivateProfileStringW(kSection, (L"BackgroundHex" + sfx).c_str(), hex_of_utf8(a.background).c_str(), iniPath.c_str());
	}
	for (int g = 0; g < 2; g++) {
		const ModernLookConfig& m = cfg.modernLook[g];
		const std::wstring sfx = GameKeySuffix(g);
		auto put = [&](const wchar_t* base, const std::wstring& v) {
			WritePrivateProfileStringW(kSection, (base + sfx).c_str(), v.c_str(), iniPath.c_str());
		};
		put(L"ModernLookFollow", m.follow ? L"1" : L"0");
		put(L"ModernPanelOpacity", std::to_wstring(ClampWindowOpacity(m.look.windowOpacity)));
		put(L"ModernBgBright", std::to_wstring(ClampPercent(m.look.bgBright, kBgBrightDefault)));
		put(L"ModernGlassBlur", std::to_wstring(ClampPercent(m.look.glassBlur, 0)));
		put(L"ModernTreeBg", std::to_wstring(ClampPercent(m.look.treeBg, 100)));
		put(L"ModernBgScope", m.bgScope == 1 ? L"1" : L"0");
		const std::wstring bg = NormalizeBackgroundFile(m.look.background, true);
		put(L"ModernBackground", bg);
		if (bg.empty() || is_ascii(bg))
			WritePrivateProfileStringW(kSection, (L"ModernBackgroundHex" + sfx).c_str(), nullptr, iniPath.c_str());
		else
			put(L"ModernBackgroundHex", hex_of_utf8(bg));
	}
	// The shared set from the first test builds: migrated above, gone from here on.
	for (const wchar_t* k : { L"WindowOpacity", L"Background", L"BackgroundHex", L"BackgroundBright", L"GlassBlur", L"TreeBackdrop" })
		WritePrivateProfileStringW(kSection, k, nullptr, iniPath.c_str());
	WritePrivateProfileStringW(kSection, L"FontSize",
		std::to_wstring(cfg.fontSize).c_str(), iniPath.c_str());

	for (int i = 0; i < kDictSlotCount; i++) {
		const std::wstring key = kDataDirKeys[i];
		const std::wstring hexKey = key + L"Hex";
		WritePrivateProfileStringW(kSection, key.c_str(), cfg.dataDir[i].c_str(), iniPath.c_str());
		if (cfg.dataDir[i].empty() || is_ascii(cfg.dataDir[i]))
			WritePrivateProfileStringW(kSection, hexKey.c_str(), nullptr, iniPath.c_str()); // nullptr deletes
		else
			WritePrivateProfileStringW(kSection, hexKey.c_str(), hex_of_utf8(cfg.dataDir[i]).c_str(),
			                           iniPath.c_str());
	}
	// The single shared DataDir shipped in no release; drop it rather than leave a
	// dead key that looks like it still does something.
	WritePrivateProfileStringW(kSection, L"DataDir", nullptr, iniPath.c_str());
	WritePrivateProfileStringW(kSection, L"DataDirHex", nullptr, iniPath.c_str());

	WritePrivateProfileStringW(kSection, L"UpdateTranslations",
		cfg.updateTranslations ? L"1" : L"0", iniPath.c_str());
	WritePrivateProfileStringW(kSection, L"AutoApplyAppUpdate",
		cfg.autoApplyAppUpdate ? L"1" : L"0", iniPath.c_str());
	WritePrivateProfileStringW(kSection, L"BetaChannel",
		cfg.betaChannel ? L"1" : L"0", iniPath.c_str());

	WritePrivateProfileStringW(kSection, L"Proxy", cfg.proxy.c_str(), iniPath.c_str());
}

// external translation-data root

// meta.json's load_order, read without pulling in the JSON library: this file is
// linked into every entry point and the array is a flat list of quoted names.
static std::vector<std::string> load_order_of(const std::wstring& metaPath)
{
	std::vector<std::string> out;
	HANDLE h = CreateFileW(metaPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
	                       OPEN_EXISTING, 0, nullptr);
	if (h == INVALID_HANDLE_VALUE) return out;
	std::string text;
	LARGE_INTEGER size{};
	if (GetFileSizeEx(h, &size) && size.QuadPart > 0 && size.QuadPart < (1 << 20)) {
		text.resize((size_t)size.QuadPart);
		DWORD read = 0;
		if (!ReadFile(h, &text[0], (DWORD)text.size(), &read, nullptr) || read != text.size())
			text.clear();
	}
	CloseHandle(h);

	size_t k = text.find("\"load_order\"");
	if (k == std::string::npos) return out;
	size_t open = text.find('[', k), close = text.find(']', k);
	if (open == std::string::npos || close == std::string::npos || close < open) return out;
	for (size_t i = open + 1; i < close;) {
		size_t q = text.find('"', i);
		if (q == std::string::npos || q > close) break;
		size_t e = text.find('"', q + 1);
		if (e == std::string::npos || e > close) break;
		out.push_back(text.substr(q + 1, e - q - 1));
		i = e + 1;
	}
	return out;
}

static std::vector<std::wstring> subdirs_of(const std::wstring& dir)
{
	std::vector<std::wstring> out;
	WIN32_FIND_DATAW fd{};
	HANDLE h = FindFirstFileW((dir + L"*").c_str(), &fd);
	if (h == INVALID_HANDLE_VALUE) return out;
	do {
		std::wstring n = fd.cFileName;
		if (n == L"." || n == L"..") continue;
		if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) out.push_back(n);
	} while (FindNextFileW(h, &fd));
	FindClose(h);
	return out;
}

static int count_json(const std::wstring& dir)
{
	int n = 0;
	WIN32_FIND_DATAW fd{};
	HANDLE h = FindFirstFileW((dir + L"*.json").c_str(), &fd);
	if (h == INVALID_HANDLE_VALUE) return 0;
	do {
		if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) n++;
	} while (FindNextFileW(h, &fd));
	FindClose(h);
	return n;
}

std::wstring BuiltinDictDir(const std::wstring& exeDir, DictSlot slot)
{
	return exeDir + L"Data\\" + DictSlotFolder(slot) + L"\\";
}

// Every <locale>\meta.json directly under `dir`, with its *.json count.
static std::vector<std::pair<std::string, int>> locales_in(const std::wstring& dir)
{
	std::vector<std::pair<std::string, int>> out;
	for (const std::wstring& loc : subdirs_of(dir)) {
		const std::wstring leaf = dir + loc + L"\\";
		if (file_exists(leaf + L"meta.json"))
			out.push_back({ narrow(loc), count_json(leaf) });
	}
	return out;
}

DictDirInfo ResolveDictDir(const std::wstring& exeDir, DictSlot slot, const std::wstring& configured)
{
	const std::wstring builtin = BuiltinDictDir(exeDir, slot);

	DictDirInfo info;
	info.configured = configured;
	info.root = builtin;
	if (configured.empty()) {
		info.status = DataDirStatus::Builtin;
		return info;
	}

	const std::wstring path = with_trailing_sep(configured);
	info.insideInstall = PathIsInside(exeDir, path);
	if (!dir_exists(path)) {
		info.status = DataDirStatus::Missing;
		return info;
	}

	info.found = locales_in(path);

	if (info.found.empty()) {
		// Both off-by-one-level mistakes (picked the zh-rTW folder / picked the Data
		// folder) look alike; name which and hand back the corrected path.
		if (file_exists(path + L"meta.json")) {
			info.status = DataDirStatus::WrongShape;
			std::wstring up = path;
			if (up.size() > 1) up.pop_back();                       // drop trailing '\'
			const size_t cut = up.find_last_of(L'\\');
			if (cut != std::wstring::npos) info.suggestion = up.substr(0, cut + 1);
		} else if (!locales_in(path + DictSlotFolder(slot) + L"\\").empty()) {
			info.status = DataDirStatus::TooShallow;
			info.suggestion = path + DictSlotFolder(slot) + L"\\";
		} else {
			info.status = DataDirStatus::NoDictionaries;
		}
		return info;
	}

	// A dictionary added by a later release is not in an older external copy's
	// load_order, and the engine loads only what load_order names -- so it goes
	// missing with no error anywhere.
	for (const auto& f : info.found) {
		const std::wstring loc = widen(f.first);
		std::vector<std::string> mine = load_order_of(path + loc + L"\\meta.json");
		for (const std::string& name : load_order_of(builtin + loc + L"\\meta.json")) {
			bool have = false;
			for (const std::string& m : mine) if (m == name) { have = true; break; }
			if (!have) info.staleLoadOrder.push_back(f.first + ": " + name);
		}
	}

	info.status = DataDirStatus::External;
	info.root = path;
	return info;
}

bool DictionariesPresentAt(const std::wstring& dest)
{
	return !locales_in(with_trailing_sep(dest)).empty();
}

// installed interface languages

// meta.json's optional "display_name". Same hand-rolled scan as load_order_of:
// this file is linked into every entry point and pulling in the JSON library for
// one string is not worth it. Empty when absent or unreadable.
static std::string display_name_of(const std::wstring& metaPath)
{
	HANDLE h = CreateFileW(metaPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
	                       OPEN_EXISTING, 0, nullptr);
	if (h == INVALID_HANDLE_VALUE) return std::string();
	std::string text;
	LARGE_INTEGER size{};
	if (GetFileSizeEx(h, &size) && size.QuadPart > 0 && size.QuadPart < (1 << 20)) {
		text.resize((size_t)size.QuadPart);
		DWORD read = 0;
		if (!ReadFile(h, &text[0], (DWORD)text.size(), &read, nullptr) || read != text.size())
			text.clear();
	}
	CloseHandle(h);

	const size_t k = text.find("\"display_name\"");
	if (k == std::string::npos) return std::string();
	const size_t colon = text.find(':', k + 14);
	if (colon == std::string::npos) return std::string();
	const size_t q = text.find('"', colon);
	if (q == std::string::npos) return std::string();
	const size_t e = text.find('"', q + 1);
	if (e == std::string::npos) return std::string();
	return text.substr(q + 1, e - q - 1);
}

std::vector<LocaleInfo> ListInstalledLocales(const std::wstring& exeDir, const LauncherConfig& cfg)
{
	std::vector<LocaleInfo> out;

	// English first, always. It has no folder: the engine shows the original text
	// whenever it finds no dictionary, so scanning can never discover it.
	LocaleInfo en;
	en.id = "en";
	en.displayName = "English";
	out.push_back(en);

	for (int s = 0; s < kDictSlotCount; s++) {
		// The slot's ACTUAL folder, external one included -- someone who moved a
		// whole dictionary set out of the install must still see its languages.
		const std::wstring root = ResolveDictDir(exeDir, (DictSlot)s, cfg.dataDir[s]).root;
		for (const std::wstring& loc : subdirs_of(root)) {
			const std::wstring meta = root + loc + L"\\meta.json";
			if (!file_exists(meta)) continue;
			const std::string id = narrow(loc);
			if (id == "en") continue; // already there, and it needs no dictionary

			auto it = out.begin();
			for (; it != out.end(); ++it) if (it->id == id) break;
			if (it == out.end()) {
				LocaleInfo li;
				li.id = id;
				li.displayName = display_name_of(meta);
				if (li.displayName.empty()) li.displayName = id;
				out.push_back(li);
				it = out.end() - 1;
			} else if (it->displayName == it->id) {
				// A later slot may carry the display name the first one omitted.
				std::string dn = display_name_of(meta);
				if (!dn.empty()) it->displayName = dn;
			}
			it->slot[s] = true;
		}
	}

	// en stays pinned at index 0; sort the rest by id so the order does not depend
	// on which slot happened to be scanned first.
	std::sort(out.begin() + 1, out.end(),
	          [](const LocaleInfo& a, const LocaleInfo& b) { return a.id < b.id; });
	return out;
}

int PickLocaleIndex(const std::vector<LocaleInfo>& locales, const std::wstring& want)
{
	if (locales.empty()) return 0;
	const std::string id = narrow(want);
	for (size_t i = 0; i < locales.size(); i++) if (locales[i].id == id) return (int)i;
	for (size_t i = 0; i < locales.size(); i++) if (locales[i].id == "zh-rTW") return (int)i;
	return 0; // en
}

// Delete a folder and everything under it, recursively (RemoveDirectoryW fails
// silently on a non-empty folder; the selftest sandbox is four levels deep).
static void remove_tree(const std::wstring& dir)
{
	const std::wstring d = with_trailing_sep(dir);
	WIN32_FIND_DATAW fd{};
	HANDLE h = FindFirstFileW((d + L"*").c_str(), &fd);
	if (h != INVALID_HANDLE_VALUE) {
		do {
			std::wstring n = fd.cFileName;
			if (n == L"." || n == L"..") continue;
			if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) remove_tree(d + n);
			else DeleteFileW((d + n).c_str());
		} while (FindNextFileW(h, &fd));
		FindClose(h);
	}
	RemoveDirectoryW(d.c_str());
}

static int copy_tree(const std::wstring& src, const std::wstring& dst, std::string* err)
{
	if (!dir_exists(dst) && !CreateDirectoryW(dst.c_str(), nullptr) &&
	    GetLastError() != ERROR_ALREADY_EXISTS) {
		if (err) *err = u8"無法建立資料夾：" + narrow(dst);
		return -1;
	}
	int n = 0;
	WIN32_FIND_DATAW fd{};
	HANDLE h = FindFirstFileW((src + L"*").c_str(), &fd);
	if (h == INVALID_HANDLE_VALUE) return 0;
	do {
		std::wstring name = fd.cFileName;
		if (name == L"." || name == L"..") continue;
		if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
			int sub = copy_tree(src + name + L"\\", dst + name + L"\\", err);
			if (sub < 0) { FindClose(h); return -1; }
			n += sub;
		} else if (CopyFileW((src + name).c_str(), (dst + name).c_str(), FALSE)) {
			n++;
		} else {
			if (err) *err = u8"無法複製：" + narrow(name);
			FindClose(h);
			return -1;
		}
	} while (FindNextFileW(h, &fd));
	FindClose(h);
	return n;
}

int CopyBuiltinDictionary(const std::wstring& exeDir, DictSlot slot,
                          const std::wstring& dest, std::string* err)
{
	const std::wstring src = BuiltinDictDir(exeDir, slot);
	const std::wstring dst = with_trailing_sep(dest);
	if (dst.empty()) {
		if (err) *err = u8"沒有選擇資料夾";
		return -1;
	}
	if (!dir_exists(src)) {
		if (err) *err = u8"內建資料夾裡沒有這一組字典";
		return -1;
	}
	int n = copy_tree(src, dst, err);
	if (n == 0 && err) *err = u8"內建資料夾裡沒有可複製的字典";
	return n <= 0 ? -1 : n;
}

static std::wstring lower_ext(const std::wstring& v)
{
	const size_t dot = v.rfind(L'.');
	if (dot == std::wstring::npos) return L"";
	std::wstring ext = v.substr(dot + 1);
	for (auto& ch : ext) ch = (wchar_t)towlower(ch);
	return ext;
}

static bool is_image_ext(const std::wstring& ext)
{
	return ext == L"png" || ext == L"jpg" || ext == L"jpeg" || ext == L"webp";
}

bool IsVideoBackground(const std::wstring& v)
{
	const std::wstring ext = lower_ext(v);
	return ext == L"mp4" || ext == L"webm";
}

std::wstring NormalizeBackgroundFile(const std::wstring& v, bool allowVideo)
{
	if (v.empty() || v.size() > 200 || v[0] == L'.') return L"";
	if (v.find_first_of(L"\\/:*?\"<>|") != std::wstring::npos) return L"";
	return is_image_ext(lower_ext(v)) || (allowVideo && IsVideoBackground(v)) ? v : L"";
}

std::wstring NormalizeModernTheme(const std::wstring& v)
{
	for (const wchar_t* t : { L"slate", L"light", L"contrast", L"parchment" })
		if (v == t) return v;
	return L"slate";
}

std::wstring NormalizeModernAccent(const std::wstring& v)
{
	if (v.size() != 7 || v[0] != L'#') return L"";
	std::wstring out = L"#";
	for (size_t i = 1; i < 7; i++) {
		wchar_t ch = v[i];
		if (ch >= L'A' && ch <= L'F') ch = (wchar_t)(ch - L'A' + L'a');
		if (!((ch >= L'0' && ch <= L'9') || (ch >= L'a' && ch <= L'f'))) return L"";
		out += ch;
	}
	return out;
}

std::wstring NormalizeModernFont(const std::wstring& v)
{
	if (v.empty() || v.size() > 120) return L"";
	if (v.find_first_of(L"\\/:*?\"<>|") != std::wstring::npos || v[0] == L'.') return L"";
	if (v.size() < 5 || _wcsicmp(v.c_str() + v.size() - 4, L".ttf") != 0) return L"";
	return v;
}

std::vector<std::wstring> ListAvailableFonts(const std::wstring& exeDir)
{
	std::vector<std::wstring> out;
	WIN32_FIND_DATAW fd{};
	HANDLE h = FindFirstFileW((exeDir + L"Fonts\\*.ttf").c_str(), &fd);
	if (h != INVALID_HANDLE_VALUE) {
		do {
			if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
				out.push_back(fd.cFileName);
		} while (FindNextFileW(h, &fd));
		FindClose(h);
	}
	return out;
}

std::wstring BackgroundsDir(const std::wstring& exeDir)
{
	const std::wstring dir = exeDir + L"PobTools\\Backgrounds\\";
	CreateDirectoryW((exeDir + L"PobTools").c_str(), nullptr);
	CreateDirectoryW(dir.c_str(), nullptr);
	return dir;
}

std::vector<std::wstring> ListAvailableBackgrounds(const std::wstring& exeDir, bool includeVideo)
{
	std::vector<std::wstring> out;
	const std::wstring dir = BackgroundsDir(exeDir);
	WIN32_FIND_DATAW fd{};
	HANDLE h = FindFirstFileW((dir + L"*").c_str(), &fd);
	if (h != INVALID_HANDLE_VALUE) {
		do {
			if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
			std::wstring name = fd.cFileName;
			if (is_image_ext(lower_ext(name)) || (includeVideo && IsVideoBackground(name)))
				out.push_back(name);
		} while (FindNextFileW(h, &fd));
		FindClose(h);
	}
	std::sort(out.begin(), out.end());
	return out;
}

std::wstring ResolveBackgroundPath(const std::wstring& exeDir, const std::wstring& file)
{
	if (file.empty()) return std::wstring();
	const std::wstring p = BackgroundsDir(exeDir) + file;
	return file_exists(p) ? p : std::wstring();
}

std::wstring ResolveFontPath(const std::wstring& exeDir, const std::wstring& fontFile)
{
	const std::wstring dir = exeDir + L"Fonts\\";
	auto tryName = [&](const std::wstring& f) -> std::wstring {
		return (!f.empty() && file_exists(dir + f)) ? dir + f : std::wstring();
	};
	std::wstring p = tryName(fontFile);
	if (p.empty()) p = tryName(kDefaultFontFile);
	if (p.empty()) p = tryName(L"FZ_ZY.ttf");
	if (p.empty()) {
		auto all = ListAvailableFonts(exeDir);
		if (!all.empty()) p = dir + all[0];
	}
	if (p.empty()) p = dir + fontFile; // last resort; caller handles a failed read
	return p;
}

std::vector<std::wstring> FallbackFontPaths(const std::wstring& exeDir, const std::wstring& fontFile)
{
	const std::wstring primary = ResolveFontPath(exeDir, fontFile);
	std::vector<std::wstring> out;
	for (const std::wstring& f : ListAvailableFonts(exeDir)) {
		const std::wstring p = exeDir + L"Fonts\\" + f;
		if (_wcsicmp(p.c_str(), primary.c_str()) != 0) out.push_back(p);
	}
	return out;
}

std::wstring ResolveConfiguredFontPath(const std::wstring& exeDir)
{
	wchar_t fbuf[128];
	read_ini_str(exeDir + L"pob-zh.ini", L"Font", kDefaultFontFile, fbuf, 128);
	std::wstring f = fbuf;
	if (f.empty()) f = kDefaultFontFile;
	return ResolveFontPath(exeDir, f);
}

// <install dir>\<file> as bytes; empty when missing, unreadable or over 4 MB.
static std::string read_install_file(const std::wstring& installDir, const wchar_t* file)
{
	HANDLE h = CreateFileW((installDir + L"\\" + file).c_str(), GENERIC_READ, FILE_SHARE_READ,
	                       nullptr, OPEN_EXISTING, 0, nullptr);
	if (h == INVALID_HANDLE_VALUE) return std::string();
	std::string xml;
	LARGE_INTEGER size{};
	if (GetFileSizeEx(h, &size) && size.QuadPart > 0 && size.QuadPart < (1ll << 22)) {
		xml.resize((size_t)size.QuadPart);
		DWORD read = 0;
		if (!ReadFile(h, &xml[0], (DWORD)xml.size(), &read, nullptr) || read != xml.size()) xml.clear();
	}
	CloseHandle(h);
	return xml;
}

// Best-effort POB version from <install dir>\manifest.xml. The attribute order
// differs between installs (platform can precede or follow number), so find the
// <Version tag first, then number="..." inside it.
static std::string read_pob_version(const std::wstring& installDir)
{
	const std::string xml = read_install_file(installDir, L"manifest.xml");
	if (xml.empty()) return std::string();

	size_t tag = xml.find("<Version");
	if (tag == std::string::npos) return std::string();
	size_t end = xml.find('>', tag);
	if (end == std::string::npos) return std::string();
	size_t attr = xml.find("number=\"", tag);
	if (attr == std::string::npos || attr > end) return std::string();
	attr += 8;
	size_t close = xml.find('"', attr);
	if (close == std::string::npos || close > end) return std::string();
	std::string v = xml.substr(attr, close - attr);
	// Release builds are "2.57.1"; the beta branch stamps "2.67.2-ed354c2f8"
	// (dash, hex letters). Cap 25: longer than any real stamp, short enough that
	// markup or a corrupt attribute still reads as garbage.
	if (v.empty() || v.size() > 25) return std::string();
	for (char c : v) {
		const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
		                (c >= 'A' && c <= 'Z') || c == '.' || c == '-';
		if (!ok) return std::string();
	}
	return v;
}

static bool dir_has_launch_lua(const std::wstring& dir)
{
	return file_exists(dir + L"\\Launch.lua");
}

// Folder-name heuristic: the PoE2 fork ships as *-PoE2-* and users keep "poe2"
// in renamed copies; everything else is treated as a PoE1 install.
static bool name_looks_poe2(const std::wstring& name)
{
	std::wstring low;
	low.reserve(name.size());
	for (wchar_t c : name) low.push_back((wchar_t)towlower(c));
	return low.find(L"poe2") != std::wstring::npos;
}

// 1 / 2 from POB's own files, so renamed folders still classify; 0 = undecided.
// Launch.lua: APP_NAME = "Path of Building" / "Path of Building (PoE2)".
static int launch_lua_game(const std::wstring& dir)
{
	const std::string lua = read_install_file(dir, L"Launch.lua");
	const size_t at = lua.find("APP_NAME");
	if (at == std::string::npos) return 0;
	const std::string line = lua.substr(at, lua.find('\n', at) - at);
	if (line.find("PoE2") != std::string::npos) return 2;
	if (line.find("\"Path of Building\"") != std::string::npos) return 1; // exact value; anything new falls to the manifest
	return 0;
}

// manifest.xml: the update URLs name the PathOfBuilding or PathOfBuilding-PoE2 repo.
static int manifest_game(const std::wstring& dir)
{
	const std::string xml = read_install_file(dir, L"manifest.xml");
	if (xml.find("/PathOfBuilding-PoE2/") != std::string::npos) return 2;
	if (xml.find("/PathOfBuilding/") != std::string::npos) return 1;
	return 0;
}

bool PobDirIsPoe2(const std::wstring& dir)
{
	std::wstring d = dir;
	while (!d.empty() && (d.back() == L'\\' || d.back() == L'/')) d.pop_back();
	int g = launch_lua_game(d);
	if (!g) g = manifest_game(d);
	if (g) return g == 2;
	const size_t slash = d.find_last_of(L"\\/");
	return name_looks_poe2(slash == std::wstring::npos ? d : d.substr(slash + 1));
}

InstallInfo DetectInstalls(const std::wstring& exeDir)
{
	InstallInfo info;

	// 1) canonical names first, unless the manifest says the folder is the other game.
	static const wchar_t* kPoe1Names[] = { L"PathOfBuildingCommunity", L"PathOfBuildingCommunity-Portable" };
	static const wchar_t* kPoe2Names[] = { L"PathOfBuildingCommunity-PoE2-Portable" };
	for (const wchar_t* n : kPoe1Names)
		if (info.poe1Dir.empty() && dir_has_launch_lua(exeDir + n) && !PobDirIsPoe2(exeDir + n)) info.poe1Dir = exeDir + n;
	for (const wchar_t* n : kPoe2Names)
		if (info.poe2Dir.empty() && dir_has_launch_lua(exeDir + n) && PobDirIsPoe2(exeDir + n)) info.poe2Dir = exeDir + n;

	// 2) any other first-level subfolder holding Launch.lua; manifest, then the
	//    folder name, decides the game slot. Sorted so a multi-candidate pick is deterministic.
	if (info.poe1Dir.empty() || info.poe2Dir.empty()) {
		std::vector<std::wstring> subs;
		WIN32_FIND_DATAW fd{};
		HANDLE h = FindFirstFileW((exeDir + L"*").c_str(), &fd);
		if (h != INVALID_HANDLE_VALUE) {
			do {
				if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
				if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
				// POB beside the exe (case 3) stages its background update here, Launch.lua included.
				if (_wcsicmp(fd.cFileName, L"Update") == 0) continue;
				subs.push_back(fd.cFileName);
			} while (FindNextFileW(h, &fd));
			FindClose(h);
		}
		std::sort(subs.begin(), subs.end());
		for (const std::wstring& name : subs) {
			std::wstring full = exeDir + name;
			if (full == info.poe1Dir || full == info.poe2Dir) continue;
			if (!dir_has_launch_lua(full)) continue;
			std::wstring& slot = PobDirIsPoe2(full) ? info.poe2Dir : info.poe1Dir;
			if (slot.empty()) slot = full;
		}
	}

	// 3) pob-zh.exe dropped inside a POB folder (or POB unpacked beside the exe):
	//    Launch.lua right next to the exe, classified like the others (PobDirIsPoe2).
	if (file_exists(exeDir + L"Launch.lua")) {
		std::wstring trimmed = exeDir;
		while (!trimmed.empty() && (trimmed.back() == L'\\' || trimmed.back() == L'/')) trimmed.pop_back();
		std::wstring& slot = PobDirIsPoe2(trimmed) ? info.poe2Dir : info.poe1Dir;
		if (slot.empty() && !trimmed.empty()) slot = trimmed;
	}

	if (!info.poe1Dir.empty()) {
		info.poe1Lua = info.poe1Dir + L"\\Launch.lua";
		info.poe1Version = read_pob_version(info.poe1Dir);
	}
	if (!info.poe2Dir.empty()) {
		info.poe2Lua = info.poe2Dir + L"\\Launch.lua";
		info.poe2Version = read_pob_version(info.poe2Dir);
	}
	return info;
}

std::wstring FindPoe1Dir(const std::wstring& exeDir)
{
	std::wstring d = DetectInstalls(exeDir).poe1Dir;
	if (!d.empty()) d += L'\\';
	return d;
}

// --detect-selftest

static bool st_mkdir(const std::wstring& p)
{
	return CreateDirectoryW(p.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS;
}

static bool st_touch(const std::wstring& p)
{
	HANDLE h = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h == INVALID_HANDLE_VALUE) return false;
	CloseHandle(h);
	return true;
}

// shallow recursive delete; the selftest sandboxes are at most two levels deep
static void st_rmtree(const std::wstring& dir)
{
	WIN32_FIND_DATAW fd{};
	HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
	if (h != INVALID_HANDLE_VALUE) {
		do {
			if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
			std::wstring p = dir + L"\\" + fd.cFileName;
			if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) st_rmtree(p);
			else DeleteFileW(p.c_str());
		} while (FindNextFileW(h, &fd));
		FindClose(h);
	}
	RemoveDirectoryW(dir.c_str());
}

int RunDetectInstallsSelfTest(const std::wstring& exeDir)
{
	wchar_t tmp[MAX_PATH];
	DWORD n = GetTempPathW(MAX_PATH, tmp);
	if (n == 0 || n >= MAX_PATH) return 1;
	std::wstring root = std::wstring(tmp) + L"pobtools_detect_st";
	st_rmtree(root);
	if (!st_mkdir(root)) return 1;

	std::string report;
	int failures = 0;
	auto ascii_narrow = [](const std::wstring& w) {
		std::string s;
		for (wchar_t c : w) s.push_back(c < 128 ? (char)c : '?');
		return s;
	};
	auto check = [&](const char* name, bool ok, const std::string& detail) {
		report += std::string(ok ? "PASS " : "FAIL ") + name +
		          (detail.empty() ? "" : "  (" + detail + ")") + "\n";
		if (!ok) failures++;
	};
	// sandbox exe-root: each listed subfolder gets a Launch.lua inside
	int caseNo = 0;
	auto makeRoot = [&](std::initializer_list<const wchar_t*> pobDirs, bool rootLua,
	                    const wchar_t* rootName = nullptr) {
		std::wstring r = rootName ? root + L"\\" + rootName
		                          : root + L"\\case" + std::to_wstring(++caseNo);
		st_mkdir(r);
		for (const wchar_t* d : pobDirs) {
			st_mkdir(r + L"\\" + d);
			st_touch(r + L"\\" + d + L"\\Launch.lua");
		}
		if (rootLua) st_touch(r + L"\\Launch.lua");
		return r + L"\\"; // production exeDir always carries a trailing backslash
	};

	{ // T1: both canonical folders resolve exactly as before
		std::wstring r = makeRoot({ L"PathOfBuildingCommunity", L"PathOfBuildingCommunity-PoE2-Portable" }, false);
		InstallInfo i = DetectInstalls(r);
		check("T1 canonical both",
		      i.poe1Dir == r + L"PathOfBuildingCommunity" &&
		      i.poe2Dir == r + L"PathOfBuildingCommunity-PoE2-Portable" &&
		      i.poe1Lua == i.poe1Dir + L"\\Launch.lua" &&
		      i.poe2Lua == i.poe2Dir + L"\\Launch.lua",
		      ascii_narrow(i.poe1Dir + L" | " + i.poe2Dir));
	}
	{ // T2: the official portable folder name counts as PoE1
		std::wstring r = makeRoot({ L"PathOfBuildingCommunity-Portable" }, false);
		InstallInfo i = DetectInstalls(r);
		check("T2 portable name",
		      i.poe1Dir == r + L"PathOfBuildingCommunity-Portable" && i.poe2Dir.empty(),
		      ascii_narrow(i.poe1Dir));
	}
	{ // T3: arbitrary names, classified by the "poe2" substring
		std::wstring r = makeRoot({ L"MyPob", L"PathOfBuilding-PoE2" }, false);
		InstallInfo i = DetectInstalls(r);
		check("T3 arbitrary names",
		      i.poe1Dir == r + L"MyPob" && i.poe2Dir == r + L"PathOfBuilding-PoE2",
		      ascii_narrow(i.poe1Dir + L" | " + i.poe2Dir));
	}
	{ // T4: Launch.lua next to the exe itself; slot from the folder's own name
		std::wstring r1 = makeRoot({}, true, L"case4_plain");
		InstallInfo a = DetectInstalls(r1);
		std::wstring r2 = makeRoot({}, true, L"case4_poe2_copy");
		InstallInfo b = DetectInstalls(r2);
		check("T4 root-level lua",
		      a.poe1Dir + L"\\" == r1 && a.poe2Dir.empty() &&
		      b.poe2Dir + L"\\" == r2 && b.poe1Dir.empty(),
		      ascii_narrow(a.poe1Dir + L" | " + b.poe2Dir));
	}
	{ // T5: canonical wins over a renamed sibling that sorts first
		std::wstring r = makeRoot({ L"AAA_Renamed", L"PathOfBuildingCommunity" }, false);
		InstallInfo i = DetectInstalls(r);
		check("T5 canonical priority", i.poe1Dir == r + L"PathOfBuildingCommunity", ascii_narrow(i.poe1Dir));
	}
	{ // T6: subfolders without Launch.lua are ignored
		std::wstring r = makeRoot({}, false, L"case6");
		st_mkdir(root + L"\\case6\\engine");
		st_mkdir(root + L"\\case6\\Data");
		InstallInfo i = DetectInstalls(r);
		check("T6 none", i.poe1Dir.empty() && i.poe2Dir.empty() && i.poe1Lua.empty(), "");
	}
	{ // T7: FindPoe1Dir contract (trailing backslash / empty)
		std::wstring r = makeRoot({ L"MyPob" }, false);
		std::wstring d = FindPoe1Dir(r);
		std::wstring none = FindPoe1Dir(root + L"\\case6\\");
		check("T7 FindPoe1Dir", d == r + L"MyPob\\" && none.empty(), ascii_narrow(d));
	}

	// 寫入 manifest.xml(內容為 ASCII)
	auto writeManifest = [&](const std::wstring& dir, bool poe2) {
		const char* body = poe2
			? "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<PoBVersion>\n"
			  "\t<Version branch=\"beta\" platform=\"win32\" number=\"0.23.1\"/>\n"
			  "\t<Source part=\"program\" url=\"https://raw.githubusercontent.com/PathOfBuildingCommunity/PathOfBuilding-PoE2/{branch}/src/\"/>\n"
			  "</PoBVersion>\n"
			: "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<PoBVersion>\n"
			  "\t<Version branch=\"master\" number=\"2.67.2\" platform=\"win32\"/>\n"
			  "\t<Source part=\"default\" url=\"https://raw.githubusercontent.com/PathOfBuildingCommunity/PathOfBuilding/{branch}/\"/>\n"
			  "\t<Source part=\"program\" url=\"https://raw.githubusercontent.com/PathOfBuildingCommunity/PathOfBuilding/{branch}/src/\"/>\n"
			  "</PoBVersion>\n";
		HANDLE fh = CreateFileW((dir + L"\\manifest.xml").c_str(), GENERIC_WRITE, 0, nullptr,
		                        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (fh == INVALID_HANDLE_VALUE) return;
		DWORD w = 0;
		WriteFile(fh, body, (DWORD)strlen(body), &w, nullptr);
		CloseHandle(fh);
	};

	{ // T8: 改名的 2 代資料夾依 manifest 內容歸 2 代
		std::wstring r = makeRoot({ L"MyPob" }, false, L"case8");
		writeManifest(r + L"MyPob", true);
		InstallInfo i = DetectInstalls(r);
		check("T8 renamed poe2 by manifest",
		      i.poe2Dir == r + L"MyPob" && i.poe1Dir.empty(),
		      ascii_narrow(i.poe1Dir + L" | " + i.poe2Dir));
	}
	{ // T9: 名稱含 poe2 但 manifest 是 1 代,依內容歸 1 代
		std::wstring r = makeRoot({ L"poe2_backup" }, false, L"case9");
		writeManifest(r + L"poe2_backup", false);
		InstallInfo i = DetectInstalls(r);
		check("T9 poe2 name but poe1 manifest",
		      i.poe1Dir == r + L"poe2_backup" && i.poe2Dir.empty(),
		      ascii_narrow(i.poe1Dir + L" | " + i.poe2Dir));
	}
	{ // T10: 官方 1 代名稱但 manifest 是 2 代,內容優先於名稱
		std::wstring r = makeRoot({ L"PathOfBuildingCommunity", L"Other" }, false, L"case10");
		writeManifest(r + L"PathOfBuildingCommunity", true);
		writeManifest(r + L"Other", false);
		InstallInfo i = DetectInstalls(r);
		check("T10 canonical name but poe2 manifest",
		      i.poe2Dir == r + L"PathOfBuildingCommunity" && i.poe1Dir == r + L"Other",
		      ascii_narrow(i.poe1Dir + L" | " + i.poe2Dir));
	}
	{ // T11: exe 同層的 POB,資料夾名無 poe2 仍依 manifest 歸 2 代
		std::wstring r = makeRoot({}, true, L"case11_plain");
		writeManifest(root + L"\\case11_plain", true);
		InstallInfo i = DetectInstalls(r);
		check("T11 root-level poe2 by manifest",
		      i.poe2Dir + L"\\" == r && i.poe1Dir.empty(),
		      ascii_narrow(i.poe1Dir + L" | " + i.poe2Dir));
	}

	// 覆寫 Launch.lua:前面放雜行,模擬真檔 APP_NAME 不在第一行
	auto writeLaunch = [&](const std::wstring& dir, bool poe2) {
		std::string body = "#@\n-- Path of Building\n--\n-- Module: Launch\n\nlocal x = 1\n";
		body += poe2 ? "APP_NAME = \"Path of Building (PoE2)\"\n" : "APP_NAME = \"Path of Building\"\n";
		body += "\nlocal y = 2\n";
		HANDLE fh = CreateFileW((dir + L"\\Launch.lua").c_str(), GENERIC_WRITE, 0, nullptr,
		                        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (fh == INVALID_HANDLE_VALUE) return;
		DWORD w = 0;
		WriteFile(fh, body.data(), (DWORD)body.size(), &w, nullptr);
		CloseHandle(fh);
	};

	{ // T12: 名稱不含 poe2、無 manifest,只靠 Launch.lua 的 APP_NAME 歸 2 代
		std::wstring r = makeRoot({ L"MyPob2x" }, false, L"case12");
		writeLaunch(r + L"MyPob2x", true);
		InstallInfo i = DetectInstalls(r);
		check("T12 poe2 by Launch.lua only",
		      i.poe2Dir == r + L"MyPob2x" && i.poe1Dir.empty(),
		      ascii_narrow(i.poe1Dir + L" | " + i.poe2Dir));
	}
	{ // T13: Launch.lua 優先於 manifest 與資料夾名稱
		std::wstring r = makeRoot({ L"poe2_old" }, false, L"case13");
		writeLaunch(r + L"poe2_old", false);
		writeManifest(r + L"poe2_old", true);
		InstallInfo i = DetectInstalls(r);
		check("T13 Launch.lua beats manifest and name",
		      i.poe1Dir == r + L"poe2_old" && i.poe2Dir.empty(),
		      ascii_narrow(i.poe1Dir + L" | " + i.poe2Dir));
	}
	{ // T14: exe 與 POB 同層時,POB 背景更新暫存的 Update\Launch.lua 不算安裝
		std::wstring r = makeRoot({ L"Update" }, true, L"case14");
		writeManifest(r + L"Update", false); // UpdateCheck.lua 也會存 Update\manifest.xml
		InstallInfo i = DetectInstalls(r);
		check("T14 POB updater staging dir is not an install",
		      i.poe1Dir + L"\\" == r && i.poe2Dir.empty(),
		      ascii_narrow(i.poe1Dir + L" | " + i.poe2Dir));
	}

	report += failures ? "RESULT FAIL\n" : "RESULT PASS\n";
	CreateDirectoryW((exeDir + L"PobTools").c_str(), nullptr);
	HANDLE h = CreateFileW((exeDir + L"PobTools\\detect_selftest.txt").c_str(), GENERIC_WRITE, 0,
	                       nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h != INVALID_HANDLE_VALUE) {
		DWORD w = 0;
		WriteFile(h, report.data(), (DWORD)report.size(), &w, nullptr);
		CloseHandle(h);
	}
	st_rmtree(root);
	return failures ? 2 : 0;
}

// launcher config selftest: LoadLauncherConfig is a pure function of an ini file,
// so it is exercised with synthetic files and no window.
int RunLauncherConfigSelfTest(const std::wstring& exeDir)
{
	wchar_t tmp[MAX_PATH];
	DWORD n = GetTempPathW(MAX_PATH, tmp);
	if (n == 0 || n >= MAX_PATH) return 1;
	const std::wstring ini = std::wstring(tmp) + L"pobtools_cfg_st.ini";

	std::string report;
	int failures = 0;
	auto check = [&](const char* name, bool ok, const std::string& detail = "") {
		report += std::string(ok ? "PASS " : "FAIL ") + name +
		          (detail.empty() ? "" : "  (" + detail + ")") + "\n";
		if (!ok) failures++;
	};
	// The env vars would override Game/Locale and make these cases lie.
	SetEnvironmentVariableW(L"POB_GAME", nullptr);
	SetEnvironmentVariableW(L"POB_LOCALE", nullptr);

	auto write = [&](const wchar_t* section, std::initializer_list<std::pair<const wchar_t*, const wchar_t*>> kv) {
		DeleteFileW(ini.c_str());
		for (const auto& p : kv)
			WritePrivateProfileStringW(section, p.first, p.second, ini.c_str());
	};
	auto mode = [&]() { return (int)LoadLauncherConfig(ini).exitMode; };
	auto tab  = [&]() { return (int)LoadLauncherConfig(ini).startupTab; };

	write(L"PobTools", { { L"ReturnToLauncher", L"1" } });
	check("T1 old ReturnToLauncher=1 migrates to ReturnAfterExit", mode() == 1, std::to_string(mode()));

	write(L"PobTools", { { L"ReturnToLauncher", L"0" } });
	check("T2 old ReturnToLauncher=0 migrates to CloseLauncher", mode() == 0, std::to_string(mode()));

	write(L"PobTools", { { L"ExitMode", L"2" }, { L"ReturnToLauncher", L"1" } });
	check("T3 ExitMode wins over the legacy key", mode() == 2, std::to_string(mode()));

	write(L"PobTools", { { L"ExitMode", L"7" } });
	check("T4 out-of-range ExitMode clamps to CloseLauncher", mode() == 0, std::to_string(mode()));

	write(L"PobTools", { { L"ExitMode", L"abc" } });
	check("T5 non-numeric ExitMode clamps to CloseLauncher", mode() == 0, std::to_string(mode()));

	write(L"PobTools", { { L"Game", L"poe1" } });
	check("T6 no exit-mode keys at all defaults to CloseLauncher", mode() == 0, std::to_string(mode()));

	write(L"PoeCharm", { { L"ReturnToLauncher", L"1" } });
	check("T7 legacy [PoeCharm] section still migrates", mode() == 1, std::to_string(mode()));

	write(L"PobTools", { { L"StartupTab", L"1" } });
	check("T8 StartupTab=1 selects the version tab", tab() == 1, std::to_string(tab()));
	write(L"PobTools", { { L"StartupTab", L"5" } });
	check("T9 out-of-range StartupTab clamps to Home", tab() == 0, std::to_string(tab()));

	// Window mode: an ini that says nothing must land on the old (non-tabbed) behaviour.
	auto wm = [&]() { return (int)LoadLauncherConfig(ini).windowMode; };
	write(L"PobTools", { { L"Game", L"poe1" } });
	check("T8b no WindowMode key defaults to Separate", wm() == 0, std::to_string(wm()));
	write(L"PobTools", { { L"WindowMode", L"1" } });
	check("T8c WindowMode=1 selects Tabbed", wm() == 1, std::to_string(wm()));
	write(L"PobTools", { { L"WindowMode", L"7" } });
	check("T8d an unknown WindowMode falls back to Separate", wm() == 0, std::to_string(wm()));
	// UiMode (the new interface): same shape, same fallback rule.
	auto um = [&]() { return LoadLauncherConfig(ini).uiMode; };
	write(L"PobTools", { { L"Game", L"poe1" } });
	check("T8e no UiMode key defaults to classic (0)", um() == 0, std::to_string(um()));
	write(L"PobTools", { { L"UiMode", L"1" } });
	check("T8f UiMode=1 selects the new interface", um() == 1, std::to_string(um()));
	write(L"PobTools", { { L"UiMode", L"modern" } });
	check("T8g an unknown UiMode falls back to classic", um() == 0, std::to_string(um()));
	write(L"PobTools", { { L"UiMode", L"2" } });
	check("T8h UiMode=2 selects theme 2", um() == 2, std::to_string(um()));
	write(L"PobTools", { { L"UiMode", L"3" } });
	check("T8i UiMode=3 falls back to classic", um() == 0, std::to_string(um()));
	write(L"PobTools", { { L"UiMode", L"-1" } });
	check("T8i2 UiMode=-1 falls back to classic", um() == 0, std::to_string(um()));
	for (int m = 0; m <= 2; m++) {
		DeleteFileW(ini.c_str());
		LauncherConfig c;
		c.uiMode = m;
		SaveLauncherConfig(ini, c);
		check(("T8j UiMode round-trips " + std::to_string(m)).c_str(), um() == m, std::to_string(um()));
	}
	check("T8k ModernUiPage(1) is index.html", std::wstring(ModernUiPage(1)) == L"index.html");
	check("T8k2 ModernUiPage(2) is theme2.html", std::wstring(ModernUiPage(2)) == L"theme2.html");
	check("T8k3 ModernUiPage(0) falls back to index.html", std::wstring(ModernUiPage(0)) == L"index.html");
	check("T8k4 ModernUiPage(7) falls back to index.html", std::wstring(ModernUiPage(7)) == L"index.html");

	// round trip, including the mirrored legacy key
	for (int m = 0; m <= 2; m++) {
		DeleteFileW(ini.c_str());
		LauncherConfig c;
		c.exitMode = (LaunchExitMode)m;
		c.startupTab = (m == 1) ? StartupTab::Versions : StartupTab::Home;
		c.windowMode = (m == 2) ? WindowMode::Tabbed : WindowMode::Separate;
		c.fontFile = kDefaultFontFile;
		SaveLauncherConfig(ini, c);
		LauncherConfig back = LoadLauncherConfig(ini);
		const int legacy = GetPrivateProfileIntW(kSection, L"ReturnToLauncher", -1, ini.c_str());
		check(("T10 round trip exit mode " + std::to_string(m)).c_str(),
		      (int)back.exitMode == m && (int)back.startupTab == (int)c.startupTab &&
		      (int)back.windowMode == (int)c.windowMode &&
		      legacy == (m == 1 ? 1 : 0),
		      "legacy=" + std::to_string(legacy));
	}

	// external data root

	// T11 -- the prefix traps: "Data2" must not count as inside "Data".
	check("T11a exact folder counts as inside",      PathIsInside(L"D:\\app\\", L"D:\\app"));
	check("T11b case-insensitive",                   PathIsInside(L"D:\\App\\Data", L"d:\\app\\data\\poe1"));
	check("T11c trailing backslash irrelevant",      PathIsInside(L"D:\\app\\Data\\", L"D:\\app\\Data"));
	check("T11d sibling with a shared prefix is NOT inside", !PathIsInside(L"D:\\app\\Data", L"D:\\app\\Data2"));
	check("T11e unrelated path is not inside",       !PathIsInside(L"D:\\app", L"E:\\elsewhere"));
	check("T11f empty parent is never inside",       !PathIsInside(L"", L"D:\\app"));

	// T12 -- a path longer than the 128-wchar buffers the other keys use.
	{
		std::wstring longPath = L"D:\\";
		while (longPath.size() < 400) longPath += L"translation_working_copy\\";
		DeleteFileW(ini.c_str());
		LauncherConfig c;
		c.dataDir[0] = longPath;
		SaveLauncherConfig(ini, c);
		LauncherConfig back = LoadLauncherConfig(ini);
		check("T12 long DataDir round-trips without truncation", back.dataDir[0] == longPath,
		      "len " + std::to_string(back.dataDir[0].size()) + " vs " + std::to_string(longPath.size()));
	}

	// T13/T14 -- the hex copy exists for the codepage switch; it must appear only
	// when it is needed, or the ini stops being hand-editable for everyone else.
	{
		const std::wstring zh = L"D:\\翻譯\\工作副本\\";
		DeleteFileW(ini.c_str());
		LauncherConfig c;
		c.dataDir[0] = zh;
		SaveLauncherConfig(ini, c);
		std::wstring hex = read_ini_path(ini, L"DataDirPoe1Hex");
		LauncherConfig back = LoadLauncherConfig(ini);
		check("T13 non-ASCII DataDir round-trips and writes a hex copy",
		      back.dataDir[0] == zh && !hex.empty(), narrow(hex));

		DeleteFileW(ini.c_str());
		c.dataDir[0] = L"D:\\plain\\ascii\\";
		SaveLauncherConfig(ini, c);
		check("T14 ASCII DataDir writes no hex key",
		      read_ini_path(ini, L"DataDirPoe1Hex").empty() &&
		          LoadLauncherConfig(ini).dataDir[0] == L"D:\\plain\\ascii\\");
	}

	// T15 -- when the two spellings disagree (an ANSI-mangled raw value is exactly
	// how that happens), the codepage-proof one has to win.
	write(L"PobTools", { { L"DataDirPoe1", L"D:\\mojibake" },
	                     { L"DataDirPoe1Hex", hex_of_utf8(L"D:\\good\\").c_str() } });
	check("T15 hex copy wins over a disagreeing raw value",
	      LoadLauncherConfig(ini).dataDir[0] == L"D:\\good\\");

	// T16 -- but a corrupt hex value must not throw the setting away.
	write(L"PobTools", { { L"DataDirPoe1", L"D:\\raw\\" }, { L"DataDirPoe1Hex", L"zznothex" } });
	check("T16 unparseable hex falls back to the raw value",
	      LoadLauncherConfig(ini).dataDir[0] == L"D:\\raw\\");

	// T16b -- the legacy single shared DataDir (never shipped) is dropped on save.
	write(L"PobTools", { { L"DataDir", L"D:\\old" }, { L"DataDirHex", L"6162" } });
	{
		LauncherConfig c = LoadLauncherConfig(ini);
		SaveLauncherConfig(ini, c);
		check("T16b the obsolete shared DataDir key is removed on save",
		      read_ini_path(ini, L"DataDir").empty() && read_ini_path(ini, L"DataDirHex").empty());
	}

	// T17 -- the update toggle. Default ON.
	write(L"PobTools", { { L"Game", L"poe1" } });
	check("T17a UpdateTranslations defaults to on", LoadLauncherConfig(ini).updateTranslations);
	for (int on = 0; on <= 1; on++) {
		DeleteFileW(ini.c_str());
		LauncherConfig c;
		c.updateTranslations = (on != 0);
		SaveLauncherConfig(ini, c);
		check(on ? "T17b UpdateTranslations round-trips on" : "T17c UpdateTranslations round-trips off",
		      LoadLauncherConfig(ini).updateTranslations == (on != 0));
	}

	// T17i -- installing a new version by itself. Default OFF.
	DeleteFileW(ini.c_str());
	write(L"PobTools", { { L"Game", L"poe1" } });
	check("T17i AutoApplyAppUpdate defaults to OFF", !LoadLauncherConfig(ini).autoApplyAppUpdate);
	for (int on = 0; on <= 1; on++) {
		DeleteFileW(ini.c_str());
		LauncherConfig c;
		c.autoApplyAppUpdate = (on != 0);
		SaveLauncherConfig(ini, c);
		check(on ? "T17j AutoApplyAppUpdate round-trips on" : "T17k AutoApplyAppUpdate round-trips off",
		      LoadLauncherConfig(ini).autoApplyAppUpdate == (on != 0));
	}

	// T17m -- the beta line (GitHub prereleases). Default OFF.
	DeleteFileW(ini.c_str());
	write(L"PobTools", { { L"Game", L"poe1" } });
	check("T17m BetaChannel defaults to OFF", !LoadLauncherConfig(ini).betaChannel);
	for (int on = 0; on <= 1; on++) {
		DeleteFileW(ini.c_str());
		LauncherConfig c;
		c.betaChannel = (on != 0);
		SaveLauncherConfig(ini, c);
		check(on ? "T17n BetaChannel round-trips on" : "T17o BetaChannel round-trips off",
		      LoadLauncherConfig(ini).betaChannel == (on != 0));
	}

	// T17f -- the watchdog escape hatch. Default ON.
	DeleteFileW(ini.c_str());
	write(L"PobTools", { { L"Game", L"poe1" } });
	check("T17f HangWatch defaults to on", LoadLauncherConfig(ini).hangWatch);
	for (int on = 0; on <= 1; on++) {
		DeleteFileW(ini.c_str());
		LauncherConfig c;
		c.hangWatch = (on != 0);
		SaveLauncherConfig(ini, c);
		check(on ? "T17g HangWatch round-trips on" : "T17h HangWatch round-trips off",
		      LoadLauncherConfig(ini).hangWatch == (on != 0));
	}

	// T17p-r -- POB frame caps and the performance log. Defaults 144/15/off; values
	// round-trip; a garbage cap reads as "no cap", never as a negative sleep.
	DeleteFileW(ini.c_str());
	write(L"PobTools", { { L"Game", L"poe1" } });
	{
		const LauncherConfig d = LoadLauncherConfig(ini);
		check("T17p frame caps default to 144/15 and the perf log to off",
		      d.pobFpsForeground == 144 && d.pobFpsBackground == 15 && !d.perfLog);
	}
	{
		DeleteFileW(ini.c_str());
		LauncherConfig c;
		c.pobFpsForeground = 0;
		c.pobFpsBackground = 30;
		c.perfLog = true;
		SaveLauncherConfig(ini, c);
		const LauncherConfig r = LoadLauncherConfig(ini);
		check("T17q frame caps and perf log round-trip", r.pobFpsForeground == 0 && r.pobFpsBackground == 30 && r.perfLog);
	}
	DeleteFileW(ini.c_str());
	write(L"PobTools", { { L"Game", L"poe1" }, { L"PobFpsForeground", L"60" } });
	check("T17q1 ini 已有的 FPS 上限不受新預設影響", LoadLauncherConfig(ini).pobFpsForeground == 60);
	// T17q2 -- the pob:// link switch: off unless the ini says 1, and it round-trips.
	DeleteFileW(ini.c_str());
	write(L"PobTools", { { L"Game", L"poe1" } });
	check("T17q2a PobProtocol defaults to off", !LoadLauncherConfig(ini).pobProtocol);
	for (int on = 1; on >= 0; on--) {
		DeleteFileW(ini.c_str());
		LauncherConfig c;
		c.pobProtocol = on != 0;
		SaveLauncherConfig(ini, c);
		check(on ? "T17q2b PobProtocol round-trips on" : "T17q2c PobProtocol round-trips off",
		      LoadLauncherConfig(ini).pobProtocol == (on != 0));
	}
	// L1-L3 -- how a link opens: new window unless the ini says replace.
	DeleteFileW(ini.c_str());
	write(L"PobTools", { { L"Game", L"poe1" } });
	check("L1 無 PobLinkMode 鍵時為新視窗(0)", LoadLauncherConfig(ini).pobLinkMode == 0);
	for (int m = 0; m <= 1; m++) {
		DeleteFileW(ini.c_str());
		LauncherConfig c;
		c.pobLinkMode = m;
		SaveLauncherConfig(ini, c);
		check(m ? "L2b PobLinkMode 存 1 讀回 1" : "L2a PobLinkMode 存 0 讀回 0", LoadLauncherConfig(ini).pobLinkMode == m);
	}
	check("L3 模式 0 不沿用視窗、模式 1 沿用", !ShouldReuseWindow(0) && ShouldReuseWindow(1));
	DeleteFileW(ini.c_str());
	write(L"PobTools", { { L"Game", L"poe1" }, { L"PobFpsForeground", L"-7" }, { L"PobFpsBackground", L"99999" } });
	check("T17r out-of-range caps read as no cap", LoadLauncherConfig(ini).pobFpsForeground == 0 &&
	      LoadLauncherConfig(ini).pobFpsBackground == 0);

	// T17s-u -- the new interface's look. Defaults: the slate theme, the theme's
	// own accent, the launcher's font. A value this build does not know (an old
	// theme name, a colour typed by hand, a path smuggled into the font) must
	// read back as that default, never be passed on to the page.
	DeleteFileW(ini.c_str());
	write(L"PobTools", { { L"Game", L"poe1" } });
	{
		LauncherConfig d = LoadLauncherConfig(ini);
		check("T17s new-interface look defaults to slate / theme accent / launcher font",
		      d.modernTheme == L"slate" && d.modernAccent.empty() && d.modernFont.empty());
	}
	{
		DeleteFileW(ini.c_str());
		LauncherConfig c;
		c.modernTheme = L"parchment";
		c.modernAccent = L"#5B9DFF";
		c.modernFont = L"FZ_ZY.ttf";
		SaveLauncherConfig(ini, c);
		LauncherConfig r = LoadLauncherConfig(ini);
		check("T17t new-interface look round-trips (accent lower-cased)",
		      r.modernTheme == L"parchment" && r.modernAccent == L"#5b9dff" && r.modernFont == L"FZ_ZY.ttf");
	}
	DeleteFileW(ini.c_str());
	write(L"PobTools", { { L"Game", L"poe1" }, { L"ModernTheme", L"neon" }, { L"ModernAccent", L"red" },
	                       { L"ModernFont", L"..\\..\\Windows\\Fonts\\x.ttf" } });
	{
		LauncherConfig r = LoadLauncherConfig(ini);
		check("T17u unknown theme, bad colour and a path for the font read as the defaults",
		      r.modernTheme == L"slate" && r.modernAccent.empty() && r.modernFont.empty() &&
		          NormalizeModernAccent(L"#12345").empty() && NormalizeModernFont(L"a.otf").empty() &&
		          NormalizeModernFont(L"NotoSansTC-Regular.TTF") == L"NotoSansTC-Regular.TTF");
	}

	// T17v-x -- the new interface's background set. Follows the launcher until
	// the user changes something on the page; the two games keep their own.
	DeleteFileW(ini.c_str());
	write(L"PobTools", { { L"Game", L"poe1" } });
	{
		LauncherConfig d = LoadLauncherConfig(ini);
		check("T17v new-interface background follows the launcher by default, both games",
		      d.modernLook[0].follow && d.modernLook[1].follow && d.modernLook[0].look.background.empty() &&
		          d.modernLook[0].look.bgBright == kBgBrightDefault && d.modernLook[0].look.treeBg == 100);
	}
	{
		DeleteFileW(ini.c_str());
		LauncherConfig c;
		c.modernLook[0].follow = false;
		c.modernLook[0].look.background = L"\u80cc\u666f.webp";
		c.modernLook[0].look.bgBright = 30;
		c.modernLook[0].look.windowOpacity = 40;
		c.modernLook[0].look.glassBlur = 55;
		c.modernLook[0].look.treeBg = 0;
		c.modernLook[0].bgScope = 1;
		SaveLauncherConfig(ini, c);
		LauncherConfig r = LoadLauncherConfig(ini);
		const AppearanceConfig& a = r.modernLook[0].look;
		check("T17w new-interface background round-trips (non-ASCII name, 0 kept) and PoE2 is untouched",
		      !r.modernLook[0].follow && a.background == L"\u80cc\u666f.webp" && a.bgBright == 30 &&
		          a.windowOpacity == 40 && a.glassBlur == 55 && a.treeBg == 0 &&
		          r.modernLook[1].follow && r.modernLook[1].look.background.empty());
		check("T17y background scope round-trips per game (PoE1 tree-only, PoE2 whole window)",
		      r.modernLook[0].bgScope == 1 && r.modernLook[1].bgScope == 0);
	}
	{
		DeleteFileW(ini.c_str());
		LauncherConfig c;
		c.modernLook[1].follow = false;
		c.modernLook[1].look.background = L"loop.MP4";
		SaveLauncherConfig(ini, c);
		const LauncherConfig r = LoadLauncherConfig(ini);
		check("T17z a video background round-trips for the new interface only",
		      r.modernLook[1].look.background == L"loop.MP4" && IsVideoBackground(L"a.webm") &&
		          !IsVideoBackground(L"a.png") && NormalizeBackgroundFile(L"a.mp4").empty() &&
		          NormalizeBackgroundFile(L"a.mp4", true) == L"a.mp4" &&
		          NormalizeBackgroundFile(L"a.mov", true).empty());
	}
	DeleteFileW(ini.c_str());
	write(L"PobTools", { { L"Game", L"poe1" }, { L"ModernBackgroundPoe1", L"..\\x.png" },
	                       { L"ModernBgBrightPoe1", L"250" }, { L"ModernTreeBgPoe1", L"-3" },
	                       { L"ModernBgScopePoe1", L"7" } });
	{
		LauncherConfig r = LoadLauncherConfig(ini);
		check("T17x a path for the image and out-of-range numbers read as the defaults",
		      r.modernLook[0].look.background.empty() && r.modernLook[0].look.bgBright == kBgBrightDefault &&
		          r.modernLook[0].look.treeBg == 100 && NormalizeBackgroundFile(L"a.gif").empty() &&
		          NormalizeBackgroundFile(L"A.JPEG") == L"A.JPEG" && r.modernLook[0].bgScope == 0);
	}

	// T17d/e -- the proxy field. Default must be empty (= follow the system
	// proxy); a set value round-trips verbatim, normalization is the HTTP
	// layer's job, not the ini's.
	DeleteFileW(ini.c_str());
	write(L"PobTools", { { L"Game", L"poe1" } });
	check("T17d Proxy defaults to empty", LoadLauncherConfig(ini).proxy.empty());
	{
		DeleteFileW(ini.c_str());
		LauncherConfig c;
		c.proxy = L"127.0.0.1:7890";
		SaveLauncherConfig(ini, c);
		check("T17e Proxy round-trips", LoadLauncherConfig(ini).proxy == L"127.0.0.1:7890");
	}

	// T17f..T17j -- launcher font size (whole-UI zoom) and the remembered window
	// sizes. The clamps are the whole point: a hand-edited or non-numeric value
	// must land on the default, never on 0 px text or a 0x0 window.
	DeleteFileW(ini.c_str());
	write(L"PobTools", { { L"Game", L"poe1" } });
	{
		const LauncherConfig c = LoadLauncherConfig(ini);
		check("T17f FontSize defaults to 19", c.fontSize == kLauncherFontSizeDefault,
		      std::to_string(c.fontSize));
		check("T17f window sizes default to 0 (= mode default)",
		      c.winW == 0 && c.winH == 0 && c.tabWinW == 0 && c.tabWinH == 0);
	}
	{
		// Out of range / garbage -> default; in range -> kept verbatim.
		const struct { const wchar_t* raw; const char* label; int want; } cases[] = {
			{ L"5", "5", 19 }, { L"99", "99", 19 }, { L"abc", "abc", 19 }, { L"-3", "-3", 19 },
			{ L"0", "0", 19 }, { L"14", "14", 14 }, { L"22", "22", 22 }, { L"26", "26", 26 },
		};
		for (const auto& tc : cases) {
			write(L"PobTools", { { L"Game", L"poe1" }, { L"FontSize", tc.raw } });
			const int got = LoadLauncherConfig(ini).fontSize;
			const std::string name = std::string("T17g FontSize \"") + tc.label + "\" -> " +
			                         std::to_string(tc.want);
			check(name.c_str(), got == tc.want, "got " + std::to_string(got));
		}
	}
	{
		const struct { const wchar_t* w; const wchar_t* h; const char* label; int wantW; int wantH; } cases[] = {
			{ L"300",   L"800",  "300x800 (below min)",   0, 0 },
			{ L"20000", L"800",  "20000x800 (above max)", 0, 0 },
			{ L"abc",   L"800",  "abcx800 (text)",        0, 0 },
			{ L"-1",    L"800",  "-1x800",                0, 0 },
			{ L"1280",  nullptr, "1280 with no height",   0, 0 },   // half a pair is no pair
			{ L"1280",  L"800",  "1280x800",              1280, 800 },
		};
		for (const auto& tc : cases) {
			if (tc.h) write(L"PobTools", { { L"Game", L"poe1" }, { L"WindowW", tc.w }, { L"WindowH", tc.h } });
			else      write(L"PobTools", { { L"Game", L"poe1" }, { L"WindowW", tc.w } });
			const LauncherConfig c = LoadLauncherConfig(ini);
			const std::string name = std::string("T17h Window ") + tc.label + " -> " +
			                         std::to_string(tc.wantW) + "x" + std::to_string(tc.wantH);
			check(name.c_str(), c.winW == tc.wantW && c.winH == tc.wantH,
			      "got " + std::to_string(c.winW) + "x" + std::to_string(c.winH));
		}
	}
	{
		DeleteFileW(ini.c_str());
		LauncherConfig c;
		c.fontSize = 22;
		c.winW = 1280;    c.winH = 800;
		c.tabWinW = 1600; c.tabWinH = 1000;
		SaveLauncherConfig(ini, c);
		const LauncherConfig r = LoadLauncherConfig(ini);
		check("T17i FontSize and both window pairs round-trip",
		      r.fontSize == 22 && r.winW == 1280 && r.winH == 800 &&
		          r.tabWinW == 1600 && r.tabWinH == 1000);
	}
	{
		// The two modes remember independently: setting one pair leaves the other
		// at its default in both directions.
		DeleteFileW(ini.c_str());
		write(L"PobTools", { { L"Game", L"poe1" }, { L"TabbedWindowW", L"1600" }, { L"TabbedWindowH", L"1000" } });
		LauncherConfig c = LoadLauncherConfig(ini);
		check("T17j tabbed size alone leaves the separate size at default",
		      c.winW == 0 && c.winH == 0 && c.tabWinW == 1600 && c.tabWinH == 1000);
		DeleteFileW(ini.c_str());
		write(L"PobTools", { { L"Game", L"poe1" }, { L"WindowW", L"1280" }, { L"WindowH", L"800" } });
		c = LoadLauncherConfig(ini);
		check("T17j separate size alone leaves the tabbed size at default",
		      c.winW == 1280 && c.winH == 800 && c.tabWinW == 0 && c.tabWinH == 0);
	}
	{
		// The new-interface window is a third, equally independent pair.
		DeleteFileW(ini.c_str());
		LauncherConfig c;
		c.modernWinW = 1440; c.modernWinH = 900;
		c.uiMode = 1;
		SaveLauncherConfig(ini, c);
		LauncherConfig r = LoadLauncherConfig(ini);
		check("T17k ModernWindow pair and UiMode round-trip",
		      r.modernWinW == 1440 && r.modernWinH == 900 && r.uiMode == 1 &&
		          r.winW == 0 && r.winH == 0 && r.tabWinW == 0 && r.tabWinH == 0);
		DeleteFileW(ini.c_str());
		write(L"PobTools", { { L"Game", L"poe1" }, { L"ModernWindowW", L"1440" } });
		r = LoadLauncherConfig(ini);
		check("T17l half a ModernWindow pair is no pair", r.modernWinW == 0 && r.modernWinH == 0);
	}
	{
		// T17m2 -- the launcher saving its stale copy must not undo what the new
		// interface wrote meanwhile, and must still write its own fields.
		DeleteFileW(ini.c_str());
		LauncherConfig launcher;          // what the launcher read at startup
		SaveLauncherConfig(ini, launcher);
		LauncherConfig modern = LoadLauncherConfig(ini);   // the new interface, later
		modern.modernTheme = L"light";
		modern.modernZoom = 130;
		modern.modernLook[1].follow = false;
		modern.modernLook[1].look.background = L"a.png";
		SaveLauncherConfig(ini, modern);
		launcher.fontSize = 17;           // a launcher-owned change, then its save
		SaveLauncherConfigKeepModern(ini, launcher);
		const LauncherConfig r = LoadLauncherConfig(ini);
		check("T17m2 the launcher's save keeps the new interface's settings and writes its own",
		      r.modernTheme == L"light" && r.modernZoom == 130 && !r.modernLook[1].follow &&
		          r.modernLook[1].look.background == L"a.png" && r.fontSize == 17);
	}

	// T18..T25 -- ResolveDictDir against synthetic folders: every failure mode
	// must land on the built-in folder, never leave POB without translations.
	{
		const std::wstring box = std::wstring(tmp) + L"pobtools_dd_st\\";
		auto rmtree = [](const std::wstring& d) { remove_tree(d); };
		auto mkdir_p = [](const std::wstring& d) { CreateDirectoryW(d.c_str(), nullptr); };
		auto put = [](const std::wstring& p, const std::string& body) {
			HANDLE fh = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
			                        FILE_ATTRIBUTE_NORMAL, nullptr);
			if (fh == INVALID_HANDLE_VALUE) return;
			DWORD w = 0;
			WriteFile(fh, body.data(), (DWORD)body.size(), &w, nullptr);
			CloseHandle(fh);
		};

		rmtree(box);
		mkdir_p(box);
		// the "install": poe1's built-in dictionary loads two files
		mkdir_p(box + L"exe");
		mkdir_p(box + L"exe\\Data");
		mkdir_p(box + L"exe\\Data\\poe1");
		mkdir_p(box + L"exe\\Data\\poe1\\zh-rTW");
		put(box + L"exe\\Data\\poe1\\zh-rTW\\meta.json",
		    "{\"load_order\":[\"a.json\",\"b.json\"]}");
		const std::wstring exe = box + L"exe\\";
		const std::wstring builtin1 = exe + L"Data\\poe1\\";

		// a usable external copy of poe1 whose meta.json predates b.json
		mkdir_p(box + L"ext");
		mkdir_p(box + L"ext\\zh-rTW");
		put(box + L"ext\\zh-rTW\\meta.json", "{\"load_order\":[\"a.json\"]}");
		put(box + L"ext\\zh-rTW\\a.json", "{\"entries\":{}}");

		DictDirInfo b0 = ResolveDictDir(exe, DictSlot::Poe1, L"");
		check("T18 empty setting resolves to the built-in folder",
		      b0.status == DataDirStatus::Builtin && b0.root == builtin1 && !b0.insideInstall);

		// Each slot has its own built-in folder -- this is the whole point of
		// splitting them, so it is asserted rather than assumed.
		check("T18b each slot resolves to its own built-in folder",
		      ResolveDictDir(exe, DictSlot::Poe2, L"").root == exe + L"Data\\poe2\\" &&
		          ResolveDictDir(exe, DictSlot::Launcher, L"").root == exe + L"Data\\launcher\\");

		DictDirInfo miss = ResolveDictDir(exe, DictSlot::Poe1, box + L"no_such_folder");
		check("T19 missing folder falls back to built-in and says Missing",
		      miss.status == DataDirStatus::Missing && miss.root == builtin1);

		mkdir_p(box + L"barren");
		DictDirInfo empty = ResolveDictDir(exe, DictSlot::Poe1, box + L"barren");
		check("T20 a folder with no <locale>\\meta.json reports NoDictionaries",
		      empty.status == DataDirStatus::NoDictionaries && empty.root == builtin1);

		// One level too DEEP: the user picked the zh-rTW folder itself.
		DictDirInfo deep = ResolveDictDir(exe, DictSlot::Poe1, box + L"ext\\zh-rTW");
		check("T21 pointing at the locale folder reports WrongShape and suggests going up",
		      deep.status == DataDirStatus::WrongShape && deep.root == builtin1 &&
		          deep.suggestion == box + L"ext\\",
		      narrow(deep.suggestion));

		// One level too SHALLOW: the user picked the Data folder, which holds poe1\.
		DictDirInfo shallow = ResolveDictDir(exe, DictSlot::Poe1, exe + L"Data");
		check("T21b pointing at the Data folder reports TooShallow and suggests going down",
		      shallow.status == DataDirStatus::TooShallow && shallow.root == builtin1 &&
		          shallow.suggestion == exe + L"Data\\poe1\\",
		      narrow(shallow.suggestion));

		DictDirInfo ok = ResolveDictDir(exe, DictSlot::Poe1, box + L"ext");
		check("T22 a correctly shaped external copy is used",
		      ok.status == DataDirStatus::External && ok.root == box + L"ext\\" &&
		          ok.found.size() == 1 && ok.found[0].first == "zh-rTW" && ok.found[0].second == 2,
		      ok.found.empty() ? "none found"
		                       : (ok.found[0].first + " n=" + std::to_string(ok.found[0].second)));
		check("T23 a dictionary the external meta.json does not list is reported",
		      ok.staleLoadOrder.size() == 1 && ok.staleLoadOrder[0] == "zh-rTW: b.json",
		      ok.staleLoadOrder.empty() ? "none" : ok.staleLoadOrder[0]);

		// The same folder read as a DIFFERENT slot has no built-in counterpart, so
		// there is nothing to be stale against -- proves the comparison is per slot
		// and not against some shared root.
		DictDirInfo asLauncher = ResolveDictDir(exe, DictSlot::Launcher, box + L"ext");
		check("T23b staleness is compared against the slot's own built-in folder",
		      asLauncher.status == DataDirStatus::External && asLauncher.staleLoadOrder.empty());

		// insideInstall drives the "updates will overwrite this" warning, which is
		// the only thing standing between a translator and a silently clobbered copy.
		DictDirInfo in = ResolveDictDir(exe, DictSlot::Poe1, builtin1);
		check("T24 an external folder under the install is flagged as overwritable",
		      in.insideInstall && !ok.insideInstall);

		// T25 -- the copy button has to produce a layout ResolveDictDir accepts, end to end.
		{
			const std::wstring fresh = box + L"copied\\";
			check("T25a nothing there before the copy", !DictionariesPresentAt(fresh));
			std::string cerr;
			int n = CopyBuiltinDictionary(exe, DictSlot::Poe1, fresh, &cerr);
			DictDirInfo made = ResolveDictDir(exe, DictSlot::Poe1, fresh);
			check("T25b the copied dictionary resolves as a usable external folder",
			      n > 0 && made.status == DataDirStatus::External &&
			          made.found.size() == 1 && made.staleLoadOrder.empty(),
			      n < 0 ? cerr : ("files=" + std::to_string(n)));
			check("T25c the copy is detected as populated afterwards", DictionariesPresentAt(fresh));
		}

		// T27..T29 -- the language list comes from disk; assert discovery, not a fixed list.
		{
			// poe1 gets ja-JP (with a display name), poe2 gets ko-KR (without one).
			mkdir_p(box + L"exe\\Data\\poe1\\ja-JP");
			put(box + L"exe\\Data\\poe1\\ja-JP\\meta.json",
			    "{\"display_name\":\"\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e\",\"load_order\":[]}");
			mkdir_p(box + L"exe\\Data\\poe2");
			mkdir_p(box + L"exe\\Data\\poe2\\ko-KR");
			put(box + L"exe\\Data\\poe2\\ko-KR\\meta.json", "{\"load_order\":[]}");

			LauncherConfig lc; // all three slots built-in
			std::vector<LocaleInfo> ls = ListInstalledLocales(exe, lc);

			// en is not a folder -- it is what the engine shows with no dictionary,
			// so it can only come from being put there deliberately.
			check("T27 en is always offered and comes first",
			      !ls.empty() && ls[0].id == "en",
			      ls.empty() ? "empty" : ls[0].id);

			auto find = [&](const char* id) -> const LocaleInfo* {
				for (const LocaleInfo& l : ls) if (l.id == id) return &l;
				return nullptr;
			};
			const LocaleInfo* ja = find("ja-JP");
			const LocaleInfo* ko = find("ko-KR");
			const LocaleInfo* zh = find("zh-rTW");
			// UNION, not intersection: ja-JP exists only for poe1 and must still be
			// offered (poe2 then behaves exactly as it does for en).
			check("T28 languages are the union across the dictionary sets, tagged per set",
			      ja && ko && zh &&
			          ja->slot[0] && !ja->slot[1] &&
			          !ko->slot[0] && ko->slot[1] &&
			          zh->slot[0] && !zh->slot[1],
			      std::to_string(ls.size()) + " found");

			check("T29 display_name is used when present, folder name when not",
			      ja && ko && ja->displayName == "\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e" &&
			          ko->displayName == "ko-KR",
			      ja ? ja->displayName : "no ja");

			// A language whose folder was deleted must land somewhere sensible.
			check("T29b an unknown configured language falls back to zh-rTW",
			      ls[PickLocaleIndex(ls, L"xx-YY")].id == "zh-rTW");
			check("T29c a known one is picked exactly",
			      ls[PickLocaleIndex(ls, L"ja-JP")].id == "ja-JP" &&
			          ls[PickLocaleIndex(ls, L"en")].id == "en");
			{
				// ...and with no zh-rTW at all, en is the last resort rather than
				// an out-of-range index.
				std::vector<LocaleInfo> only = { ls[0] };
				check("T29d with no zh-rTW installed it falls back to en",
				      only[PickLocaleIndex(only, L"zh-rTW")].id == "en");
			}

			// An external dictionary folder's languages must be listed too --
			// otherwise moving a set out of the install hides its languages.
			LauncherConfig ext;
			ext.dataDir[(int)DictSlot::Poe1] = box + L"ext";
			std::vector<LocaleInfo> le = ListInstalledLocales(exe, ext);
			bool jaGone = true;
			for (const LocaleInfo& l : le) if (l.id == "ja-JP") jaGone = false;
			check("T29e an external folder's languages are listed instead of the built-in ones",
			      jaGone && le.size() >= 2, std::to_string(le.size()) + " found");
		}

		// T26 -- three independent paths. Setting one must not disturb the others.
		{
			DeleteFileW(ini.c_str());
			LauncherConfig c;
			c.dataDir[(int)DictSlot::Poe2] = box + L"ext";
			SaveLauncherConfig(ini, c);
			LauncherConfig back = LoadLauncherConfig(ini);
			check("T26 the three dictionary paths are stored independently",
			      back.dataDir[(int)DictSlot::Poe1].empty() &&
			          back.dataDir[(int)DictSlot::Poe2] == box + L"ext" &&
			          back.dataDir[(int)DictSlot::Launcher].empty());
			check("T26b only the configured slot goes external",
			      ResolveDictDir(exe, DictSlot::Poe1, back.dataDir[0]).status == DataDirStatus::Builtin &&
			          ResolveDictDir(exe, DictSlot::Poe2, back.dataDir[1]).status == DataDirStatus::External);
		}

		rmtree(box);
	}

	report += failures ? "RESULT FAIL\n" : "RESULT PASS\n";
	CreateDirectoryW((exeDir + L"PobTools").c_str(), nullptr);
	HANDLE h = CreateFileW((exeDir + L"PobTools\\launcher_config_selftest.txt").c_str(),
	                       GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h != INVALID_HANDLE_VALUE) {
		DWORD w = 0;
		WriteFile(h, report.data(), (DWORD)report.size(), &w, nullptr);
		CloseHandle(h);
	}
	DeleteFileW(ini.c_str());
	return failures ? 2 : 0;
}
