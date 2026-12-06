#include "lua_chunk_cache.h"

#include <cstdio>
#include <cstring>
#include <share.h>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <lua.hpp>

namespace {

constexpr uint32_t kMagic = 0x31434c50; // "PLC1"
struct Head { uint32_t magic, indexSize; uint64_t version, indexSum; };

// Not for adversaries: whoever could edit the pack could edit the .lua files just as well.
uint64_t Hash(const void* data, size_t n)
{
	constexpr uint64_t k = 0x9E3779B97F4A7C15ull;
	const unsigned char* p = (const unsigned char*)data;
	uint64_t a = n * k, b = ~a, w[2];
	const auto mix = [](uint64_t x) { x ^= x >> 32; x *= 0xD6E8FEB86659FD93ull; return x ^ (x >> 32); };
	for (; n >= 16; p += 16, n -= 16) {
		memcpy(w, p, 16);
		a = mix(a ^ w[0]);
		b = mix(b ^ w[1]);
	}
	w[0] = w[1] = 0;
	memcpy(w, p, n);
	a = mix(a ^ w[0]);
	b = mix(b ^ w[1]);
	return mix(a + b * k);
}

template <class T> void Put(std::string& s, T v) { s.append((const char*)&v, sizeof v); }
template <class T> bool Get(const std::string& s, size_t& at, T& v)
{
	if (s.size() - at < sizeof v) return false;
	memcpy(&v, s.data() + at, sizeof v);
	at += sizeof v;
	return true;
}

int Append(lua_State*, const void* p, size_t n, void* out)
{
	((std::string*)out)->append((const char*)p, n);
	return 0;
}

bool ReadSource(const char* path, std::string& out)
{
	FILE* f = fopen(path, "rb"); // relative to the work dir, like luaL_loadfile
	if (!f) return false;
	char buf[65536];
	for (size_t r; (r = fread(buf, 1, sizeof buf, f)) > 0;) out.append(buf, r);
	const bool ok = !ferror(f);
	fclose(f);
	return ok;
}

} // namespace

LuaChunkCache::~LuaChunkCache()
{
	if (saver_.joinable()) saver_.join();
	Close();
}

void LuaChunkCache::Open(const std::filesystem::path& pack, const std::string& version)
{
	if (saver_.joinable()) saver_.join();
	std::lock_guard<std::mutex> lock(mutex_);
	Close();
	entries_.clear();
	pack_ = pack;
	version_ = Hash(version.data(), version.size());
	ReadIndex();
}

void LuaChunkCache::Close()
{
	if (file_) CloseHandle(file_);
	file_ = nullptr;
}

bool LuaChunkCache::ReadAt(uint64_t offset, uint32_t size, std::string& out) const
{
	if (!file_) return false;
	out.resize(size);
	OVERLAPPED at = {};
	at.Offset = (DWORD)offset;
	at.OffsetHigh = (DWORD)(offset >> 32);
	DWORD got = 0;
	return ReadFile(file_, &out[0], size, &got, &at) && got == size;
}

// Entries already there (compiled this run) stay ahead of what the pack says.
void LuaChunkCache::ReadIndex()
{
	HANDLE h = CreateFileW(pack_.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
	                       OPEN_EXISTING, 0, nullptr);
	if (h == INVALID_HANDLE_VALUE) return;
	file_ = h;
	std::string raw, index;
	Head head;
	LARGE_INTEGER size;
	if (GetFileSizeEx(h, &size) && ReadAt(0, sizeof head, raw)) {
		memcpy(&head, raw.data(), sizeof head);
		if (head.magic == kMagic && head.version == version_ &&
		    head.indexSize <= (uint64_t)size.QuadPart &&
		    ReadAt(sizeof head, head.indexSize, index) && Hash(index.data(), index.size()) == head.indexSum) {
			for (size_t at = 0; at < index.size();) {
				uint32_t n;
				Entry e;
				if (!Get(index, at, n) || index.size() - at < n) return;
				std::string path = index.substr(at, n);
				at += n;
				if (!Get(index, at, e.source) || !Get(index, at, e.sum) || !Get(index, at, e.size) ||
				    !Get(index, at, e.offset) || e.offset + e.size > (uint64_t)size.QuadPart)
					return;
				entries_.emplace(std::move(path), std::move(e));
			}
			return;
		}
	}
	Close();
}

int LuaChunkCache::Load(lua_State* L, const char* path, const Compile& compile)
{
	bool cacheable = true;
	std::string source;
	if (!ReadSource(path, source)) return compile(L, path, cacheable); // it reports the error
	const uint64_t sum = Hash(source.data(), source.size());
	{
		std::unique_lock<std::mutex> lock(mutex_);
		auto it = entries_.find(path);
		if (it != entries_.end() && it->second.source == sum) {
			const Entry e = it->second;
			std::string code;
			const bool ok = e.fresh || ReadAt(e.offset, e.size, code);
			lock.unlock();
			const std::string& chunk = e.fresh ? *e.fresh : code;
			if (ok && Hash(chunk.data(), chunk.size()) == e.sum) {
				const int top = lua_gettop(L);
				const std::string name = std::string("@") + path;
				if (luaL_loadbuffer(L, chunk.data(), chunk.size(), name.c_str()) == 0) return 0;
				lua_settop(L, top);
			}
		}
	}
	const int err = compile(L, path, cacheable);
	if (err || !cacheable) return err;
	auto code = std::make_shared<std::string>();
	if ((lua_dump)(L, Append, code.get()) != 0) return err;
	Entry e;
	e.source = sum;
	e.sum = Hash(code->data(), code->size());
	e.size = (uint32_t)code->size();
	e.fresh = std::move(code);
	std::lock_guard<std::mutex> lock(mutex_);
	entries_[path] = std::move(e);
	return err;
}

void LuaChunkCache::Save()
{
	std::lock_guard<std::mutex> saving(saveMutex_);
	std::unordered_map<std::string, Entry> all;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		bool dirty = false;
		for (auto& e : entries_) dirty |= (bool)e.second.fresh;
		if (!dirty) return;
		all = entries_;
	}
	const std::filesystem::path tmp = pack_.wstring() + L".tmp";
	std::error_code ec;
	std::filesystem::create_directories(pack_.parent_path(), ec);
	uint64_t at = sizeof(Head);
	for (auto& e : all) at += e.first.size() + 4 + 8 + 8 + 4 + 8;
	std::string index, code;
	for (auto& e : all) {
		Put(index, (uint32_t)e.first.size());
		index += e.first;
		Put(index, e.second.source);
		Put(index, e.second.sum);
		Put(index, e.second.size);
		Put(index, at);
		at += e.second.size;
	}
	const Head head = { kMagic, (uint32_t)index.size(), version_, Hash(index.data(), index.size()) };
	FILE* f = _wfsopen(tmp.c_str(), L"wb", _SH_DENYRW);
	if (!f) return; // not writable, or another POB is writing it right now
	bool ok = fwrite(&head, sizeof head, 1, f) == 1 && fwrite(index.data(), 1, index.size(), f) == index.size();
	for (auto& e : all) {
		if (!ok) break;
		const std::string* chunk = e.second.fresh.get();
		if (!chunk) {
			// file_ only changes below, under saveMutex_, or in Open(), which waits for this thread
			ok = ReadAt(e.second.offset, e.second.size, code);
			chunk = &code;
		}
		ok = ok && fwrite(chunk->data(), 1, chunk->size(), f) == chunk->size();
	}
	ok = fclose(f) == 0 && ok;
	if (ok) {
		std::lock_guard<std::mutex> lock(mutex_);
		Close();
		ok = MoveFileExW(tmp.c_str(), pack_.c_str(), MOVEFILE_REPLACE_EXISTING);
		for (auto it = entries_.begin(); it != entries_.end();) {
			// Drop what the pack now holds; keep what was compiled meanwhile.
			const auto was = all.find(it->first);
			const bool saved = was != all.end() && was->second.fresh == it->second.fresh;
			it = (ok ? saved : !it->second.fresh) ? entries_.erase(it) : std::next(it);
		}
		ReadIndex();
	}
	if (!ok) DeleteFileW(tmp.c_str());
}

void LuaChunkCache::SaveInBackground()
{
	if (saver_.joinable()) saver_.join();
	saver_ = std::thread([this] { Save(); });
}

void LuaChunkCache::Finish()
{
	if (saver_.joinable()) saver_.join();
	Save();
}
