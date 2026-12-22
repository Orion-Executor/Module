# Orion

![banner](@ezanism.gif)

Version `c1f9d027352b4852` supported (thanks again to angek0870 :3)

**Credits:** nil (nildadev), 27km (32mms), vinyx (rqxcq), angek (angek0870), Liveplayer19 (liveplayer19_yt), Emm (EmmMoreno), Skidding HQ, etc.

## Requirements

- **OS:** Windows 10/11 (x64)
- **IDE / Build Tools:** Visual Studio 2022 or 2026 with the **Desktop development with C++** workload
- **Platform Toolset:** `v143` by default (VS 2022, or VS 2026 with v143 installed). VS 2026 users can pass `/p:PlatformToolset=v145` instead.
- **Version:** Set in `src/core/module_info.hpp` (`ORION_VERSION`). `Orion.vcxproj` and `.github/workflows/release.yml` read it from there. Override locally with `/p:OrionVersion=x.y.z`.
- **Windows SDK:** `10.0`
- **C++ Standard:** C++20 (`/std:c++20`)
- **Dependencies:** Everything (`cpr`, `curl`, `imgui`, `ixwebsocket`, `luau`, `mbedtls`, `nlohmann`, `psa`, `tovek`, `zstd`) is vendored under `third_party/`. You do not need vcpkg. Just build it.

## Build

### Visual Studio

1. Open `Orion.sln`.
2. Select **Release** and **x64**.
3. Build the solution (`Ctrl+Shift+B`).

### MSBuild CLI (Developer PowerShell for VS)

```powershell
msbuild Orion.sln /p:Configuration=Release /p:Platform=x64 /m /v:minimal
```

Overrides:

```powershell
# VS 2026 toolset
msbuild Orion.sln /p:Configuration=Release /p:Platform=x64 /p:PlatformToolset=v145 /m /v:minimal

# Custom version (default comes from module_info.hpp)
msbuild Orion.sln /p:Configuration=Release /p:Platform=x64 /p:OrionVersion=1.0.4 /m /v:minimal
```

### Toolset

| Environment | Toolset | Notes |
|---|---|---|
| Default (`Orion.vcxproj`) | `v143` | VS 2022, or VS 2026 Build Tools with v143 installed. CI uses this. |
| Optional | `v145` | VS 2026 Build Tools. Pass `/p:PlatformToolset=v145`. |

### Output

- `build/bin/x64/Release/Module.dll`
- `build/bin/x64/Release/decompiler.exe`

## Diagnostics & logs

- The Output tab supports text search, minimum level filtering (`Debug+`, `Info+`, `Warn+`, `Error+`, `Fatal`), source filtering, copy, and **Export** to a timestamped `.log` file.
- `Logs.log` / `Logs.prev.log` sit next to `Module.dll`, or fall back to `%LOCALAPPDATA%\Orion` when diagnostic logs are enabled. Lifecycle events are written as JSON lines prefixed with `[Event] ` (`Loaded`, `GameInit`, `Reset`, `MCP start`, `MCP stop`, `Update`) with `ts_ms`, `pid`, `event` and `detail`.
- Crash logs in `%LOCALAPPDATA%\Orion\Crashlogs` include the Orion version, target client version/tag, active offset RVAs, a short loaded-module map, registers, exception details, and a module-symbolized stack.

## MCP server (optional)

A local [Model Context Protocol](https://modelcontextprotocol.io) server that lets AI tools like Claude Code use the running client. It is **off by default**. Turn it on in Settings → General → "MCP server".

- Streamable HTTP on `127.0.0.1:38210/mcp` (next free port up to 38229). Loopback only, bearer-token auth.
- The token lives in `%LOCALAPPDATA%\Orion\mcp.token` and rotates once per module process. Token, info, and instance registry files get a current-user-only DACL.
- Requests are rate limited to 120/sec. The last 256 requests (method, tool, outcome, status, duration) are kept in an audit ring and mirrored to the Output log. Read it with `get_mcp_audit`.
- "Copy command" in the settings card copies a ready-made `claude mcp add --transport http ...` command.
- Tools: `execute_luau`, `get_console`, `explorer_get_children`, `explorer_find`, `explorer_get_properties`, `decompile_script`, `get_game_info`, `get_api_manifest`, `set_property`, `set_attributes`, `get_health`, `list_instances`, `get_dispatch_status`, `get_mcp_audit`, `execute_on_instances`.
- Game tools run on the game thread and only respond while a game is loaded. `get_health`, `list_instances`, `get_dispatch_status`, and `get_mcp_audit` work without one.
- `set_property` uses a write whitelist and requires `confirm=true` for sensitive properties. `set_attributes` requires `confirm=true` when replacing existing attributes or using reserved names.
- `get_api_manifest` lists the executor's Luau functions and library tables. `execute_on_instances` dispatches scripts through the multi-instance manager.
