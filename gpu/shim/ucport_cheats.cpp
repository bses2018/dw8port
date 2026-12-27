// dw8port: the cheat menu's effects (see ucport_cheats.h).
//
// Battle data (image offsets; tools/dw8_live.py reads the same):
//   [0x1191580] -> battle state; units at +0xa5f20, 0x30 bytes each, 200 of them:
//                  +0x04 side (the players' units share theirs), +0x14 HP, +0x1c max HP.
//   [0x1191588] -> battle players, 0x2d8 bytes each, their count at +0x5b0:
//                  +0x11c unit; +0x2ac Musou points, +0x2b0 points per bar, +0x2b4 bars,
//                  +0x2b5 bar count; +0x2b8 Rage, +0x2bc its maximum, +0x2c8 Rage mode active.
// Both pointers are null outside battles. The layout is the PC trainer's (its "character" at
// +0x2a8 is +0x2b4 here).
// Saved data (a table of section pointers at 0x11cd060..0x11cd148, found by live diffs):
//   [0x11cd0b8] -> +0x14 gold, +0x1c52 gems held (u16; +0x38 counts all gems ever earned);
//                  a copy of the block at +0x7ed8.
//   [0x11cd0f0] -> Ambition Mode: +0xa4 facility materials, +0xa6 weapon materials (u16),
//                  +0x580 fame, +0x582 consecutive battles this sortie (u16; the special
//                  mounts reward 30 / 60 / 90 / 100); +0x1c.. the allies bitmask.
//   [0x11cd088] -> officers, 0xe8 bytes each: +0x1a.. the four movement skills in use,
//                  +0x60 attack, +0x62 defense, +0x64 health (u16), +0x66.. the skills' levels,
//                  +0x6b level - 1, +0x6c leadership - 1, +0x70 EXP, +0x74 leadership EXP.
// Hook data (tools/dw8_patches.py CHEAT_DATA): the layout below.
#include "ucport_cheats.h"

#include <cstdlib>
#include <cstdio>
#include <algorithm>
#include <iterator>
#include <cstdint>
#include <cstring>
#include <vector>

extern "C" void* runtime_image_base(void);
extern "C" void* runtime_patch_variable(std::uint64_t offset, std::uint64_t length);

namespace UcCheats {
namespace {

#include "ucport_cheats_tables.inc"
#include "ucport_cheats_names.inc"

std::atomic<bool> enabled[CheatCount];
std::atomic<int> factors[MultiplierCount] = {1, 1, 1};

constexpr std::uint64_t BattleState = 0x1191580;
constexpr std::uint64_t BattlePlayers = 0x1191588;
constexpr std::uint64_t Units = 0xA5F20;
constexpr std::uint32_t UnitSize = 0x30;
constexpr std::uint32_t UnitCount = 200;
constexpr std::uint32_t PlayerSize = 0x2D8;
constexpr std::uint64_t PlayerCount = 0x5B0;
constexpr std::uint64_t SaveGold = 0x11CD0B8;
constexpr std::uint64_t SaveAmbition = 0x11CD0F0;
constexpr std::uint64_t SaveCopy = 0x7ED8;

// tools/dw8_patches.py CHEAT_DATA
constexpr std::uint64_t HookData = 0x1123000;
struct HookBlock {
    std::uint32_t side;
    std::uint8_t super_damage, allies_no_damage, infinite_exp, pad;
    std::uint32_t player_units[2]; ///< unit indices (0xffffffff: none)
    std::uint64_t reserved;
    float damage, defense, exp, super_damage_amount;
    unsigned char* officer;
};
static_assert(sizeof(HookBlock) == 0x30);

template <typename T>
T Load(const unsigned char* at) {
    T value;
    std::memcpy(&value, at, sizeof(T));
    return value;
}

template <typename T>
void Store(unsigned char* at, T value) {
    std::memcpy(at, &value, sizeof(T));
}

unsigned char* Image() {
    return static_cast<unsigned char*>(runtime_image_base());
}

HookBlock* Hooks() {
    // Looked up until found: the first frames can come before the game's patches are applied.
    static std::atomic<HookBlock*> block{nullptr};
    HookBlock* found = block.load(std::memory_order_relaxed);
    if (!found) {
        found = static_cast<HookBlock*>(runtime_patch_variable(HookData, sizeof(HookBlock)));
        block.store(found, std::memory_order_relaxed);
    }
    return found;
}

unsigned char* Section(std::uint64_t global) {
    unsigned char* image = Image();
    return image ? Load<unsigned char*>(image + global) : nullptr;
}

struct Battle {
    unsigned char* units = nullptr;
    unsigned char* players = nullptr;
    std::uint32_t player_count = 0;
};

bool CurrentBattle(Battle& battle) {
    unsigned char* state = Section(BattleState);
    unsigned char* players = Section(BattlePlayers);
    if (!state || !players) {
        return false;
    }
    battle.units = state + Units;
    battle.players = players;
    battle.player_count = std::min<std::uint32_t>(Load<std::uint32_t>(players + PlayerCount), 2);
    return true;
}

// The officer edited: a number chosen in the menu, or (-1) the one played last (battle
// players +0x108, remembered while in battle).
std::atomic<int> officer_target{-1};
std::atomic<int> last_played{-1};

constexpr std::uint64_t SaveOfficerTable = 0x11CD088;
constexpr std::uint32_t OfficerRecordSize = 0xE8;
// The game bounds officer ids below 100 (0x6d9b4f); the 82 named ones are the playable officers
// (the rest are unused records), the only ones edited.
constexpr int OfficerRecords = int(std::size(OfficerNames));

unsigned char* OfficerRecord() {
    const int target = officer_target.load(std::memory_order_relaxed);
    const int id = target >= 0 ? target : last_played.load(std::memory_order_relaxed);
    unsigned char* officers = Section(SaveOfficerTable);
    if (id < 0 || id >= OfficerRecords || !officers) {
        return nullptr;
    }
    return officers + id * OfficerRecordSize;
}

} // namespace

std::atomic<bool>& Enabled(Cheat cheat) {
    return enabled[cheat];
}

std::atomic<int>& Factor(Multiplier m) {
    return factors[m];
}

bool HooksAvailable() {
    return Hooks() != nullptr;
}

bool InBattle() {
    Battle battle;
    return CurrentBattle(battle);
}

// ---- Aura ------------------------------------------------------------------------------------
// The game's per-officer effect mask (0x54a780, PC Launch.exe+514DD2) reads the u16 at the officer's
// group record +0x6c: 0x1000 red aura, 0x800 blue aura. Group = [officer object +0x44], officer
// object = [unit +8]; group records at battle state +0x5c0, 0x120 each; objects +0x124a0, 0x3f0.
namespace {
std::atomic<int> aura_mode{AuraInRage}, aura_colour{0};
struct AuraApplied {
    unsigned char* word = nullptr; ///< the group word we set a bit in
    std::uint16_t bit = 0;         ///< the bit we set (0: none)
};
AuraApplied aura_applied[2];

unsigned char* GroupWord(unsigned char* state, std::uint32_t unit) {
    const auto object = Load<std::uint32_t>(state + Units + unit * UnitSize + 8);
    if (object >= 600) {
        return nullptr;
    }
    const auto group = Load<std::uint32_t>(state + 0x124A0 + object * 0x3F0 + 0x44);
    return group < 0xFF ? state + 0x5C0 + group * 0x120 + 0x6C : nullptr;
}

void UpdateAura(const Battle* battle, std::uint32_t p, std::uint32_t unit, bool rage) {
    AuraApplied& a = aura_applied[p];
    const int mode = aura_mode.load(std::memory_order_relaxed);
    const std::uint16_t bit = aura_colour.load(std::memory_order_relaxed) ? 0x800 : 0x1000;
    unsigned char* word = battle && unit < UnitCount ? GroupWord(battle->units - Units, unit) : nullptr;
    const bool want = word && (mode == AuraAlways || (mode == AuraInRage && rage));
    // Take back what we set when it is no longer wanted (or the group / colour changed); a bit the
    // game set itself (Lu Bu's own aura musou) is never cleared here.
    if (a.bit && (!want || a.word != word || a.bit != bit)) {
        if (battle && a.word) {
            std::atomic_ref<std::uint16_t>(*reinterpret_cast<std::uint16_t*>(a.word)).fetch_and(
                std::uint16_t(~a.bit));
        }
        a = {};
    }
    if (want && !a.bit) {
        auto ref = std::atomic_ref<std::uint16_t>(*reinterpret_cast<std::uint16_t*>(word));
        if (!(ref.load() & bit)) {
            ref.fetch_or(bit);
            a = {word, bit};
        }
    }
}
} // namespace

std::atomic<int>& AuraModeSetting() {
    return aura_mode;
}

std::atomic<int>& AuraColourSetting() {
    return aura_colour;
}

void Tick() {
    // Tests: DW8_TEST_RAGE=1 starts with Rage always ready and never running out (menu: CHEATS).
    static const bool test_rage = [] {
        const char* value = std::getenv("DW8_TEST_RAGE");
        if (value && value[0] == '1') {
            enabled[MaxRage] = true;
            enabled[InfiniteRage] = true;
            std::fprintf(stderr, "Cheats: DW8_TEST_RAGE: max Rage gauge and infinite Rage on\n");
        }
        return true;
    }();
    (void)test_rage;
    const auto on = [](Cheat c) { return enabled[c].load(std::memory_order_relaxed); };
    HookBlock* hooks = Hooks();
    Battle battle;
    const bool in_battle = CurrentBattle(battle);
    std::uint32_t side = 0xFFFFFFFF;
    std::uint32_t player_index[2] = {UnitCount, UnitCount};
    for (std::uint32_t p = 0; in_battle && p < battle.player_count; ++p) {
        unsigned char* player = battle.players + p * PlayerSize;
        if (p == 0) {
            const auto officer = Load<std::uint32_t>(player + 0x108);
            if (officer < std::uint32_t(OfficerRecords)) {
                last_played.store(int(officer), std::memory_order_relaxed);
            }
        }
        const auto unit = Load<std::uint32_t>(player + 0x11C);
        if (unit < UnitCount) {
            unsigned char* u = battle.units + unit * UnitSize;
            player_index[p] = unit;
            side = Load<std::uint32_t>(u + 0x04);
            if (on(InfiniteHealth) && Load<float>(u + 0x14) > 0.0f) {
                Store<float>(u + 0x14, Load<float>(u + 0x1C));
            }
        }
        if (on(InfiniteMusou)) {
            player[0x2B4] = player[0x2B5];
        }
        if (on(MaxRage) || (on(InfiniteRage) && player[0x2C8] != 0)) {
            Store<std::uint32_t>(player + 0x2B8, Load<std::uint32_t>(player + 0x2BC));
        }
        UpdateAura(&battle, p, unit, player[0x2C8] != 0);
    }
    if (!in_battle) {
        // Out of battle the group records are gone: forget what was set (nothing to restore).
        aura_applied[0] = aura_applied[1] = {};
    }
    if (in_battle && on(InfiniteAlliesHealth) && side != 0xFFFFFFFF) {
        for (std::uint32_t i = 0; i < UnitCount; ++i) {
            if (i == player_index[0] || i == player_index[1]) {
                continue;
            }
            unsigned char* u = battle.units + i * UnitSize;
            if (Load<std::uint32_t>(u + 0x04) == side && Load<float>(u + 0x14) > 0.0f) {
                Store<float>(u + 0x14, Load<float>(u + 0x1C));
            }
        }
    }
    if (hooks) {
        hooks->player_units[0] = player_index[0] < UnitCount ? player_index[0] : 0xFFFFFFFF;
        hooks->player_units[1] = player_index[1] < UnitCount ? player_index[1] : 0xFFFFFFFF;
        hooks->side = side;
        hooks->super_damage = on(SuperDamage);
        hooks->allies_no_damage = on(InfiniteAlliesHealth);
        hooks->infinite_exp = on(InfiniteExp);
        hooks->damage = float(std::max(1, factors[DamageDealt].load(std::memory_order_relaxed)));
        hooks->defense = float(std::max(1, factors[DefenseTaken].load(std::memory_order_relaxed)));
        hooks->exp = float(std::max(1, factors[ExpGained].load(std::memory_order_relaxed)));
    }
}

// ---- Saved resources ------------------------------------------------------------------------

namespace {

struct ResourceField {
    std::uint64_t section;
    std::uint32_t offset;
    int size;
    int max;
};
constexpr ResourceField resource_fields[ResourceCount] = {
    {SaveGold, 0x14, 4, 9999999},
    {SaveGold, 0x1C52, 2, 9999}, // gems held (+0x38 counts all gems ever earned)
    {SaveAmbition, 0xA4, 2, 9999},
    {SaveAmbition, 0xA6, 2, 9999},
    {SaveAmbition, 0x580, 2, 60000},
    {SaveAmbition, 0x582, 2, 999}, // battles won in a row this sortie (0 back in camp)
};

} // namespace

int ResourceMax(Resource r) {
    return resource_fields[r].max;
}

bool GetResource(Resource r, int& value) {
    const ResourceField& f = resource_fields[r];
    unsigned char* s = Section(f.section);
    if (!s) {
        return false;
    }
    value = f.size == 4 ? int(Load<std::uint32_t>(s + f.offset)) : int(Load<std::uint16_t>(s + f.offset));
    return true;
}

void SetResource(Resource r, int value) {
    const ResourceField& f = resource_fields[r];
    unsigned char* s = Section(f.section);
    if (!s) {
        return;
    }
    value = std::clamp(value, 0, f.max);
    if (f.size == 4) {
        Store<std::uint32_t>(s + f.offset, std::uint32_t(value));
    } else {
        Store<std::uint16_t>(s + f.offset, std::uint16_t(value));
    }
}

// ---- The officer ----------------------------------------------------------------------------

int OfficerTarget() {
    return officer_target.load(std::memory_order_relaxed);
}

void SetOfficerTarget(int id) {
    officer_target.store(id < 0 ? -1 : std::min(id, OfficerRecords - 1), std::memory_order_relaxed);
}

int LastPlayedOfficer() {
    return last_played.load(std::memory_order_relaxed);
}

int OfficerCount() {
    return OfficerRecords;
}

const char* OfficerName(int id) {
    return id >= 0 && id < OfficerRecords ? OfficerNames[id] : "";
}

bool GetOfficer(Officer& o) {
    unsigned char* r = OfficerRecord();
    if (!r) {
        return false;
    }
    o.level = r[0x6B] + 1;
    o.leadership = r[0x6C] + 1;
    o.exp = int(Load<std::uint32_t>(r + 0x70));
    o.attack = Load<std::uint16_t>(r + 0x60);
    o.defense = Load<std::uint16_t>(r + 0x62);
    o.health = Load<std::uint16_t>(r + 0x64);
    for (int i = 0; i < 4; ++i) {
        o.skills[i] = r[0x66 + i];
    }
    return true;
}

namespace {

constexpr std::uint64_t SaveOfficers = SaveOfficerTable;
constexpr std::uint32_t OfficerSize = OfficerRecordSize;
constexpr int EditedOfficers = OfficerRecords;

void MaxRecord(unsigned char* r) {
    const int top = int(std::size(LevelExp)) - 1, lead = int(std::size(LeadershipExp)) - 1;
    Store<std::uint32_t>(r + 0x70, std::uint32_t(LevelExp[top] + 1));
    r[0x6B] = std::uint8_t(top);
    Store<std::uint32_t>(r + 0x74, std::uint32_t(LeadershipExp[lead] + 1));
    r[0x6C] = std::uint8_t(lead);
    for (int s = 0; s < 3; ++s) {
        Store<std::uint16_t>(r + 0x60 + 2 * s, 1500);
    }
    for (int i = 0; i < 4; ++i) {
        r[0x66 + i] = 100;
        r[0x1A + i] = 100;
    }
}

} // namespace

void MaxAllOfficers() {
    unsigned char* officers = Section(SaveOfficers);
    if (!officers) {
        return;
    }
    for (int i = 0; i < EditedOfficers; ++i) {
        MaxRecord(officers + i * OfficerSize);
    }
}

void SetOfficerLevel(int level) {
    unsigned char* r = OfficerRecord();
    if (!r) {
        return;
    }
    const int i = std::clamp(level, 1, int(std::size(LevelExp))) - 1;
    Store<std::uint32_t>(r + 0x70, std::uint32_t(LevelExp[i] + 1));
    r[0x6B] = std::uint8_t(i);
}

void SetOfficerLeadership(int leadership) {
    unsigned char* r = OfficerRecord();
    if (!r) {
        return;
    }
    const int i = std::clamp(leadership, 1, int(std::size(LeadershipExp))) - 1;
    Store<std::uint32_t>(r + 0x74, std::uint32_t(LeadershipExp[i] + 1));
    r[0x6C] = std::uint8_t(i);
}

void SetOfficerStat(Stat stat, int value) {
    unsigned char* r = OfficerRecord();
    if (!r) {
        return;
    }
    Store<std::uint16_t>(r + 0x60 + 2 * stat, std::uint16_t(std::clamp(value, 1, 1500)));
}

void SetOfficerSkill(int skill, int value) {
    unsigned char* r = OfficerRecord();
    if (!r || skill < 0 || skill > 3) {
        return;
    }
    const auto v = std::uint8_t(std::clamp(value, 0, 100));
    r[0x66 + skill] = v;
    // The skill in use follows (the trainer raises it, never lowers it).
    if (r[0x1A + skill] < v) {
        r[0x1A + skill] = v;
    }
}

// ---- Mounts ---------------------------------------------------------------------------------
//
// The game's mount table (LINKDATA entry 0 sub 6, "XL" rows of 36 bytes) has 17 kinds: 0..4 the
// plain horses, 5 Shadow Runner, 6 Hex Mark, 7 Red Hare, 8.. Elephant, Tiger, Wolf, Panda, Bear,
// Falcon, Golden Panda, Harrier, War Elephant (names: ucport_cheats_mounts.inc). Copies in the
// save data:
//   the catalog [0x11cd068], 0x30 per kind: +8 speed, +0xa/+0xc two fixed fields, +0xe power,
//     +0x12 four ability bytes (0xff: none);
//   owned mounts, record {u16 1, u16 kind, speed, the two fixed fields, power, u16, abilities[4]}:
//     [0x11cd080] the stable as saved (two copies each, packed among slot numbers) and
//     [0x11cd170] + 0x1e4bd.. the stable in play (unaligned; the game saves from it).
// Owned records are found by their shape (kind and the catalog's two fixed fields), not by slot.

namespace {

#include "ucport_cheats_mounts.inc"

constexpr std::uint64_t SaveMountCatalog = 0x11CD068;
constexpr std::uint64_t SaveStable = 0x11CD080;
constexpr std::uint64_t LiveState = 0x11CD170;
constexpr std::uint32_t LiveStableFrom = 0x1E000, LiveStableTo = 0x1F000;
constexpr std::uint32_t SavedStableSize = 0x1300; // 90 slots of 0x34 (the game's stable)
constexpr int Kinds = int(std::size(MountNames));
constexpr int Abilities = int(std::size(MountAbilityNames));

unsigned char* CatalogEntry(int kind) {
    unsigned char* catalog = Section(SaveMountCatalog);
    return catalog && kind >= 0 && kind < Kinds ? catalog + kind * 0x30 : nullptr;
}

/// The owned records of a kind in [at, at + size).
template <typename F>
void ForOwned(unsigned char* at, std::uint32_t size, int kind, F&& f) {
    const unsigned char* c = CatalogEntry(kind);
    if (!at || !c) {
        return;
    }
    const auto a = Load<std::uint16_t>(c + 0xA), b = Load<std::uint16_t>(c + 0xC);
    for (std::uint32_t o = 0; o + 0x12 <= size; ++o) {
        unsigned char* r = at + o;
        // The first word is flags: bit 0 owned, bit 1 new (not yet seen in the stable: a mount
        // just won reads 3 until then; the War Elephant showed "not owned").
        if ((Load<std::uint16_t>(r) & 1) != 0 && Load<std::uint16_t>(r + 2) == kind &&
            Load<std::uint16_t>(r + 6) == a && Load<std::uint16_t>(r + 8) == b) {
            f(r);
        }
    }
}

unsigned char* LiveStable() {
    unsigned char* live = Section(LiveState);
    return live ? live + LiveStableFrom : nullptr;
}

} // namespace

int StartMount() {
    HookBlock* hooks = Hooks();
    if (!hooks) {
        return -2; // unavailable
    }
    const std::uint8_t kind = reinterpret_cast<const std::uint8_t*>(&hooks->reserved)[7];
    return kind < Kinds ? int(kind) : -1;
}

void SetStartMount(int kind) {
    if (HookBlock* hooks = Hooks()) {
        reinterpret_cast<std::uint8_t*>(&hooks->reserved)[7] =
            kind >= 0 && kind < Kinds ? std::uint8_t(kind) : std::uint8_t{0xFF};
    }
}

int MountCount() {
    return Kinds;
}

const char* MountName(int kind) {
    return kind >= 0 && kind < Kinds ? MountNames[kind] : "";
}

int MountAbilityCount() {
    return Abilities;
}

const char* MountAbilityName(int ability) {
    return ability >= 0 && ability < Abilities ? MountAbilityNames[ability] : "None";
}

const char* MountAbilityHelp(int ability) {
    return ability >= 0 && ability < Abilities ? MountAbilityHelps[ability] : "An empty slot.";
}

bool GetMount(int kind, Mount& m) {
    const unsigned char* c = CatalogEntry(kind);
    if (!c) {
        return false;
    }
    // The catalog's values, then the first owned one's (what the player rides).
    m.speed = Load<std::uint16_t>(c + 8);
    m.power = Load<std::uint16_t>(c + 0xE);
    for (int i = 0; i < 4; ++i) {
        m.abilities[i] = c[0x12 + i] == 0xFF ? -1 : c[0x12 + i];
    }
    m.owned = false;
    ForOwned(LiveStable(), LiveStableTo - LiveStableFrom, kind, [&](unsigned char* r) {
        if (m.owned) {
            return;
        }
        m.owned = true;
        m.speed = Load<std::uint16_t>(r + 4);
        m.power = Load<std::uint16_t>(r + 10);
        for (int i = 0; i < 4; ++i) {
            m.abilities[i] = r[0xE + i] == 0xFF ? -1 : r[0xE + i];
        }
    });
    return true;
}

void SetMount(int kind, const Mount& m) {
    unsigned char* c = CatalogEntry(kind);
    if (!c) {
        return;
    }
    const auto speed = std::uint16_t(std::clamp(m.speed, 1, 999));
    const auto power = std::uint16_t(std::clamp(m.power, 1, 999));
    std::uint8_t abilities[4];
    for (int i = 0; i < 4; ++i) {
        abilities[i] = m.abilities[i] >= 0 && m.abilities[i] < Abilities ? std::uint8_t(m.abilities[i]) : 0xFF;
    }
    const auto write = [&](unsigned char* r) {
        Store<std::uint16_t>(r + 4, speed);
        Store<std::uint16_t>(r + 10, power);
        std::memcpy(r + 0xE, abilities, 4);
    };
    // Owned copies first (their shape is matched against the catalog, unchanged here).
    ForOwned(LiveStable(), LiveStableTo - LiveStableFrom, kind, write);
    ForOwned(Section(SaveStable), SavedStableSize, kind, write);
    Store<std::uint16_t>(c + 8, speed);
    Store<std::uint16_t>(c + 0xE, power);
    std::memcpy(c + 0x12, abilities, 4);
}

void MatchHorsesToRedHare() {
    Mount red, m;
    if (!GetMount(RedHareKind, red)) {
        return;
    }
    for (int kind = 0; kind < RedHareKind; ++kind) { // the horses: plain ones, Shadow Runner, Hex Mark
        if (GetMount(kind, m)) {
            m.speed = red.speed;
            m.power = red.power;
            SetMount(kind, m);
        }
    }
}

} // namespace UcCheats
