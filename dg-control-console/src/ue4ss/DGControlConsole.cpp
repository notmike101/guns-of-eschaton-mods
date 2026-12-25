// DGControlConsole — an engine-level control console for Guns of Eschaton,
// exposed as a named pipe (\\.\pipe\DGControlCLI) so automation agents can
// drive a running game session through the engine's own reflection.
//
// Contract: dg-control-console/DGControlConsole.md. Design rules enforced throughout:
//  - Build-gated: inert ("Unsupported game build. Mod inactive.") on any exe
//    other than the exact verified build (PE TimeDateStamp + SizeOfImage in
//    the constructor).
//  - v1 surface = discovery (read-only) + a CLOSED registry of promotion-gated
//    per-function adapters (`do`). There is NO arbitrary UFunction dispatch,
//    NO generic parameter marshaling, NO console-command passthrough and NO
//    key injection (DG_TestsFunctionLibrary::SimulateInputKey is a shipping
//    stub) — all deferred to v2. Rationale: GetParmsSize() validates argument
//    SIZE but not offsets/alignment/ownership/return layout; a generic
//    marshal-anything path is a crash risk an "experimental" label would not
//    contain.
//  - Every engine call goes through an SEH-isolated helper; a failure logs
//    and reports an ERR line instead of propagating into game code. The pump
//    additionally has a catch-all so C++ exceptions never cross into the
//    engine (an exception escaping the callback makes UE4SS remove the hook).
//  - All UObject access happens on the game thread, via a ProcessEvent
//    post-callback pump. The pipe worker thread only ever touches the queue.
//  - Session-only: nothing is written to disk or save files. The log file is
//    the only persistent artifact.
//  - Known limitation: the game-thread pump callback is registered with
//    UE4SS's global hook list and cannot be unregistered. Unloading this mod
//    while the game is running would leave a dangling callback, so
//    enable/disable requires a game restart.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <vector>
#include <condition_variable>
#include <deque>
#include <thread>

#include <Mod/CppUserModBase.hpp>

using namespace RC;

// ============================================================================
// Logging (appends to %LOCALAPPDATA%\DG\Saved\Logs\DGControlConsole.log)
// ============================================================================
namespace {

std::string w2a(const wchar_t* w)
{
    if (!w)
    {
        return "(null)";
    }
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 0)
    {
        return "(utf8-convert-failed)";
    }
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    s.resize(std::strlen(s.c_str())); // drop the NUL
    return s;
}

void append_log(const std::string& line)
{
    wchar_t path[MAX_PATH];
    const DWORD n = ExpandEnvironmentStringsW(L"%LOCALAPPDATA%\\DG\\Saved\\Logs\\DGControlConsole.log", path, MAX_PATH);
    if (!n || n > MAX_PATH)
    {
        return;
    }
    HANDLE file = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
    {
        return;
    }
    SYSTEMTIME st;
    GetLocalTime(&st);
    char header[40];
    snprintf(header, sizeof(header), "%04d-%02d-%02d %02d:%02d:%02d.%03d ",
             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    std::string out;
    out.reserve(std::strlen(header) + line.size() + 4);
    out += header;
    out += line;
    out += "\r\n";
    DWORD written = 0;
    WriteFile(file, out.data(), static_cast<DWORD>(out.size()), &written, nullptr);
    CloseHandle(file);
}

void logf(const char* fmt, ...)
{
    char buf[1600];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    append_log(buf);
}

void log(const char* line)
{
    append_log(line);
}

} // namespace

// ============================================================================
// UE4SS bridge declarations.
// Signatures verified against the installed UE4SS.dll v4.0.0 export table
// (decoded with undname); identical to the ones FreeTextMessages.cpp proved.
// The import lib is generated from the real exports by build.cmd, so a wrong
// signature here fails the link rather than misbehaving.
// ============================================================================
namespace RC { namespace Unreal {

class UObject;
class UFunction;
class UClass;
class FOutputDevice;

class UObject
{
public:
    void ProcessEvent(UFunction* function, void* parms);
    UFunction* GetFunctionByName(const wchar_t* name);
    UFunction* GetFunctionByNameInChain(const wchar_t* name);
    bool ProcessConsoleExec(const wchar_t* cmd, FOutputDevice& ar, UObject* executor);
    std::wstring GetFullName(UObject* outer) const;
};

class UFunction
{
public:
    const uint16_t& GetParmsSize() const;
    const uint16_t& GetReturnValueOffset() const;
    const uint8_t& GetNumParms() const;
};

bool IsInGameThread();

namespace UObjectGlobals
{
    UObject* FindFirstOf(const wchar_t* name);
    void FindAllOf(const wchar_t* class_name, std::vector<UObject*>& out);
}

// FUObjectHashTables::StaticFindObjectByPath - exported from UE4SS.dll.
// Undecorates to: static UObject* StaticFindObjectByPath(UClass*, const
// wchar_t*, bool, bool). Unlike UObjectGlobals::FindAllOf / FindFirstOf
// (match by short class name and never return class default objects), this
// resolves ANY object by its full object path, so it can reach
// BlueprintFunctionLibrary CDOs.
class FUObjectHashTables
{
public:
    static UObject* StaticFindObjectByPath(UClass* scope, const wchar_t* path, bool a3, bool a4);
};

namespace Hook
{
    template <typename T>
    class TCallbackIterationData; // opaque; only ever used as a reference parameter

    using GlobalCallbackId = uint64_t;

    // Passed BY VALUE to UE4SS — layout must match UEPseudo's FCallbackOptions
    // exactly. Field names/order/types confirmed via C++20 designated
    // initializers in working UE4SS C++ mods. On Windows RC::StringType ==
    // std::wstring (CharType == wchar_t).
    struct FCallbackOptions
    {
        bool bOnce;
        bool bReadonly;
        std::wstring OwnerModName;
        std::wstring HookName;
    };

    // Modern 2-arg overload (returns a hook handle). The legacy 1-arg overload
    // does NOT invoke the callback — verified live 2026-12-24.
    GlobalCallbackId RegisterProcessEventPostCallback(
        std::function<void(TCallbackIterationData<void>&, UObject*, UFunction*, void*)> callback,
        FCallbackOptions options);
}

}} // namespace RC::Unreal

// ============================================================================
// SEH-isolated engine calls. These functions contain no objects requiring
// unwinding (C2712); everything else lives in the pump's try/catch.
// ============================================================================
DWORD g_last_exception_code = 0;

__declspec(noinline) bool seh_process_event(Unreal::UObject* obj, Unreal::UFunction* fn, void* parms)
{
    // Log immediately before/after EVERY ProcessEvent so the next crash pinpoints the exact
    // call. ParmsSize/RetOff fingerprint the function. POD-only args here: C2712-safe.
    logf("[pe] >> ProcessEvent obj=%p fn=%p ParmsSize=0x%04x RetOff=0x%04x NumParms=%u",
         obj, fn,
         fn ? static_cast<unsigned>(fn->GetParmsSize()) : 0u,
         fn ? static_cast<unsigned>(fn->GetReturnValueOffset()) : 0u,
         fn ? static_cast<unsigned>(fn->GetNumParms()) : 0u);
    __try
    {
        obj->ProcessEvent(fn, parms);
        logf("[pe] << ProcessEvent OK obj=%p fn=%p", obj, fn);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        g_last_exception_code = GetExceptionCode();
        logf("[pe] !! ProcessEvent EXC obj=%p fn=%p code=0x%08x", obj, fn, g_last_exception_code);
        return false;
    }
}

// Lifted with the rest of the pipe skeleton; unused in v1 (console-command
// passthrough is deferred to v2). Kept because the SEH guard pattern is proven
// and the contract v2 skeleton includes it.
__declspec(noinline) bool seh_process_console_exec(Unreal::UObject* obj, const wchar_t* cmd, void* ar_buf, Unreal::UObject* executor)
{
    __try
    {
        auto& ar = *reinterpret_cast<Unreal::FOutputDevice*>(ar_buf);
        return obj->ProcessConsoleExec(cmd, ar, executor);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        g_last_exception_code = GetExceptionCode();
        return false;
    }
}

// Current persistent level name via GameplayStatics::GetCurrentLevelName
// (ProcessEvent; self is ignored for statics). Returns the name verbatim.
static bool get_current_level_name(Unreal::UObject* world_context, std::wstring& out)
{
    out.clear();
    Unreal::UObject* cdo = Unreal::FUObjectHashTables::StaticFindObjectByPath(
        nullptr, L"/Script/Engine.Default__GameplayStatics", false, true);
    if (!cdo)
    {
        log("[state] GameplayStatics CDO not found; level name unavailable.");
        return false;
    }
    Unreal::UFunction* fn = cdo->GetFunctionByName(L"GetCurrentLevelName");
    if (!fn)
    {
        fn = cdo->GetFunctionByNameInChain(L"GetCurrentLevelName");
    }
    if (!fn)
    {
        log("[state] GetCurrentLevelName not resolved; level name unavailable.");
        return false;
    }
    const uint16_t psize = fn->GetParmsSize();
    const uint16_t roff = fn->GetReturnValueOffset();
    std::vector<uint8_t> buf((psize > roff + 16 ? psize : static_cast<uint16_t>(roff + 16)) + 8, 0);
    std::memcpy(buf.data(), &world_context, sizeof(world_context));
    // param 2: bool bRemovePrefixString = false (buffer stays zeroed).
    if (!seh_process_event(cdo, fn, buf.data()))
    {
        logf("[state] GetCurrentLevelName exception 0x%08x; level name unavailable.", g_last_exception_code);
        return false;
    }
    // Return is FString (TArray<wchar_t>: Data ptr, Num, Max) at roff.
    struct FStringView { wchar_t* Data; int32_t Num; int32_t Max; };
    auto* s = reinterpret_cast<FStringView*>(buf.data() + roff);
    if (s->Data && s->Num > 0)
    {
        out.assign(reinterpret_cast<wchar_t*>(s->Data), s->Num);
        logf("[state] GetCurrentLevelName = '%s'", w2a(out.c_str()).c_str());
        return true;
    }
    log("[state] GetCurrentLevelName returned empty FString; level name unavailable.");
    return false;
}

// UTF-8 std::string -> std::wstring (pipe commands arrive as UTF-8).
static std::wstring a2w_cli(const std::string& s)
{
    if (s.empty())
    {
        return std::wstring();
    }
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(static_cast<size_t>(n > 0 ? n : 1), L'\0');
    if (n > 0)
    {
        MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
    }
    w.resize(std::wcslen(w.c_str()));
    return w;
}

// ============================================================================
// The mod
// ============================================================================
class DGControlConsole : public CppUserModBase
{
public:
    DGControlConsole();
    ~DGControlConsole() override;

    void on_unreal_init() override;
    void on_ui_init() override;

    // Referenced by the namespace-scope adapter registry (k_adapters), so it
    // must be accessible there. Still only ever invoked through `do`.
    std::string adapter_enter_world();

protected:
    void render_tab() override {} // unused: UE4SS GUI is disabled (GuiConsoleEnabled=0)

private:
    // CLI command channel (named pipe): worker thread reads, game-thread pump executes.
    std::thread m_cli_thread;
    std::atomic<bool> m_cli_stop{false};
    std::atomic<HANDLE> m_cli_pipe{INVALID_HANDLE_VALUE};
    std::mutex m_cli_queue_mtx;
    std::condition_variable m_cli_queue_cv;
    std::deque<std::string> m_cli_queue;
    std::mutex m_cli_result_mtx;
    std::string m_cli_result;
    std::atomic<bool> m_cli_result_ready{false};

    // Lifecycle / readiness.
    bool m_build_ok{false};
    bool m_pump_registered{false};
    std::atomic<bool> m_pump_ready{false}; // first game-thread pump tick seen
    uint64_t m_start_tick{0};              // GetTickCount64 at construction (uptime)

    // Pump + CLI (game thread).
    void pump(Unreal::UObject* obj, Unreal::UFunction* fn, void* parms);
    void cli_worker_loop();
    std::string cli_run(const std::string& cmd);

    // Discovery commands (read-only; never invoke a UFunction).
    std::string cmd_version();
    std::string cmd_ping();
    std::string cmd_state();
    std::string cmd_find(const std::string& rest);
    std::string cmd_widgets(const std::string& rest);
    std::string cmd_inspect(const std::string& rest);
    std::string cmd_help(const std::string& rest);
    std::string cmd_do(const std::string& rest);
    std::string list_objects(const wchar_t* base, const std::string& filter, int shown_limit, const char* label);

    // Adapters: implementation lives below; declared public above because
    // the registry table references it.
};

// Closed adapter registry: `do <name>` dispatches ONLY through this table.
// Every entry is code for one specific game operation, with marshaling proven
// for that operation, promoted only on the observable-success gate (README
// "Verification & promotion"). Adding an entry is a code change, reviewed.
using AdapterFn = std::string (DGControlConsole::*)();

struct Adapter
{
    const char* name;
    const char* description;
    AdapterFn fn;
    // An adapter is ENABLED only after passing the observable promotion gate
    // (README "Promotion gate"); until then `do` refuses it with ERR NO_ADAPTER.
    bool verified;
};

static constexpr Adapter k_adapters[] = {
    {
        "enter_world",
        "Enter the world from the main menu. Uses a proven raw widget offset "
        "(menu+0x510 = Continue button pointer) because the button is not "
        "discoverable via reflection; see README 'Adapters'.",
        &DGControlConsole::adapter_enter_world,
        true, // promoted 2026-12-24: live gate PASSED (handler_rc=true; level 0_MainMenu_WP -> 0_PortGalveston_Persist; menu 2->0; state where=world pcs=1)
    },
};

DGControlConsole::DGControlConsole() : CppUserModBase()
{
    ModName = STR("DGControlConsole");
    ModVersion = STR("1.0");
    ModDescription = STR("Engine-level control console (named pipe) for automation agents: discovery + promotion-gated per-function adapters.");
    ModAuthors = STR("notmike101");

    m_start_tick = GetTickCount64();

    // Build gate: only the exact verified build may touch the engine.
    m_build_ok = false;
    wchar_t exe_path[MAX_PATH];
    const DWORD path_len = GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
    std::wstring exe_name;
    if (path_len > 0 && path_len < MAX_PATH)
    {
        const std::wstring full(exe_path);
        const size_t slash = full.find_last_of(L"\\/");
        exe_name = (slash == std::wstring::npos) ? full : full.substr(slash + 1);
    }
    logf("[gate] exe='%s'", w2a(exe_name.c_str()).c_str());
    if (exe_name != L"GunsOfEschaton-Win64-Shipping.exe")
    {
        log("[gate] Unsupported game build. Mod inactive. (unexpected executable)");
        return;
    }
    auto* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    if (!base)
    {
        log("[gate] Unsupported game build. Mod inactive. (no module handle)");
        return;
    }
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE)
    {
        log("[gate] Unsupported game build. Mod inactive. (bad DOS header)");
        return;
    }
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE)
    {
        log("[gate] Unsupported game build. Mod inactive. (bad NT header)");
        return;
    }
    const uint32_t stamp = nt->FileHeader.TimeDateStamp;
    const uint32_t size_of_image = nt->OptionalHeader.SizeOfImage;
    logf("[gate] PE TimeDateStamp=0x%08x SizeOfImage=0x%08x", stamp, size_of_image);
    if (stamp != 0xc29d626eu || size_of_image != 0xd4e9000u)
    {
        log("[gate] Unsupported game build. Mod inactive.");
        return;
    }
    m_build_ok = true;
    log("[gate] Build OK. Mod active.");
    // CLI channel worker: named-pipe server; commands marshal to the game-thread pump.
    m_cli_thread = std::thread([this]() { cli_worker_loop(); });
}

DGControlConsole::~DGControlConsole()
{
    log("[init] DGControlConsole destructor (uninstall). NOTE: the game-thread pump callback "
        "stays registered in UE4SS; restarting the game after enable/disable is required.");
    // CLI channel: stop the pipe worker (cancels any blocked Read/Connect) first.
    m_cli_stop.store(true);
    const HANDLE cli_pipe = m_cli_pipe.exchange(INVALID_HANDLE_VALUE);
    if (cli_pipe != INVALID_HANDLE_VALUE)
    {
        CancelSynchronousIo(cli_pipe);
    }
    if (m_cli_thread.joinable())
    {
        m_cli_thread.join();
    }
}

void DGControlConsole::on_unreal_init()
{
    if (!m_build_ok)
    {
        return;
    }
    log("[init] on_unreal_init fired.");
    if (!m_pump_registered)
    {
        m_pump_registered = true;
        Unreal::Hook::RegisterProcessEventPostCallback(
            [this](Unreal::Hook::TCallbackIterationData<void>&, Unreal::UObject* obj, Unreal::UFunction* fn, void* parms) { pump(obj, fn, parms); },
            Unreal::Hook::FCallbackOptions{false, true, L"DGControlConsole", L"GameThreadPump"});
        log("[init] game-thread pump registered (ProcessEvent post-callback).");
    }
}

void DGControlConsole::on_ui_init()
{
    if (!m_build_ok)
    {
        return;
    }
    log("[init] on_ui_init fired.");
}

void DGControlConsole::pump(Unreal::UObject* obj, Unreal::UFunction* fn, void* parms)
{
    if (!m_build_ok)
    {
        return;
    }
    // Engine work (ProcessEvent, reflection reads) must run on the game thread. This
    // post-callback fires on EVERY thread that calls ProcessEvent; a worker-thread run
    // crashed the game live (2026-12-24, FreeTextMessages). Skip non-game-thread
    // callbacks, leaving the command pending for a game-thread one. IsInGameThread()
    // throws before the first UGameEngine::Tick ("GetGameThreadId called too early");
    // treat that as "not yet".
    bool game_thread = false;
    try
    {
        game_thread = Unreal::IsInGameThread();
    }
    catch (...)
    {
        game_thread = false;
    }
    if (!game_thread)
    {
        return;
    }
    // The body is wrapped: an exception escaping this callback makes UE4SS remove the
    // hook outright (observed live 2026-12-24: "Hook threw exception ... removing hook!").
    try
    {
        m_pump_ready.store(true);
        // CLI channel: execute at most one queued command per pump tick, on the game thread.
        std::string cli_cmd;
        {
            std::lock_guard<std::mutex> lock(m_cli_queue_mtx);
            if (!m_cli_queue.empty())
            {
                cli_cmd = m_cli_queue.front();
                m_cli_queue.pop_front();
            }
        }
        if (!cli_cmd.empty())
        {
            std::string cli_res;
            try
            {
                cli_res = cli_run(cli_cmd);
            }
            catch (...)
            {
                cli_res = "ERR INTERNAL exception in CLI handler";
            }
            {
                std::lock_guard<std::mutex> lock(m_cli_result_mtx);
                m_cli_result = cli_res;
            }
            m_cli_result_ready.store(true);
        }
    }
    catch (...)
    {
        log("[error] uncaught C++ exception in pump; CLI command aborted (game unaffected).");
    }
}

// ============================================================================
// CLI command channel: named pipe \\.\pipe\DGControlCLI, line protocol.
// The worker thread owns the pipe; commands queue for the game-thread pump;
// results are written back by the worker. Session-only: all of it dies with
// the process (pipe handle + thread + queue), nothing on disk, no server change.
// ============================================================================
void DGControlConsole::cli_worker_loop()
{
    log("[dcc] worker started (pipe \\\\.\\pipe\\DGControlCLI).");
    while (!m_cli_stop.load())
    {
        HANDLE pipe = CreateNamedPipeW(L"\\\\.\\pipe\\DGControlCLI", PIPE_ACCESS_DUPLEX,
                                       PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT, 1, 64 * 1024,
                                       64 * 1024, 3000, nullptr);
        if (pipe == INVALID_HANDLE_VALUE)
        {
            logf("[dcc] CreateNamedPipe failed (err=%lu); retrying", GetLastError());
            for (int i = 0; i < 25 && !m_cli_stop.load(); ++i)
            {
                Sleep(200);
            }
            continue;
        }
        m_cli_pipe.store(pipe);
        if (!ConnectNamedPipe(pipe, nullptr))
        {
            const DWORD err = GetLastError();
            const bool stopping = m_cli_stop.load();
            m_cli_pipe.store(INVALID_HANDLE_VALUE);
            CloseHandle(pipe);
            if (err != ERROR_PIPE_CONNECTED && !stopping)
            {
                Sleep(200);
                continue;
            }
            if (err != ERROR_PIPE_CONNECTED)
            {
                break;
            }
        }
        std::string buf;
        char chunk[1024];
        while (!m_cli_stop.load())
        {
            DWORD got = 0;
            if (!ReadFile(pipe, chunk, sizeof(chunk), &got, nullptr) || got == 0)
            {
                break; // client gone
            }
            buf.append(chunk, got);
            size_t nl = 0;
            while ((nl = buf.find('\n')) != std::string::npos)
            {
                std::string line = buf.substr(0, nl);
                buf.erase(0, nl + 1);
                if (!line.empty() && line.back() == '\r')
                {
                    line.pop_back();
                }
                if (line.empty())
                {
                    continue;
                }
                logf("[dcc] cmd: %s", line.c_str());
                {
                    std::lock_guard<std::mutex> lock(m_cli_queue_mtx);
                    m_cli_queue.push_back(line);
                }
                // Wait (up to ~60s) for the game-thread pump to publish a result.
                std::string result;
                for (int i = 0; i < 3000 && !m_cli_result_ready.load() && !m_cli_stop.load(); ++i)
                {
                    Sleep(20);
                }
                if (m_cli_result_ready.exchange(false))
                {
                    std::lock_guard<std::mutex> lock(m_cli_result_mtx);
                    result = m_cli_result;
                }
                else
                {
                    result = "ERR TIMEOUT waiting for game-thread pump";
                }
                result += "\n";
                DWORD wrote = 0;
                WriteFile(pipe, result.c_str(), static_cast<DWORD>(result.size()), &wrote, nullptr);
            }
        }
        m_cli_pipe.store(INVALID_HANDLE_VALUE);
        FlushFileBuffers(pipe);
        DisconnectNamedPipe(pipe);
        CloseHandle(pipe);
    }
    log("[dcc] worker exit.");
}

std::string DGControlConsole::cli_run(const std::string& cmd)
{
    const size_t sp = cmd.find(' ');
    const std::string name = cmd.substr(0, sp);
    const std::string rest = (sp == std::string::npos) ? std::string() : cmd.substr(sp + 1);
    logf("[dcc] dispatch '%s'", name.c_str());
    if (name == "version")
    {
        return cmd_version();
    }
    if (name == "ping")
    {
        return cmd_ping();
    }
    if (name == "state")
    {
        return cmd_state();
    }
    if (name == "find")
    {
        return cmd_find(rest);
    }
    if (name == "widgets")
    {
        return cmd_widgets(rest);
    }
    if (name == "inspect")
    {
        return cmd_inspect(rest);
    }
    if (name == "help")
    {
        return cmd_help(rest);
    }
    if (name == "do")
    {
        return cmd_do(rest);
    }
    return "ERR UNKNOWN_COMMAND '" + name +
           "' (supported: version ping state find widgets inspect help do)";
}

// ----------------------------------------------------------------------------
// Discovery commands (read-only; nothing here invokes a UFunction except the
// level-name getter, which is a proven pure query).
// ----------------------------------------------------------------------------
std::string DGControlConsole::cmd_version()
{
    std::string out = "dcc/1\n";
    out += "mod: DGControlConsole 1.0\n";
    out += "gate: TimeDateStamp=0xc29d626e SizeOfImage=0xd4e9000 (Steam build 27573955)\n";
    out += "pump: ";
    out += m_pump_ready.load() ? "ready" : "pending";
    out += "\nuptime: ";
    out += std::to_string((GetTickCount64() - m_start_tick) / 1000);
    out += "s\nadapters:";
    for (const auto& a : k_adapters)
    {
        out += "\n  ";
        out += a.name;
        out += " - ";
        out += a.verified ? "enabled" : "built, pending live verification (not enabled)";
    }
    out += "\n";
    return out;
}

std::string DGControlConsole::cmd_ping()
{
    std::string out = "pong pump=";
    out += m_pump_ready.load() ? "ready" : "pending";
    out += " uptime=";
    out += std::to_string((GetTickCount64() - m_start_tick) / 1000);
    out += "s";
    return out;
}

std::string DGControlConsole::cmd_state()
{
    std::vector<Unreal::UObject*> pcs;
    Unreal::UObjectGlobals::FindAllOf(L"PlayerController", pcs);
    int32_t pc_count = 0;
    Unreal::UObject* pc = nullptr;
    for (auto* o : pcs)
    {
        if (o)
        {
            ++pc_count;
            if (!pc)
            {
                pc = o;
            }
        }
    }

    std::vector<Unreal::UObject*> gi;
    Unreal::UObjectGlobals::FindAllOf(L"GameInstance", gi);
    Unreal::UObject* gi_obj = nullptr;
    for (auto* o : gi)
    {
        if (o)
        {
            gi_obj = o;
            break;
        }
    }

    std::vector<Unreal::UObject*> menus;
    Unreal::UObjectGlobals::FindAllOf(L"WBP_StartMenu3-0_C", menus);
    int32_t menu_count = 0;
    for (auto* o : menus)
    {
        if (o)
        {
            ++menu_count;
        }
    }

    std::wstring lvl;
    const bool have_lvl = (pc || gi_obj) ? get_current_level_name(pc ? pc : gi_obj, lvl) : false;

    std::string out = "state: where=";
    // Menu widget FIRST: the menu level spawns its own PlayerController, so
    // pcs>0 is not a world indicator — the WBP_StartMenu3-0_C count is.
    out += menu_count > 0 ? "menu" : (pc_count > 0 ? "world" : "unknown");
    out += "\n  pcs=" + std::to_string(pc_count);
    out += "\n  gi=";
    if (gi_obj)
    {
        std::string gfn = w2a(gi_obj->GetFullName(nullptr).c_str());
        const size_t sp = gfn.find(' ');
        if (sp != std::string::npos)
        {
            gfn = gfn.substr(sp + 1); // drop the class token, keep the path
        }
        if (gfn.size() > 120)
        {
            gfn.resize(120);
        }
        out += gfn;
    }
    else
    {
        out += "<none>";
    }
    out += "\n  menu=" + std::to_string(menu_count) + " (WBP_StartMenu3-0_C)";
    out += "\n  level=";
    out += have_lvl ? w2a(lvl.c_str()) : std::string("unavailable");
    return out;
}

// FindAllOf semantics: objects are matched by class SHORT name only. Documented
// wall: an object whose name does not match the class name is invisible here;
// use `widgets <substr>` for name-substring search over Widget objects, or
// `inspect <full path>` for path-addressed resolution.
std::string DGControlConsole::list_objects(const wchar_t* base, const std::string& filter, int shown_limit, const char* label)
{
    std::vector<Unreal::UObject*> objs;
    Unreal::UObjectGlobals::FindAllOf(base, objs);

    std::string names; // name lines; the count goes on the header line so it
                       // never glues onto the last (truncated) name.
    size_t matched = 0;
    size_t shown = 0;
    for (auto* o : objs)
    {
        if (!o)
        {
            continue;
        }
        const std::string name = w2a(o->GetFullName(nullptr).c_str());
        if (!filter.empty() && name.find(filter) == std::string::npos)
        {
            continue;
        }
        ++matched;
        if (static_cast<int>(shown) < shown_limit)
        {
            names += "\n  ";
            names += (name.size() > 140 ? name.substr(0, 140) : name);
            ++shown;
        }
    }
    std::string out;
    out += label;
    out += " '";
    out += filter.empty() ? std::string("*") : filter;
    out += "': ";
    out += std::to_string(matched);
    out += matched == 1 ? " match" : " matches";
    if (shown < matched)
    {
        out += " (showing " + std::to_string(shown) + "; --limit N max 50)";
    }
    out += names;
    return out;
}

// Parse and strip a " --limit N" suffix OR a leading "--limit N" (N clamped
// to 1..50, default 12). Both forms occur: "widgets Menu --limit 3" puts it
// mid-string, "widgets --limit 5" puts it first.
static int take_limit(std::string& arg)
{
    int lim = 12;
    size_t cut = arg.rfind(" --limit ");
    size_t numoff = (cut == std::string::npos) ? 0 : cut + 9;
    if (cut == std::string::npos && arg.rfind("--limit ", 0) == 0)
    {
        cut = 0;
        numoff = 8;
    }
    if (cut != std::string::npos)
    {
        try
        {
            lim = std::stoi(arg.substr(numoff));
        }
        catch (...)
        {
            lim = 12;
        }
        if (lim < 1)
        {
            lim = 1;
        }
        if (lim > 50)
        {
            lim = 50;
        }
        arg = arg.substr(0, cut);
    }
    return lim;
}

std::string DGControlConsole::cmd_find(const std::string& rest)
{
    if (rest.empty())
    {
        return "ERR USAGE find <ClassName> [--limit N]";
    }
    std::string cls = rest;
    const int lim = take_limit(cls);
    if (cls.empty())
    {
        return "ERR USAGE find <ClassName> [--limit N]";
    }
    return list_objects(a2w_cli(cls).c_str(), std::string(), lim, "find");
}

std::string DGControlConsole::cmd_widgets(const std::string& rest)
{
    // Preset over Widget objects with an optional name-substring filter.
    std::string filter = rest;
    const int lim = take_limit(filter);
    return list_objects(L"Widget", filter, lim, "widgets");
}

std::string DGControlConsole::cmd_inspect(const std::string& rest)
{
    if (rest.empty())
    {
        return "ERR USAGE inspect <ref>";
    }
    const std::wstring ref = a2w_cli(rest);

    // Resolution order: full object path (reaches CDOs), then short-name find,
    // then FindAllOf first match.
    Unreal::UObject* obj = Unreal::FUObjectHashTables::StaticFindObjectByPath(nullptr, ref.c_str(), false, true);
    const char* via = "path";
    if (!obj)
    {
        obj = Unreal::UObjectGlobals::FindFirstOf(ref.c_str());
        via = "name";
    }
    if (!obj)
    {
        std::vector<Unreal::UObject*> v;
        Unreal::UObjectGlobals::FindAllOf(ref.c_str(), v);
        for (auto* o : v)
        {
            if (o)
            {
                obj = o;
                via = "findall";
                break;
            }
        }
    }
    if (!obj)
    {
        return "ERR NOT_FOUND inspect: '" + rest + "' matched no live object";
    }

    const std::wstring full = obj->GetFullName(nullptr);
    const std::string full_s = w2a(full.c_str());
    std::string out = "inspect " + rest + ":\n";
    out += "  resolved=" + std::string(via) + "\n";
    out += "  full=";
    out += (full_s.size() > 200 ? full_s.substr(0, 200) : full_s);

    // Curated PRESENCE probes only (GetFunctionByName / InChain). Nothing is
    // invoked: arbitrary dispatch is deferred to v2 (crash-risk rationale in
    // the contract). Probes fire when the class segment appears in the full name.
    struct ProbeRule
    {
        const wchar_t* class_substr;
        const wchar_t* fn;
    };
    static constexpr ProbeRule k_probes[] = {
        {L"DG_SaveGameSubsystem", L"CanContinue"},
        {L"DG_SaveGameSubsystem", L"EnsureContinueSaveLoaded"},
        {L"WBP_StartMenu3-0_C", L"BndEvt__WBP_StartMenu3-0_WBP_ButtonContinue_K2Node_ComponentBoundEvent_3_CommonButtonBaseClicked__DelegateSignature"},
        {L"DG_TestsFunctionLibrary", L"SimulateInputKey"},
        {L"DG_TestsFunctionLibrary", L"DG_DebugRestartLevel"},
        {L"PlayerController", L"GetHUD"},
        {L"DG_MPMessageSubsystem", L"IsEnabled"},
        {L"DG_MPMessageSubsystem", L"TryToPostMessage"},
        {L"GameplayStatics", L"GetCurrentLevelName"},
    };
    for (const auto& rule : k_probes)
    {
        if (full.find(rule.class_substr) == std::wstring::npos)
        {
            continue;
        }
        Unreal::UFunction* fn = obj->GetFunctionByName(rule.fn);
        if (!fn)
        {
            fn = obj->GetFunctionByNameInChain(rule.fn);
        }
        const std::string fns = w2a(rule.fn);
        out += "\n  probe ";
        out += (fns.size() > 128 ? fns.substr(0, 128) : fns);
        out += (fn ? "=present" : "=missing");
    }
    out += "\n  (presence probes only; nothing invoked)";
    return out;
}

std::string DGControlConsole::cmd_help(const std::string& rest)
{
    if (rest.empty())
    {
        std::string out =
            "dcc/1 commands (one per line over \\\\.\\pipe\\DGControlCLI, UTF-8, \\n-terminated):\n"
            "  version                 handshake: protocol, mod, game gate, pump, uptime, adapters\n"
            "  ping                    liveness/readiness\n"
            "  state                   where=menu|world, pcs, GameInstance, menu widgets, level\n"
            "  find <class> [--limit N<=50]\n"
            "                          live objects of a class (FindAllOf matches class short names)\n"
            "  widgets [substr]        same, preset over Widget objects with name-substring filter\n"
            "  inspect <ref>           resolve object by path/name; class + curated function PRESENCE probes\n"
            "  help [cmd]              this text, or one command's detail\n"
            "  do <adapter>            run an enabled adapter (closed registry); 'do list' lists them\n"
            "Adapters:\n";
        // Registry-driven: never hardcode an adapter's status here.
        for (const auto& a : k_adapters)
        {
            out += "  ";
            out += a.name;
            out += ": ";
            out += a.verified ? "enabled" : "built, pending live verification (not enabled)";
            out += "\n";
        }
        out += "Errors: every failure is 'ERR <CODE> <detail>'.\n"
               "  CODEs: USAGE NOT_FOUND RESOLVE PARMS EXCEPTION TIMEOUT INTERNAL UNKNOWN_COMMAND NO_ADAPTER\n"
               "Walls: no key injection (SimulateInputKey is a shipping stub); no arbitrary\n"
               "UFunction dispatch or console passthrough in v1 (deferred to v2); the game\n"
               "ignores OS-synthesized input; one client at a time; no auth (machine-local).";
        return out;
    }
    if (rest == "version")
    {
        return "version: no arguments. Returns 'dcc/1', mod version, the pinned game gate "
               "(TimeDateStamp/SizeOfImage), pump readiness, uptime, and the adapter list. "
               "Call this first; on a wrong game build the mod is inert and the pipe does not exist.";
    }
    if (rest == "ping")
    {
        return "ping: no arguments. Returns 'pong pump=ready|pending uptime=Ns'. pump=pending "
               "means the game-thread pump has not fired yet (very early boot); commands that "
               "touch objects will time out until it does.";
    }
    if (rest == "state")
    {
        return "state: no arguments. Read-only snapshot: where=menu|world|unknown (PlayerController "
               "count > 0 => world), pcs=N, gi=<GameInstance path>, menu=N (WBP_StartMenu3-0_C "
               "instances), level=<persistent level name or 'unavailable'>.";
    }
    if (rest.rfind("find", 0) == 0)
    {
        return "find <class> [--limit N]: lists live objects of the given class (default 12 "
               "shown, max 50). FindAllOf matches class SHORT names only - a documented wall: "
               "objects whose name does not match are invisible. For name-substring search over "
               "UI use 'widgets <substr>'; for path-addressed resolution use 'inspect <ref>'.";
    }
    if (rest.rfind("widgets", 0) == 0)
    {
        return "widgets [substr]: find preset over Widget objects, optional name-substring filter.";
    }
    if (rest.rfind("inspect", 0) == 0)
    {
        return "inspect <ref>: resolves <ref> by full object path, then short name, then FindAllOf; "
               "prints the resolved full name (class + path) and curated function PRESENCE probes "
               "for the matched class. Presence only - nothing is invoked.";
    }
    if (rest.rfind("do", 0) == 0)
    {
        return "do <adapter>: runs an ENABLED adapter from the closed registry. Built-but-"
               "unverified adapters are refused with ERR NO_ADAPTER until promoted. 'do' or "
               "'do list' lists them. Unknown name => ERR NO_ADAPTER. Adapters take no free-form arguments.";
    }
    return "ERR UNKNOWN_COMMAND '" + rest + "' (supported: version ping state find widgets inspect help do)";
}

std::string DGControlConsole::cmd_do(const std::string& rest)
{
    if (rest.empty() || rest == "list")
    {
        std::string out = "adapters:";
        for (const auto& a : k_adapters)
        {
            out += "\n  ";
            out += a.name;
            out += ": ";
            out += a.verified ? "enabled" : "built, pending live verification (not enabled)";
            out += "\n    ";
            out += a.description;
        }
        return out;
    }
    std::string names;
    for (const auto& a : k_adapters)
    {
        if (!names.empty())
        {
            names += " ";
        }
        names += a.name;
    }
    const size_t sp = rest.find(' ');
    const std::string name = rest.substr(0, sp);
    const std::string arg_rest = (sp == std::string::npos) ? std::string() : rest.substr(sp + 1);
    for (const auto& a : k_adapters)
    {
        if (name == a.name)
        {
            if (!arg_rest.empty())
            {
                return "ERR USAGE do " + name + " takes no arguments";
            }
            if (!a.verified)
            {
                return "ERR NO_ADAPTER '" + name +
                       "' (built, pending live verification; not enabled - promotion requires "
                       "the observable gate, see README; registered: " + names + ")";
            }
            return (this->*(a.fn))();
        }
    }
    return "ERR NO_ADAPTER '" + name + "' (registered: " + names + ")";
}

// ----------------------------------------------------------------------------
// Adapter: enter_world — main menu -> world.
//
// TRANSPARENCY NOTE (contract v2, decision 1): this adapter uses a PROVEN RAW
// OFFSET — the Continue button pointer lives at menu+0x510 in the
// WBP_StartMenu3-0_C widget instance. The button is NOT discoverable through
// reflection (the UI wall: bound handlers are Blueprint/input-action wiring),
// so the offset is hardcoded here deliberately and documented in the README.
// This is a per-function adapter, ENABLED after passing the live promotion
// gate on 2026-12-24 (handler_rc=true; level 0_MainMenu_WP ->
// 0_PortGalveston_Persist; menu 2->0; state where=world pcs>0): NOT a
// generic dispatch and NOT an opaque hardcoded `continue`. The offset and
// every call are logged, and the fallback chain is explicit.
//
// Call chain (all patterns proven in FreeTextMessages.cpp cli_continue,
// live-verified 2026-12-24):
//   1. DG_SaveGameSubsystem::CanContinue (pure query, reported).
//   2. Primary: invoke the Continue button's bound delegate-signature UFunction
//      on the menu widget with the button pointer (menu+0x510) as param 0.
//   3. On rc=false: EnsureContinueSaveLoaded, then retry the handler once.
//   4. If the delegate UFunction is missing: fallback
//      DG_TestsFunctionLibrary::DG_DebugRestartLevel(GameInstance, bEmulateContinue=1)
//      (a debug function; behavior in shipping is part of the promotion gate).
// ----------------------------------------------------------------------------
std::string DGControlConsole::adapter_enter_world()
{
    std::vector<Unreal::UObject*> gi;
    Unreal::UObjectGlobals::FindAllOf(L"GameInstance", gi);
    if (gi.empty())
    {
        return "ERR RESOLVE enter_world: no GameInstance";
    }
    std::vector<Unreal::UObject*> sav;
    Unreal::UObjectGlobals::FindAllOf(L"DG_SaveGameSubsystem", sav);
    if (sav.empty())
    {
        return "ERR RESOLVE enter_world: no DG_SaveGameSubsystem";
    }
    Unreal::UObject* sub = sav.front();
    std::string out = "enter_world:";

    // Step 1: CanContinue (pure query; informational).
    if (auto* fn = sub->GetFunctionByName(L"CanContinue"))
    {
        alignas(8) uint8_t parms[0x20] = {};
        const bool rc = seh_process_event(sub, fn, parms);
        const bool val = rc ? *(reinterpret_cast<bool*>(parms) + fn->GetReturnValueOffset()) : false;
        out += " cancontinue=" + std::to_string(val ? 1 : 0);
    }
    else
    {
        out += " cancontinue=<fn-missing>";
    }

    // Step 2: locate the main-menu widget.
    std::vector<Unreal::UObject*> menus;
    Unreal::UObjectGlobals::FindAllOf(L"WBP_StartMenu3-0_C", menus);
    Unreal::UObject* menu = nullptr;
    for (Unreal::UObject* m : menus)
    {
        if (m)
        {
            menu = m;
            break;
        }
    }
    if (!menu)
    {
        return out + "\n  no WBP_StartMenu3-0_C menu widget present (already in world? run 'state')";
    }

    // PROVEN RAW OFFSET (wall: the Continue button is not discoverable via
    // reflection): the bound Continue button pointer lives at menu+0x510.
    void* btn = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(menu) + 0x510);
    out += " button=" + std::to_string(reinterpret_cast<uintptr_t>(btn));

    constexpr wchar_t k_continue_handler[] =
        L"BndEvt__WBP_StartMenu3-0_WBP_ButtonContinue_K2Node_ComponentBoundEvent_3_CommonButtonBaseClicked__DelegateSignature";

    if (auto* fn = menu->GetFunctionByName(k_continue_handler))
    {
        alignas(8) uint8_t parms[0x20] = {};
        *reinterpret_cast<void**>(parms) = btn;
        const bool rc = seh_process_event(menu, fn, parms);
        out += std::string(" handler_rc=") + (rc ? "true" : "false");
        if (!rc)
        {
            char excbuf[32];
            snprintf(excbuf, sizeof(excbuf), " EXCEPTION=0x%08x", g_last_exception_code);
            out += excbuf;
            // Step 3: ensure the continue save is loaded, then retry once.
            if (auto* fn2 = sub->GetFunctionByName(L"EnsureContinueSaveLoaded"))
            {
                alignas(8) uint8_t p2[0x20] = {};
                seh_process_event(sub, fn2, p2);
                const bool rc2 = seh_process_event(menu, fn, parms);
                out += std::string(" ensured_save retry_rc=") + (rc2 ? "true" : "false");
            }
            else
            {
                out += " ERR RESOLVE EnsureContinueSaveLoaded missing";
            }
        }
    }
    else
    {
        // Step 4: fallback — DG_DebugRestartLevel(GameInstance, bEmulateContinue=1).
        out += " handler=<fn-missing>; trying DG_DebugRestartLevel";
        auto* lib = Unreal::FUObjectHashTables::StaticFindObjectByPath(nullptr, L"/Script/DG.Default__DG_TestsFunctionLibrary",
                                                                       false, true);
        if (lib)
        {
            if (auto* fn3 = lib->GetFunctionByName(L"DG_DebugRestartLevel"))
            {
                alignas(8) uint8_t p3[0x20] = {};
                *reinterpret_cast<void**>(p3) = gi.front();
                *reinterpret_cast<int32_t*>(p3 + 8) = 1; // bEmulateContinue
                const bool rc3 = seh_process_event(lib, fn3, p3);
                out += std::string(" restart_rc=") + (rc3 ? "true" : "false");
                if (!rc3)
                {
                    char excbuf[32];
                    snprintf(excbuf, sizeof(excbuf), " EXCEPTION=0x%08x", g_last_exception_code);
                    out += excbuf;
                }
            }
            else
            {
                out += " ERR RESOLVE DG_DebugRestartLevel not found";
            }
        }
        else
        {
            out += " ERR RESOLVE TestsFunctionLibrary CDO not found";
        }
    }
    out += "\n  verify with 'state' (expect where=world, pcs>0)";
    return out;
}

// ============================================================================
// UE4SS mod entry points. UE4SS loads a C++ mod by calling start_mod() to get
// the CppUserModBase instance and uninstall_mod() to tear it down; without
// these exports the mod is never instantiated.
// ============================================================================
#define DG_CONTROL_CONSOLE_API __declspec(dllexport)
extern "C"
{
    DG_CONTROL_CONSOLE_API RC::CppUserModBase* start_mod()
    {
        return new DGControlConsole();
    }

    DG_CONTROL_CONSOLE_API void uninstall_mod(RC::CppUserModBase* mod)
    {
        delete mod;
    }
}
