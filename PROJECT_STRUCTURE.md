# Project Structure

## Technology Stack

| Area | Technology |
|---|---|
| PobTools desktop app | C++17, CMake, Dear ImGui, GLFW, ANGLE/OpenGL ES |
| Path of Building engine | C++, LuaJIT |

## Directory Tree

```text
PobTools/
|-- pob-zh-engine/                 PobTools desktop app and translation engine
|   |-- host/                      Launcher, editors, atlas planner, shared UI theme
|   |   `-- data/                  Prebuilt runtime data (translated dictionaries, trees)
|   |       |-- fonts/             Shipped CJK font (installed to Fonts/ beside the exe)
|   |       |-- bridge/            Lua bridge + MCP tool definitions for the headless engine
|   |       `-- atlas_versions/    Per-season atlas tree data
|   |-- engine/                    SimpleGraphic-derived Lua host (+ headless bridge/IPC)
|   |-- translate/                 Runtime translation lookup and hooks
|   |-- ui/                        New interface (Svelte + Vite), hosted via WebView2
|   |-- libs/                      Lua C modules (LZip, Lua-cURLv3, luasocket, luautf8)
|   |-- dep/                       Vendored build dependencies (glm, imgui, compressonator, ...)
|   |-- deps/                      Header-only deps (nlohmann/json)
|   |-- vcpkg-ports/               Overlay ports for vcpkg.json
|   |-- runtime_lua/               Lua files installed into engine/lua
|   |-- win/                       Windows entry point
|   |-- tests/                     Translation / engine integration tests
|   |-- dist/                      Local deployment package (gitignored, except dist/Data dictionaries)
|   |-- ui_*.cpp, *_inject.lua     Upstream SimpleGraphic layout; referenced directly by CMakeLists.txt
|   `-- CMakeLists.txt
`-- docs/                          Install, usage and translation guides
```

Maintainer-only folders (release scripts under `tools/`, the data pipeline under
`pob-zh-engine/tools/`, notes under `docs/notes/` and `docs/analysis/`, release
artifacts under `dist-release/`) are kept local and listed in `.gitignore`.

## Module Descriptions

- `pob-zh-engine/host/ui_theme.*` owns the shared PobTools palette, spacing, component density, semantic button styles, and headless theme invariants.
- `pob-zh-engine/host/launcher_ui.cpp` renders the game launcher and tool entry points.
- `pob-zh-engine/host/launcher_editor.cpp` renders the translation dictionary editor.
- `pob-zh-engine/host/filter_editor.cpp` and `editor_shell.cpp` own the filter editor application shell.
- `pob-zh-engine/host/atlas_planner.cpp` owns the atlas planner window and its canvas/panel layout.
- `pob-zh-engine/host/data/*.json` holds prebuilt runtime data (translated dictionaries, atlas/passive trees) the app loads at runtime.
- `pob-zh-engine/host/data/fonts/` holds the shipped CJK font. `host/data/` is the single source for everything CMake installs beside the exe — editing the copy under the deployment directory is silently reverted by the next `cmake --install`.
- `pob-zh-engine/translate/` owns runtime translation data loading and lookup.

## Documentation

- [README.md](README.md) — overview, download/install for users, build from source. English: [README.en.md](README.en.md).
- [docs/INSTALL.md](docs/INSTALL.md) — end-user install guide. English: [docs/INSTALL.en.md](docs/INSTALL.en.md).
- [docs/USAGE.md](docs/USAGE.md) — feature-by-feature usage guide. English: [docs/USAGE.en.md](docs/USAGE.en.md).
- [docs/TRANSLATING.md](docs/TRANSLATING.md) — how to fix a translation and open a PR. English: [docs/TRANSLATING.en.md](docs/TRANSLATING.en.md).
- [pob-zh-engine/README_PobTools.md](pob-zh-engine/README_PobTools.md) — engine-in-exe architecture.
