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
#include <condition_variable>
#include <deque>
#include <thread>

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
class UClass;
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
enum EFindName : int
{
    FNAME_Add = 0,
    FNAME_Find = 1,
};

class FName
{
public:
    // Imported from UE4SS.dll: FName(const wchar_t*, EFindName, void*).
    FName(const wchar_t* name, EFindName find_mode, void* unused);
    int32_t ComparisonIndex;
    int16_t Number;
};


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

// FUObjectHashTables::StaticFindObjectByPath - exported from UE4SS.dll (see
// src/ue4ss/names.txt). Undecorates to: static UObject* StaticFindObjectByPath
// (UClass*, const wchar_t*, bool, bool). Unlike UObjectGlobals::FindAllOf /
// FindFirstOf (match by short class name and never return class default
// objects), this resolves ANY object by its full object path, so it can reach
// BlueprintFunctionLibrary CDOs.
class FUObjectHashTables
{
public:
    static UObject* StaticFindObjectByPath(UClass* scope, const wchar_t* path, bool a3, bool a4);
};

namespace Hook
{
    template <typename T>
    class TCallbackIterationData; // opaque; only ever used as a reference parameter (UE4SS declares it `class` → mangles AEAV)

    using GlobalCallbackId = uint64_t;

    // Passed BY VALUE to UE4SS — layout must match UEPseudo's FCallbackOptions
    // exactly. Field names/order/types confirmed via C++20 designated
    // initializers in working UE4SS C++ mods (DinoBladeMod, LuaMod,
    // EventViewerMod): bOnce, bReadonly, OwnerModName, HookName. On Windows
    // RC::StringType == std::wstring (CharType == wchar_t).
    struct FCallbackOptions
    {
        bool bOnce;
        bool bReadonly;
        std::wstring OwnerModName;
        std::wstring HookName;
    };

    // Modern 2-arg overload (returns a hook handle). The legacy 1-arg overload
    // does NOT invoke the callback — verified live 2026-12-24: the pump never
    // fired through it while the game was fully loaded and ticking.
    GlobalCallbackId RegisterProcessEventPostCallback(
        std::function<void(TCallbackIterationData<void>&, UObject*, UFunction*, void*)> callback,
        FCallbackOptions options);
}

}} // namespace RC::Unreal

// Step 2 instrumentation (2026-12-24): UFunction pointers whose ProcessEvent Parms the pump
// dumps verbatim. The TryToPostMessage completion delegate executes through ProcessEvent, so
// pointer-matching these captures the backend response without binding a delegate (which
// reflection-less mods cannot do). Built once by name scan in build_post_watch().
static std::vector<Unreal::UFunction*> g_post_watch;
static bool g_post_watch_built = false;

static std::string hexd(const void* p, size_t n)
{
    static const char* H = "0123456789abcdef";
    const auto* b = static_cast<const unsigned char*>(p);
    std::string s;
    s.reserve(n * 2);
    for (size_t i = 0; i < n; ++i)
    {
        s += H[b[i] >> 4];
        s += H[b[i] & 0xF];
    }
    return s;
}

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

struct ConstructTextParmsRet // ...ConstructReadableTextFromDecodedMessage(const EncodedMessage&, bool, bool) -> FText
{
    EncodedMessage Decoded;    // @0x00  param 1
    bool bIsDecoded;           // @0x20  param 2
    bool bIsOutMessage;        // @0x21  param 3
    char ParamPad[6];          // @0x22  alignment padding up to the return value
    Unreal::FText ReturnValue; // @0x28  the function's real ReturnValueOffset
};
static_assert(sizeof(ConstructTextParmsRet) == 0x38);
static_assert(offsetof(ConstructTextParmsRet, ReturnValue) == 0x28);

// Dictionary member offsets (UDG_MPMS_Dictionary), verified against the dump.
constexpr size_t OFF_DICT_VALIDATION_ERRORS = 0x30;
constexpr size_t OFF_DICT_TEMPLATES = 0x40;
constexpr size_t OFF_DICT_WORDS = 0x50;
constexpr size_t OFF_DICT_CATEGORIES = 0x60;
constexpr size_t OFF_DICT_CONJUNCTIONS = 0x70;

// UDG_MPMessageSubsystem members.
constexpr size_t OFF_SUB_SETTINGS = 0x108;
constexpr size_t OFF_SUB_MESSAGE_ACTORS = 0x88; // TMap<FDG_MPMS_MessageId, ADG_MPMS_MessageActor*> MessageActors (DG.hpp:12197; route-b memory proof)
// UDG_MPMS_Settings members.
constexpr size_t OFF_SET_PROVIDER_CLASS = 0x58;
constexpr size_t OFF_SET_MESSAGE_ACTOR_CLASS = 0x60;
// NOTE: UDG_MPMS_Settings::MessagesDictionary @0x78 is a TSoftObjectPtr (0x28 bytes,
// DG.hpp:12186), NOT a raw UObject* -- never raw-deref it; GetMessagesDictionary()
// is the safe resolver for the dictionary object.
// UDG_MPMS_PostMessageWidget CDO.
constexpr size_t OFF_WIDGET_TEXT_MAX_LEN = 0x4C0;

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

// Conv_StringToText: resolve a UKismetTextLibrary context (CDO, else UClass) in resolve_all and
// call Conv_StringToText via ProcessEvent (seh_process_event supplies the SEH guard + [pe]
// logging + ParmsSize/RetOff). The runtime object name STRIPS the U-prefix ("KismetTextLibrary").
// The UE4SS bridge fallback was REMOVED (director 2026-12-24): UE4SS's
// UKismetTextLibrary::Conv_StringToText bridge hard-crashes the process and SEH cannot catch it
// (silent WER AppCrash, no UECC). If the context is unresolved, fail cleanly with an empty FText.
// Parms: the FString param is copied by value at offset 0 (0x10); the FText return lands at the
// UFunction's ReturnValueOffset.
__declspec(noinline) Unreal::FText seh_conv_string_to_text(Unreal::UObject* cdo, Unreal::UFunction* fn, const Unreal::FString& s)
{
    if (cdo && fn)
    {
        Unreal::FText result{};
        const uint16_t ret_off = fn->GetReturnValueOffset();
        uint8_t buf[64] = {};
        std::memcpy(buf, &s, sizeof(s));
        if (seh_process_event(cdo, fn, buf))
        {
            std::memcpy(&result, buf + ret_off, sizeof(result));
        }
        return result;
    }
    log("[seh] conv_string_to_text: CDO/UFunction unresolved; UE4SS bridge removed (crash-prone); empty FText.");
    return Unreal::FText{};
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

// SEH-guarded bulk qword read: returns false (and sets g_last_exception_code) if src
// faults, so an unverified pointer/offset logs garbage instead of crashing the game.
__declspec(noinline) bool seh_read_qwords(const void* src, int count, uint64_t* out)
{
    __try
    {
        const auto* p = reinterpret_cast<const uint64_t*>(src);
        for (int i = 0; i < count; ++i)
        {
            out[i] = p[i];
        }
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        g_last_exception_code = GetExceptionCode();
        return false;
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
    // Engine FStrings can report Num past the terminator (observed: the '{0}' template read back with a trailing NUL, breaking exact comparisons); cut at the first NUL.
    const size_t nul = out.find(L'\0');
    if (nul != std::wstring::npos)
    {
        out.resize(nul);
    }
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
        REQ_CONSOLE_EXP = 5,
        REQ_POST_REAL = 6,
    };

    // Keybind thread -> game-thread pump.
    std::atomic<uint8_t> m_request{REQ_NONE};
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
    std::string m_last_post_summary{"(no post yet)"};
    Unreal::UFunction* m_fn_recv_watch{nullptr};
    std::mutex m_msg_fetch_mtx;
    std::string m_msg_fetch_log;
    std::atomic<bool> m_msg_fetch_ready{false};
    void request(uint8_t req, const char* what);

    // Composer state (mutex: keybind thread mutates, pump reads).
    std::mutex m_mutex;
    bool m_capture{false};
    std::wstring m_buffer;
    uint32_t m_text_max{64};
    int32_t m_force_word_id{-1}; // F12 control: post this real dictionary word id instead of injecting.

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
    Unreal::UObject* m_text_lib_cdo{};  // UKismetTextLibrary CDO = context for Conv_StringToText
    bool m_text_lib_cdo_tried{false}; // Engine CDO lookup attempted once (never resolves in this build; skip slow full-scan retries)
    Unreal::UFunction* m_fn_conv_str{}; // Conv_StringToText UFunction (called via ProcessEvent)
    uintptr_t m_exe_base{0};            // exe image base (game-array validation range check)
    uint32_t m_exe_size{0};             // exe image size (game-array validation range check)
    Unreal::UFunction* m_fn_get_dict{};
    Unreal::UFunction* m_fn_is_word_valid{};
    Unreal::UFunction* m_fn_encode{};
    Unreal::UFunction* m_fn_decode{};
    Unreal::UFunction* m_fn_construct{};
    Unreal::UFunction* m_fn_is_enabled{};
    Unreal::UFunction* m_fn_try_post{};
    Unreal::UObject* m_player_controller{}; // local player controller (cached; post position source)
    uint64_t m_last_char_state{0};          // shifted-key poll edge-detect bitmask (game thread)

    int32_t m_carrier_template_id{-1}; // the "{0}" template entry (-1 = unresolved)
    int32_t m_carrier_template_slots{0};
    uint32_t m_inject_counter{0};
    std::wstring m_message_actor_class_name;
    bool m_actors_counted{false};
    int32_t m_actors_before{0};

    // Pump + request processing (game thread).
    void pump(Unreal::UObject* obj, Unreal::UFunction* fn, void* parms);
    void process_request(uint8_t req);
    void cli_worker_loop();
    std::string cli_run(const std::string& cmd);
    std::string cli_continue();
    std::string cli_my_messages();
    std::string cli_key(const std::string& rest);
    std::string cli_probe(const std::string& rest);
    std::string cli_msgs();
    void capture_received_messages(void* parms);
    std::string cli_hud();
    std::string cli_mpfind();
    std::string cli_mpopen();
    std::string cli_key2(const std::string& rest);
    void run_diagnostics();
    void run_self_test();
    void run_post(bool both_tiers);
    void build_post_watch();
    void run_console_experiment();

    // Helpers (game thread).
    bool resolve_all();
    bool verify_dictionary_layout();
    void scan_templates();
    bool inject_word(const std::wstring& text, int32_t& out_id);
    bool encode_carrier(int32_t word_id, std::vector<int32_t>& out_ints);
    void log_function_info(const char* name, Unreal::UFunction* fn);
    bool validate_game_array(const char* what, void* data, int32_t num, int32_t max);
    int32_t count_message_actors();
    bool resolve_player_controller();
    bool read_actor_transform(Unreal::UObject* actor, double out_loc[3], double out_rot[3], bool& out_has_rot);
    void log_message_actors_tmap(const char* where); // route-b: dump subsystem MessageActors TMap after a post
    static std::wstring class_name_from_full_name(const std::wstring& full_name);

    // Key handling (keybind thread; no UObject access).
    void handle_key(Input::Key key);
    void composer_char(wchar_t ch);
    void poll_shifted_chars();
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
    m_exe_base = reinterpret_cast<uintptr_t>(base);
    m_exe_size = size_of_image;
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

FreeTextMessages::~FreeTextMessages()
{
    log("[init] FreeTextMessages destructor (uninstall). NOTE: the game-thread pump callback "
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
    if (g_instance == this)
    {
        g_instance = nullptr;
    }
    // NOTE: no truncate-on-unload. resolve_all() can swap m_dictionary for a fresh
    // instantiation, and truncating the CURRENT dictionary to a stale baseline would
    // delete legitimate Words entries. Unload only happens at process exit, where the
    // dictionary memory dies with the process anyway, so the truncate was pure risk.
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
        register_keydown_event(Input::Key::F6, [this]() { handle_key(Input::Key::F6); });
        register_keydown_event(Input::Key::F11, [this]() { handle_key(Input::Key::F11); });
        register_keydown_event(Input::Key::F12, [this]() { handle_key(Input::Key::F12); });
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
        log("[init] keybinds registered: F8=composer, F9=self-test, F6=post(both tiers), F11=console-exp, "
            "F12=post-real-word-control, Enter=post, Backspace=delete, Esc=cancel, "
            "A-Z 0-9 space + punctuation (US layout).");
    }
    if (!m_pump_registered)
    {
        m_pump_registered = true;
        Unreal::Hook::RegisterProcessEventPostCallback(
            [this](Unreal::Hook::TCallbackIterationData<void>&, Unreal::UObject* obj, Unreal::UFunction* fn, void* parms) { pump(obj, fn, parms); },
            Unreal::Hook::FCallbackOptions{false, true, L"FreeTextMessages", L"GameThreadPump"});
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

void FreeTextMessages::pump(Unreal::UObject* obj, Unreal::UFunction* fn, void* parms)
{
    if (!m_build_ok)
    {
        return;
    }
    // Engine work (ProcessEvent, FText conversion) must run on the game thread. This
    // post-callback fires on EVERY thread that calls ProcessEvent; a worker-thread run
    // crashed the game live (2026-12-24). Skip non-game-thread callbacks, leaving the
    // request pending for a game-thread one. IsInGameThread() throws before the first
    // UGameEngine::Tick ("GetGameThreadId called too early"); treat that as "not yet".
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
        // Step 2: verbatim Parms dump for watched post/message functions (backend response).
        if (fn && !g_post_watch.empty())
        {
            for (auto* w : g_post_watch)
            {
                if (w == fn)
                {
                    const uint16_t psz = fn->GetParmsSize();
                    const size_t n = static_cast<size_t>(psz < 0x80 ? psz : 0x80);
                    logf("[pe-watch] fn=%s obj=%s parms=%s", w2a(reinterpret_cast<Unreal::UObject*>(fn)->GetFullName(nullptr).c_str()).c_str(),
                         obj ? w2a(obj->GetFullName(nullptr).c_str()).c_str() : "null",
                         parms ? hexd(parms, n).c_str() : "null");
                    break;
                }
            }
        }
        poll_shifted_chars(); // shifted-key delivery (UE4SS keydown misses shifted keys)
        if (fn && fn == m_fn_recv_watch)
        {
            capture_received_messages(parms);
        }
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
                cli_res = "ERR exception in CLI handler";
            }
            {
                std::lock_guard<std::mutex> lock(m_cli_result_mtx);
                m_cli_result = cli_res;
            }
            m_cli_result_ready.store(true);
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
            log("[pump] first post-callback fired (game-thread pump active)");
        }
        process_request(req);
    }
    catch (...)
    {
        log("[error] uncaught C++ exception in pump; request aborted (game unaffected).");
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
    case REQ_POST_REAL: {
        resolve_all(); // refresh the dictionary pointer first: reading cached m_dictionary here aborted on stale pointers.
        // Control: post the first real dictionary word through the same Tier A path. If this
        // leaves an entry and synthetic 421 leaves none, the silent drop is word-id-specific
        // (backend existence gate), not a client-side gate on all posts.
        int32_t real_id = -1;
        if (m_dictionary && m_layout_ok)
        {
            auto* words_raw = reinterpret_cast<uint8_t*>(m_dictionary) + OFF_DICT_WORDS;
            void* wdata = *reinterpret_cast<void**>(words_raw);
            const int32_t wnum = *reinterpret_cast<int32_t*>(words_raw + 8);
            const int32_t wmax = *reinterpret_cast<int32_t*>(words_raw + 12);
            if (wdata && wnum > 0 && validate_game_array("post_real:Words", wdata, wnum, wmax))
            {
                real_id = static_cast<WordEntry*>(wdata)[0].ID;
            }
        }
        if (real_id < 0)
        {
            log("[post] REAL-WORD CONTROL: could not read Words[0].ID; abort.");
        }
        else
        {
            m_force_word_id = real_id;
            logf("[post] REAL-WORD CONTROL: posting real word id %d", real_id);
            run_post(false);
        }
        break;
    }
    case REQ_CONSOLE_EXP:
        run_console_experiment();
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

bool FreeTextMessages::validate_game_array(const char* what, void* data, int32_t num, int32_t max)
{
    // Sanity-check a game TArray<{Data,Num,Max}> before any read/write through it. Returns
    // false (and logs) on anything that smells like a stale/GC'd/corrupt pointer, so a bad
    // array is never dereferenced. The exe-image range check catches the garbage reads seen
    // live 2026-12-24 (a dangling dictionary's data pointer landed inside the exe image).
    if (num < 0)
    {
        logf("[validate] %s: BAIL num<0 (%d)", what, num);
        return false;
    }
    if (num > 0 && !data)
    {
        logf("[validate] %s: BAIL num>0 (%d) but data null", what, num);
        return false;
    }
    if (num > max)
    {
        logf("[validate] %s: BAIL num(%d) > max(%d)", what, num, max);
        return false;
    }
    if (num > 10000)
    {
        logf("[validate] %s: BAIL num(%d) > 10000 (implausible for a game array)", what, num);
        return false;
    }
    if (num > 0 && data && m_exe_base)
    {
        const uintptr_t p = reinterpret_cast<uintptr_t>(data);
        if (p >= m_exe_base && p < m_exe_base + m_exe_size)
        {
            logf("[validate] %s: BAIL data %p inside exe image [%p,%p)", what, data,
                 reinterpret_cast<void*>(m_exe_base), reinterpret_cast<void*>(m_exe_base + m_exe_size));
            return false;
        }
    }
    logf("[validate] %s: OK data=%p num=%d max=%d", what, data, num, max);
    return true;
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

// Route-b memory proof (director 2026-12-24): dump the subsystem's MessageActors TMap
// (DG.hpp:12197, TMap<FDG_MPMS_MessageId, ADG_MPMS_MessageActor*> @ subsystem+0x88) so a
// post can be proven from memory even if the visual surfaces fail. The TMap member order
// is a HYPOTHESIS (UE default-allocator TMap: A{Slots@0x00,Num@0x08,NumElements@0x0C} or
// B{Num@0x00,NumElements@0x04,Slots@0x08}); the raw 0x50 bytes are dumped as ground truth
// and the slot array is only walked (under SEH) when a count interpretation passes sanity
// checks, so a wrong offset logs garbage instead of faulting. 0x88+0x50=0xD8 stays below
// OFF_SUB_SETTINGS (0x108), which resolve_all already dereferences, keeping the read inside
// the subsystem object.
void FreeTextMessages::log_message_actors_tmap(const char* where)
{
    if (!m_subsystem)
    {
        logf("[tmap] (%s) no subsystem; skip", where);
        return;
    }
    auto* tmap = reinterpret_cast<uint8_t*>(m_subsystem) + OFF_SUB_MESSAGE_ACTORS;
    uint64_t raw[10] = {0};
    if (!seh_read_qwords(tmap, 10, raw))
    {
        logf("[tmap] (%s) raw read faulted (code 0x%08x); subsystem+%#zx invalid", where, g_last_exception_code,
             OFF_SUB_MESSAGE_ACTORS);
        return;
    }
    logf("[tmap] (%s) MessageActors TMap @ subsystem+%#zx raw:", where, OFF_SUB_MESSAGE_ACTORS);
    for (int i = 0; i < 10; ++i)
    {
        logf("[tmap]   +%02zx: 0x%016llx", static_cast<size_t>(i) * 8, static_cast<unsigned long long>(raw[i]));
    }
    // little-endian: the qword at 0x08 holds Num (low 32) then NumElements (high 32).
    const void* slots_a = reinterpret_cast<const void*>(raw[0]);
    const int32_t num_a = static_cast<int32_t>(raw[1] & 0xFFFFFFFFu);
    const int32_t elems_a = static_cast<int32_t>(raw[1] >> 32);
    const int32_t num_b = static_cast<int32_t>(raw[0] & 0xFFFFFFFFu);
    const int32_t elems_b = static_cast<int32_t>(raw[0] >> 32);
    const void* slots_b = reinterpret_cast<const void*>(raw[1]);
    const auto cnt_ok = [](int32_t num, int32_t elems) {
        return num >= 0 && num <= 1000000 && elems >= 0 && elems <= num;
    };
    const bool a_ok = cnt_ok(num_a, elems_a);
    const bool b_ok = cnt_ok(num_b, elems_b);
    logf("[tmap] (%s) A{Slots=%p Num=%d Elems=%d ok=%d} | B{Num=%d Elems=%d Slots=%p ok=%d}", where, slots_a, num_a,
         elems_a, a_ok ? 1 : 0, num_b, elems_b, slots_b, b_ok ? 1 : 0);
    const void* slots = nullptr;
    int32_t elems = 0;
    const char* which = "";
    if (a_ok)
    {
        which = "A";
        slots = slots_a;
        elems = elems_a;
    }
    else if (b_ok)
    {
        which = "B";
        slots = slots_b;
        elems = elems_b;
    }
    if (which[0] == '\0')
    {
        log("[tmap] no sane count interpretation; raw dump above is ground truth (offset hypothesis wrong).");
        return;
    }
    logf("[tmap] (%s) MessageActors count (layout %s) = %d", where, which, elems);
    if (elems <= 0)
    {
        return; // empty TMap: nothing to walk
    }
    const uintptr_t u = reinterpret_cast<uintptr_t>(slots);
    if (u == 0 || (u >> 47) != 0)
    {
        logf("[tmap] (%s) elems=%d but Slots=%p not canonical; skipping slot walk", where, elems, slots);
        return;
    }
    int n = elems < 4 ? elems : 4;
    uint64_t sw[8] = {0};
    int qw = n * 2;
    if (qw > 8)
    {
        qw = 8;
    }
    if (seh_read_qwords(slots, qw, sw))
    {
        for (int i = 0; i < qw; ++i)
        {
            logf("[tmap]   slot[%d].q%d = 0x%016llx", i / 2, i % 2, static_cast<unsigned long long>(sw[i]));
        }
    }
    else
    {
        logf("[tmap] (%s) slot-array read faulted (code 0x%08x); layout %s Slots offset likely wrong", where,
             g_last_exception_code, which);
    }
}

bool FreeTextMessages::resolve_all()
{
    // No early return: the cached dictionary can be GC'd between uses, so the GetMessagesDictionary re-resolve below must run on EVERY call (the !m_* guards keep the rest cheap).

    if (!m_subsystem)
    {
        std::vector<Unreal::UObject*> found;
        Unreal::UObjectGlobals::FindAllOf(L"DG_MPMessageSubsystem", found);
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
            if (m_diag_attempts <= 3 || m_diag_attempts % 20 == 0)
            {
                logf("[diag] subsystem not found yet (attempt %d); will retry", m_diag_attempts);
            }
            if (m_diag_attempts < 600)
            {
                // Silent re-queue (only when nothing newer is pending): the game is
                // still initializing, so retry on later ProcessEvents until the
                // GameInstance subsystem exists.
                uint8_t expected = REQ_NONE;
                m_request.compare_exchange_strong(expected, REQ_DIAGNOSTICS);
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
        // FindAllOf/FindFirstOf only return non-default INSTANCES matched by
        // short class name, so a BlueprintFunctionLibrary (which has no
        // instances) is never found - and its only object is the CDO.
        // StaticFindObjectByPath resolves an object by its full path and DOES
        // return CDOs. UDG_StaticFunc_MPMS is in package DG (the settings CDO
        // log line confirms), so its CDO path is
        // "/Script/DG.Default__DG_StaticFunc_MPMS". The (nullptr, path, false,
        // true) arguments mirror RE-UE4SS Profilers.cpp:622.
        m_static_cdo = Unreal::FUObjectHashTables::StaticFindObjectByPath(
            nullptr, L"/Script/DG.Default__DG_StaticFunc_MPMS", false, true);
        if (m_static_cdo)
        {
            logf("[diag] StaticFunc CDO = %s", w2a(m_static_cdo->GetFullName(nullptr).c_str()).c_str());
        }
        else
        {
            log("[error] DG_StaticFunc_MPMS CDO not found (StaticFindObjectByPath returned null).");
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

    // UKismetTextLibrary context + Conv_StringToText UFunction. The runtime object name STRIPS the
    // class U-prefix (working precedent: dump class UDG_StaticFunc_MPMS resolves as object
    // "DG_StaticFunc_MPMS"), so search "KismetTextLibrary" (CDO:
    // /Script/Engine.Default__KismetTextLibrary; UClass: /Script/Engine.KismetTextLibrary). The C++
    // name "UKismetTextLibrary" failed live 2026-12-24 (both null). Prefer the CDO as the
    // ProcessEvent context, fall back to the UClass; a static UFUNCTION's native exec ignores the
    // context (Shipping has no validation), so either resolves the call. Parms: the const FString&
    // is stored BY VALUE at offset 0 (the convention the working IsWordEntryValid step1 call uses);
    // the FText return lands at ReturnValueOffset.
    if (!m_text_lib_cdo_tried)
    {
        m_text_lib_cdo_tried = true;

        auto resolve_path = [](const wchar_t* path) -> Unreal::UObject*
        {
            Unreal::UObject* o = Unreal::FUObjectHashTables::StaticFindObjectByPath(nullptr, path, false, true);
            if (!o)
            {
                o = Unreal::FUObjectHashTables::StaticFindObjectByPath(nullptr, path, false, false);
            }
            return o;
        };

        // The runtime object name STRIPS the class U-prefix (working precedent: the dump class
        // UDG_StaticFunc_MPMS resolves as object "DG_StaticFunc_MPMS"). Search the STRIPPED
        // name "KismetTextLibrary", not the C++ name "UKismetTextLibrary".
        m_text_lib_cdo = resolve_path(L"/Script/Engine.Default__KismetTextLibrary");
        logf("[diag] textlib CDO   /Script/Engine.Default__KismetTextLibrary -> %s",
             m_text_lib_cdo ? w2a(m_text_lib_cdo->GetFullName(nullptr).c_str()).c_str() : "null");

        Unreal::UObject* textlib_class = resolve_path(L"/Script/Engine.KismetTextLibrary");
        logf("[diag] textlib class /Script/Engine.KismetTextLibrary          -> %s",
             textlib_class ? w2a(textlib_class->GetFullName(nullptr).c_str()).c_str() : "null");

        if (!textlib_class)
        {
            // Fallback: FindAllOf iterates the full object array (StaticFindObjectByPath is
            // hash-based). Enumerate UClasses and match KismetTextLibrary by last component.
            std::vector<Unreal::UObject*> all_classes;
            Unreal::UObjectGlobals::FindAllOf(L"Class", all_classes);
            logf("[diag] textlib FindAllOf(Class) count=%d", static_cast<int>(all_classes.size()));
            const std::wstring want = L"KismetTextLibrary";
            for (Unreal::UObject* c : all_classes)
            {
                if (!c)
                {
                    continue;
                }
                std::wstring full = c->GetFullName(nullptr);
                const size_t dot = full.rfind(L'.');
                std::wstring name = (dot == std::wstring::npos) ? full : full.substr(dot + 1);
                while (!name.empty()
                    && (name.back() == L'\'' || name.back() == L'"' || name.back() == L' '))
                {
                    name.pop_back();
                }
                if (name == want || name == L"UKismetTextLibrary")
                {
                    textlib_class = c;
                    logf("[diag] textlib found UClass via Class scan: %s", w2a(full.c_str()).c_str());
                    break;
                }
            }
            if (!textlib_class)
            {
                log("[diag] textlib KismetTextLibrary not found in Class scan either.");
            }
        }

        std::vector<Unreal::UObject*> tls;
        Unreal::UObjectGlobals::FindAllOf(L"KismetTextLibrary", tls);
        logf("[diag] textlib FindAllOf(KismetTextLibrary) count=%d", static_cast<int>(tls.size()));

        // ProcessEvent context: CDO preferred, else the UClass (static functions ignore context).
        Unreal::UObject* ctx = m_text_lib_cdo ? m_text_lib_cdo : textlib_class;
        if (ctx)
        {
            m_text_lib_cdo = ctx; // seh_conv_string_to_text's context argument.
            if (!m_fn_conv_str)
            {
                m_fn_conv_str = ctx->GetFunctionByName(L"Conv_StringToText");
                if (!m_fn_conv_str)
                {
                    m_fn_conv_str = ctx->GetFunctionByNameInChain(L"Conv_StringToText");
                }
            }
            logf("[diag] textlib context = %s", w2a(ctx->GetFullName(nullptr).c_str()).c_str());
        }
        log_function_info("UKismetTextLibrary::Conv_StringToText", m_fn_conv_str);
        if (!m_text_lib_cdo || !m_fn_conv_str)
        {
            log("[warn] UKismetTextLibrary context/Conv UFunction unresolved; Conv falls back to the UE4SS bridge (crash-prone).");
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

    // Route 1: keep the per-call settings refresh (subsystem+0x108 is a raw UObject*,
    // the same deref pattern the initial resolution above uses). The dictionary itself
    // comes from GetMessagesDictionary(): settings+0x78 is a TSoftObjectPtr (0x28
    // bytes, DG.hpp:12186), NOT a raw UObject* -- never raw-deref it here.
    Unreal::UObject* settings_now = m_subsystem
                                        ? *reinterpret_cast<Unreal::UObject**>(
                                              reinterpret_cast<uint8_t*>(m_subsystem) + OFF_SUB_SETTINGS)
                                        : nullptr;
    if (settings_now && settings_now != m_settings)
    {
        m_settings = settings_now;
    }
    // Re-resolve on every call: a cached m_dictionary can be collected by GC between
    // uses (live 2026-12-24: a ~60s-old pointer read back as garbage). GetMessagesDictionary
    // is cheap, so refreshing here keeps the self-test/post on a live dictionary.
    if (m_fn_get_dict && m_static_cdo)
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
    }
    if (!m_dictionary)
    {
        // Fallback: the dictionary is a UDG_MPMS_Dictionary data asset
        // (DA_MPMS_MessagesDictionary). FindAllOf matches by CLASS name;
        // skip the CDO and take the real asset instance.
        std::vector<Unreal::UObject*> dicts;
        Unreal::UObjectGlobals::FindAllOf(L"DG_MPMS_Dictionary", dicts);
        logf("[diag] DG_MPMS_Dictionary objects: %d", static_cast<int>(dicts.size()));
        for (Unreal::UObject* o : dicts)
        {
            if (!o)
            {
                continue;
            }
            std::wstring full = o->GetFullName(nullptr);
            logf("[diag]   dict candidate = %s", w2a(full.c_str()).c_str());
            if (full.find(L"Default__") == std::wstring::npos)
            {
                m_dictionary = o;
                break;
            }
        }
        if (m_dictionary)
        {
            logf("[diag] dictionary (via DG_MPMS_Dictionary asset) = %s",
                 w2a(m_dictionary->GetFullName(nullptr).c_str()).c_str());
        }
        else
        {
            log("[warn] DG_MPMS_Dictionary asset not found either.");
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
            logf("[diag] template[%d] id=%d slots=%d len=%zu text='%s'", i, entries[i].ID, entries[i].SlotCount,
                 value.size(), w2a(value.c_str()).c_str());
            if (m_carrier_template_id == -1 && value == L"{0}")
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
    if (m_carrier_template_id == -1)
    {
        log("[warn] no '{0}' template found; carrier encoding will fail until one is identified.");
    }
}

void FreeTextMessages::run_diagnostics()
{
    if (!resolve_all())
    {
        return; // resolve_all rate-limited-logs and silently re-queues for retry
    }
    log("[diag] === diagnostics start ===");
    logf("[diag] on_ui_init fired: %s", m_ui_init_fired ? "yes" : "no");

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
            logf("[diag] FString probe: Words[0] id=%d Num=%d text='%s' (read %s, len=%zu)", first->ID, s.Num,
                 ok ? w2a(value.c_str()).c_str() : "<unreadable>", ok ? "OK" : "FAILED", value.size());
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
    Unreal::UObject* widget_cdo = nullptr;
    {
        // FindFirstOf/FindAllOf match by short CLASS name (not "Default__U...").
        // The widget is a UUserWidget; its CDO holds the TextMaxLen default.
        std::vector<Unreal::UObject*> widgets;
        Unreal::UObjectGlobals::FindAllOf(L"DG_MPMS_PostMessageWidget", widgets);
        logf("[diag] DG_MPMS_PostMessageWidget objects: %d", static_cast<int>(widgets.size()));
        for (Unreal::UObject* o : widgets)
        {
            if (!o)
            {
                continue;
            }
            std::wstring full = o->GetFullName(nullptr);
            if (full.find(L"Default__") != std::wstring::npos)
            {
                widget_cdo = o;
                break;
            }
        }
    }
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

// Console-command experiment (director 2026-12-24): the in-game console is NOT reachable via
// synthetic keys on this build (~ and / do not open it; / leaves a dimmed screen), so drive the
// game's own DG.Debug.MPMS.* console commands through UObject::ProcessConsoleExec (SEH-guarded,
// zeroed FOutputDevice stand-in as in Tier B). Console TEXT output is not capturable here, so
// decode verification relies on IsEnabled + per-call rc/exception + any game-side logging.
void FreeTextMessages::run_console_experiment()
{
    log("[exp] === console experiment start ===");
    resolve_all();
    if (!m_subsystem)
    {
        log("[exp] ABORT: no subsystem context (resolve failed).");
        return;
    }

    auto run_cmd = [&](const wchar_t* cmd, const char* label) {
        alignas(8) uint8_t ar_buf[0x40]; // zeroed FOutputDevice stand-in (Tier B pattern)
        std::memset(ar_buf, 0, sizeof(ar_buf));
        g_last_exception_code = 0;
        logf("[exp] exec '%ls' (%s)", cmd, label);
        const bool rc = seh_process_console_exec(m_subsystem, cmd, ar_buf, m_subsystem);
        logf("[exp] '%ls' -> rc=%s%s", cmd, rc ? "true" : "false",
             rc ? "" : (g_last_exception_code ? " (exception)" : " (false, no exception)"));
        if (!rc && g_last_exception_code)
        {
            logf("[exp]   exception code 0x%08x", g_last_exception_code);
        }
        return rc;
    };

    // Step 1: enable MPMS (gates the DG.Debug.MPMS.* commands).
    run_cmd(L"DG.Setting.MPMS.Enabled 1", "enable MPMS");

    // Step 2: re-run diagnostics to report IsEnabled after enabling.
    run_diagnostics();

    // Real dictionary word id for the negative control (Words[0].ID, WordEntry.ID @0).
    int32_t real_word_id = -1;
    if (m_dictionary)
    {
        auto* words_raw = reinterpret_cast<uint8_t*>(m_dictionary) + OFF_DICT_WORDS;
        void* data = *reinterpret_cast<void**>(words_raw);
        int32_t num = *reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(words_raw) + 8);
        if (data && num > 0)
        {
            real_word_id = *reinterpret_cast<int32_t*>(data);
            logf("[exp] real word id (Words[0].ID) = %d (num=%d)", static_cast<int>(real_word_id), static_cast<int>(num));
        }
    }

    log_message_actors_tmap("exp:before");

    // Step 3: negative control — PostMessage a REAL word id, then GetPlayerMessages.
    if (real_word_id >= 0)
    {
        wchar_t cmd[160];
        swprintf(cmd, 160, L"DG.Debug.MPMS.PostMessage 9 -1 -1 %d -1", static_cast<int>(real_word_id));
        run_cmd(cmd, "post real word");
    }
    run_cmd(L"DG.Debug.MPMS.GetPlayerMessages", "get player messages (real)");

    // Step 4: synthetic — PostMessage the injected synthetic id, then GetPlayerMessages.
    // (The synthetic word is injected by the F9 self-test; run F9 first if not yet injected.)
    // [f11fix] Derive the synthetic id from the dictionary at runtime instead of
    // hardcoding it. inject_word appends the entry and sets its ID to the append
    // index, so the most recent injected word is the LAST entry: Words[num-1].ID.
    // (The old hardcoded -1000001 posted an invalid id that DecodeMessage rejects;
    // hardcoding 421 would go stale if the word is injected more than once.)
    int32_t synthetic_word_id = -1;
    if (m_dictionary)
    {
        auto* words_raw = reinterpret_cast<uint8_t*>(m_dictionary) + OFF_DICT_WORDS;
        void* sdata = *reinterpret_cast<void**>(words_raw);
        int32_t snum = *reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(words_raw) + 8);
        if (sdata && snum > 0)
        {
            synthetic_word_id = *reinterpret_cast<int32_t*>(
                reinterpret_cast<uint8_t*>(sdata) + static_cast<size_t>(snum - 1) * sizeof(WordEntry));
            logf("[exp] synthetic word id (Words[%d].ID) = %d (num=%d)",
                 static_cast<int>(snum - 1), static_cast<int>(synthetic_word_id), static_cast<int>(snum));
        }
    }
    if (synthetic_word_id >= 0)
    {
        wchar_t cmd[160];
        swprintf(cmd, 160, L"DG.Debug.MPMS.PostMessage 9 -1 -1 %d -1", static_cast<int>(synthetic_word_id));
        run_cmd(cmd, "post synthetic word");
        run_cmd(L"DG.Debug.MPMS.GetPlayerMessages", "get player messages (synthetic)");
    }
    else
    {
        log("[exp] no synthetic word in dictionary -- run F9 (self-test) first; skipping synthetic leg.");
    }

    log_message_actors_tmap("exp:after");

    log("[exp] === console experiment end ===");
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
    if (!validate_game_array("inject_word:Words", data, num, max))
    {
        log("[error] inject_word: Words array failed validation; refusing to inject.");
        return false;
    }

    // Build an engine FString for the text, then a native FText via the game's own converter.
    const int len = static_cast<int>(text.size());
    Unreal::FString src{nullptr, 0, 0};
    if (len > 0)
    {
        src.Data = reinterpret_cast<wchar_t*>(Unreal::FMemory::Malloc(static_cast<size_t>(len + 2) * 2, 16));
        if (!src.Data)
        {
            log("[error] inject_word: FMemory::Malloc failed.");
            return false;
        }
        logf("[inject] FMemory::Malloc ok: ptr=%p (len=%d, buffer %d wchar)", src.Data, len, len + 2);
        std::memset(src.Data, 0, static_cast<size_t>(len + 2) * 2);
        std::memcpy(src.Data, text.c_str(), static_cast<size_t>(len + 1) * 2);
        // Engine FStrings count the terminator in Num (live-verified: 'Earth Dream' -> Num=12 for 11 chars).
        // One extra zeroed wchar of slack: engine-side FString ops may touch Data[Num].
        src.Num = len + 1;
        src.Max = len + 2;
        logf("[inject] src FString built: Data=%p Num=%d Max=%d", src.Data, src.Num, src.Max);
    }
    const Unreal::FText text_value = seh_conv_string_to_text(m_text_lib_cdo, m_fn_conv_str, src);
    logf("[inject] Conv_StringToText returned: exc=0x%08x FText=0x%016llx_%016llx", g_last_exception_code,
         static_cast<unsigned long long>(reinterpret_cast<const uint64_t*>(&text_value)[1]),
         static_cast<unsigned long long>(reinterpret_cast<const uint64_t*>(&text_value)[0]));
    if (src.Data)
    {
        Unreal::FMemory::Free(src.Data);
        log("[inject] src FString freed.");
    }

    // Append a WordEntry. Prefer in-place (Num < Max); otherwise realloc (session-only leak).
    WordEntry entry{};
    // [wordfix] The synthetic word's ID must be its dictionary index (num), NOT a
    // negative sentinel. DecodeMessage range-checks Word1 (accepts id >= -1; rejects
    // -1000001 as "old format" -- confirmed via wordprobe boundary test). Real IDs
    // are sequential (Words[i].ID == i for 0..420), so the append index is free and
    // unique, and both index-based and ID-based lookup resolve back to this entry.
    entry.ID = num;
    ++m_inject_counter;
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
    if (m_carrier_template_id == -1)
    {
        log("[error] encode_carrier: no '{0}' carrier template resolved.");
        return false;
    }

    // Locate the carrier TemplateEntry in the dictionary by id.
    auto* templates_raw = reinterpret_cast<uint8_t*>(m_dictionary) + OFF_DICT_TEMPLATES;
    void* tdata = *reinterpret_cast<void**>(templates_raw);
    int32_t tnum = *reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(templates_raw) + 8);
    int32_t tmax = *reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(templates_raw) + 12);
    if (!validate_game_array("encode_carrier:Templates", tdata, tnum, tmax))
    {
        log("[error] encode_carrier: Templates array failed validation.");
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
    int32_t wmax = *reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(words_raw) + 12);
    if (!validate_game_array("encode_carrier:Words", wdata, wnum, wmax))
    {
        log("[error] encode_carrier: Words array failed validation.");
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
    // Fill + log each param's offset/size as we go (director: pinpoint a bad EncodeMessage layout).
    std::memcpy(&parms.TemplateA, carrier, sizeof(TemplateEntry));
    logf("[encode] param TemplateA @0x%04x size=0x%04x (id=%d slots=%d)",
         static_cast<unsigned>(offsetof(EncodeParms, TemplateA)), static_cast<unsigned>(sizeof(TemplateEntry)),
         carrier->ID, carrier->SlotCount);
    // SlotWordsA: a TArray<WordEntry> holding just our word. Point at a local copy
    // (the engine copies what it needs during the call; session-local is fine).
    WordEntry single_word{};
    std::memcpy(&single_word, word, sizeof(WordEntry));
    parms.SlotWordsA.Data = &single_word;
    parms.SlotWordsA.Num = 1;
    parms.SlotWordsA.Max = 1;
    logf("[encode] param SlotWordsA @0x%04x size=0x%04x {Data=%p Num=1 Max=1}",
         static_cast<unsigned>(offsetof(EncodeParms, SlotWordsA)), static_cast<unsigned>(sizeof(Unreal::FArrayI32)),
         parms.SlotWordsA.Data);
    parms.bHasSecondTemplate = false;
    logf("[encode] param bHasSecondTemplate @0x%04x = false",
         static_cast<unsigned>(offsetof(EncodeParms, bHasSecondTemplate)));
    // Conjunction/TemplateB/SlotWordsB stay zeroed (single-template message).
    logf("[encode] Conjunction@0x%04x TemplateB@0x%04x SlotWordsB@0x%04x zeroed; OutEncoded@0x%04x engine-filled",
         static_cast<unsigned>(offsetof(EncodeParms, Conjunction)), static_cast<unsigned>(offsetof(EncodeParms, TemplateB)),
         static_cast<unsigned>(offsetof(EncodeParms, SlotWordsB)), static_cast<unsigned>(offsetof(EncodeParms, OutEncoded)));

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
    // Post the engine's raw OutEncoded as-is: the store decodes wire[3..] as the
    // WordIDs array and validates its size against the template's SlotCount, so padding
    // to 5 ints adds a phantom second word and trips the "count (2) != required (1)" gate.
    logf("[wirefix] posting raw encode output as-is: num=%d", static_cast<int>(out_ints.size()));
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
    // This validates reference-struct param marshaling end to end. UE parms layout:
    // params start at offset 0; the return value sits at ReturnValueOffset (after all
    // params). Here: the WordEntry param ends exactly where the bool return begins.
    // NOTE: IsWordEntryValid is INFORMATIONAL only. Live 2026-12-24 it returned false for BOTH
    // a real Words[0] and garbage, so it is NOT trusted as a safety net or gate anywhere; the
    // encode/decode/construct round-trip (steps 2-5) is what actually proves the injected word.
    if (m_fn_is_word_valid)
    {
        const uint16_t ret_off = m_fn_is_word_valid->GetReturnValueOffset();
        const uint16_t parms_size = m_fn_is_word_valid->GetParmsSize();
        constexpr uint16_t param_off = 0;
        const bool layout_matches = (ret_off == sizeof(WordEntry)) && (parms_size == ret_off + 1);
        logf("[selftest] step1 IsWordEntryValid: ParmsSize=0x%04x RetOff=0x%04x (expect param@0x0000 0x%04x + bool return = 0x%04x) %s",
             static_cast<unsigned>(parms_size), static_cast<unsigned>(ret_off), static_cast<unsigned>(sizeof(WordEntry)),
             static_cast<unsigned>(ret_off + 1), layout_matches ? "MATCH" : "MISMATCH");
        auto* words_raw = reinterpret_cast<uint8_t*>(m_dictionary) + OFF_DICT_WORDS;
        void* data = *reinterpret_cast<void**>(words_raw);
        int32_t num = *reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(words_raw) + 8);
        int32_t max = *reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(words_raw) + 12);
        logf("[selftest] step1 words array: data=%p num=%d max=%d (dictionary=%p)", data, num, max, m_dictionary);
        if (!layout_matches)
        {
            log("[selftest] step1: Parms layout unexpected; skipping (diagnostics log the real values).");
        }
        else if (!validate_game_array("step1:Words", data, num, max))
        {
            log("[selftest] step1: Words array failed validation; skipping.");
        }
        else
        {
            auto run_valid = [&](const WordEntry& e, const char* label) {
                std::vector<uint8_t> parms(static_cast<size_t>(parms_size) + 8, 0);
                std::memcpy(parms.data() + param_off, &e, sizeof(WordEntry));
                logf("[selftest] step1 calling IsWordEntryValid(%s): parms=%p size=0x%04x", label, parms.data(), static_cast<unsigned>(parms_size));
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
    // ParmsSize includes the bool return slot after the params (0x40 params + 1).
    if (m_fn_decode->GetParmsSize() != sizeof(DecodeParms) + 1)
    {
        logf("[selftest] ABORT: DecodeMessage ParmsSize 0x%04x != expected 0x%04x (params+return).",
             static_cast<unsigned>(m_fn_decode->GetParmsSize()), static_cast<unsigned>(sizeof(DecodeParms) + 1));
        return;
    }
    // Over-allocate so the engine's return-value write at +0x40 lands inside the buffer.
    std::vector<uint8_t> dparms_buf(sizeof(DecodeParms) + 8, 0);
    DecodeParms& dparms = *reinterpret_cast<DecodeParms*>(dparms_buf.data());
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
    {
        const auto* id_data = reinterpret_cast<const int32_t*>(dec_arr->Data);
        bool id_found = false;
        for (int32_t k = 0; id_data && k < dec_arr->Num; ++k)
        {
            id_found = id_found || (id_data[k] == word_id);
        }
        logf("[selftest] step4 injected id %d %s decoded WordIDs", word_id, id_found ? "found in" : "MISSING from");
    }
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
        cparms.bIsDecoded = true;   // the struct we pass is a successfully decoded message
        cparms.bIsOutMessage = false;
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

// ---- Player-transform helpers (post delivery) -------------------------------------------
// v1 posted TryToPostMessage at the world origin (loc/rot=0, level='') and no message actor
// appeared. Resolve the local PlayerController and read its transform so the message lands at
// the player. FindAllOf may return several controllers; we cache the first and log all for
// diagnostics (refine disambiguation if the wrong one is picked).
bool FreeTextMessages::resolve_player_controller()
{
    if (m_player_controller)
    {
        return true;
    }
    std::vector<Unreal::UObject*> found;
    Unreal::UObjectGlobals::FindAllOf(L"PlayerController", found);
    logf("[post] FindAllOf PlayerController -> %zu candidate(s)", found.size());
    for (Unreal::UObject* o : found)
    {
        if (o)
        {
            logf("[post]   PlayerController candidate: %s", w2a(o->GetFullName(nullptr).c_str()).c_str());
            if (!m_player_controller)
            {
                m_player_controller = o;
            }
        }
    }
    if (!m_player_controller)
    {
        log("[post] no PlayerController found; posting at origin.");
        return false;
    }
    return true;
}

// Read an actor's location/rotation via K2_GetActorLocation / GetActorRotation (FVector and
// FRotator are 3 doubles here, matching PostParams). Returns true if at least the location was
// read. out_rot/out_has_rot reflect the rotation only if that call resolved.
bool FreeTextMessages::read_actor_transform(Unreal::UObject* actor, double out_loc[3], double out_rot[3], bool& out_has_rot)
{
    out_has_rot = false;
    if (!actor)
    {
        return false;
    }
    bool ok = false;
    Unreal::UFunction* fn_loc = actor->GetFunctionByName(L"K2_GetActorLocation");
    if (!fn_loc)
    {
        fn_loc = actor->GetFunctionByNameInChain(L"K2_GetActorLocation"); // AActor-inherited; GetFunctionByName sees only the exact class
    }
    if (fn_loc)
    {
        const uint16_t psize = fn_loc->GetParmsSize();
        const uint16_t roff = fn_loc->GetReturnValueOffset();
        std::vector<uint8_t> buf((psize > roff + 24 ? psize : static_cast<uint16_t>(roff + 24)) + 8, 0);
        if (seh_process_event(actor, fn_loc, buf.data()))
        {
            const double* v = reinterpret_cast<const double*>(buf.data() + roff);
            out_loc[0] = v[0];
            out_loc[1] = v[1];
            out_loc[2] = v[2];
            ok = true;
        }
    }
    else
    {
        log("[post] K2_GetActorLocation not resolved on PlayerController (byname + chain).");
    }
    Unreal::UFunction* fn_rot = actor->GetFunctionByName(L"GetActorRotation");
    if (!fn_rot)
    {
        fn_rot = actor->GetFunctionByNameInChain(L"GetActorRotation");
    }
    if (fn_rot)
    {
        const uint16_t psize = fn_rot->GetParmsSize();
        const uint16_t roff = fn_rot->GetReturnValueOffset();
        std::vector<uint8_t> buf((psize > roff + 24 ? psize : static_cast<uint16_t>(roff + 24)) + 8, 0);
        if (seh_process_event(actor, fn_rot, buf.data()))
        {
            const double* v = reinterpret_cast<const double*>(buf.data() + roff);
            out_rot[0] = v[0];
            out_rot[1] = v[1];
            out_rot[2] = v[2];
            out_has_rot = true;
        }
    }
    else
    {
        log("[post] GetActorRotation not resolved on PlayerController (rotation left 0).");
    }
    logf("[post] player transform: loc=(%.1f, %.1f, %.1f) rot=(%.1f, %.1f, %.1f) has_rot=%d",
         out_loc[0], out_loc[1], out_loc[2], out_rot[0], out_rot[1], out_rot[2], out_has_rot ? 1 : 0);
    return ok;
}
// ---- Level name + camera rotation helpers (post delivery) ----------------------------
// UGameplayStatics::GetCurrentLevelName(WorldContextObject, bRemovePrefixString) is a static
// BlueprintCallable; resolve its CDO by path (StaticFindObjectByPath reaches CDOs) and call it
// via ProcessEvent (self is ignored for statics). Returns the persistent level name verbatim.
static bool get_current_level_name(Unreal::UObject* world_context, std::wstring& out)
{
    out.clear();
    Unreal::UObject* cdo = Unreal::FUObjectHashTables::StaticFindObjectByPath(
        nullptr, L"/Script/Engine.Default__GameplayStatics", false, true);
    if (!cdo)
    {
        log("[post] GameplayStatics CDO not found; LevelName left empty.");
        return false;
    }
    Unreal::UFunction* fn = cdo->GetFunctionByName(L"GetCurrentLevelName");
    if (!fn)
    {
        fn = cdo->GetFunctionByNameInChain(L"GetCurrentLevelName");
    }
    if (!fn)
    {
        log("[post] GetCurrentLevelName not resolved; LevelName left empty.");
        return false;
    }
    const uint16_t psize = fn->GetParmsSize();
    const uint16_t roff = fn->GetReturnValueOffset();
    std::vector<uint8_t> buf((psize > roff + 16 ? psize : static_cast<uint16_t>(roff + 16)) + 8, 0);
    std::memcpy(buf.data(), &world_context, sizeof(world_context));
    // param 2: bool bRemovePrefixString = false (buffer stays zeroed).
    if (!seh_process_event(cdo, fn, buf.data()))
    {
        logf("[post] GetCurrentLevelName exception 0x%08x; LevelName left empty.", g_last_exception_code);
        return false;
    }
    // Return is FString (TArray<wchar_t>: Data ptr, Num, Max) at roff.
    struct FStringView { wchar_t* Data; int32_t Num; int32_t Max; };
    auto* s = reinterpret_cast<FStringView*>(buf.data() + roff);
    if (s->Data && s->Num > 0)
    {
        out.assign(reinterpret_cast<wchar_t*>(s->Data), s->Num);
        logf("[post] GetCurrentLevelName = '%s' (bRemovePrefixString=false)", w2a(out.c_str()).c_str());
        return true;
    }
    log("[post] GetCurrentLevelName returned empty FString; LevelName left empty.");
    return false;
}

// APlayerCameraManager::GetCameraRotation is the VIEW rotation; the controller actor's
// GetActorRotation read 0 live, which pointed the message decal at the floor.
static bool get_camera_rotation(double out[3])
{
    std::vector<Unreal::UObject*> cams;
    Unreal::UObjectGlobals::FindAllOf(L"PlayerCameraManager", cams);
    for (Unreal::UObject* c : cams)
    {
        if (!c)
        {
            continue;
        }
        Unreal::UFunction* fn = c->GetFunctionByName(L"GetCameraRotation");
        if (!fn)
        {
            fn = c->GetFunctionByNameInChain(L"GetCameraRotation");
        }
        if (!fn)
        {
            continue;
        }
        const uint16_t psize = fn->GetParmsSize();
        const uint16_t roff = fn->GetReturnValueOffset();
        std::vector<uint8_t> buf((psize > roff + 24 ? psize : static_cast<uint16_t>(roff + 24)) + 8, 0);
        if (seh_process_event(c, fn, buf.data()))
        {
            const double* v = reinterpret_cast<const double*>(buf.data() + roff);
            out[0] = v[0];
            out[1] = v[1];
            out[2] = v[2];
            logf("[post] camera rotation = (%.1f, %.1f, %.1f)", out[0], out[1], out[2]);
            return true;
        }
    }
    log("[post] no usable PlayerCameraManager GetCameraRotation; rotation left as controller's.");
    return false;
}

void FreeTextMessages::build_post_watch()
{
    if (g_post_watch_built || !m_subsystem)
    {
        return;
    }
    g_post_watch_built = true;
    // One-shot: walk the subsystem class's function chain (UStruct::Children @0x48) and
    // remember pointers whose name mentions post/message/response/complete/callback.
    auto* cls = reinterpret_cast<Unreal::UObject*>(*reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(m_subsystem) + 0x10));
    if (!cls)
    {
        return;
    }
    auto* children = reinterpret_cast<uint8_t*>(cls) + 0x48; // UStruct::Children TArray
    void* cdata = *reinterpret_cast<void**>(children);
    const int32_t cnum = *reinterpret_cast<int32_t*>(children + 8);
    const int32_t cmax = *reinterpret_cast<int32_t*>(children + 12);
    if (!validate_game_array("post_watch:Children", cdata, cnum, cmax))
    {
        return;
    }
    const int32_t count = cnum < 4096 ? cnum : 4096;
    for (int32_t i = 0; i < count; ++i)
    {
        auto* fn = static_cast<Unreal::UFunction*>(static_cast<Unreal::UFunction**>(cdata)[i]);
        if (!fn)
        {
            continue;
        }
        const std::wstring full = reinterpret_cast<Unreal::UObject*>(fn)->GetFullName(nullptr);
        if (full.find(L"Post") != std::wstring::npos || full.find(L"post") != std::wstring::npos ||
            full.find(L"Message") != std::wstring::npos || full.find(L"message") != std::wstring::npos ||
            full.find(L"Resp") != std::wstring::npos || full.find(L"Complete") != std::wstring::npos ||
            full.find(L"Callback") != std::wstring::npos)
        {
            g_post_watch.push_back(fn);
            logf("[post-watch] watching %s", w2a(full.c_str()).c_str());
        }
    }
    logf("[post-watch] built: %zu function(s) watched", g_post_watch.size());
}

void FreeTextMessages::run_post(bool both_tiers)
{
    std::wstring text;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        text = m_buffer;
    }
    if (m_force_word_id < 0 && text.empty())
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
    if (m_carrier_template_id == -1)
    {
        scan_templates(); // retry template discovery
    }
    build_post_watch(); // step 2: register post/message/response functions for verbatim Parms dumps

    // Inject the free text as a synthetic dictionary word (or use the forced real word).
    int32_t word_id = 0;
    if (m_force_word_id >= 0)
    {
        word_id = m_force_word_id;
        logf("[post] control path: using real word id %d (no injection)", word_id);
    }
    else if (!inject_word(text, word_id))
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
    log_message_actors_tmap("post:before");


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
                // Location/Rotation: the LOCAL player's transform so the message lands at the
                // player instead of the world origin (v1 posted at 0,0,0 and was invisible).
                // Rotation prefers the camera manager's view rotation (the controller actor's
                // GetActorRotation reads 0 live, which aimed the decal at the floor).
                double loc[3] = {0, 0, 0};
                double rot[3] = {0, 0, 0};
                bool has_rot = false;
                if (resolve_player_controller())
                {
                    read_actor_transform(m_player_controller, loc, rot, has_rot);
                }
                double camrot[3] = {0, 0, 0};
                if (get_camera_rotation(camrot))
                {
                    std::memcpy(rot, camrot, sizeof(rot));
                }
                std::memcpy(pp.Location, loc, sizeof(loc));
                std::memcpy(pp.Rotation, rot, sizeof(rot));
                // LevelName: the persistent level name at runtime (GetCurrentLevelName), not
                // hardcoded. v2 left it empty and the post vanished without a trace.
                // NOTE: the UFunction's 2nd param (ParmsSize 0x60 = PostParams 0x50 + a 0x10
                // delegate slot) is a dynamic delegate; a reflection-less mod cannot bind it,
                // so the backend response arrives nowhere. The observable proxy for the backend
                // verdict is what the client persists: count-error bodies proved error bodies
                // DO persist, so a persisted entry (or its verbatim absence) is the evidence.
                std::wstring lvl;
                get_current_level_name(m_player_controller ? m_player_controller : m_subsystem, lvl);
                std::string lvl_s = w2a(lvl.c_str());
                if (!lvl.empty())
                {
                    struct FStringView { wchar_t* Data; int32_t Num; int32_t Max; };
                    auto* lv = reinterpret_cast<FStringView*>(&pp.LevelName);
                    // Leak one small block per post on purpose: the backend call may be async
                    // and must not read freed memory.
                    lv->Data = reinterpret_cast<wchar_t*>(Unreal::FMemory::Malloc((lvl.size() + 2) * 2, 16));
                    if (lv->Data)
                    {
                        std::memcpy(lv->Data, lvl.c_str(), (lvl.size() + 1) * 2);
                        lv->Num = static_cast<int32_t>(lvl.size());
                        lv->Max = static_cast<int32_t>(lvl.size() + 1);
                    }
                }
                // MessageInfo: the encoded carrier ints.
                auto* msg_info = reinterpret_cast<Unreal::FArrayI32*>(&pp.MessageInfo);
                msg_info->Data = ints.data();
                msg_info->Num = static_cast<int32_t>(ints.size());
                msg_info->Max = static_cast<int32_t>(ints.size());
                std::memcpy(parms.data(), &pp, sizeof(pp));
                logf("[post] tier A: TryToPostMessage ParmsSize=0x%04x RetOff=0x%04x level='%s' loc=(%.1f,%.1f,%.1f) rot=(%.1f,%.1f,%.1f)",
                     static_cast<unsigned>(parms_size),
                     static_cast<unsigned>(m_fn_try_post->GetReturnValueOffset()),
                     lvl_s.c_str(), loc[0], loc[1], loc[2], rot[0], rot[1], rot[2]);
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
    log_message_actors_tmap("post:after");
    logf("[post] === post end: tierB=%s tierA=%s ===", tier_b_ok ? "ok" : "fail", tier_a_ok ? "ok" : "fail");
    {
        char buf[96];
        snprintf(buf, sizeof(buf), "post tierB=%s tierA=%s", tier_b_ok ? "ok" : "fail", tier_a_ok ? "ok" : "fail");
        m_last_post_summary = buf;
    }
    m_force_word_id = -1;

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
    if (key == Input::Key::F6)
    {
        request(REQ_POST_BOTH, "post(both tiers)");
        return;
    }
    if (key == Input::Key::F11)
    {
        request(REQ_CONSOLE_EXP, "console-exp");
        return;
    }
    if (key == Input::Key::F12)
    {
        request(REQ_POST_REAL, "post-real-control");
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

// Shifted-character delivery. UE4SS keydown events do NOT fire for shifted keys (observed
// 2026-12-24: shift+H never reached handle_key), so the composer would drop every capital /
// shifted symbol. GetAsyncKeyState reads physical key state directly (it also sees synthetic
// keybd_event input), independent of how the game consumes input. We edge-detect A-Z/0-9 on
// the game-thread pump and, only while SHIFT is held, append the shifted char. Unshifted keys
// are left to the UE4SS path, so the two are disjoint (no double-fire).
void FreeTextMessages::poll_shifted_chars()
{
    if (!m_capture) // benign unlocked bool read; reset edge state while idle
    {
        m_last_char_state = 0;
        return;
    }
    const bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
    uint64_t down = 0;
    for (int i = 0; i < 26; ++i)
    {
        if (GetAsyncKeyState('A' + i) & 0x8000)
        {
            down |= (1ULL << i);
        }
    }
    for (int i = 0; i < 10; ++i)
    {
        if (GetAsyncKeyState('0' + i) & 0x8000)
        {
            down |= (1ULL << (26 + i));
        }
    }
    const uint64_t edge = down & ~m_last_char_state;
    m_last_char_state = down;
    if (!shift || edge == 0)
    {
        return;
    }
    static constexpr wchar_t k_shift_digits[10] = {L')', L'!', L'@', L'#', L'$', L'%', L'^', L'&', L'*', L'('};
    for (int i = 0; i < 36; ++i)
    {
        if (edge & (1ULL << i))
        {
            composer_char(i < 26 ? static_cast<wchar_t>(L'A' + i) : k_shift_digits[i - 26]);
        }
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

// ----------------------------------------------------------------------------
// CLI command channel: named pipe \\.\pipe\DGFreeTextCLI, line protocol.
// The worker thread owns the pipe; commands queue for the game-thread pump;
// results are written back by the worker. Session-only: all of it dies with the
// process (pipe handle + thread + queue), nothing on disk, no server change.
// ----------------------------------------------------------------------------
namespace {
std::wstring a2w_cli(const std::string& s)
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
} // namespace

void FreeTextMessages::cli_worker_loop()
{
    log("[cli] worker started (pipe \\\\.\\pipe\\DGFreeTextCLI).");
    while (!m_cli_stop.load())
    {
        HANDLE pipe = CreateNamedPipeW(L"\\\\.\\pipe\\DGFreeTextCLI", PIPE_ACCESS_DUPLEX,
                                       PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT, 1, 64 * 1024,
                                       64 * 1024, 3000, nullptr);
        if (pipe == INVALID_HANDLE_VALUE)
        {
            logf("[cli] CreateNamedPipe failed (err=%lu); retrying", GetLastError());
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
                logf("[cli] cmd: %s", line.c_str());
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
                    result = "ERR timeout waiting for game-thread pump";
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
    log("[cli] worker exit.");
}

std::string FreeTextMessages::cli_run(const std::string& cmd)
{
    const size_t sp = cmd.find(' ');
    const std::string name = cmd.substr(0, sp);
    const std::string rest = (sp == std::string::npos) ? std::string() : cmd.substr(sp + 1);
    logf("[cli] dispatch '%s'", name.c_str());
    if (name == "ping")
    {
        return "pong";
    }
    if (name == "continue")
    {
        return cli_continue();
    }
    if (name == "mpms_post")
    {
        if (rest.empty())
        {
            return "ERR usage: mpms_post <text>";
        }
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_buffer = a2w_cli(rest);
        }
        // resolve_all() FIRST: refreshes the dictionary pointer (fixes the stale abort)
        // and run_post re-injects the word fresh (the dictionary can reload underneath).
        if (!resolve_all())
        {
            return "ERR resolve_all failed";
        }
        run_post(true);
        return m_last_post_summary;
    }
    if (name == "my_messages")
    {
        return cli_my_messages();
    }
    if (name == "key")
    {
        return cli_key(rest);
    }
    if (name == "probe")
    {
        return cli_probe(rest);
    }
    if (name == "msgs")
    {
        return cli_msgs();
    }
    if (name == "hud")
    {
        return cli_hud();
    }
    if (name == "mpfind")
    {
        return cli_mpfind();
    }
    if (name == "mpopen")
    {
        return cli_mpopen();
    }
    if (name == "key2")
    {
        return cli_key2(rest);
    }
    return "ERR unknown command '" + name + "'";
}

std::string FreeTextMessages::cli_continue()
{
    std::vector<Unreal::UObject*> gi;
    Unreal::UObjectGlobals::FindAllOf(L"GameInstance", gi);
    if (gi.empty())
    {
        return "ERR no GameInstance";
    }
    std::vector<Unreal::UObject*> sav;
    Unreal::UObjectGlobals::FindAllOf(L"DG_SaveGameSubsystem", sav);
    if (sav.empty())
    {
        return "ERR no DG_SaveGameSubsystem";
    }
    Unreal::UObject* sub = sav.front();
    std::string out = "continue:";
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
        return out + " ERR no WBP_StartMenu3-0_C menu widget";
    }
    void* btn = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(menu) + 0x510);
    out += " button=" + std::to_string(reinterpret_cast<uintptr_t>(btn));
    if (auto* fn = menu->GetFunctionByName(
            L"BndEvt__WBP_StartMenu3-0_WBP_ButtonContinue_K2Node_ComponentBoundEvent_3_CommonButtonBaseClicked__DelegateSignature"))
    {
        alignas(8) uint8_t parms[0x20] = {};
        *reinterpret_cast<void**>(parms) = btn;
        const bool rc = seh_process_event(menu, fn, parms);
        out += std::string(" handler_rc=") + (rc ? "true" : "false");
        if (!rc)
        {
            if (auto* fn2 = sub->GetFunctionByName(L"EnsureContinueSaveLoaded"))
            {
                alignas(8) uint8_t p2[0x20] = {};
                seh_process_event(sub, fn2, p2);
                const bool rc2 = seh_process_event(menu, fn, parms);
                out += std::string(" ensured_save retry_rc=") + (rc2 ? "true" : "false");
            }
            else
            {
                out += " ERR EnsureContinueSaveLoaded missing";
            }
        }
    }
    else
    {
        out += " ERR continue delegate not found; trying DG_DebugRestartLevel";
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
            }
            else
            {
                out += " ERR DG_DebugRestartLevel not found";
            }
        }
        else
        {
            out += " ERR TestsFunctionLibrary CDO not found";
        }
    }
    return out;
}

std::string FreeTextMessages::cli_my_messages()
{
    std::string out = "my_messages:";
    // Kick an async backend fetch: the console command routes to
    // OnConsoleGetPlayerMessages, whose Parms the pump captures (capture_received_messages).
    if (m_subsystem)
    {
        if (!m_fn_recv_watch)
        {
            m_fn_recv_watch = m_subsystem->GetFunctionByName(L"OnConsoleGetPlayerMessages");
        }
        m_msg_fetch_ready.store(false);
        {
            std::lock_guard<std::mutex> lock(m_msg_fetch_mtx);
            m_msg_fetch_log.clear();
        }
        alignas(8) uint8_t ar_buf[0x40] = {};
        seh_process_console_exec(m_subsystem, L"DG.Debug.MPMS.GetPlayerMessages", ar_buf, m_subsystem);
        out += " kicked console fetch; call 'msgs' in a few seconds";
    }
    int refreshed = 0;
    const wchar_t* classes[] = {L"DG_MPMS_General_Widget", L"DG_MultiplayerWidget"};
    for (const wchar_t* cls : classes)
    {
        std::vector<Unreal::UObject*> objs;
        Unreal::UObjectGlobals::FindAllOf(cls, objs);
        out += " " + std::to_string(objs.size()) + ":" + w2a(cls);
        for (Unreal::UObject* o : objs)
        {
            if (!o)
            {
                continue;
            }
            if (auto* fn = o->GetFunctionByName(L"RefreshMessages"))
            {
                alignas(8) uint8_t parms[0x20] = {};
                if (seh_process_event(o, fn, parms))
                {
                    ++refreshed;
                }
            }
        }
    }
    out += " refreshed=" + std::to_string(refreshed);
    return out;
}

std::string FreeTextMessages::cli_key(const std::string& rest)
{
    // Runtime presence check only: SimulateInputKey may be a shipping test stub.
    (void)rest;
    auto* lib = Unreal::FUObjectHashTables::StaticFindObjectByPath(nullptr, L"/Script/DG.Default__DG_TestsFunctionLibrary",
                                                                   false, true);
    if (!lib)
    {
        return "ERR TestsFunctionLibrary CDO not found";
    }
    auto* fn = lib->GetFunctionByName(L"SimulateInputKey");
    if (!fn)
    {
        return "ERR SimulateInputKey not in reflection (stub/absent)";
    }
    char buf[128];
    snprintf(buf, sizeof(buf), "key: SimulateInputKey present ParmsSize=0x%04x (presence check only; not invoked)",
             static_cast<unsigned>(fn->GetParmsSize()));
    return buf;
}

std::string FreeTextMessages::cli_probe(const std::string& rest)
{
    // Diagnostic: list live objects whose full name contains <substr> (widget discovery).
    if (rest.empty())
    {
        return "ERR usage: probe <substr>";
    }
    std::vector<Unreal::UObject*> objs;
    Unreal::UObjectGlobals::FindAllOf(a2w_cli(rest).c_str(), objs);
    std::string out = "probe '" + rest + "': " + std::to_string(objs.size()) + " matches";
    size_t shown = 0;
    for (Unreal::UObject* o : objs)
    {
        if (!o || shown >= 12)
        {
            continue;
        }
        ++shown;
        const std::string name = w2a(o->GetFullName(nullptr).c_str());
        out += "\n  " + (name.size() > 140 ? name.substr(0, 140) : name);
    }
    return out;
}

void FreeTextMessages::capture_received_messages(void* parms)
{
    if (!parms || !m_dictionary)
    {
        return;
    }
    resolve_all();
    struct FArrayT
    {
        void* Data;
        int32_t Num;
        int32_t Max;
    };
    // OnConsoleGetPlayerMessages Parms: bool bSuccess @0x00, TArray<FDG_MPMS_Received_Message> @0x08.
    auto* arr = reinterpret_cast<FArrayT*>(reinterpret_cast<uint8_t*>(parms) + 0x08);
    std::string out;
    if (!arr->Data || arr->Num <= 0)
    {
        out = "fetch: empty/failed array";
    }
    else
    {
        auto* words_raw = reinterpret_cast<uint8_t*>(m_dictionary) + OFF_DICT_WORDS;
        void* wdata = *reinterpret_cast<void**>(words_raw);
        const int32_t wnum = *reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(words_raw) + 8);
        const int32_t cap = arr->Num < 64 ? arr->Num : 64;
        out = "fetch: decoding " + std::to_string(cap) + " messages";
        for (int32_t i = 0; i < cap; ++i)
        {
            auto* entry = reinterpret_cast<uint8_t*>(arr->Data) + static_cast<size_t>(i) * 0x58;
            auto* info = reinterpret_cast<FArrayT*>(entry + 0x40); // Received_Message.Info.EncodedMessage
            std::string text;
            if (info->Data && info->Num > 0)
            {
                const int32_t n = info->Num < 256 ? info->Num : 256;
                const auto* ids = reinterpret_cast<const int32_t*>(info->Data);
                for (int32_t k = 0; k < n; ++k)
                {
                    const int32_t id = ids[k];
                    std::wstring owned;
                    const wchar_t* txt = nullptr;
                    if (wdata && wnum > 0)
                    {
                        for (int32_t w = 0; w < wnum; ++w)
                        {
                            auto* we = reinterpret_cast<uint8_t*>(wdata) + static_cast<size_t>(w) * 0x20;
                            if (*reinterpret_cast<int32_t*>(we) == id)
                            {
                                Unreal::FString s = Unreal::UKismetTextLibrary::Conv_TextToString(
                                    *reinterpret_cast<Unreal::FText*>(we + 0x08));
                                owned.assign(s.Data ? s.Data : L"");
                                txt = owned.c_str();
                                break;
                            }
                        }
                    }
                    if (!txt)
                    {
                        owned = std::to_wstring(id);
                        txt = owned.c_str();
                    }
                    if (!text.empty())
                    {
                        text += " ";
                    }
                    text += w2a(txt);
                }
            }
            out += "\n  msg[" + std::to_string(i) + "]: " + text;
        }
    }
    logf("[cli] received-messages capture: %s", out.c_str());
    std::lock_guard<std::mutex> lock(m_msg_fetch_mtx);
    m_msg_fetch_log = out;
    m_msg_fetch_ready.store(true);
}

std::string FreeTextMessages::cli_msgs()
{
    std::lock_guard<std::mutex> lock(m_msg_fetch_mtx);
    if (!m_msg_fetch_ready.load())
    {
        return "msgs: no capture yet (run my_messages first, wait a few seconds)";
    }
    return m_msg_fetch_log;
}

std::string FreeTextMessages::cli_hud()
{
    // Reachability probe: PlayerController -> GetHUD -> ADG_DGHUD raw UI refs.
    // Narrow allowlist: only zero-arg UFUNCTIONs with vetted names are ever called.
    std::vector<Unreal::UObject*> pcs;
    Unreal::UObjectGlobals::FindAllOf(L"PlayerController", pcs);
    if (pcs.empty())
    {
        return "hud: no PlayerController";
    }
    std::string dbg;
    Unreal::UObject* hud = nullptr;
    for (Unreal::UObject* pc : pcs)
    {
        if (!pc)
        {
            continue;
        }
        Unreal::UFunction* fn = pc->GetFunctionByName(L"GetHUD");
        if (dbg.empty())
        {
            const std::string pn = w2a(pc->GetFullName(nullptr).c_str());
            dbg = " pc=" + (pn.size() > 60 ? pn.substr(0, 60) : pn) + (fn ? " GetHUD=yes" : " GetHUD=MISSING");
        }
        if (!fn)
        {
            continue;
        }
        alignas(8) uint8_t parms[0x20] = {};
        const bool rc = seh_process_event(pc, fn, parms);
        if (dbg.size() < 200)
        {
            dbg += " rc=" + std::string(rc ? "true" : "false");
        }
        if (!rc)
        {
            continue;
        }
        void* ret = *reinterpret_cast<void**>(parms + fn->GetReturnValueOffset());
        if (dbg.size() < 240)
        {
            dbg += " ret=" + std::to_string(reinterpret_cast<uintptr_t>(ret));
        }
        if (ret)
        {
            hud = static_cast<Unreal::UObject*>(ret);
            break;
        }
    }
    if (!hud)
    {
        // Fallback: the HUD actor itself is name-findable as *DGHUD*.
        std::vector<Unreal::UObject*> huds;
        Unreal::UObjectGlobals::FindAllOf(L"DGHUD", huds);
        for (Unreal::UObject* h : huds)
        {
            if (h)
            {
                hud = h;
                dbg += " fallback-DGHUD-found";
                break;
            }
        }
    }
    if (!hud)
    {
        return "hud: GetHUD returned nothing" + dbg;
    }
    const std::string hn = w2a(hud->GetFullName(nullptr).c_str());
    std::string out = "hud: " + (hn.size() > 100 ? hn.substr(0, 100) : hn);
    out += dbg;
    void* refs[3] = {};
    for (int i = 0; i < 3; ++i)
    {
        refs[i] = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(hud) + 0x4E0 + i * 0x8);
        out += "\n  ref[" + std::to_string(i) + "]=" + std::to_string(reinterpret_cast<uintptr_t>(refs[i]));
        if (refs[i])
        {
            const std::string rn = w2a(static_cast<Unreal::UObject*>(refs[i])->GetFullName(nullptr).c_str());
            out += " " + (rn.size() > 90 ? rn.substr(0, 90) : rn);
        }
    }
    void* act = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(hud) + 0x4D8);
    if (act)
    {
        const std::string an = w2a(static_cast<Unreal::UObject*>(act)->GetFullName(nullptr).c_str());
        out += "\n  InputAction_OpenMultiplayer=" + (an.size() > 90 ? an.substr(0, 90) : an);
    }
    const wchar_t* candidates[] = {
        L"OpenMultiplayer",       L"HandleOpenMultiplayer",    L"OnOpenMultiplayer",
        L"OpenMultiplayerScreen", L"ShowMultiplayerWidget",    L"PushMultiplayerWidget",
        L"OpenMyMessages",        L"HandleMultiplayerInput",   L"OnOpenMultiplayerAction",
        L"InpActEvt_OpenMultiplayer_K2Node_EnhancedInputActionEvent_0",
        L"InpActEvt_OpenMultiplayer_K2Node_InputActionEvent_0",
    };
    Unreal::UObject* targets[2] = {hud, refs[0] ? static_cast<Unreal::UObject*>(refs[0]) : nullptr};
    bool called = false;
    for (Unreal::UObject* t : targets)
    {
        if (!t || called)
        {
            continue;
        }
        for (const wchar_t* cand : candidates)
        {
            Unreal::UFunction* fn = t->GetFunctionByNameInChain(cand);
            if (!fn)
            {
                continue;
            }
            char pbuf[32];
            snprintf(pbuf, sizeof(pbuf), "0x%04x", static_cast<unsigned>(fn->GetParmsSize()));
            out += std::string("\n  found fn '") + w2a(cand) + "' Parms=" + pbuf;
            if (fn->GetParmsSize() == 0)
            {
                alignas(8) uint8_t parms[0x20] = {};
                const bool rc = seh_process_event(t, fn, parms);
                out += std::string(" CALLED rc=") + (rc ? "true" : "false");
                called = true;
            }
        }
    }
    if (!called)
    {
        out += "\n  no zero-arg open UFunction found on hud/layout";
    }
    return out;
}

std::string FreeTextMessages::cli_mpfind()
{
    // Bypass FindAllOf's object-name blind spot: learn the Transient path structure
    // from Widget-named objects' full names, then resolve the CommonUI layout by path.
    auto* gi = Unreal::UObjectGlobals::FindFirstOf(L"GameInstance");
    if (!gi)
    {
        return "mpfind: no GameInstance";
    }
    const std::string gfn = w2a(gi->GetFullName(nullptr).c_str());
    const size_t sp = gfn.find(' ');
    if (sp == std::string::npos)
    {
        return "mpfind: bad gi fullname";
    }
    const std::string gi_path = gfn.substr(sp + 1);
    std::string out = "mpfind: gi path=" + (gi_path.size() > 110 ? gi_path.substr(0, 110) : gi_path);
    std::vector<Unreal::UObject*> objs;
    Unreal::UObjectGlobals::FindAllOf(L"Widget", objs);
    std::vector<std::string> under;
    std::string layout_name;
    for (Unreal::UObject* o : objs)
    {
        if (!o)
        {
            continue;
        }
        const std::string fn = w2a(o->GetFullName(nullptr).c_str());
        const size_t p = fn.find(' ');
        if (p == std::string::npos)
        {
            continue;
        }
        const std::string path = fn.substr(p + 1);
        if (path.rfind(gi_path, 0) != 0)
        {
            continue;
        }
        const std::string rel = path.substr(gi_path.size());
        if (rel.empty() || rel[0] != '.')
        {
            continue;
        }
        const std::string body = rel.substr(1);
        const size_t d = body.find('.');
        const std::string first = (d == std::string::npos) ? body : body.substr(0, d);
        if (first.find("CommonUILayout") != std::string::npos)
        {
            layout_name = first;
            under.push_back(body);
            if (under.size() > 80)
            {
                break;
            }
        }
    }
    out += "\n  layout=" + (layout_name.empty() ? std::string("<none seen>") : layout_name);
    out += " chains=" + std::to_string(under.size());
    for (size_t i = 0; i < under.size() && i < 24; ++i)
    {
        out += "\n    " + (under[i].size() > 100 ? under[i].substr(0, 100) : under[i]);
    }
    if (layout_name.empty())
    {
        return out + "\n  no layout segment seen under GameInstance";
    }
    const std::wstring lpath = a2w_cli(gi_path + "." + layout_name);
    for (int slow = 0; slow < 2; ++slow)
    {
        Unreal::UObject* lay = Unreal::FUObjectHashTables::StaticFindObjectByPath(nullptr, lpath.c_str(), false, slow != 0);
        out += std::string("\n  bypath(slow=") + (slow ? "1" : "0") + "): " +
               (lay ? "RESOLVED " + (w2a(lay->GetFullName(nullptr).c_str()).substr(0, 90)) : "null");
        if (lay)
        {
            break;
        }
    }
    return out;
}

std::string FreeTextMessages::cli_mpopen()
{
    // Resolve the CommonUI layout by path, scan the widget hierarchy under it for
    // MP-panel-like objects, and allowlist-call zero-arg RefreshMessages on hits.
    auto* gi = Unreal::UObjectGlobals::FindFirstOf(L"GameInstance");
    if (!gi)
    {
        return "mpopen: no GameInstance";
    }
    const std::string gfn = w2a(gi->GetFullName(nullptr).c_str());
    const size_t sp = gfn.find(' ');
    if (sp == std::string::npos)
    {
        return "mpopen: bad gi fullname";
    }
    const std::string gi_path = gfn.substr(sp + 1);
    std::string out = "mpopen:";
    std::vector<Unreal::UObject*> objs;
    Unreal::UObjectGlobals::FindAllOf(L"Widget", objs);
    std::vector<std::pair<std::string, Unreal::UObject*>> hits;
    for (Unreal::UObject* o : objs)
    {
        if (!o)
        {
            continue;
        }
        const std::string fn = w2a(o->GetFullName(nullptr).c_str());
        const size_t p = fn.find(' ');
        if (p == std::string::npos)
        {
            continue;
        }
        const std::string path = fn.substr(p + 1);
        if (path.rfind(gi_path, 0) != 0)
        {
            continue;
        }
        for (const char* sub : {"Multiplayer", "MPMS", "Message", "Switcher", "TabList"})
        {
            if (path.find(sub) != std::string::npos)
            {
                hits.push_back({sub, o});
                out += "\n  hit[" + std::string(sub) + "] " + (fn.size() > 120 ? fn.substr(0, 120) : fn);
                break;
            }
        }
        if (hits.size() > 12)
        {
            break;
        }
    }
    if (hits.empty())
    {
        out += " no MP-like widget objects under GameInstance (panel not spawned)";
    }
    for (auto& h : hits)
    {
        if (std::string(h.first) != "Multiplayer" && std::string(h.first) != "MPMS")
        {
            continue;
        }
        if (Unreal::UFunction* fn = h.second->GetFunctionByName(L"RefreshMessages"))
        {
            alignas(8) uint8_t parms[0x20] = {};
            const bool rc = seh_process_event(h.second, fn, parms);
            out += std::string("  RefreshMessages rc=") + (rc ? "true" : "false");
        }
        else
        {
            out += "  RefreshMessages MISSING on hit";
        }
    }
    return out;
}

std::string FreeTextMessages::cli_key2(const std::string& rest)
{
    // Invoke UDG_TestsFunctionLibrary::SimulateInputKey (engine-level key inject).
    // Usage: key2 <FKeyName> <pressed|released> [controllerId]. Parms: WorldContext@0x00,
    // FKey(0x18: FName@0x08)@0x08, TEnumAsByte<EInputEvent>@0x20, int32 ControllerId@0x24.
    std::string name = rest;
    std::string ev = "pressed";
    std::string cid = "0";
    size_t s1 = name.find(' ');
    if (s1 != std::string::npos)
    {
        ev = name.substr(s1 + 1);
        name = name.substr(0, s1);
        size_t s2 = ev.find(' ');
        if (s2 != std::string::npos)
        {
            cid = ev.substr(s2 + 1);
            ev = ev.substr(0, s2);
        }
    }
    if (name.empty())
    {
        return "ERR usage: key2 <FKeyName> <pressed|released> [controllerId]";
    }
    auto* lib = Unreal::FUObjectHashTables::StaticFindObjectByPath(nullptr, L"/Script/DG.Default__DG_TestsFunctionLibrary",
                                                                   false, true);
    if (!lib)
    {
        return "ERR TestsFunctionLibrary CDO not found";
    }
    Unreal::UFunction* fn = lib->GetFunctionByName(L"SimulateInputKey");
    if (!fn)
    {
        return "ERR SimulateInputKey not in reflection";
    }
    auto* gi = Unreal::UObjectGlobals::FindFirstOf(L"GameInstance");
    if (!gi)
    {
        return "ERR no GameInstance";
    }
    const Unreal::FName key(a2w_cli(name).c_str(), Unreal::FNAME_Add, nullptr);
    alignas(8) uint8_t parms[0x28] = {};
    *reinterpret_cast<void**>(parms) = gi;
    *reinterpret_cast<int32_t*>(parms + 0x08) = key.ComparisonIndex;
    *reinterpret_cast<int16_t*>(parms + 0x0C) = key.Number;
    *reinterpret_cast<uint8_t*>(parms + 0x20) = (ev == "released") ? 1 : 0; // IE_Pressed/IE_Released
    *reinterpret_cast<int32_t*>(parms + 0x24) = static_cast<int32_t>(strtol(cid.c_str(), nullptr, 10));
    const bool rc = seh_process_event(lib, fn, parms);
    char buf[128];
    snprintf(buf, sizeof(buf), "key2 %s %s: rc=%s fnidx=%d", name.c_str(), ev.c_str(), rc ? "true" : "false",
             key.ComparisonIndex);
    return buf;
}