#include "icon_manager.h"
#include "image_tex.h"
#include "http_client.h" // HttpOpenSession: the shared proxy-aware session

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winhttp.h>
#include <shlobj.h>
#include "win_util.h"

#include <json.hpp> // nlohmann::ordered_json
#include <cctype>
#include <vector>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "shell32.lib")

using nlohmann::ordered_json;

// helpers

static bool read_file_bytes(const std::wstring& path, std::vector<unsigned char>& out)
{
	HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
	if (h == INVALID_HANDLE_VALUE) return false;
	LARGE_INTEGER size{};
	bool ok = false;
	if (GetFileSizeEx(h, &size) && size.QuadPart > 0 && size.QuadPart < (1ll << 28)) {
		out.resize((size_t)size.QuadPart);
		DWORD rd = 0;
		ok = ReadFile(h, out.data(), (DWORD)out.size(), &rd, nullptr) && rd == out.size();
		if (!ok) out.clear();
	}
	CloseHandle(h);
	return ok;
}

static void write_file_bytes(const std::wstring& path, const std::vector<unsigned char>& data)
{
	HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h == INVALID_HANDLE_VALUE) return;
	DWORD wr = 0;
	if (!data.empty()) WriteFile(h, data.data(), (DWORD)data.size(), &wr, nullptr);
	CloseHandle(h);
}

// art path "Art/2DItems/Currency/CurrencyRerollRare" -> cache filename component.
static std::wstring sanitize(const std::string& path)
{
	std::wstring w = widen(path);
	for (wchar_t& c : w)
		if (c == L'/' || c == L'\\' || c == L':' || c == L'*' || c == L'?' || c == L'"' ||
		    c == L'<' || c == L'>' || c == L'|') c = L'_';
	return w;
}

// HTTPS GET web.poecdn.com<path> via an existing connection handle. 200 only.
static bool HttpGet(HINTERNET hConnect, const std::wstring& path, std::vector<unsigned char>& out)
{
	if (!hConnect) return false;
	HINTERNET hReq = WinHttpOpenRequest(hConnect, L"GET", path.c_str(), nullptr,
		WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
	if (!hReq) return false;

	bool ok = false;
	if (WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
		WinHttpReceiveResponse(hReq, nullptr)) {
		DWORD code = 0, len = sizeof(code);
		WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
			WINHTTP_HEADER_NAME_BY_INDEX, &code, &len, WINHTTP_NO_HEADER_INDEX);
		if (code == 200) {
			bool complete = false; // a read error mid-body is a failed download, not a short one
			for (;;) {
				DWORD avail = 0;
				if (!WinHttpQueryDataAvailable(hReq, &avail)) break;
				if (avail == 0) { complete = true; break; }
				size_t off = out.size();
				out.resize(off + avail);
				DWORD rd = 0;
				if (!WinHttpReadData(hReq, out.data() + off, avail, &rd)) break;
				out.resize(off + rd);
			}
			ok = complete && !out.empty();
		}
	}
	WinHttpCloseHandle(hReq);
	return ok;
}

unsigned char* IconLoadOrFetch(const std::wstring& cacheFile,
                               const std::function<bool(std::vector<unsigned char>&)>& fetch, int* w, int* h)
{
	std::vector<unsigned char> bytes;
	if (read_file_bytes(cacheFile, bytes)) {
		if (unsigned char* px = DecodeImageRGBA(bytes.data(), (int)bytes.size(), w, h)) return px;
		DeleteFileW(cacheFile.c_str()); // a cut-off download cached by an older build: fetch it again
	}
	bytes.clear();
	if (!fetch(bytes) || bytes.empty()) return nullptr;
	unsigned char* px = DecodeImageRGBA(bytes.data(), (int)bytes.size(), w, h);
	if (px) write_file_bytes(cacheFile, bytes);
	return px;
}

// IconManager

void IconManager::Init(const std::wstring& exeDir)
{
	// Load the bundled name -> art-path index.
	std::vector<unsigned char> idx;
	if (read_file_bytes(exeDir + L"Data\\icon_paths.json", idx)) {
		try {
			ordered_json doc = ordered_json::parse(std::string((const char*)idx.data(), idx.size()));
			if (doc.is_object())
				for (auto& [k, v] : doc.items())
					if (v.is_string()) paths_.emplace(k, v.get<std::string>());
		} catch (...) {}
	}
	// The worker starts even without the index: callers that already know an art path (the warehouse panel) need none.
	cacheDir_ = exeDir + L"PobTools\\cache\\icons\\";
	SHCreateDirectoryExW(nullptr, cacheDir_.c_str(), nullptr); // best-effort

	worker_ = std::thread(&IconManager::workerLoop, this);
}

void IconManager::Shutdown()
{
	if (worker_.joinable()) {
		{ std::lock_guard<std::mutex> lk(reqMx_); stop_.store(true); }
		reqCv_.notify_all();
		worker_.join();
	}
	// Drain any leftover decoded buffers.
	{
		std::lock_guard<std::mutex> lk(doneMx_);
		for (Done& d : doneQ_) FreeDecoded(d.rgba);
		doneQ_.clear();
	}
	for (auto& [art, t] : tex_) DeleteTexture(t);
	tex_.clear();
	requested_.clear();
}

// Data sources disagree about the extension: icon_paths.json stores bare paths,
// ItemVisualIdentity.DDSFile keeps ".dds". Normalize so both reach the same
// cache entry and the same texture.
static std::string strip_dds(const std::string& p)
{
	if (p.size() > 4) {
		std::string tail = p.substr(p.size() - 4);
		for (char& c : tail) c = (char)tolower((unsigned char)c);
		if (tail == ".dds") return p.substr(0, p.size() - 4);
	}
	return p;
}

void IconManager::RequestPath(const std::string& artPath)
{
	if (artPath.empty()) return;
	std::string art = strip_dds(artPath);
	if (!requested_.insert(art).second) return; // already queued or done
	{ std::lock_guard<std::mutex> lk(reqMx_); reqQ_.push_back(art); }
	reqCv_.notify_one();
}

unsigned IconManager::TextureByPath(const std::string& artPath)
{
	auto it = tex_.find(strip_dds(artPath));
	return it != tex_.end() ? it->second : 0;
}

void IconManager::Request(const std::string& name)
{
	auto it = paths_.find(name);
	if (it != paths_.end()) RequestPath(it->second);
}

unsigned IconManager::Texture(const std::string& name)
{
	auto it = paths_.find(name);
	return it == paths_.end() ? 0 : TextureByPath(it->second);
}

void IconManager::Pump()
{
	// Upload a bounded number of finished downloads per frame (GL thread).
	for (int n = 0; n < 16; n++) {
		Done d;
		{
			std::lock_guard<std::mutex> lk(doneMx_);
			if (doneQ_.empty()) break;
			d = doneQ_.front();
			doneQ_.pop_front();
		}
		unsigned t = CreateTextureRGBA(d.rgba, d.w, d.h);
		FreeDecoded(d.rgba);
		tex_[d.art] = t; // even 0 (failed) is recorded so we don't retry
	}
}

void IconManager::workerLoop()
{
	HINTERNET hSession = (HINTERNET)HttpOpenSession(L"PobTools/1.0 (POE filter editor)");
	HINTERNET hConnect = hSession ? WinHttpConnect(hSession, L"web.poecdn.com",
		INTERNET_DEFAULT_HTTPS_PORT, 0) : nullptr;

	for (;;) {
		std::string artPath;
		{
			std::unique_lock<std::mutex> lk(reqMx_);
			reqCv_.wait(lk, [&] { return stop_.load() || !reqQ_.empty(); });
			if (stop_.load()) break;
			artPath = reqQ_.front();
			reqQ_.pop_front();
		}

		// Two key shapes share this queue. Classic art paths ("Art/2DItems/X") fetch /image/<path>.png, cached under the
		// sanitized path. Stash-API icons are pre-signed generator URLs ("gen/image/<b64>/<sig>/<Name>") whose b64
		// token is a few hundred characters, so the cache name is a hash plus the readable tail.
		std::wstring cacheName;
		std::wstring urlPath;
		if (artPath.rfind("gen/", 0) == 0) {
			unsigned hash = 2166136261u; // FNV-1a: stable across runs
			for (unsigned char c : artPath) { hash ^= c; hash *= 16777619u; }
			wchar_t hex[16];
			swprintf_s(hex, L"gen_%08x_", hash);
			size_t tail = artPath.find_last_of('/');
			cacheName = hex + sanitize(tail == std::string::npos
			                               ? artPath
			                               : artPath.substr(tail + 1));
			urlPath = L"/" + widen(artPath) + L".png";
		} else {
			cacheName = sanitize(artPath);
			urlPath = L"/image/" + widen(artPath) + L".png";
		}
		std::wstring cacheFile = cacheDir_ + cacheName + L".png";
		int w = 0, h = 0;
		unsigned char* rgba = IconLoadOrFetch(cacheFile,
			[&](std::vector<unsigned char>& b) { return HttpGet(hConnect, urlPath, b); }, &w, &h);
		if (!rgba) continue;
		{
			std::lock_guard<std::mutex> lk(doneMx_);
			doneQ_.push_back(Done{ artPath, w, h, rgba });
		}
	}

	if (hConnect) WinHttpCloseHandle(hConnect);
	if (hSession) WinHttpCloseHandle(hSession);
}
