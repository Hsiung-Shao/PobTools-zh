// PobTools application self-updater.
//
// TWO INDEPENDENT LINES, because the程式 and the翻譯資料 are maintained by
// different people on different schedules (v0.19.0 onwards):
//
//   App 線   — GET releases/latest, semver tags "v0.19.0". The asset taken is
//       PobTools-update-<ver>.zip: the full app WITHOUT the dictionaries. The
//       launcher shows an update prompt; on click it is downloaded, verified,
//       extracted to a staging dir, and the main thread swaps the install
//       (rename-trick for the running exe) and relaunches. EVERY version bump
//       prompts — the old "patch bump = silent data-only release" rule is gone,
//       because applying anything now means renaming pob-zh.exe and engine\*
//       and restarting the process, which must never happen unasked.
//       Since v1.4.0 there is exactly one exception, and it is opt-in: with
//       「啟動後自動安裝新版本」 turned on the launcher presses that button for
//       the user, but only in the moment where a restart costs nothing — see
//       ShouldAutoApplyApp below for the gate. Every other path still waits for
//       a click.
//
//   Data 線  — GET /releases?per_page=100 and pick the highest "data-<n>"
//       sequence. Those releases are ALWAYS marked prerelease, so they can
//       never occupy releases/latest — an老客戶端 that fetched "data-7" would
//       fail parse_semver and go permanently silent. The asset is
//       PobTools-DataV2-<n>.zip (PobTools-Data-<n>.zip before 1.8.2), dictionaries only, applied to Data\ in place
//       (engine picks it up on next start / F3 reload). This line is allowed
//       to fail: no translations update is not a reason to stop shipping
//       program updates.
//
// The local truths are likewise two: the app version is always the
// compile-time POBTOOLS_VERSION_STRING, and the data version is the stamp
// inside Data\translations_version.json (which travels INSIDE both the full
// zip and the data pack, so unzipping a pack by hand also moves the stamp).
// PobTools\update_state.json is informational only — a corrupt or tampered
// state file can never cause a downgrade or a silent redownload loop.
//
// Same worker/cmdQ/Poll skeleton as AtlasUpdater (atlas_update.h).
#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

enum class AppUpdatePhase {
	Idle,            // nothing to report
	Checking,        // querying releases/latest
	UpToDate,        // check finished: this build is current
	TransUpdating,   // translation pack: download + verify + apply (automatic)
	TransDone,       // translation pack applied; informational notice
	TransAvailable,  // new translation data exists but automatic updates are off
	                 // -- reporting "up to date" here would be a lie, and the user
	                 // needs somewhere to apply it from
	AppAvailable,    // newer app release; waiting for the user to click update
	AppDownloading,  // fetching the full app zip
	AppStaging,      // extract + validate into the staging dir
	AppReadyToApply, // stage ready; main thread must swap + relaunch
	Error,
};

class AppUpdater {
public:
	~AppUpdater() { Shutdown(); }          // stack-friendly: never leaves a joinable worker
	void Init(const std::wstring& exeDir); // loads PobTools\update_state.json, starts the worker
	void Shutdown();                       // cancels any transfer and joins the worker

	// Main thread. Queues a version check; without force it is throttled to
	// once per day (persisted in update_state.json).
	// Why the check is happening, which decides two things at once: whether the
	// daily throttle applies, and whether a FAILURE is allowed to be silent.
	//
	// Silence is right for Background -- the network comes back on its own and
	// nobody asked. It is wrong for UserAsked: v0.27.0 shipped with both cases
	// going through the same quiet path, so pressing "check for updates" with a
	// rate-limited GitHub put the button back exactly as it was and the user had
	// no way to tell a failure from "already up to date".
	enum class CheckReason { Background, UserAsked };
	void RequestCheck(CheckReason reason);

	// Main thread. Valid in AppAvailable/Error: downloads + stages the app zip.
	void StartAppUpdate();

	// Main thread. Whether an update may replace the translation dictionaries.
	// Off is for someone editing translations themselves: the dictionaries are
	// replaced wholesale, so an automatic patch-level update silently discards
	// every edit made through the translation editor. Gating the BUTTON is not
	// enough -- the worker applies translation packs on its own schedule with
	// nobody pressing anything, so the gate has to be here.
	void SetTranslationUpdates(bool on) { transUpdates_.store(on); }

	// Main thread. The beta line: the app check reads the release LIST and takes
	// the highest version of any kind, instead of releases/latest (which GitHub
	// defines as the newest release that is neither draft nor prerelease). That
	// definition is what keeps a beta invisible to everybody else -- no client
	// change was needed for the stable line, and none is possible for the ones
	// already installed. Like SetTranslationUpdates this gates the WORKER, not a
	// button: the check runs on its own schedule.
	// ⚠ The data line is untouched; both channels share the same data-<n>.
	void SetBetaChannel(bool on) { betaChannel_.store(on); }

	// Main thread. Valid in TransAvailable: apply the pending translation pack
	// once, regardless of the setting above. Turning the setting off must not mean
	// "you can never have new translations again".
	void StartTranslationUpdate();

	struct Status {
		// ONE phase for two lines, App 線 winning. Splitting it would mean two
		// widgets in a header that has room for one; the precedence is safe
		// because the Data 線 either applied silently (nothing to show) or is
		// re-offered on the next check, whereas a missed app prompt is a user
		// stuck on an old build. See doCheck for where the two meet.
		AppUpdatePhase phase = AppUpdatePhase::Idle;
		std::string localVer;               // compile-time app version (constant)
		std::string latestAppVer;           // remote app version "0.19.0", once known
		std::string localDataVer;           // Data\translations_version.json ("data-3"), "" = unstamped
		std::string latestDataVer;          // remote data tag "data-3", once known
		std::string message;                // UTF-8 progress / result / error text
		unsigned long long bytesDone = 0, bytesTotal = 0; // app download progress
		bool appIsBack = false;             // AppAvailable offers an OLDER stable release (leaving the beta)
		bool applyPending = false;          // AppReadyToApply: stageDir is valid
		std::wstring stageDir;
	};
	Status Poll();     // main thread, each frame: snapshot
	void AckNotice();  // main thread: dismiss TransDone/UpToDate/Error back to Idle

	// Main thread. Suspends all update work while a POB is running: applying an
	// app update renames pob-zh.exe and engine\* out of the way, and the same
	// check also downloads translation packs straight over Data\*.json. Disabling
	// the button is not enough — the worker does the translation update on its
	// own schedule, with nobody pressing anything.
	void SetHold(bool on) { hold_.store(on); }

private:
	friend int RunAppUpdateCli(const std::wstring& exeDir, bool checkOnly, bool allowBack);
	friend int RunAppFetchTest(const std::wstring& exeDir);
	friend int RunAppUpdateSelfTest(const std::wstring& exeDir);

	enum class Cmd { Check, CheckLoud, UpdateApp, UpdateTranslations };

	// 一個 release 上那份「經過簽章的資產清單」。manifest 本身是普通的 JSON,
	// 信任來自旁邊那個分離式簽章 —— 而簽章是用**編進 exe 的公鑰**驗的,不是用
	// GitHub 上的任何東西。這就是整個機制的重點:信任根在使用者的磁碟上,不在
	// 那個可能被入侵的帳號上。
	struct SignedManifestRef {
		std::string url;    // PobTools-manifest-<tag>.json
		std::string sigUrl; // PobTools-manifest-<tag>.json.sig
		std::string tag;    // 這份 manifest 必須自稱屬於哪個 tag(擋移花接木)
		bool has() const { return !url.empty() && !sigUrl.empty() && !tag.empty(); }
	};

	// The two lines never share a field. They used to (a single `ver`), and that
	// single field fed the UI label, the apply tag written to update_state.json
	// and the download cache directory at once — so a data tag arriving second
	// would have been recorded as the installed app version.
	struct RemoteRelease {
		// App 線 (releases/latest)
		std::string appVer;                // "0.19.0" (tag without the leading v)
		std::string appUrl, appSha;        // browser_download_url + sha256 hex (may be empty)
		std::string appName;               // 資產檔名 — manifest 是按檔名對接的
		SignedManifestRef appManifest;
		bool hasApp = false;
		// Only the beta line can ever see one, and only so the prompt can say so:
		// "new version available" for a test build is a half-truth.
		bool appPrerelease = false;
		long long appOrder = 0;            // AppVerKey's 4th field for appVer
		long long localOrder = 0;          // beta line: this build's own tag's order, 0 = not on the list
		// Data 線 (highest data-<n> among /releases)
		std::string dataTag;               // "data-3" verbatim — NOT a semver
		long long   dataSeq = -1;          // 3; -1 = none found
		std::string dataUrl, dataSha;
		std::string dataName;
		SignedManifestRef dataManifest;
		bool hasData = false;
	};

	void workerLoop();
	bool doCheck(std::string* err, bool userAsked = false); // worker
	bool fetchAppRelease(RemoteRelease* rel, std::string* err);  // worker: releases/latest, or the list on the beta line
	bool fetchDataRelease(RemoteRelease* rel, std::string* err); // worker: /releases scan
	bool doUpdateTranslations(std::string* err); // worker (invoked from doCheck)
	bool doUpdateApp(std::string* err);        // worker

	// worker。下載 manifest + 簽章、用內嵌公鑰驗簽、確認 manifest 自稱的 tag 就是
	// 這個 release,然後回傳 assetName 那一項的預期 sha256 與大小。
	//
	// 為什麼在「要下載了」才做,而不是在 doCheck 就做:一次什麼都沒發現的例行
	// 檢查不該多兩個請求。代價是缺簽章的 release 仍會提示更新、按下去才失敗 ——
	// 這是刻意的,因為反過來(靜默不提示)會讓使用者以為自己已是最新版。
	bool resolveSignedAsset(const SignedManifestRef& ref, const std::string& assetName,
	                        const std::string& apiDigest, std::string* shaOut,
	                        unsigned long long* sizeOut, std::string* err,
	                        std::string* minAppOut = nullptr);

	// sha256hex 為必填。以前它可以是空字串(代表 GitHub 沒給 digest 就不驗),
	// 那條路已經移除 —— 「驗不了就照裝」不是降級,是把防護整個關掉。
	// expectedSize 為 0 時不檢查大小(只有 manifest 本身這種還沒有已知大小的
	// 小檔會走到)。
	bool downloadAsset(const std::string& url, const std::string& sha256hex,
	                   unsigned long long expectedSize,
	                   std::vector<unsigned char>* out, std::string* err, bool reportBytes);
	void loadState();
	void saveState();
	void setPhase(AppUpdatePhase p, const std::string& msg);

	std::wstring exeDir_;
	std::thread worker_;
	std::atomic<bool> stop_{ false };
	std::atomic<bool> hold_{ false };           // see SetHold
	std::atomic<bool> transUpdates_{ true };    // see SetTranslationUpdates
	std::atomic<bool> betaChannel_{ false };    // see SetBetaChannel
	bool appOffered_ = false;                   // worker only: the last check put an app release on offer
	std::atomic<bool> seenNewerApp_{ false };   // see SeenNewerApp; read by RequestCheck on the main thread

	std::mutex cmdMx_;
	std::condition_variable cmdCv_;
	std::deque<Cmd> cmdQ_;

	std::mutex stMx_;
	Status st_;

	// state record (worker-thread only after Init)
	std::string appliedTrans_, appliedApp_, latestSeen_;
	std::atomic<long long> lastCheckUtc_{ 0 };
	RemoteRelease latest_;
};

// What the two lines decided, as one pure function so the self test can drive
// every combination — including "both at once", which is the case the old
// if/else-if silently dropped. remoteApp/localApp are parsed semvers;
// remoteDataSeq/localDataSeq are the "data-<n>" sequence numbers (-1 = none).
// autoData is the 自動更新翻譯資料 setting.
struct UpdatePlan {
	bool promptApp = false;    // an app release to offer exists and has an update asset
	bool appIsBack = false;    // ...and it is OLDER than this build (back to stable)
	bool applyDataNow = false; // newer data release + the setting says yes
	bool offerData = false;    // newer data release + the setting says no
};
// allowBack: the user asked for this check with the beta line off. Only then is
// an older stable release offered -- a background check never walks a build
// backwards (a dev build is always "newer than stable").
// (major, minor, patch, order): order is 0 for a stable release and the GitHub
// published_at (yyyymmddhhmmss) for a "X.Y.Z-beta-<hash>" one, so a beta sorts
// after the stable release it follows and before the next one.
using AppVerKey = std::tuple<int, int, int, long long>;
UpdatePlan PlanUpdates(bool hasAppAsset, AppVerKey remoteApp, AppVerKey localApp,
                       bool hasDataAsset, long long remoteDataSeq, long long localDataSeq,
                       bool autoData, bool allowBack = false);

// Should the launcher press its own update button?
//
// PlanUpdates deliberately never applies an app release without a click, because
// doing so closes the program in front of the user. This function is the one
// place that exception is allowed, and it is narrow on purpose: the setting is
// off by default, and even when it is on the only moment we take is the one
// where nothing can be lost -- the launcher has just started, the user has not
// pressed launch or opened a tool yet, and no POB is holding engine\*.dll.
//
// It is a pure function so the self test can drive every combination. The same
// logic living inside the frame loop would have no test able to reach it, which
// is the lesson the PlanUpdates matrix (T4) was written for.
struct AutoApplyInputs {
	bool settingOn = false;        // 啟動後自動安裝新版本
	AppUpdatePhase phase = AppUpdatePhase::Idle;
	bool pobBusy = false;          // a POB is running: engine\* cannot be swapped
	bool anythingLaunched = false; // this launcher session has started POB or a tool
	bool alreadyTried = false;     // one shot per process; see below
	bool isBack = false;           // the offer is a downgrade: always needs a click
};
// alreadyTried exists because a failed apply returns to the launcher with the
// updater re-Init'ed. Without the latch that would download, fail, and download
// again forever -- the same loop Init's Status reset is there to prevent.
bool ShouldAutoApplyApp(const AutoApplyInputs& in);

// An apply request (the button, or "retry" on an error banner) must turn into a
// fresh check when nothing is on offer, or when a back-to-stable offer is still
// on screen after the beta line was switched on again.
bool MustRecheckBeforeApply(bool appOffered, bool offerIsBack, bool betaOn);

// The last successful check saw an app release newer than this build (issue #18):
// a background check must not be throttled then. Otherwise a download that failed
// (network dropped) leaves the offer recorded as "checked today", and the next
// launch shows no update for 24 hours.
bool SeenNewerApp(const std::string& latestSeen, const std::string& localVer);

// "data-3" -> 3. False for anything else, including "v0.19.0" and "data-" — the
// Data 線 must never mistake an app tag for a data tag.
bool ParseDataTagSeq(const std::string& tag, long long* seq);

// Is `rel` -- a path relative to the install root, backslash separated -- part of
// the translation data? This is THE boundary between the two release lines: what
// this returns true for lives in PobTools-DataV2-<n>.zip and nowhere else, what it
// returns false for lives in PobTools-update-<ver>.zip and nowhere else.
//
// ⚠ THE SAFETY DIRECTION FLIPPED IN v0.19.0. While the app zip still carried the
// dictionaries, forgetting to list a data file here merely meant it kept being
// updated. Now a data file this function does not recognise is packed into the
// APP zip, and every app update overwrites the translator's copy of it. So the
// packaging script asserts coverage in both directions instead of trusting this
// list: --translation-data-list walks a staged tree through this very function
// (never a hardcoded list, so a translator adding Data\poe1\ko\ is covered for
// free), and packaging additionally asserts that every single file under
// Data\{poe1,poe2,launcher}\ came back true.
bool IsTranslationDataRel(const std::wstring& rel);

// Everything a data-<n> pack may carry: the translation data above plus the new
// interface's bridge (Data\bridge\<name>.lua, one level, .lua only). The bridge
// is code, but code that only calls into POB, and the reason it rides the data
// line is the same reason the dictionaries do: POB's weekly beta can break it,
// and a fix should not need an app release. Nothing else -- no other .lua, no
// .dll anywhere -- is accepted, and a pack that carries anything else is refused
// as a whole (ValidateDataPackStage), because one stray file means the pack is
// not what it claims to be.
bool IsDataPackRel(const std::wstring& rel);
// The staged (extracted) pack: false with the first offending path in `offending`.
bool ValidateDataPackStage(const std::wstring& stage, std::wstring* offending);

// The installed translation-data stamp: the "data-<n>" tag inside
// <exeDir>Data\translations_version.json, or "" when the file is absent or
// unreadable. The stamp travels inside the packs themselves rather than being
// recorded in update_state.json, for three reasons: a fresh install has no
// update_state.json at all (PobTools\ is excluded from the zips) and would
// otherwise redownload the identical 4.4MB on first launch; the stamp and the
// content are swapped by the same apply_content_two_pass, so "content moved but
// state did not" cannot happen; and a translator who unzips a pack by hand — the
// real workflow once the data is externally maintained — moves the stamp too.
std::string ReadLocalDataVersion(const std::wstring& exeDir);

// Main thread, launcher window already closed. Swaps the staged install into
// exeDir (content files two-pass .new/rename; exe + engine DLLs backed up to
// *.old first, rolled back on any failure) and optionally spawns the new exe.
// Returns 0 on success; fills *errOut otherwise. tag is recorded in
// update_state.json (informational).
//
// includeTranslations=false leaves every IsTranslationDataRel file alone, so an
// app update can be taken without losing edited dictionaries. The exe and
// engine\* are swapped either way -- only the dictionaries are held back.
//
// ⚠ Since v0.19.0 the app pack carries no dictionaries at all, so on the normal
// path this gate skips nothing. It is KEPT because it is the last line of
// defence for the two cases where the pack does contain them: someone pointed at
// the full PobTools-<ver>.zip (a rollback, or a hand-run --app-update against an
// older release), and a packaging bug that let a dictionary leak into the app
// zip. The self test asserts both directions on real files for that reason.
int ApplyStagedAppUpdateAndRelaunch(const std::wstring& exeDir, const std::wstring& stageDir,
                                    const std::string& tag, bool relaunch, std::string* errOut,
                                    bool includeTranslations = true);

// Every-start best-effort cleanup: deletes *.old leftovers and the download
// cache from a previous swap. Safe to call unconditionally.
void CleanupAppUpdateLeftovers(const std::wstring& exeDir);
// Delete (or rename to *.old when loaded) every DLL in the install root that
// also exists in engine\\ -- stray copies the exe would load instead of
// engine\\'s. Returns how many were taken out. Called by the cleanup above.
int RemoveStrayRootDlls(const std::wstring& exeDir);

// "pob-zh.exe --app-update" (checkOnly=false) / "--app-update-check" (true):
// headless check (+ translation catch-up + app stage/swap, without relaunch).
// Ignores the daily throttle. Prints and logs to PobTools\app_update_log.txt.
// allowBack (hidden "--allow-back"): behave like a check the user asked for, so
// a beta-off install is offered the older stable release. For verification.
int RunAppUpdateCli(const std::wstring& exeDir, bool checkOnly, bool allowBack = false);

// "pob-zh.exe --update-source [outFile]": reports the GitHub repo this binary
// checks for updates, and nothing else. Exists so packaging can ASSERT it -- the
// repo is a compile-time define (POBTOOLS_UPDATE_REPO) precisely so a test build
// can point somewhere harmless, and the failure mode of that convenience is
// shipping the test build to everyone. A binary cannot be asked what it was
// compiled with in any other way, and "I'm sure I rebuilt it" is not an assertion.
//
// ⚠ With outFile the answer also lands in a file, and THAT is the channel to
// judge on: pob-zh.exe is a GUI-subsystem program, so the AttachConsole'd printf
// reaches the parent console rather than a caller's redirected pipe -- a script
// reading stdout gets an empty string and compares it with great confidence.
int RunUpdateSourceCli(const std::wstring& outFile);

// "pob-zh.exe --app-fetch-test": one-time redirect verification — downloads
// the latest data pack (github.com 302s to objects.githubusercontent.com) and
// reports the sha256 result. Applies nothing.
int RunAppFetchTest(const std::wstring& exeDir);

// "pob-zh.exe --translation-data-list <dir> [outFile]": maintainer/packaging.
// Walks <dir> and prints every relative path IsTranslationDataRel() accepts, one
// per line, backslash separated, sorted. With outFile it also writes the same
// text as BOM-less UTF-8 with LF endings — PowerShell 5.1 decodes a native
// program's stdout through the console code page (Big5 here), so the file is the
// only lossless channel for a path that is not pure ASCII.
//
// Walking rather than printing a fixed list is the whole point: it is the same
// predicate the updater uses, applied to the tree actually being packaged, so a
// translator who adds Data\poe1\ko\ needs no packaging change. Exit 1 when the
// directory is missing or nothing matched (an empty data pack must not be able
// to sail through packaging as a success).
int RunTranslationDataList(const std::wstring& dir, const std::wstring& outFile);

// "pob-zh.exe --app-update-selftest": offline tests (zip extraction incl.
// backslash entries and zip-slip, sha256 vector, policy matrix, state I/O,
// staged swap + rollback). Report: PobTools\app_update_selftest.txt; 0 = all pass.
int RunAppUpdateSelfTest(const std::wstring& exeDir);

// Concatenation of every CJK literal the updater can surface in
// Status.message; the launcher feeds it to the glyph-range builder so
// dynamic updater messages never render as tofu.
//
// GENERATED from PT_UPD_MSGS in app_update.cpp plus PT_GITHUB_ERRORS in
// github_token.h -- do not hand-edit, and
// do not add a message by typing a literal at the setPhase call site. Two checks
// hold this up and BOTH are needed:
//   --font-coverage-selftest  : can every shipped font draw what is in the seed?
//   --app-update-selftest T13 : is everything the updater says in the seed?
// Only the first existed until v0.19.0, which is why phrases that were never
// seeded at all (v0.18.0 shipped two) sailed past a green selftest -- the
// characters it would have objected to were never handed to it.
extern const char* kAppUpdateGlyphSeed;
