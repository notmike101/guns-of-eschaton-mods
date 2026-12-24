// Free-text ground messages for Guns of Eschaton, as a UE4SS C++ mod.
// Status: work in progress — this is a compiling stub with no game hooks.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <cstring>
#include <cstdio>

#include <Mod/CppUserModBase.hpp>

using namespace RC;

namespace {
void log(const char* event) {
    wchar_t path[MAX_PATH];
    DWORD n = ExpandEnvironmentStringsW(L"%LOCALAPPDATA%\\DG\\Saved\\Logs\\FreeTextMessages.log", path, MAX_PATH);
    if (!n || n > MAX_PATH) return;
    HANDLE file = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    DWORD written;
    WriteFile(file, event, static_cast<DWORD>(strlen(event)), &written, nullptr);
    WriteFile(file, "\r\n", 2, &written, nullptr);
    CloseHandle(file);
}
} // namespace

class FreeTextMessages : public CppUserModBase
{
public:
    FreeTextMessages() : CppUserModBase()
    {
        ModName = STR("FreeTextMessages");
        ModVersion = STR("0.1");
        ModDescription = STR("Post ground messages with free-text input instead of only the predefined texts.");
        ModAuthors = STR("notmike101");
        log("FreeTextMessages stub loaded.");
    }
    ~FreeTextMessages() override
    {
    }
    void on_unreal_init() override
    {
    }
};

#define FREE_TEXT_MESSAGES_API __declspec(dllexport)
extern "C"
{
    FREE_TEXT_MESSAGES_API RC::CppUserModBase* start_mod()
    {
        return new FreeTextMessages();
    }

    FREE_TEXT_MESSAGES_API void uninstall_mod(RC::CppUserModBase* mod)
    {
        delete mod;
    }
}
