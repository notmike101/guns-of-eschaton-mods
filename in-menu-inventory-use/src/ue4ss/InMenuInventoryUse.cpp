// Guns of Eschaton in-menu inventory use, as a UE4SS C++ mod (no version.dll proxy).
// Logic is a direct port of src/InventoryDoubleClick.cpp (build 27573955): same
// vtable hooks, same belt borrow/return state machine, same log events.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <cstdio>

#include <Mod/CppUserModBase.hpp>

using namespace RC;

namespace {
using Name = uint64_t;
using Byte = unsigned char;
using Obj = void*;
using Tick = void (*)(Obj, float);
using EndPlay = void (*)(Obj, int);
using Click = Obj (*)(Obj, Obj, Obj, Obj);
struct Handle {
    Obj table;
    Name row;
    bool operator==(const Handle&) const = default;
};
struct Item {
    Handle id;
    int real, extra;
    Byte rest[0x70];
};
struct SlotList { int* indices; int count, capacity; };
struct Ability { Obj type, hardType; int level, padding; };
struct Spec { Byte bytes[0xf0]; };
template<class T> struct Array { T* data; int count, capacity; };
static_assert(sizeof(Item) == 0x88 && sizeof(Ability) == 0x18);

template<class T> T& field(Obj p, size_t offset) {
    return *reinterpret_cast<T*>(static_cast<Byte*>(p) + offset);
}
template<class T> T method(Obj p, size_t offset) {
    return field<T>(field<Obj>(p, 0), offset);
}

constexpr size_t rowVT = 0x9e47ff0, widgetVT = 0xab01058, pageVT = 0xaa03050, heroVT = 0xa9e45f8;
constexpr size_t onDown = 0x58, onDoubleClick = 0xa0, onTick = 0x518, onEndPlay = 0x3a0;
constexpr Byte usable = 1;
Byte* image;
Tick tick;
EndPlay endPlay;
Click click, down;
struct Game {
    void (*makeName)(Name*, const char*, int);
    Obj (*findFunction)(Obj, Name, int);
    Obj (*hud)(Obj);
    void (*toggleMenu)(Obj, bool, const Name*);
    bool (*isConsumable)(const Handle*);
    Obj (*row)(const Handle*);
    bool (*canConsume)(Obj, const Handle*, int);
    int (*find)(Obj, const Handle*);
    void (*setSlot)(Obj, int, Byte, int);
    void (*clearSlot)(Obj, Byte, int);
    void (*inputTag)(const Item*, Name*, bool);
} game;
bool attached = false;

void log(const char* event) {
    wchar_t path[MAX_PATH];
    DWORD n = ExpandEnvironmentStringsW(L"%LOCALAPPDATA%\\DG\\Saved\\Logs\\InMenuInventoryUse.log", path, MAX_PATH);
    if (!n || n > MAX_PATH) return;
    HANDLE file = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    DWORD written;
    WriteFile(file, event, static_cast<DWORD>(strlen(event)), &written, nullptr);
    WriteFile(file, "\r\n", 2, &written, nullptr);
    CloseHandle(file);
}
Name name(const char* s) {
    Name result{};
    game.makeName(&result, s, 1);
    return result;
}

struct Names {
    Name left = name("LeftMouseButton");
    Name inventory = name("UI.InGameOptions.Tab.Inventory");
    Name use = name("TryUseItemFromSlot");
    Name consumable = name("InventoryItemType.Usable.Consumable");
    Name elixir = name("InventoryItemType.Usable.Elixir");
    Name memory = name("InventoryItemType.Usable.HardCurrency");
    Name flask = name("InventoryItemType.Usable.Estus");
    Name other = name("InventoryItemType.Usable.Other");
    Name crucifix = name("Crucifix");
};
const Names& names() {
    static const Names cached;
    return cached;
}

Obj useFunction(Obj hero) {
    return game.findFunction(field<Obj>(hero, 0x10), names().use, true);
}
bool eligible(Obj hero, Obj inv, Handle id, Obj& ability) {
    if (!id.table || !id.row || !game.isConsumable(&id) || !game.canConsume(inv, &id, 1)) return false;
    Obj data = game.row(&id);
    if (!data || (field<bool>(data, 0x49) && field<Byte>(hero, 0x168) != 3)) return false;
    // Permanent tools and a hidden placeholder share the consumable row struct.
    auto type = field<Name>(data, 0x38);
    const auto& n = names();
    if (type != n.consumable && type != n.elixir && type != n.memory && type != n.flask &&
        !(type == n.other && id.row == n.crucifix)) return false;
    auto abilities = field<Array<Ability>>(data, 0x80);
    if (!abilities.data || abilities.count < 1) return false;
    ability = abilities.data[0].type;
    return ability != nullptr;
}

// Same hashed lookup as DG_Inventory::GetItemInSlot. Borrow only until a game call.
SlotList belt(Obj inv) {
    auto map = static_cast<Byte*>(inv) + 0x1c8;
    auto entries = field<Array<Byte>>(map, 0);
    int buckets = field<int>(map, 0x48);
    if (entries.count <= field<int>(map, 0x34) || !entries.data || buckets <= 0) return {};
    int* hash = field<int*>(map, 0x40);
    if (!hash) hash = &field<int>(map, 0x38);
    int index = hash[usable & (buckets - 1)];
    for (int left = entries.count; left > 0 && index >= 0 && index < entries.count; --left) {
        Byte* pair = entries.data + 32 * index;
        if (*pair == usable) return field<SlotList>(pair, 8);
        index = field<int>(pair, 0x18);
    }
    return {};
}
Item* at(Obj inv, SlotList list, int slot) {
    if (!list.indices || slot < 0 || slot >= list.count) return nullptr;
    int i = list.indices[slot];
    auto items = field<Array<Item>>(inv, 0x1b8);
    if (i < 0 || i >= items.count || !items.data) return nullptr;
    Item* item = &items.data[i];
    // BP_Inventory can also represent an empty slot with a real placeholder row.
    return !item->id.table || item->id == field<Handle>(inv, 0x130) ? nullptr : item;
}
int chooseSlot(Obj inv, Handle id) {
    auto list = belt(inv);
    if (!list.indices || list.count <= 0 || list.count > 16) return -1;
    int empty = -1;
    for (int s = 0; s < list.count; ++s) {
        auto item = at(inv, list, s);
        if (item && item->id == id) return s;
        if (!item) empty = s;
    }
    if (empty >= 0) return empty;
    int last = list.count - 1;
    // Keep the visible preset intact when all four belts are full.
    return last >= 4 && last / 4 == field<Byte>(inv, 0x290) ? last - 4 : last;
}

enum class Phase { close, grant, release, finish };
struct Request {
    Obj hero, inv, ability;
    Handle item, previous;
    ULONGLONG deadline;
    Name tag;
    int slot;
    Phase phase;
    bool borrowed;
    int quantity;
} pending;

int quantity(Obj inv, Handle id) {
    int i = game.find(inv, &id);
    auto items = field<Array<Item>>(inv, 0x1b8);
    return i >= 0 && i < items.count ? items.data[i].real + items.data[i].extra : 0;
}

enum class Status { waiting, ready, active };
Status status(const Request& r) {
    auto asc = field<Obj>(r.hero, 0x6a8);
    if (!asc || !r.tag) return Status::waiting;
    auto specs = field<Array<Spec>>(asc, 0x508);
    bool found = false;
    for (int i = 0; i < specs.count; ++i) {
        Spec* spec = &specs.data[i];
        auto tags = field<Array<Name>>(spec, 0x58);
        for (int j = 0; j < tags.count; ++j) {
            if (tags.data[j] != r.tag) continue;
            auto ability = field<Obj>(spec, 0x10);
            if (!ability || field<Obj>(ability, 0x10) != r.ability) continue;
            if (field<Byte>(spec, 0x28)) return Status::active;
            found = true;
        }
    }
    return found ? Status::ready : Status::waiting;
}

void finish(const char* message) {
    auto r = pending;
    pending = {};
    log(message);
    if (r.phase == Phase::finish || r.phase == Phase::release) {
        char line[96];
        sprintf_s(line, "Belt slot %d. Stack before %d, now %d.", r.slot + 1,
                  r.quantity, quantity(r.inv, r.item));
        log(line);
    }
    if (!r.borrowed) return;
    auto list = belt(r.inv);
    auto item = at(r.inv, list, r.slot);
    if (item && item->id != r.item) {
        log("Belt changed during use. Left the new occupant alone.");
        return;
    }
    int old = r.previous.table ? game.find(r.inv, &r.previous) : -1;
    if (old >= 0 && list.indices && r.slot < list.count) {
        // Never move an item the player has since equipped in another slot.
        auto other = at(r.inv, list, chooseSlot(r.inv, r.previous));
        if (!other || other->id != r.previous) {
            game.setSlot(r.inv, old, usable, r.slot);
            auto restored = at(r.inv, belt(r.inv), r.slot);
            log(restored && restored->id == r.previous ? "Previous slot restored." : "Check belt. Restore failed.");
            return;
        }
    }
    if (item && item->id == r.item) game.clearSlot(r.inv, usable, r.slot);
}

bool sendInput(const Request& r, bool pressed) {
    auto fn = useFunction(r.hero);
    if (!fn) return false;
    // BP_Hero adds four times the selected preset before indexing the slot array.
    struct Params { int index; bool pressed; };
    Params args{r.slot - 4 * field<Byte>(r.inv, 0x290), pressed};
    method<void (*)(Obj, Obj, Obj)>(r.hero, 0x260)(r.hero, fn, &args);
    return true;
}

void advance(ULONGLONG now) {
    auto& r = pending;
    if (field<Obj>(r.hero, 0xad0) != r.inv) {
        pending = {};
        log("Inventory changed. Request discarded.");
        return;
    }
    if (r.phase == Phase::close) {
        if (now >= r.deadline) return finish("Menu close timed out.");
        Obj hud = game.hud(r.hero);
        if (!hud || field<Obj>(hud, 0x4f0)) return;
        r.slot = chooseSlot(r.inv, r.item);
        if (r.slot < 0 || !eligible(r.hero, r.inv, r.item, r.ability))
            return finish("Item no longer usable.");
        auto old = at(r.inv, belt(r.inv), r.slot);
        if (old) r.previous = old->id;
        r.borrowed = r.previous != r.item;
        if (r.borrowed) {
            int i = game.find(r.inv, &r.item);
            if (i < 0) return finish("Item no longer owned.");
            game.setSlot(r.inv, i, usable, r.slot);
        }
        auto current = at(r.inv, belt(r.inv), r.slot);
        if (!current || current->id != r.item) return finish("Belt assignment rejected.");
        game.inputTag(current, &r.tag, true);
        log("Belt item ready. Waiting for ability.");
        r.phase = Phase::grant;
        r.deadline = now + 3500;
    }
    if (r.phase == Phase::finish) {
        if (now < r.deadline) return;
        if (status(r) == Status::active) return;
        return finish("Use input ended.");
    }
    auto current = at(r.inv, belt(r.inv), r.slot);
    if (!current || current->id != r.item) return finish("Item spent or moved.");
    if (r.phase == Phase::grant) {
        if (now >= r.deadline) return finish("Ability did not become available.");
        auto state = status(r);
        if (state == Status::waiting) return;
        if (state == Status::active || !game.canConsume(r.inv, &r.item, 1))
            return finish("Already active or empty.");
        r.phase = Phase::release;
        r.deadline = now + 85;
        if (!sendInput(r, true)) return finish("Use function missing.");
        log("Sent belt press.");
    } else if (now >= r.deadline) {
        r.phase = Phase::finish;
        r.deadline = now + 350;
        sendInput(r, false);
    }
}

void heroTick(Obj hero, float dt) {
    tick(hero, dt);
    if (pending.hero == hero) advance(GetTickCount64());
}

void heroEndPlay(Obj hero, int reason) {
    if (pending.hero == hero) {
        if (field<Obj>(hero, 0xad0) == pending.inv)
            finish("Hero leaving play.");
        else
            pending = {};
    }
    endPlay(hero, reason);
}

// A list row handles double-clicks itself. Its mouse-down path also covers
// input devices that deliver two separate presses instead of a double-click.
struct FirstPress {
    Obj widget;
    Handle item;
    ULONGLONG time;
} first;

Obj outerWidget(Obj widget) {
    Obj tree = field<Obj>(widget, 0x20);
    return tree ? field<Obj>(tree, 0x20) : nullptr;
}
void handlePress(Obj row, Obj result, Obj event, bool isDouble, ULONGLONG now) {
    Obj widget = field<Obj>(row, 0x278);
    if (!widget || field<Obj>(widget, 0) != image + widgetVT || pending.hero) return;
    Obj page = outerWidget(widget);
    if (!page || field<Obj>(page, 0) != image + pageVT) return;
    auto prev = first;
    first = {};
    if (field<Name>(event, 0x48) != names().left) return;
    Handle item = field<Handle>(widget, 0x3b8);
    if (!isDouble && (prev.widget != widget || prev.item != item || now - prev.time > GetDoubleClickTime())) {
        first = {widget, item, now};
        return;
    }
    Obj controller = method<Obj (*)(Obj)>(widget, 0x2d8)(widget);
    if (!controller) controller = method<Obj (*)(Obj)>(page, 0x2d8)(page);
    Obj hero = controller ? field<Obj>(controller, 0x2e8) : nullptr;
    if (!hero || field<Obj>(hero, 0) != image + heroVT) return log("No local hero for inventory row.");
    Obj hud = game.hud(hero);
    Obj menu = hud ? field<Obj>(hud, 0x4f0) : nullptr;
    if (!menu || outerWidget(page) != menu) return log("Inventory is not in the open menu.");
    Obj inv = field<Obj>(hero, 0xad0);
    Obj ability{};
    if (!inv || !eligible(hero, inv, item, ability)) return log("Item unavailable or not a consumable.");
    if (chooseSlot(inv, item) < 0) return log("No usable belt slots.");
    if (!useFunction(hero)) return log("TryUseItemFromSlot not found.");
    pending = {hero, inv, ability, item, {}, now + 3500, 0, -1, Phase::close, false, quantity(inv, item)};
    field<Byte>(result, 0) = 1;
    log(isDouble ? "Inventory row double-click. Closing menu." : "Inventory click pair. Closing menu.");
    game.toggleMenu(hud, false, &names().inventory);
}
Obj doubleClick(Obj row, Obj reply, Obj geometry, Obj event) {
    Obj result = click(row, reply, geometry, event);
    handlePress(row, result, event, true, GetTickCount64());
    return result;
}
Obj mouseDown(Obj row, Obj reply, Obj geometry, Obj event) {
    Obj result = down(row, reply, geometry, event);
    handlePress(row, result, event, false, GetTickCount64());
    return result;
}

template<class T> bool replace(T& slot, T target) {
    DWORD old{};
    DWORD ignored{};
    if (!VirtualProtect(&slot, sizeof(slot), PAGE_READWRITE, &old)) return false;
    slot = target;
    VirtualProtect(&slot, sizeof(slot), old, &ignored);
    return true;
}
void attach() {
    if (attached) return;
    attached = true;
    auto fail = [&](const char* msg) {
        log(msg);
        attached = false;
    };
    image = reinterpret_cast<Byte*>(GetModuleHandleW(nullptr));
    wchar_t path[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, path, MAX_PATH) >= MAX_PATH) {
        fail("Could not read executable path.");
        return;
    }
    auto filename = wcsrchr(path, L'\\');
    if (!filename || _wcsicmp(filename + 1, L"GunsOfEschaton-Win64-Shipping.exe") != 0) {
        fail("Not running under GunsOfEschaton-Win64-Shipping.");
        return;
    }
    const auto& pe = field<IMAGE_NT_HEADERS64>(image, field<IMAGE_DOS_HEADER>(image, 0).e_lfanew);
    if (pe.FileHeader.TimeDateStamp != 0x4c661af1 || pe.OptionalHeader.SizeOfImage != 0xd4dc000) {
        fail("Unsupported game build. Mod inactive.");
        return;
    }
    auto& mouseSlot = field<Click>(image, rowVT + onDoubleClick);
    auto& downSlot = field<Click>(image, rowVT + onDown);
    auto& tickSlot = field<Tick>(image, heroVT + onTick);
    auto& endSlot = field<EndPlay>(image, heroVT + onEndPlay);
    click = mouseSlot;
    down = downSlot;
    tick = tickSlot;
    endPlay = endSlot;
    if (reinterpret_cast<Byte*>(click) != image + 0x37a9d50 ||
        reinterpret_cast<Byte*>(down) != image + 0x37aacf0 ||
        reinterpret_cast<Byte*>(tick) != image + 0x5f9bbb0 ||
        reinterpret_cast<Byte*>(endPlay) != image + 0x5e11f70) {
        fail("Unexpected game methods. Mod inactive.");
        return;
    }
    game.makeName = reinterpret_cast<decltype(game.makeName)>(image + 0x14273b0);
    game.findFunction = reinterpret_cast<decltype(game.findFunction)>(image + 0x1515a10);
    game.hud = reinterpret_cast<decltype(game.hud)>(image + 0x5efd290);
    game.toggleMenu = reinterpret_cast<decltype(game.toggleMenu)>(image + 0x60953f0);
    game.isConsumable = reinterpret_cast<decltype(game.isConsumable)>(image + 0x5f86e20);
    game.row = reinterpret_cast<decltype(game.row)>(image + 0x5f80340);
    game.canConsume = reinterpret_cast<decltype(game.canConsume)>(image + 0x5f74810);
    game.find = reinterpret_cast<decltype(game.find)>(image + 0x5f7d780);
    game.setSlot = reinterpret_cast<decltype(game.setSlot)>(image + 0x5f98b80);
    game.clearSlot = reinterpret_cast<decltype(game.clearSlot)>(image + 0x5f76f40);
    game.inputTag = reinterpret_cast<decltype(game.inputTag)>(image + 0x5f7fb10);
    if (!replace(tickSlot, heroTick)) { fail("Could not attach inventory handler."); return; }
    if (!replace(endSlot, heroEndPlay)) { replace(tickSlot, tick); fail("Could not attach inventory handler."); return; }
    if (!replace(downSlot, mouseDown)) { replace(endSlot, endPlay); replace(tickSlot, tick); fail("Could not attach inventory handler."); return; }
    if (!replace(mouseSlot, doubleClick)) { replace(downSlot, down); replace(endSlot, endPlay); replace(tickSlot, tick); fail("Could not attach inventory handler."); return; }
    log("InMenuInventoryUse 2.0 loaded for build 27573955.");
}
} // namespace

class InMenuInventoryUse : public CppUserModBase
{
public:
    InMenuInventoryUse() : CppUserModBase()
    {
        ModName = STR("InMenuInventoryUse");
        ModVersion = STR("2.0");
        ModDescription = STR("Use an inventory item by double-clicking its row; closes the menu and presses the belt slot.");
        ModAuthors = STR("notmike101");
        log("InMenuInventoryUse C++ mod loaded.");
    }
    ~InMenuInventoryUse() override
    {
    }
    void on_unreal_init() override
    {
        attach();
    }
};

#define IN_MENU_INVENTORY_USE_API __declspec(dllexport)
extern "C"
{
    IN_MENU_INVENTORY_USE_API RC::CppUserModBase* start_mod()
    {
        return new InMenuInventoryUse();
    }

    IN_MENU_INVENTORY_USE_API void uninstall_mod(RC::CppUserModBase* mod)
    {
        delete mod;
    }
}