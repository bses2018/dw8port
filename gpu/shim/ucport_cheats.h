// dw8port: the cheat menu (Insert > CHEATS), modeled on the FLiNG PC trainer's options.
//  - Values the game keeps in its battle data are held full every presented frame (Tick).
//  - Damage, defense and EXP go through hooks in the game's code (tools/dw8_patches.py cheats),
//    switched by a data block written here.
//  - Gold, materials, fame and the officer shown on the officer screens are edited in place.
// Nothing is saved: the cheats start off with every launch (edits stay, as in the game's save).
#pragma once

#include <atomic>

namespace UcCheats {

enum Cheat : int {
    InfiniteHealth,        ///< the players' HP stays at its maximum
    InfiniteAlliesHealth,  ///< units on the players' side take no damage and stay full
    InfiniteMusou,         ///< the Musou gauge stays full
    MaxRage,               ///< the Rage gauge stays full
    InfiniteRage,          ///< while Rage mode is active, its gauge does not drain
    SuperDamage,           ///< every hit on an enemy defeats it (hook)
    InfiniteExp,           ///< every EXP gain is the maximum (hook)
    CheatCount,
};

std::atomic<bool>& Enabled(Cheat cheat);

/// Multipliers (1 = the game's own): damage dealt, damage taken divided by, EXP gained.
enum Multiplier : int { DamageDealt, DefenseTaken, ExpGained, MultiplierCount };
std::atomic<int>& Factor(Multiplier m);

/// Whether the hooks are in (the patch file has them).
bool HooksAvailable();

/// Applies the enabled cheats; called for every presented frame (cheap when none is on).
void Tick();

/// Whether a battle is running (the battle data exists).
bool InBattle();

/// dw8port: the officer aura on the players (the red / blue flame aura enemy officers have; the
/// word at group record +0x6c that the game's effect mask 0x54a780 reads). Applied by Tick.
enum AuraMode : int { AuraOff = 0, AuraInRage = 1, AuraAlways = 2 };
/// On in Rage by default and saved with the settings (GAME tab, "Rage aura"): a visual option, not a cheat.
std::atomic<int>& AuraModeSetting();   ///< AuraMode
std::atomic<int>& AuraColourSetting(); ///< 0 red, 1 blue

/// Saved resources, edited in place (the game saves them with the next save).
enum Resource : int { Gold, Gems, FacilityMaterials, WeaponMaterials, Fame, BattleStreak, ResourceCount };
bool GetResource(Resource r, int& value);
void SetResource(Resource r, int value);
int ResourceMax(Resource r);

/// The officer edited: -1 = the one played last (known after a battle this session), else the
/// officer's number (0..99, the save's officer table).
int OfficerTarget();
void SetOfficerTarget(int id);
int LastPlayedOfficer();
int OfficerCount();             ///< the playable officers (numbers 0 .. count - 1)
const char* OfficerName(int id); ///< from the game's English name table

/// The officer edited (see OfficerTarget).
struct Officer {
    int level = 0, leadership = 0, exp = 0;
    int attack = 0, defense = 0, health = 0;
    int skills[4] = {}; ///< dash, dive, shadow sprint, whirlwind
};
bool GetOfficer(Officer& officer);
void SetOfficerLevel(int level);           ///< 1..150 (EXP set to the level's start)
void SetOfficerLeadership(int leadership); ///< 1..99
enum Stat : int { Attack, Defense, Health };
void SetOfficerStat(Stat stat, int value); ///< 1..1500
void SetOfficerSkill(int skill, int value); ///< 0..100

/// Every playable officer: level 150, leadership 99, stats 1,500, skills 100.
void MaxAllOfficers();

/// Mounts (the game's 17 kinds; names from its text): speed, power and four ability slots (-1:
/// none; 35 abilities), as the game's catalog gives them and as owned (every owned one of a kind
/// is edited together; changes are kept with the next save).
struct Mount {
    int speed = 0, power = 0;
    int abilities[4] = {-1, -1, -1, -1};
    bool owned = false; ///< the player has one (the values shown are the owned one's)
};
constexpr int RedHareKind = 7;
int MountCount();
/// Starting mount in Story / Musou for player 1 (tools/dw8_patches.py START_MOUNT_SITE): a mount
/// kind, -1 = the officer's own, -2 = unavailable (patches not applied yet). Not saved.
int StartMount();
void SetStartMount(int kind);
const char* MountName(int kind);
int MountAbilityCount();
const char* MountAbilityName(int ability); ///< -1: "None"
const char* MountAbilityHelp(int ability);
bool GetMount(int kind, Mount& mount);
void SetMount(int kind, const Mount& mount);
/// Every horse (the plain ones, Shadow Runner, Hex Mark) gets Red Hare's speed and power.
void MatchHorsesToRedHare();

} // namespace UcCheats
