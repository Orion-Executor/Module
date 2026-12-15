#include "core/autoexec/autoexec.hpp"

#include "core/diagnostics/log.hpp"
#include "core/features/feature_gates.hpp"
#include "core/globals.hpp"
#include "core/module_info.hpp"
#include "core/scheduler/scheduler.hpp"
#include "renderer/ui/ui.hpp"

#include <algorithm>
#include <cctype>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>
#include <vector>

namespace
{
bool IsScriptFile(const std::filesystem::path& Path)
{
    std::string Extension = Path.extension().string();
    std::transform(Extension.begin(), Extension.end(), Extension.begin(),
                   [](unsigned char C) { return static_cast<char>(std::tolower(C)); });
    return Extension == ".txt" || Extension == ".lua" || Extension == ".luau";
}

bool ReadScriptFile(const std::filesystem::path& Path, std::string& OutSource)
{
    std::ifstream File(Path, std::ios::binary);
    if (!File)
        return false;

    OutSource.assign(std::istreambuf_iterator<char>(File), std::istreambuf_iterator<char>());
    if (File.bad())
        return false;

    // Notepad and other Windows editors may save UTF-8 with a BOM; the Luau
    // lexer would treat it as part of the first token.
    if (OutSource.size() >= 3 && static_cast<unsigned char>(OutSource[0]) == 0xEF &&
        static_cast<unsigned char>(OutSource[1]) == 0xBB && static_cast<unsigned char>(OutSource[2]) == 0xBF)
        OutSource.erase(0, 3);

    return !OutSource.empty();
}

std::string PathToUtf8(const std::filesystem::path& Path)
{
    const std::u8string Utf8 = Path.u8string();
    return std::string(reinterpret_cast<const char*>(Utf8.data()), Utf8.size());
}

std::string FileNameForLog(const std::filesystem::path& Path)
{
    return PathToUtf8(Path.filename());
}
} // namespace

void AutoExec::Initialize()
{
    if (Shared::workspace_folder.empty())
        return;

    // The autoexec folder lives next to the workspace folder, e.g.
    // %APPDATA%\Orion\autoexec beside %APPDATA%\Orion\workspace.
    Shared::autoexecute_folder = Shared::workspace_folder.parent_path() / ModuleInfo::AutoExecSubdir;

    std::error_code Ec;
    std::filesystem::create_directories(Shared::autoexecute_folder, Ec);
    if (Ec)
    {
        LOG_ERROR("AutoExec", "Failed to create %s: %s", PathToUtf8(Shared::autoexecute_folder).c_str(),
                  Ec.message().c_str());
        return;
    }

    LOGF("AutoExec", "Watching %s for .txt/.lua/.luau scripts", PathToUtf8(Shared::autoexecute_folder).c_str());
}

std::size_t AutoExec::RunForCurrentGame()
{
    if (Shared::autoexecute_folder.empty() || !FeatureGates::AutoExecEnabled())
        return 0;

    try
    {
        std::error_code Ec;
        if (!std::filesystem::is_directory(Shared::autoexecute_folder, Ec))
        {
            std::filesystem::create_directories(Shared::autoexecute_folder, Ec);
            return 0;
        }

        std::vector<std::filesystem::path> Scripts;
        for (std::filesystem::directory_iterator It(Shared::autoexecute_folder,
                                                    std::filesystem::directory_options::skip_permission_denied, Ec),
             End;
             !Ec && It != End; It.increment(Ec))
        {
            std::error_code EntryError;
            if (!It->is_regular_file(EntryError) || EntryError)
                continue;
            if (IsScriptFile(It->path()))
                Scripts.push_back(It->path());
        }

        if (Ec)
        {
            LOG_WARN("AutoExec", "Failed to scan %s: %s", PathToUtf8(Shared::autoexecute_folder).c_str(),
                     Ec.message().c_str());
            return 0;
        }

        std::sort(Scripts.begin(), Scripts.end(),
                  [](const std::filesystem::path& A, const std::filesystem::path& B)
                  { return A.filename().native() < B.filename().native(); });

        std::size_t Queued = 0;
        for (const std::filesystem::path& ScriptPath : Scripts)
        {
            std::string Source;
            if (!ReadScriptFile(ScriptPath, Source))
            {
                LOG_WARN("AutoExec", "Skipping unreadable or empty script: %s",
                         FileNameForLog(ScriptPath).c_str());
                continue;
            }

            task_scheduler::RequestExecutionSync(std::move(Source));
            ++Queued;
            LOGF("AutoExec", "Queued %s", FileNameForLog(ScriptPath).c_str());
        }

        if (Queued > 0)
        {
            LOGF("AutoExec", "Queued %zu auto-exec script(s) for this game", Queued);
            module::core::graphics::ui::c_ui::queue_toast(
                "AutoExec", std::to_string(Queued) + (Queued == 1 ? " script queued" : " scripts queued"));
        }

        return Queued;
    }
    catch (const std::exception& Exception)
    {
        LOG_ERROR("AutoExec", "Auto-exec failed: %s", Exception.what());
        return 0;
    }
}
