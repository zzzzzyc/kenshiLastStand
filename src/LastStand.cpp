#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <Debug.h>
#include <core/Functions.h>
#include <kenshi/Globals.h>
#include <kenshi/GameWorld.h>
#include <kenshi/PlayerInterface.h>
#include <kenshi/CameraClass.h>
#include <kenshi/Platoon.h>
#include <kenshi/Character.h>
#include <kenshi/CharStats.h>
#include <kenshi/MedicalSystem.h>
#include <kenshi/Damages.h>
#include <kenshi/gui/ForgottenGUI.h>
#include <kenshi/gui/MainBarGUI.h>

#include <mygui/MyGUI_Gui.h>
#include <mygui/MyGUI_Button.h>

#include "LastStandAudio.h"
#include "LastStandOverlay.h"

#include <map>
#include <set>
#include <vector>
#include <string>
#include <fstream>
#include <sstream>
#include <cstdlib>
#include <stdint.h>

struct HandLess
{
    bool operator()(const hand& a, const hand& b) const
    {
        if (a.serial != b.serial) return a.serial < b.serial;
        if (a.index != b.index) return a.index < b.index;
        if (a.containerSerial != b.containerSerial) return a.containerSerial < b.containerSerial;
        if (a.container != b.container) return a.container < b.container;
        return (int)a.type < (int)b.type;
    }
};

struct LastStandConfig
{
    bool infiniteLastStand;
    bool alwaysTrigger;
    float globalCooldownSec;
    bool lastMemberIgnoresCooldown;
    int finalSurvivorsThreshold;
    float baseChanceMinPercent;
    float baseChanceMaxPercent;
    float finalSurvivorsStartPercent;
    float finalSurvivorsSkillBonusPercent;
    bool focusCameraOnTrigger;
    float buffDurationSec;
    float buffArmorBonusMult;
    float buffSpeedBonusMult;
    float burstDurationSec;
    float burstDexterityBonus;
    float burstToughnessBonus;
};

struct BuffEntry
{
    float remainingSec;
    float maxDurationSec;
    float armorBonusMult;
    float speedBonusMult;
    float burstRemainingSec;
    float burstDexBonus;
    float appliedToughDelta;

    BuffEntry()
        : remainingSec(0.0f)
        , maxDurationSec(25.0f)
        , armorBonusMult(10.0f)
        , speedBonusMult(2.0f)
        , burstRemainingSec(0.0f)
        , burstDexBonus(0.0f)
        , appliedToughDelta(0.0f)
    {
    }
};

struct BurstExpireItem
{
    hand charHandle;
    float appliedToughDelta;

    BurstExpireItem()
        : appliedToughDelta(0.0f)
    {
    }
};

// Expose protected engine methods for hooking/invocation
class MedicalSystemAccessor : public MedicalSystem
{
public:
    using MedicalSystem::applyDamage;
};

class CharStatsAccessor : public CharStats
{
public:
    using CharStats::calculateMaxRunSpeed;
    using CharStats::_NV__recalculateStats;
};

static HMODULE g_hModule = NULL;
static CRITICAL_SECTION g_lock;
static bool g_lockReady = false;

static LastStandAudio g_audio;
static LastStandOverlay g_overlay;

// Hidden per-character set. Once triggered, added so next death is not intercepted.
static std::set<hand, HandLess> g_lastStandUsed;

// Active 25s armor/speed buffs + 3s temporary Dexterity/Toughness burst per character.
static std::map<hand, BuffEntry, HandLess> g_buffRemaining;

// Real-time global cooldown tracker.
static LARGE_INTEGER g_lastTriggerQpc;
static bool g_hasLastTriggerQpc = false;

// Pending camera focus/follow/selection target applied on main thread when cutscene starts.
static hand g_pendingFocusHandle;
static bool g_hasPendingFocus = false;

// RNG state protected by g_lock.
static uint32_t g_rngState = 0;

// Thread-local re-entrancy guard so MedicalSystem::applyDamage -> HealthPartStatus::applyDamage is not double-scaled.
static __declspec(thread) int t_inMedicalApplyDamage = 0;

// High-resolution timer state for real-time cutscene & in-game buff ticking.
static LARGE_INTEGER g_qpcFreq;
static LARGE_INTEGER g_lastLoopQpc;
static bool g_hasLastLoopQpc = false;

static volatile LONG g_cutscenePendingStart = 0;
static bool g_cutsceneActive = false;
static LARGE_INTEGER g_cutsceneStartQpc;
static bool g_dronePlayed = false;
static bool g_unpausedAt67 = false;

static float ClampFloat(float v, float lo, float hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static float GetElapsedSeconds(const LARGE_INTEGER& startQpc)
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (g_qpcFreq.QuadPart <= 0)
        return 0.0f;
    return (float)((double)(now.QuadPart - startQpc.QuadPart) / (double)g_qpcFreq.QuadPart);
}

static float NextRandom0to100()
{
    EnterCriticalSection(&g_lock);
    if (g_rngState == 0)
    {
        LARGE_INTEGER qpc;
        QueryPerformanceCounter(&qpc);
        uint32_t seed = (uint32_t)qpc.LowPart ^ (uint32_t)qpc.HighPart ^ (uint32_t)GetTickCount() ^ (uint32_t)(uintptr_t)&g_rngState;
        if (seed == 0)
            seed = 0x6D2B79F5u;
        g_rngState = seed;
    }
    uint32_t x = g_rngState;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    g_rngState = x;
    LeaveCriticalSection(&g_lock);

    // Divide by 2^32 so return is strictly in [0.0f, 100.0f)
    return (float)(((double)x / 4294967296.0) * 100.0);
}

static std::string GetPluginDirectory()
{
    char modulePath[MAX_PATH] = { 0 };
    if (g_hModule != NULL && GetModuleFileNameA(g_hModule, modulePath, MAX_PATH) > 0)
    {
        std::string path(modulePath);
        size_t slash = path.find_last_of("\\/");
        if (slash != std::string::npos)
            return path.substr(0, slash);
    }
    return ".";
}

static std::string GetAssetsDirectory()
{
    return GetPluginDirectory() + "\\assets";
}

static std::string GetIniPath()
{
    return GetPluginDirectory() + "\\LastStand.ini";
}

static float ReadIniFloat(const char* section, const char* key, float defaultVal, const std::string& iniPath)
{
    std::ostringstream defStream;
    defStream << defaultVal;
    char buf[128] = { 0 };
    GetPrivateProfileStringA(section, key, defStream.str().c_str(), buf, (DWORD)sizeof(buf), iniPath.c_str());
    char* endPtr = NULL;
    double parsed = std::strtod(buf, &endPtr);
    if (endPtr == buf)
        return defaultVal;
    return (float)parsed;
}

static void WriteDefaultIni(const std::string& iniPath)
{
    std::ofstream out(iniPath.c_str());
    if (!out.is_open())
        return;

    out << "[LastStand]\r\n";
    out << "; All settings hot-reload on trigger check (no game restart needed)\r\n\r\n";
    out << "; 0 = Once per character per save/load (default), 1 = Allow unlimited Last Stand triggers per character\r\n";
    out << "InfiniteLastStand=0\r\n\r\n";
    out << "; 1 = Force 100% trigger chance and ignore global cooldown (useful for testing)\r\n";
    out << "AlwaysTrigger=0\r\n\r\n";
    out << "; Global real-time cooldown in seconds between Last Stand triggers across the squad (default 180 = 3 min)\r\n";
    out << "GlobalCooldownSec=180\r\n\r\n";
    out << "; 1 = When standing squad members <= 1, bypass global cooldown so the last survivor still triggers\r\n";
    out << "LastMemberIgnoresCooldown=1\r\n\r\n";
    out << "; Trigger chance settings:\r\n";
    out << "; - When standing count > FinalSurvivorsThreshold: chance scales BaseChanceMinPercent..BaseChanceMaxPercent by overall skill\r\n";
    out << "; - When standing count <= FinalSurvivorsThreshold: floor rises from FinalSurvivorsStartPercent toward 100% (1 standing = 100%)\r\n";
    out << "FinalSurvivorsThreshold=4\r\n";
    out << "BaseChanceMinPercent=5\r\n";
    out << "BaseChanceMaxPercent=40\r\n";
    out << "FinalSurvivorsStartPercent=55\r\n";
    out << "FinalSurvivorsSkillBonusPercent=25\r\n\r\n";
    out << "; 1 = Select character, focus close-up camera, and lock camera follow on trigger\r\n";
    out << "FocusCameraOnTrigger=1\r\n\r\n";
    out << "; Main decaying buff duration (in-game seconds) & multipliers (+10.0 = +1000% armor, +2.0 = +200% speed)\r\n";
    out << "BuffDurationSec=25.0\r\n";
    out << "BuffArmorBonusMult=10.0\r\n";
    out << "BuffSpeedBonusMult=2.0\r\n\r\n";
    out << "; Temporary startup burst (in-game seconds after unpausing) granting extra Dexterity and Toughness\r\n";
    out << "BurstDurationSec=3.0\r\n";
    out << "BurstDexterityBonus=150.0\r\n";
    out << "BurstToughnessBonus=150.0\r\n";
}

static LastStandConfig LoadConfig(bool createIfMissing)
{
    std::string iniPath = GetIniPath();
    if (createIfMissing && GetFileAttributesA(iniPath.c_str()) == INVALID_FILE_ATTRIBUTES)
    {
        WriteDefaultIni(iniPath);
    }

    LastStandConfig cfg;
    cfg.infiniteLastStand = (GetPrivateProfileIntA("LastStand", "InfiniteLastStand", 0, iniPath.c_str()) != 0);
    cfg.alwaysTrigger = (GetPrivateProfileIntA("LastStand", "AlwaysTrigger", 0, iniPath.c_str()) != 0);

    cfg.globalCooldownSec = ReadIniFloat("LastStand", "GlobalCooldownSec", 180.0f, iniPath);
    if (cfg.globalCooldownSec < 0.0f) cfg.globalCooldownSec = 0.0f;

    cfg.lastMemberIgnoresCooldown = (GetPrivateProfileIntA("LastStand", "LastMemberIgnoresCooldown", 1, iniPath.c_str()) != 0);

    int thresh = (int)GetPrivateProfileIntA("LastStand", "FinalSurvivorsThreshold", 4, iniPath.c_str());
    if (thresh < 1) thresh = 1;
    cfg.finalSurvivorsThreshold = thresh;

    cfg.baseChanceMinPercent = ClampFloat(ReadIniFloat("LastStand", "BaseChanceMinPercent", 5.0f, iniPath), 0.0f, 100.0f);
    cfg.baseChanceMaxPercent = ClampFloat(ReadIniFloat("LastStand", "BaseChanceMaxPercent", 40.0f, iniPath), 0.0f, 100.0f);
    if (cfg.baseChanceMaxPercent < cfg.baseChanceMinPercent)
        cfg.baseChanceMaxPercent = cfg.baseChanceMinPercent;

    cfg.finalSurvivorsStartPercent = ClampFloat(ReadIniFloat("LastStand", "FinalSurvivorsStartPercent", 55.0f, iniPath), 0.0f, 100.0f);
    cfg.finalSurvivorsSkillBonusPercent = ClampFloat(ReadIniFloat("LastStand", "FinalSurvivorsSkillBonusPercent", 25.0f, iniPath), 0.0f, 100.0f);

    cfg.focusCameraOnTrigger = (GetPrivateProfileIntA("LastStand", "FocusCameraOnTrigger", 1, iniPath.c_str()) != 0);

    cfg.buffDurationSec = ReadIniFloat("LastStand", "BuffDurationSec", 25.0f, iniPath);
    if (cfg.buffDurationSec < 0.0f) cfg.buffDurationSec = 0.0f;

    cfg.buffArmorBonusMult = ReadIniFloat("LastStand", "BuffArmorBonusMult", 10.0f, iniPath);
    if (cfg.buffArmorBonusMult < 0.0f) cfg.buffArmorBonusMult = 0.0f;

    cfg.buffSpeedBonusMult = ReadIniFloat("LastStand", "BuffSpeedBonusMult", 2.0f, iniPath);
    if (cfg.buffSpeedBonusMult < 0.0f) cfg.buffSpeedBonusMult = 0.0f;

    cfg.burstDurationSec = ReadIniFloat("LastStand", "BurstDurationSec", 3.0f, iniPath);
    if (cfg.burstDurationSec < 0.0f) cfg.burstDurationSec = 0.0f;

    cfg.burstDexterityBonus = ReadIniFloat("LastStand", "BurstDexterityBonus", 150.0f, iniPath);
    if (cfg.burstDexterityBonus < 0.0f) cfg.burstDexterityBonus = 0.0f;

    cfg.burstToughnessBonus = ReadIniFloat("LastStand", "BurstToughnessBonus", 150.0f, iniPath);
    if (cfg.burstToughnessBonus < 0.0f) cfg.burstToughnessBonus = 0.0f;

    return cfg;
}

static MyGUI::Widget* FindWidgetBySuffix(MyGUI::EnumeratorWidgetPtr enumerator, const std::string& suffix)
{
    while (enumerator.next())
    {
        MyGUI::Widget* w = enumerator.current();
        if (w != NULL)
        {
            const std::string& widgetName = w->getName();
            size_t splitPos = widgetName.find('_');
            if (splitPos != std::string::npos && widgetName.substr(splitPos + 1) == suffix)
                return w;
            if (w->getChildCount() > 0)
            {
                MyGUI::Widget* child = FindWidgetBySuffix(w->getEnumerator(), suffix);
                if (child != NULL)
                    return child;
            }
        }
    }
    return NULL;
}

static MyGUI::Button* FindSpeedButton(int indexZeroBased, const std::string& suffix)
{
    if (gui != NULL && gui->mainbar != NULL && indexZeroBased >= 0 && (unsigned int)indexZeroBased < gui->mainbar->speedButtons.size())
    {
        MyGUI::Button* b = gui->mainbar->speedButtons[(unsigned int)indexZeroBased];
        if (b != NULL)
            return b;
    }
    MyGUI::Gui* myGui = MyGUI::Gui::getInstancePtr();
    if (myGui != NULL)
    {
        MyGUI::Widget* w = FindWidgetBySuffix(myGui->getEnumerator(), suffix);
        if (w != NULL)
            return w->castType<MyGUI::Button>(false);
    }
    return NULL;
}

// NOTE (KenshiLib 0.5.0 / RE_Kenshi 0.3.5 compatibility compromise):
// KenshiLib.dll shipped with RE_Kenshi 0.3.5 does NOT export GameWorld::userPause,
// GameWorld::togglePause, or GameWorld::setGameSpeed. Firing the native MyGUI
// TimeSpeedButton1/TimeSpeedButton2 click delegates routes directly into Kenshi's
// MainBarGUI::changeSpeed handler, keeping pause state, background threads, HUD
// button highlights, and RE_Kenshi custom speeds in sync without signature scanning.
static void PauseGameMainThread(GameWorld* world)
{
    if (world == NULL)
        return;

    if (!world->isPaused())
    {
        MyGUI::Button* btnPause = FindSpeedButton(0, "TimeSpeedButton1");
        if (btnPause != NULL)
            btnPause->eventMouseButtonClick(btnPause);
    }

    if (!world->isPaused())
    {
        world->paused = true;
        world->frameSpeedMult = 0.0f;
    }
}

static void UnpauseAndSet1xMainThread(GameWorld* world)
{
    if (world == NULL)
        return;

    MyGUI::Button* btn1x = FindSpeedButton(1, "TimeSpeedButton2");
    if (btn1x != NULL)
        btn1x->eventMouseButtonClick(btn1x);

    if (world->isPaused())
    {
        MyGUI::Button* btnPause = FindSpeedButton(0, "TimeSpeedButton1");
        if (btnPause != NULL)
            btnPause->eventMouseButtonClick(btnPause);
        if (btn1x != NULL)
            btn1x->eventMouseButtonClick(btn1x);
    }

    if (world->isPaused())
        world->paused = false;
    world->frameSpeedMult = 1.0f;
}

static bool IsInCurrentPlayerSquad(Character* ch)
{
    if (ch == NULL || ou == NULL || ou->player == NULL)
        return false;
    if (!ch->isPlayerCharacter())
        return false;

    Platoon* curPlatoon = ou->player->getCurrentPlatoon();
    ActivePlatoon* charPlatoon = ch->getPlatoon();
    if (curPlatoon == NULL || charPlatoon == NULL)
        return false;

    return (charPlatoon->me == curPlatoon || curPlatoon->getActivePlatoon() == charPlatoon);
}

static int CountStandingSquadMembers(Character* ch)
{
    if (ch == NULL)
        return 1;

    ActivePlatoon* ap = ch->getPlatoon();
    if (ap == NULL)
        return 1;

    int n = ap->getNumThings();
    int standingCount = 0;
    for (int i = 0; i < n; ++i)
    {
        RootObject* obj = ap->getThing(i);
        if (obj == NULL)
            continue;
        if (obj == (RootObject*)ch)
        {
            ++standingCount;
            continue;
        }
        Character* member = obj->getHandle().getCharacter();
        if (member != NULL && !member->isDead() && !member->isUnconcious())
            ++standingCount;
    }

    return (standingCount < 1) ? 1 : standingCount;
}

static bool TryGetBuffEntry(Character* ch, BuffEntry& out)
{
    if (ch == NULL)
        return false;

    const hand& h = ch->getHandle();
    bool found = false;
    EnterCriticalSection(&g_lock);
    std::map<hand, BuffEntry, HandLess>::iterator it = g_buffRemaining.find(h);
    if (it != g_buffRemaining.end())
    {
        out = it->second;
        found = true;
    }
    LeaveCriticalSection(&g_lock);
    return found;
}

static float GetArmorBuffScale(Character* ch)
{
    BuffEntry entry;
    if (TryGetBuffEntry(ch, entry) && entry.remainingSec > 0.0f && entry.maxDurationSec > 0.0f && entry.armorBonusMult > 0.0f)
    {
        float bonusArmor = entry.armorBonusMult * (entry.remainingSec / entry.maxDurationSec);
        return 1.0f / (1.0f + bonusArmor);
    }
    return 1.0f;
}

static float GetSpeedBuffMult(Character* ch)
{
    BuffEntry entry;
    if (TryGetBuffEntry(ch, entry) && entry.remainingSec > 0.0f && entry.maxDurationSec > 0.0f && entry.speedBonusMult > 0.0f)
    {
        return 1.0f + entry.speedBonusMult * (entry.remainingSec / entry.maxDurationSec);
    }
    return 1.0f;
}

static float GetBurstDexBonus(Character* ch)
{
    BuffEntry entry;
    if (TryGetBuffEntry(ch, entry) && entry.burstRemainingSec > 0.0f && entry.burstDexBonus > 0.0f)
        return entry.burstDexBonus;
    return 0.0f;
}

static void ApplyLastStandRecovery(Character* ch)
{
    MedicalSystem& med = ch->medical;

    med.dead = false;
    med.bloodlossTrauma = false;
    med.sub50KO = false;
    med.crippled = false;

    // Adjust all body parts: minimum 50 HP, preserve higher HP,
    // push cut damage strictly to the right of 50, and stop 90% of bleeding.
    for (unsigned int i = 0; i < med.anatomy.size(); ++i)
    {
        MedicalSystem::HealthPartStatus* part = med.anatomy[i];
        if (part == NULL)
            continue;

        float maxH = part->maxHealth();
        if (maxH <= 0.0f) maxH = part->_maxHealth;
        if (maxH <= 0.0f) maxH = 100.0f;

        float floorHP = (maxH < 50.0f) ? maxH : 50.0f;

        if (maxH - part->wearDamage < floorHP)
        {
            part->wearDamage = maxH - floorHP;
            if (part->wearDamage < 0.0f)
                part->wearDamage = 0.0f;
        }

        float currentHP = part->flesh - part->fleshStun;
        if (currentHP < floorHP)
        {
            if (part->flesh < floorHP)
                part->flesh = floorHP;

            float allowedStun = part->flesh - floorHP;
            if (part->fleshStun > allowedStun)
                part->fleshStun = allowedStun;
            if (part->fleshStun < 0.0f)
                part->fleshStun = 0.0f;
        }

        float effMax = maxH - part->wearDamage;
        float cutDmg = effMax - part->flesh;
        if (cutDmg < 0.0f) cutDmg = 0.0f;

        if (part->bandaging < 0.0f) part->bandaging = 0.0f;
        if (part->bandaging > cutDmg) part->bandaging = cutDmg;

        float unbandaged = cutDmg - part->bandaging;
        if (unbandaged > 0.0f)
        {
            part->bandaging += unbandaged * 0.90f;
            if (part->bandaging > cutDmg)
                part->bandaging = cutDmg;
        }

        part->derivedFleshHealthPercent = (maxH > 0.0f) ? ((part->flesh - part->fleshStun) / maxH) : 1.0f;
    }

    med.extraBloodLossFromBodyparts *= 0.10f;
    med.currentBleedRate *= 0.10f;

    float maxBlood = med.getMaxBlood();
    if (maxBlood > 0.0f)
        med.blood = maxBlood;
    med.bloodlossTrauma = false;

    med.knockoutForceTimer(0.1f);
    med.knockoutTimer = 0.1f;

    med._NV_updateStats();
    med._NV_periodicUpdate();
    med._reassessRagdollPartsAssumingWeJustClearedTheEntireRagdoll();
    if (ou != NULL)
        ou->addPortraitUpdate(ch->getHandle());
}

// Hook 1: Character::declareDead
void (*Character_declareDead_orig)(Character* thisptr) = NULL;
void Character_declareDead_hook(Character* thisptr)
{
    if (!IsInCurrentPlayerSquad(thisptr))
    {
        Character_declareDead_orig(thisptr);
        return;
    }

    const hand& h = thisptr->getHandle();
    LastStandConfig cfg = LoadConfig(false);

    // 1. Check per-character once-per-save guard
    bool alreadyUsed = false;
    if (!cfg.infiniteLastStand)
    {
        EnterCriticalSection(&g_lock);
        alreadyUsed = (g_lastStandUsed.find(h) != g_lastStandUsed.end());
        LeaveCriticalSection(&g_lock);
    }

    if (alreadyUsed)
    {
        Character_declareDead_orig(thisptr);
        return;
    }

    // 2. Do not stack another cutscene while one is already active or pending
    if ((g_cutsceneActive || g_cutscenePendingStart != 0) && !cfg.alwaysTrigger)
    {
        Character_declareDead_orig(thisptr);
        return;
    }

    int standingCount = CountStandingSquadMembers(thisptr);

    // 3. Global real-time cooldown check (optional bypass when standing count <= 1)
    bool hasLastTrigger = false;
    LARGE_INTEGER lastTriggerQpc;
    EnterCriticalSection(&g_lock);
    hasLastTrigger = g_hasLastTriggerQpc;
    lastTriggerQpc = g_lastTriggerQpc;
    LeaveCriticalSection(&g_lock);

    bool bypassCooldown = cfg.alwaysTrigger || (cfg.lastMemberIgnoresCooldown && standingCount <= 1);
    if (!bypassCooldown && cfg.globalCooldownSec > 0.0f && hasLastTrigger)
    {
        float sinceLast = GetElapsedSeconds(lastTriggerQpc);
        if (sinceLast >= 0.0f && sinceLast < cfg.globalCooldownSec)
        {
            std::ostringstream oss;
            oss << "LastStand skipped due to global cooldown (" << sinceLast << "s / " << cfg.globalCooldownSec << "s).";
            DebugLog(oss.str());
            Character_declareDead_orig(thisptr);
            return;
        }
    }

    // 4. Trigger chance check based on standing squad count + overall skill level
    float overallSkill = (thisptr->stats != NULL) ? thisptr->stats->getOverallSkillLevel_0_100() : 0.0f;
    overallSkill = ClampFloat(overallSkill, 0.0f, 100.0f);
    float skill01 = overallSkill / 100.0f;
    float chance = 100.0f;

    if (!cfg.alwaysTrigger)
    {
        int thresh = (cfg.finalSurvivorsThreshold < 1) ? 1 : cfg.finalSurvivorsThreshold;
        if (standingCount <= 1)
        {
            chance = 100.0f;
        }
        else if (standingCount <= thresh)
        {
            float progress = (thresh > 1) ? ((float)(thresh - standingCount) / (float)(thresh - 1)) : 1.0f;
            float floorChance = cfg.finalSurvivorsStartPercent + (100.0f - cfg.finalSurvivorsStartPercent) * progress;
            chance = floorChance + cfg.finalSurvivorsSkillBonusPercent * skill01;
        }
        else
        {
            chance = cfg.baseChanceMinPercent + (cfg.baseChanceMaxPercent - cfg.baseChanceMinPercent) * skill01;
        }
        chance = ClampFloat(chance, 0.0f, 100.0f);

        if (chance < 100.0f)
        {
            float roll = NextRandom0to100();
            if (roll >= chance)
            {
                std::ostringstream oss;
                oss << "LastStand roll missed (standing=" << standingCount
                    << ", skill=" << overallSkill
                    << ", chance=" << chance << "%, roll=" << roll << ").";
                DebugLog(oss.str());
                Character_declareDead_orig(thisptr);
                return;
            }
        }
    }

    // 5. Commit trigger + record buffs
    float newAppliedToughDelta = (cfg.burstDurationSec > 0.0f && cfg.burstToughnessBonus > 0.0f) ? cfg.burstToughnessBonus : 0.0f;
    float prevAppliedToughDelta = 0.0f;

    EnterCriticalSection(&g_lock);
    std::map<hand, BuffEntry, HandLess>::iterator prevIt = g_buffRemaining.find(h);
    if (prevIt != g_buffRemaining.end())
        prevAppliedToughDelta = prevIt->second.appliedToughDelta;

    if (!cfg.infiniteLastStand)
        g_lastStandUsed.insert(h);

    QueryPerformanceCounter(&g_lastTriggerQpc);
    g_hasLastTriggerQpc = true;

    BuffEntry entry;
    entry.remainingSec = cfg.buffDurationSec;
    entry.maxDurationSec = cfg.buffDurationSec;
    entry.armorBonusMult = cfg.buffArmorBonusMult;
    entry.speedBonusMult = cfg.buffSpeedBonusMult;
    entry.burstRemainingSec = cfg.burstDurationSec;
    entry.burstDexBonus = cfg.burstDexterityBonus;
    entry.appliedToughDelta = newAppliedToughDelta;
    g_buffRemaining[h] = entry;

    g_pendingFocusHandle = h;
    g_hasPendingFocus = cfg.focusCameraOnTrigger;
    LeaveCriticalSection(&g_lock);

    // Apply temporary toughness burst without double-stacking on infinite re-triggers
    float netToughDelta = newAppliedToughDelta - prevAppliedToughDelta;
    if (thisptr->stats != NULL && netToughDelta != 0.0f)
    {
        thisptr->stats->_toughness += netToughDelta;
        if (thisptr->stats->_toughness < 1.0f)
            thisptr->stats->_toughness = 1.0f;
    }

    {
        std::ostringstream oss;
        oss << "LastStand triggered! standing=" << standingCount
            << ", skill=" << overallSkill
            << ", chance=" << chance << "%.";
        DebugLog(oss.str());
    }

    ApplyLastStandRecovery(thisptr);

    if (thisptr->stats != NULL)
    {
        static_cast<CharStatsAccessor*>(thisptr->stats)->_NV__recalculateStats();
    }

    g_audio.TriggerDuckAndInitialSounds();

    QueryPerformanceCounter(&g_cutsceneStartQpc);
    InterlockedExchange(&g_cutscenePendingStart, 1);
}

// Hook 2a: MedicalSystem::applyDamage (5-arg primary combat damage entry)
void (*MedicalSystem_applyDamage_orig)(MedicalSystem* thisptr, MedicalSystem::HealthPartStatus* part, const Damages& damage, bool loadingSavestate, bool canSever, const Ogre::Vector3& force) = NULL;
void MedicalSystem_applyDamage_hook(MedicalSystem* thisptr, MedicalSystem::HealthPartStatus* part, const Damages& damage, bool loadingSavestate, bool canSever, const Ogre::Vector3& force)
{
    float dmgScale = (!loadingSavestate && thisptr != NULL) ? GetArmorBuffScale(thisptr->me) : 1.0f;
    if (dmgScale < 1.0f)
    {
        Damages scaled(damage);
        scaled.cut *= dmgScale;
        scaled.blunt *= dmgScale;
        scaled.pierce *= dmgScale;
        scaled.extraStun *= dmgScale;

        ++t_inMedicalApplyDamage;
        MedicalSystem_applyDamage_orig(thisptr, part, scaled, loadingSavestate, canSever, force);
        --t_inMedicalApplyDamage;
        return;
    }

    ++t_inMedicalApplyDamage;
    MedicalSystem_applyDamage_orig(thisptr, part, damage, loadingSavestate, canSever, force);
    --t_inMedicalApplyDamage;
}

// Hook 2b: MedicalSystem::HealthPartStatus::applyDamage (fallback for non-MedicalSystem::applyDamage paths)
void (*HealthPartStatus_applyDamage_orig)(MedicalSystem::HealthPartStatus* thisptr, const Damages& damage) = NULL;
void HealthPartStatus_applyDamage_hook(MedicalSystem::HealthPartStatus* thisptr, const Damages& damage)
{
    if (t_inMedicalApplyDamage == 0 && thisptr != NULL)
    {
        float dmgScale = GetArmorBuffScale(thisptr->me);
        if (dmgScale < 1.0f)
        {
            Damages scaled(damage);
            scaled.cut *= dmgScale;
            scaled.blunt *= dmgScale;
            scaled.pierce *= dmgScale;
            scaled.extraStun *= dmgScale;

            HealthPartStatus_applyDamage_orig(thisptr, scaled);
            return;
        }
    }

    HealthPartStatus_applyDamage_orig(thisptr, damage);
}

// Hook 3a: CharStats::calculateMaxRunSpeed (+200% linearly decaying over BuffDurationSec)
void (*CharStats_calculateMaxRunSpeed_orig)(CharStats* thisptr) = NULL;
void CharStats_calculateMaxRunSpeed_hook(CharStats* thisptr)
{
    CharStats_calculateMaxRunSpeed_orig(thisptr);

    if (thisptr != NULL && thisptr->me != NULL)
    {
        float speedMult = GetSpeedBuffMult(thisptr->me);
        if (speedMult > 1.0f)
            thisptr->moveSpeed *= speedMult;
    }
}

// Hook 3b: MedicalSystem::getMovementSpeedInjuryMultiplier (prevent 50 HP leg injury from crippling the speed surge)
float (*MedicalSystem_getMoveInjuryMult_orig)(MedicalSystem* thisptr) = NULL;
float MedicalSystem_getMoveInjuryMult_hook(MedicalSystem* thisptr)
{
    float mult = MedicalSystem_getMoveInjuryMult_orig(thisptr);
    if (thisptr != NULL && thisptr->me != NULL && mult < 1.0f)
    {
        BuffEntry entry;
        if (TryGetBuffEntry(thisptr->me, entry) && entry.remainingSec > 0.0f)
            return 1.0f;
    }
    return mult;
}

// Hook 3c: CharStats::dexterityActual (temporary Dexterity burst during first BurstDurationSec after unpausing)
float (*CharStats_dexterityActual_orig)(const CharStats* thisptr) = NULL;
float CharStats_dexterityActual_hook(const CharStats* thisptr)
{
    float val = CharStats_dexterityActual_orig(thisptr);
    if (thisptr != NULL && thisptr->me != NULL)
    {
        float bonus = GetBurstDexBonus(thisptr->me);
        if (bonus > 0.0f)
            val += bonus;
    }
    return val;
}

// Hook 3d: CharStats::getStat (reflect temporary Dexterity burst in UI/combat speed calculations)
float (*CharStats_getStat_orig)(const CharStats* thisptr, StatsEnumerated what, bool unmodified) = NULL;
float CharStats_getStat_hook(const CharStats* thisptr, StatsEnumerated what, bool unmodified)
{
    float val = CharStats_getStat_orig(thisptr, what, unmodified);
    if (!unmodified && what == STAT_DEXTERITY && thisptr != NULL && thisptr->me != NULL)
    {
        float bonus = GetBurstDexBonus(thisptr->me);
        if (bonus > 0.0f)
            val += bonus;
    }
    return val;
}

// Hook 4: GameWorld::_NV_mainLoop_GPUSensitiveStuff (main/render thread tick)
void (*GameWorld_mainLoop_orig)(GameWorld* thisptr, float time) = NULL;
void GameWorld_mainLoop_hook(GameWorld* thisptr, float time)
{
    LARGE_INTEGER nowQpc;
    QueryPerformanceCounter(&nowQpc);
    float realDt = 0.0f;
    if (g_hasLastLoopQpc && g_qpcFreq.QuadPart > 0)
    {
        realDt = (float)((double)(nowQpc.QuadPart - g_lastLoopQpc.QuadPart) / (double)g_qpcFreq.QuadPart);
        if (realDt < 0.0f) realDt = 0.0f;
        if (realDt > 0.25f) realDt = 0.25f;
    }
    g_lastLoopQpc = nowQpc;
    g_hasLastLoopQpc = true;

    // Tick armor/speed buffs and temporary Dexterity/Toughness burst only while simulation is running
    if (thisptr != NULL && !thisptr->isPaused() && realDt > 0.0f)
    {
        float gameDt = realDt * thisptr->getFrameSpeedMultiplier();
        if (gameDt > 0.0f)
        {
            std::vector<hand> speedRefreshHandles;
            std::vector<BurstExpireItem> burstExpireList;

            EnterCriticalSection(&g_lock);
            std::map<hand, BuffEntry, HandLess>::iterator it = g_buffRemaining.begin();
            while (it != g_buffRemaining.end())
            {
                if (it->second.remainingSec > 0.0f)
                {
                    it->second.remainingSec -= gameDt;
                    if (it->second.remainingSec < 0.0f)
                        it->second.remainingSec = 0.0f;
                    speedRefreshHandles.push_back(it->first);
                }

                if (it->second.burstRemainingSec > 0.0f)
                {
                    it->second.burstRemainingSec -= gameDt;
                    if (it->second.burstRemainingSec <= 0.0f)
                    {
                        it->second.burstRemainingSec = 0.0f;
                        BurstExpireItem expItem;
                        expItem.charHandle = it->first;
                        expItem.appliedToughDelta = it->second.appliedToughDelta;
                        burstExpireList.push_back(expItem);
                        it->second.appliedToughDelta = 0.0f;
                    }
                }

                if (it->second.remainingSec <= 0.0f && it->second.burstRemainingSec <= 0.0f)
                {
                    std::map<hand, BuffEntry, HandLess>::iterator eraseIt = it++;
                    g_buffRemaining.erase(eraseIt);
                }
                else
                {
                    ++it;
                }
            }
            LeaveCriticalSection(&g_lock);

            for (size_t i = 0; i < burstExpireList.size(); ++i)
            {
                Character* c = burstExpireList[i].charHandle.getCharacter();
                if (c != NULL && c->stats != NULL)
                {
                    if (burstExpireList[i].appliedToughDelta != 0.0f)
                    {
                        c->stats->_toughness -= burstExpireList[i].appliedToughDelta;
                        if (c->stats->_toughness < 1.0f)
                            c->stats->_toughness = 1.0f;
                    }
                    static_cast<CharStatsAccessor*>(c->stats)->_NV__recalculateStats();
                    if (ou != NULL)
                        ou->addPortraitUpdate(burstExpireList[i].charHandle);
                }
            }

            for (size_t i = 0; i < speedRefreshHandles.size(); ++i)
            {
                Character* c = speedRefreshHandles[i].getCharacter();
                if (c != NULL && c->stats != NULL)
                    CharStats_calculateMaxRunSpeed_hook(c->stats);
            }
        }
    }

    // Start pause + camera focus + pure black overlay on main thread when triggered
    if (InterlockedExchange(&g_cutscenePendingStart, 0) == 1)
    {
        PauseGameMainThread(thisptr);

        bool doFocus = false;
        hand focusHandle;
        EnterCriticalSection(&g_lock);
        doFocus = g_hasPendingFocus;
        focusHandle = g_pendingFocusHandle;
        g_hasPendingFocus = false;
        LeaveCriticalSection(&g_lock);

        if (doFocus && ou != NULL && ou->player != NULL)
        {
            Character* target = focusHandle.getCharacter();
            if (target != NULL)
            {
                ou->player->_selectPlayerCharacter(target, false, true);
                CameraClass* cam = ou->player->getCamera();
                if (cam != NULL)
                {
                    struct RawVec3 { float x, y, z; };
                    typedef char CheckVec3Size[(sizeof(Ogre::Vector3) == sizeof(RawVec3)) ? 1 : -1];
                    RawVec3 offset = { 0.0f, 1.5f, 0.0f };
                    cam->focusCameraOnObject(target, *reinterpret_cast<const Ogre::Vector3*>(&offset), true);
                    cam->followObject(focusHandle);
                }
            }
        }

        g_cutsceneActive = true;
        g_dronePlayed = false;
        g_unpausedAt67 = false;
        g_overlay.Start();
    }

    if (g_cutsceneActive)
    {
        float elapsed = GetElapsedSeconds(g_cutsceneStartQpc);

        g_audio.UpdateDucking(elapsed);

        if (!g_dronePlayed && elapsed >= 2.0f)
        {
            g_dronePlayed = true;
            g_audio.PlayDrone();
        }

        if (!g_unpausedAt67 && elapsed >= 6.7f)
        {
            g_unpausedAt67 = true;
            UnpauseAndSet1xMainThread(thisptr);
        }

        bool overlayVisible = g_overlay.Update(elapsed);
        if (!overlayVisible && elapsed >= 10.7f)
        {
            g_cutsceneActive = false;
        }
    }

    GameWorld_mainLoop_orig(thisptr, time);
}

// Hook 6: GameWorld::_clearAndDestroyGameWorldStuff (clear per-save state on reload/new game)
void (*GameWorld_clearWorld_orig)(GameWorld* thisptr) = NULL;
void GameWorld_clearWorld_hook(GameWorld* thisptr)
{
    std::vector<BurstExpireItem> pendingRevert;

    EnterCriticalSection(&g_lock);
    for (std::map<hand, BuffEntry, HandLess>::iterator it = g_buffRemaining.begin(); it != g_buffRemaining.end(); ++it)
    {
        if (it->second.appliedToughDelta != 0.0f)
        {
            BurstExpireItem item;
            item.charHandle = it->first;
            item.appliedToughDelta = it->second.appliedToughDelta;
            pendingRevert.push_back(item);
        }
    }
    g_lastStandUsed.clear();
    g_buffRemaining.clear();
    g_hasLastTriggerQpc = false;
    g_hasPendingFocus = false;
    LeaveCriticalSection(&g_lock);

    for (size_t i = 0; i < pendingRevert.size(); ++i)
    {
        Character* c = pendingRevert[i].charHandle.getCharacter();
        if (c != NULL && c->stats != NULL)
        {
            c->stats->_toughness -= pendingRevert[i].appliedToughDelta;
            if (c->stats->_toughness < 1.0f)
                c->stats->_toughness = 1.0f;
        }
    }

    InterlockedExchange(&g_cutscenePendingStart, 0);
    g_cutsceneActive = false;
    g_dronePlayed = false;
    g_unpausedAt67 = false;
    g_overlay.Stop();
    g_audio.CancelAndRestore();

    GameWorld_clearWorld_orig(thisptr);
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved)
{
    if (ul_reason_for_call == DLL_PROCESS_ATTACH)
    {
        g_hModule = hModule;
        DisableThreadLibraryCalls(hModule);
    }
    return TRUE;
}

template <typename TargetFn, typename HookFn, typename OrigFn>
static void InstallHook(TargetFn target, HookFn hook, OrigFn* orig, const char* name)
{
    if (KenshiLib::SUCCESS != KenshiLib::AddHook(KenshiLib::GetRealAddress(target), hook, orig))
        ErrorLog(std::string("LastStand: Failed to hook ") + name + "!");
}

__declspec(dllexport) void startPlugin()
{
    QueryPerformanceFrequency(&g_qpcFreq);
    if (!g_lockReady)
    {
        InitializeCriticalSection(&g_lock);
        g_lockReady = true;
    }

    LastStandConfig cfg = LoadConfig(true);
    std::string assetsDir = GetAssetsDirectory();
    {
        std::ostringstream oss;
        oss << "LastStand: Starting plugin, assetsDir=" << assetsDir
            << ", InfiniteLastStand=" << (cfg.infiniteLastStand ? "1" : "0")
            << ", GlobalCooldownSec=" << cfg.globalCooldownSec
            << ", FinalSurvivorsThreshold=" << cfg.finalSurvivorsThreshold;
        DebugLog(oss.str());
    }

    g_audio.Init(assetsDir);
    g_overlay.Init(assetsDir);

    InstallHook(&Character::declareDead, Character_declareDead_hook, &Character_declareDead_orig, "Character::declareDead");
    InstallHook(&MedicalSystemAccessor::applyDamage, MedicalSystem_applyDamage_hook, &MedicalSystem_applyDamage_orig, "MedicalSystem::applyDamage");
    InstallHook(&MedicalSystem::HealthPartStatus::applyDamage, HealthPartStatus_applyDamage_hook, &HealthPartStatus_applyDamage_orig, "MedicalSystem::HealthPartStatus::applyDamage");
    InstallHook(&CharStatsAccessor::calculateMaxRunSpeed, CharStats_calculateMaxRunSpeed_hook, &CharStats_calculateMaxRunSpeed_orig, "CharStats::calculateMaxRunSpeed");
    InstallHook(&MedicalSystem::getMovementSpeedInjuryMultiplier, MedicalSystem_getMoveInjuryMult_hook, &MedicalSystem_getMoveInjuryMult_orig, "MedicalSystem::getMovementSpeedInjuryMultiplier");
    InstallHook(&CharStats::dexterityActual, CharStats_dexterityActual_hook, &CharStats_dexterityActual_orig, "CharStats::dexterityActual");
    InstallHook(&CharStats::getStat, CharStats_getStat_hook, &CharStats_getStat_orig, "CharStats::getStat");
    InstallHook(&GameWorld::_NV_mainLoop_GPUSensitiveStuff, GameWorld_mainLoop_hook, &GameWorld_mainLoop_orig, "GameWorld::_NV_mainLoop_GPUSensitiveStuff");
    InstallHook(&GameWorld::_clearAndDestroyGameWorldStuff, GameWorld_clearWorld_hook, &GameWorld_clearWorld_orig, "GameWorld::_clearAndDestroyGameWorldStuff");

    DebugLog("LastStand: All hooks installed.");
}
