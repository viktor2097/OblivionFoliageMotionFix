// Only matching D3D12 pixel shaders get a second pipeline. The game keeps its own.
#include "foliage.hpp"
#include <imgui.h>
#include <reshade.hpp>
#include <atomic>
#include <string_view>

namespace {
using namespace reshade::api;
using foliage::u32;
using foliage::u64;
using reshade::addon_event;
using reshade::log::level;
using reshade::log::message;
foliage::Table table;

// ReShade can initialize the same loaded add-on again after a device restart.
SRWLOCK lifecycle_lock = SRWLOCK_INIT;
struct LifecycleLock {
    LifecycleLock() { AcquireSRWLockExclusive(&lifecycle_lock); }
    ~LifecycleLock() { ReleaseSRWLockExclusive(&lifecycle_lock); }
};
HMODULE active_addon = nullptr, active_host = nullptr;

bool same_name(std::wstring_view a, std::wstring_view b) noexcept {
    return a.size() == b.size() &&
        CompareStringOrdinal(a.data(),static_cast<int>(a.size()),
                             b.data(),static_cast<int>(b.size()),TRUE) == CSTR_EQUAL;
}

bool game_host() noexcept {
    // Identify the main image directly, even if a named module lookup fails.
    const HMODULE exe = GetModuleHandleW(nullptr);
    if (!exe) return false;
    constexpr DWORD capacity = 32768;
    std::unique_ptr<wchar_t[]> path(new(std::nothrow) wchar_t[capacity]);
    if (!path) return false;
    const DWORD n = GetModuleFileNameW(exe,path.get(),capacity);
    if (!n || n >= capacity) return false;
    const std::wstring_view full(path.get(),n);
    const auto slash = full.find_last_of(L"\\/");
    if (slash == full.npos) return false;
    const auto name = full.substr(slash+1);
    if (same_name(name,L"OblivionRemastered-Win64-Shipping.exe") ||
        same_name(name,L"OblivionRemastered-WinGDK-Shipping.exe")) return true;

    // Renamed Win64 binary: require both the game layout and its package index.
    // Every shader still has to pass the DXIL and SHA-256 checks in Table::apply.
    constexpr std::wstring_view dir = L"\\OblivionRemastered\\Binaries\\Win64";
    if (slash < dir.size() || !same_name(full.substr(slash-dir.size(),dir.size()),dir))
        return false;
    constexpr wchar_t index[] = L"\\Content\\Paks\\OblivionRemastered-Windows.utoc";
    constexpr std::wstring_view subdir = L"\\Binaries\\Win64";
    const auto root = slash - subdir.size();
    if (root + _countof(index) > capacity) return false;
    std::memcpy(path.get()+root,index,sizeof(index));
    const auto attrs = GetFileAttributesW(path.get());
    return attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY);
}

bool init_error(HMODULE rs, const char *reason) noexcept {
    // Logging through the SDK requires successful registration first.
    const auto log = reinterpret_cast<void(*)(void *,int,const char *)>(
        GetProcAddress(rs,"ReShadeLogMessage"));
    if (log) log(nullptr,static_cast<int>(level::error),reason);
    return false;
}

struct Entry {
    device *owner;
    pipeline game, corrected;
    Entry *next;
};
struct Bucket {
    SRWLOCK lock = SRWLOCK_INIT;
    std::atomic<bool> present{false};
    Entry *first = nullptr;
};
Bucket buckets[2048];
Bucket &bucket(pipeline p) noexcept {
    const auto x = p.handle;
    return buckets[((x >> 5) ^ (x >> 15) ^ (x >> 27)) & 2047];
}
std::atomic<u32> failed{0}, live{0};
// Odd generations enable the fix. Late binds cannot acknowledge a newer toggle.
std::atomic<u64> mode{1}, lastBound{0};
thread_local bool internal = false;

void failure() noexcept {
    if (failed.fetch_add(1) == 0)
        message(level::warning,
                "A shader failed verification or creation. Its original pipeline remains active.");
}

void init(device *dev, pipeline_layout layout, u32 n, const pipeline_subobject *parts,
          pipeline game) noexcept {
    if (internal || !dev || !layout.handle || !game.handle || !parts || n > 128 ||
        dev->get_api() != device_api::d3d12)
        return;
    for (u32 j = 0; j < n; ++j) {
        const auto &ps = parts[j];
        if (ps.type != pipeline_subobject_type::pixel_shader || ps.count != 1 || !ps.data)
            continue;
        pipeline other{};
        {
            std::unique_ptr<foliage::u8[]> data;
            u32 size = 0;
            const auto &shader = *static_cast<const shader_desc *>(ps.data);
            const auto found = table.apply(shader.code, shader.code_size, data, size);
            if (found == foliage::Table::Result::unknown)
                continue;
            if (found != foliage::Table::Result::ready) {
                failure();
                return;
            }
            pipeline_subobject copy[128];
            for (u32 k = 0; k < n; ++k)
                copy[k] = parts[k];
            shader_desc alt = shader;
            alt.code = data.get();
            alt.code_size = size;
            copy[j].data = &alt;
            internal = true;
            const bool ok = dev->create_pipeline(layout, n, copy, &other);
            internal = false;
            if (!ok || !other.handle) {
                failure();
                return;
            }
        }
        Entry *item = new (std::nothrow) Entry{dev, game, other, nullptr};
        if (!item || game.handle == other.handle) {
            if (other.handle)
                dev->destroy_pipeline(other);
            delete item;
            failure();
            return;
        }

        auto &b = bucket(game);
        AcquireSRWLockExclusive(&b.lock);
        Entry *p = b.first;
        while (p && (p->owner != dev || p->game.handle != game.handle))
            p = p->next;
        if (!p) {
            item->next = b.first;
            ++live;
            b.first = item;
            b.present.store(true, std::memory_order_release);
        }
        ReleaseSRWLockExclusive(&b.lock);
        if (p) {
            if (other.handle)
                dev->destroy_pipeline(other);
            delete item;
        }
        return;
    }
}

void remove(Bucket &b, device *owner, pipeline game) noexcept {
    if (!b.present.load(std::memory_order_acquire))
        return;
    Entry *dead = nullptr;
    AcquireSRWLockExclusive(&b.lock);
    for (Entry **pos = &b.first; *pos;) {
        Entry *p = *pos;
        if ((!owner || p->owner == owner) && (!game.handle || p->game.handle == game.handle)) {
            *pos = p->next;
            if (--live == 0) lastBound.store(0);
            p->next = dead;
            dead = p;
        } else
            pos = &p->next;
    }
    b.present.store(b.first != nullptr, std::memory_order_release);
    ReleaseSRWLockExclusive(&b.lock);
    while (dead) {
        Entry *next = dead->next;
        if (dead->corrected.handle)
            dead->owner->destroy_pipeline(dead->corrected);
        delete dead;
        dead = next;
    }
}
void destroy(device *dev, pipeline game) noexcept {
    if (game.handle)
        remove(bucket(game), dev, game);
}
void cleanup(device *dev) noexcept {
    for (auto &b : buckets)
        remove(b, dev, {});
}

void bind(command_list *cmd, pipeline_stage stages, pipeline game) noexcept {
    if (!cmd || !game.handle || !(u32(stages) & u32(pipeline_stage::pixel_shader)))
        return;
    auto &b = bucket(game);
    if (!b.present.load(std::memory_order_acquire) || internal)
        return;
    AcquireSRWLockShared(&b.lock);
    for (Entry *p = b.first; p; p = p->next) {
        if (p->game.handle != game.handle || p->owner != cmd->get_device())
            continue;
        const u64 requested = mode.load();
        if (requested & 1) {
            internal = true;
            cmd->bind_pipeline(stages, p->corrected);
            internal = false;
        }
        auto seen = lastBound.load();
        while (seen < requested && !lastBound.compare_exchange_weak(seen, requested)) {}
        ReleaseSRWLockShared(&b.lock);
        if (seen < requested)
            message(level::info, (requested & 1) ? "Foliage wind shader active: corrected." :
                                                  "Foliage wind shader active: original.");
        return;
    }
    ReleaseSRWLockShared(&b.lock);
}

void ui(effect_runtime *) {
    bool enabled = (mode.load() & 1) != 0;
    if (ImGui::Checkbox("Apply wind fix", &enabled))
        ++mode;
    const u64 selected = mode.load();
    if (!live.load())
        ImGui::TextUnformatted("Waiting for matching foliage.");
    else if (lastBound.load() != selected)
        ImGui::TextUnformatted("Waiting for the next foliage draw.");
    else
        ImGui::TextUnformatted((selected & 1) ? "Wind motion: corrected" : "Wind motion: original");
    if (failed.load())
        ImGui::Text("Original shader kept for %u failed matches.", failed.load());
    ImGui::TextDisabled("The fix starts enabled each time you launch the game.");
}
} // namespace

extern "C" __declspec(dllexport) const char *NAME = "Oblivion Foliage Motion Fix";
extern "C" __declspec(dllexport) const char *DESCRIPTION =
    "Corrects wind motion data for moving foliage. Toggle Apply wind fix to compare in game.";

extern "C" __declspec(dllexport) bool AddonInit(HMODULE addon,HMODULE rs) {
    if (!addon || !rs) return false;
    LifecycleLock lock;
    if (active_addon) return addon == active_addon && rs == active_host;
    if (!game_host())
        return init_error(rs,"FoliageMotionFix: could not identify Oblivion Remastered as the running game.");
    if (!table.resource(addon))
        return init_error(rs,"FoliageMotionFix: missing or invalid shader patch table.");
    // The SDK registers before checking ImGui. Check first so an unsupported
    // overlay cannot leave a partial registration behind on a failed init.
    const auto imgui = reinterpret_cast<const void *(*)(uint32_t)>(
        GetProcAddress(rs,"ReShadeGetImGuiFunctionTable"));
    if (!imgui || !imgui(IMGUI_VERSION_NUM))
        return init_error(rs,"FoliageMotionFix: incompatible ReShade ImGui interface.");
    if (!reshade::register_addon(addon,rs))
        return init_error(rs,"FoliageMotionFix: ReShade registration failed.");
    mode.store(1);
    failed.store(0);
    lastBound.store(0);
    reshade::register_event<addon_event::init_pipeline>(init);
    reshade::register_event<addon_event::destroy_pipeline>(destroy);
    reshade::register_event<addon_event::destroy_device>(cleanup);
    reshade::register_event<addon_event::bind_pipeline>(bind);
    reshade::register_overlay(nullptr,ui);
    active_addon = addon;
    active_host = rs;
    message(level::info,"Foliage Motion Fix 1.0.0 enabled. Use Apply wind fix in ReShade Add-ons to compare.");
    return true;
}
extern "C" __declspec(dllexport) void AddonUninit(HMODULE addon,HMODULE rs) {
    LifecycleLock lock;
    if (!active_addon || addon != active_addon || rs != active_host) return;
    reshade::unregister_overlay(nullptr,ui);
    reshade::unregister_event<addon_event::bind_pipeline>(bind);
    reshade::unregister_event<addon_event::init_pipeline>(init);
    reshade::unregister_event<addon_event::destroy_pipeline>(destroy);
    reshade::unregister_event<addon_event::destroy_device>(cleanup);
    cleanup(nullptr);
    reshade::unregister_addon(addon,rs);
    active_addon = active_host = nullptr;
}
