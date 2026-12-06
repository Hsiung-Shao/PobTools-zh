// LuaChunkCache 行為測試(只依介面,不看實作)。
// 每個情境都「換一個 LuaChunkCache + 新 lua_State 重新 Open 同一 pack」。
// Run:    lua_chunk_cache_test.exe
// Exit 0 = 全 PASS;2 = 有 FAIL。
#include "../lua_chunk_cache.h"

#include <lua.hpp>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

static int g_checks = 0, g_failures = 0;
static void check(const std::string& name, bool ok, const std::string& detail = "") {
	g_checks++;
	if (!ok) g_failures++;
	printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", name.c_str(),
	       detail.empty() ? "" : "  (", detail.empty() ? "" : (detail + ")").c_str());
}

// ---- 檔案小工具 ---------------------------------------------------------------
static void writeFile(const fs::path& p, const std::string& s) {
	std::ofstream f(p, std::ios::binary | std::ios::trunc);
	f.write(s.data(), (std::streamsize)s.size());
}
static std::string readFile(const fs::path& p) {
	std::ifstream f(p, std::ios::binary);
	std::ostringstream ss;
	ss << f.rdbuf();
	return ss.str();
}

// ---- 載入結果:rc、(執行結果或錯誤訊息)、堆疊是否只多一個值 ------------------------
struct Res {
	int rc = -1;
	std::string text;
	bool stackOk = false;
};
static bool same(const Res& a, const Res& b) { return a.rc == b.rc && a.text == b.text; }

static Res finishLoad(lua_State* L, int rc, int base) {
	Res r;
	r.rc = rc;
	r.stackOk = lua_gettop(L) == base + 1;
	if (rc == 0) {
		int e = lua_pcall(L, 0, 1, 0);
		const char* s = lua_type(L, -1) == LUA_TSTRING ? lua_tostring(L, -1) : "?";
		r.text = std::string(e ? "RUNERR:" : "OK:") + s;
	} else {
		const char* s = lua_type(L, -1) == LUA_TSTRING ? lua_tostring(L, -1) : "?";
		r.text = std::string("LOADERR:") + s;
	}
	lua_settop(L, base);
	return r;
}

// 基準:直接 luaL_loadfile,不經快取。
static Res rawLoad(const std::string& path) {
	lua_State* L = luaL_newstate();
	luaL_openlibs(L);
	int rc = luaL_loadfile(L, path.c_str());
	Res r = finishLoad(L, rc, 0);
	lua_close(L);
	return r;
}

// 一個 session = 新 cache + 新 lua_State;compile 回呼計數。
struct Sess {
	lua_State* L;
	LuaChunkCache c;
	std::map<std::string, int> n;
	std::set<std::string> noCache;
	bool finished = false;

	Sess(const fs::path& pack, const std::string& ver) {
		L = luaL_newstate();
		luaL_openlibs(L);
		c.Open(pack, ver);
	}
	~Sess() {
		if (!finished) c.Finish();
		lua_close(L);
	}
	void finish() {
		c.Finish();
		finished = true;
	}
	Res load(const std::string& path) {
		int base = lua_gettop(L);
		LuaChunkCache::Compile comp = [this](lua_State* S, const char* p, bool& cacheable) {
			n[p]++;
			if (noCache.count(p)) cacheable = false;
			return luaL_loadfile(S, p);
		};
		int rc = c.Load(L, path.c_str(), comp);
		return finishLoad(L, rc, base);
	}
	int count(const std::string& path) const {
		auto it = n.find(path);
		return it == n.end() ? 0 : it->second;
	}
};

// ---- 測試素材 -----------------------------------------------------------------
static std::string gen(int k) {
	std::string s = "local s = 0\n";
	for (int i = 1; i <= 30; i++) s += "s = s + " + std::to_string(k * i) + " * " + std::to_string(i) + "\n";
	s += "return 'f" + std::to_string(k) + ":' .. s\n";
	return s;
}
static const char* kRuntimeErr = "-- c\n\nerror('boom')\n"; // 錯在第 3 行
static const char* kBadSyntax = "local x = 1\nlocal = = 2\n"; // 語法錯在第 2 行

static fs::path g_root;
static fs::path dirFor(const std::string& name) {
	fs::path d = g_root / name;
	fs::create_directories(d);
	return d;
}

struct Files {
	std::vector<std::string> paths;
	std::vector<Res> expected;
};
// 在 d 下建 n 個 gen(k) 檔,並記錄基準結果。
static Files makeFiles(const fs::path& d, int n) {
	Files f;
	for (int i = 1; i <= n; i++) {
		fs::path p = d / ("f" + std::to_string(i) + ".lua");
		writeFile(p, gen(i));
		f.paths.push_back(p.string());
		f.expected.push_back(rawLoad(p.string()));
	}
	return f;
}
static bool allMatch(Sess& s, const Files& f) {
	bool ok = true;
	for (size_t i = 0; i < f.paths.size(); i++) {
		Res r = s.load(f.paths[i]);
		if (!same(r, f.expected[i]) || !r.stackOk) ok = false;
	}
	return ok;
}
static void primePack(const fs::path& pack, const std::string& ver, const Files& f) {
	Sess s(pack, ver);
	for (auto& p : f.paths) s.load(p);
	s.c.Save();
}

// ---- 11 個情境 ----------------------------------------------------------------
static void t1() {
	auto d = dirFor("t1");
	auto pack = d / "p.bin";
	std::string a = (d / "a.lua").string(), e = (d / "err.lua").string(), b = (d / "bad.lua").string();
	writeFile(a, gen(1));
	writeFile(e, kRuntimeErr);
	writeFile(b, kBadSyntax);
	Res ra = rawLoad(a), re = rawLoad(e), rb = rawLoad(b);
	{
		Sess s(pack, "v1");
		s.load(a);
		s.load(e);
		s.load(b);
		s.c.Save();
	}
	Sess s(pack, "v1");
	Res xa = s.load(a), xe = s.load(e), xb = s.load(b);
	check("1 未改檔:第二次不再編譯", s.count(a) == 0 && s.count(e) == 0,
	      "a=" + std::to_string(s.count(a)) + " err=" + std::to_string(s.count(e)));
	check("1 未改檔:結果與原檔相同", same(xa, ra) && xa.stackOk);
	check("1 未改檔:執行期錯誤訊息的檔名與行號相同", same(xe, re) && xe.text.find("err.lua:3:") != std::string::npos, xe.text);
	check("1 語法錯誤訊息與原檔相同(含行號)", same(xb, rb) && xb.rc != 0 && xb.text.find("bad.lua:2:") != std::string::npos,
	      xb.text);
}

static void t2() {
	auto d = dirFor("t2");
	auto pack = d / "p.bin";
	fs::path p = d / "a.lua";
	writeFile(p, "return 'aaaa'\n");
	auto mt = fs::last_write_time(p);
	{
		Sess s(pack, "v1");
		s.load(p.string());
		s.c.Save();
	}
	writeFile(p, "return 'bbbb'\n"); // 同長度
	fs::last_write_time(p, mt);
	Sess s(pack, "v1");
	Res r = s.load(p.string());
	check("2 同長度同修改時間改內容:得到新內容", r.rc == 0 && r.text == "OK:bbbb", r.text);
}

static void t3() {
	auto d = dirFor("t3");
	auto pack = d / "p.bin";
	Files f = makeFiles(d, 6);
	primePack(pack, "v1", f);
	std::string orig = readFile(pack);
	check("3 pack 存在且夠大", orig.size() > 20, "size=" + std::to_string(orig.size()));
	if (orig.size() <= 20) return;
	size_t cuts[4] = {0, 10, orig.size() / 2, orig.size() - 1};
	for (size_t cut : cuts) {
		writeFile(pack, orig.substr(0, cut));
		Sess s(pack, "v1");
		check("3 pack 截斷到 " + std::to_string(cut) + " bytes:結果仍正確", allMatch(s, f));
	}
}

static void t4() {
	auto d = dirFor("t4");
	auto pack = d / "p.bin";
	Files f = makeFiles(d, 6);
	primePack(pack, "v1", f);
	std::string orig = readFile(pack);
	check("4 pack 存在且夠大", orig.size() >= 200, "size=" + std::to_string(orig.size()));
	if (orig.empty()) return;
	int bad = 0;
	size_t firstBad = 0;
	for (int i = 0; i < 200; i++) {
		size_t pos = (size_t)((uint64_t)orig.size() * i / 200);
		std::string m = orig;
		m[pos] = (char)(m[pos] ^ 0xFF);
		writeFile(pack, m);
		Sess s(pack, "v1");
		if (!allMatch(s, f)) {
			if (!bad) firstBad = pos;
			bad++;
		}
	}
	check("4 任一位元組被翻轉(200 處):結果皆正確且不崩潰", bad == 0,
	      "壞=" + std::to_string(bad) + " 首個位置=" + std::to_string(firstBad));
}

static void t5() {
	auto d = dirFor("t5");
	auto pack = d / "p.bin";
	Files f = makeFiles(d, 1);
	primePack(pack, "v1", f);
	{
		Sess s(pack, "v1");
		s.load(f.paths[0]);
		check("5 對照:version 相同時命中", s.count(f.paths[0]) == 0);
	}
	Sess s(pack, "v2");
	Res r = s.load(f.paths[0]);
	check("5 version 不同:重新編譯且結果正確", s.count(f.paths[0]) == 1 && same(r, f.expected[0]),
	      "n=" + std::to_string(s.count(f.paths[0])));
}

static void t6() {
	auto d = dirFor("t6");
	auto pack = d / "p.bin";
	Files f = makeFiles(d, 2);
	{
		Sess s(pack, "v1");
		s.noCache.insert(f.paths[0]);
		for (auto& p : f.paths) s.load(p);
		s.c.Save();
	}
	Sess s(pack, "v1");
	s.noCache.insert(f.paths[0]);
	bool ok = allMatch(s, f);
	check("6 cacheable=false 的檔每次重編", s.count(f.paths[0]) == 1, "n=" + std::to_string(s.count(f.paths[0])));
	check("6 可快取的檔仍命中,結果正確", s.count(f.paths[1]) == 0 && ok);
}

static void t7() {
	auto d = dirFor("t7");
	auto pack = d / "p.bin";
	fs::path p = d / "x.lua";
	std::string ps = p.string();
	writeFile(p, kBadSyntax);
	Res expectBad = rawLoad(ps);
	{
		Sess s(pack, "v1");
		Res r = s.load(ps);
		check("7 語法錯誤:回非 0 且訊息同 luaL_loadfile", r.rc != 0 && same(r, expectBad) && r.stackOk, r.text);
		s.c.Save();
	}
	{
		Sess s(pack, "v1");
		Res r = s.load(ps);
		check("7 語法錯誤不快取:下次仍重編並回錯", r.rc != 0 && s.count(ps) == 1 && same(r, expectBad));
	}
	writeFile(p, "return 'fixed'\n");
	Sess s(pack, "v1");
	Res r = s.load(ps);
	check("7 修好後可載入", r.rc == 0 && r.text == "OK:fixed", r.text);
}

static void t8() {
	auto d = dirFor("t8");
	std::string ps = (d / "nope.lua").string();
	Res expect = rawLoad(ps);
	Sess s(d / "p.bin", "v1");
	Res r = s.load(ps);
	check("8 檔案不存在:回非 0 且訊息同 luaL_loadfile", r.rc != 0 && same(r, expect) && r.stackOk, r.text);
}

static void t9() {
	auto d = dirFor("t9");
	auto pack = d / "p.bin";
	Files f = makeFiles(d, 2);
	primePack(pack, "v1", f);
	writeFile(f.paths[0], "return 'changed'\n");
	{
		Sess s(pack, "v1");
		Res a = s.load(f.paths[0]);
		Res b = s.load(f.paths[1]);
		check("9 改一個檔:該檔重編得新內容", s.count(f.paths[0]) == 1 && a.text == "OK:changed", a.text);
		check("9 改一個檔:其他檔仍命中", s.count(f.paths[1]) == 0 && same(b, f.expected[1]));
		s.c.Save();
	}
	Sess s(pack, "v1");
	Res a = s.load(f.paths[0]);
	Res b = s.load(f.paths[1]);
	check("9 Save 後兩者都命中", s.count(f.paths[0]) == 0 && s.count(f.paths[1]) == 0 && a.text == "OK:changed" &&
	                               same(b, f.expected[1]));
}

static void t10() {
	auto d = dirFor("t10");
	writeFile(d / "blocker", "x"); // 父路徑是檔案 → pack 無法寫入
	auto pack = d / "blocker" / "p.bin";
	Files f = makeFiles(d, 2);
	bool threw = false, ok = false;
	try {
		Sess s(pack, "v1");
		ok = allMatch(s, f);
		s.c.Save();
		s.c.SaveInBackground();
		s.finish();
		ok = ok && allMatch(s, f);
	} catch (...) {
		threw = true;
	}
	check("10 pack 不可寫:Load/Save 不丟例外", !threw);
	check("10 pack 不可寫:Load 結果正確", ok);
}

static void t11() {
	auto d = dirFor("t11");
	auto pack = d / "p.bin";
	Files f = makeFiles(d, 3);
	{
		Sess s(pack, "v1");
		s.load(f.paths[0]);
		s.load(f.paths[1]);
		s.c.SaveInBackground();
		Res r = s.load(f.paths[2]); // 背景存檔期間載入新檔
		check("11 背景存檔期間載入新檔:結果正確", same(r, f.expected[2]) && r.stackOk);
		s.finish();
	}
	Sess s(pack, "v1");
	bool ok = allMatch(s, f);
	int total = s.count(f.paths[0]) + s.count(f.paths[1]) + s.count(f.paths[2]);
	check("11 Finish 後下次全部命中", total == 0 && ok, "編譯次數=" + std::to_string(total));
}

int main() {
	g_root = fs::temp_directory_path() /
	         ("lcc_test_" + std::to_string((long long)std::chrono::steady_clock::now().time_since_epoch().count()));
	std::error_code ec;
	fs::remove_all(g_root, ec);
	fs::create_directories(g_root);

	struct T {
		const char* name;
		void (*fn)();
	} tests[] = {{"t1", t1}, {"t2", t2}, {"t3", t3}, {"t4", t4}, {"t5", t5}, {"t6", t6},
	             {"t7", t7}, {"t8", t8}, {"t9", t9}, {"t10", t10}, {"t11", t11}};
	for (auto& t : tests) {
		try {
			t.fn();
		} catch (const std::exception& e) {
			check(std::string(t.name) + " 不應丟例外", false, e.what());
		} catch (...) {
			check(std::string(t.name) + " 不應丟例外", false, "unknown");
		}
	}

	fs::remove_all(g_root, ec);
	printf("\n%d checks, %d failures\n", g_checks, g_failures);
	return g_failures ? 2 : 0;
}
