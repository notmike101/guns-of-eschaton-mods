// Free-text ground messages for Guns of Eschaton, as a UE4SS C++ mod.
// Design doc: INVESTIGATION.md (repo root).
//
// Safety rules enforced throughout:
//  - Build-gated: inert ("Unsupported game build. Mod inactive.") on any exe other than
//    the exact verified build (PE TimeDateStamp + SizeOfImage check in the constructor).
//  - Every engine call goes through an SEH-isolated helper; a failure logs and disables
//    the affected feature instead of propagating into game code. The pump additionally
//    has a catch-all so C++ exceptions never cross into the engine.
//  - All UObject access happens on the game thread, via a ProcessEvent post-callback pump.
//    Keybind callbacks only touch an atomic request flag and a mutex-guarded buffer.
//  - Injection is session-only (memory); nothing is written to disk or save files.
//  - Known limitation: the game-thread pump callback is registered with UE4SS's global
//    hook list and cannot be unregistered (the 1-arg overload exposes no id). Unloading
//    this mod while the game is running would leave a dangling callback, so enable/disable
//    requires a game restart. (UE4SS GUI console is disabled in this setup and hot-reload
//    is off, so runtime unload is not otherwise reachable.)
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

#include <Mod/CppUserModBase.hpp>

using namespace RC;

// ============================================================================
// Logging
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
    const DWORD n = ExpandEnvironmentStringsW(L"%LOCALAPPDATA%\\DG\\Saved\\Logs\\FreeTextMessages.log", path, MAX_PATH);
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
    out.reserve(header[0] ? std::strlen(header) + line.size() + 4 : line.size() + 4);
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
// (decoded with undname). The import lib is generated from the real exports by
// build.cmd, so a wrong signature here fails the link rather than misbehaving.
// ============================================================================
namespace RC { namespace Unreal {

class UObject;
class UFunction;
class FOutputDevice;

// Engine-layout placeholders. The member ORDER below is a hypothesis; the
// diagnostics verify it at runtime (dictionary array counts + a known-good
// FString from Conv_TextToString) before any of these fields are written.
// NOTE: UE4SS declares these as `class` (mangles PEAV/?AV), so they must be
// `class` here too — struct would mangle PEAU/?AU and fail to link.
class FString
{
public:
    wchar_t* Data;
    int32_t Num;
    int32_t Max;
};
static_assert(sizeof(FString) == 0x10);

class alignas(8) FText
{
public:
    char Raw[0x10];
};
static_assert(sizeof(FText) == 0x10);

struct FArrayI32 // internal only — never crosses an export boundary
{
    void* Data;
    int32_t Num;
    int32_t Max;
};
static_assert(sizeof(FArrayI32) == 0x10);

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

struct FMemory
{
    static void* Malloc(size_t size, uint32_t align);
    static void Free(void* ptr);
};

struct UKismetTextLibrary
{
    static FText Conv_StringToText(const FString& in_string);
    static FString Conv_TextToString(const FText& in_text);
};

bool IsInGameThread();

namespace UObjectGlobals
{
    UObject* FindFirstOf(const wchar_t* name);
    void FindAllOf(const wchar_t* class_name, std::vector<UObject*>& out);
}

namespace Hook
{
    void RegisterProcessEventPostCallback(std::function<void(UObject*, UFunction*, void*)> callback);
}

}} // namespace RC::Unreal

// ============================================================================
// Game struct layouts (from the SDK dump; see INVESTIGATION.md "Layouts").
// FText is modelled as an 8-aligned opaque 0x10 block: Conv_StringToText
// produces engine-native values, we only copy them around.
// ============================================================================
namespace {

struct WordEntry // 0x20
{
    int32_t ID;            // @0x00
    alignas(8) char EntryText[0x10]; // @0x08  FText (8-aligned)
    char CategoryTag[0x8]; // @0x18  FName (ComparisonIndex+Number)
};
static_assert(sizeof(WordEntry) == 0x20);
static_assert(offsetof(WordEntry, EntryText) == 0x08);
static_assert(offsetof(WordEntry, CategoryTag) == 0x18);

struct TemplateEntry // 0x20
{
    int32_t ID;            // @0x00
    alignas(8) char EntryText[0x10]; // @0x08  FText (8-aligned)
    int32_t SlotCount;     // @0x18
};
static_assert(sizeof(TemplateEntry) == 0x20);
static_assert(offsetof(TemplateEntry, EntryText) == 0x08);
static_assert(offsetof(TemplateEntry, SlotCount) == 0x18);

struct ConjunctionEntry // 0x18
{
    int32_t ID;            // @0x00
    alignas(8) char EntryText[0x10]; // @0x08  FText (8-aligned)
};
static_assert(sizeof(ConjunctionEntry) == 0x18);

struct EncodedMessage // 0x20
{
    int32_t TemplateAID;   // @0x00
    int32_t TemplateBID;   // @0x04
    int32_t ConjunctionID; // @0x08
    alignas(8) char WordIDs[0x10]; // @0x10  TArray<int32> (8-aligned)
};
static_assert(sizeof(EncodedMessage) == 0x20);
static_assert(offsetof(EncodedMessage, WordIDs) == 0x10);

struct PostParams // 0x50  (FDG_MPMS_PostParams)
{
    char LevelName[0x10];  // @0x00  FString
    double Location[3];    // @0x10  FVector
    double Rotation[3];    // @0x28  FRotator
    char MessageInfo[0x10];// @0x40  TArray<int32> (encoded carrier)
};
static_assert(sizeof(PostParams) == 0x50);

// Parms-buffer shapes. Each is cross-checked against the function's real
// GetParmsSize() at call time; a mismatch aborts the call (never guesses).
struct EncodeParms // UDG_StaticFunc_MPMS::EncodeMessage
{
    TemplateEntry TemplateA;     // @0x00
    Unreal::FArrayI32 SlotWordsA;    // @0x20  (TArray<WordEntry>, same shape)
    bool bHasSecondTemplate;     // @0x30
    ConjunctionEntry Conjunction;// @0x38
    TemplateEntry TemplateB;     // @0x50
    Unreal::FArrayI32 SlotWordsB;    // @0x70
    Unreal::FArrayI32 OutEncoded;    // @0x80
};
static_assert(sizeof(EncodeParms) == 0x90);
static_assert(offsetof(EncodeParms, SlotWordsA) == 0x20);
static_assert(offsetof(EncodeParms, bHasSecondTemplate) == 0x30);
static_assert(offsetof(EncodeParms, Conjunction) == 0x38);
static_assert(offsetof(EncodeParms, TemplateB) == 0x50);
static_assert(offsetof(EncodeParms, SlotWordsB) == 0x70);
static_assert(offsetof(EncodeParms, OutEncoded) == 0x80);

struct WordValidParms // UDG_StaticFunc_MPMS::IsWordEntryValid(const WordEntry&)
{
    WordEntry Entry; // @0x00
};
static_assert(sizeof(WordValidParms) == 0x20);

struct DecodeParms // UDG_StaticFunc_MPMS::DecodeMessage(const TArray<int32>&, EncodedMessage&, FString& OutError)
{
    Unreal::FArrayI32 Message;       // @0x00
    EncodedMessage Decoded;   // @0x10
    Unreal::FString OutError;        // @0x30
};
static_assert(sizeof(DecodeParms) == 0x40);
static_assert(offsetof(DecodeParms, Decoded) == 0x10);
static_assert(offsetof(DecodeParms, OutError) == 0x30);

struct ConstructTextParmsRet // ...ConstructReadableTextFromDecodedMessage with an FText return
{
    Unreal::FText ReturnValue;       // @0x00
    EncodedMessage Decoded;   // @0x10
    bool bIsDecoded;          // @0x30
    bool bIsOutMessage;       // @0x31
};
static_assert(sizeof(ConstructTextParmsRet) == 0x38);

// Dictionary member offsets (UDG_MPMS_Dictionary), verified against the dump.
constexpr size_t OFF_DICT_VALIDATION_ERRORS = 0x30;
constexpr size_t OFF_DICT_TEMPLATES = 0x40;
constexpr size_t OFF_DICT_WORDS = 0x50;
constexpr size_t OFF_DICT_CATEGORIES = 0x60;
constexpr size_t OFF_DICT_CONJUNCTIONS = 0x70;

// UDG_MPMessageSubsystem members.
constexpr size_t OFF_SUB_SETTINGS = 0x108;
// UDG_MPMS_Settings members.
constexpr size_t OFF_SET_PROVIDER_CLASS = 0x58;
constexpr size_t OFF_SET_MESSAGE_ACTOR_CLASS = 0x60;
// UDG_MPMS_PostMessageWidget CDO.
constexpr size_t OFF_WIDGET_TEXT_MAX_LEN = 0x4C0;

// ============================================================================
// SEH-isolated engine calls. These functions contain no objects requiring
// unwinding (C2712); everything else lives in the pump's try/catch.
// ============================================================================
DWORD g_last_exception_code = 0;

__declspec(noinline) bool seh_process_event(Unreal::UObject* obj, Unreal::UFunction* fn, void* parms)
{
    __try
    {
        obj->ProcessEvent(fn, parms);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        g_last_exception_code = GetExceptionCode();
        return false;
    }
}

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

__declspec(noinline) Unreal::FText seh_conv_string_to_text(const Unreal::FString& s)
{
    __try
    {
        return Unreal::UKismetTextLibrary::Conv_StringToText(s);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        g_last_exception_code = GetExceptionCode();
        return Unreal::FText{};
    }
}

__declspec(noinline) Unreal::FString seh_conv_text_to_string(const Unreal::FText& t)
{
    __try
    {
        return Unreal::UKismetTextLibrary::Conv_TextToString(t);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        g_last_exception_code = GetExceptionCode();
        return Unreal::FString{nullptr, 0, 0};
    }
}

// Read an engine FString (layout-verified) as a std::wstring. Returns false if
// the pointer/length look insane, so a wrong layout hypothesis can't run away.
bool read_engine_fstring(const Unreal::FString& s, std::wstring& out)
{
    out.clear();
    if (s.Num < 0 || s.Num > 4096)
    {
        return false;
    }
    if (s.Num == 0)
    {
        return true; // empty is valid even with a null Data
    }
    if (!s.Data)
    {
        return false;
    }
    // Sanity: first char must be a plausible printable/control code unit.
    const wchar_t first = s.Data[0];
    if (first != 0 && (first < 0x20 || first > 0xFFFD))
    {
        return false;
    }
    out.assign(s.Data, static_cast<size_t>(s.Num));
    return true;
}

} // namespace

// ============================================================================
// The mod
// ============================================================================
class FreeTextMessages : public CppUserModBase
{
public:
    FreeTextMessages();
    ~FreeTextMessages() override;

    void on_unreal_init() override;
    void on_ui_init() override;

protected:
    void render_tab() override {} // unused: UE4SS GUI is disabled (GuiConsoleEnabled=0)

private:
    enum Request : uint8_t
    {
        REQ_NONE = 0,
        REQ_DIAGNOSTICS = 1,
        REQ_SELF_TEST = 2,
        REQ_POST = 3,
        REQ_POST_BOTH = 4,
    };

    // Keybind thread -> game-thread pump.
    std::atomic<uint8_t> m_request{REQ_NONE};
    void request(uint8_t req, const char* what);

    // Composer state (mutex: keybind thread mutates, pump reads).
    std::mutex m_mutex;
    bool m_capture{false};
    std::wstring m_buffer;
    uint32_t m_text_max{64};

    // Lifecycle / gates.
    bool m_build_ok{false};
    bool m_ui_init_fired{false};
    bool m_keys_registered{false};
    bool m_pump_registered{false};
    int m_diag_attempts{0};

    // Resolution state (game thread only).
    bool m_layout_ok{false};  // dictionary TArray member order verified (either interpretation)
    bool m_layout_a{false};   // interpretation A {Data,Num,Max} won — the only writable one
    bool m_fstring_ok{false}; // FString member order verified
    Unreal::UObject* m_subsystem{};
    Unreal::UObject* m_settings{};
    Unreal::UObject* m_dictionary{};
    Unreal::UObject* m_static_cdo{};
    Unreal::UFunction* m_fn_get_dict{};
    Unreal::UFunction* m_fn_is_word_valid{};
    Unreal::UFunction* m_fn_encode{};
    Unreal::UFunction* m_fn_decode{};
    Unreal::UFunction* m_fn_construct{};
    Unreal::UFunction* m_fn_is_enabled{};
    Unreal::UFunction* m_fn_try_post{};

    int32_t m_carrier_template_id{0}; // the "{0}" template entry
    int32_t m_carrier_template_slots{0};
    uint32_t m_inject_counter{0};
    std::wstring m_message_actor_class_name;
    bool m_actors_counted{false};
    int32_t m_actors_before{0};

    // Pump + request processing (game thread).
    void pump();
    void process_request(uint8_t req);
    void run_diagnostics();
    void run_self_test();
    void run_post(bool both_tiers);

    // Helpers (game thread).
    bool resolve_all();
    bool verify_dictionary_layout();
    void scan_templates();
    bool inject_word(const std::wstring& text, int32_t& out_id);
    bool encode_carrier(int32_t word_id, std::vector<int32_t>& out_ints);
    void log_function_info(const char* name, Unreal::UFunction* fn);
    int32_t count_message_actors();
    static std::wstring class_name_from_full_name(const std::wstring& full_name);

    // Key handling (keybind thread; no UObject access).
    void handle_key(Input::Key key);
    void composer_char(wchar_t ch);
};

// Static instance for keybind/pump callbacks (see safety rules re: unload).
static FreeTextMessages* g_instance = nullptr;

FreeTextMessages::FreeTextMessages() : CppUserModBase()
{
    ModName = STR("FreeTextMessages");
    ModVersion = STR("0.1");
    ModDescription = STR("Post ground messages with free-text input instead of only the predefined texts.");
    ModAuthors = STR("notmike101");

    g_instance = this;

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
    if (stamp != 0x4c661af1u || size_of_image != 0xd4dc000u)
    {
        log("[gate] Unsupported game build. Mod inactive.");
        return;
    }
    m_build_ok = true;
    log("[gate] Build OK. Mod active.");
}

FreeTextMessages::~FreeTextMessages()
{
    log("[init] FreeTextMessages destructor (uninstall). NOTE: the game-thread pump callback "
        "stays registered in UE4SS; restarting the game after enable/disable is required.");
    if (g_instance == this)
    {
        g_instance = nullptr;
    }
}

void FreeTextMessages::request(uint8_t req, const char* what)
{
    if (!m_build_ok)
    {
        return;
    }
    const uint8_t prev = m_request.exchange(req);
    if (prev != REQ_NONE)
    {
        logf("[init] request '%s' dropped (a previous request is still pending)", what);
    }
    else
    {
        logf("[init] request '%s' queued", what);
    }
}

void FreeTextMessages::on_unreal_init()
{
    if (!m_build_ok)
    {
        return;
    }
    log("[init] on_unreal_init fired.");
    if (!m_keys_registered)
    {
        m_keys_registered = true;
        // Composer + control keys.
        register_keydown_event(Input::Key::F8, [this]() { handle_key(Input::Key::F8); });
        register_keydown_event(Input::Key::F9, [this]() { handle_key(Input::Key::F9); });
        register_keydown_event(Input::Key::F10, [this]() { handle_key(Input::Key::F10); });
        register_keydown_event(Input::Key::RETURN, [this]() { handle_key(Input::Key::RETURN); });
        register_keydown_event(Input::Key::BACKSPACE, [this]() { handle_key(Input::Key::BACKSPACE); });
        register_keydown_event(Input::Key::ESCAPE, [this]() { handle_key(Input::Key::ESCAPE); });
        register_keydown_event(Input::Key::SPACE, [this]() { handle_key(Input::Key::SPACE); });
        for (int k = Input::Key::ZERO; k <= Input::Key::NINE; ++k)
        {
            register_keydown_event(static_cast<Input::Key>(k), [this, k]() { handle_key(static_cast<Input::Key>(k)); });
        }
        for (int k = Input::Key::A; k <= Input::Key::Z; ++k)
        {
            register_keydown_event(static_cast<Input::Key>(k), [this, k]() { handle_key(static_cast<Input::Key>(k)); });
        }
        // US-layout punctuation (unshifted + shifted).
        static constexpr Input::Key k_oem[] = {
            Input::Key::OEM_ONE, Input::Key::OEM_PLUS, Input::Key::OEM_COMMA, Input::Key::OEM_MINUS,
            Input::Key::OEM_PERIOD, Input::Key::OEM_TWO, Input::Key::OEM_THREE, Input::Key::OEM_FOUR,
            Input::Key::OEM_FIVE, Input::Key::OEM_SIX, Input::Key::OEM_SEVEN,
        };
        for (Input::Key k : k_oem)
        {
            register_keydown_event(k, [this, k]() { handle_key(k); });
        }
        log("[init] keybinds registered: F8=composer, F9=self-test, F10=post(both tiers), "
            "Enter=post, Backspace=delete, Esc=cancel, A-Z 0-9 space + punctuation (US layout).");
    }
    if (!m_pump_registered)
    {
        m_pump_registered = true;
        Unreal::Hook::RegisterProcessEventPostCallback([this](Unreal::UObject*, Unreal::UFunction*, void*) { pump(); });
        log("[init] game-thread pump registered (ProcessEvent post-callback).");
    }
    request(REQ_DIAGNOSTICS, "diagnostics");
}

void FreeTextMessages::on_ui_init()
{
    if (!m_build_ok)
    {
        return;
    }
    m_ui_init_fired = true;
    log("[init] on_ui_init fired (UE4SS UI module up; ImGui overlay availability checked separately).");
}

void FreeTextMessages::pump()
{
    if (!m_build_ok)
    {
        return;
    }
    const uint8_t req = m_request.exchange(REQ_NONE);
    if (req == REQ_NONE)
    {
        return;
    }
    static bool logged_first = false;
    if (!logged_first)
    {
        logged_first = true;
        logf("[pump] first post-callback (IsInGameThread=%d)", Unreal::IsInGameThread() ? 1 : 0);
    }
    try
    {
        process_request(req);
    }
    catch (...)
    {
        log("[error] uncaught C++ exception in pump; feature request aborted (game unaffected).");
    }
}

void FreeTextMessages::process_request(uint8_t req)
{
    switch (req)
    {
    case REQ_DIAGNOSTICS:
        run_diagnostics();
        break;
    case REQ_SELF_TEST:
        log("[selftest] === self-test start ===");
        if (resolve_all())
        {
            run_self_test();
        }
        log("[selftest] === self-test end ===");
        break;
    case REQ_POST:
        run_post(false);
        break;
    case REQ_POST_BOTH:
        run_post(true);
        break;
    default:
        break;
    }
}

// ----------------------------------------------------------------------------
// Resolution + diagnostics
// ----------------------------------------------------------------------------
void FreeTextMessages::log_function_info(const char* name, Unreal::UFunction* fn)
{
    if (!fn)
    {
        logf("[diag] function %s: NOT FOUND", name);
        return;
    }
    logf("[diag] function %s: ParmsSize=0x%04x ReturnValueOffset=0x%04x NumParms=%u",
         name, static_cast<unsigned>(fn->GetParmsSize()), static_cast<unsigned>(fn->GetReturnValueOffset()),
         static_cast<unsigned>(fn->GetNumParms()));
}

std::wstring FreeTextMessages::class_name_from_full_name(const std::wstring& full_name)
{
    // "/Script/DG.DG_MPMS_MessageActor" -> "DG_MPMS_MessageActor"
    const size_t dot = full_name.find_last_of(L'.');
    if (dot == std::wstring::npos || dot + 1 >= full_name.size())
    {
        return full_name;
    }
    return full_name.substr(dot + 1);
}

int32_t FreeTextMessages::count_message_actors()
{
    if (m_message_actor_class_name.empty())
    {
        return -1;
    }
    std::vector<Unreal::UObject*> found;
    Unreal::UObjectGlobals::FindAllOf(m_message_actor_class_name.c_str(), found);
    return static_cast<int32_t>(found.size());
}

bool FreeTextMessages::resolve_all()
{
    if (m_subsystem && m_dictionary && m_fn_encode && m_fn_decode && m_fn_construct)
    {
        return true;
    }

    if (!m_subsystem)
    {
        std::vector<Unreal::UObject*> found;
        Unreal::UObjectGlobals::FindAllOf(L"DG_MPMessageSubsystem", found);
        logf("[diag] FindAllOf(DG_MPMessageSubsystem) -> %zu", found.size());
        for (Unreal::UObject* o : found)
        {
            if (o)
            {
                m_subsystem = o;
                logf("[diag] subsystem = %s", w2a(o->GetFullName(nullptr).c_str()).c_str());
                break;
            }
        }
        if (!m_subsystem)
        {
            ++m_diag_attempts;
            if (m_diag_attempts <= 3 || m_diag_attempts % 10 == 0)
            {
                logf("[diag] subsystem not found yet (attempt %d); will retry", m_diag_attempts);
            }
            if (m_diag_attempts < 30)
            {
                request(REQ_DIAGNOSTICS, "diagnostics-retry");
            }
            else
            {
                log("[error] subsystem never found; giving up on resolution (mod stays diagnostic-only).");
            }
            return false;
        }
    }

    if (!m_settings)
    {
        m_settings = *reinterpret_cast<Unreal::UObject**>(reinterpret_cast<uint8_t*>(m_subsystem) + OFF_SUB_SETTINGS);
        if (m_settings)
        {
            logf("[diag] settings = %s", w2a(m_settings->GetFullName(nullptr).c_str()).c_str());
        }
        else
        {
            log("[warn] settings pointer at subsystem+0x108 is null (offset may be wrong; continuing).");
        }
    }

    if (!m_static_cdo)
    {
        m_static_cdo = Unreal::UObjectGlobals::FindFirstOf(L"Default__DG_StaticFunc_MPMS");
        if (m_static_cdo)
        {
            logf("[diag] StaticFunc CDO = %s", w2a(m_static_cdo->GetFullName(nullptr).c_str()).c_str());
        }
        else
        {
            log("[error] Default__DG_StaticFunc_MPMS not found.");
        }
    }

    if (m_static_cdo && !m_fn_get_dict)
    {
        m_fn_get_dict = m_static_cdo->GetFunctionByName(L"GetMessagesDictionary");
        if (!m_fn_get_dict)
        {
            m_fn_get_dict = m_static_cdo->GetFunctionByNameInChain(L"GetMessagesDictionary");
        }
        log_function_info("GetMessagesDictionary", m_fn_get_dict);
    }

    if (m_static_cdo)
    {
        if (!m_fn_is_word_valid)
        {
            m_fn_is_word_valid = m_static_cdo->GetFunctionByName(L"IsWordEntryValid");
            if (!m_fn_is_word_valid)
            {
                m_fn_is_word_valid = m_static_cdo->GetFunctionByNameInChain(L"IsWordEntryValid");
            }
            log_function_info("IsWordEntryValid", m_fn_is_word_valid);
        }
        if (!m_fn_encode)
        {
            m_fn_encode = m_static_cdo->GetFunctionByName(L"EncodeMessage");
            if (!m_fn_encode)
            {
                m_fn_encode = m_static_cdo->GetFunctionByNameInChain(L"EncodeMessage");
            }
            log_function_info("EncodeMessage", m_fn_encode);
        }
        if (!m_fn_decode)
        {
            m_fn_decode = m_static_cdo->GetFunctionByName(L"DecodeMessage");
            if (!m_fn_decode)
            {
                m_fn_decode = m_static_cdo->GetFunctionByNameInChain(L"DecodeMessage");
            }
            log_function_info("DecodeMessage", m_fn_decode);
        }
        if (!m_fn_construct)
        {
            m_fn_construct = m_static_cdo->GetFunctionByName(L"ConstructReadableTextFromDecodedMessage");
            if (!m_fn_construct)
            {
                m_fn_construct = m_static_cdo->GetFunctionByNameInChain(L"ConstructReadableTextFromDecodedMessage");
            }
            log_function_info("ConstructReadableTextFromDecodedMessage", m_fn_construct);
        }
        if (!m_fn_is_enabled)
        {
            m_fn_is_enabled = m_static_cdo->GetFunctionByName(L"IsEnabled");
            if (!m_fn_is_enabled)
            {
                m_fn_is_enabled = m_static_cdo->GetFunctionByNameInChain(L"IsEnabled");
            }
            log_function_info("StaticFunc_MPMS::IsEnabled", m_fn_is_enabled);
        }
    }

    if (m_subsystem && !m_fn_try_post)
    {
        m_fn_try_post = m_subsystem->GetFunctionByName(L"TryToPostMessage");
        if (!m_fn_try_post)
        {
            m_fn_try_post = m_subsystem->GetFunctionByNameInChain(L"TryToPostMessage");
        }
        log_function_info("TryToPostMessage", m_fn_try_post);
    }

    if (!m_dictionary && m_fn_get_dict && m_static_cdo)
    {
        // Call GetMessagesDictionary() -> UObject* return.
        uint8_t parms[0x10];
        std::memset(parms, 0, sizeof(parms));
        if (seh_process_event(m_static_cdo, m_fn_get_dict, parms))
        {
            m_dictionary = *reinterpret_cast<Unreal::UObject**>(parms);
            if (m_dictionary)
            {
                logf("[diag] dictionary (via GetMessagesDictionary) = %s",
                     w2a(m_dictionary->GetFullName(nullptr).c_str()).c_str());
            }
            else
            {
                log("[warn] GetMessagesDictionary returned null.");
            }
        }
        else
        {
            logf("[error] GetMessagesDictionary call raised exception 0x%08x; dictionary unresolved.", g_last_exception_code);
        }
        if (!m_dictionary)
        {
            m_dictionary = Unreal::UObjectGlobals::FindFirstOf(L"DA_MPMS_MessagesDictionary");
            if (m_dictionary)
            {
                logf("[diag] dictionary (via asset name) = %s", w2a(m_dictionary->GetFullName(nullptr).c_str()).c_str());
            }
            else
            {
                log("[warn] DA_MPMS_MessagesDictionary asset not found either.");
            }
        }
    }

    return m_subsystem && m_dictionary && m_fn_encode && m_fn_decode && m_fn_construct;
}

bool FreeTextMessages::verify_dictionary_layout()
{
    if (m_layout_ok || !m_dictionary)
    {
        return m_layout_ok;
    }
    struct ArrayInfo
    {
        const char* name;
        size_t offset;
        int32_t num_a;
        int32_t num_b;
        int32_t max_a;
        int32_t max_b;
        const void* data_a;
        const void* data_b;
    };
    ArrayInfo arrays[] = {
        {"Templates", OFF_DICT_TEMPLATES, 0, 0, 0, 0, nullptr, nullptr},
        {"Words", OFF_DICT_WORDS, 0, 0, 0, 0, nullptr, nullptr},
        {"Categories", OFF_DICT_CATEGORIES, 0, 0, 0, 0, nullptr, nullptr},
        {"Conjunctions", OFF_DICT_CONJUNCTIONS, 0, 0, 0, 0, nullptr, nullptr},
    };
    auto* dict_bytes = reinterpret_cast<uint8_t*>(m_dictionary);
    for (ArrayInfo& a : arrays)
    {
        const auto* raw = reinterpret_cast<const uint8_t*>(dict_bytes + a.offset);
        // Interpretation A: {Data, Num, Max}
        a.data_a = *reinterpret_cast<const void* const*>(raw);
        a.num_a = *reinterpret_cast<const int32_t*>(raw + 8);
        a.max_a = *reinterpret_cast<const int32_t*>(raw + 12);
        // Interpretation B: {Num, Max, Data}
        a.num_b = *reinterpret_cast<const int32_t*>(raw);
        a.max_b = *reinterpret_cast<const int32_t*>(raw + 4);
        a.data_b = *reinterpret_cast<const void* const*>(raw + 8);
        logf("[diag] %s @0x%02zx: A{data=%p num=%d max=%d} B{num=%d max=%d data=%p}",
             a.name, a.offset, a.data_a, a.num_a, a.max_a, a.num_b, a.max_b, a.data_b);
    }
    // Pick the interpretation that yields sane counts for all four arrays.
    // Expected magnitudes (from the dictionary asset): Templates ~16, Words ~90,
    // Categories ~10, Conjunctions ~5.
    auto sane = [](int32_t num, int32_t max, const void* data) {
        return num >= 0 && num <= 4096 && max >= num && data != nullptr;
    };
    bool a_ok = true;
    bool b_ok = true;
    for (const ArrayInfo& a : arrays)
    {
        a_ok = a_ok && sane(a.num_a, a.max_a, a.data_a);
        b_ok = b_ok && sane(a.num_b, a.max_b, a.data_b);
    }
    logf("[diag] TArray layout: A{Data,Num,Max}=%s B{Num,Max,Data}=%s", a_ok ? "SANE" : "insane", b_ok ? "SANE" : "insane");
    if (a_ok && !b_ok)
    {
        m_layout_ok = true;
        m_layout_a = true;
        log("[diag] using TArray layout A {Data,Num,Max}.");
    }
    else if (b_ok && !a_ok)
    {
        m_layout_ok = true;
        log("[diag] using TArray layout B {Num,Max,Data}. (member order differs from hypothesis!)");
    }
    else
    {
        log("[error] cannot determine TArray layout; injection disabled. (both or neither interpretation sane)");
    }
    return m_layout_ok;
}

void FreeTextMessages::scan_templates()
{
    if (!m_dictionary || !m_layout_a || !m_fstring_ok)
    {
        return;
    }
    auto* words_or_templates = reinterpret_cast<uint8_t*>(m_dictionary) + OFF_DICT_TEMPLATES;
    // Read the Templates TArray with the verified layout.
    void* data = nullptr;
    int32_t num = 0;
    int32_t max = 0;
    if (m_layout_ok) // layout A chosen (see verify_dictionary_layout); B unsupported for writes
    {
        data = *reinterpret_cast<void**>(words_or_templates);
        num = *reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(words_or_templates) + 8);
        max = *reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(words_or_templates) + 12);
    }
    logf("[diag] Templates: data=%p num=%d max=%d", data, num, max);
    if (!data || num <= 0 || num > 256)
    {
        log("[warn] Templates array looks wrong; skipping template scan.");
        return;
    }
    auto* entries = static_cast<TemplateEntry*>(data);
    for (int32_t i = 0; i < num; ++i)
    {
        Unreal::FText text{};
        std::memcpy(&text, entries[i].EntryText, sizeof(text));
        const Unreal::FString s = seh_conv_text_to_string(text);
        std::wstring value;
        const bool ok = read_engine_fstring(s, value);
        if (ok && m_fstring_ok)
        {
            logf("[diag] template[%d] id=%d slots=%d text='%s'", i, entries[i].ID, entries[i].SlotCount,
                 w2a(value.c_str()).c_str());
            if (m_carrier_template_id == 0 && value == L"{0}")
            {
                m_carrier_template_id = entries[i].ID;
                m_carrier_template_slots = entries[i].SlotCount;
                logf("[diag] carrier template chosen: id=%d slots=%d text='{0}'", m_carrier_template_id, m_carrier_template_slots);
            }
        }
        else
        {
            logf("[diag] template[%d] id=%d slots=%d text=<unreadable>", i, entries[i].ID, entries[i].SlotCount);
        }
        if (s.Data)
        {
            Unreal::FMemory::Free(s.Data);
        }
    }
    if (m_carrier_template_id == 0)
    {
        log("[warn] no '{0}' template found; carrier encoding will fail until one is identified.");
    }
}

void FreeTextMessages::run_diagnostics()
{
    log("[diag] === diagnostics start ===");
    logf("[diag] IsInGameThread=%d", Unreal::IsInGameThread() ? 1 : 0);
    logf("[diag] on_ui_init fired: %s", m_ui_init_fired ? "yes" : "no");

    if (!resolve_all())
    {
        log("[diag] resolve incomplete (see above); diagnostics will retry.");
        return;
    }

    // Settings-derived class names.
    if (m_settings)
    {
        auto* provider_class = *reinterpret_cast<Unreal::UObject**>(reinterpret_cast<uint8_t*>(m_settings) + OFF_SET_PROVIDER_CLASS);
        if (provider_class)
        {
            logf("[diag] message provider class = %s", w2a(provider_class->GetFullName(nullptr).c_str()).c_str());
        }
        else
        {
            log("[warn] provider class pointer null (offset may be wrong).");
        }
        auto* actor_class = *reinterpret_cast<Unreal::UObject**>(reinterpret_cast<uint8_t*>(m_settings) + OFF_SET_MESSAGE_ACTOR_CLASS);
        if (actor_class)
        {
            const std::wstring full = actor_class->GetFullName(nullptr);
            m_message_actor_class_name = class_name_from_full_name(full);
            logf("[diag] message actor class = %s (name='%s')", w2a(full.c_str()).c_str(),
                 w2a(m_message_actor_class_name.c_str()).c_str());
        }
        else
        {
            log("[warn] message actor class pointer null (offset may be wrong).");
        }
    }

    // Dictionary layout + FString layout verification.
    if (!verify_dictionary_layout())
    {
        log("[diag] dictionary layout unverified; injection will stay disabled.");
    }

    // Verify the FString layout using a known-good string from the dictionary:
    // the first Words entry's text, via the engine's own Conv_TextToString.
    if (m_layout_a && !m_fstring_ok)
    {
        auto* words_raw = reinterpret_cast<uint8_t*>(m_dictionary) + OFF_DICT_WORDS;
        void* data = *reinterpret_cast<void**>(words_raw);
        int32_t num = *reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(words_raw) + 8);
        if (data && num > 0)
        {
            auto* first = static_cast<WordEntry*>(data);
            Unreal::FText text{};
            std::memcpy(&text, first->EntryText, sizeof(text));
            const Unreal::FString s = seh_conv_text_to_string(text);
            std::wstring value;
            const bool ok = read_engine_fstring(s, value);
            logf("[diag] FString probe: Words[0] id=%d text='%s' (read %s)", first->ID,
                 ok ? w2a(value.c_str()).c_str() : "<unreadable>", ok ? "OK" : "FAILED");
            if (ok && !value.empty())
            {
                m_fstring_ok = true;
                log("[diag] FString layout {Data,Num,Max} verified.");
            }
            else if (ok)
            {
                log("[diag] Words[0] text empty; FString layout not confirmed by probe.");
            }
            if (s.Data)
            {
                Unreal::FMemory::Free(s.Data);
            }
        }
    }

    if (m_fstring_ok)
    {
        scan_templates();
    }

    // Widget CDO TextMaxLen.
    Unreal::UObject* widget_cdo = Unreal::UObjectGlobals::FindFirstOf(L"Default__UDG_MPMS_PostMessageWidget");
    if (widget_cdo)
    {
        const int32_t max_len = *reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(widget_cdo) + OFF_WIDGET_TEXT_MAX_LEN);
        logf("[diag] widget CDO TextMaxLen=%d", max_len);
        if (max_len > 0 && max_len <= 512)
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_text_max = static_cast<uint32_t>(max_len);
            logf("[diag] composer cap set to TextMaxLen=%d", max_len);
        }
        else
        {
            log("[diag] TextMaxLen out of plausible range; keeping composer cap at 64.");
        }
    }
    else
    {
        log("[diag] widget CDO not found; keeping composer cap at 64.");
    }

    // IsEnabled (subsystem first, then StaticFunc library).
    Unreal::UFunction* is_enabled = m_fn_is_enabled;
    Unreal::UObject* is_enabled_ctx = m_static_cdo;
    if (!is_enabled && m_subsystem)
    {
        is_enabled = m_subsystem->GetFunctionByName(L"IsEnabled");
        if (!is_enabled)
        {
            is_enabled = m_subsystem->GetFunctionByNameInChain(L"IsEnabled");
        }
        is_enabled_ctx = m_subsystem;
        log_function_info("Subsystem::IsEnabled", is_enabled);
    }
    if (is_enabled && is_enabled_ctx)
    {
        uint8_t parms[0x10];
        std::memset(parms, 0, sizeof(parms));
        if (seh_process_event(is_enabled_ctx, is_enabled, parms))
        {
            const uint8_t enabled = parms[0];
            logf("[diag] IsEnabled() = %s%s", enabled ? "true" : "false",
                 enabled ? "" : "  <<< MPMS is DISABLED. Enable it in-game with console command: DG.Setting.MPMS.Enabled 1");
        }
        else
        {
            logf("[error] IsEnabled call raised exception 0x%08x.", g_last_exception_code);
        }
    }
    else
    {
        log("[warn] no IsEnabled function found; cannot report MPMS enabled state.");
    }

    log("[diag] === diagnostics end ===");
}

// ----------------------------------------------------------------------------
// Self-test: synthetic word -> EncodeMessage -> DecodeMessage -> readable text
// ----------------------------------------------------------------------------
bool FreeTextMessages::inject_word(const std::wstring& text, int32_t& out_id)
{
    if (!m_dictionary || !m_layout_a)
    {
        log("[error] inject_word: dictionary/layout unavailable.");
        return false;
    }
    if (!m_fstring_ok)
    {
        log("[error] inject_word: FString layout unverified; refusing to inject.");
        return false;
    }
    auto* words_raw = reinterpret_cast<uint8_t*>(m_dictionary) + OFF_DICT_WORDS;
    void* data = *reinterpret_cast<void**>(words_raw);
    int32_t num = *reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(words_raw) + 8);
    int32_t max = *reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(words_raw) + 12);
    if (!data && num != 0)
    {
        log("[error] inject_word: Words data null but num>0 (layout suspect).");
        return false;
    }

    // Build an engine FString for the text, then a native FText via the game's own converter.
    const int len = static_cast<int>(text.size());
    Unreal::FString src{nullptr, 0, 0};
    if (len > 0)
    {
        src.Data = reinterpret_cast<wchar_t*>(Unreal::FMemory::Malloc(static_cast<size_t>(len + 1) * 2, 16));
        if (!src.Data)
        {
            log("[error] inject_word: FMemory::Malloc failed.");
            return false;
        }
        std::memcpy(src.Data, text.c_str(), static_cast<size_t>(len + 1) * 2);
        src.Num = len;
        src.Max = len;
    }
    const Unreal::FText text_value = seh_conv_string_to_text(src);
    if (src.Data)
    {
        Unreal::FMemory::Free(src.Data);
    }

    // Append a WordEntry. Prefer in-place (Num < Max); otherwise realloc (session-only leak).
    WordEntry entry{};
    entry.ID = -1000001 - static_cast<int32_t>(m_inject_counter++);
    std::memcpy(entry.EntryText, &text_value, sizeof(entry.EntryText));
    if (num > 0)
    {
        // Clone the category tag from Words[0] so the entry is well-formed.
        std::memcpy(entry.CategoryTag, reinterpret_cast<uint8_t*>(data) + 0x18, sizeof(entry.CategoryTag));
    }

    if (num < max)
    {
        auto* slot = reinterpret_cast<WordEntry*>(reinterpret_cast<uint8_t*>(data) + static_cast<size_t>(num) * sizeof(WordEntry));
        std::memcpy(slot, &entry, sizeof(entry));
        *reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(words_raw) + 8) = num + 1;
        logf("[inject] appended word id=%d in-place (num %d -> %d, max %d) text='%s'",
             entry.ID, num, num + 1, max, w2a(text.c_str()).c_str());
        out_id = entry.ID;
        return true;
    }
    // Words array full: allocate a bigger block, copy, swap. The old block leaks
    // (session-only injection; the dictionary is never freed before game exit).
    void* bigger = Unreal::FMemory::Malloc(static_cast<size_t>(num + 1) * sizeof(WordEntry), 16);
    if (!bigger)
    {
        log("[error] inject_word: realloc failed.");
        return false;
    }
    std::memcpy(bigger, data, static_cast<size_t>(num) * sizeof(WordEntry));
    auto* slot = reinterpret_cast<WordEntry*>(reinterpret_cast<uint8_t*>(bigger) + static_cast<size_t>(num) * sizeof(WordEntry));
    std::memcpy(slot, &entry, sizeof(entry));
    *reinterpret_cast<void**>(words_raw) = bigger;
    *reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(words_raw) + 8) = num + 1;
    *reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(words_raw) + 12) = num + 1;
    logf("[inject] appended word id=%d via realloc (num %d -> %d) text='%s' [old block leaked, session-only]",
         entry.ID, num, num + 1, w2a(text.c_str()).c_str());
    out_id = entry.ID;
    return true;
}

bool FreeTextMessages::encode_carrier(int32_t word_id, std::vector<int32_t>& out_ints)
{
    out_ints.clear();
    if (!m_fn_encode)
    {
        log("[error] encode_carrier: EncodeMessage not resolved.");
        return false;
    }
    if (m_fn_encode->GetParmsSize() != sizeof(EncodeParms))
    {
        logf("[error] encode_carrier: ParmsSize 0x%04x != expected 0x%04x; aborting (layout mismatch).",
             static_cast<unsigned>(m_fn_encode->GetParmsSize()), static_cast<UINT16>(sizeof(EncodeParms)));
        return false;
    }
    if (m_carrier_template_id == 0)
    {
        log("[error] encode_carrier: no '{0}' carrier template resolved.");
        return false;
    }

    // Locate the carrier TemplateEntry in the dictionary by id.
    auto* templates_raw = reinterpret_cast<uint8_t*>(m_dictionary) + OFF_DICT_TEMPLATES;
    void* tdata = *reinterpret_cast<void**>(templates_raw);
    int32_t tnum = *reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(templates_raw) + 8);
    if (!tdata || tnum <= 0)
    {
        log("[error] encode_carrier: Templates array unavailable.");
        return false;
    }
    auto* templates = static_cast<TemplateEntry*>(tdata);
    const TemplateEntry* carrier = nullptr;
    for (int32_t i = 0; i < tnum; ++i)
    {
        if (templates[i].ID == m_carrier_template_id)
        {
            carrier = &templates[i];
            break;
        }
    }
    if (!carrier)
    {
        logf("[error] encode_carrier: template id=%d not found in dictionary.", m_carrier_template_id);
        return false;
    }

    // Locate the injected WordEntry by id.
    auto* words_raw = reinterpret_cast<uint8_t*>(m_dictionary) + OFF_DICT_WORDS;
    void* wdata = *reinterpret_cast<void**>(words_raw);
    int32_t wnum = *reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(words_raw) + 8);
    if (!wdata || wnum <= 0)
    {
        log("[error] encode_carrier: Words array unavailable.");
        return false;
    }
    auto* words = static_cast<WordEntry*>(wdata);
    const WordEntry* word = nullptr;
    for (int32_t i = 0; i < wnum; ++i)
    {
        if (words[i].ID == word_id)
        {
            word = &words[i];
            break;
        }
    }
    if (!word)
    {
        logf("[error] encode_carrier: word id=%d not found in dictionary.", word_id);
        return false;
    }

    EncodeParms parms{};
    std::memset(&parms, 0, sizeof(parms));
    std::memcpy(&parms.TemplateA, carrier, sizeof(TemplateEntry));
    // SlotWordsA: a TArray<WordEntry> holding just our word. Point at a local copy
    // (the engine copies what it needs during the call; session-local is fine).
    WordEntry single_word{};
    std::memcpy(&single_word, word, sizeof(WordEntry));
    parms.SlotWordsA.Data = &single_word;
    parms.SlotWordsA.Num = 1;
    parms.SlotWordsA.Max = 1;
    parms.bHasSecondTemplate = false;
    // Conjunction/TemplateB/SlotWordsB stay zeroed (single-template message).
    // OutEncoded filled by the engine.

    if (!seh_process_event(m_static_cdo, m_fn_encode, &parms))
    {
        logf("[error] encode_carrier: EncodeMessage raised exception 0x%08x.", g_last_exception_code);
        return false;
    }
    const auto* out_arr = reinterpret_cast<const Unreal::FArrayI32*>(&parms.OutEncoded);
    if (!out_arr->Data || out_arr->Num <= 0)
    {
        logf("[error] encode_carrier: EncodeMessage produced no ints (num=%d).", out_arr->Num);
        return false;
    }
    if (out_arr->Num > 4096)
    {
        log("[error] encode_carrier: absurd int count; aborting.");
        return false;
    }
    out_ints.assign(static_cast<const int32_t*>(out_arr->Data),
                    static_cast<const int32_t*>(out_arr->Data) + out_arr->Num);
    logf("[encode] carrier ints: num=%d first=[%d,%d,%d,%d]", static_cast<int>(out_ints.size()),
         out_ints.size() > 0 ? out_ints[0] : 0, out_ints.size() > 1 ? out_ints[1] : 0,
         out_ints.size() > 2 ? out_ints[2] : 0, out_ints.size() > 3 ? out_ints[3] : 0);
    return true;
}

void FreeTextMessages::run_self_test()
{
    if (!m_layout_ok)
    {
        log("[selftest] ABORT: dictionary TArray layout unverified.");
        return;
    }
    if (!m_fstring_ok)
    {
        log("[selftest] ABORT: FString layout unverified.");
        return;
    }

    // Step 1: IsWordEntryValid — a real entry should be valid, garbage should not.
    // This validates reference-struct param marshaling end to end. The param offset
    // is derived from the function's real ReturnValueOffset (a bool return sits first,
    // WordEntry is 8-aligned), cross-checked against ParmsSize before any call.
    if (m_fn_is_word_valid)
    {
        const uint16_t ret_off = m_fn_is_word_valid->GetReturnValueOffset();
        const uint16_t parms_size = m_fn_is_word_valid->GetParmsSize();
        uint16_t param_off = 0;
        if (ret_off != 0xFFFF)
        {
            param_off = static_cast<uint16_t>((ret_off + 1 + 7) & ~7u);
        }
        const bool layout_matches = (static_cast<uint32_t>(param_off) + sizeof(WordEntry) == parms_size);
        logf("[selftest] step1 IsWordEntryValid: ParmsSize=0x%04x RetOff=0x%04x -> param@0x%04x (expected total 0x%04x) %s",
             static_cast<unsigned>(parms_size), static_cast<unsigned>(ret_off), static_cast<unsigned>(param_off),
             static_cast<unsigned>(param_off + sizeof(WordEntry)), layout_matches ? "MATCH" : "MISMATCH");
        auto* words_raw = reinterpret_cast<uint8_t*>(m_dictionary) + OFF_DICT_WORDS;
        void* data = *reinterpret_cast<void**>(words_raw);
        int32_t num = *reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(words_raw) + 8);
        if (!layout_matches)
        {
            log("[selftest] step1: Parms layout unexpected; skipping (diagnostics log the real values).");
        }
        else if (!data || num <= 0)
        {
            log("[selftest] step1: Words array unavailable; skipping.");
        }
        else
        {
            auto run_valid = [&](const WordEntry& e, const char* label) {
                std::vector<uint8_t> parms(parms_size, 0);
                std::memcpy(parms.data() + param_off, &e, sizeof(WordEntry));
                if (!seh_process_event(m_static_cdo, m_fn_is_word_valid, parms.data()))
                {
                    logf("[selftest] step1 IsWordEntryValid(%s): exception 0x%08x", label, g_last_exception_code);
                    return;
                }
                const bool r = (ret_off != 0xFFFF) ? (parms[ret_off] != 0) : false;
                logf("[selftest] step1 IsWordEntryValid(%s) = %s", label, r ? "true" : "false");
            };
            auto* first = static_cast<WordEntry*>(data);
            run_valid(*first, "real Words[0]");
            WordEntry garbage{};
            garbage.ID = -42;
            run_valid(garbage, "garbage");
        }
    }

    // Step 2: inject a synthetic word.
    const std::wstring probe = L"FreeTextMessages self-test " + std::to_wstring(m_inject_counter);
    int32_t word_id = 0;
    if (!inject_word(probe, word_id))
    {
        log("[selftest] ABORT: injection failed.");
        return;
    }
    logf("[selftest] step2 injected id=%d text='%s' (session-only, in memory)", word_id, w2a(probe.c_str()).c_str());

    // Step 3: encode.
    std::vector<int32_t> ints;
    if (!encode_carrier(word_id, ints))
    {
        log("[selftest] ABORT: encode failed.");
        return;
    }

    // Step 4: decode.
    if (!m_fn_decode)
    {
        log("[selftest] ABORT: DecodeMessage not resolved.");
        return;
    }
    if (m_fn_decode->GetParmsSize() != sizeof(DecodeParms))
    {
        logf("[selftest] ABORT: DecodeMessage ParmsSize 0x%04x != expected 0x%04x.",
             static_cast<unsigned>(m_fn_decode->GetParmsSize()), static_cast<UINT16>(sizeof(DecodeParms)));
        return;
    }
    DecodeParms dparms{};
    std::memset(&dparms, 0, sizeof(dparms));
    // Message: TArray<int32> over our ints (local copy; engine reads during the call).
    dparms.Message.Data = ints.data();
    dparms.Message.Num = static_cast<int32_t>(ints.size());
    dparms.Message.Max = static_cast<int32_t>(ints.size());
    if (!seh_process_event(m_static_cdo, m_fn_decode, &dparms))
    {
        logf("[selftest] ABORT: DecodeMessage raised exception 0x%08x.", g_last_exception_code);
        return;
    }
    const auto* dec_arr = reinterpret_cast<const Unreal::FArrayI32*>(&dparms.Decoded.WordIDs);
    logf("[selftest] step4 decoded: TA=%d TB=%d Conj=%d WordIDs num=%d",
         dparms.Decoded.TemplateAID, dparms.Decoded.TemplateBID, dparms.Decoded.ConjunctionID,
         dec_arr->Num);
    std::wstring err;
    if (read_engine_fstring(dparms.OutError, err))
    {
        logf("[selftest] step4 decode error string: '%s'", w2a(err.c_str()).c_str());
    }
    if (dparms.OutError.Data)
    {
        Unreal::FMemory::Free(dparms.OutError.Data);
    }

    // Step 5: construct readable text.
    if (!m_fn_construct)
    {
        log("[selftest] ABORT: ConstructReadableTextFromDecodedMessage not resolved.");
        return;
    }
    const uint16_t ret_off = m_fn_construct->GetReturnValueOffset();
    logf("[selftest] step5 ConstructReadableText ReturnValueOffset=0x%04x ParmsSize=0x%04x",
         static_cast<unsigned>(ret_off), static_cast<unsigned>(m_fn_construct->GetParmsSize()));
    if (ret_off != 0xFFFF)
    {
        // FText return layout.
        if (m_fn_construct->GetParmsSize() != sizeof(ConstructTextParmsRet))
        {
            logf("[selftest] ABORT: Construct ParmsSize 0x%04x != expected 0x%04x (FText-return layout).",
                 static_cast<unsigned>(m_fn_construct->GetParmsSize()), static_cast<UINT16>(sizeof(ConstructTextParmsRet)));
            return;
        }
        ConstructTextParmsRet cparms{};
        std::memset(&cparms, 0, sizeof(cparms));
        std::memcpy(&cparms.Decoded, &dparms.Decoded, sizeof(EncodedMessage));
        if (!seh_process_event(m_static_cdo, m_fn_construct, &cparms))
        {
            logf("[selftest] ABORT: Construct raised exception 0x%08x.", g_last_exception_code);
            return;
        }
        logf("[selftest] step5 bIsDecoded=%d bIsOutMessage=%d", cparms.bIsDecoded ? 1 : 0, cparms.bIsOutMessage ? 1 : 0);
        const Unreal::FString s = seh_conv_text_to_string(*reinterpret_cast<const Unreal::FText*>(&cparms.ReturnValue));
        std::wstring value;
        const bool ok = read_engine_fstring(s, value);
        logf("[selftest] step5 readable text: '%s' (%s)", ok ? w2a(value.c_str()).c_str() : "<unreadable>",
             ok ? "read OK" : "read FAILED");
        const bool match = ok && value.find(probe) != std::wstring::npos;
        logf("[selftest] RESULT: %s (round-trip text %s the injected probe)", match ? "PASS" : "FAIL",
             match ? "contains" : "does NOT contain");
        if (s.Data)
        {
            Unreal::FMemory::Free(s.Data);
        }
    }
    else
    {
        log("[selftest] step5: no return value (unexpected); cannot verify readable text this way.");
    }
}

// ----------------------------------------------------------------------------
// Submit path
// ----------------------------------------------------------------------------
void FreeTextMessages::run_post(bool both_tiers)
{
    std::wstring text;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        text = m_buffer;
    }
    if (text.empty())
    {
        log("[post] nothing to post (composer buffer empty).");
        return;
    }
    logf("[post] === post start: text='%s' len=%zu ===", w2a(text.c_str()).c_str(), text.size());

    if (!resolve_all())
    {
        log("[post] ABORT: resolution incomplete.");
        return;
    }
    if (m_carrier_template_id == 0)
    {
        scan_templates(); // retry template discovery
    }

    // Inject the free text as a synthetic dictionary word.
    int32_t word_id = 0;
    if (!inject_word(text, word_id))
    {
        log("[post] ABORT: injection failed; cannot post free text.");
        return;
    }

    // Encode with the game's own encoder.
    std::vector<int32_t> ints;
    const bool encoded = encode_carrier(word_id, ints);

    // Actor count before (for spawn proof).
    m_actors_before = count_message_actors();
    logf("[post] message actors before: %d", m_actors_before);

    bool tier_b_ok = false;
    bool tier_a_ok = false;

    // Tier B: the game's own console command (handles player position itself).
    if (m_subsystem)
    {
        wchar_t cmd[128];
        swprintf(cmd, 128, L"DG.Debug.MPMS.PostMessage %d -1 -1 %d -1", m_carrier_template_id, word_id);
        alignas(8) uint8_t ar_buf[0x40]; // zeroed FOutputDevice stand-in (widget pattern)
        std::memset(ar_buf, 0, sizeof(ar_buf));
        logf("[post] tier B: console exec '%ls'", cmd);
        const bool rc = seh_process_console_exec(m_subsystem, cmd, ar_buf, m_subsystem);
        tier_b_ok = rc;
        logf("[post] tier B result: %s%s", rc ? "call_succeeded=true" : "call_succeeded=false",
             rc ? "" : (g_last_exception_code ? " (exception)" : ""));
    }
    else
    {
        log("[post] tier B skipped: no subsystem context.");
    }

    // Tier A: TryToPostMessage via ProcessEvent (explicit position control).
    if (both_tiers || !tier_b_ok)
    {
        if (m_fn_try_post && m_subsystem && encoded)
        {
            const uint16_t parms_size = m_fn_try_post->GetParmsSize();
            if (parms_size >= sizeof(PostParams))
            {
                std::vector<uint8_t> parms(parms_size, 0);
                PostParams pp{};
                std::memset(&pp, 0, sizeof(pp));
                // LevelName: empty FString for v1 (backend verdict logged below).
                // Location/Rotation: zeros for v1 (Tier B is the position-correct path).
                // MessageInfo: the encoded carrier ints.
                auto* msg_info = reinterpret_cast<Unreal::FArrayI32*>(&pp.MessageInfo);
                msg_info->Data = ints.data();
                msg_info->Num = static_cast<int32_t>(ints.size());
                msg_info->Max = static_cast<int32_t>(ints.size());
                std::memcpy(parms.data(), &pp, sizeof(pp));
                logf("[post] tier A: TryToPostMessage ParmsSize=0x%04x RetOff=0x%04x (level='', loc/rot=0)",
                     static_cast<unsigned>(parms_size),
                     static_cast<unsigned>(m_fn_try_post->GetReturnValueOffset()));
                const bool rc = seh_process_event(m_subsystem, m_fn_try_post, parms.data());
                tier_a_ok = rc;
                logf("[post] tier A result: %s%s", rc ? "call_succeeded=true" : "call_succeeded=false",
                     rc ? "" : (g_last_exception_code ? " (exception)" : ""));
            }
            else
            {
                logf("[post] tier A skipped: ParmsSize 0x%04x < PostParams 0x%04x.", static_cast<unsigned>(parms_size),
                     static_cast<unsigned>(sizeof(PostParams)));
            }
        }
        else
        {
            log("[post] tier A skipped (missing function, subsystem, or encode failed).");
        }
    }
    else
    {
        log("[post] tier A skipped: tier B succeeded (avoid duplicate post).");
    }

    // Spawn proof: count actors again.
    const int32_t actors_after = count_message_actors();
    logf("[post] message actors after: %d (before: %d) -> %s", actors_after, m_actors_before,
         actors_after > m_actors_before ? "actor spawned" : "no new actor observed (async backend?)");
    logf("[post] === post end: tierB=%s tierA=%s ===", tier_b_ok ? "ok" : "fail", tier_a_ok ? "ok" : "fail");

    // Clear the composer buffer after a submit attempt.
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_buffer.clear();
        log("[composer] buffer cleared after post.");
    }
}

// ----------------------------------------------------------------------------
// Key handling (keybind thread; never touches UObjects)
// ----------------------------------------------------------------------------
void FreeTextMessages::composer_char(wchar_t ch)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_buffer.size() >= m_text_max)
    {
        logf("[composer] cap reached (%u chars); ignoring '%lc'", static_cast<unsigned>(m_text_max), ch);
        return;
    }
    m_buffer.push_back(ch);
    logf("[composer] buffer='%s' (len=%zu)", w2a(m_buffer.c_str()).c_str(), m_buffer.size());
}

void FreeTextMessages::handle_key(Input::Key key)
{
    if (!m_build_ok)
    {
        return;
    }
    const bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;

    // Global keys.
    if (key == Input::Key::F8)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_capture = !m_capture;
        logf("[composer] capture %s (buffer='%s', cap=%u)", m_capture ? "ON" : "OFF",
             w2a(m_buffer.c_str()).c_str(), static_cast<unsigned>(m_text_max));
        return;
    }
    if (key == Input::Key::F9)
    {
        request(REQ_SELF_TEST, "self-test");
        return;
    }
    if (key == Input::Key::F10)
    {
        request(REQ_POST_BOTH, "post(both tiers)");
        return;
    }

    bool capturing = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        capturing = m_capture;
    }
    if (!capturing)
    {
        return; // character keys only matter while capturing
    }

    if (key == Input::Key::RETURN)
    {
        request(REQ_POST, "post");
        return;
    }
    if (key == Input::Key::BACKSPACE)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_buffer.empty())
        {
            m_buffer.pop_back();
            logf("[composer] buffer='%s' (len=%zu)", w2a(m_buffer.c_str()).c_str(), m_buffer.size());
        }
        return;
    }
    if (key == Input::Key::ESCAPE)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_capture = false;
        m_buffer.clear();
        log("[composer] cancelled (capture OFF, buffer cleared).");
        return;
    }

    // Character mapping (US layout).
    wchar_t ch = 0;
    if (key >= Input::Key::A && key <= Input::Key::Z)
    {
        ch = static_cast<wchar_t>(shift ? (L'A' + (key - Input::Key::A)) : (L'a' + (key - Input::Key::A)));
    }
    else if (key >= Input::Key::ZERO && key <= Input::Key::NINE)
    {
        static constexpr wchar_t k_shift_digits[10] = {L')', L'!', L'@', L'#', L'$', L'%', L'^', L'&', L'*', L'('};
        const int d = key - Input::Key::ZERO;
        ch = shift ? k_shift_digits[d] : static_cast<wchar_t>(L'0' + d);
    }
    else if (key == Input::Key::SPACE)
    {
        ch = L' ';
    }
    else
    {
        // Punctuation, US layout: {unshifted, shifted}.
        struct Punct
        {
            Input::Key key;
            wchar_t plain;
            wchar_t shifted;
        };
        static constexpr Punct k_punct[] = {
            {Input::Key::OEM_ONE, L';', L':'},   {Input::Key::OEM_PLUS, L'=', L'+'},
            {Input::Key::OEM_COMMA, L',', L'<'}, {Input::Key::OEM_MINUS, L'-', L'_'},
            {Input::Key::OEM_PERIOD, L'.', L'>'}, {Input::Key::OEM_TWO, L'/', L'?'},
            {Input::Key::OEM_THREE, L'`', L'~'}, {Input::Key::OEM_FOUR, L'[', L'{'},
            {Input::Key::OEM_FIVE, L'\\', L'|'}, {Input::Key::OEM_SIX, L']', L'}'},
            {Input::Key::OEM_SEVEN, L'\'', L'"'},
        };
        for (const Punct& p : k_punct)
        {
            if (key == p.key)
            {
                ch = shift ? p.shifted : p.plain;
                break;
            }
        }
    }
    if (ch != 0)
    {
        composer_char(ch);
    }
}

// ============================================================================
// UE4SS mod entry points
// ============================================================================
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