#include "app_update.h"

#include "error_log.h"
#include "app_version.h"
#include "http_client.h"
#include "github_token.h"
#include "launcher_config.h" // LoadLauncherConfig (the CLI honours the same opt-out)
#include "zip_extract.h"
#include "hash_sha256.h"
#include "sig_verify.h"
#include "update_pubkeys.h" // 內嵌公鑰清單;自檢會把它換成臨時金鑰來驅動分支

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shlobj.h>
#include "win_util.h"

#include <json.hpp> // nlohmann::ordered_json (deps/nlohmann)
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <string>
#include <vector>

#include <miniz.h> // self test builds in-memory archives

using nlohmann::ordered_json;

#pragma comment(lib, "shell32.lib")

// ---- release source -------------------------------------------------------

static const wchar_t* kApiHost = L"api.github.com";
// App 線。releases/latest 只回最新的 non-prerelease、non-draft release,而
// data-<n> 一律標 prerelease —— 所以這個端點的語意天生就是「最新程式版」,
// 契約與 v0.18.0 以前的客戶端完全一致。
// 更新來源的 repo。⚠ **編譯期**定義,不是環境變數也不是設定檔:
//
// 它要能被換掉,是因為「簽章會放行正確的更新」這件事只能對著一個真的 release
// 證明,而拿正式 repo 做那個實驗會讓全體使用者的客戶端看到測試用的 release ——
// 尤其 Data 線掃的是 `/releases` 全清單,**prerelease 不會被跳過**,一個測試用的
// data-<n> 會被每一台機器抓走。
//
// 但它**不能**是執行期可改的:更新來源是安全邊界的一部分,能在使用者機器上改
// 它的人就能把更新指到自己的地方(雖然簽章仍擋得住安裝,但那是第二道防線,
// 不該讓第一道白白消失)。用 CMake 的 `-D` 傳,正式建置根本不存在這條路。
//
//   cmake -B build-test -DPOBTOOLS_UPDATE_REPO=你的帳號/測試repo
#ifndef POBTOOLS_UPDATE_REPO
#define POBTOOLS_UPDATE_REPO "Hsiung-Shao/PobTools-zh"
#endif
#define PT_UPD_L2(x) L##x
#define PT_UPD_L(x) PT_UPD_L2(x)

static const wchar_t* kLatestPath =
	L"/repos/" PT_UPD_L(POBTOOLS_UPDATE_REPO) L"/releases/latest";
// Data 線。⚠ 這份清單依 created_at(tag 指向的 commit 時間)排序,不是依 tag,
// 從舊 commit 打的 data tag 會排到後面 —— 所以一律解出序號自己比大小,
// 絕不取第一個命中的。
static const wchar_t* kReleasesPath =
	L"/repos/" PT_UPD_L(POBTOOLS_UPDATE_REPO) L"/releases?per_page=100";
// 資產名的前綴。改成前綴比對(而非 "PobTools-" + tag + ".zip" 字串拼接)是拆
// 兩線的前提:資料包的檔名裡根本沒有程式版號,拼不出來。
static const char* kAppAssetPrefix = "PobTools-update-";   // 主檔包(不含字典)
// 翻譯資料包。⚠ 1.8.2 起由 "PobTools-Data-" 改名:data-20 起的字典要新引擎才能用,
// 而 1.8.1 以前的客戶端只認舊前綴,改名就是讓它們看不到新包、停在最後一個舊名的
// data-<n>。之後新舊程式的相容界線改由簽章清單的 minApp 表達,不必再改名。
static const char* kDataAssetPrefix = "PobTools-DataV2-";
static const char* kDataAssetPrefixLegacy = "PobTools-Data-"; // 只給自檢證明舊客戶端會跳過
// 經過簽章的資產清單。兩條線共用同一組命名,因為它們是兩個不同的 release,
// 各自帶各自的 manifest。⚠ 這兩個後綴的關係是「一個是另一個加 .sig」,而
// `.json.sig` 也符合 `.json` 前綴的檔名比對 —— 挑選器一律用完整後綴比對,
// 不用 contains,否則兩個資產會互相認成對方。
static const char* kManifestPrefix = "PobTools-manifest-";
static const char* kManifestSuffix = ".json";
static const char* kManifestSigSuffix = ".json.sig";
// 安裝目錄裡的翻譯資料版本戳記。內容 {"dataVersion":"data-3"}。
static const wchar_t* kDataStampRel = L"Data\\translations_version.json";

// ---- Status.message vocabulary --------------------------------------------
//
// 為什麼是一份 X-macro 而不是一段手抄的字串:
//
// 啟動器的字型圖集是**一次性**建好的,而 Status.message 是執行期才組出來的,所以
// 訊息用到的字必須事先餵給圖集。以前這裡是一段人工維護的「把所有訊息串起來」的
// 常數,而 ImGui 對沒有 glyph 的字直接畫 '?',不 assert 不 log —— 於是
// 「訊息裡有、種子裡沒有」這個狀態完全是靜默的。
//
// ⚠ 它真的發生過:「（目前設定為不自動更新）」的 設/自/動 與「請先關閉所有 POB
// 視窗」的 請/先/關/閉/所/視/窗 在 v0.18.0 就已經在送出,卻從來不在種子裡。
// --font-coverage-selftest **當時就已經在吃這個種子了**,而且是綠的 —— 因為它問的
// 是「種子裡的字畫不畫得出來」,不是「訊息用到的字在不在種子裡」。守門守的是錯的
// 那一半,所以漏了一整版都沒人知道。
//
// 現在:訊息片語列在下面這份清單裡,種子由清單**生成**(不可能不同步),而
// --app-update-selftest 的 T13 反過來檢查「每一則實際組出來的訊息,每個字都在種子
// 裡」,並用一個故意沒列進來的探針字證明這道檢查真的會失敗。
//
// 加新訊息的規矩:片語加進這份清單、用生成的常數,不要在 setPhase 現場打字面值。
#define PT_UPD_MSGS(X)                                                          \
	/* 檢查與結果 */                                                            \
	X(kMsgChecking,        u8"檢查更新中…")                                     \
	X(kMsgUpToDate,        u8"已是最新版 v")                                     \
	X(kMsgAppFound,        u8"發現新版 v")                                       \
	X(kMsgBetaTag,         u8"（beta）")                                         \
	X(kMsgAppBack,         u8"可回到正式版 v")                                   \
	X(kMsgAppCurrent,      u8"（目前 v")                                         \
	X(kMsgCloseParen,      u8"）")                                               \
	/* 翻譯資料線 */                                                            \
	X(kMsgDataFound,       u8"有新的翻譯資料 ")                                  \
	X(kMsgDataOptedOut,    u8"（目前設定為不自動更新）")                         \
	X(kMsgDataDownloading, u8"下載新翻譯資料 ")                                  \
	X(kMsgDataDone,        u8"翻譯資料已更新至 ")                                \
	X(kMsgDataEffective,   u8"（引擎下次啟動生效）")                             \
	X(kMsgNoDataAsset,     u8"找不到對應的翻譯資料")                             \
	X(kMsgNoDataRelease,   u8"尚無翻譯資料發佈")                                 \
	X(kMsgDataPackBad,     u8"翻譯資料包內容驗證失敗")                           \
	X(kMsgDataNeedsApp,    u8"新的翻譯資料需要較新的程式版本，請先更新程式")     \
	/* 程式主體線 */                                                            \
	X(kMsgAppDownloading,  u8"下載主體更新 v")                                   \
	X(kMsgEllipsis,        u8"…")                                               \
	X(kMsgStaging,         u8"解壓與驗證更新檔…")                                \
	X(kMsgReadyRestart,    u8"更新檔就緒，即將重新啟動…")                        \
	X(kMsgNoAppAsset,      u8"找不到對應的發佈資產")                             \
	X(kMsgNoDiskSpace,     u8"磁碟空間不足（需 300MB）")                         \
	/* 發佈簽章(信任根是編進 exe 的公鑰,不是 GitHub 上的任何資料) */          \
	X(kMsgNoSignature,     u8"發佈缺少簽章，已拒絕安裝")                        \
	X(kMsgSigBad,          u8"發佈簽章驗證失敗，已拒絕安裝")                    \
	X(kMsgManifestBad,     u8"發佈清單無效或與版本不符")                        \
	X(kMsgSizeMismatch,    u8"下載檔案大小不符")                                	X(kMsgManifestFetch,   u8"無法下載發佈清單（網路連線失敗？），請稍後重試")  \
	/* 失敗與阻擋 */                                                            \
	X(kMsgPobRunning,      u8"POB 執行中，請先關閉所有 POB 視窗")                \
	X(kMsgHashMismatch,    u8"下載檔案雜湊值不符（下載損毀？）")                 \
	X(kMsgBadAssetUrl,     u8"發佈資產網址無效: ")                               \
	X(kMsgBadVersion,      u8"發佈版號無法解析: ")                               \
	X(kMsgAssetNotUnique,  u8"發佈資產名稱不唯一: ")                             \
	X(kMsgBadReleaseInfo,  u8"版本資訊解析失敗")                                 \
	X(kMsgBadReleaseList,  u8"發佈清單解析失敗")                                 \
	X(kMsgStageBad,        u8"更新暫存檔驗證失敗（可能被防毒隔離）")             \
	X(kMsgLockFailed,      u8"無法建立更新鎖")                                   \
	X(kMsgOtherInstance,   u8"另一個 PobTools 實例正在套用更新")                 \
	X(kMsgApplyFailed,     u8"更新套用失敗")                                     \
	X(kMsgRolledBack,      u8"（已還原舊版）")                                   \
	X(kMsgCopyFailed,      u8"內容檔複製失敗: ")                                 \
	X(kMsgReplaceFailed,   u8"內容檔替換失敗: ")                                 \
	X(kMsgBackupFailed,    u8"備份失敗: ")                                       \
	X(kMsgPlaceFailed,     u8"放置失敗: ")

#define PT_UPD_DEFINE(name, lit) static const char* const name = lit;
PT_UPD_MSGS(PT_UPD_DEFINE)
#undef PT_UPD_DEFINE

// Index-aligned with nothing -- just an enumerable copy, so T13 can walk every
// phrase instead of trusting that someone remembered to seed it.
static const char* const kUpdMsgFragments[] = {
#define PT_UPD_LIST(name, lit) lit,
	PT_UPD_MSGS(PT_UPD_LIST)
#undef PT_UPD_LIST
};

// ⚠ 這一段是**別的 TU** 丟進 Status.message 的訊息(http_client.cpp、
// zip_extract.cpp)。它們不在上面那份清單裡,所以這裡仍然是手抄的 —— 改那兩個檔
// 的訊息時要回來補。單獨標出來,是為了讓「還沒被結構性保護的部分」有明確邊界,
// 而不是混在一起假裝全部都安全。
#define PT_UPD_EXTERNAL_SEED                                                   \
	u8"已取消回應為空連線失敗（網路無法使用？）建立 HTTP 請求 HTTPS 初始化"     \
	u8"無法建立解壓目錄格式無效條目資訊讀取路徑非法檔案寫入失敗回滾備份"
static const char* const kExternalMsgSeed = PT_UPD_EXTERNAL_SEED;

// FriendlyCheckError's wording for a 403/429 that did not come from the API host
// (the API host's own statuses are already worded by GitHubToken::ApiError).
#define PT_UPD_FRIENDLY_LIMIT u8"GitHub 暫時限制查詢次數，請過幾分鐘再試"

// Generated: the concatenation of every phrase above plus GitHubToken's
// messages (PT_GITHUB_ERRORS, github_token.h). Cannot drift from either list,
// because it IS those lists -- and stays one compile-time literal.
#define PT_UPD_SEED(name, lit) lit
const char* kAppUpdateGlyphSeed = PT_UPD_MSGS(PT_UPD_SEED) PT_UPD_EXTERNAL_SEED
                                  PT_GITHUB_ERRORS(PT_UPD_SEED) PT_UPD_FRIENDLY_LIMIT;
#undef PT_UPD_SEED

// 組合型訊息全部集中在這裡,而不是在 setPhase 現場拼字串。兩個好處:
//   1. T13 有東西可以驅動 —— 它能真的產生一則完整訊息再逐字檢查,而不是只檢查
//      片語(片語由定義就在種子裡,那種檢查是恆真的);
//   2. 版號/標籤這些插進去的東西是 ASCII,所以「訊息用到的字」嚴格等於「片語用
//      到的字」,這條等式是 T13 能成立的前提。
static std::string MsgUpToDate()
{
	return std::string(kMsgUpToDate) + POBTOOLS_VERSION_STRING;
}
static std::string MsgAppAvailable(const std::string& ver, bool beta)
{
	return std::string(kMsgAppFound) + ver + (beta ? kMsgBetaTag : "") +
	       kMsgAppCurrent + POBTOOLS_VERSION_STRING + kMsgCloseParen;
}
static std::string MsgAppBack(const std::string& ver)
{
	return std::string(kMsgAppBack) + ver + kMsgAppCurrent + POBTOOLS_VERSION_STRING + kMsgCloseParen;
}
static std::string MsgAppDownloading(const std::string& ver)
{
	return std::string(kMsgAppDownloading) + ver + kMsgEllipsis;
}
static std::string MsgDataAvailable(const std::string& tag)
{
	return std::string(kMsgDataFound) + tag + kMsgDataOptedOut;
}
static std::string MsgDataDownloading(const std::string& tag)
{
	return std::string(kMsgDataDownloading) + tag + kMsgEllipsis;
}
static std::string MsgDataApplied(const std::string& tag)
{
	return std::string(kMsgDataDone) + tag + kMsgDataEffective;
}

// ---- small helpers (same conventions as atlas_update.cpp) ------------------

static bool write_file_bytes(const std::wstring& path, const void* data, size_t size)
{
	HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h == INVALID_HANDLE_VALUE) return false;
	DWORD written = 0;
	bool ok = size == 0 || (WriteFile(h, data, (DWORD)size, &written, nullptr) && written == (DWORD)size);
	CloseHandle(h);
	return ok;
}

// atomic-ish: write .tmp beside the target, then rename over it
static bool write_file_atomic(const std::wstring& path, const std::string& content)
{
	std::wstring tmp = path + L".tmp";
	if (!write_file_bytes(tmp, content.data(), content.size())) return false;
	if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
		DeleteFileW(tmp.c_str());
		return false;
	}
	return true;
}

// "0.2.0" -> {0,2,0}; rejects anything with a suffix ("0.2.0-rc1").
static bool parse_semver(const std::string& s, std::tuple<int, int, int>* out)
{
	int a = 0, b = 0, c = 0, used = 0;
	if (sscanf_s(s.c_str(), "%d.%d.%d%n", &a, &b, &c, &used) != 3 || used != (int)s.size())
		return false;
	if (out) *out = { a, b, c };
	return true;
}

static long long now_filetime()
{
	FILETIME ft{};
	GetSystemTimeAsFileTime(&ft);
	ULARGE_INTEGER u{ ft.dwLowDateTime, ft.dwHighDateTime };
	return (long long)u.QuadPart;
}

static long long file_size(const std::wstring& p)
{
	WIN32_FILE_ATTRIBUTE_DATA fad{};
	if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &fad)) return -1;
	return ((long long)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
}

static void ensure_parent_dir(const std::wstring& filePath)
{
	size_t bs = filePath.find_last_of(L'\\');
	if (bs != std::wstring::npos)
		SHCreateDirectoryExW(nullptr, filePath.substr(0, bs).c_str(), nullptr);
}

// Relative paths ("Data\\x.json") of every plain file under dir (trailing
// backslash), depth-first.
static void list_files_rec(const std::wstring& dir, const std::wstring& rel,
                           std::vector<std::wstring>* out)
{
	WIN32_FIND_DATAW fd{};
	HANDLE h = FindFirstFileW((dir + rel + L"*").c_str(), &fd);
	if (h == INVALID_HANDLE_VALUE) return;
	do {
		std::wstring name = fd.cFileName;
		if (name == L"." || name == L"..") continue;
		if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
			list_files_rec(dir, rel + name + L"\\", out);
		else
			out->push_back(rel + name);
	} while (FindNextFileW(h, &fd));
	FindClose(h);
}

// Recursive best-effort delete. Only ever pointed at PobTools-owned scratch
// paths (cache/stage/selftest); never at the install root or POB folders.
static void remove_dir_rec(const std::wstring& dir)
{
	WIN32_FIND_DATAW fd{};
	HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
	if (h != INVALID_HANDLE_VALUE) {
		do {
			std::wstring name = fd.cFileName;
			if (name == L"." || name == L"..") continue;
			std::wstring p = dir + L"\\" + name;
			if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
				remove_dir_rec(p);
			} else {
				SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_NORMAL);
				DeleteFileW(p.c_str());
			}
		} while (FindNextFileW(h, &fd));
		FindClose(h);
	}
	RemoveDirectoryW(dir.c_str());
}

// "https://github.com/a/b" -> host "github.com", path "/a/b" (kept encoded)
static bool split_https_url(const std::string& url, std::wstring* host, std::wstring* path)
{
	const char* pfx = "https://";
	if (url.compare(0, 8, pfx) != 0) return false;
	size_t slash = url.find('/', 8);
	if (slash == std::string::npos || slash == 8) return false;
	*host = widen(url.substr(8, slash - 8));
	*path = widen(url.substr(slash));
	return true;
}

static std::string to_lower_ascii(std::string s)
{
	for (char& c : s) if (c >= 'A' && c <= 'Z') c += 32;
	return s;
}

// Append one line to PobTools\app_update_log.txt (worker failures, CLI runs).
static void log_line(const std::wstring& exeDir, const std::string& msg)
{
	std::wstring dir = exeDir + L"PobTools";
	CreateDirectoryW(dir.c_str(), nullptr);
	HANDLE h = CreateFileW((dir + L"\\app_update_log.txt").c_str(), FILE_APPEND_DATA,
	                       FILE_SHARE_READ, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h == INVALID_HANDLE_VALUE) return;
	SYSTEMTIME st{};
	GetLocalTime(&st);
	char head[64];
	int n = sprintf_s(head, "[%04d-%02d-%02d %02d:%02d:%02d] ",
	                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
	DWORD w = 0;
	WriteFile(h, head, (DWORD)n, &w, nullptr);
	WriteFile(h, msg.c_str(), (DWORD)msg.size(), &w, nullptr);
	WriteFile(h, "\r\n", 2, &w, nullptr);
	CloseHandle(h);
}

// Two-pass content apply shared by the translation updater and the app swap:
// copy every rel from stage as <dst>.new first, then per-file atomic rename.
// On failure removes the pending .new files; files already renamed keep the
// new version (independent dictionaries — same as a partial manual update).
static bool apply_content_two_pass(const std::wstring& exeDir, const std::wstring& stage,
                                   const std::vector<std::wstring>& rels, std::string* err)
{
	std::vector<std::wstring> staged;
	for (const std::wstring& rel : rels) {
		std::wstring dst = exeDir + rel + L".new";
		ensure_parent_dir(dst);
		if (!CopyFileW((stage + rel).c_str(), dst.c_str(), FALSE)) {
			if (err) *err = kMsgCopyFailed + narrow(rel);
			for (const std::wstring& s : staged) DeleteFileW((exeDir + s + L".new").c_str());
			return false;
		}
		staged.push_back(rel);
	}
	for (size_t i = 0; i < rels.size(); i++) {
		if (!MoveFileExW((exeDir + rels[i] + L".new").c_str(), (exeDir + rels[i]).c_str(),
		                 MOVEFILE_REPLACE_EXISTING)) {
			if (err) *err = kMsgReplaceFailed + narrow(rels[i]);
			for (size_t j = i; j < rels.size(); j++)
				DeleteFileW((exeDir + rels[j] + L".new").c_str());
			return false;
		}
	}
	return true;
}

// ---- translation-data classification ---------------------------------------

// THE boundary between the two release lines (see the header for why the safety
// direction flipped in v0.19.0). package_release.ps1 no longer keeps its own
// copy of this rule -- it calls --translation-data-list, which walks the staged
// tree through this exact function -- so there is one definition again.
bool IsTranslationDataRel(const std::wstring& rel)
{
	std::wstring p = rel;
	for (wchar_t& c : p) {
		if (c == L'/') c = L'\\';
		else c = (wchar_t)towlower(c);
	}
	if (p.compare(0, 5, L"data\\") != 0) return false;
	const std::wstring tail = p.substr(5);

	auto ends_with = [](const std::wstring& s, const wchar_t* suffix) {
		const size_t n = wcslen(suffix);
		return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
	};
	// Data\<game>\<locale>\*.json -- the POB dictionaries and the launcher's own
	// labels, which live under Data\launcher\<locale>\ for exactly this reason.
	for (const wchar_t* game : { L"poe1\\", L"poe2\\", L"launcher\\" }) {
		const size_t n = wcslen(game);
		if (tail.compare(0, n, game) != 0) continue;
		const std::wstring rest = tail.substr(n);
		// one more directory level, then a .json file: <locale>\<name>.json
		const size_t slash = rest.find(L'\\');
		if (slash == std::wstring::npos) return false;
		const std::wstring leaf = rest.substr(slash + 1);
		return !leaf.empty() && leaf.find(L'\\') == std::wstring::npos && ends_with(leaf, L".json");
	}
	// ⚠ Data\atlas_versions\<tag>\atlas_tree_zh.json used to be here and is
	// deliberately NOT any more. A season folder is only adopted when
	// atlas_tree_poe1.json + atlas_tree_zh.json + atlas\ are ALL present
	// (atlas_version_index.cpp, adoptFromDisk); putting one of the three in the
	// other zip splits the season in half, and anyone who has the app pack but
	// not yet the matching data pack loses the whole new league -- on the day the
	// league starts, which is exactly when it hurts most. The atlas text is
	// machine-fetched and rebuilt by the in-app updater anyway; translating it is
	// not a PR-shaped job (the same argument .gitignore already makes).
	if (tail.compare(0, 15, L"atlas_versions\\") == 0) return false;

	// The stamp itself is translation data: it must be swapped by the same
	// two-pass apply as the dictionaries it describes, or "content moved, version
	// did not" becomes reachable.
	return tail == L"translations_version.json" || tail == L"filter_items_zh.json" ||
	       tail == L"item_meta.json" || tail == L"item_classes_zh.json";
}

bool IsDataPackRel(const std::wstring& rel)
{
	if (IsTranslationDataRel(rel)) return true;
	std::wstring p = rel;
	for (wchar_t& c : p) {
		if (c == L'/') c = L'\\';
		else c = (wchar_t)towlower(c);
	}
	const wchar_t* prefix = L"data\\bridge\\";
	const size_t n = wcslen(prefix);
	if (p.compare(0, n, prefix) != 0) return false;
	const std::wstring leaf = p.substr(n);
	return leaf.size() > 4 && leaf.find(L'\\') == std::wstring::npos &&
	       leaf.compare(leaf.size() - 4, 4, L".lua") == 0;
}

bool ValidateDataPackStage(const std::wstring& stage, std::wstring* offending)
{
	std::vector<std::wstring> rels;
	list_files_rec(stage, L"", &rels);
	for (const std::wstring& rel : rels) {
		if (IsDataPackRel(rel)) continue;
		if (offending) *offending = rel;
		return false;
	}
	return true;
}

std::string ReadLocalDataVersion(const std::wstring& exeDir)
{
	std::string content;
	if (!read_file_utf8(exeDir + kDataStampRel, content)) return std::string();
	try {
		ordered_json v = ordered_json::parse(content);
		return v.value("dataVersion", std::string());
	} catch (...) {
		// A corrupt stamp reads as "unstamped", which costs one redundant
		// download and then repairs itself -- the alternative (treating it as
		// current) would strand the install on stale dictionaries forever.
		return std::string();
	}
}

// The message the button turns into when a check the user asked for fails.
//
// Only the failures whose cause is legible get rewritten; everything else is
// passed through verbatim. A guessed translation of an unfamiliar error is worse
// than the English, because it sends whoever reads the report to the wrong place
// and there is no way back to what the machine actually said.
//
// api.github.com's 401/403/429 arrive already worded by GitHubToken::ApiError
// (they no longer contain "HTTP 403"). What is left here is a raw 403/429 from
// any other host on the way -- release downloads on github.com and its CDN.
static std::string FriendlyCheckError(const std::string& err)
{
	const bool rateLimited = err.find("HTTP 403") != std::string::npos ||
	                         err.find("HTTP 429") != std::string::npos;
	if (rateLimited)
		return PT_UPD_FRIENDLY_LIMIT;
	return err;
}

// ---- policy -----------------------------------------------------------------

bool ParseDataTagSeq(const std::string& tag, long long* seq)
{
	if (tag.compare(0, 5, "data-") != 0 || tag.size() <= 5) return false;
	long long n = 0;
	for (size_t i = 5; i < tag.size(); i++) {
		if (tag[i] < '0' || tag[i] > '9') return false;
		n = n * 10 + (tag[i] - '0');
		if (n > 1'000'000'000ll) return false; // absurd: treat as malformed
	}
	if (seq) *seq = n;
	return true;
}

UpdatePlan PlanUpdates(bool hasAppAsset, AppVerKey remoteApp, AppVerKey localApp,
                       bool hasDataAsset, long long remoteDataSeq, long long localDataSeq,
                       bool autoData, bool allowBack)
{
	UpdatePlan p;
	// EVERY app bump prompts now, patch included. The old rule ("patch = data
	// only, apply it silently") rested on patch releases touching nothing but
	// Data\; with the dictionaries on their own line that premise is gone, and
	// applying an app pack always means renaming pob-zh.exe + engine\* and
	// restarting the process. Doing that without a click would close the program
	// in front of the user.
	p.appIsBack = remoteApp < localApp;
	p.promptApp = hasAppAsset && (remoteApp > localApp || (allowBack && p.appIsBack));

	// -1 (unstamped install) is smaller than every real sequence, so a v0.18.0
	// install picks up the newest pack exactly once and is stamped from then on.
	const bool dataNewer = hasDataAsset && remoteDataSeq > localDataSeq;
	p.applyDataNow = dataNewer && autoData;
	p.offerData = dataNewer && !autoData;
	return p;
}

bool MustRecheckBeforeApply(bool appOffered, bool offerIsBack, bool betaOn)
{
	return !appOffered || (offerIsBack && betaOn);
}

static bool parse_app_version(const std::string& s, std::tuple<int, int, int>* base, bool* isBeta);
static bool starts_with(const std::string& s, const char* prefix);

bool SeenNewerApp(const std::string& latestSeen, const std::string& localVer)
{
	std::tuple<int, int, int> seen, local;
	if (!parse_app_version(latestSeen, &seen, nullptr)) return false;
	if (!parse_app_version(localVer, &local, nullptr)) return false;
	return seen > local;
}

bool ShouldAutoApplyApp(const AutoApplyInputs& in)
{
	if (!in.settingOn) return false;
	if (in.alreadyTried) return false;
	// Only from the state that means "waiting for a click". Every later phase
	// (downloading, staging, ready) is already this same update in flight, and
	// starting it again would queue a second download of the same zip.
	if (in.phase != AppUpdatePhase::AppAvailable) return false;
	// Going back to stable replaces a newer build with an older one: never
	// without a click, whatever the setting says.
	if (in.isBack) return false;
	// Swapping engine\*.dll under a running POB is what SetHold protects against;
	// the click path is disabled for the same reason.
	if (in.pobBusy) return false;
	// The window where restarting costs nothing. Once the user has pressed launch
	// or opened a tool, the launcher closing itself is an interruption -- the
	// orange button is still right there for them.
	if (in.anythingLaunched) return false;
	return true;
}

// ---- AppUpdater --------------------------------------------------------------

void AppUpdater::loadState()
{
	appliedTrans_.clear();
	appliedApp_.clear();
	latestSeen_.clear();
	lastCheckUtc_ = 0;
	std::string content;
	if (read_file_utf8(exeDir_ + L"PobTools\\update_state.json", content)) {
		try {
			ordered_json v = ordered_json::parse(content);
			appliedTrans_ = v.value("appliedTranslations", std::string());
			appliedApp_ = v.value("appliedApp", std::string());
			latestSeen_ = v.value("latestSeen", std::string());
			lastCheckUtc_ = v.value("lastCheckUtc", 0ll);
			// 不是這一版寫的狀態 = 剛換過程式(更新是舊程序套用的,舊程式碼不會替新版
			// 清檢查時間)。新版可能正是解鎖某份資料包的那一版,所以一啟動就要檢查。
			if (v.value("stateApp", std::string()) != POBTOOLS_VERSION_STRING) lastCheckUtc_ = 0;
			seenNewerApp_ = SeenNewerApp(latestSeen_, POBTOOLS_VERSION_STRING);
		} catch (...) {
			// corrupt record reads as "never checked": forces a fresh check
			appliedTrans_.clear();
			appliedApp_.clear();
			latestSeen_.clear();
			lastCheckUtc_ = 0;
		}
	}
}

void AppUpdater::saveState()
{
	CreateDirectoryW((exeDir_ + L"PobTools").c_str(), nullptr);
	ordered_json v;
	v["lastCheckUtc"] = (long long)lastCheckUtc_;
	v["stateApp"] = POBTOOLS_VERSION_STRING;
	v["latestSeen"] = latestSeen_;
	v["appliedTranslations"] = appliedTrans_;
	v["appliedApp"] = appliedApp_;
	write_file_atomic(exeDir_ + L"PobTools\\update_state.json", v.dump(2));
}

void AppUpdater::Init(const std::wstring& exeDir)
{
	exeDir_ = exeDir;
	stop_.store(false); // support re-Init after a failed apply (Shutdown set it)
	loadState();
	{
		std::lock_guard<std::mutex> lk(stMx_);
		// A fresh status, not just fresh version fields: after a FAILED apply the
		// old one still said AppReadyToApply with the same stageDir, and the
		// launcher's very first Poll would have asked to apply it again -- a
		// MessageBox / launcher-frame loop with no way out but Task Manager.
		st_ = Status{};
		appOffered_ = false;
		st_.localVer = POBTOOLS_VERSION_STRING;
		st_.localDataVer = ReadLocalDataVersion(exeDir_);
	}
	worker_ = std::thread(&AppUpdater::workerLoop, this);
}

void AppUpdater::Shutdown()
{
	if (worker_.joinable()) {
		{
			std::lock_guard<std::mutex> lk(cmdMx_);
			stop_.store(true);
		}
		cmdCv_.notify_all();
		worker_.join();
	}
}

void AppUpdater::RequestCheck(CheckReason reason)
{
	if (!worker_.joinable()) return;
	const bool userAsked = (reason == CheckReason::UserAsked);
	static const long long kDay = 24ll * 3600 * 10'000'000; // FILETIME is 100ns units
	if (!userAsked && lastCheckUtc_ > 0 && now_filetime() - lastCheckUtc_ < kDay &&
	    !seenNewerApp_.load())
		return; // throttled: checked within the last day and nothing was left to install
	{
		std::lock_guard<std::mutex> lk(cmdMx_);
		cmdQ_.push_back(userAsked ? Cmd::CheckLoud : Cmd::Check);
	}
	cmdCv_.notify_one();
}

void AppUpdater::StartAppUpdate()
{
	if (!worker_.joinable()) return;
	{
		std::lock_guard<std::mutex> lk(cmdMx_);
		cmdQ_.push_back(Cmd::UpdateApp);
	}
	cmdCv_.notify_one();
}

void AppUpdater::StartTranslationUpdate()
{
	if (!worker_.joinable()) return;
	{
		std::lock_guard<std::mutex> lk(cmdMx_);
		cmdQ_.push_back(Cmd::UpdateTranslations);
	}
	cmdCv_.notify_one();
}

AppUpdater::Status AppUpdater::Poll()
{
	std::lock_guard<std::mutex> lk(stMx_);
	return st_;
}

void AppUpdater::AckNotice()
{
	std::lock_guard<std::mutex> lk(stMx_);
	if (st_.phase == AppUpdatePhase::TransDone || st_.phase == AppUpdatePhase::UpToDate ||
	    st_.phase == AppUpdatePhase::Error) {
		st_.phase = AppUpdatePhase::Idle;
		st_.message.clear();
	}
}

void AppUpdater::setPhase(AppUpdatePhase p, const std::string& msg)
{
	std::lock_guard<std::mutex> lk(stMx_);
	st_.phase = p;
	st_.message = msg;
}

void AppUpdater::workerLoop()
{
	for (;;) {
		Cmd cmd;
		{
			std::unique_lock<std::mutex> lk(cmdMx_);
			cmdCv_.wait(lk, [&] { return stop_.load() || !cmdQ_.empty(); });
			if (stop_.load()) break;
			cmd = cmdQ_.front();
			cmdQ_.pop_front();
		}
		// "Retry" on an error banner also lands here. If the last check offered
		// nothing (it failed, or decided there was nothing to install), latest_ may
		// still hold an older release -- installing it would downgrade without the
		// offer ever being shown. Ask again instead.
		// Same for a back-to-stable offer that outlived the beta switch being
		// turned on again (the re-check was skipped because a POB was running).
		if (cmd == Cmd::UpdateApp && MustRecheckBeforeApply(appOffered_, Poll().appIsBack, betaChannel_.load()))
			cmd = Cmd::CheckLoud;
		std::string err;
		if (cmd == Cmd::Check || cmd == Cmd::CheckLoud) {
			if (!doCheck(&err, cmd == Cmd::CheckLoud)) {
				// A background check stays quiet and is retried next launch
				// (lastCheckUtc is only persisted on success). A check the user
				// pressed a button for does NOT: putting the button back exactly
				// as it was is indistinguishable from "nothing to update", which
				// is the report this release exists to answer.
				log_line(exeDir_, "check failed: " + err);
				PobLog::Error("app-update", "check failed: " + err);
				if (cmd == Cmd::CheckLoud)
					setPhase(AppUpdatePhase::Error, FriendlyCheckError(err));
				else
					setPhase(AppUpdatePhase::Idle, "");
			}
		} else if (cmd == Cmd::UpdateTranslations) {
			appOffered_ = false; // a "retry" after this one failing must not install the app
			// The one-off apply behind the TransAvailable notice and behind the
			// "no dictionaries at all" banner. Deliberately not gated on
			// transUpdates_: the user pressed this.
			if (hold_.load()) {
				setPhase(AppUpdatePhase::Error, kMsgPobRunning);
			} else {
				// 按鈕可能在任何檢查跑完之前就被按下(全新安裝的橫幅、或這一輪
				// 檢查因為 POB 開著被跳過)。少了這一步,按鈕會回「找不到對應的
				// 翻譯資料」—— 而事實只是還沒去問過,使用者無從分辨。
				if (!latest_.hasData) {
					std::string derr;
					if (!fetchDataRelease(&latest_, &derr)) {
						log_line(exeDir_, "manual translation update: data line failed: " + derr);
						PobLog::Error("data-update", "release lookup failed: " + derr);
					}
				}
				if (!latest_.hasData) {
					setPhase(AppUpdatePhase::Error, kMsgNoDataAsset);
					PobLog::Error("data-update", "no translation asset on the newest data release");
				} else if (!doUpdateTranslations(&err)) {
					log_line(exeDir_, "manual translation update failed: " + err);
					PobLog::Error("data-update", "apply failed: " + err);
					setPhase(AppUpdatePhase::Error, err);
				}
			}
		} else {
			if (!doUpdateApp(&err)) {
				log_line(exeDir_, "app update failed: " + err);
				PobLog::Error("app-update", "apply failed: " + err);
				setPhase(AppUpdatePhase::Error, err);
			}
		}
	}
}

// 拿簽過章的清單所宣告的大小與雜湊,去擋收到的位元組。抽出來是為了讓自檢能
// **不碰網路**地驗這道閘門 —— 在此之前,「manifest 算出正確的數字」有 T19 在測,
// 「那些數字真的被拿去擋東西」卻一條測試都沒有。兩件事分開才叫測過。
static bool VerifyPayload(const std::vector<unsigned char>& bytes, const std::string& sha256hex,
                          unsigned long long expectedSize, std::string* err, std::string* detail)
{
	if (detail) detail->clear();

	// 大小先驗:比雜湊便宜,而且「大小對了雜湊不對」與「大小就不對」是兩種
	// 完全不同的故事,分開報才查得下去。
	if (expectedSize != 0 && bytes.size() != expectedSize) {
		if (detail) *detail = "size mismatch: got " + std::to_string(bytes.size()) +
		                      ", manifest says " + std::to_string(expectedSize);
		if (err) *err = kMsgSizeMismatch;
		return false;
	}

	// ⚠ 空的 sha256 以前代表「GitHub 沒給 digest,跳過檢查」。那條路已經移除:
	// 現在雜湊一律來自簽過章的 manifest,所以空值只可能是呼叫端寫錯,而
	// 「驗不了就照裝」正是這整次改動要消滅的行為。
	if (sha256hex.empty()) {
		if (detail) *detail = "internal: no expected sha256 supplied";
		if (err) *err = kMsgHashMismatch;
		return false;
	}
	std::string got;
	if (!Sha256Hex(bytes.data(), bytes.size(), &got) || got != to_lower_ascii(sha256hex)) {
		if (detail) *detail = "sha256 mismatch: got " + got + ", manifest says " +
		                      to_lower_ascii(sha256hex);
		if (err) *err = kMsgHashMismatch;
		return false;
	}
	return true;
}

bool AppUpdater::downloadAsset(const std::string& url, const std::string& sha256hex,
                               unsigned long long expectedSize,
                               std::vector<unsigned char>* out, std::string* err, bool reportBytes)
{
	std::wstring host, path;
	if (!split_https_url(url, &host, &path)) {
		if (err) *err = kMsgBadAssetUrl + url;
		return false;
	}
	HttpsClient c(host);
	HttpsClient::ProgressFn progress = nullptr;
	if (reportBytes) {
		progress = [this](unsigned long long got, unsigned long long total) {
			std::lock_guard<std::mutex> lk(stMx_);
			st_.bytesDone = got;
			st_.bytesTotal = total;
		};
	}
	// browser_download_url 302s to objects.githubusercontent.com; WinHTTP's
	// default redirect policy follows HTTPS->HTTPS across hosts.
	if (!c.Get(path, *out, err, &stop_, progress)) return false;

	std::string detail;
	const bool ok = VerifyPayload(*out, sha256hex, expectedSize, err, &detail);
	if (!detail.empty()) log_line(exeDir_, detail + " -- " + url);
	return ok;
}

// 驗簽 + 判斷 manifest 說的是不是這一版、有沒有這個資產。**不碰網路**,所以自檢
// 可以用現場產生的臨時金鑰把每一條拒絕路徑都走一次 —— 那些分支若只存在於一個
// 會發 HTTP 請求的函式裡,就等於永遠沒被測過,而它們正是「該拒的沒拒」與
// 「不該拒的拒了」兩種災難的所在。
//
// *detail 收一句要寫進更新記錄的英文說明(可能為空);*err 收要顯示給使用者的
// 中文訊息。兩者刻意分開:記錄要能查,畫面要能讀。
static bool VerifySignedManifest(const std::vector<unsigned char>& body,
                                 const std::string& sigHex,
                                 const std::string& expectTag,
                                 const std::string& assetName,
                                 const std::string& apiDigest,
                                 const char* const* keysHex, int keyCount,
                                 std::string* shaOut, unsigned long long* sizeOut,
                                 std::string* err, std::string* detail,
                                 std::string* minAppOut = nullptr)
{
	if (minAppOut) minAppOut->clear();
	shaOut->clear();
	*sizeOut = 0;
	if (detail) detail->clear();

	// --- 驗簽。這是整條鏈唯一不依賴 GitHub 的一步。--------------------------
	int keyIndex = -1;
	std::string sigErr;
	if (!VerifyReleaseSignatureWithKeys(body.data(), body.size(), sigHex, keysHex, keyCount,
	                                    &keyIndex, &sigErr)) {
		if (detail) *detail = "SIGNATURE REJECTED for " + expectTag + ": " + sigErr;
		if (err) *err = kMsgSigBad;
		return false;
	}

	// --- 驗過之後才解析內容 ------------------------------------------------
	try {
		ordered_json m = ordered_json::parse(body.begin(), body.end());
		if (m.value("schema", 0) != 1) {
			if (detail) *detail = "manifest schema is not 1 for " + expectTag;
			if (err) *err = kMsgManifestBad;
			return false;
		}
		// ⚠ 這一行擋的是「拿一份**有效簽章**的舊 manifest 掛到新 release 上」。
		// 少了它,簽章只證明「這份清單曾經是真的」,證明不了「它說的是這一版」。
		if (m.value("tag", std::string()) != expectTag) {
			if (detail) *detail = "manifest tag mismatch: says '" +
			                      m.value("tag", std::string()) + "', release is '" + expectTag + "'";
			if (err) *err = kMsgManifestBad;
			return false;
		}
		// minApp(選填):這份內容需要的最低程式版本。寫了卻解不出來 = 清單本身壞了,
		// 當成沒寫就等於把舊程式放進一份它用不了的資料,所以整份拒絕。
		if (m.contains("minApp")) {
			const std::string minApp = m["minApp"].is_string() ? m["minApp"].get<std::string>() : "";
			if (!parse_semver(minApp, nullptr)) {
				if (detail) *detail = "manifest minApp is not a version for " + expectTag;
				if (err) *err = kMsgManifestBad;
				return false;
			}
			if (minAppOut) *minAppOut = minApp;
		}
		if (!m.contains("assets") || !m["assets"].is_array()) {
			if (detail) *detail = "manifest has no assets array for " + expectTag;
			if (err) *err = kMsgManifestBad;
			return false;
		}
		int hits = 0;
		for (const auto& a : m["assets"]) {
			if (!a.is_object()) continue;
			if (a.value("name", std::string()) != assetName) continue;
			hits++;
			*shaOut = to_lower_ascii(a.value("sha256", std::string()));
			// value<T> 在型別不符時會 throw(而不是回預設值)。整份 manifest
			// 是我們自己產的,但「自己產的」不是輸入驗證 —— 外面那層 catch
			// 會把它變成一句拒絕,不會讓例外炸穿呼叫端。
			*sizeOut = a.value("size", 0ull);
		}
		// 同名兩筆 = 這份 manifest 本身有問題,挑一筆就是猜。
		// sha 長度與 size 非零一起檢查:一個只有 name 的空殼條目不能算數。
		if (hits != 1 || shaOut->size() != 64 || *sizeOut == 0) {
			if (detail) *detail = "manifest has " + std::to_string(hits) + " usable entr(y/ies) for '" +
			                      assetName + "' in " + expectTag + " -- refusing";
			shaOut->clear();
			*sizeOut = 0;
			if (err) *err = kMsgManifestBad;
			return false;
		}
	} catch (...) {
		if (detail) *detail = "manifest parse failed for " + expectTag;
		if (err) *err = kMsgManifestBad;
		return false;
	}

	// --- 第二個證人 --------------------------------------------------------
	// GitHub 自己算出來的 digest 若與簽過章的清單不一致,代表儲存在 GitHub 上的
	// 那份位元組已經不是被簽的那一份。此時**不要**默默相信 manifest 然後去下載
	// 一個必然會雜湊不符的檔 —— 直接停,並且把兩個值都寫進記錄。
	if (!apiDigest.empty() && to_lower_ascii(apiDigest) != *shaOut) {
		if (detail) *detail = "DIGEST CONFLICT for '" + assetName + "': signed manifest says " +
		                      *shaOut + ", GitHub reports " + to_lower_ascii(apiDigest);
		shaOut->clear();
		*sizeOut = 0;
		if (err) *err = kMsgManifestBad;
		return false;
	}
	if (detail) *detail = "manifest ok for " + expectTag + " (key #" + std::to_string(keyIndex) +
	                      ", asset '" + assetName + "')";
	return true;
}

bool AppUpdater::resolveSignedAsset(const SignedManifestRef& ref, const std::string& assetName,
                                    const std::string& apiDigest, std::string* shaOut,
                                    unsigned long long* sizeOut, std::string* err,
                                    std::string* minAppOut)
{
	shaOut->clear();
	*sizeOut = 0;
	if (minAppOut) minAppOut->clear();

	if (!ref.has() || assetName.empty()) {
		log_line(exeDir_, "release carries no signed manifest -- refusing to install");
		if (err) *err = kMsgNoSignature;
		return false;
	}

	// manifest 與簽章本身不能用雜湊驗(那個雜湊要從哪來?),它們的完整性完全
	// 來自簽章。所以這兩個下載刻意繞過 downloadAsset 的必填雜湊。
	// A manifest that could not be FETCHED is not a manifest that is missing.
	// Reporting a dropped connection as "release has no signature" made a
	// network blip look like a broken release, and classed it as a trust failure
	// that never fixes itself (issue #18). Only a 404/410 for an asset the release
	// lists is "missing"; everything else is the network and worth retrying.
	bool netFail = false;
	auto fetchSmall = [&](const std::string& url, std::vector<unsigned char>* buf) {
		std::wstring host, path;
		if (!split_https_url(url, &host, &path)) return false;
		HttpsClient c(host);
		std::string e;
		if (!c.Get(path, *buf, &e, &stop_)) {
			log_line(exeDir_, "manifest fetch failed: " + e + " — " + url);
			if (!starts_with(e, "HTTP 404") && !starts_with(e, "HTTP 410")) netFail = true;
			return false;
		}
		// 4 MB 是一個「不可能是 manifest」的界線。沒有它,一個被換成 2GB 的
		// 資產會在驗簽之前就先把記憶體吃光。
		if (buf->empty() || buf->size() > 4ull * 1024 * 1024) {
			log_line(exeDir_, "manifest size implausible (" + std::to_string(buf->size()) +
			                  " bytes) — " + url);
			return false;
		}
		return true;
	};

	std::vector<unsigned char> body, sigRaw;
	if (!fetchSmall(ref.url, &body) || !fetchSmall(ref.sigUrl, &sigRaw)) {
		if (err) *err = netFail ? kMsgManifestFetch : kMsgNoSignature;
		return false;
	}

	const std::string sigHex(reinterpret_cast<const char*>(sigRaw.data()), sigRaw.size());
	std::string detail;
	const bool ok = VerifySignedManifest(body, sigHex, ref.tag, assetName, apiDigest,
	                                     kUpdatePublicKeysHex, kUpdatePublicKeyCount,
	                                     shaOut, sizeOut, err, &detail, minAppOut);
	if (!detail.empty()) log_line(exeDir_, detail);
	return ok;
}

// 這則錯誤是「重試也不會好」的那一類嗎?三則信任訊息都是永久狀態:release 上
// 沒有簽章、簽章驗不過、清單與這一版對不上 —— 全部要人去修 release,不是等網路。
//
// ⚠ 用訊息常數比對而不是另立錯誤碼,是為了跟這個檔既有的錯誤傳遞方式一致
//(整支更新器都用 kMsg* 當錯誤值)。代價是加新的信任訊息時要回來補這裡,
// 所以自檢 T20 反過來驗:每一則信任訊息都必須被這個判斷認出來。
static bool IsTrustFailure(const std::string& msg)
{
	return msg == kMsgNoSignature || msg == kMsgSigBad || msg == kMsgManifestBad;
}

static bool CheckDataMinApp(const std::string& minApp, std::tuple<int, int, int> localApp,
                            std::string* err)
{
	if (minApp.empty()) return true; // 舊格式清單:沒有界線
	std::tuple<int, int, int> need;
	if (!parse_semver(minApp, &need)) { // VerifySignedManifest 已擋過,這裡只是不信呼叫端
		if (err) *err = kMsgManifestBad;
		return false;
	}
	if (localApp >= need) return true;
	if (err) *err = kMsgDataNeedsApp;
	return false;
}

static bool ends_with(const std::string& s, const char* suffix)
{
	const size_t n = strlen(suffix);
	return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
}

static bool starts_with(const std::string& s, const char* prefix)
{
	const size_t n = strlen(prefix);
	return s.size() >= n && s.compare(0, n, prefix) == 0;
}

// One release's asset list -> the single entry whose name starts with `prefix`
// and ends in `suffix`. "Exactly one" is asserted rather than "the first one":
// two matches means the release carries an asset nobody planned for, and picking
// one at random would install it.
static bool pick_asset_ex(const ordered_json& release, const char* prefix, const char* suffix,
                          std::string* url, std::string* sha, std::string* nameOut,
                          std::string* why)
{
	int hits = 0;
	if (release.contains("assets")) {
		for (const auto& a : release["assets"]) {
			std::string name = a.value("name", std::string());
			if (!starts_with(name, prefix)) continue;
			if (!ends_with(name, suffix)) continue;
			hits++;
			if (url) *url = a.value("browser_download_url", std::string());
			if (nameOut) *nameOut = name;
			if (sha) {
				std::string digest = a.value("digest", std::string());
				// GitHub 只承諾 "sha256:<hex>";別的方案就是我們不認得的東西,
				// 當作沒有。⚠ 這裡「沒有 digest」不再等於「不驗」——真正的
				// 判準是 manifest,digest 只是拿來交叉比對的第二個證人。
				if (starts_with(digest, "sha256:")) digest.erase(0, 7);
				else digest.clear();
				*sha = digest;
			}
		}
	}
	if (hits == 1) return true;
	if (hits > 1 && why) *why = kMsgAssetNotUnique + std::string(prefix);
	if (url) url->clear();
	if (sha) sha->clear();
	if (nameOut) nameOut->clear();
	return false;
}

static bool pick_asset(const ordered_json& release, const char* prefix,
                       std::string* url, std::string* sha, std::string* nameOut,
                       std::string* why)
{
	return pick_asset_ex(release, prefix, ".zip", url, sha, nameOut, why);
}

// 該 release 上的簽章資產對。⚠ 缺其中一個就當作整組不存在:一個沒有簽章的
// manifest 是完全沒有價值的東西,把它當成「有 manifest」只會讓後面的程式碼
// 多一條可以走錯的路。
// 回 true 時 *url / *sigUrl 都已填好。⚠ 缺其中一個就當作整組不存在:一個沒有
// 簽章的 manifest 是完全沒有價值的東西,把它當成「有 manifest」只會讓後面的
// 程式碼多一條可以走錯的路。
static bool pick_manifest_pair(const ordered_json& release,
                               std::string* url, std::string* sigUrl)
{
	std::string why;
	const bool hasJson = pick_asset_ex(release, kManifestPrefix, kManifestSuffix,
	                                   url, nullptr, nullptr, &why);
	const bool hasSig = pick_asset_ex(release, kManifestPrefix, kManifestSigSuffix,
	                                  sigUrl, nullptr, nullptr, &why);
	// ⚠ `.json` 後綴會不會同時吃到 `.json.sig`?不會 —— ends_with(".json") 對
	// "x.json.sig" 是 false。但這件事是這段程式碼正確性的支點,所以自檢有一條
	// 專門釘它(T18),不靠讀者自己相信。
	if (hasJson && hasSig) return true;
	url->clear();
	sigUrl->clear();
	return false;
}

struct DataReleasePick {
	long long seq = -1;
	std::string tag, url, sha, name, manifestUrl, manifestSig;
};

// The data line out of /releases: the highest data-<n> above localSeq that carries
// exactly one asset starting with `prefix`. Pulled out of fetchDataRelease so the
// self-test can drive it without GitHub (T40, T41). The manifest pair is filled
// when present; whether a release without one may be installed is decided later
// by resolveSignedAsset (it refuses).
static bool pick_data_release(const ordered_json& list, long long localSeq, const char* prefix,
                              DataReleasePick* out, std::vector<std::string>* rejected = nullptr)
{
	*out = DataReleasePick{};
	out->seq = localSeq;
	bool found = false;
	if (!list.is_array()) return false;
	for (const auto& r : list) {
		if (r.value("draft", false)) continue;
		long long seq = 0;
		const std::string tag = r.value("tag_name", std::string());
		if (!ParseDataTagSeq(tag, &seq)) continue;
		if (seq <= out->seq) continue; // 自己比大小,不信清單順序
		std::string url, sha, name, why;
		if (!pick_asset(r, prefix, &url, &sha, &name, &why)) {
			// 一個沒有資產的 data release 不該讓比它舊的那一個也失效
			if (!why.empty() && rejected) rejected->push_back(why);
			continue;
		}
		out->seq = seq;
		out->tag = tag;
		out->url = url;
		out->sha = sha;
		out->name = name;
		out->manifestUrl.clear();
		out->manifestSig.clear();
		pick_manifest_pair(r, &out->manifestUrl, &out->manifestSig);
		found = true;
	}
	if (!found) *out = DataReleasePick{};
	return found;
}

// "1.8.6" or "1.8.6-beta-<7..40 lowercase hex>" (the beta line's tag: the stable
// version it follows plus the commit it was built from). Anything else -- data-<n>,
// "-rc1", an empty or upper-case hash -- is refused, same as parse_semver did.
static bool parse_app_version(const std::string& s, std::tuple<int, int, int>* base, bool* isBeta)
{
	static const std::string kBeta = "-beta-";
	const size_t dash = s.find('-');
	std::tuple<int, int, int> v;
	if (!parse_semver(s.substr(0, dash), &v)) return false;
	const bool beta = dash != std::string::npos;
	if (beta) {
		if (s.compare(dash, kBeta.size(), kBeta) != 0) return false;
		const std::string hash = s.substr(dash + kBeta.size());
		if (hash.size() < 7 || hash.size() > 40) return false;
		for (char c : hash)
			if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
	}
	if (base) *base = v;
	if (isBeta) *isBeta = beta;
	return true;
}

// The stable line reads releases/latest, which a beta never is -- unless someone
// presses "Set as latest" on one. Refusing a beta tag there keeps that mistake from
// offering a test build to everybody; the beta line takes either shape.
static bool app_tag_ok_for_line(const std::string& ver, bool betaLine)
{
	bool isBeta = false;
	return parse_app_version(ver, nullptr, &isBeta) && (betaLine || !isBeta);
}

// GitHub's published_at "2026-11-12T07:25:30Z" -> 20261112072530, 0 if malformed.
// The hash in a beta tag cannot be ordered, so its release date is what does.
static long long published_key(const std::string& iso)
{
	int Y = 0, M = 0, D = 0, h = 0, m = 0, sec = 0, used = 0;
	if (sscanf_s(iso.c_str(), "%4d-%2d-%2dT%2d:%2d:%2dZ%n", &Y, &M, &D, &h, &m, &sec, &used) != 6 ||
	    used != (int)iso.size())
		return 0;
	return ((((Y * 100LL + M) * 100 + D) * 100 + h) * 100 + m) * 100 + sec;
}

// AppVerKey's 4th field for one release object: 0 for a stable tag, its
// published_key for a beta one (drafts carry published_at = null).
static long long release_order(const ordered_json& r, bool isBeta)
{
	if (!isBeta) return 0;
	const auto it = r.find("published_at");
	return (it != r.end() && it->is_string()) ? published_key(it->get<std::string>()) : 0;
}

// What one release object says about the app line. A struct of its own rather
// than AppUpdater::RemoteRelease (which is private, so a free function cannot
// name it) -- and the reason for pulling this apart from the HTTP call is that
// with the parsing welded to GetString there was no way to check asset
// selection, the manifest tag binding or the beta pick without talking to
// GitHub. The self-test drives the two functions below directly (T23, T23b).
struct AppReleasePick {
	std::string ver;                 // tag without the leading v
	std::string url, sha, name;
	std::string manifestUrl, manifestSig, manifestTag;
	bool prerelease = false;
	bool hasApp = false;
	long long order = 0;             // AppVerKey's 4th field: 0 = stable, published_key = beta
};

// One release object -> AppReleasePick. `rejected` collects what the caller
// should write to the log; it never fails the parse.
static bool read_app_release_json(const ordered_json& j, AppReleasePick* out,
                                  std::string* rejected)
{
	const std::string rawTag = j.value("tag_name", std::string());
	std::string tag = rawTag;
	if (!tag.empty() && (tag[0] == 'v' || tag[0] == 'V')) tag.erase(0, 1);
	out->ver = tag;
	out->prerelease = j.value("prerelease", false);
	bool isBeta = false;
	out->order = parse_app_version(tag, nullptr, &isBeta) ? release_order(j, isBeta) : 0;
	std::string why;
	out->hasApp = pick_asset(j, kAppAssetPrefix, &out->url, &out->sha, &out->name, &why);
	if (!why.empty() && rejected) *rejected = "app asset rejected: " + why;
	// ⚠ manifest 綁的是 release 的**原始** tag("v0.26.0"),不是去掉 v 之後
	// 的版號字串。兩者混用會讓 tag 比對永遠不符,而那個失敗長得像「簽章
	// 壞了」—— 是最難查的那種。
	std::string mUrl, mSig;
	if (pick_manifest_pair(j, &mUrl, &mSig)) {
		out->manifestUrl = mUrl;
		out->manifestSig = mSig;
		out->manifestTag = rawTag;
	} else if (out->hasApp && rejected && rejected->empty()) {
		*rejected = "app release " + rawTag + " has no signed manifest";
	}
	return out->hasApp;
}

// The beta line. releases/latest is GitHub's own "newest release that is
// neither draft nor prerelease", which is precisely what a beta must not be --
// so this walks the list instead and takes the highest version of ANY kind.
// Skipped, and why:
//   draft            — not published; nobody is supposed to see it yet.
//   unparsable tag   — this is what keeps the data line out: "data-12" has no
//                      leading v and parse_app_version refuses it, so a data
//                      release can never be mistaken for a program version.
//                      A future "v2.0.0-rc1" is likewise ignored rather than
//                      half-understood.
//   beta with no date — "X.Y.Z-beta-<hash>" is ordered by published_at; one
//                      without it cannot be placed against its siblings.
//   no update asset  — a release without PobTools-update-<ver>.zip is not an
//                      app release (a data release carries only the data zip).
// ⚠ Highest wins, computed here: the list comes back ordered by created_at, so
// a beta cut from an older commit sorts after the stable release it supersedes.
// Same trap fetchDataRelease documents for data-<n>.
static bool pick_beta_app_release(const ordered_json& arr, AppReleasePick* out,
                                  std::vector<std::string>* rejected,
                                  const std::string& localTag = std::string(),
                                  long long* localOrder = nullptr)
{
	bool found = false;
	AppVerKey best{ -1, -1, -1, -1 };
	for (const auto& r : arr) {
		if (r.value("draft", false)) continue;
		const std::string rawTag = r.value("tag_name", std::string());
		std::string tag = rawTag;
		if (!tag.empty() && (tag[0] == 'v' || tag[0] == 'V')) tag.erase(0, 1);
		std::tuple<int, int, int> b;
		bool isBeta = false;
		if (!parse_app_version(tag, &b, &isBeta)) continue;
		const long long order = release_order(r, isBeta);
		if (isBeta && order == 0) continue; // a beta with no usable date cannot be placed
		if (localOrder && !localTag.empty() && rawTag == localTag) *localOrder = order;
		const AppVerKey v{ std::get<0>(b), std::get<1>(b), std::get<2>(b), order };
		if (found && !(v > best)) continue;
		AppReleasePick cand;
		std::string why;
		const bool ok = read_app_release_json(r, &cand, &why);
		if (!why.empty() && rejected) rejected->push_back(why);
		if (!ok) continue;
		best = v;
		found = true;
		*out = cand;
	}
	return found;
}

bool AppUpdater::fetchAppRelease(RemoteRelease* rel, std::string* err)
{
	// The beta line reads the list; the stable line reads GitHub's own idea of
	// "latest", which is what keeps a prerelease invisible to it.
	const bool beta = betaChannel_.load();
	// Written down every check: which line an install is on is the first thing a
	// bug report needs, and the two paths are otherwise indistinguishable from
	// the outside (both can answer with the same version).
	log_line(exeDir_, beta ? "app line: beta (release list)"
	                       : "app line: stable (releases/latest)");
	std::string body;
	{
		HttpsClient api(kApiHost);
		if (!api.GetString(beta ? kReleasesPath : kLatestPath, body, err, &stop_))
			return false;
	}
	AppReleasePick pick;
	try {
		ordered_json j = ordered_json::parse(body);
		if (beta) {
			if (!j.is_array()) { if (err) *err = kMsgBadReleaseList; return false; }
			std::vector<std::string> rejected;
			const bool found = pick_beta_app_release(j, &pick, &rejected,
			                                         "v" POBTOOLS_VERSION_STRING, &rel->localOrder);
			for (const auto& why : rejected) log_line(exeDir_, why);
			if (!found) {
				// Not one release on the whole list carries an app asset. Said out
				// loud rather than swallowed: the beta line is opt-in, and answering
				// "up to date" would hide the one thing it was turned on to see.
				if (err) *err = kMsgNoAppAsset;
				return false;
			}
		} else {
			std::string why;
			read_app_release_json(j, &pick, &why);
			if (!why.empty()) log_line(exeDir_, why);
		}
	} catch (...) {
		if (err) *err = beta ? kMsgBadReleaseList : kMsgBadReleaseInfo;
		return false;
	}
	rel->appVer = pick.ver;
	rel->appUrl = pick.url;
	rel->appSha = pick.sha;
	rel->appName = pick.name;
	rel->hasApp = pick.hasApp;
	rel->appPrerelease = pick.prerelease;
	rel->appOrder = pick.order;
	rel->appManifest.url = pick.manifestUrl;
	rel->appManifest.sigUrl = pick.manifestSig;
	rel->appManifest.tag = pick.manifestTag;
	// ⚠ 這裡解析失敗就整個檢查失敗,是刻意的:releases/latest 回了一個不是
	// semver 的 tag,代表有人把 data-<n> 發成了正式 release,那正是本次改版
	// 最高風險的那一格 —— 沉默地繼續會讓使用者以為自己是最新版。
	if (!app_tag_ok_for_line(rel->appVer, beta)) {
		if (err) *err = kMsgBadVersion + rel->appVer;
		return false;
	}
	return true;
}

bool AppUpdater::fetchDataRelease(RemoteRelease* rel, std::string* err)
{
	std::string body;
	{
		HttpsClient api(kApiHost);
		if (!api.GetString(kReleasesPath, body, err, &stop_)) return false;
	}
	try {
		ordered_json j = ordered_json::parse(body);
		if (!j.is_array()) {
			if (err) *err = kMsgBadReleaseList;
			return false;
		}
		DataReleasePick pick;
		std::vector<std::string> rejected;
		const bool found = pick_data_release(j, rel->dataSeq, kDataAssetPrefix, &pick, &rejected);
		for (const std::string& why : rejected) log_line(exeDir_, "data asset rejected: " + why);
		if (found) {
			rel->dataSeq = pick.seq;
			rel->dataTag = pick.tag;
			rel->dataUrl = pick.url;
			rel->dataSha = pick.sha;
			rel->dataName = pick.name;
			// data 線的 tag 本身就沒有 v 前綴("data-5"),直接用。
			rel->dataManifest = SignedManifestRef{};
			if (!pick.manifestUrl.empty()) {
				rel->dataManifest.url = pick.manifestUrl;
				rel->dataManifest.sigUrl = pick.manifestSig;
				rel->dataManifest.tag = pick.tag;
			} else {
				log_line(exeDir_, "data release " + pick.tag + " has no signed manifest");
			}
			rel->hasData = true;
		}
	} catch (...) {
		if (err) *err = kMsgBadReleaseList;
		return false;
	}
	// 「一個 data release 都還沒發」在過渡期是正常狀態,不是壞掉 —— 但它與
	// 「清單抓不到」在畫面上長得一模一樣(兩者都是什麼都沒有),所以回 false
	// 讓 doCheck 把原因寫進 log。呼叫端本來就把這條線當非致命處理。
	if (!rel->hasData) {
		if (err) *err = kMsgNoDataRelease;
		return false;
	}
	return true;
}

bool AppUpdater::doCheck(std::string* err, bool userAsked)
{
	// A POB is running: it holds engine\*.dll open, and this function goes on to
	// overwrite Data\*.json with a fresh translation pack. Return without
	// recording the check time, so the next tick after the hold lifts retries.
	if (hold_.load()) return true;

	setPhase(AppUpdatePhase::Checking, kMsgChecking);
	appOffered_ = false; // until this check decides otherwise
	{
		std::lock_guard<std::mutex> lk(stMx_);
		st_.appIsBack = false;
	}

	// --- App 線(致命):失敗就整個檢查失敗,沿用舊行為 ---------------------
	RemoteRelease rel;
	if (!fetchAppRelease(&rel, err)) return false;

	// --- Data 線(非致命):翻譯拉不到,程式更新照常 -----------------------
	// 兩條線分開請求就是為了這一格。共用一次請求的話,翻譯線的任何毛病
	//(還沒發過 data release、清單暫時打不開)都會連坐擋掉程式更新。
	{
		std::string derr;
		if (!fetchDataRelease(&rel, &derr))
			log_line(exeDir_, "data line unavailable (non-fatal): " + derr);
	}

	std::tuple<int, int, int> r3{}, l3{};
	bool localBeta = false;
	parse_app_version(rel.appVer, &r3, nullptr); // fetchAppRelease 已驗過
	parse_app_version(POBTOOLS_VERSION_STRING, &l3, &localBeta);
	const AppVerKey remoteApp{ std::get<0>(r3), std::get<1>(r3), std::get<2>(r3), rel.appOrder };
	// 本機 beta 在清單上找不到自己(穩定線不抓清單,或那版被刪)時當 1:
	// 比同版號的正式版新、比任何已發布的同版號 beta 舊。
	const long long localOrder = !localBeta ? 0 : (rel.localOrder > 0 ? rel.localOrder : 1);
	const AppVerKey localApp{ std::get<0>(l3), std::get<1>(l3), std::get<2>(l3), localOrder };

	const std::string localData = ReadLocalDataVersion(exeDir_);
	long long localDataSeq = -1;
	ParseDataTagSeq(localData, &localDataSeq); // 解不出來就維持 -1

	latest_ = rel;
	latestSeen_ = rel.appVer;
	seenNewerApp_ = SeenNewerApp(latestSeen_, POBTOOLS_VERSION_STRING);
	{
		std::lock_guard<std::mutex> lk(stMx_);
		st_.latestAppVer = rel.appVer;
		st_.latestDataVer = rel.dataTag;
		st_.localDataVer = localData;
	}

	const UpdatePlan plan = PlanUpdates(rel.hasApp, remoteApp, localApp,
	                                    rel.hasData, rel.dataSeq, localDataSeq,
	                                    transUpdates_.load(),
	                                    userAsked && !betaChannel_.load());
	{
		std::lock_guard<std::mutex> lk(stMx_);
		st_.appIsBack = plan.promptApp && plan.appIsBack;
	}
	appOffered_ = plan.promptApp;

	// 翻譯線先跑(它會自己套用完),程式線接著**無條件**判斷。
	// ⚠ 這兩段以前是 if / else-if。當時 patch 與 minor 互斥所以安全,拆線後
	// 兩者可以同時成立(v0.19.0 與 data-N 同日發),而 else-if 會讓翻譯套用完
	// 之後**吞掉程式更新提示**,同時 lastCheckUtc 已落盤 → 沉默 24 小時。
	bool dataOk = true;
	if (plan.applyDataNow && hold_.load()) {
		// The check began with no POB running, but the network round trips took
		// long enough for one to start (or for the engine to begin reading
		// Data\*.json). Writing the pack now would swap dictionaries under it.
		// Same outcome as a failed apply: nothing recorded, retried next time.
		log_line(exeDir_, "translation update deferred: a POB started during the check");
		setPhase(AppUpdatePhase::Idle, "");
		dataOk = false;
	} else if (plan.applyDataNow) {
		std::string terr;
		const bool applied = doUpdateTranslations(&terr);
		if (!applied && terr == kMsgDataNeedsApp) {
			// Not a failure: the pack is fine, this program is too old for it, and
			// the app line below prompts for the update that unlocks it. Retrying on
			// every start would change nothing, so the check time is recorded.
			setPhase(AppUpdatePhase::Idle, "");
		} else if (!applied) {
			log_line(exeDir_, "translation update failed: " + terr);
			// 網路壞掉會自己好,所以照舊靜默重試(舊字典完好,lastCheckUtc 沒落盤)。
			// 但**信任失敗不會自己好** —— 沒簽章、簽章不符、清單對不上,重試一萬次
			// 都是同一個結果。那種情況靜默的後果是使用者永遠停在舊字典,而且畫面上
			// 沒有任何線索可以讓他知道、更沒有線索可以回報給我們。說出來。
			// Both are logged. A trust failure never fixes itself and is the most
			// important line this file can carry; a transport failure is quiet on
			// screen by design, which is exactly why it needs the written record.
			PobLog::Error(IsTrustFailure(terr) ? "sig" : "data-update",
			              "translation line: " + terr);
			if (IsTrustFailure(terr)) {
				setPhase(AppUpdatePhase::Error, terr);
			} else {
				setPhase(AppUpdatePhase::Idle, "");
			}
			dataOk = false;
		}
	} else if (plan.offerData) {
		// Opted out. Saying "up to date" here would be false, and leaving no way to
		// take the pack would mean toggling the setting back and forth -- so name
		// the version and let the UI offer a one-off apply.
		setPhase(AppUpdatePhase::TransAvailable,
		         MsgDataAvailable(rel.dataTag));
	}

	if (plan.promptApp && plan.appIsBack) {
		log_line(exeDir_, "beta line off: offering stable v" + rel.appVer + " over v" POBTOOLS_VERSION_STRING);
		setPhase(AppUpdatePhase::AppAvailable, MsgAppBack(rel.appVer));
	} else if (plan.promptApp) {
		setPhase(AppUpdatePhase::AppAvailable,
		         MsgAppAvailable(rel.appVer, rel.appPrerelease));
	} else {
		// 沒有程式更新時,不要把翻譯線剛設好的通知蓋掉;兩線都沒事才報最新版。
		std::lock_guard<std::mutex> lk(stMx_);
		if (st_.phase == AppUpdatePhase::Checking) {
			st_.phase = AppUpdatePhase::UpToDate;
			st_.message = MsgUpToDate();
		}
	}

	if (dataOk) lastCheckUtc_ = now_filetime();
	saveState();
	return true;
}

bool AppUpdater::doUpdateTranslations(std::string* err)
{
	setPhase(AppUpdatePhase::TransUpdating, MsgDataDownloading(latest_.dataTag));

	// 先把「這個檔應該長什麼樣」從簽過章的清單裡取出來,再下載。順序不能反 ——
	// 反過來就變成「先把來路不明的位元組收下,再回頭找理由相信它」。
	std::string wantSha, minApp;
	unsigned long long wantSize = 0;
	if (!resolveSignedAsset(latest_.dataManifest, latest_.dataName, latest_.dataSha,
	                        &wantSha, &wantSize, err, &minApp))
		return false;
	// 下載之前就擋:這份字典要更新的程式才讀得懂,裝了只會換來半翻譯的畫面。
	std::tuple<int, int, int> localApp;
	parse_app_version(POBTOOLS_VERSION_STRING, &localApp, nullptr); // beta 以基底版號比
	if (!CheckDataMinApp(minApp, localApp, err)) {
		log_line(exeDir_, latest_.dataTag + " needs app " + minApp + ", this is " +
		                  POBTOOLS_VERSION_STRING + " -- not applied");
		return false;
	}

	std::vector<unsigned char> buf;
	if (!downloadAsset(latest_.dataUrl, wantSha, wantSize, &buf, err, false)) return false;

	// ⚠ 快取目錄名用各自的版號。兩線共用一個 "<ver>" 目錄時,一線的
	// remove_dir_rec 會把另一線正在用的 stage 一起刪掉。
	std::wstring cacheDir = exeDir_ + L"PobTools\\cache\\app_update\\" + widen(latest_.dataTag);
	std::wstring stage = cacheDir + L"\\trans_stage\\";
	remove_dir_rec(cacheDir);
	if (!ExtractZipToDir(buf.data(), buf.size(), stage, err)) return false;

	// pack sanity: dictionaries only — a mispackaged asset must not slip through
	if (!dir_exists(stage + L"Data") || file_exists(stage + L"pob-zh.exe") ||
	    dir_exists(stage + L"engine")) {
		if (err) *err = kMsgDataPackBad;
		remove_dir_rec(cacheDir);
		return false;
	}

	// Every file must be something a data pack is allowed to carry (dictionaries,
	// the stamp, Data\bridge\*.lua). One file outside that set and the whole pack
	// is refused, untouched: a signed pack with a stray .dll or a .lua in the
	// wrong place is a packaging error we would rather notice than half-apply.
	std::wstring offending;
	if (!ValidateDataPackStage(stage, &offending)) {
		if (err) *err = kMsgDataPackBad;
		log_line(exeDir_, "data pack refused: " + narrow(offending) + " is not translation data");
		remove_dir_rec(cacheDir);
		return false;
	}

	std::vector<std::wstring> rels;
	list_files_rec(stage, L"", &rels);
	const bool packHasStamp = file_exists(stage + kDataStampRel);
	if (!apply_content_two_pass(exeDir_, stage, rels, err)) {
		remove_dir_rec(cacheDir);
		return false;
	}
	// The stamp normally rides inside the pack and lands atomically with the
	// content it describes. A pack without one (hand-built by a translator) would
	// otherwise leave the install unstamped and redownload the same 4.4MB every
	// single day, so write it here as a fallback -- late, but bounded.
	if (!packHasStamp) {
		ordered_json v;
		v["dataVersion"] = latest_.dataTag;
		write_file_atomic(exeDir_ + kDataStampRel, v.dump(2));
		log_line(exeDir_, "pack carried no translations_version.json; stamped locally");
	}

	appliedTrans_ = latest_.dataTag; // informational only; the stamp is the truth
	remove_dir_rec(cacheDir);
	{
		std::lock_guard<std::mutex> lk(stMx_);
		st_.localDataVer = ReadLocalDataVersion(exeDir_);
		// 手動路徑可能沒經過 doCheck,latestDataVer 還是空的 —— UI 的
		// 「翻譯資料已更新至 」後面就會什麼都沒有。
		st_.latestDataVer = latest_.dataTag;
		st_.phase = AppUpdatePhase::TransDone;
		st_.message = MsgDataApplied(latest_.dataTag);
	}
	log_line(exeDir_, "translations updated to " + latest_.dataTag + " (" +
	                  std::to_string(rels.size()) + " files)");
	return true;
}

// stage layout sanity shared by the worker and the (re)validation in apply
static bool validate_app_stage(const std::wstring& stage, std::string* err)
{
	if (file_size(stage + L"pob-zh.exe") < (1ll << 20) ||
	    !file_exists(stage + L"engine\\SimpleGraphic.dll") ||
	    !file_exists(stage + L"engine\\glfw3.dll") ||
	    !file_exists(stage + L"engine\\libGLESv2.dll") ||
	    !dir_exists(stage + L"Data")) {
		if (err) *err = kMsgStageBad;
		return false;
	}
	return true;
}

bool AppUpdater::doUpdateApp(std::string* err)
{
	if (!latest_.hasApp) {
		if (err) *err = kMsgNoAppAsset;
		return false;
	}

	ULARGE_INTEGER freeBytes{};
	if (GetDiskFreeSpaceExW(exeDir_.c_str(), &freeBytes, nullptr, nullptr) &&
	    freeBytes.QuadPart < 300ull * 1024 * 1024) {
		if (err) *err = kMsgNoDiskSpace;
		return false;
	}

	// 驗簽在下載 34MB 之前。除了「不先收下來路不明的東西」之外還有一個好處:
	// 一個沒簽章的 release 會在按下按鈕後一秒內就失敗,而不是下載完才說不要。
	std::string wantSha;
	unsigned long long wantSize = 0;
	if (!resolveSignedAsset(latest_.appManifest, latest_.appName, latest_.appSha,
	                        &wantSha, &wantSize, err))
		return false;

	{
		std::lock_guard<std::mutex> lk(stMx_);
		st_.phase = AppUpdatePhase::AppDownloading;
		st_.message = MsgAppDownloading(latest_.appVer);
		st_.bytesDone = st_.bytesTotal = 0;
	}
	std::vector<unsigned char> buf;
	if (!downloadAsset(latest_.appUrl, wantSha, wantSize, &buf, err, true)) return false;

	setPhase(AppUpdatePhase::AppStaging, kMsgStaging);
	std::wstring cacheDir = exeDir_ + L"PobTools\\cache\\app_update\\v" + widen(latest_.appVer);
	std::wstring stage = cacheDir + L"\\app_stage\\";
	remove_dir_rec(cacheDir);
	if (!ExtractZipToDir(buf.data(), buf.size(), stage, err)) return false;
	if (!validate_app_stage(stage, err)) return false;

	{
		std::lock_guard<std::mutex> lk(stMx_);
		st_.phase = AppUpdatePhase::AppReadyToApply;
		st_.message = kMsgReadyRestart;
		st_.applyPending = true;
		st_.stageDir = stage;
	}
	return true;
}

// ---- swap / cleanup -----------------------------------------------------------

// Moves a file that may be running or loaded out of the way as <path>.old. A
// previous backup still held by a process that runs from it (a POB or new-
// interface window left open across the last update runs from pob-zh.exe.old)
// can be neither deleted nor replaced; then .old2 ... .old9 are tried instead of
// failing the whole update (field report 2026-09-28: 「備份失敗: pob-zh.exe」).
// Returns the backup path, or "" when every name is taken.
static std::wstring move_to_backup(const std::wstring& p)
{
	for (int n = 1; n <= 9; n++) {
		const std::wstring bak = p + (n == 1 ? std::wstring(L".old") : L".old" + std::to_wstring(n));
		if (MoveFileExW(p.c_str(), bak.c_str(), MOVEFILE_REPLACE_EXISTING)) return bak;
	}
	return std::wstring();
}

static void delete_old_backups(const std::wstring& exeDir, int retries)
{
	auto tryDelete = [&](const std::wstring& p) {
		for (int i = 0; i < retries; i++) {
			SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_NORMAL);
			if (DeleteFileW(p.c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND) return;
			Sleep(200);
		}
	};
	// *.old and the numbered *.old2..9 move_to_backup falls back to
	WIN32_FIND_DATAW fd{};
	HANDLE h = FindFirstFileW((exeDir + L"pob-zh.exe.old*").c_str(), &fd);
	if (h != INVALID_HANDLE_VALUE) {
		do {
			if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) tryDelete(exeDir + fd.cFileName);
		} while (FindNextFileW(h, &fd));
		FindClose(h);
	}
	h = FindFirstFileW((exeDir + L"*.dll.old*").c_str(), &fd);
	if (h != INVALID_HANDLE_VALUE) {
		do {
			if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) tryDelete(exeDir + fd.cFileName);
		} while (FindNextFileW(h, &fd));
		FindClose(h);
	}
	h = FindFirstFileW((exeDir + L"engine\\*.old*").c_str(), &fd);
	if (h != INVALID_HANDLE_VALUE) {
		do {
			if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
				tryDelete(exeDir + L"engine\\" + fd.cFileName);
		} while (FindNextFileW(h, &fd));
		FindClose(h);
	}
}

int RemoveStrayRootDlls(const std::wstring& exeDir)
{
	// Only for the engine\ layout: a legacy flat install keeps its DLLs beside
	// the exe on purpose. And only a root DLL whose twin lives in engine\ -- a
	// file we do not ship there is not ours to touch.
	if (!file_exists(exeDir + L"engine\\SimpleGraphic.dll")) return 0;
	int removed = 0;
	WIN32_FIND_DATAW fd{};
	HANDLE h = FindFirstFileW((exeDir + L"*.dll").c_str(), &fd);
	if (h == INVALID_HANDLE_VALUE) return 0;
	do {
		if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
		const std::wstring name = fd.cFileName;
		if (!file_exists(exeDir + L"engine\\" + name)) continue;
		const std::wstring p = exeDir + name;
		// already loaded by this process (or another launcher): cannot be
		// deleted, but a loaded image can be renamed; the *.dll.old goes next time
		if (DeleteFileW(p.c_str()) || !move_to_backup(p).empty()) {
			removed++;
			log_line(exeDir, "removed stray root DLL (engine\\ has its own copy): " + narrow(name));
		}
	} while (FindNextFileW(h, &fd));
	FindClose(h);
	return removed;
}

void CleanupAppUpdateLeftovers(const std::wstring& exeDir)
{
	// v1.7.0-1.7.3 packages carried copies of engine\ DLLs in the install root
	// by mistake. The exe's folder is searched first, so the launcher loaded
	// those instead of engine\'s -- and held them locked, which made the next
	// update fail to replace glfw3.dll. Take them out before anything loads one.
	RemoveStrayRootDlls(exeDir);
	// One attempt, no retry sleeps: this runs before the launcher window exists,
	// and right after an update the .old files are still held by the exiting
	// previous exe -- five 200 ms retries used to put up to a second in front of
	// the first frame. A backup that survives is deleted on the next start.
	delete_old_backups(exeDir, 1);
	if (dir_exists(exeDir + L"PobTools\\cache\\app_update"))
		remove_dir_rec(exeDir + L"PobTools\\cache\\app_update");
}

int ApplyStagedAppUpdateAndRelaunch(const std::wstring& exeDir, const std::wstring& stageDir,
                                    const std::string& tag, bool relaunch, std::string* errOut,
                                    bool includeTranslations)
{
	auto fail = [&](const std::string& m) {
		log_line(exeDir, "apply failed: " + m);
		if (errOut) *errOut = m;
		return 1;
	};

	std::wstring stage = stageDir;
	if (!stage.empty() && stage.back() != L'\\') stage += L'\\';

	// one apply at a time per install dir (two launcher instances)
	unsigned long long hash = 1469598103934665603ull; // FNV-1a over the lowered dir
	for (wchar_t c : exeDir) {
		wchar_t l = (c >= L'A' && c <= L'Z') ? c + 32 : c;
		hash = (hash ^ (unsigned long long)l) * 1099511628211ull;
	}
	wchar_t mname[64];
	swprintf_s(mname, L"Local\\PobTools-appswap-%016llx", hash);
	HANDLE mtx = CreateMutexW(nullptr, TRUE, mname);
	if (!mtx) return fail(kMsgLockFailed);
	if (GetLastError() == ERROR_ALREADY_EXISTS) {
		CloseHandle(mtx);
		return fail(kMsgOtherInstance);
	}

	int rc = 1;
	std::string msg;
	do {
		std::string verr;
		if (!validate_app_stage(stage, &verr)) { msg = verr; break; }

		std::vector<std::wstring> rels;
		list_files_rec(stage, L"", &rels);
		std::vector<std::wstring> content, boot;
		int skippedTrans = 0;
		for (const std::wstring& rel : rels) {
			// Root-level DLLs too: Windows searches the exe's own folder BEFORE the
			// SetDllDirectoryW(engine\\) one, so a DLL sitting beside pob-zh.exe is
			// the copy the running launcher has loaded -- overwriting it fails
			// ("內容檔替換失敗: glfw3.dll", field report on 1.7.3), renaming works.
			const bool rootDll = rel.find(L'\\') == std::wstring::npos && rel.size() > 4 &&
			                     _wcsicmp(rel.c_str() + rel.size() - 4, L".dll") == 0;
			if (rel == L"pob-zh.exe" || rootDll || rel.compare(0, 7, L"engine\\") == 0) { boot.push_back(rel); continue; }
			// Normally a no-op since v0.19.0: PobTools-update-<ver>.zip carries no
			// dictionaries at all. Kept as the last line of defence for the two
			// cases where the stage DOES hold them -- someone pointed at the full
			// zip, or packaging leaked a dictionary into the app pack.
			if (!includeTranslations && IsTranslationDataRel(rel)) { skippedTrans++; continue; }
			content.push_back(rel);
		}
		if (skippedTrans)
			log_line(exeDir, "translation updates off: kept " + std::to_string(skippedTrans) +
			                 " existing dictionary file(s)");

		delete_old_backups(exeDir, 1);

		// content set (Data\, Fonts\, docs): a failure here leaves exe +
		// engine untouched (never-downgrade)
		if (!apply_content_two_pass(exeDir, stage, content, &msg)) break;

		// bootable set (exe + engine DLLs): back up as *.old, then move the
		// staged replacement in (same volume = atomic rename). Renaming works
		// on the running exe and on loaded DLL images.
		struct Rb { std::wstring dst; std::wstring bak; bool placed = false; };
		std::vector<Rb> rb;
		bool ok = true;
		for (const std::wstring& rel : boot) {
			Rb r;
			r.dst = exeDir + rel;
			if (file_exists(r.dst)) {
				r.bak = move_to_backup(r.dst);
				if (r.bak.empty()) {
					msg = kMsgBackupFailed + narrow(rel);
					ok = false;
					break;
				}
				if (r.bak != r.dst + L".old") log_line(exeDir, "backup: " + narrow(rel) + ".old is held, used " + narrow(r.bak.substr(exeDir.size())));
			}
			rb.push_back(r);
		}
		if (ok) {
			for (size_t i = 0; i < boot.size(); i++) {
				ensure_parent_dir(exeDir + boot[i]);
				bool placed = false;
				for (int t = 0; t < 3 && !placed; t++) { // Defender can pin fresh files briefly
					placed = MoveFileExW((stage + boot[i]).c_str(), (exeDir + boot[i]).c_str(),
					                     MOVEFILE_REPLACE_EXISTING) != 0;
					if (!placed) Sleep(300);
				}
				if (!placed) {
					msg = kMsgPlaceFailed + narrow(boot[i]);
					ok = false;
					break;
				}
				rb[i].placed = true;
			}
		}
		if (!ok) {
			for (auto it = rb.rbegin(); it != rb.rend(); ++it) {
				if (it->placed) DeleteFileW(it->dst.c_str());
				if (!it->bak.empty())
					MoveFileExW(it->bak.c_str(), it->dst.c_str(), MOVEFILE_REPLACE_EXISTING);
			}
			msg += kMsgRolledBack;
			break;
		}

		// informational record; the new exe's compile-time constant is the truth
		{
			std::string content2;
			ordered_json v;
			if (read_file_utf8(exeDir + L"PobTools\\update_state.json", content2)) {
				try { v = ordered_json::parse(content2); } catch (...) { v = ordered_json(); }
			}
			v["appliedApp"] = tag;
			// ⚠ 這裡以前會在 includeTranslations 時寫 appliedTranslations = <程式版號>。
			// 拆兩線之後那是錯的:程式版號與 data-<n> 不同號,寫進去只會污染一個
			// 現在純資訊性的欄位。翻譯資料的真值是 Data\translations_version.json,
			// 它跟著內容一起被搬,不需要也不該由這裡代寫。
			CreateDirectoryW((exeDir + L"PobTools").c_str(), nullptr);
			write_file_atomic(exeDir + L"PobTools\\update_state.json", v.dump(2));
		}
		log_line(exeDir, "app updated to v" + tag);

		if (relaunch) {
			std::wstring exe = exeDir + L"pob-zh.exe";
			std::vector<wchar_t> cmd(exe.size() + 3);
			swprintf_s(cmd.data(), cmd.size(), L"\"%s\"", exe.c_str());
			STARTUPINFOW si{};
			si.cb = sizeof(si);
			PROCESS_INFORMATION pi{};
			if (CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr,
			                   exeDir.c_str(), &si, &pi)) {
				CloseHandle(pi.hThread);
				CloseHandle(pi.hProcess);
			}
		}
		rc = 0;
	} while (false);

	ReleaseMutex(mtx);
	CloseHandle(mtx);
	if (rc != 0) return fail(msg.empty() ? kMsgApplyFailed : msg);
	return 0;
}

// ---- CLI wrappers ---------------------------------------------------------------

static void attach_parent_console()
{
	if (AttachConsole(ATTACH_PARENT_PROCESS)) {
		FILE* f = nullptr;
		freopen_s(&f, "CONOUT$", "w", stdout);
	}
}

int RunAppUpdateCli(const std::wstring& exeDir, bool checkOnly, bool allowBack)
{
	attach_parent_console();

	AppUpdater u;
	u.exeDir_ = exeDir;
	u.loadState();
	// The CLI has to honour the same opt-out as the UI, or "update from a script"
	// becomes the one path that still overwrites edited dictionaries.
	const LauncherConfig cliCfg = LoadLauncherConfig(exeDir + L"pob-zh.ini");
	u.SetTranslationUpdates(cliCfg.updateTranslations);
	// ...and the same channel, or the CLI is the one path that cannot see (or
	// verify) the beta line.
	u.SetBetaChannel(cliCfg.betaChannel);
	const bool wantTrans = cliCfg.updateTranslations;
	{
		std::lock_guard<std::mutex> lk(u.stMx_);
		u.st_.localVer = POBTOOLS_VERSION_STRING;
	}

	std::string err;
	if (!u.doCheck(&err, allowBack)) {
		printf("FAIL: %s\n", err.c_str());
		log_line(exeDir, std::string("cli check failed: ") + err);
		// The CLI calls doCheck DIRECTLY instead of queueing a command, so it never
		// passes the worker's logging branch. Found by actually running
		// --app-update-check against a build pointed at a nonexistent repo: the
		// check failed, exit code 1, and the failure log stayed empty. Reading the
		// code would not have shown this -- the two paths look interchangeable.
		PobLog::Error("app-update", "check failed (CLI): " + err);
		return 1;
	}
	AppUpdater::Status st = u.Poll();
	// 兩個版號都印。這是舊客戶端相容性驗證(拿 v0.18.0 的 exe 跑 --app-update-check)
	// 唯一的肉眼證據來源,所以程式版與資料版必須分行看得見。
	printf("app:  local v%s, remote v%s\n", POBTOOLS_VERSION_STRING, st.latestAppVer.c_str());
	printf("data: local %s, remote %s\n",
	       st.localDataVer.empty() ? "(unstamped)" : st.localDataVer.c_str(),
	       st.latestDataVer.empty() ? "(none)" : st.latestDataVer.c_str());
	printf("%s\n", st.message.c_str());
	log_line(exeDir, "cli check: app local v" POBTOOLS_VERSION_STRING ", remote v" +
	                 st.latestAppVer + "; data local " + st.localDataVer + ", remote " +
	                 st.latestDataVer);
	if (checkOnly || st.phase != AppUpdatePhase::AppAvailable) return 0;

	if (!u.doUpdateApp(&err)) {
		printf("FAIL: %s\n", err.c_str());
		return 1;
	}
	st = u.Poll();
	std::string aerr;
	if (ApplyStagedAppUpdateAndRelaunch(exeDir, st.stageDir, st.latestAppVer, false, &aerr,
	                                    wantTrans) != 0) {
		printf("FAIL: %s\n", aerr.c_str());
		return 1;
	}
	printf("updated to v%s - restart PobTools to finish\n", st.latestAppVer.c_str());
	return 0;
}

int RunTranslationDataList(const std::wstring& dir, const std::wstring& outFile)
{
	attach_parent_console();

	std::wstring root = dir;
	if (!root.empty() && root.back() != L'\\') root += L'\\';
	if (!dir_exists(root)) {
		printf("FAIL: not a directory: %s\n", narrow(root).c_str());
		return 1;
	}

	std::vector<std::wstring> all;
	list_files_rec(root, L"", &all);

	std::vector<std::wstring> hits;
	for (const std::wstring& rel : all)
		if (IsDataPackRel(rel)) hits.push_back(rel);
	// Deterministic order: packaging diffs this output against the zip entries,
	// and FindFirstFileW's order is not something to build an assertion on.
	std::sort(hits.begin(), hits.end());

	std::string text;
	for (const std::wstring& rel : hits) text += narrow(rel) + "\n";

	fwrite(text.data(), 1, text.size(), stdout);
	if (!outFile.empty() && !write_file_bytes(outFile, text.data(), text.size())) {
		printf("FAIL: cannot write %s\n", narrow(outFile).c_str());
		return 1;
	}
	// 一個檔都沒有 = 規則沒接上或指錯目錄。舊打包腳本的 glob 打錯字會靜默產出
	// 空 zip 並一路成功,那個洞在這裡就堵掉。
	if (hits.empty()) {
		printf("FAIL: no translation data under %s\n", narrow(root).c_str());
		return 1;
	}
	return 0;
}

int RunUpdateSourceCli(const std::wstring& outFile)
{
	attach_parent_console();
	// 只輸出 repo,不輸出別的 —— 打包腳本要拿它做逐字比對,多一個字都是負擔。
	const std::string text = POBTOOLS_UPDATE_REPO;
	printf("%s\n", text.c_str());
	// ⚠ pob-zh.exe 是 GUI 子系統。AttachConsole 之後 printf 是寫到**父行程的
	// 主控台**,不是寫到呼叫端重導的管線 —— PowerShell 收得到空字串然後很有信心
	// 地比對成功/失敗。所以判準走檔案,與 --translation-data-list 同一個理由。
	if (!outFile.empty() && !write_file_bytes(outFile, text.data(), text.size())) {
		printf("FAIL: cannot write %s\n", narrow(outFile).c_str());
		return 1;
	}
	return 0;
}

// Hidden helper for the one-time redirect verification: downloads the newest
// data pack (github.com -> objects.githubusercontent.com 302) and reports
// whether the sha256 digest matched. Applies nothing.
int RunAppFetchTest(const std::wstring& exeDir)
{
	attach_parent_console();
	AppUpdater u;
	u.exeDir_ = exeDir;
	u.loadState();
	std::string err;
	if (!u.doCheck(&err)) {
		printf("FAIL check: %s\n", err.c_str());
		return 1;
	}
	if (!u.latest_.hasData) {
		printf("FAIL: no data-<n> release with a %s* asset\n", kDataAssetPrefix);
		return 1;
	}
	std::string wantSha;
	unsigned long long wantSize = 0;
	if (!u.resolveSignedAsset(u.latest_.dataManifest, u.latest_.dataName, u.latest_.dataSha,
	                          &wantSha, &wantSize, &err)) {
		printf("FAIL manifest: %s\n", err.c_str());
		return 1;
	}
	std::vector<unsigned char> buf;
	if (!u.downloadAsset(u.latest_.dataUrl, wantSha, wantSize, &buf, &err, false)) {
		printf("FAIL fetch: %s\n", err.c_str());
		return 1;
	}
	printf("OK: fetched %zu bytes, signature + sha256 verified (redirect followed)\n", buf.size());
	return 0;
}

// ---- self test ------------------------------------------------------------------

// Builds a one-entry zip whose stored name is patched to arbitrary bytes
// (miniz's writer would reject hostile names, which is exactly what we want
// to smuggle past the extractor under test).
static std::vector<unsigned char> make_zip_single(const std::string& entryName,
                                                  const std::string& content)
{
	std::string placeholder(entryName.size(), 'q');
	mz_zip_archive zw{};
	std::vector<unsigned char> out;
	if (!mz_zip_writer_init_heap(&zw, 0, 0)) return out;
	if (mz_zip_writer_add_mem(&zw, placeholder.c_str(), content.data(), content.size(),
	                          MZ_NO_COMPRESSION)) {
		void* p = nullptr;
		size_t n = 0;
		if (mz_zip_writer_finalize_heap_archive(&zw, &p, &n)) {
			out.assign((unsigned char*)p, (unsigned char*)p + n);
			mz_free(p);
		}
	}
	mz_zip_writer_end(&zw);
	// patch every occurrence (local header + central directory)
	if (!out.empty() && !placeholder.empty()) {
		for (size_t i = 0; i + placeholder.size() <= out.size(); i++) {
			if (memcmp(out.data() + i, placeholder.data(), placeholder.size()) == 0)
				memcpy(out.data() + i, entryName.data(), entryName.size());
		}
	}
	return out;
}

int RunAppUpdateSelfTest(const std::wstring& exeDir)
{
	attach_parent_console();

	std::string report;
	int fails = 0;
	auto check = [&](bool ok, const char* name) {
		report += ok ? "PASS " : "FAIL ";
		report += name;
		report += "\r\n";
		printf("%s %s\n", ok ? "PASS" : "FAIL", name);
		if (!ok) fails++;
	};

	std::wstring root = exeDir + L"PobTools\\selftest_appupd";
	remove_dir_rec(root);
	SHCreateDirectoryExW(nullptr, root.c_str(), nullptr);

	// T1: extraction normalizes backslash entry names (Compress-Archive zips)
	{
		std::vector<unsigned char> z = make_zip_single("Data\\a\\b.json", "x");
		std::wstring dest = root + L"\\t1\\";
		std::string err, got;
		int files = 0;
		bool ok = !z.empty() && ExtractZipToDir(z.data(), z.size(), dest, &err, &files) &&
		          files == 1 && read_file_utf8(dest + L"Data\\a\\b.json", got) && got == "x";
		check(ok, "T1 zip extract normalizes backslash entries");
	}

	// T2: zip-slip attempts must all be rejected
	{
		const char* bad[] = { "../evil.txt", "/abs.txt", "C:\\abs.txt", "a/../../evil.txt" };
		bool allRejected = true;
		for (const char* name : bad) {
			std::vector<unsigned char> z = make_zip_single(name, "x");
			std::string err;
			if (z.empty() || ExtractZipToDir(z.data(), z.size(), root + L"\\t2\\", &err))
				allRejected = false;
		}
		check(allRejected, "T2 zip-slip entry names rejected");
	}

	// T3: SHA-256 known vector
	{
		std::string hex;
		bool ok = Sha256Hex("abc", 3, &hex) &&
		          hex == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
		check(ok, "T3 sha256 test vector");
	}

	// T4: the two-line update plan.
	//
	// ⚠ This test used to assert the OPPOSITE rule -- "patch bump = silent
	// data-only release". That rule died with the split (a patch bump now means a
	// program pack that renames pob-zh.exe and restarts the process), and a test
	// left asserting it would have gone on giving a green light to the wrong
	// behaviour. The cases that matter most are the last two: both lines updating
	// at once, which the old if/else-if silently collapsed into one.
	{
		auto v = [](int a, int b, int c) { return AppVerKey{ a, b, c, 0 }; };
		const auto v0190 = v(0, 19, 0);
		UpdatePlan p;
		bool ok = true;
		std::string bad;
		auto want = [&](const char* what, const UpdatePlan& got, bool app, bool applyD, bool offerD) {
			if (got.promptApp == app && got.applyDataNow == applyD && got.offerData == offerD) return;
			ok = false;
			bad += std::string(" ") + what;
		};

		// --- App 線 -------------------------------------------------------
		// every bump prompts now, patch included
		want("patch-prompts", PlanUpdates(true, v(0, 19, 1), v0190, false, -1, -1, true),
		     true, false, false);
		want("minor-prompts", PlanUpdates(true, v(0, 20, 0), v0190, false, -1, -1, true),
		     true, false, false);
		want("major-prompts", PlanUpdates(true, v(1, 0, 0), v0190, false, -1, -1, true),
		     true, false, false);
		want("equal-quiet", PlanUpdates(true, v0190, v0190, false, -1, -1, true),
		     false, false, false);
		want("never-downgrade", PlanUpdates(true, v(0, 18, 0), v0190, false, -1, -1, true),
		     false, false, false);
		// a release without the update asset must not offer an update it cannot do
		want("no-asset-no-prompt", PlanUpdates(false, v(0, 20, 0), v0190, false, -1, -1, true),
		     false, false, false);

		// --- Data 線 ------------------------------------------------------
		want("data-newer-auto", PlanUpdates(true, v0190, v0190, true, 3, 2, true),
		     false, true, false);
		want("data-newer-manual", PlanUpdates(true, v0190, v0190, true, 3, 2, false),
		     false, false, true);
		want("data-same", PlanUpdates(true, v0190, v0190, true, 3, 3, true),
		     false, false, false);
		// 遠端比本機舊(有人把 data-2 重發成 latest)絕不倒退
		want("data-older", PlanUpdates(true, v0190, v0190, true, 2, 3, true),
		     false, false, false);
		// 全新安裝/v0.18.0 升上來:沒有戳記 = -1,拿一次就好
		want("data-unstamped", PlanUpdates(true, v0190, v0190, true, 1, -1, true),
		     false, true, false);
		want("data-no-asset", PlanUpdates(true, v0190, v0190, false, -1, -1, true),
		     false, false, false);

		// --- 兩線同時 ------------------------------------------------------
		// 這才是 doCheck 的 if/else-if 會吃掉東西的那一格
		want("both-auto", PlanUpdates(true, v(0, 20, 0), v0190, true, 4, 3, true),
		     true, true, false);
		want("both-manual", PlanUpdates(true, v(0, 20, 0), v0190, true, 4, 3, false),
		     true, false, true);
		check(ok, ("T4 two-line update plan" + (ok ? std::string() : (" -- wrong:" + bad))).c_str());
	}

	// T4b: pressing our own update button. This is the ONE place an app release
	// is applied without a click, so the interesting half of the table is every
	// way it must refuse: a POB holding engine\*.dll, a session where the user is
	// already doing something, a phase where the same download is already in
	// flight, and the second attempt after a failed apply.
	{
		bool ok = true;
		std::string bad;
		auto base = [] {
			AutoApplyInputs in;
			in.settingOn = true;
			in.phase = AppUpdatePhase::AppAvailable;
			return in;
		};
		auto want = [&](const char* what, const AutoApplyInputs& in, bool expect) {
			if (ShouldAutoApplyApp(in) == expect) return;
			ok = false;
			bad += std::string(" ") + what;
		};

		want("the one moment it fires", base(), true);

		{ AutoApplyInputs in = base(); in.settingOn = false;        want("setting-off", in, false); }
		{ AutoApplyInputs in = base(); in.pobBusy = true;           want("pob-running", in, false); }
		{ AutoApplyInputs in = base(); in.anythingLaunched = true;  want("already-working", in, false); }
		{ AutoApplyInputs in = base(); in.alreadyTried = true;      want("one-shot-latch", in, false); }
		// 重試鈕:上次檢查沒提供版本、或回正式版的提示在 beta 重新打開後還留著 → 重新檢查
		if (!MustRecheckBeforeApply(false, false, false)) { ok = false; bad += " T24f 未提供就重試要重新檢查"; }
		if (!MustRecheckBeforeApply(true, true, true))   { ok = false; bad += " T24g beta 打開後舊的回正式版提示失效"; }
		if (MustRecheckBeforeApply(true, false, true))   { ok = false; bad += " T24h 升級提示照常套用"; }
		if (MustRecheckBeforeApply(true, true, false))   { ok = false; bad += " T24i 回正式版提示照常套用"; }
		{ AutoApplyInputs in = base(); in.isBack = true;            want("T24e 降版永不自動套用", in, false); }

		// Every phase that is not "waiting for a click". Firing in any of these
		// would start a second download of the update already being fetched.
		const AppUpdatePhase others[] = {
			AppUpdatePhase::Idle,          AppUpdatePhase::Checking,
			AppUpdatePhase::UpToDate,      AppUpdatePhase::TransUpdating,
			AppUpdatePhase::TransDone,     AppUpdatePhase::TransAvailable,
			AppUpdatePhase::AppDownloading, AppUpdatePhase::AppStaging,
			AppUpdatePhase::AppReadyToApply, AppUpdatePhase::Error,
		};
		for (AppUpdatePhase ph : others) {
			AutoApplyInputs in = base();
			in.phase = ph;
			want("non-available-phase", in, false);
		}
		check(ok, ("T4b auto-apply gate" + (ok ? std::string() : (" -- wrong:" + bad))).c_str());
	}

	// T5: state record round-trip + corrupt file reads as defaults
	{
		std::wstring stRoot = root + L"\\t5\\";
		SHCreateDirectoryExW(nullptr, stRoot.c_str(), nullptr);
		AppUpdater a;
		a.exeDir_ = stRoot;
		a.appliedTrans_ = "1.2.3";
		a.appliedApp_ = "1.2.0";
		a.latestSeen_ = "1.2.3";
		a.lastCheckUtc_ = 42;
		a.saveState();
		AppUpdater b;
		b.exeDir_ = stRoot;
		b.loadState();
		bool ok = b.appliedTrans_ == "1.2.3" && b.appliedApp_ == "1.2.0" &&
		          b.latestSeen_ == "1.2.3" && b.lastCheckUtc_ == 42;
		write_file_bytes(stRoot + L"PobTools\\update_state.json", "{corrupt", 8);
		b.loadState();
		ok = ok && b.appliedTrans_.empty() && b.lastCheckUtc_ == 0;
		check(ok, "T5 update_state.json round-trip and corrupt fallback");

		// T47: 程式更新是**舊程序**套用的,舊程式碼不會替新版清掉檢查時間;所以由
		// 新程式自己判斷:狀態檔不是這一版寫的,就當作沒檢查過。
		const std::string old181 = "{\"lastCheckUtc\":42,\"latestSeen\":\"1.8.2\",\"appliedApp\":\"1.8.2\"}";
		write_file_bytes(stRoot + L"PobTools\\update_state.json", old181.data(), old181.size());
		b.loadState();
		bool foreignReset = b.lastCheckUtc_ == 0 && b.appliedApp_ == "1.8.2";
		const std::string otherVer = "{\"lastCheckUtc\":42,\"stateApp\":\"0.0.1\"}";
		write_file_bytes(stRoot + L"PobTools\\update_state.json", otherVer.data(), otherVer.size());
		b.loadState();
		foreignReset = foreignReset && b.lastCheckUtc_ == 0;
		a.saveState();
		b.loadState();
		const bool ownKept = b.lastCheckUtc_ == 42;
		check(foreignReset && ownKept,
		      "T47 別版(或舊版)寫的狀態檔不沿用檢查時間,同版寫的照舊節流");
	}

	// helpers for T6/T7: fake install root + staged replacement
	auto writeBig = [&](const std::wstring& p, const char* tagStr) {
		std::string big(1200 * 1024, 'B');
		memcpy(&big[0], tagStr, strlen(tagStr));
		ensure_parent_dir(p);
		return write_file_bytes(p, big.data(), big.size());
	};
	auto writeSmall = [&](const std::wstring& p, const char* s) {
		ensure_parent_dir(p);
		return write_file_bytes(p, s, strlen(s));
	};
	auto readPrefix = [&](const std::wstring& p) {
		std::string c;
		if (!read_file_utf8(p, c)) return std::string();
		return c.substr(0, 3);
	};
	auto setupInstall = [&](const std::wstring& inst, const std::wstring& stage) {
		bool ok = writeBig(inst + L"pob-zh.exe", "OLD");
		ok = ok && writeSmall(inst + L"engine\\SimpleGraphic.dll", "OLD");
		ok = ok && writeSmall(inst + L"engine\\glfw3.dll", "OLD");
		ok = ok && writeSmall(inst + L"engine\\libGLESv2.dll", "OLD");
		ok = ok && writeSmall(inst + L"Data\\dict.json", "OLD");
		ok = ok && writeBig(stage + L"pob-zh.exe", "NEW");
		ok = ok && writeSmall(stage + L"engine\\SimpleGraphic.dll", "NEW");
		ok = ok && writeSmall(stage + L"engine\\glfw3.dll", "NEW");
		ok = ok && writeSmall(stage + L"engine\\libGLESv2.dll", "NEW");
		ok = ok && writeSmall(stage + L"Data\\dict.json", "NEW");
		return ok;
	};

	// T6: full swap succeeds; install carries NEW, backups carry OLD
	{
		std::wstring inst = root + L"\\t6\\inst\\";
		std::wstring stage = root + L"\\t6\\stage\\";
		std::string aerr;
		bool ok = setupInstall(inst, stage) &&
		          ApplyStagedAppUpdateAndRelaunch(inst, stage, "9.9.9", false, &aerr) == 0;
		ok = ok && readPrefix(inst + L"pob-zh.exe") == "NEW" &&
		     readPrefix(inst + L"engine\\SimpleGraphic.dll") == "NEW" &&
		     readPrefix(inst + L"Data\\dict.json") == "NEW" &&
		     readPrefix(inst + L"pob-zh.exe.old") == "OLD";
		std::string stateRaw;
		ok = ok && read_file_utf8(inst + L"PobTools\\update_state.json", stateRaw) &&
		     stateRaw.find("9.9.9") != std::string::npos;
		check(ok, "T6 staged swap applies and backs up boot files");
	}

	// T7: a mid-swap failure (locked staged DLL) rolls the boot set back
	{
		std::wstring inst = root + L"\\t7\\inst\\";
		std::wstring stage = root + L"\\t7\\stage\\";
		bool ok = setupInstall(inst, stage);
		// exclusive handle: MoveFileExW on the staged source fails (sharing violation)
		HANDLE lock = CreateFileW((stage + L"engine\\libGLESv2.dll").c_str(), GENERIC_READ, 0,
		                          nullptr, OPEN_EXISTING, 0, nullptr);
		std::string aerr;
		ok = ok && lock != INVALID_HANDLE_VALUE &&
		     ApplyStagedAppUpdateAndRelaunch(inst, stage, "9.9.9", false, &aerr) != 0;
		if (lock != INVALID_HANDLE_VALUE) CloseHandle(lock);
		ok = ok && readPrefix(inst + L"pob-zh.exe") == "OLD" &&
		     readPrefix(inst + L"engine\\SimpleGraphic.dll") == "OLD" &&
		     readPrefix(inst + L"engine\\glfw3.dll") == "OLD" &&
		     readPrefix(inst + L"engine\\libGLESv2.dll") == "OLD";
		check(ok, "T7 mid-swap failure rolls boot files back");
	}

	// T27: the previous update's pob-zh.exe.old is still held -- a window left
	// open across that update runs from it -- so it can be neither deleted nor
	// replaced. The update backs up under the next free name instead of failing
	// (field report 2026-09-28: 「備份失敗: pob-zh.exe（已還原舊版）」).
	{
		std::wstring inst = root + L"\\t27\\inst\\";
		std::wstring stage = root + L"\\t27\\stage\\";
		bool ok = setupInstall(inst, stage) && writeBig(inst + L"pob-zh.exe.old", "PRV");
		// a running image is held without FILE_SHARE_DELETE: no delete, no replace
		HANDLE held = CreateFileW((inst + L"pob-zh.exe.old").c_str(), GENERIC_READ, FILE_SHARE_READ,
		                          nullptr, OPEN_EXISTING, 0, nullptr);
		std::string aerr;
		const bool applied = ok && held != INVALID_HANDLE_VALUE &&
		                     ApplyStagedAppUpdateAndRelaunch(inst, stage, "9.9.9", false, &aerr) == 0;
		if (held != INVALID_HANDLE_VALUE) CloseHandle(held);
		ok = ok && applied && readPrefix(inst + L"pob-zh.exe") == "NEW" &&
		     readPrefix(inst + L"pob-zh.exe.old") == "PRV" && readPrefix(inst + L"pob-zh.exe.old2") == "OLD" &&
		     readPrefix(inst + L"engine\\SimpleGraphic.dll") == "NEW";
		// ...and the next start clears both
		CleanupAppUpdateLeftovers(inst);
		ok = ok && !file_exists(inst + L"pob-zh.exe.old") && !file_exists(inst + L"pob-zh.exe.old2");
		check(ok, ("T27 a held pob-zh.exe.old does not fail the update (backs up as .old2), cleanup removes both" +
		           (aerr.empty() ? std::string() : " (" + aerr + ")")).c_str());
	}

	// T25: a root-level DLL the running launcher has loaded is replaced by
	// renaming, not overwriting (field report on 1.7.3: 「內容檔替換失敗:
	// glfw3.dll」). A real DLL image is mapped to hold it the way the loader does.
	{
		std::wstring inst = root + L"\\t25\\inst\\";
		std::wstring stage = root + L"\\t25\\stage\\";
		bool ok = setupInstall(inst, stage);
		wchar_t sys[MAX_PATH];
		GetSystemDirectoryW(sys, MAX_PATH);
		ok = ok && CopyFileW((std::wstring(sys) + L"\\version.dll").c_str(), (inst + L"glfw3.dll").c_str(), FALSE);
		ok = ok && writeSmall(stage + L"glfw3.dll", "NEW");
		HMODULE held = ok ? LoadLibraryExW((inst + L"glfw3.dll").c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES) : nullptr;
		std::string aerr;
		const bool applied = held && ApplyStagedAppUpdateAndRelaunch(inst, stage, "9.9.9", false, &aerr) == 0;
		if (held) FreeLibrary(held);
		ok = ok && held && applied && readPrefix(inst + L"glfw3.dll") == "NEW" && file_exists(inst + L"glfw3.dll.old");
		check(ok, ("T25 a loaded root-level DLL is swapped by rename, not overwritten" +
		           (aerr.empty() ? std::string() : " (" + aerr + ")")).c_str());
	}

	// T26: stray root copies of engine\ DLLs are removed at start; a root DLL with
	// no engine\ twin, and every DLL of a legacy flat install, are left alone.
	{
		std::wstring inst = root + L"\\t26\\inst\\";
		std::wstring flat = root + L"\\t26\\flat\\";
		bool ok = writeSmall(inst + L"engine\\SimpleGraphic.dll", "E") && writeSmall(inst + L"engine\\fmt.dll", "E") &&
		          writeSmall(inst + L"fmt.dll", "R") && writeSmall(inst + L"SimpleGraphic.dll", "R") &&
		          writeSmall(inst + L"userplugin.dll", "U") &&
		          writeSmall(flat + L"SimpleGraphic.dll", "F") && writeSmall(flat + L"fmt.dll", "F");
		const int n = ok ? RemoveStrayRootDlls(inst) : -1;
		const int nFlat = ok ? RemoveStrayRootDlls(flat) : -1;
		ok = ok && n == 2 && !file_exists(inst + L"fmt.dll") && !file_exists(inst + L"SimpleGraphic.dll") &&
		     file_exists(inst + L"userplugin.dll") && file_exists(inst + L"engine\\fmt.dll") &&
		     nFlat == 0 && file_exists(flat + L"fmt.dll");
		check(ok, "T26 stray root copies of engine DLLs are removed; foreign DLLs and flat installs are not");
	}

	// T8: what counts as translation data -- now the line between the two release
	// zips, so BOTH directions are damaging. A file wrongly called translation
	// data disappears from the app pack (nobody who only takes program updates
	// ever gets it again); a file wrongly called app data is packed into the app
	// zip and every program update overwrites the translator's copy.
	{
		struct Case { const wchar_t* rel; bool want; };
		const Case cases[] = {
			// the dictionaries, including the launcher's own labels
			{ L"Data\\poe1\\zh-rTW\\ui.json",                  true  },
			{ L"Data\\poe2\\zh-rTW\\meta.json",                true  },
			{ L"Data\\launcher\\zh-rTW\\launcher.json",        true  },
			{ L"data\\POE1\\zh-rTW\\Stats.JSON",               true  }, // case-insensitive
			{ L"Data/poe1/zh-rTW/items.json",                  true  }, // forward slashes
			// a locale nobody has shipped yet: the rule is "one more directory
			// level", never a list of known locales, so ko is covered for free.
			// Hardcoding zh-rTW anywhere is how a new language silently fails to
			// be packaged at all.
			{ L"Data\\poe1\\ko\\ui.json",                      true  },
			{ L"Data\\launcher\\ko\\launcher.json",            true  },
			{ L"Data\\filter_items_zh.json",                   true  },
			{ L"Data\\item_meta.json",                         true  },
			{ L"Data\\item_classes_zh.json",                   true  },
			{ L"Data\\translations_version.json",              true  }, // the stamp rides with them
			// near misses that must stay in the app pack
			{ L"Data\\poe1x\\zh-rTW\\ui.json",                 false }, // prefix trap
			{ L"Data\\poe1\\zh-rTW\\notes.txt",                false }, // not a dictionary
			{ L"Data\\poe1\\ui.json",                          false }, // missing locale level
			{ L"Data\\poe1\\zh-rTW\\sub\\ui.json",             false }, // one level too deep
			// ⚠ atlas_tree_zh.json moved OUT of the translation set in v0.19.0: a
			// season folder needs all three of its files at once, so splitting it
			// across the two zips makes a new league invisible to anyone who only
			// took the app pack. This case is the one guarding that decision.
			{ L"Data\\atlas_versions\\3.29\\atlas_tree_zh.json",   false },
			{ L"Data\\atlas_versions\\3.29\\atlas_tree_poe1.json", false },
			{ L"Data\\atlas_index.json",                       false },
			{ L"Fonts\\NotoSansTC-Regular.ttf",                false },
			{ L"pob-zh.exe",                                   false },
			{ L"engine\\SimpleGraphic.dll",                    false },
			{ L"Datafile.json",                                false }, // "Data" without a separator
		};
		bool ok = true;
		std::string bad;
		for (const Case& c : cases) {
			if (IsTranslationDataRel(c.rel) == c.want) continue;
			ok = false;
			bad += " " + narrow(c.rel);
		}
		check(ok, ("T8 IsTranslationDataRel classifies the pack contents" +
		           (ok ? std::string() : (" -- wrong:" + bad))).c_str());
		// The bridge rides the data line but is not translation data: the
		// app-line apply keeps it, the data-line list and apply carry it.
		check(!IsTranslationDataRel(L"Data\\bridge\\bridge.lua") && IsDataPackRel(L"Data\\bridge\\bridge.lua") &&
		          IsDataPackRel(L"data/bridge/Bridge.LUA") && IsDataPackRel(L"Data\\poe1\\zh-rTW\\ui.json") &&
		          !IsDataPackRel(L"Data\\bridge\\bridge.dll") && !IsDataPackRel(L"Data\\bridge\\sub\\a.lua") &&
		          !IsDataPackRel(L"Data\\poe1\\zh-rTW\\a.lua") && !IsDataPackRel(L"Data\\evil.lua") &&
		          !IsDataPackRel(L"lua\\sha2.lua") && !IsDataPackRel(L"Data\\bridge\\.lua"),
		      "T8b IsDataPackRel = translation data + Data\\bridge\\*.lua, nothing else");
	}

	// T9: with translation updates off, an app update still swaps the exe and
	// engine but leaves the dictionaries exactly as they were. This is the whole
	// point of the split, so it is asserted on real files, not on a flag.
	{
		std::wstring inst = root + L"\\t9\\inst\\";
		std::wstring stage = root + L"\\t9\\stage\\";
		bool ok = setupInstall(inst, stage);
		// dict.json sits directly under Data\ and is NOT translation data; add one
		// that is, plus a non-dictionary Data file that must still be updated.
		ok = ok && writeSmall(inst + L"Data\\poe1\\zh-rTW\\ui.json", "OLD");
		ok = ok && writeSmall(stage + L"Data\\poe1\\zh-rTW\\ui.json", "NEW");
		ok = ok && writeSmall(inst + L"Data\\atlas_index.json", "OLD");
		ok = ok && writeSmall(stage + L"Data\\atlas_index.json", "NEW");
		std::string aerr;
		ok = ok && ApplyStagedAppUpdateAndRelaunch(inst, stage, "9.9.9", false, &aerr,
		                                           /*includeTranslations=*/false) == 0;
		ok = ok && readPrefix(inst + L"pob-zh.exe") == "NEW" &&
		     readPrefix(inst + L"engine\\SimpleGraphic.dll") == "NEW" &&
		     readPrefix(inst + L"Data\\atlas_index.json") == "NEW" &&
		     readPrefix(inst + L"Data\\poe1\\zh-rTW\\ui.json") == "OLD";
		// The app swap must not touch the data version at all -- in either
		// direction. It used to write appliedTranslations = <app tag>, which after
		// the split is a value from the wrong numbering scheme entirely.
		std::string stateRaw;
		ok = ok && read_file_utf8(inst + L"PobTools\\update_state.json", stateRaw) &&
		     stateRaw.find("appliedTranslations") == std::string::npos;
		check(ok, "T9 app update with translations off keeps the dictionaries");
	}

	// T10: the same run with the setting ON must replace them -- otherwise T9
	// would pass even if the dictionaries were never updatable at all.
	{
		std::wstring inst = root + L"\\t10\\inst\\";
		std::wstring stage = root + L"\\t10\\stage\\";
		bool ok = setupInstall(inst, stage);
		ok = ok && writeSmall(inst + L"Data\\poe1\\zh-rTW\\ui.json", "OLD");
		ok = ok && writeSmall(stage + L"Data\\poe1\\zh-rTW\\ui.json", "NEW");
		std::string aerr;
		ok = ok && ApplyStagedAppUpdateAndRelaunch(inst, stage, "9.9.9", false, &aerr,
		                                           /*includeTranslations=*/true) == 0;
		ok = ok && readPrefix(inst + L"Data\\poe1\\zh-rTW\\ui.json") == "NEW";
		// Even here -- dictionaries genuinely replaced -- the app tag must not be
		// recorded as a data version. The stamp file is the only truth.
		std::string stateRaw;
		ok = ok && read_file_utf8(inst + L"PobTools\\update_state.json", stateRaw) &&
		     stateRaw.find("appliedTranslations") == std::string::npos;
		check(ok, "T10 app update with translations on replaces the dictionaries");
	}

	// T11: the data version stamp. The whole Data 線 rests on this one number, and
	// every way of failing to read it has to land on "unstamped" (-1) rather than
	// on "current" -- guessing current strands an install on stale dictionaries
	// with nothing to show for it.
	{
		std::wstring inst = root + L"\\t11\\inst\\";
		SHCreateDirectoryExW(nullptr, (inst + L"Data").c_str(), nullptr);
		bool ok = true;
		std::string bad;
		auto seqOf = [](const char* tag) {
			long long n = -1;
			return ParseDataTagSeq(tag, &n) ? n : -1;
		};
		// tag parsing: an app tag must never be mistaken for a data tag
		if (seqOf("data-3") != 3) { ok = false; bad += " data-3"; }
		if (seqOf("data-0") != 0) { ok = false; bad += " data-0"; }
		if (seqOf("data-12") != 12) { ok = false; bad += " data-12"; }
		if (seqOf("v0.19.0") != -1) { ok = false; bad += " v0.19.0"; }
		if (seqOf("data-") != -1) { ok = false; bad += " data-"; }
		if (seqOf("data-1a") != -1) { ok = false; bad += " data-1a"; }
		if (seqOf("Data-1") != -1) { ok = false; bad += " Data-1"; }
		// missing file
		if (!ReadLocalDataVersion(inst).empty()) { ok = false; bad += " missing"; }
		// present
		writeSmall(inst + kDataStampRel, "{\"dataVersion\":\"data-7\"}");
		if (ReadLocalDataVersion(inst) != "data-7") { ok = false; bad += " present"; }
		// corrupt reads as unstamped, not as current
		writeSmall(inst + kDataStampRel, "{not json");
		if (!ReadLocalDataVersion(inst).empty()) { ok = false; bad += " corrupt"; }
		check(ok, ("T11 data version stamp round-trip" +
		           (ok ? std::string() : (" -- wrong:" + bad))).c_str());
	}

	// T12: --translation-data-list is the contract packaging splits the zips on,
	// so it is exercised against a tree rather than trusted. Asserting the exact
	// text (not just a count) is deliberate: packaging compares this output to the
	// zip entry names, so separator and ordering are part of the contract.
	{
		std::wstring src = root + L"\\t12\\dist\\";
		bool ok = writeSmall(src + L"Data\\poe1\\zh-rTW\\ui.json", "x");
		ok = ok && writeSmall(src + L"Data\\poe1\\ko\\ui.json", "x");
		ok = ok && writeSmall(src + L"Data\\launcher\\zh-rTW\\launcher.json", "x");
		ok = ok && writeSmall(src + L"Data\\translations_version.json", "x");
		ok = ok && writeSmall(src + L"Data\\item_meta.json", "x");
		// must NOT be listed
		ok = ok && writeSmall(src + L"Data\\atlas_versions\\3.29.0\\atlas_tree_zh.json", "x");
		ok = ok && writeSmall(src + L"Data\\atlas_index.json", "x");
		ok = ok && writeSmall(src + L"Data\\poe1\\zh-rTW\\glossary.md", "x");
		ok = ok && writeBig(src + L"pob-zh.exe", "x");

		std::wstring outFile = root + L"\\t12\\list.txt";
		ok = ok && RunTranslationDataList(src, outFile) == 0;
		std::string got;
		ok = ok && read_file_utf8(outFile, got);
		const std::string wantText =
			"Data\\item_meta.json\n"
			"Data\\launcher\\zh-rTW\\launcher.json\n"
			"Data\\poe1\\ko\\ui.json\n"
			"Data\\poe1\\zh-rTW\\ui.json\n"
			"Data\\translations_version.json\n";
		ok = ok && got == wantText;
		// an empty result is a packaging bug, not a valid answer
		std::wstring empty = root + L"\\t12\\empty\\";
		SHCreateDirectoryExW(nullptr, empty.c_str(), nullptr);
		ok = ok && RunTranslationDataList(empty, L"") != 0;
		ok = ok && RunTranslationDataList(root + L"\\t12\\nope\\", L"") != 0;
		check(ok, ("T12 --translation-data-list walks the tree through the same rule" +
		           (ok ? std::string() : (" -- got:\n" + got))).c_str());
	}

	// T13: every character the updater can put on screen must be in the glyph
	// seed. This is the half that was missing for a whole release.
	//
	// --font-coverage-selftest已經在吃 kAppUpdateGlyphSeed,而且一直是綠的 -- but it
	// asks "can the fonts draw what is IN the seed", never "is what the updater
	// SAYS in the seed". So a phrase that was never seeded (「請先關閉所有 POB
	// 視窗」 shipped that way in v0.18.0) is invisible to it by construction: the
	// characters it would have complained about were never handed to it.
	//
	// This test closes the loop from the other end -- it drives the real message
	// formatters with fake data and checks the produced text, so the failure it
	// catches is "someone wrote a message with a character nobody seeded".
	{
		// UTF-8 -> codepoints. Not a validating decoder: this only has to answer
		// "which characters appear", and the input is our own literals.
		auto codepoints = [](const std::string& s, std::vector<unsigned>* out) {
			for (size_t i = 0; i < s.size();) {
				const unsigned char c = (unsigned char)s[i];
				unsigned cp = c;
				int extra = 0;
				if (c >= 0xF0) { cp = c & 0x07u; extra = 3; }
				else if (c >= 0xE0) { cp = c & 0x0Fu; extra = 2; }
				else if (c >= 0xC0) { cp = c & 0x1Fu; extra = 1; }
				i++;
				for (int k = 0; k < extra && i < s.size(); k++, i++)
					cp = (cp << 6) | ((unsigned char)s[i] & 0x3Fu);
				out->push_back(cp);
			}
		};
		std::vector<unsigned> seedCps;
		codepoints(kAppUpdateGlyphSeed, &seedCps);
		std::sort(seedCps.begin(), seedCps.end());

		auto firstMissing = [&](const std::string& msg, unsigned* missing) {
			std::vector<unsigned> cps;
			codepoints(msg, &cps);
			for (unsigned cp : cps) {
				if (cp < 0x80) continue; // ASCII: every font has it
				if (!std::binary_search(seedCps.begin(), seedCps.end(), cp)) {
					if (missing) *missing = cp;
					return true;
				}
			}
			return false;
		};
		auto hex = [](unsigned cp) {
			char buf[16];
			sprintf_s(buf, "U+%04X", cp);
			return std::string(buf);
		};

		int checked = 0;
		bool ok = true;
		std::string bad;
		auto expectCovered = [&](const std::string& msg) {
			checked++;
			unsigned miss = 0;
			if (firstMissing(msg, &miss)) {
				ok = false;
				bad += " " + hex(miss) + "(" + msg + ")";
			}
		};

		for (const char* frag : kUpdMsgFragments) expectCovered(frag);
		expectCovered(kExternalMsgSeed);
		expectCovered(GitHubToken::ErrorGlyphSeed);
		expectCovered(GitHubToken::ApiError(401, "", "", "", true));
		expectCovered(GitHubToken::ApiError(403, "0", "", "", true));
		expectCovered(GitHubToken::ApiError(403, "10", "", "", true));
		expectCovered(FriendlyCheckError("HTTP 403: /x/releases/download/v1/a.zip"));
		{
			const std::string limitedApi = GitHubToken::ApiError(429, "", "", "", true);
			check(FriendlyCheckError("HTTP 403: /x/releases/download/v1/a.zip") == PT_UPD_FRIENDLY_LIMIT &&
			      FriendlyCheckError("HTTP 429: /x") == PT_UPD_FRIENDLY_LIMIT &&
			      FriendlyCheckError(limitedApi) == limitedApi &&
			      FriendlyCheckError("HTTP 404: /x") == "HTTP 404: /x",
			      "T13b 非 API 主機的 403/429 給友善訊息,其他錯誤原樣保留");
		}
		// The composed messages, driven with stand-in版號/標籤 -- these are what a
		// user actually sees, and the only place a stray literal could hide.
		expectCovered(MsgUpToDate());
		expectCovered(MsgAppAvailable("9.9.9", false));
		expectCovered(MsgAppAvailable("9.9.9", true));
		expectCovered(MsgAppBack("9.9.9"));
		expectCovered(MsgAppDownloading("9.9.9"));
		expectCovered(MsgDataAvailable("data-42"));
		expectCovered(MsgDataDownloading("data-42"));
		expectCovered(MsgDataApplied("data-42"));

		// ⚠ Does this check have teeth? Everything above is seeded by
		// construction (the seed is generated from the same list), so all of it
		// would also pass if firstMissing() were broken and always returned false.
		// A character deliberately left out of the list must be detected.
		unsigned probeMiss = 0;
		const bool probeCaught = firstMissing(u8"Ω", &probeMiss) && probeMiss == 0x03A9;
		if (!probeCaught) { ok = false; bad += " probe-not-detected"; }
		if (checked == 0) { ok = false; bad += " nothing-checked"; }

		check(ok, ("T13 every updater message character is in the glyph seed (" +
		           std::to_string(checked) + " messages)" +
		           (ok ? std::string() : (" -- missing:" + bad))).c_str());
	}

	// ---- 發佈簽章 ---------------------------------------------------------
	//
	// 這一組分成兩半,兩半都必要:
	//   T14   驗證邏輯本身對不對 —— 用行程內現場產生的金鑰,不依賴任何 fixture。
	//   T15-17 PowerShell 簽的東西這支 exe 驗不驗得過 —— 用真金鑰簽出來的定值。
	// 只做前者,發版當天才會發現 .NET 與 BCrypt 對簽章格式的理解不同;只做後者,
	// 換金鑰就得重做 fixture,而且測不到「錯誤輸入被拒絕」的那些路徑。

	// T14: 現場產生金鑰 -> 簽 -> 驗。含三種必須被拒絕的突變。
	{
		const std::string payload = "the quick brown fox";
		std::string pub, sig;
		bool ok = SignWithEphemeralKeyForTest(payload.data(), payload.size(), &pub, &sig);
		std::string bad;
		if (!ok) bad += " generate-failed";
		if (ok && (pub.size() != 128 || sig.size() != 128)) {
			ok = false;
			bad += " wrong-hex-length";
		}
		if (ok && !VerifyDetachedSignature(payload.data(), payload.size(), sig, pub, nullptr)) {
			ok = false;
			bad += " good-signature-rejected";
		}
		// 突變 1:訊息改一個 byte
		if (ok) {
			std::string tampered = payload;
			tampered[0] = 'T';
			if (VerifyDetachedSignature(tampered.data(), tampered.size(), sig, pub, nullptr)) {
				ok = false;
				bad += " tampered-message-accepted";
			}
		}
		// 突變 2:簽章改一個十六進位字元
		if (ok) {
			std::string s2 = sig;
			s2[10] = (s2[10] == 'a') ? 'b' : 'a';
			if (VerifyDetachedSignature(payload.data(), payload.size(), s2, pub, nullptr)) {
				ok = false;
				bad += " tampered-signature-accepted";
			}
		}
		// 突變 3:換一把金鑰
		if (ok) {
			std::string pub2, sig2;
			if (!SignWithEphemeralKeyForTest(payload.data(), payload.size(), &pub2, &sig2)) {
				ok = false;
				bad += " second-key-failed";
			} else if (pub2 == pub) {
				ok = false;
				bad += " two-keys-identical";
			} else if (VerifyDetachedSignature(payload.data(), payload.size(), sig, pub2, nullptr)) {
				ok = false;
				bad += " wrong-key-accepted";
			}
		}
		// 形狀不對的輸入一律拒絕(截斷的簽章不得被當成比較短的合法簽章)
		if (ok) {
			const char* malformed[] = { "", "zz", "00", "xyz" };
			for (const char* m : malformed) {
				if (VerifyDetachedSignature(payload.data(), payload.size(), m, pub, nullptr)) {
					ok = false;
					bad += " malformed-accepted";
				}
			}
			if (VerifyDetachedSignature(payload.data(), payload.size(),
			                            sig.substr(0, 126), pub, nullptr)) {
				ok = false;
				bad += " truncated-accepted";
			}
		}
		check(ok, ("T14 ECDSA P-256 verify accepts good and rejects tampered" +
		           (ok ? std::string() : (" --" + bad))).c_str());
	}

	// T15-T17: 跨工具介面。下面這些簽章是 tools/signing_lib.ps1 用**真正的發佈
	// 私鑰**簽出來的定值,驗證用的是 update_pubkeys.h 裡編進這支 exe 的公鑰。
	//
	// ⚠ 這一組會在換發佈金鑰時失敗,那是刻意的:換了金鑰就必須重新產生
	// fixture(tools 底下有腳本),而失敗會逼人去做,不會安靜地放過。
	{
		// tools/signing_lib.ps1 對這串 ASCII 位元組簽章(不含結尾換行)
		static const char kFixturePayload[] = "PobTools update signature selftest fixture v1";
		const size_t kFixtureLen = sizeof(kFixturePayload) - 1;
		// primary(update_pubkeys.h 的 #0)
		static const char kSigPrimary[] =
			"d70ab09fc53d58cc6649db2083ab5cd7f9ef6b5bdda4399c3ebeceb68816686c"
			"6ccf8194923536acb519577ffa12fffaaff2fab53a63a56afa4e5238f5355b6a";
		// backup(#1)。⚠ 沒有這一條,備援金鑰是一段從未執行過的程式碼,
		// 而它唯一會被用到的時機正是「主金鑰已經出事」的那一天。
		static const char kSigBackup[] =
			"b72fead2c19f0661d050bec91923ae04298cf82c3fe4db616fca96bd5dff4f23"
			"75086a539139e2ddf9d744f6d4f4da6c1275e48c3c31bba2dff406ee86e2a0e6";
		// 一把不在 exe 裡的金鑰所簽的合法簽章
		static const char kSigStranger[] =
			"7628c845ef5301089ccc5739c11a4d84e4db5cc19ce6c27b3fa45dff3604838f"
			"98b56be633b92557cee55d278f94f1938125b9fd5d765367ea76e90f440118f5";

		int idx = -1;
		std::string e;
		bool okP = VerifyReleaseSignature(kFixturePayload, kFixtureLen, kSigPrimary, &idx, &e);
		check(okP && idx == 0,
		      ("T15 PowerShell-signed fixture verifies with compiled-in primary key" +
		       (okP ? (idx == 0 ? std::string() : " -- wrong key index " + std::to_string(idx))
		            : (" -- " + e))).c_str());

		int idxB = -1;
		std::string eB;
		bool okB = VerifyReleaseSignature(kFixturePayload, kFixtureLen, kSigBackup, &idxB, &eB);
		check(okB && idxB == 1,
		      ("T16 backup key in update_pubkeys.h actually works" +
		       (okB ? (idxB == 1 ? std::string() : " -- wrong key index " + std::to_string(idxB))
		            : (" -- " + eB))).c_str());

		// 兩種必須被拒絕的:陌生金鑰簽的、以及被改過的訊息。
		bool rejStranger = !VerifyReleaseSignature(kFixturePayload, kFixtureLen,
		                                           kSigStranger, nullptr, nullptr);
		std::string mutated(kFixturePayload, kFixtureLen);
		mutated[kFixtureLen - 1] = '2'; // "...fixture v1" -> "...fixture v2"
		bool rejMutated = !VerifyReleaseSignature(mutated.data(), mutated.size(),
		                                          kSigPrimary, nullptr, nullptr);
		// 帶結尾換行的簽章文字必須照樣通過(.sig 資產就是這個樣子)
		bool okTrailingNl = VerifyReleaseSignature(kFixturePayload, kFixtureLen,
		                                           std::string(kSigPrimary) + "\n",
		                                           nullptr, nullptr);
		std::string bad;
		if (!rejStranger) bad += " stranger-key-accepted";
		if (!rejMutated) bad += " mutated-payload-accepted";
		if (!okTrailingNl) bad += " trailing-newline-rejected";
		check(bad.empty(),
		      ("T17 unknown-key and mutated-payload signatures rejected; .sig trailing newline ok" +
		       (bad.empty() ? std::string() : (" --" + bad))).c_str());
	}

	// T18: 資產挑選。整個 manifest 機制建立在「`.json` 的比對不會吃到 `.json.sig`」
	// 這個假設上。它成立,但它成立這件事是靠讀者自己看出來的 —— 靠不住,釘住它。
	{
		auto asset = [](const char* name) {
			ordered_json a;
			a["name"] = name;
			a["browser_download_url"] = std::string("https://x/") + name;
			a["digest"] = "sha256:" + std::string(64, 'a');
			return a;
		};
		ordered_json rel;
		rel["assets"] = ordered_json::array({
			asset("PobTools-update-0.26.0.zip"),
			asset("PobTools-0.26.0.zip"),
			asset("SHA256SUMS-0.26.0.txt"),
			asset("PobTools-manifest-v0.26.0.json"),
			asset("PobTools-manifest-v0.26.0.json.sig"),
		});

		std::string mUrl, mSig;
		bool ok = pick_manifest_pair(rel, &mUrl, &mSig);
		std::string bad;
		if (!ok) bad += " pair-not-found";
		if (ok && mUrl != "https://x/PobTools-manifest-v0.26.0.json") bad += " json-picked-wrong";
		if (ok && mSig != "https://x/PobTools-manifest-v0.26.0.json.sig") bad += " sig-picked-wrong";

		// 主檔包的挑選不得被完整包(PobTools-0.26.0.zip)干擾,反之亦然。
		std::string url, sha, name, why;
		if (!pick_asset(rel, kAppAssetPrefix, &url, &sha, &name, &why) ||
		    name != "PobTools-update-0.26.0.zip")
			bad += " app-asset-picked-wrong";

		// 只有 .json 沒有 .sig 時必須整組視為不存在。
		ordered_json half;
		half["assets"] = ordered_json::array({ asset("PobTools-manifest-v0.26.0.json") });
		std::string u2, s2;
		if (pick_manifest_pair(half, &u2, &s2)) bad += " unsigned-manifest-accepted";
		if (!u2.empty() || !s2.empty()) bad += " outputs-not-cleared";

		check(bad.empty(), ("T18 manifest/asset selection distinguishes .json from .json.sig" +
		                    (bad.empty() ? std::string() : (" --" + bad))).c_str());
	}

	// T19: manifest 的接受/拒絕判斷,每一條分支都走一次。
	//
	// 這一條測的是「不該拒的有沒有被拒」——  T15-T17 只證明了簽章驗得動,證明不了
	// 一份**正確**的 manifest 會被接受。少了它,一個把 tag 比對寫反的 bug 會在
	// 所有離線測試全綠的情況下,讓每一位使用者的更新都失敗。
	//
	// 用臨時金鑰而不是真發佈金鑰:C++ 這端拿不到私鑰,而這些分支全都在驗簽**之後**,
	// 所以用哪一把金鑰不影響它們的正確性。
	{
		auto makeManifest = [](const char* tag, const char* assetName,
		                       const char* sha, unsigned long long size,
		                       int schema, bool duplicate) {
			ordered_json a;
			a["name"] = assetName;
			a["size"] = size;
			a["sha256"] = sha;
			ordered_json m;
			m["schema"] = schema;
			m["tag"] = tag;
			m["assets"] = ordered_json::array({ a });
			if (duplicate) m["assets"].push_back(a);
			const std::string s = m.dump();
			return std::vector<unsigned char>(s.begin(), s.end());
		};

		const std::string kSha(64, 'c');
		const char* kAsset = "PobTools-Data-9.zip";
		const unsigned long long kSize = 12345;

		std::string bad;
		int checked = 0;
		// 每個案例:自己簽自己的 body,所以除了「簽章壞掉」那一格之外,
		// 走到的一定是驗簽之後的判斷。
		auto run = [&](const char* what, const std::vector<unsigned char>& body,
		               const char* expectTag, const char* assetName, const char* apiDigest,
		               bool wantAccept, bool corruptSig) {
			checked++;
			std::string pub, sig;
			if (!SignWithEphemeralKeyForTest(body.data(), body.size(), &pub, &sig)) {
				bad += std::string(" ") + what + "(sign-failed)";
				return;
			}
			if (corruptSig) sig[0] = (sig[0] == 'a') ? 'b' : 'a';
			const char* keys[1] = { pub.c_str() };
			std::string sha, e, detail;
			unsigned long long size = 0;
			const bool got = VerifySignedManifest(body, sig, expectTag, assetName, apiDigest,
			                                      keys, 1, &sha, &size, &e, &detail);
			if (got != wantAccept) {
				bad += std::string(" ") + what + (got ? "(accepted)" : "(rejected)");
				return;
			}
			if (wantAccept && (sha != kSha || size != kSize)) {
				bad += std::string(" ") + what + "(wrong-values)";
			}
			// 被拒絕時輸出必須清乾淨 —— 呼叫端只看回傳值,但留著半個 sha
			// 就是下一個「用了不該用的值」的種子。
			if (!wantAccept && (!sha.empty() || size != 0)) {
				bad += std::string(" ") + what + "(outputs-not-cleared)";
			}
		};

		const auto good = makeManifest("data-9", kAsset, kSha.c_str(), kSize, 1, false);

		// 必須接受
		run("accept-plain", good, "data-9", kAsset, "", true, false);
		run("accept-matching-digest", good, "data-9", kAsset, kSha.c_str(), true, false);
		// GitHub 的 digest 大小寫不同不算衝突
		run("accept-uppercase-digest", good, "data-9", kAsset,
		    std::string(64, 'C').c_str(), true, false);

		// 必須拒絕
		run("reject-bad-signature", good, "data-9", kAsset, "", false, true);
		run("reject-tag-mismatch", good, "data-10", kAsset, "", false, false);
		run("reject-unknown-asset", good, "data-9", "PobTools-Data-8.zip", "", false, false);
		run("reject-digest-conflict", good, "data-9", kAsset, std::string(64, 'd').c_str(),
		    false, false);
		run("reject-schema-2", makeManifest("data-9", kAsset, kSha.c_str(), kSize, 2, false),
		    "data-9", kAsset, "", false, false);
		run("reject-duplicate-entry", makeManifest("data-9", kAsset, kSha.c_str(), kSize, 1, true),
		    "data-9", kAsset, "", false, false);
		run("reject-short-sha", makeManifest("data-9", kAsset, "abc", kSize, 1, false),
		    "data-9", kAsset, "", false, false);
		run("reject-zero-size", makeManifest("data-9", kAsset, kSha.c_str(), 0, 1, false),
		    "data-9", kAsset, "", false, false);
		{
			const char* junk = "this is not json";
			std::vector<unsigned char> body(junk, junk + strlen(junk));
			run("reject-not-json", body, "data-9", kAsset, "", false, false);
		}

		if (checked == 0) bad += " nothing-checked";
		check(bad.empty(), ("T19 signed-manifest decisions: " + std::to_string(checked) +
		                    " cases" + (bad.empty() ? std::string() : (" --" + bad))).c_str());
	}

	// T20: 「這個失敗值不值得打擾使用者」的分類。
	//
	// 翻譯線的失敗預設是靜默的(網路壞掉會自己好,吵他沒意義),但信任失敗不會
	// 自己好 —— 靜默的結果是使用者永遠停在舊字典而且完全不知道。IsTrustFailure
	// 就是這條界線,而它是手寫的清單,所以這裡反過來驗:每一則信任訊息都要被認出來,
	// 每一則非信任訊息都不能被誤認。
	{
		const char* trust[] = { kMsgNoSignature, kMsgSigBad, kMsgManifestBad };
		const char* transient[] = { kMsgHashMismatch, kMsgSizeMismatch, kMsgNoDataAsset,
		                            kMsgNoDataRelease, kMsgDataPackBad, kMsgBadReleaseList,
		                            kMsgPobRunning, kMsgNoDiskSpace, kMsgManifestFetch, "" };
		std::string bad;
		for (const char* m : trust)
			if (!IsTrustFailure(m)) bad += std::string(" missed:") + m;
		for (const char* m : transient)
			if (IsTrustFailure(m)) bad += std::string(" false-positive:") + m;
		check(bad.empty(), ("T20 trust failures are surfaced, transient ones stay quiet" +
		                    (bad.empty() ? std::string() : (" --" + bad))).c_str());
	}

	// T68 (issue #18): a manifest that could not be fetched because the network
	// dropped is a network failure, not "release has no signature". Before, the
	// retry after a dropped download said 發佈缺少簽章 -- reproduced live with a
	// relay that cut the connection mid-download.
	{
		std::string bad;
		AppUpdater u;
		u.exeDir_ = root + L"\\t68\\";
		SHCreateDirectoryExW(nullptr, u.exeDir_.c_str(), nullptr);
		AppUpdater::SignedManifestRef ref;
		ref.url = "https://github.com/o/r/releases/download/v9.9.9/PobTools-manifest-v9.9.9.json";
		ref.sigUrl = ref.url + ".sig";
		ref.tag = "v9.9.9";
		auto run = [&](const std::string& failWith) {
			HttpSetTestSource([failWith](const std::wstring&, const std::wstring&, std::vector<unsigned char>& out,
			                             std::string* err, const std::atomic<bool>*) {
				out.clear();
				if (err) *err = failWith;
				return false;
			});
			std::string sha, e;
			unsigned long long size = 0;
			const bool ok = u.resolveSignedAsset(ref, "PobTools-update-9.9.9.zip", "", &sha, &size, &e);
			HttpSetTestSource(nullptr);
			return ok ? std::string("ACCEPTED") : e;
		};
		const std::string drop = run(u8"連線失敗（網路無法使用？）: /x");
		if (drop != kMsgManifestFetch) bad += " dropped-connection:" + drop;
		if (IsTrustFailure(drop)) bad += " dropped-connection-is-trust";
		const std::string reset = run(u8"讀取回應失敗");
		if (reset != kMsgManifestFetch) bad += " reset-mid-read:" + reset;
		const std::string cdn = run("HTTP 503: /x");
		if (cdn != kMsgManifestFetch) bad += " cdn-503:" + cdn;
		const std::string gone = run("HTTP 404: /x");
		if (gone != kMsgNoSignature) bad += " missing-asset:" + gone;
		check(bad.empty(), ("T68 manifest fetch: network failures are retryable, a 404 is a missing signature" +
		                    (bad.empty() ? std::string() : (" --" + bad))).c_str());
	}

	// T69 (issue #18): a background check is not throttled while a newer app was
	// seen and not installed -- the failed download must not hide the offer for a day.
	{
		std::string bad;
		if (!SeenNewerApp("1.8.16", "1.8.15")) bad += " patch-newer";
		if (!SeenNewerApp("1.9.0", "1.8.15")) bad += " minor-newer";
		if (SeenNewerApp("1.8.15", "1.8.15")) bad += " same";
		if (SeenNewerApp("1.8.14", "1.8.15")) bad += " older";
		if (SeenNewerApp("1.8.15", "1.8.15-beta-abcdef1")) bad += " stable-of-own-beta";
		if (!SeenNewerApp("1.8.16", "1.8.15-beta-abcdef1")) bad += " stable-over-beta";
		if (SeenNewerApp("", "1.8.15")) bad += " never-checked";
		if (SeenNewerApp("garbage", "1.8.15")) bad += " garbage";
		// end to end through the persisted state: a recorded check + a newer
		// latestSeen must still let RequestCheck(Background) through
		{
			AppUpdater a;
			a.exeDir_ = root + L"\\t69\\";
			SHCreateDirectoryExW(nullptr, a.exeDir_.c_str(), nullptr);
			a.lastCheckUtc_ = now_filetime();
			a.latestSeen_ = "99.0.0";
			a.saveState();
			AppUpdater b;
			b.exeDir_ = a.exeDir_;
			b.loadState();
			if (!b.seenNewerApp_.load()) bad += " not-restored-from-state";
			a.latestSeen_ = POBTOOLS_VERSION_STRING;
			a.saveState();
			b.loadState();
			if (b.seenNewerApp_.load()) bad += " current-still-pending";
		}
		check(bad.empty(), ("T69 a seen-but-not-installed app update bypasses the daily throttle" +
		                    (bad.empty() ? std::string() : (" --" + bad))).c_str());
	}

	// T21: 一整條鏈,用真的 zip 位元組跑完。
	//
	// T19 證明 manifest 會吐出正確的 sha/size,但沒有證明**那些數字真的被拿去擋
	// 東西**。這兩件事之間曾經什麼測試都沒有 —— 一個把 VerifyPayload 寫成永遠
	// 回 true 的 bug,在 T14-T20 全綠的情況下會讓整套簽章變成純裝飾。
	//
	// 這裡走的順序與 doUpdateApp / doUpdateTranslations 完全相同:
	//   簽 manifest → 驗簽 → 取出該資產的 sha/size → 拿它驗位元組 → 解壓。
	// 唯一沒有涵蓋的是中間那個 HTTPS GET(它需要一個真的 release)。
	{
		const std::string assetName = "PobTools-Data-9.zip";
		std::vector<unsigned char> zipGood = make_zip_single("Data\\poe1\\zh-rTW\\ui.json", "{}");
		std::vector<unsigned char> zipOther = make_zip_single("Data\\poe1\\zh-rTW\\ui.json", "{ }");

		std::string shaGood;
		bool ok = !zipGood.empty() && !zipOther.empty() &&
		          Sha256Hex(zipGood.data(), zipGood.size(), &shaGood);
		std::string bad;
		if (!ok) bad += " fixture-build-failed";

		// 一份宣告 zipGood 的 manifest,用臨時金鑰簽。
		std::vector<unsigned char> body;
		std::string pub, sig;
		if (ok) {
			ordered_json a;
			a["name"] = assetName;
			a["size"] = (unsigned long long)zipGood.size();
			a["sha256"] = shaGood;
			ordered_json m;
			m["schema"] = 1;
			m["tag"] = "data-9";
			m["assets"] = ordered_json::array({ a });
			const std::string s = m.dump();
			body.assign(s.begin(), s.end());
			if (!SignWithEphemeralKeyForTest(body.data(), body.size(), &pub, &sig)) {
				ok = false;
				bad += " sign-failed";
			}
		}

		// 驗簽 + 取值,和產品路徑同一個函式。
		std::string wantSha;
		unsigned long long wantSize = 0;
		if (ok) {
			const char* keys[1] = { pub.c_str() };
			std::string e, detail;
			if (!VerifySignedManifest(body, sig, "data-9", assetName, "", keys, 1,
			                          &wantSha, &wantSize, &e, &detail)) {
				ok = false;
				bad += " manifest-rejected";
			} else if (wantSha != shaGood || wantSize != zipGood.size()) {
				ok = false;
				bad += " manifest-wrong-values";
			}
		}

		if (ok) {
			std::string e;
			// 正確的位元組必須通過
			if (!VerifyPayload(zipGood, wantSha, wantSize, &e, nullptr))
				bad += " good-payload-rejected";
			// 同樣大小、內容不同的 zip 必須被雜湊擋下(這一格才是真正在防掉包:
			// 攻擊者能讓大小一樣,但讓 sha256 一樣才是難的那件事)
			if (zipOther.size() == zipGood.size()) {
				std::string e2;
				if (VerifyPayload(zipOther, wantSha, wantSize, &e2, nullptr))
					bad += " swapped-payload-accepted";
				else if (e2 != kMsgHashMismatch)
					bad += " swapped-payload-wrong-error";
			} else {
				// 大小不同也要測到,只是走的是另一條(大小)分支
				std::string e2;
				if (VerifyPayload(zipOther, wantSha, wantSize, &e2, nullptr))
					bad += " different-size-payload-accepted";
			}
			// 截斷的必須被大小擋下,而且錯誤要是「大小」不是「雜湊」——
			// 兩種故事分開報,查起來才有方向
			std::vector<unsigned char> truncated(zipGood.begin(), zipGood.end() - 1);
			std::string e3;
			if (VerifyPayload(truncated, wantSha, wantSize, &e3, nullptr))
				bad += " truncated-accepted";
			else if (e3 != kMsgSizeMismatch)
				bad += " truncated-wrong-error";
			// 改一個 byte(大小相同)必須被雜湊擋下
			std::vector<unsigned char> flipped = zipGood;
			flipped[flipped.size() / 2] ^= 0xFF;
			std::string e4;
			if (VerifyPayload(flipped, wantSha, wantSize, &e4, nullptr))
				bad += " flipped-byte-accepted";
			else if (e4 != kMsgHashMismatch)
				bad += " flipped-byte-wrong-error";
			// 呼叫端漏傳雜湊必須是拒絕,不是放行
			std::string e5;
			if (VerifyPayload(zipGood, "", wantSize, &e5, nullptr))
				bad += " empty-sha-accepted";

			// 通過驗證的那一份,真的解得開而且內容正確 —— 鏈的最後一節
			std::wstring dest = root + L"\\t21\\";
			std::string xe, got;
			int files = 0;
			if (!ExtractZipToDir(zipGood.data(), zipGood.size(), dest, &xe, &files) ||
			    files != 1 || !read_file_utf8(dest + L"Data\\poe1\\zh-rTW\\ui.json", got) ||
			    got != "{}")
				bad += " verified-zip-did-not-extract";
		}

		check(bad.empty(), ("T21 signed manifest -> payload gate -> extract, end to end" +
		                    (bad.empty() ? std::string() : (" --" + bad))).c_str());
	}

	// T22: a staged data pack is accepted only when every file is on the
	// allowlist; one stray file refuses the whole pack and names it.
	{
		auto stageWith = [&](const wchar_t* tag, std::initializer_list<const wchar_t*> rels) {
			std::wstring stage = root + L"t22_" + tag + L"\\";
			for (const wchar_t* rel : rels) {
				std::wstring full = stage + rel;
				size_t slash = full.find_last_of(L'\\');
				// every directory level, the stage included
				for (size_t i = stage.size() - 1; i != std::wstring::npos && i < full.size(); i = full.find(L'\\', i + 1)) {
					CreateDirectoryW(full.substr(0, i).c_str(), nullptr);
					if (i >= slash) break;
				}
				write_file_atomic(full, "x");
			}
			return stage;
		};
		std::string bad;
		std::wstring off;
		std::wstring good = stageWith(L"good", { L"Data\\poe1\\zh-rTW\\ui.json", L"Data\\launcher\\zh-rTW\\ui.json",
		                                         L"Data\\translations_version.json", L"Data\\bridge\\bridge.lua" });
		if (!ValidateDataPackStage(good, &off)) bad += " good-pack-refused:" + narrow(off);
		struct Bad { const wchar_t* tag; const wchar_t* rel; };
		const Bad bads[] = {
			{ L"dll",   L"Data\\bridge\\bridge.dll" },
			{ L"deep",  L"Data\\bridge\\sub\\a.lua" },
			{ L"lua",   L"Data\\poe1\\zh-rTW\\a.lua" },
			{ L"top",   L"Data\\evil.lua" },
			{ L"rt",    L"lua\\sha2.lua" },
		};
		for (const Bad& b : bads) {
			std::wstring st = stageWith(b.tag, { L"Data\\poe1\\zh-rTW\\ui.json", L"Data\\bridge\\bridge.lua", b.rel });
			off.clear();
			if (ValidateDataPackStage(st, &off)) bad += " accepted:" + narrow(b.rel);
			else if (off != b.rel) bad += " named-wrong-file:" + narrow(off) + "!=" + narrow(b.rel);
		}
		check(bad.empty(), ("T22 data pack allowlist: Data\\bridge\\*.lua rides along, anything else refuses the whole pack" +
		                    (bad.empty() ? std::string() : (" --" + bad))).c_str());
	}

	// --- the beta line: which release the app check takes ---------------------
	// This is the whole safety argument of the channel, so it is checked against
	// JSON rather than against the network: the stable line asks GitHub for
	// releases/latest (which is defined to skip prereleases), and the beta line
	// picks from the list itself.
	{
		auto asset = [](const char* name) {
			ordered_json a;
			a["name"] = name;
			a["browser_download_url"] = std::string("https://x/") + name;
			a["digest"] = "sha256:" + std::string(64, 'a');
			return a;
		};
		auto release = [&](const char* tag, bool pre, bool draft,
		                   std::vector<std::string> names) {
			ordered_json r;
			r["tag_name"] = tag;
			r["prerelease"] = pre;
			r["draft"] = draft;
			ordered_json arr = ordered_json::array();
			for (const auto& n : names) arr.push_back(asset(n.c_str()));
			r["assets"] = arr;
			return r;
		};
		auto appAssets = [](const char* ver) {
			const std::string v = ver;
			return std::vector<std::string>{ "PobTools-update-" + v + ".zip",
			                                 "PobTools-" + v + ".zip",
			                                 "SHA256SUMS-" + v + ".txt",
			                                 "PobTools-manifest-v" + v + ".json",
			                                 "PobTools-manifest-v" + v + ".json.sig" };
		};
		// Deliberately out of order (the real list is sorted by created_at, not by
		// tag) and deliberately mixed: a data release, a draft, a release with no
		// app asset, an older beta.
		ordered_json list = ordered_json::array({
			release("v1.5.0", false, false, appAssets("1.5.0")),
			release("data-12", true, false, { "PobTools-Data-12.zip",
			                                  "PobTools-manifest-data-12.json",
			                                  "PobTools-manifest-data-12.json.sig" }),
			release("v1.6.0", true, false, appAssets("1.6.0")),
			release("v1.7.0", true, true, appAssets("1.7.0")),   // draft
			release("v1.6.1", true, false, { "SHA256SUMS-1.6.1.txt" }), // no app zip
			release("v1.4.0", false, false, appAssets("1.4.0")),
		});
		AppReleasePick pick;
		std::vector<std::string> rejected;
		const bool found = pick_beta_app_release(list, &pick, &rejected);
		std::string bad;
		if (!found) bad += " not-found";
		if (found && pick.ver != "1.6.0") bad += " picked-" + pick.ver;
		if (found && !pick.prerelease) bad += " prerelease-flag-lost";
		if (found && pick.name != "PobTools-update-1.6.0.zip") bad += " asset-" + pick.name;
		if (found && pick.manifestTag != "v1.6.0") bad += " manifest-tag-" + pick.manifestTag;
		// the draft must not win even though it is the highest number there
		if (found && pick.ver == "1.7.0") bad += " draft-taken";
		// and with nothing installable on the list at all it has to say so
		ordered_json dataOnly = ordered_json::array({
			release("data-12", true, false, { "PobTools-Data-12.zip" }),
		});
		AppReleasePick none;
		if (pick_beta_app_release(dataOnly, &none, nullptr)) bad += " data-release-taken";
		check(bad.empty(), ("T23 beta line takes the highest version of any kind, skipping drafts, "
		                    "data-<n> and releases with no app asset" +
		                    (bad.empty() ? std::string() : (" --" + bad))).c_str());

		// T23b: the stable path is the same parser on a single object. A
		// regression here would mean the refactor changed what everybody who is
		// NOT on the beta line sees.
		AppReleasePick one;
		std::string why;
		const bool okOne = read_app_release_json(
			release("v1.5.0", false, false, appAssets("1.5.0")), &one, &why);
		std::string bad2;
		if (!okOne) bad2 += " no-asset";
		if (one.ver != "1.5.0") bad2 += " ver-" + one.ver;         // leading v stripped
		if (one.prerelease) bad2 += " prerelease-set";
		if (one.manifestTag != "v1.5.0") bad2 += " manifest-tag-" + one.manifestTag; // raw tag
		if (one.manifestUrl.find("PobTools-manifest-v1.5.0.json") == std::string::npos ||
		    one.manifestSig.find(".json.sig") == std::string::npos)
			bad2 += " manifest-pair";
		if (!why.empty()) bad2 += " unexpected-log:" + why;
		check(bad2.empty(), ("T23b the stable path reads one release object the same as before: "
		                     "v stripped from the version, raw tag bound to the manifest" +
		                     (bad2.empty() ? std::string() : (" --" + bad2))).c_str());
	}

	// T24 -- 關掉 beta 線後,只有使用者自己觸發的檢查才提供回正式版;背景檢查絕不降版。
	{
		const UpdatePlan bg = PlanUpdates(true, { 1, 5, 0, 0 }, { 1, 6, 0, 0 },
		                                  false, -1, -1, true, false);
		check(!bg.promptApp, "T24a 背景檢查不提供降版");

		const UpdatePlan user = PlanUpdates(true, { 1, 5, 0, 0 }, { 1, 6, 0, 0 },
		                                    false, -1, -1, true, true);
		check(user.promptApp && user.appIsBack, "T24b 使用者觸發且 beta 關閉時提供回正式版");

		const UpdatePlan same = PlanUpdates(true, { 1, 6, 0, 0 }, { 1, 6, 0, 0 },
		                                    false, -1, -1, true, true);
		check(!same.promptApp, "T24c 版本相同時不提示");

		const UpdatePlan fwd = PlanUpdates(true, { 1, 7, 0, 0 }, { 1, 6, 0, 0 },
		                                   false, -1, -1, true, true);
		check(fwd.promptApp && !fwd.appIsBack, "T24d 有新版時照舊是升級");
	}

	// T60-T66 -- beta 版號帶 -beta-<hash> 後綴:解析、同版號 beta 依發布時間排序、更新提示。
	{
		auto asset = [](const std::string& name) {
			ordered_json a;
			a["name"] = name;
			a["browser_download_url"] = "https://x/" + name;
			a["digest"] = "sha256:" + std::string(64, 'a');
			return a;
		};
		auto release = [&](const char* tag, bool pre, bool draft, const char* publishedAt,
		                   std::vector<std::string> names) {
			ordered_json r;
			r["tag_name"] = tag;
			r["prerelease"] = pre;
			r["draft"] = draft;
			r["published_at"] = publishedAt;
			ordered_json arr = ordered_json::array();
			for (const auto& n : names) arr.push_back(asset(n));
			r["assets"] = arr;
			return r;
		};
		auto appAssets = [](const std::string& v) {
			return std::vector<std::string>{ "PobTools-update-" + v + ".zip",
			                                 "PobTools-" + v + ".zip",
			                                 "SHA256SUMS-" + v + ".txt",
			                                 "PobTools-manifest-v" + v + ".json",
			                                 "PobTools-manifest-v" + v + ".json.sig" };
		};
		// 順序故意打亂;最晚的 beta 是 draft,不可被選。
		auto makeList61 = [&]() {
			return ordered_json::array({
				release("v1.8.6-beta-bbbbbbb", true, false, "2026-11-12T07:25:30Z",
				        appAssets("1.8.6-beta-bbbbbbb")),
				release("data-12", true, false, "2026-11-12T08:00:00Z",
				        { "PobTools-DataV2-12.zip", "PobTools-manifest-data-12.json",
				          "PobTools-manifest-data-12.json.sig" }),
				release("v1.8.6", false, false, "2026-11-10T00:00:00Z", appAssets("1.8.6")),
				release("v1.8.6-beta-ddddddd", true, true, "2026-11-13T09:00:00Z",
				        appAssets("1.8.6-beta-ddddddd")),
				release("v1.8.6-beta-aaaaaaa", true, false, "2026-11-11T01:00:00Z",
				        appAssets("1.8.6-beta-aaaaaaa")),
			});
		};
		const long long kKeyB = 20261112072530LL;  // "2026-11-12T07:25:30Z"
		const long long kKeyA = 20261111010000LL;  // "2026-11-11T01:00:00Z"

		// T60: 版號字串解析
		{
			std::string bad;
			struct Ok { const char* s; bool beta; };
			const Ok oks[] = { { "1.8.6", false }, { "1.8.6-beta-1ef80a6", true } };
			for (const Ok& o : oks) {
				std::tuple<int, int, int> base{ 0, 0, 0 };
				bool isBeta = !o.beta;
				if (!parse_app_version(o.s, &base, &isBeta)) { bad += std::string(" rejected:") + o.s; continue; }
				if (base != std::tuple<int, int, int>{ 1, 8, 6 }) bad += std::string(" base-wrong:") + o.s;
				if (isBeta != o.beta) bad += std::string(" isBeta-wrong:") + o.s;
			}
			const char* nos[] = { "data-12", "1.8.6-rc1", "1.8.6-beta-", "1.8.6-beta-XYZ1234",
			                      "1.8.6-beta-ABCDEF1", "1.8.6-beta-abc", "v1.8.6" };
			for (const char* s : nos) {
				std::tuple<int, int, int> base{ 0, 0, 0 };
				bool isBeta = false;
				if (parse_app_version(s, &base, &isBeta)) bad += std::string(" accepted:") + s;
			}
			check(bad.empty(), ("T60 解析接受正式版與 beta 版號、拒絕其他格式" +
			                    (bad.empty() ? std::string() : (" --" + bad))).c_str());
		}

		// T61: 同版號取最晚發布的 beta(不選 draft、data、較早 beta、同版號正式版)
		{
			const ordered_json list = makeList61();
			AppReleasePick pick;
			std::vector<std::string> rejected;
			const bool found = pick_beta_app_release(list, &pick, &rejected);
			std::string bad;
			if (!found) bad += " not-found";
			if (found && pick.ver != "1.8.6-beta-bbbbbbb") bad += " ver-" + pick.ver;
			if (found && pick.manifestTag != "v1.8.6-beta-bbbbbbb") bad += " manifest-tag-" + pick.manifestTag;
			if (found && pick.name != "PobTools-update-1.8.6-beta-bbbbbbb.zip") bad += " asset-" + pick.name;
			if (found && !pick.prerelease) bad += " prerelease-flag-lost";
			if (found && pick.order != kKeyB) bad += " order-" + std::to_string(pick.order);
			check(bad.empty(), ("T61 beta 線同版號取最晚發布的 beta,跳過 draft 與 data 版" +
			                    (bad.empty() ? std::string() : (" --" + bad))).c_str());
		}

		// T62: 新版號的正式版勝過舊版號但較晚發布的 beta
		{
			const ordered_json list = ordered_json::array({
				release("v1.8.6-beta-ccccccc", true, false, "2026-11-12T10:00:00Z",
				        appAssets("1.8.6-beta-ccccccc")),
				release("v1.8.7", false, false, "2026-11-12T01:00:00Z", appAssets("1.8.7")),
			});
			AppReleasePick pick;
			const bool found = pick_beta_app_release(list, &pick, nullptr);
			std::string bad;
			if (!found) bad += " not-found";
			if (found && pick.ver != "1.8.7") bad += " ver-" + pick.ver;
			if (found && pick.order != 0) bad += " order-" + std::to_string(pick.order);
			check(bad.empty(), ("T62 新版號正式版勝過舊版號較晚發布的 beta" +
			                    (bad.empty() ? std::string() : (" --" + bad))).c_str());
		}

		// T63: 本機 beta 遇到同版號更晚的 beta,背景檢查也提示升級
		{
			const UpdatePlan p = PlanUpdates(true, AppVerKey{ 1, 8, 6, 20261112072530LL },
			                                 AppVerKey{ 1, 8, 6, 20261111010000LL },
			                                 false, -1, -1, true, false);
			check(p.promptApp && !p.appIsBack, "T63 本機 beta 遇更晚的同版號 beta 提示升級");
		}

		// T64: 本機就是最新 beta 不提示;本機是較早 beta 才提示;找不到本機 tag 不動 localOrder
		{
			const ordered_json list = makeList61();
			AppReleasePick pick;
			long long localOrder = -7;
			const bool found = pick_beta_app_release(list, &pick, nullptr,
			                                         "v1.8.6-beta-bbbbbbb", &localOrder);
			std::string bad;
			if (!found) bad += " not-found";
			if (localOrder != kKeyB) bad += " localOrder-" + std::to_string(localOrder);
			const UpdatePlan same = PlanUpdates(true, AppVerKey{ 1, 8, 6, pick.order },
			                                    AppVerKey{ 1, 8, 6, localOrder },
			                                    false, -1, -1, true, false);
			if (same.promptApp) bad += " prompted-when-latest";

			AppReleasePick pickA;
			long long orderA = -7;
			pick_beta_app_release(list, &pickA, nullptr, "v1.8.6-beta-aaaaaaa", &orderA);
			if (orderA != kKeyA) bad += " orderA-" + std::to_string(orderA);
			const UpdatePlan older = PlanUpdates(true, AppVerKey{ 1, 8, 6, pickA.order },
			                                     AppVerKey{ 1, 8, 6, orderA },
			                                     false, -1, -1, true, false);
			if (!older.promptApp) bad += " no-prompt-when-older";

			AppReleasePick pickZ;
			long long orderZ = -7;
			pick_beta_app_release(list, &pickZ, nullptr, "v1.8.6-beta-zzzzzzz", &orderZ);
			if (orderZ != -7) bad += " localOrder-touched-when-tag-missing";
			check(bad.empty(), ("T64 本機就是最新 beta 不提示、較早 beta 才提示" +
			                    (bad.empty() ? std::string() : (" --" + bad))).c_str());
		}

		// T65: 關掉 beta 線(本機 order 1、遠端正式版 order 0):只有手動檢查才提供回 1.8.6
		{
			const UpdatePlan bg = PlanUpdates(true, AppVerKey{ 1, 8, 6, 0 }, AppVerKey{ 1, 8, 6, 1 },
			                                  false, -1, -1, true, false);
			const UpdatePlan user = PlanUpdates(true, AppVerKey{ 1, 8, 6, 0 }, AppVerKey{ 1, 8, 6, 1 },
			                                    false, -1, -1, true, true);
			std::string bad;
			if (bg.promptApp) bad += " background-prompted";
			if (!user.promptApp) bad += " manual-no-prompt";
			if (!user.appIsBack) bad += " manual-not-back";
			check(bad.empty(), ("T65 關掉 beta 只在手動檢查提供回正式版 1.8.6" +
			                    (bad.empty() ? std::string() : (" --" + bad))).c_str());
		}

		// T66: 本機 beta 的 minApp 閘門以基底版號判斷
		{
			std::tuple<int, int, int> base{ 0, 0, 0 };
			bool isBeta = false;
			std::string bad;
			if (!parse_app_version("1.8.6-beta-1ef80a6", &base, &isBeta)) bad += " parse-failed";
			std::string err;
			if (!CheckDataMinApp("1.8.6", base, &err)) bad += " minApp-1.8.6-blocked";
			if (CheckDataMinApp("1.8.7", base, &err)) bad += " minApp-1.8.7-passed";
			check(bad.empty(), ("T66 本機 beta 的 minApp 以基底版號判斷" +
			                    (bad.empty() ? std::string() : (" --" + bad))).c_str());
		}

		// T67: 穩定線拒收 beta 版號(防 beta 被誤標成 latest),beta 線照收
		{
			std::string bad;
			if (!app_tag_ok_for_line("1.8.7", false)) bad += " stable-rejected-1.8.7";
			if (app_tag_ok_for_line("1.8.7-beta-1ef80a6", false)) bad += " stable-accepted-beta";
			if (app_tag_ok_for_line("data-22", false)) bad += " stable-accepted-data";
			if (!app_tag_ok_for_line("1.8.7", true)) bad += " beta-rejected-1.8.7";
			if (!app_tag_ok_for_line("1.8.7-beta-1ef80a6", true)) bad += " beta-rejected-beta";
			if (app_tag_ok_for_line("data-22", true)) bad += " beta-accepted-data";
			check(bad.empty(), ("T67 穩定線拒收 beta 版號、beta 線照收" +
			                    (bad.empty() ? std::string() : (" --" + bad))).c_str());
		}
	}

	// --- 資料包改名 PobTools-DataV2-<n>.zip + manifest 的 minApp ---------------
	// 舊程式(1.8.1 以前)用 "PobTools-Data-" 前綴比對資產;新包改名後舊程式找不到
	// 資產就會跳過,不會把不相容的新資料裝進舊程式。T40-T42 釘這條,T43-T46 釘
	// manifest 的 minApp 閘門。
	{
		auto asset = [](const char* name) {
			ordered_json a;
			a["name"] = name;
			a["browser_download_url"] = std::string("https://x/") + name;
			a["digest"] = "sha256:" + std::string(64, 'a');
			return a;
		};
		auto release = [&](const char* tag, std::vector<std::string> names) {
			ordered_json r;
			r["tag_name"] = tag;
			r["prerelease"] = false;
			r["draft"] = false;
			ordered_json arr = ordered_json::array();
			for (const auto& n : names) arr.push_back(asset(n.c_str()));
			r["assets"] = arr;
			return r;
		};

		// T40: 新檔名的資料包會被挑中(舊名的 data-19 不能搶贏、也不能被當成新包)
		{
			ordered_json list = ordered_json::array({
				release("data-19", { "PobTools-Data-19.zip",
				                     "PobTools-manifest-data-19.json",
				                     "PobTools-manifest-data-19.json.sig" }),
				release("data-20", { "PobTools-DataV2-20.zip",
				                     "PobTools-manifest-data-20.json",
				                     "PobTools-manifest-data-20.json.sig" }),
			});
			DataReleasePick pick;
			const bool found = pick_data_release(list, 19, kDataAssetPrefix, &pick);
			std::string bad;
			if (!found) bad += " not-found";
			if (found && pick.tag != "data-20") bad += " tag-" + pick.tag;
			if (found && pick.name != "PobTools-DataV2-20.zip") bad += " name-" + pick.name;
			if (found && pick.seq != 20) bad += " seq-" + std::to_string(pick.seq);
			// 簽章資產對也要跟著帶出來,否則新包沒有 manifest 會被後面的閘門拒絕
			if (found && (pick.manifestUrl.empty() || pick.manifestSig.empty()))
				bad += " manifest-pair-missing";
			check(bad.empty(), ("T40 新檔名 PobTools-DataV2-<n>.zip 的資料包會被挑中" +
			                    (bad.empty() ? std::string() : (" --" + bad))).c_str());
		}

		// T41: 只有舊檔名時不挑(新程式不吃舊格式包)
		{
			ordered_json list = ordered_json::array({
				release("data-20", { "PobTools-Data-20.zip",
				                     "PobTools-manifest-data-20.json",
				                     "PobTools-manifest-data-20.json.sig" }),
			});
			DataReleasePick pick;
			const bool found = pick_data_release(list, 19, kDataAssetPrefix, &pick);
			check(!found, "T41 只有舊檔名 PobTools-Data-<n>.zip 時新程式不挑資料包");
		}

		// T42: 舊程式的比對擋得住新檔名(用舊前綴去比對新包,必須不命中)
		{
			ordered_json r = release("data-20", { "PobTools-DataV2-20.zip",
			                                      "PobTools-manifest-data-20.json",
			                                      "PobTools-manifest-data-20.json.sig" });
			std::string url, sha, name, why;
			const bool hit = pick_asset_ex(r, kDataAssetPrefixLegacy, "", &url, &sha, &name, &why);
			std::string bad;
			if (hit) bad += " legacy-prefix-matched-new-name";
			if (!url.empty() || !name.empty()) bad += " outputs-not-cleared";
			check(bad.empty(), ("T42 舊前綴 PobTools-Data- 比不中新檔名,1.8.1 會跳過新包" +
			                    (bad.empty() ? std::string() : (" --" + bad))).c_str());
		}

		// T43-T46: manifest 的 minApp。minApp 為 nullptr = 不寫該欄。
		auto makeDataManifest = [](const char* tag, const char* assetName, const char* sha,
		                           unsigned long long size, const char* minApp) {
			ordered_json a;
			a["name"] = assetName;
			a["size"] = size;
			a["sha256"] = sha;
			ordered_json m;
			m["schema"] = 1;
			m["tag"] = tag;
			if (minApp) m["minApp"] = minApp;
			m["assets"] = ordered_json::array({ a });
			const std::string s = m.dump();
			return std::vector<unsigned char>(s.begin(), s.end());
		};
		const std::string kSha(64, 'e');
		const char* kAsset = "PobTools-DataV2-20.zip";
		const unsigned long long kSize = 4321;
		const std::tuple<int, int, int> kLocal{ 1, 8, 2 };

		// 簽 + 驗,回傳 Verify 結果;成功/失敗的各欄位由呼叫端判斷
		struct Verified {
			bool signedOk = false, accepted = false;
			std::string sha, minApp, err;
			unsigned long long size = 0;
		};
		auto signAndVerify = [&](const std::vector<unsigned char>& body) {
			Verified v;
			std::string pub, sig;
			if (!SignWithEphemeralKeyForTest(body.data(), body.size(), &pub, &sig)) return v;
			v.signedOk = true;
			const char* keys[1] = { pub.c_str() };
			std::string detail;
			v.accepted = VerifySignedManifest(body, sig, "data-20", kAsset, "", keys, 1,
			                                  &v.sha, &v.size, &v.err, &detail, &v.minApp);
			return v;
		};

		// T43: 本機版本低於 minApp 被擋,且不算信任失敗(不該彈信任警告)
		{
			const Verified v = signAndVerify(
				makeDataManifest("data-20", kAsset, kSha.c_str(), kSize, "1.8.3"));
			std::string bad;
			if (!v.signedOk) bad += " sign-failed";
			if (!v.accepted) bad += " verify-rejected";
			if (v.minApp != "1.8.3") bad += " minApp-" + v.minApp;
			std::string e;
			if (CheckDataMinApp(v.minApp, kLocal, &e)) bad += " old-app-allowed";
			if (e != kMsgDataNeedsApp) bad += " wrong-error";
			if (IsTrustFailure(e)) bad += " misclassified-as-trust-failure";
			check(bad.empty(), ("T43 本機版本低於 minApp 被擋,錯誤是「需更新程式」而非信任失敗" +
			                    (bad.empty() ? std::string() : (" --" + bad))).c_str());
		}

		// T44: 本機版本等於 minApp 放行(邊界不能誤擋)
		{
			const Verified v = signAndVerify(
				makeDataManifest("data-20", kAsset, kSha.c_str(), kSize, "1.8.2"));
			std::string bad;
			if (!v.signedOk) bad += " sign-failed";
			if (!v.accepted) bad += " verify-rejected";
			if (v.sha != kSha || v.size != kSize) bad += " wrong-values";
			if (v.minApp != "1.8.2") bad += " minApp-" + v.minApp;
			std::string e;
			if (!CheckDataMinApp(v.minApp, kLocal, &e)) bad += " equal-version-blocked";
			check(bad.empty(), ("T44 本機版本等於 minApp 時放行" +
			                    (bad.empty() ? std::string() : (" --" + bad))).c_str());
		}

		// T45: 沒有 minApp 欄照舊放行(相容舊 release 與舊 manifest)
		{
			const Verified v = signAndVerify(
				makeDataManifest("data-20", kAsset, kSha.c_str(), kSize, nullptr));
			std::string bad;
			if (!v.signedOk) bad += " sign-failed";
			if (!v.accepted) bad += " verify-rejected";
			if (v.sha != kSha || v.size != kSize) bad += " wrong-values";
			if (!v.minApp.empty()) bad += " minApp-not-empty:" + v.minApp;
			std::string e;
			if (!CheckDataMinApp("", kLocal, &e)) bad += " empty-minApp-blocked";
			check(bad.empty(), ("T45 manifest 沒有 minApp 欄時照舊放行" +
			                    (bad.empty() ? std::string() : (" --" + bad))).c_str());
		}

		// T46: minApp 格式錯整份拒絕(壞值不能當成沒寫而放行)
		{
			const Verified v = signAndVerify(
				makeDataManifest("data-20", kAsset, kSha.c_str(), kSize, "abc"));
			std::string bad;
			if (!v.signedOk) bad += " sign-failed";
			if (v.accepted) bad += " malformed-minApp-accepted";
			if (v.err != kMsgManifestBad) bad += " wrong-error:" + v.err;
			if (!v.sha.empty() || v.size != 0) bad += " outputs-not-cleared";
			check(bad.empty(), ("T46 minApp 不是合法 semver 時整份 manifest 被拒絕" +
			                    (bad.empty() ? std::string() : (" --" + bad))).c_str());
		}
	}

	remove_dir_rec(root);

	report += fails == 0 ? "RESULT PASS\r\n" : "RESULT FAIL\r\n";
	CreateDirectoryW((exeDir + L"PobTools").c_str(), nullptr);
	write_file_bytes(exeDir + L"PobTools\\app_update_selftest.txt", report.data(), report.size());
	printf("%s (report: PobTools\\app_update_selftest.txt)\n",
	       fails == 0 ? "RESULT PASS" : "RESULT FAIL");
	return fails == 0 ? 0 : 1;
}
