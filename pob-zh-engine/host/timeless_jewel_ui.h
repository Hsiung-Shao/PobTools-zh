// Timeless Jewel calculator window: a Vilsol-style search form in
// Traditional Chinese. Standalone GLFW+ImGui window, like the atlas planner.
#pragma once

#include <string>
#include <vector>

// Blocking window; fully creates and tears down its own GLFW/ImGui/GL context.
class IToolPanel;

// As a tab. Caller owns the panel and must Init() it before drawing.
IToolPanel* CreateTimelessJewelPanel();

void ShowTimelessJewel(const std::wstring& exeDir, const std::wstring& locale);

// Highest jewel type the calculator offers.
//
// 7-10 (Tecrod / Ulaman / Kurgal / Amanamu) read PoB's ABYS container, keyed by
// jewel socket, and are exact. 11 (Zorath) reads ABYN, which answers "what does
// THIS passive become" for every passive; which of those apply depends on the
// character's allocated path from the socket to their class start, and PobTools
// has no character. It is offered anyway (user's call), with
// the estimate labelled in the window — the seed's effect on any single passive
// is exact, and its Ascendancy pick is exact and path-independent.
constexpr int kMaxJewelType = 11;

// trade site regions: same API shape and stat ids; only the host, league names
// and console realms differ. Adding a region is one row here plus a
// --tj-realm-check run to confirm its stat ids line up.
struct TradeRealm {
	const char* label;    // UI label (zh-TW)
	const char* host;     // for URL assembly
	const wchar_t* hostW; // for HttpsClient
	bool consoles;        // false => no xbox/sony, the platform row is hidden
	const char* note = nullptr; // optional hint under the region picker (zh-TW)
};
extern const TradeRealm kTradeRealms[];
extern const int kTradeRealmCount;
constexpr int kMaxTradeRealms = 4; // the region Segmented's capacity

// One search cannot carry more than this many seed filters.
constexpr size_t kMaxTradeSeeds = 40;

// The ?q= payload. Language-independent: the same JSON works on every region.
std::string TradeQueryJson(const std::string& tradeStatId, int seed);
std::string TradeQueryJsonMulti(const std::string& tradeStatId, const std::vector<int>& seeds);
// Conqueror "any": one filter per stat id x seed (count >= 1), cut at kMaxTradeSeeds filters.
std::string TradeQueryJsonAny(const std::vector<std::string>& statIds, const std::vector<int>& seeds);
// Seeds one search carries when each seed takes nIds filters.
size_t TradeSeedsPerSearch(size_t nIds);

// A group with more seeds than one search carries is sent a batch per click:
// the [begin, end) slice of its rank-ordered seeds to send now, given where the
// previous search stopped (`next`); past the end it starts over.
struct TradeBatch { size_t begin, end; };
TradeBatch TradeNextBatch(size_t total, size_t next, size_t per = kMaxTradeSeeds);

// Pure URL assembly (no browser launch) so --tj-selftest can assert on it.
// Returns "" when league or query is empty. platform: 0 pc, 1 xbox, 2 sony,
// ignored by regions without consoles.
std::string TradeSearchUrl(int realmIdx, const std::string& league, int platform,
                           const std::string& queryJson);

// Online cross-region check ("--tj-realm-check"): every conqueror the
// calculator can offer must have its pseudo stat id present on every region.
// Needs network, so it is deliberately NOT part of --tj-selftest.
int RunTradeRealmCheck(const std::wstring& exeDir);

// Trade-export choices, remembered across sessions in PobTools/tj_ui.json
// (same tiny-state pattern as AtlasUiState).
struct TjUiState {
	int realm = 0;
	int platform = 0;
	std::string league;
	// the 永恆 / 深淵 mode and each mode's last jewel; Zorath's class start id and Ascendancy disc id
	int lastLegion = 3, lastAbyss = 8;
	bool abyssMode = false;
	int classId = -1;
	std::string asc;
	bool Load(const std::wstring& exeDir);
	bool Save(const std::wstring& exeDir) const;
};

// Debug: render one frame of the passive-tree canvas to pt_render.bmp next to
// the exe, headless ("--pt-render [zoom cx cy]"; zoom<=0 = auto-fit).
int RunPassiveTreeRender(const std::wstring& exeDir, float zoom, float cx, float cy);
