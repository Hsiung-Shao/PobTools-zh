// Compiled copies of POB's Lua files, so a start does not parse 40 MB of source again.
#pragma once
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

struct lua_State;

// One pack file holds every chunk. A chunk is used only while the source file still has the very
// content it was compiled from; anything that does not add up falls back to the source.
class LuaChunkCache {
public:
	// Same contract as luaL_loadfile. May clear `cacheable` to have its result not kept.
	using Compile = std::function<int(lua_State*, const char* path, bool& cacheable)>;

	~LuaChunkCache();
	// `version` covers all that shapes the bytecode besides the file: the Lua build, source patches.
	void Open(const std::filesystem::path& pack, const std::string& version);
	int Load(lua_State* L, const char* path, const Compile& compile);
	// Writes what was compiled since, if anything. A pack that cannot be written is left as it was.
	void Save();
	void SaveInBackground();
	void Finish(); // before the module goes: a thread cannot be joined while it unloads

private:
	struct Entry {
		uint64_t source = 0, sum = 0, offset = 0;
		uint32_t size = 0;
		std::shared_ptr<const std::string> fresh; // compiled this run, not in the pack yet
	};
	void ReadIndex();
	void Close();
	bool ReadAt(uint64_t offset, uint32_t size, std::string& out) const;

	std::mutex mutex_, saveMutex_;
	std::filesystem::path pack_;
	uint64_t version_ = 0;
	void* file_ = nullptr;
	std::unordered_map<std::string, Entry> entries_; // by the path as given: the chunk name holds it
	std::thread saver_;
};
