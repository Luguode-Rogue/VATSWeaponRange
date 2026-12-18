#include <F4SE/Impl/PCH.h>
#include <F4SE/API.h>
#include <F4SE/Interfaces.h>
#include <F4SE/Version.h>
#include <REL/Trampoline.h>
#include <REX/W32/KERNEL32.h>
#include <algorithm>
#include <cmath>
#include <cstring>

#include <RE/B/BGSObjectInstance.h>
#include <RE/T/TESObjectREFR.h>
#include <RE/T/TESObjectWEAP.h>
namespace {
constexpr auto name = "VATSWeaponRange";
bool supported(const F4SE::QueryInterface* api)
{
    return api && !api->IsEditor() && api->RuntimeVersion() == F4SE::RUNTIME_1_10_163
        && api->F4SEVersion() == REL::Version{0,6,23,0};
}

// OG 1.10.163. ID 1324037 (661DD0) applies entry point 8D and both
// fDispRange weights. The stock display scale at 3729EB8 is 0.0468.
// Keep live GMST/perk changes in the result, undo only the stock scale.
float worldRange(const void* item)
{
    static REL::Relocation<float (*)(const void*)> range{REL::ID(1324037)};
    return range(item) / 0.0468f;
}

struct Site {
    uintptr_t offset, original;
    unsigned char opcode = 0xE8;
    uintptr_t address() const { return REL::Offset(offset).address(); }
    bool valid() const
    {
        auto p = reinterpret_cast<const unsigned char*>(address());
        int32_t delta;
        std::memcpy(&delta,p+1,4);
        if (*p == opcode && offset + 5 + delta == original) return true;
        REX::ERROR("Incompatible instruction at RVA {:X}, expected branch to {:X}. No hooks installed.", offset, original);
        return false;
    }
};

// Actor::GetEquippedItem (DFF9A0) constructs its result in RDX.
// Primary slot 0 uses process getter E2C100. Destroy the result once,
// including its owned reference to any modified instance data.
using Ref = RE::TESObjectREFR;
struct Limit {
    Ref* player;
    float radius;
    bool allows(Ref* ref) const {
        if (!player) return true; // melee or unarmed
        const auto a = player->GetPosition(), b = ref->GetPosition();
        const float x=a.x-b.x, y=a.y-b.y, z=a.z-b.z;
        return x*x+y*y+z*z <= radius*radius;
    }
};

// OG BD4B09 reads fVATSMaxEngageDistance from 372FA10 (ID 1101035).
// Read the loaded value, including plugin overrides, without changing it.
float lockRange(float weaponRange)
{
    const bool useFloor = REX::W32::GetPrivateProfileIntA(
        "Main", "bUseOriginalMinimum", 0, "Data\\MCM\\Settings\\VATSWeaponRange.ini") != 0;
    static REL::Relocation<const float*> original{REL::ID(1101035)};
    const float radius = useFloor ? std::max(weaponRange, *original) : weaponRange;
    static thread_local float previousRange = -1, previousOriginal = -1;
    static thread_local bool previousFloor = false;
    if (weaponRange != previousRange || previousFloor != useFloor || previousOriginal != *original) {
        constexpr float unitsPerMeter = 69.99125f;
        REX::INFO("Weapon {:.2f} m, original {:.2f} m, minimum enabled={}, lock {:.2f} m",
            weaponRange / unitsPerMeter, *original / unitsPerMeter, useFloor, radius / unitsPerMeter);
        previousRange = weaponRange;
        previousOriginal = *original;
        previousFloor = useFloor;
    }
    return radius;
}

Limit equipped()
{
    // OG 661DE5 loads the player from 5AA4388 (ID 303410), as in TPSAimFix.
    static REL::Relocation<Ref**> player{REL::ID(303410)};
    using Item = RE::BGSObjectInstance;
    static REL::Relocation<Item* (*)(Ref*,void*,uint32_t)> get{REL::ID(1318331)};
    auto* actor = *player;
    alignas(Item) std::byte storage[sizeof(Item)];
    auto* item = get(actor,storage,0);
    Limit result{};
    if (item->object && item->object->IsWeapon()) {
        auto* weapon = static_cast<RE::TESObjectWEAP*>(item->object);
        if (weapon->IsRangedWeapon()) {
            float radius = worldRange(item);
            if (!std::isfinite(radius) || radius < 0) {
                REX::ERROR("Invalid ranged weapon limit {} for form {:X}. New locks blocked.",radius,weapon->GetFormID());
                radius = 0;
            } else {
                radius = lockRange(radius);
            }
            result = {actor,radius};
        }
    }
    std::destroy_at(item);
    return result;
}

// OG BDB7A0 resolves index -> sorted row -> referenced target.
// Pointers are borrowed from the live VATS menu only during its update.
using Menu = std::byte*;
template<class T> T field(Menu menu,size_t offset)
{
    return *reinterpret_cast<T*>(menu+offset);
}
Ref* target(Menu menu,uint32_t index)
{
    if (index >= field<uint32_t>(menu,0x248)) return nullptr;
    auto row = field<uint32_t*>(menu,0x238)[2*index];
    return field<Ref**>(menu,0x220)[row];
}

thread_local Menu refreshing{};
void refresh(Menu menu,float dt)
{
    static REL::Relocation<void (*)(Menu,float)> update{REL::Offset(0xBDA210)};
    auto old = std::exchange(refreshing,menu);
    update(menu,dt);
    refreshing = old;
}

struct Scan {
    Limit limit;
    Ref* current;
};
thread_local Scan scan{};
void collect(bool initial)
{
    static REL::Relocation<void (*)(bool)> gather{REL::Offset(0xBD49E0)};
    auto current = refreshing ? target(refreshing,field<uint32_t>(refreshing,0x1230)) : nullptr;
    auto old = std::exchange(scan,Scan{equipped(),current});
    gather(initial);
    scan = old;
}

// BD4B19..BD4B62 builds this stack closure. BD4CB1 compares
// camera distance against *maximum. Keep raycasts and visibility intact,
// use the player distance gate instead of the static cap for ranged items.
struct Context {
    void* origin;
    const float* maximum;
    void* mode;
    void* direction;
};
void candidate(Context* context,Ref* ref)
{
    static REL::Relocation<void (*)(Context*,Ref*)> add{REL::ID(243792)};
    if (!scan.limit.player) return add(context,ref);
    if (ref != scan.current && !scan.limit.allows(ref)) return;
    constexpr float admitted = std::numeric_limits<float>::max();
    Context local = *context;
    local.maximum = &admitted;
    add(&local,ref);
}

// BDACB0 is the common setter, including the tail jump at BD97AA.
// Recheck stale rows on actual selection. Do not touch queued attacks.
void selectTarget(Menu menu,uint32_t index)
{
    static REL::Relocation<void (*)(Menu,uint32_t)> select{REL::Offset(0xBDACB0)};
    auto* ref = target(menu,index);
    if (ref && index != field<uint32_t>(menu,0x1230) && !equipped().allows(ref)) return;
    select(menu,index);
}

bool install()
{
    constexpr Site sites[]{
        {0xBDC464,0xBDA210},{0xBDC8E9,0xBDA210},
        {0xBD4386,0xBD49E0},{0xBD80C4,0xBD49E0},{0xBDA24D,0xBD49E0},
        {0xBE160F,0xBD4C30},{0xBE178D,0xBD4C30},
        {0xBD7E50,0xBDACB0},{0xBD97AA,0xBDACB0,0xE9},{0xBDA340,0xBDACB0},
        {0xBDBA88,0xBDACB0},{0xBDC5C8,0xBDACB0},{0xBDCF26,0xBDACB0}
    };
    for (auto site : sites) if (!site.valid()) return false;
    auto& trampoline = REL::GetTrampoline();
    for (auto site : sites) {
        switch (site.original) {
        case 0xBDA210: trampoline.write_call<5>(site.address(),refresh); break;
        case 0xBD49E0: trampoline.write_call<5>(site.address(),collect); break;
        case 0xBD4C30: trampoline.write_call<5>(site.address(),candidate); break;
        case 0xBDACB0:
            if (site.opcode == 0xE9) trampoline.write_jmp<5>(site.address(),selectTarget);
            else trampoline.write_call<5>(site.address(),selectTarget);
            break;
        }
    }
    return true;
}
}

extern "C" __declspec(dllexport) bool F4SEPlugin_Query(const F4SE::QueryInterface* api, F4SE::PluginInfo* info)
{
    *info = {F4SE::PluginInfo::kVersion, name, 2};
    return supported(api);
}

extern "C" __declspec(dllexport) bool F4SEPlugin_Load(const F4SE::LoadInterface* api)
{
    if (!supported(api)) return false;
    F4SE::Init(api, F4SE::InitInfo{.trampoline=true, .trampolineSize=256, .hook=false});
    if (!install()) return false;
    REX::INFO("{} 1.1.0 installed on 1.10.163", name);
    return true;
}
