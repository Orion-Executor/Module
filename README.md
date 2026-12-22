![banner](@ezanism.gif)

version-c1f9d027352b4852 supported (thanks again again to angek0870 :3)

credit : nil(nildadev), 27km(32mms), vinyx(rqxcq), angek(angek0870), Liveplayer19(liveplayer19_yt) and skidding hq server and etc and more and more

## Requirements

- **OS:** Windows 10 / 11 (x64)
- **IDE / Build Tools:** Visual Studio 2022 or 2026 (with **Desktop development with C++** workload)
- **Platform Toolset:** `v145` (default in `Orion.vcxproj`) or `v143` (VS 2022)
- **Windows SDK:** `10.0`
- **C++ Standard:** C++20 (`/std:c++20`)
- **Dependencies:** All third-party libraries (`cpr`, `curl`, `imgui`, `ixwebsocket`, `luau`, `mbedtls`, `nlohmann`, `psa`, `tovek`, `zstd`) are already vendored under `third_party/` — no separate `vcpkg` install needed.

## Build

### Visual Studio
1. Open `Orion.sln`.
2. Select configuration **`Release`** and platform **`x64`**.
3. Build the solution (`Ctrl+Shift+B`).

### MSBuild CLI (Developer PowerShell for VS)
```powershell
msbuild Orion.sln /p:Configuration=Release /p:Platform=x64 /m /v:minimal
```

If building with Visual Studio 2022 (`v143` toolset) or overriding the embedded version:
```powershell
msbuild Orion.sln /p:Configuration=Release /p:Platform=x64 /p:PlatformToolset=v143 /p:OrionVersion=1.0.4 /m /v:minimal
```

### Output
- `build/bin/x64/Release/Module.dll`
- `build/bin/x64/Release/decompiler.exe`

## MCP server (optional)

A local [Model Context Protocol](https://modelcontextprotocol.io) server lets AI tools such as Claude Code use the running client. It is **off by default**; turn it on in Settings → General → "MCP server".

- Streamable HTTP on `127.0.0.1:38210/mcp` (next free port up to 38229), loopback only, bearer-token auth. The token lives in `%LOCALAPPDATA%\Orion\mcp.token`.
- "Copy command" in the same settings card copies a ready-made `claude mcp add --transport http ...` command.
- Tools: `execute_luau`, `get_console`, `explorer_get_children`, `explorer_find`, `explorer_get_properties`, `decompile_script`, `get_game_info`, `get_api_manifest`, `get_health`, `list_instances`, `get_dispatch_status`, `execute_on_instances`. Game tools run on the game thread and only answer while a game is loaded; `get_health`, `list_instances` and `get_dispatch_status` work without one. `get_api_manifest` lists the executor's Lua functions and library tables, and `execute_on_instances` dispatches scripts through the multi-instance manager.
