#include "training/TrainingArenaManager.h"
#include "BotGear.h"
#include "BotAI.h"
#include "BotBattlegroundHumanlike.h"
#include "BotMovement.h"
#include "BotBattlegroundFill.h"
#include "BotEconomy.h"
#include "BotFormations.h"
#include "BotLfgFill.h"
#include "BotMgr.h"
#include "WorldBrain.h"
#include "DangerMap.h"
#include "StringFormat.h"
#include "world/encounters/WorldEncounterDirector.h"
#include "dialogue/BotDialogueManager.h"
#include "dialogue/EncounterPresentation.h"
#include "BotSpawnRandom.h"
#include "engine/CombatUtility.h"
#include "dungeon/DungeonEventRegistry.h"
#include "dungeon/DungeonRoster.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "BotTalentBuilds.h"
#include "Chat.h"
#include "CellImpl.h"
#include "GridNotifiers.h"
#include "GridNotifiersImpl.h"
#include "Creature.h"
#include "InstanceScript.h"
#include "Map.h"
#include "CommandScript.h"
#include "Creature.h"
#include "GameTime.h"
#include "Group.h"
#include "InstanceScript.h"
#include "Item.h"
#include "LFGMgr.h"
#include "Log.h"
#include "Map.h"
#include "MotionMaster.h"
#include "ObjectAccessor.h"
#include "ObjectGuid.h"
#include "PathGenerator.h"
#include "Player.h"
#include "PlayerScript.h"
#include "Spell.h"
#include "ClassSpecRoles.h"
#include "SpellAuras.h"
#include "SpellAuraEffects.h"
#include "engine/CastGuard.h"
#include "Timer.h"
#include "RBAC.h"
#include "ScriptMgr.h"
#include "UnitScript.h"
#include "AllBattlegroundScript.h"
#include "Battleground.h"
#include "World.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <deque>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

using namespace CoaDungeon;  // the scripted dungeon code, kept apart from mod-dungeon-clear

using namespace Acore::ChatCommands;

namespace
{
struct BotCombatCounters
{
    uint64 damage = 0;
    uint64 dungeonDamage = 0;
    uint64 healing = 0;
    uint32 hits = 0;
    uint32 kills = 0;
    uint32 dungeonKills = 0;
    uint32 deaths = 0;
    uint64 damageTaken = 0;
    uint64 coldDamage = 0;
    uint32 coldMaxStacks = 0;
    uint32 coldRemovals = 0;
    uint32 lastSampleMs = 0;
    std::deque<std::pair<uint32, std::string>> survival;
    ObjectGuid lastTarget;
};

std::mutex combatCountersMutex;
std::unordered_map<ObjectGuid, BotCombatCounters> combatCounters;
std::atomic<bool> collectingCombatCounters{false};
}

class coa_bot_battleground_observer : public AllBattlegroundScript
{
public:
    coa_bot_battleground_observer() : AllBattlegroundScript("coa_bot_battleground_observer",
        {ALLBATTLEGROUNDHOOK_ON_BATTLEGROUND_UPDATE_PLAYER_SCORE}) { }

    void OnBattlegroundUpdatePlayerScore(Battleground* bg, Player* player, uint32 type, uint32 value) override
    {
        if (type == SCORE_FLAG_CAPTURES)
            BotBattlegroundHumanlike::RecordCapture(player, bg, value);
    }
};

class coa_bot_graveyard_observer : public PlayerScript
{
public:
    coa_bot_graveyard_observer() : PlayerScript("coa_bot_graveyard_observer",
        {PLAYERHOOK_ON_SPELL_CAST}) { }

    void OnPlayerSpellCast(Player* player, Spell* spell, bool triggered) override
    {
        if (spell && spell->GetSpellInfo()->Id == SPELL_RESURRECTION_VISUAL)
            BotBattlegroundHumanlike::RecordGraveyardWave(player);
        else if (spell && triggered && spell->GetSpellInfo()->Id == SPELL_SPIRIT_HEAL_MANA)
            BotBattlegroundHumanlike::RecordGraveyardWave(player, true);
    }
};

class coa_bot_combat_observer : public UnitScript
{
public:
    coa_bot_combat_observer() : UnitScript("coa_bot_combat_observer", true,
        { UNITHOOK_ON_DAMAGE, UNITHOOK_ON_HEAL, UNITHOOK_ON_UNIT_DEATH, UNITHOOK_ON_UNIT_UPDATE,
            UNITHOOK_ON_PERIODIC_DAMAGE_RESULT, UNITHOOK_ON_AURA_REMOVE }) { }

    void OnDamage(Unit* attacker, Unit* victim, uint32& amount) override
    {
        if (!collectingCombatCounters.load(std::memory_order_relaxed))
            return;
        if (!victim || !amount)
            return;
        std::lock_guard lock(combatCountersMutex);
        if (auto taken = combatCounters.find(victim->GetGUID()); taken != combatCounters.end())
            taken->second.damageTaken += std::min<uint32>(amount, victim->GetHealth());
        Player* bot = attacker ? attacker->GetCharmerOrOwnerPlayerOrPlayerItself() : nullptr;
        if (!bot || !bot->IsBot())
            return;
        auto found = combatCounters.find(bot->GetGUID());
        if (found == combatCounters.end())
            return;
        uint32 applied = std::min<uint32>(amount, victim->GetHealth());
        found->second.damage += applied;
        found->second.lastTarget = victim->GetGUID();
        ++found->second.hits;
        if (victim->FindMap() && victim->GetMap()->IsDungeon())
            found->second.dungeonDamage += applied;
    }

    void OnHeal(Unit* healer, Unit* target, uint32& amount) override
    {
        if (!collectingCombatCounters.load(std::memory_order_relaxed))
            return;
        if (healer && target && healer->GetMapId() == 576 && healer->ToCreature()
            && healer->ToCreature()->GetEntry() == 28231)
            LOG_INFO("module.coa-playerbots", "NEXUS_ENEMY_HEAL healer={} target={} effective={}",
                healer->GetGUID().GetCounter(), target->GetGUID().GetCounter(),
                std::min<uint32>(amount, target->GetMaxHealth() - target->GetHealth()));
        Player* bot = healer ? healer->GetCharmerOrOwnerPlayerOrPlayerItself() : nullptr;
        if (!bot || !bot->IsBot() || !target || !amount)
            return;
        std::lock_guard lock(combatCountersMutex);
        auto found = combatCounters.find(bot->GetGUID());
        if (found != combatCounters.end())
            found->second.healing += std::min<uint32>(amount, target->GetMaxHealth() - target->GetHealth());
    }

    void OnUnitDeath(Unit* victim, Unit* killer) override
    {
        if (!collectingCombatCounters.load(std::memory_order_relaxed))
            return;
        if (victim && victim->IsPlayer())
        {
            std::lock_guard lock(combatCountersMutex);
            if (auto found = combatCounters.find(victim->GetGUID()); found != combatCounters.end())
            {
                ++found->second.deaths;
                for (auto const& sample : found->second.survival)
                    if (getMSTime() - sample.first <= 20000)
                        LOG_INFO("module.coa-playerbots", "NEXUS_DEATH_CONTEXT {}", sample.second);
            }
        }
        Player* bot = killer ? killer->GetCharmerOrOwnerPlayerOrPlayerItself() : nullptr;
        Creature* killed = victim ? victim->ToCreature() : nullptr;
        if (!bot || !bot->IsBot() || !killed)
            return;
        std::lock_guard lock(combatCountersMutex);
        auto found = combatCounters.find(bot->GetGUID());
        if (found == combatCounters.end())
            return;
        ++found->second.kills;
        if (killed->GetMap()->IsDungeon())
            ++found->second.dungeonKills;
        LOG_INFO("module.coa-playerbots", "BOT_CREATURE_KILL guid={} entry={} map={} instance={}",
            bot->GetGUID().GetCounter(), killed->GetEntry(), killed->GetMapId(), killed->GetInstanceId());
    }

    void OnPeriodicDamageResult(Unit* target, Unit*, uint32 damage, SpellInfo const* info) override
    {
        if (!collectingCombatCounters.load(std::memory_order_relaxed) || !target || !info || info->Id != 48095)
            return;
        std::lock_guard lock(combatCountersMutex);
        if (auto found = combatCounters.find(target->GetGUID()); found != combatCounters.end())
        {
            found->second.coldDamage += damage;
            LOG_INFO("module.coa-playerbots", "NEXUS_COLD_DAMAGE guid={} amount={}",
                target->GetGUID().GetCounter(), damage);
        }
    }

    void OnAuraRemove(Unit* target, AuraApplication* application, AuraRemoveMode mode) override
    {
        if (!collectingCombatCounters.load(std::memory_order_relaxed) || !target || !application
            || application->GetBase()->GetId() != 48095)
            return;
        std::lock_guard lock(combatCountersMutex);
        if (auto found = combatCounters.find(target->GetGUID()); found != combatCounters.end())
        {
            ++found->second.coldRemovals;
            uint32 stacks = application->GetBase()->GetStackAmount();
            found->second.coldMaxStacks = std::max(found->second.coldMaxStacks, stacks);
            LOG_INFO("module.coa-playerbots", "NEXUS_COLD_REMOVE guid={} mode={} alive={} moving={} stacks={}",
                target->GetGUID().GetCounter(), uint32(mode), uint32(target->IsAlive()), uint32(target->isMoving()),
                stacks);
        }
    }

    void OnUnitUpdate(Unit* unit, uint32) override
    {
        if (!collectingCombatCounters.load(std::memory_order_relaxed) || !unit || !unit->IsPlayer()
            || !unit->FindMap() || unit->GetMapId() != 576)
            return;
        Player* bot = unit->ToPlayer();
        uint32 now = getMSTime();
        {
            std::lock_guard lock(combatCountersMutex);
            auto found = combatCounters.find(bot->GetGUID());
            if (found == combatCounters.end() || now - found->second.lastSampleMs < 1000)
                return;
            found->second.lastSampleMs = now;
        }
        Aura* cold = bot->GetAura(48095);
        uint32 stacks = cold ? cold->GetStackAmount() : 0;
        Player* healer = nullptr;
        if (Group* group = bot->GetGroup())
            for (GroupReference const* ref = group->GetFirstMember(); ref; ref = ref->next())
                if (Player* member = ref->GetSource(); member && member->IsAlive()
                    && BotAI::GetRoleForClassSpec(member->getClass(),
                        member->GetPlayerSetting("core.ascension_active_spec", 0).value) == BotRole::Healer)
                    healer = member;
        std::string snapshot = Acore::StringFormat(
            "guid={} time={} hp={} mana={} cold={} rooted={} spell={} castMs={} x={} y={} z={} "
            "healerDist={} healerLos={} owner={} recovering={}", bot->GetGUID().GetCounter(), now,
            bot->GetHealth(), bot->GetPower(POWER_MANA), stacks, uint32(bot->HasUnitState(UNIT_STATE_ROOT)),
            BotAI::CastGuard::CurrentSpellId(bot), BotAI::CastGuard::CurrentSpellRemainingMs(bot),
            bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ(),
            healer && bot->IsInMap(healer) ? bot->GetDistance(healer) : -1.0f,
            uint32(healer && bot->IsInMap(healer) && bot->IsWithinLOSInMap(healer)),
            uint32(BotMovement::CurrentOwner(bot)), uint32(BotAI::IsNexusRecoveryPending(bot)));
        {
            std::lock_guard lock(combatCountersMutex);
            auto found = combatCounters.find(bot->GetGUID());
            if (found == combatCounters.end())
                return;
            auto& counters = found->second;
            counters.coldMaxStacks = std::max(counters.coldMaxStacks, stacks);
            counters.survival.emplace_back(now, snapshot);
            while (!counters.survival.empty() && now - counters.survival.front().first > 20000)
                counters.survival.pop_front();
        }
        LOG_INFO("module.coa-playerbots", "NEXUS_SURVIVAL {}", snapshot);
    }
};

class botcmd_commandscript : public CommandScript
{
public:
    botcmd_commandscript() : CommandScript("botcmd_commandscript") { }

    ChatCommandTable GetCommands() const override
    {
        static ChatCommandTable botcmdCommandTable =
        {
            { "spawnbot",     HandleBotSpawnCommand,        rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "spawnrandom",  HandleBotSpawnRandomCommand,  rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "spawnleveled", HandleBotSpawnLeveledCommand, rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "spawnfleet",   HandleBotSpawnFleetCommand,   rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "spawncustom",  HandleBotSpawnCustomCommand,  rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "acceptinvite",      HandleBotAcceptInviteCommand,      rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "acceptguildinvite", HandleBotAcceptGuildInviteCommand, rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "invite",            HandleBotInviteCommand,            rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "guildinvite",       HandleBotGuildInviteCommand,       rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "guildcreate",       HandleBotGuildCreateCommand,       rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "guildgather",       HandleBotGuildGatherCommand,       rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "guilddeposit",      HandleBotGuildDepositCommand,      rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "guildwithdraw",     HandleBotGuildWithdrawCommand,     rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "guilddepositgold",  HandleBotGuildDepositGoldCommand,  rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "guildwithdrawgold", HandleBotGuildWithdrawGoldCommand, rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "despawn",      HandleBotDespawnCommand,      rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "despawnall",   HandleBotDespawnAllCommand,   rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "loginall",     HandleBotLoginAllCommand,     rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "spawncancel",  HandleBotSpawnCancelCommand,  rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "purgeall",     HandleBotPurgeAllCommand,     rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "purgecustomraces", HandleBotPurgeCustomRacesCommand, rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "listauras",    HandleBotListAurasCommand,    rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "runchat",      HandleBotRunChatCommand,      rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "hasspells",    HandleBotHasSpellsCommand,    rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "attack",       HandleBotAttackCommand,       rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "setrole",      HandleBotSetRoleCommand,      rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "checkrole",    HandleBotCheckRoleCommand,    rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "combatstats",  HandleBotCombatStatsCommand,  rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "dungeonstate", HandleBotDungeonStateCommand, rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "bgstat", HandleBotBGStateCommand, rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "bgpair", HandleBotBGPairCommand, rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "bgdoors", HandleBotBGDoorsCommand, rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "bgpath", HandleBotBGPathCommand, rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "profile",      HandleBotProfileCommand,      rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "abilities",    HandleBotAbilitiesCommand,    rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "resources",    HandleBotResourcesCommand,    rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "strategy",     HandleBotStrategyCommand,     rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "brain",        HandleBotBrainCommand,        rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "perf", HandleBotPerfCommand, rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "worldstats",   HandleBotWorldStatsCommand,   rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "encounter",    HandleBotEncounterCommand,    rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "dialogue",     HandleBotDialogueCommand,     rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "learnspec",    HandleBotLearnSpecCommand,    rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "itemfit",      HandleBotItemFitCommand,      rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "follow",       HandleBotFollowCommand,       rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "stay",         HandleBotStayCommand,         rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "stopattack",   HandleBotStopAttackCommand,   rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "kill",         HandleBotKillCommand,         rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "suspend",      HandleBotSuspendCommand,      rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "resume",       HandleBotResumeCommand,       rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "joinbg",       HandleBotJoinBGCommand,       rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "joinlfg",      HandleBotJoinLfgCommand,      rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "manaspells",   HandleBotManaSpellsCommand,   rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "roster",       HandleBotRosterCommand,       rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "quickfill",    HandleBotQuickFillCommand,    rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "invitebot",    HandleBotInviteRoleCommand,   rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "botlist",      HandleBotListCommand,         rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "craftorder",   HandleBotCraftOrderCommand,   rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "recipecoverage", HandleBotRecipeCoverageCommand, rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "guildroster",  HandleBotGuildRosterCommand,  rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "formation",    HandleBotFormationCommand,    rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "geartrainer",  HandleBotGearTrainerCommand,  rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "professiontrainer", HandleBotProfessionTrainerCommand, rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "economy",      HandleBotEconomyCommand,      rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "movement",     HandleBotMovementCommand,     rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "pathtest",     HandleBotPathTestCommand,     rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "dangertest",   HandleBotDangerTestCommand,   rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "dangernote",   HandleBotDangerNoteCommand,   rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "talenttest",   HandleBotTalentTestCommand,   rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "train", HandleTrainingCommand, rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes },
            { "autodungeon",  HandleBotAutoDungeonCommand,  rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes }
        };

        static ChatCommandTable commandTable =
        {
            { "botcmd", botcmdCommandTable },
            { "fixbotgear", HandleFixBotGear, rbac::RBAC_PERM_COMMAND_DEBUG, Console::Yes }
        };

        return commandTable;
    }

    static bool HandleBotPerfCommand(ChatHandler* handler, Tail args)
    {
        std::string action(args);
        if (action == "reset") CoaBotPerf::Reset();
        else if (action == "dump")
            handler->SendSysMessage(CoaBotPerf::RequestDump() ? "CoaBotPerf dump queued" : "CoaBotPerf disabled or dump pending");
        else if (!action.empty() && action != "status") return false;
        handler->SendSysMessage(CoaBotPerf::Status());
        return true;
    }

    static bool HandleTrainingCommand(ChatHandler* handler, Tail args)
    {
        CoaTraining::Command(handler, std::string(args));
        return true;
    }

    static bool HandleFixBotGear(ChatHandler* handler, Tail args)
    {
        BotGear::Command(handler, std::string(args));
        return true;
    }

    // What bots would sell and why (plan only): see BotEconomy.h.
    static bool HandleBotEconomyCommand(ChatHandler* handler, Tail args)
    {
        BotEconomy::HandleCommand(handler, std::string(args));
        return true;
    }

    static bool HandleBotSpawnCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid)
    {
        sBotMgr->SpawnBot(charLowGuid, handler);
        return true;
    }

    // Creates brand new bot characters on the fly (see BotSpawnRandom.cpp), instead of only
    // being able to spawn existing hand-made test characters. Omit count to use the
    // configured CoaBots.RandomSpawn.DefaultCount; always clamped to
    // CoaBots.RandomSpawn.MaxCount regardless of what's asked for.
    static bool HandleBotSpawnRandomCommand(ChatHandler* handler, Optional<uint32> count)
    {
        if (!sBotMgr->BotsEnabled())
        {
            if (handler)
                handler->SendSysMessage("BotMgr: companions are switched off (CoaBots.Enable = 0).");
            return true;
        }
        BotSpawn::SpawnRandomBots(count.value_or(0), handler);
        return true;
    }

    // Population batch: random levels (mostly 1-10), professions, bags, food/water, and
    // level-bracketed gear -- see BotSpawnRandom.h/.cpp's SpawnLeveledBots.
    static bool HandleBotSpawnLeveledCommand(ChatHandler* handler, uint32 count)
    {
        if (!sBotMgr->BotsEnabled())
        {
            if (handler)
                handler->SendSysMessage("BotMgr: companions are switched off (CoaBots.Enable = 0).");
            return true;
        }
        BotSpawn::SpawnLeveledBots(count, handler);
        return true;
    }

    // Debugging population: one bot per custom class (21 total), same race and level, logged in
    // synchronously -- see BotSpawnRandom.h/.cpp's SpawnClassFleet. `.botcmd spawnfleet 1 1` for
    // 21 Human level-1 bots.
    static bool HandleBotSpawnFleetCommand(ChatHandler* handler, uint8 race, uint8 level)
    {
        if (!sBotMgr->BotsEnabled())
        {
            if (handler)
                handler->SendSysMessage("BotMgr: companions are switched off (CoaBots.Enable = 0).");
            return true;
        }
        BotSpawn::SpawnClassFleet(race, level, handler);
        return true;
    }

    static bool HandleBotSpawnCustomCommand(ChatHandler* handler, uint32 count, uint8 level, Optional<uint8> classId, Optional<uint32> specId, Optional<std::string> archetypeId)
    {
        if (!sBotMgr->BotsEnabled())
        {
            if (handler)
                handler->SendSysMessage("BotMgr: companions are switched off (CoaBots.Enable = 0).");
            return true;
        }
        BotSpawn::SpawnCustomBots(count, level, classId.value_or(0), specId.value_or(0), archetypeId.value_or(""), handler);
        return true;
    }

    // Debug/testing entry point: makes an online bot solo-join a real Battleground queue
    // (see BotBattlegroundFill.h) -- there's no other way to exercise that path or the
    // BotBattlegroundFill auto-fill hook it triggers without a real client driving a
    // battlemaster NPC's gossip menu.
    static bool HandleBotJoinBGCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid, uint32 bgTypeId)
    {
        if (!sBotMgr->BotsEnabled())
        {
            if (handler)
                handler->SendSysMessage("BotMgr: companions are switched off (CoaBots.Enable = 0).");
            return true;
        }
        Player* bot = sBotMgr->FindBotPlayer(charLowGuid);
        if (!bot)
        {
            if (handler)
                handler->PSendSysMessage("BotMgr: no online bot with guid {}.", charLowGuid);
            return true;
        }
        BotBGFill::JoinBotToBattlegroundQueue(bot, bgTypeId, handler);
        return true;
    }

    // The dungeon roster the bot's group works through on its map: bosses and objectives in clear order, what is done, the events of the map.
    static bool HandleBotRosterCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid)
    {
        Player* bot = sBotMgr->FindBotPlayer(charLowGuid);
        if (!bot || !bot->GetMap())
        {
            handler->PSendSysMessage("BotMgr: no online bot with guid {}.", charLowGuid);
            return true;
        }
        Map* map = bot->GetMap();
        handler->PSendSysMessage("ROSTER map {} difficulty {}: {}", map->GetId(), uint32(map->GetDifficulty()), DungeonRoster::Describe(map, bot));
        std::string events;
        for (DungeonEvent const& ev : DungeonEventRegistry::AllEvents())
            if (ev.mapId == map->GetId())
                events += Acore::StringFormat("[{} #{} {} steps{}] ", ev.name, ev.id, ev.steps.size(), ev.activation == EventActivation::Conditional ? " cond" : "");
        handler->PSendSysMessage("EVENTS: {}", events.empty() ? "none" : events);
        // What the map's script and the surroundings look like right now: the first thing to read when a group stands still.
        if (InstanceMap* instanceMap = map->ToInstanceMap())
            if (InstanceScript* inst = instanceMap->GetInstanceScript())
            {
                std::string states, data;
                for (uint32 i = 0; i < 12; ++i)
                    states += Acore::StringFormat("{}:{} ", i, uint32(inst->GetBossState(i)));
                for (uint32 i = 0; i < 64; ++i)
                    if (uint32 v = inst->GetData(i))
                        data += Acore::StringFormat("{}={} ", i, v);
                handler->PSendSysMessage("STATE bosses {}| data {}", states, data.empty() ? "none" : data);
            }
        std::list<Unit*> units;
        {
            Acore::AnyUnitInObjectRangeCheck check(bot, 70.0f);
            Acore::UnitListSearcher<Acore::AnyUnitInObjectRangeCheck> searcher(bot, units, check);
            Cell::VisitObjects(bot, searcher, 70.0f);
        }
        std::list<Creature*> around;
        for (Unit* u : units)
            if (Creature* creature = u->ToCreature())
                around.push_back(creature);
        around.sort([&](Creature* a, Creature* b) { return bot->GetExactDist(a) < bot->GetExactDist(b); });
        std::string census;
        uint32 shown = 0;
        for (Creature* c : around)
        {
            if (!c || shown >= 22)
                break;
            census += Acore::StringFormat("[{} {} {:.0f}yd{}{} f{:x} h{}] ", c->GetEntry(), c->GetName(), bot->GetExactDist(c), c->IsAlive() ? "" : " dead",
                c->IsInCombat() ? " cmb" : "", c->GetUInt32Value(UNIT_FIELD_FLAGS), c->IsHostileTo(bot) ? 1 : 0);
            ++shown;
        }
        handler->PSendSysMessage("NEAR {}", census.empty() ? "none" : census);
        return true;
    }

    // Lists the spells of an online bot that the combat layer treats as mana restoration.
    static bool HandleBotManaSpellsCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid)
    {
        Player* bot = sBotMgr->FindBotPlayer(charLowGuid);
        if (!bot)
        {
            handler->PSendSysMessage("BotMgr: no online bot with guid {}.", charLowGuid);
            return true;
        }
        std::string line;
        for (uint32 id : BotAI::CombatUtility::ListManaRestoreSpells(bot))
        {
            SpellInfo const* info = sSpellMgr->GetSpellInfo(id);
            line += Acore::StringFormat(" {}({})", id, info ? info->SpellName[0] : "?");
        }
        handler->PSendSysMessage("MANASPELLS class {} power {}: {}", uint32(bot->getClass()), uint32(bot->getPowerType()), line.empty() ? " none" : line);
        return true;
    }

    // Debug/testing entry point: makes an online bot solo-join the real Dungeon Finder queue
    // (LFGMgr::JoinLfg -- the exact same call HandleLfgJoinOpcode itself makes for a real
    // client), which naturally triggers BotLfgFill's auto-fill hook (PLAYERHOOK_CAN_JOIN_LFG
    // fires from inside JoinLfg itself) the same way a real player's own queue click would.
    // roleBit: 2=Tank, 4=Healer, 8=Damage (lfg::PLAYER_ROLE_*).
    static bool HandleBotJoinLfgCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid,
        uint32 dungeonId, uint8 roleBit)
    {
        if (!sBotMgr->BotsEnabled())
        {
            if (handler)
                handler->SendSysMessage("BotMgr: companions are switched off (CoaBots.Enable = 0).");
            return true;
        }
        Player* bot = sBotMgr->FindBotPlayer(charLowGuid);
        if (!bot)
        {
            if (handler)
                handler->PSendSysMessage("BotMgr: no online bot with guid {}.", charLowGuid);
            return true;
        }
        lfg::LfgDungeonSet dungeons;
        dungeons.insert(dungeonId);
        lfg::LfgLockMap const locks = sLFGMgr->GetLockedDungeons(bot->GetGUID());
        auto lockItr = std::find_if(locks.begin(), locks.end(), [dungeonId](auto const& entry)
        {
            return (entry.first & 0x00FFFFFF) == dungeonId;
        });
        uint32 previousState = sLFGMgr->GetState(bot->GetGUID());
        if (handler)
            handler->PSendSysMessage("BotMgr: Dungeon Finder guid {}: permission={}, sessionExpansion={}, maxExpansion={}.",
                charLowGuid, bot->GetSession()->HasPermission(rbac::RBAC_PERM_JOIN_DUNGEON_FINDER),
                uint32(bot->GetSession()->Expansion()), sWorld->getIntConfig(CONFIG_LFG_MAX_EXPANSION));
        sLFGMgr->JoinLfg(bot, roleBit, dungeons, "");
        if (handler)
            handler->PSendSysMessage("BotMgr: lfg state before {} after {}; lock status of dungeon {}: {}; deserter aura {}; in group {}; options {}.",
                previousState, uint32(sLFGMgr->GetState(bot->GetGUID())), dungeonId,
                lockItr == locks.end() ? -1 : int32(lockItr->second),
                bot->HasAura(lfg::LFG_SPELL_DUNGEON_DESERTER), bot->GetGroup() != nullptr, uint32(sLFGMgr->GetOptions()));
        BotLfgFill::WatchForProposal(bot);
        if (handler)
            handler->PSendSysMessage("BotMgr: bot '{}' asked to join LFG for dungeon {} as role {}.",
                bot->GetName(), dungeonId, roleBit);
        return true;
    }

    static bool HandleBotAcceptInviteCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid)
    {
        if (!sBotMgr->BotsEnabled())
        {
            if (handler)
                handler->SendSysMessage("BotMgr: companions are switched off (CoaBots.Enable = 0).");
            return true;
        }
        sBotMgr->AcceptInvite(charLowGuid, handler);
        return true;
    }

    // Debug/testing entry point for BotMgr::QuickFillGroup -- charLowGuid here is the
    // *commanding* player (real character or bot, resolved the same way ListAuras/HasSpells
    // resolve "any online player by low guid"), not a bot to act on.
    static bool HandleBotQuickFillCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid)
    {
        if (!sBotMgr->BotsEnabled())
        {
            if (handler)
                handler->SendSysMessage("BotMgr: companions are switched off (CoaBots.Enable = 0).");
            return true;
        }
        Player* commander = ObjectAccessor::FindPlayer(ObjectGuid::Create<HighGuid::Player>(charLowGuid));
        if (!commander)
        {
            if (handler)
                handler->PSendSysMessage("BotMgr: no online player with guid {} found.", charLowGuid);
            return true;
        }
        sBotMgr->QuickFillGroup(commander, handler);
        return true;
    }

    // `.botcmd botlist <player guid> [page] [role]`: what the addon's Browse tab would receive.
    static bool HandleBotListCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid, Optional<uint32> page, Optional<std::string> role)
    {
        if (!sBotMgr->BotsEnabled())
        {
            if (handler)
                handler->SendSysMessage("BotMgr: companions are switched off (CoaBots.Enable = 0).");
            return true;
        }
        Player* commander = ObjectAccessor::FindPlayer(ObjectGuid::Create<HighGuid::Player>(charLowGuid));
        if (!commander)
        {
            handler->PSendSysMessage("BotMgr: no online player with guid {} found.", charLowGuid);
            return true;
        }
        BotMgr::BotListQuery query;
        query.page = page.value_or(0);
        if (role && *role == "tank")
            query.role = int32(BotRole::Tank);
        else if (role && *role == "healer")
            query.role = int32(BotRole::Healer);
        else if (role && *role == "dps")
            query.role = int32(BotRole::Dps);
        for (std::string const& line : sBotMgr->GetBotList(commander, query))
            handler->SendSysMessage(line);
        return true;
    }

    // `.botcmd invitebot <player guid> <tank|healer|dps>`: what the addon's "Invite" button does for that player.
    static bool HandleBotInviteRoleCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid, std::string role)
    {
        if (!sBotMgr->BotsEnabled())
        {
            if (handler)
                handler->SendSysMessage("BotMgr: companions are switched off (CoaBots.Enable = 0).");
            return true;
        }
        Player* commander = ObjectAccessor::FindPlayer(ObjectGuid::Create<HighGuid::Player>(charLowGuid));
        if (!commander)
        {
            handler->PSendSysMessage("BotMgr: no online player with guid {} found.", charLowGuid);
            return true;
        }
        BotRole parsed = BotRole::Dps;
        if (role == "tank")
            parsed = BotRole::Tank;
        else if (role == "healer")
            parsed = BotRole::Healer;
        else if (role != "dps")
        {
            handler->SendSysMessage("Usage: .botcmd invitebot <player guid> <tank|healer|dps>");
            return true;
        }
        sBotMgr->InviteBotForRole(commander, parsed, handler);
        return true;
    }

    // One-off bootstrap: tops up empty gear slots on one online bot (charLowGuid given) or
    // every currently online bot (omitted) with a modest ilvl-200 baseline -- see
    // BotMgr::GearUpBot for why (freshly spawnrandom'd bots start with almost no gear and
    // fail dungeon average-item-level gates like Halls of Stone heroic's 180).
    static bool HandleBotGearTrainerCommand(ChatHandler* handler, Optional<ObjectGuid::LowType> charLowGuid)
    {
        if (charLowGuid)
        {
            Player* bot = sBotMgr->FindBotPlayer(*charLowGuid);
            if (!bot)
            {
                if (handler)
                    handler->PSendSysMessage("BotMgr: no online bot with guid {}.", *charLowGuid);
                return true;
            }
            if (bot->IsInCombat() || bot->GetTradeData() || bot->IsBeingTeleported())
            {
                handler->SendSysMessage("Bot gear: this bot is busy; try again when idle.");
                return true;
            }
            sBotMgr->GearUpBot(bot, handler);
            return true;
        }

        BotGear::Command(handler, "");
        return true;
    }

    // Same one-off-bootstrap shape as geartrainer, but for professions -- backfills this
    // project's original hand-made test characters (and anything else that predates
    // ApplyFreshBotSetup), which have zero profession skills since they never went through it.
    static bool HandleBotProfessionTrainerCommand(ChatHandler* handler, Optional<ObjectGuid::LowType> charLowGuid)
    {
        if (charLowGuid)
        {
            Player* bot = sBotMgr->FindBotPlayer(*charLowGuid);
            if (!bot)
            {
                if (handler)
                    handler->PSendSysMessage("BotMgr: no online bot with guid {}.", *charLowGuid);
                return true;
            }
            BotSpawn::GrantAllProfessions(bot, bot->GetLevel());
            if (handler)
                handler->PSendSysMessage("BotMgr: granted all professions to '{}'.", bot->GetName());
            return true;
        }

        std::vector<Player*> bots = sBotMgr->GetOnlineBots();
        for (Player* bot : bots)
            BotSpawn::GrantAllProfessions(bot, bot->GetLevel());
        if (handler)
            handler->PSendSysMessage("BotMgr: profession-trainer pass done for {} online bot(s).", uint32(bots.size()));
        return true;
    }

    // Debug/testing entry point for BotMgr::CraftOrder -- charLowGuid is the requester (any
    // online player, bot or real), same resolution style as quickfill above.
    static bool HandleBotCraftOrderCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid,
        uint32 itemEntry, Optional<uint32> count)
    {
        sBotMgr->CraftOrder(charLowGuid, itemEntry, count.value_or(1), handler);
        return true;
    }

    // Debug/testing entry point for BotMgr::DumpRecipeCoverage -- see its own header comment
    // for why this exists (the realm's spell_dbc SQL export can't be trusted to answer "does any
    // bot actually know a real crafting recipe").
    static bool HandleBotRecipeCoverageCommand(ChatHandler* handler)
    {
        sBotMgr->DumpRecipeCoverage(handler);
        return true;
    }

    // Debug/testing entry point for BotMgr::GetGuildRosterInfo -- prints what the addon's
    // GUILDROSTER query would receive, without needing a real client round-trip.
    static bool HandleBotGuildRosterCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid)
    {
        Player* commander = ObjectAccessor::FindPlayer(ObjectGuid::Create<HighGuid::Player>(charLowGuid));
        if (!commander)
        {
            if (handler)
                handler->PSendSysMessage("BotMgr: no online player with guid {} found.", charLowGuid);
            return true;
        }
        std::vector<std::string> lines = sBotMgr->GetGuildRosterInfo(commander);
        if (handler)
        {
            if (lines.empty())
                handler->PSendSysMessage("BotMgr: no online guild-mate bots found for '{}'.", commander->GetName());
            for (std::string const& line : lines)
                handler->PSendSysMessage("BotMgr: {}", line);
        }
        return true;
    }

    static bool HandleBotAcceptGuildInviteCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid)
    {
        sBotMgr->AcceptGuildInvite(charLowGuid, handler);
        return true;
    }

    static bool HandleBotInviteCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid, Tail targetName)
    {
        sBotMgr->Invite(charLowGuid, std::string(targetName), handler);
        return true;
    }

    static bool HandleBotGuildInviteCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid, std::string targetName)
    {
        sBotMgr->GuildInvite(charLowGuid, targetName, handler);
        return true;
    }

    static bool HandleBotGuildCreateCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid, std::string guildName)
    {
        sBotMgr->GuildCreate(charLowGuid, guildName, handler);
        return true;
    }

    static bool HandleBotGuildGatherCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid, uint32 itemEntry, Optional<uint32> count)
    {
        sBotMgr->GuildGather(charLowGuid, itemEntry, count.value_or(1), handler);
        return true;
    }

    static bool HandleBotGuildDepositCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid, uint32 itemEntry, Optional<uint32> count)
    {
        sBotMgr->GuildDepositItem(charLowGuid, itemEntry, count.value_or(0), handler);
        return true;
    }

    static bool HandleBotGuildWithdrawCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid, uint32 itemEntry, Optional<uint32> count)
    {
        sBotMgr->GuildWithdrawItem(charLowGuid, itemEntry, count.value_or(1), handler);
        return true;
    }

    static bool HandleBotGuildDepositGoldCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid, uint32 copper)
    {
        sBotMgr->GuildDepositMoney(charLowGuid, copper, handler);
        return true;
    }

    static bool HandleBotGuildWithdrawGoldCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid, uint32 copper)
    {
        sBotMgr->GuildWithdrawMoney(charLowGuid, copper, handler);
        return true;
    }

    // Logs every online bot out; nothing is deleted (see BotMgr::DespawnAllBots).
    static bool HandleBotDespawnAllCommand(ChatHandler* handler)
    {
        uint32 n = sBotMgr->DespawnAllBots();
        handler->PSendSysMessage("BotMgr: {} bot(s) logged out; no bot character was deleted.", n);
        return true;
    }

    // Queues all offline bots to log in gradually (see BotMgr::QueueAllBotsForAutoLogin).
    static bool HandleBotLoginAllCommand(ChatHandler* handler, Optional<uint32> count)
    {
        if (!sBotMgr->BotsEnabled())
        {
            if (handler)
                handler->SendSysMessage("BotMgr: companions are switched off (CoaBots.Enable = 0).");
            return true;
        }
        uint32 queued = sBotMgr->QueueAllBotsForAutoLogin(count.value_or(0));
        if (handler)
            handler->PSendSysMessage("BotMgr: queued {} offline bot(s) for login.", queued);
        return true;
    }

    // Stops queued spawns; bots that already exist are left alone (see BotSpawn::CancelPendingSpawns).
    static bool HandleBotSpawnCancelCommand(ChatHandler* handler)
    {
        uint32 n = BotSpawn::CancelPendingSpawns();
        handler->PSendSysMessage("BotMgr: cancelled {} queued bot spawn(s).", n);
        return true;
    }

    static bool HandleBotDespawnCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid)
    {
        sBotMgr->DespawnBot(charLowGuid, handler);
        return true;
    }

    // Despawns every online bot and permanently deletes every bot character (see
    // BotMgr::PurgeAllBots) -- for clearing out an old population (e.g. one spawned before the
    // spawnrandom gear-up fix) before respawning a fresh one. Does not create replacement bots
    // itself; follow up with spawnrandom/spawnleveled.
    static bool HandleBotPurgeAllCommand(ChatHandler* handler)
    {
        sBotMgr->PurgeAllBots(handler);
        return true;
    }

    static bool HandleBotPurgeCustomRacesCommand(ChatHandler* handler)
    {
        sBotMgr->PurgeCustomRaceBots(handler);
        return true;
    }

    static bool HandleBotListAurasCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid)
    {
        sBotMgr->ListAuras(charLowGuid, handler);
        return true;
    }

    static bool HandleBotRunChatCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid, Tail command)
    {
        sBotMgr->RunChatCommand(charLowGuid, std::string(command), handler);
        return true;
    }

    static bool HandleBotHasSpellsCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid, Tail spellIdList)
    {
        std::vector<uint32> spellIds;
        std::string text(spellIdList);
        std::istringstream stream(text);
        uint32 spellId;
        while (stream >> spellId)
            spellIds.push_back(spellId);

        sBotMgr->HasSpells(charLowGuid, spellIds, handler);
        return true;
    }

    static bool HandleBotAttackCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid, Optional<float> range)
    {
        sBotMgr->AttackNearestHostile(charLowGuid, range.value_or(0.0f), handler);
        return true;
    }

    static bool HandleBotSetRoleCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid, std::string roleName)
    {
        sBotMgr->SetRole(charLowGuid, roleName, handler);
        return true;
    }

    static bool HandleBotCheckRoleCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid)
    {
        sBotMgr->CheckRole(charLowGuid, handler);
        return true;
    }

    static bool HandleBotCombatStatsCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid,
        Optional<std::string> operation)
    {
        Player* bot = sBotMgr->FindBotPlayer(charLowGuid);
        if (!bot)
            return false;
        BotCombatCounters counters;
        bool watching = false;
        {
            std::lock_guard lock(combatCountersMutex);
            if (operation && *operation == "reset")
            {
                combatCounters[bot->GetGUID()] = {};
                collectingCombatCounters.store(true, std::memory_order_relaxed);
            }
            else if (operation && *operation == "clear")
            {
                combatCounters.erase(bot->GetGUID());
                collectingCombatCounters.store(!combatCounters.empty(), std::memory_order_relaxed);
            }
            else if (operation)
                return false;
            if (auto found = combatCounters.find(bot->GetGUID()); found != combatCounters.end())
            {
                counters = found->second;
                watching = true;
            }
        }
        uint32 equipped = 0;
        uint32 broken = 0;
        for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END; ++slot)
            if (Item* item = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
            {
                ++equipped;
                broken += item->GetUInt32Value(ITEM_FIELD_MAXDURABILITY) > 0
                    && item->GetUInt32Value(ITEM_FIELD_DURABILITY) == 0;
            }
        Unit* lastTarget = !bot->FindMap() || counters.lastTarget.IsEmpty()
            ? nullptr : ObjectAccessor::GetUnit(*bot, counters.lastTarget);
        handler->PSendSysMessage("BOT_COMBAT_STATS guid={} watching={} damage={} hits={} kills={} dungeonDamage={} "
            "dungeonKills={} healing={} map={} instance={} group={} alive={} equipped={} "
            "targetEntry={} targetHealth={} targetMaxHealth={} targetGuid={} deaths={} combat={} health={} "
            "maxHealth={} mana={} maxMana={} x={} y={} z={} broken={} canFly={} flying={} falling={} "
            "rooted={} stunned={} controlled={} owner={} motion={} damageTaken={} coldDamage={} "
            "coldMaxStacks={} coldRemovals={} wipes={} recovering={}",
            charLowGuid, uint32(watching), counters.damage, counters.hits, counters.kills,
            counters.dungeonDamage, counters.dungeonKills,
            counters.healing, bot->GetMapId(), bot->GetInstanceId(),
            bot->GetGroup() ? bot->GetGroup()->GetGUID().GetCounter() : 0,
            uint32(bot->IsAlive()), equipped, lastTarget ? lastTarget->GetEntry() : 0,
            lastTarget ? lastTarget->GetHealth() : 0, lastTarget ? lastTarget->GetMaxHealth() : 0,
            lastTarget ? lastTarget->GetGUID().GetCounter() : 0, counters.deaths, uint32(bot->IsInCombat()),
            bot->GetHealth(), bot->GetMaxHealth(), bot->GetPower(POWER_MANA), bot->GetMaxPower(POWER_MANA),
            bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ(), broken, uint32(bot->CanFly()),
            uint32(bot->IsFlying()), uint32(bot->IsFalling()), uint32(bot->HasUnitState(UNIT_STATE_ROOT)),
            uint32(bot->HasUnitState(UNIT_STATE_STUNNED)), uint32(BotMovement::IsExternallyControlled(bot)),
            uint32(BotMovement::CurrentOwner(bot)), uint32(bot->GetMotionMaster()->GetCurrentMovementGeneratorType()),
            counters.damageTaken, counters.coldDamage, counters.coldMaxStacks, counters.coldRemovals,
            BotAI::GetNexusWipes(bot), uint32(BotAI::IsNexusRecoveryPending(bot)));
        return true;
    }

    static bool HandleBotBGStateCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid)
    {
        handler->PSendSysMessage("{}", BotBattlegroundHumanlike::Snapshot(charLowGuid));
        handler->PSendSysMessage("{}", BotBattlegroundHumanlike::Recent(charLowGuid));
        return true;
    }

    static bool HandleBotBGPairCommand(ChatHandler* handler, uint32 guid, uint32 target)
    {
        handler->PSendSysMessage("{}", BotBattlegroundHumanlike::InspectPair(guid, target));
        return true;
    }

    static bool HandleBotBGDoorsCommand(ChatHandler* handler, uint32 guid)
    {
        handler->PSendSysMessage("{}", BotBattlegroundHumanlike::InspectDoors(guid));
        return true;
    }

    static bool HandleBotBGPathCommand(ChatHandler* handler, uint32 guid,
        float x, float y, float z, float endX, float endY, float endZ)
    {
        auto bot = sBotMgr->FindBotPlayer(guid);
        if (!bot || !bot->FindMap() || !bot->InBattleground())
            return false;
        if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)
            || !std::isfinite(endX) || !std::isfinite(endY) || !std::isfinite(endZ)
            || std::hypot(endX - x, endY - y) > 1000)
            return false;
        bot->UpdateAllowedPositionZ(x, y, z);
        bot->UpdateAllowedPositionZ(endX, endY, endZ);
        PathGenerator path(bot);
        bool calculated = path.CalculatePath(x, y, z, endX, endY, endZ, false);
        auto end = path.GetActualEndPosition();
        bool clear = bot->GetMap()->isInLineOfSight(x, y, z + 1, endX, endY, endZ + 1,
            bot->GetPhaseMask(), LINEOFSIGHT_ALL_CHECKS, VMAP::ModelIgnoreFlags(0));
        handler->PSendSysMessage("BOT_BG_PATH guid={} instance={} status={} fromX={} fromY={} fromZ={} "
            "toX={} toY={} toZ={} calculated={} type={} points={} endX={} endY={} endZ={} clear={}",
            guid, bot->GetInstanceId(), uint32(bot->GetBattleground()->GetStatus()), x, y, z,
            endX, endY, endZ, uint32(calculated), uint32(path.GetPathType()), path.GetPath().size(),
            end.x, end.y, end.z, uint32(clear));
        return true;
    }

    static bool HandleBotDungeonStateCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid)
    {
        Player* bot = sBotMgr->FindBotPlayer(charLowGuid);
        if (!bot || !bot->FindMap())
            return false;
        InstanceMap* map = bot->GetMap()->ToInstanceMap();
        InstanceScript* instance = map ? map->GetInstanceScript() : nullptr;
        std::ostringstream states;
        if (instance)
            for (uint32 index = 0; index < instance->GetEncounterCount(); ++index)
            {
                if (index)
                    states << ',';
                states << uint32(instance->GetBossState(index));
            }
        Group* group = bot->GetGroup();
        handler->PSendSysMessage("BOT_DUNGEON_STATE guid={} map={} instance={} difficulty={} group={} "
            "lfgState={} completedMask={} bossStates={}", charLowGuid, bot->GetMapId(), bot->GetInstanceId(),
            uint32(bot->GetMap()->GetDifficulty()), group ? group->GetGUID().GetCounter() : 0,
            group ? uint32(sLFGMgr->GetState(group->GetGUID())) : 0,
            instance ? instance->GetCompletedEncounterMask() : 0, states.str());
        if (bot->GetMapId() == 576)
            for (uint32 entry : { 26731, 26928, 26929, 26930, 26763, 26794, 26723 })
                if (Creature* creature = bot->FindNearestCreature(entry, 1000.0f, true))
                {
                    Position const& home = creature->GetHomePosition();
                    float projectedZ = home.GetPositionZ();
                    if (!bot->CanFly())
                        bot->UpdateAllowedPositionZ(home.GetPositionX(), home.GetPositionY(), projectedZ);
                    handler->PSendSysMessage("BOT_DUNGEON_ACTOR observer={} entry={} guid={} health={} maxHealth={} "
                        "x={} y={} z={} homeX={} homeY={} homeZ={} attackable={} selectable={} combat={} "
                        "split={} fireDead={} frostDead={} arcaneDead={} projectedZ={} los={}", charLowGuid, entry,
                        creature->GetGUID().GetCounter(), creature->GetHealth(), creature->GetMaxHealth(),
                        creature->GetPositionX(), creature->GetPositionY(), creature->GetPositionZ(),
                        home.GetPositionX(), home.GetPositionY(), home.GetPositionZ(),
                        uint32(bot->IsValidAttackTarget(creature)),
                        uint32(!creature->HasUnitFlag(UNIT_FLAG_NOT_SELECTABLE)), uint32(creature->IsInCombat()),
                        uint32(creature->HasAura(47710)), uint32(creature->HasAura(47711)),
                        uint32(creature->HasAura(47712)), uint32(creature->HasAura(47713)), projectedZ,
                        uint32(bot->IsWithinLOSInMap(creature)));
                }
        return true;
    }

    // What the open-world layer is doing with this bot and why: goal, task, quest, objective,
    // progress, phase, area, crowd, reserved target, movement request, failure memory, route.
    static bool HandleBotBrainCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid)
    {
        Player* bot = sBotMgr->FindBotPlayer(charLowGuid);
        if (!bot)
        {
            if (handler)
                handler->PSendSysMessage("BotMgr: no online bot with guid {}.", charLowGuid);
            return true;
        }
        WorldBrain::Describe(bot, handler);
        return true;
    }

    // Which picks of the bot's talent build the talent budget refuses, and why.
    static bool HandleBotTalentTestCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid)
    {
        Player* bot = sBotMgr->FindBotPlayer(charLowGuid);
        if (!bot)
        {
            if (handler)
                handler->PSendSysMessage("BotMgr: no online bot with guid {}.", charLowGuid);
            return true;
        }
        if (handler)
            handler->PSendSysMessage("{}", BotTalentBuilds::DescribeBuildPicks(bot));
        return true;
    }

    // Navigation-mesh query from the bot's own position to a point: path type, point count, where the path really ends.
    static bool HandleBotPathTestCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid, float x, float y, float z)
    {
        Player* bot = sBotMgr->FindBotPlayer(charLowGuid);
        if (!bot)
        {
            if (handler)
                handler->PSendSysMessage("BotMgr: no online bot with guid {}.", charLowGuid);
            return true;
        }
        for (bool force : { false, true })
        {
            PathGenerator path(bot);
            bool const ok = path.CalculatePath(x, y, z, force);
            auto const& pts = path.GetPath();
            G3D::Vector3 const end = path.GetActualEndPosition();
            if (handler)
                handler->PSendSysMessage("pathtest force={} ok={} type={} points={} length={:.0f} actualEnd=({:.0f}, {:.0f}, {:.0f}) from ({:.0f}, {:.0f}, {:.0f}) to ({:.0f}, {:.0f}, {:.0f})",
                    force, ok, uint32(path.GetPathType()), pts.size(), path.getPathLength(), end.x, end.y, end.z,
                    bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ(), x, y, z);
        }
        return true;
    }

    // The danger map around a bot and the route it would take to a point: `.botcmd dangertest <guid> <x> <y>`.
    static bool HandleBotDangerTestCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid, float x, float y)
    {
        Player* bot = sBotMgr->FindBotPlayer(charLowGuid);
        if (!bot)
        {
            if (handler)
                handler->PSendSysMessage("BotMgr: no online bot with guid {}.", charLowGuid);
            return true;
        }
        uint8 const level = bot->GetLevel();
        uint8 const team = uint8(bot->GetTeamId());
        handler->PSendSysMessage("{}", DangerMap::Summary());
        handler->PSendSysMessage("risk here {:.1f}, at the goal {:.1f} (level {}, team {})", DangerMap::Risk(bot->GetMapId(), bot->GetPositionX(), bot->GetPositionY(), level, team),
            DangerMap::Risk(bot->GetMapId(), x, y, level, team), uint32(level), uint32(team));
        std::vector<DangerMap::Waypoint> route = DangerMap::Plan(bot->GetMapId(), bot->GetPositionX(), bot->GetPositionY(), x, y, level, team);
        std::string line;
        for (int i = 0; i <= 10; ++i)
        {
            float t = float(i) / 10.0f;
            line += Acore::StringFormat(" {:.0f}", DangerMap::Risk(bot->GetMapId(), bot->GetPositionX() + (x - bot->GetPositionX()) * t, bot->GetPositionY() + (y - bot->GetPositionY()) * t, level, team));
        }
        handler->PSendSysMessage("risk along the straight line, every tenth:{}", line);
        handler->PSendSysMessage("route: {} waypoint(s)", route.size());
        for (DangerMap::Waypoint const& w : route)
            handler->PSendSysMessage("  ({:.0f}, {:.0f}) risk {:.1f}", w.x, w.y, DangerMap::Risk(bot->GetMapId(), w.x, w.y, level, team));
        return true;
    }

    // Marks a spot as one where bots died (test aid): `.botcmd dangernote <map> <x> <y> <times>`.
    static bool HandleBotDangerNoteCommand(ChatHandler* handler, uint32 mapId, float x, float y, uint32 times)
    {
        for (uint32 i = 0; i < std::min<uint32>(times, 10); ++i)
            DangerMap::NoteDeath(mapId, x, y);
        handler->PSendSysMessage("noted {} death(s) at map {} ({:.0f}, {:.0f})", std::min<uint32>(times, 10), mapId, x, y);
        return true;
    }

    static bool HandleBotMovementCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid)
    {
        Player* bot = sBotMgr->FindBotPlayer(charLowGuid);
        if (!bot)
        {
            if (handler)
                handler->PSendSysMessage("BotMgr: no online bot with guid {}.", charLowGuid);
            return true;
        }
        if (handler)
        {
            handler->PSendSysMessage("{}", BotMovement::Describe(bot));
            handler->PSendSysMessage("{}", BotMovement::DescribeHistory(bot));
        }
        return true;
    }

    // Population-wide counters of the open-world layer (quests, tasks, movement, reservations).
    static bool HandleBotWorldStatsCommand(ChatHandler* handler)
    {
        WorldBrain::DescribeGlobal(handler);
        return true;
    }

    static bool HandleBotProfileCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid)
    {
        Player* bot = sBotMgr->FindBotPlayer(charLowGuid);
        if (!bot)
        {
            if (handler)
                handler->PSendSysMessage("BotMgr: no online bot with guid {}.", charLowGuid);
            return true;
        }
        BotAI::ReportProfile(bot, handler);
        return true;
    }

    // Why a bot may not use its abilities: ruleset, profile, per-ability resolution, form gating, real spellbook.
    static bool HandleBotAbilitiesCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid)
    {
        Player* bot = sBotMgr->FindBotPlayer(charLowGuid);
        if (!bot)
        {
            if (handler)
                handler->PSendSysMessage("BotMgr: no online bot with guid {}.", charLowGuid);
            return true;
        }
        BotAI::ReportAbilities(bot, handler);
        return true;
    }

    static bool HandleBotResourcesCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid, Optional<uint32> spellId)
    {
        Player* bot = sBotMgr->FindBotPlayer(charLowGuid);
        if (!bot)
        {
            if (handler)
                handler->PSendSysMessage("BotMgr: no online bot with guid {}.", charLowGuid);
            return true;
        }
        if (spellId)
            BotAI::ReportSpellResources(bot, *spellId, handler);
        else
            BotAI::ReportResources(bot, handler);
        return true;
    }

    static bool HandleBotStrategyCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid)
    {
        Player* bot = sBotMgr->FindBotPlayer(charLowGuid);
        if (!bot)
        {
            if (handler)
                handler->PSendSysMessage("BotMgr: no online bot with guid {}.", charLowGuid);
            return true;
        }
        BotAI::ReportStrategy(bot, handler);
        return true;
    }

    // Read-only: score items for a bot, split into the kit-weapon part and the total.
    static bool HandleBotItemFitCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid, Tail itemList)
    {
        Player* bot = sBotMgr->FindBotPlayer(charLowGuid);
        if (!bot)
        {
            handler->PSendSysMessage("itemfit: bot {} is not online.", charLowGuid);
            return true;
        }
        std::istringstream stream{std::string(itemList)};
        uint32 entry;
        BotRole const role = BotAI::GetRole(bot->GetGUID());
        while (stream >> entry)
        {
            ItemTemplate const* proto = sObjectMgr->GetItemTemplate(entry);
            if (!proto)
            {
                handler->PSendSysMessage("itemfit: item {} unknown.", entry);
                continue;
            }
            handler->PSendSysMessage("itemfit: item={} class={} sub={} inv={} kitFit={:.0f} total={:.0f}", entry, proto->Class,
                proto->SubClass, proto->InventoryType, BotAI::WeaponKitFit(bot, proto), BotAI::ScoreItemForBot(bot, proto, role));
        }
        return true;
    }

    static bool HandleBotLearnSpecCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid, uint32 specId)
    {
        sBotMgr->LearnSpecialization(charLowGuid, specId, handler);
        return true;
    }

    // Debug/testing entry points for the manual movement commands the bot-control addon
    // drives via docs/addon-protocol.md's FOLLOW/STAY/STOPATTACK verbs -- no console/RA
    // equivalent existed to exercise BotAI::SetManualCommand/StopAttack without a real client
    // addon, same reasoning as .botcmd setrole/checkrole for the role system.
    static bool HandleBotFollowCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid)
    {
        BotAI::SetManualCommand(ObjectGuid::Create<HighGuid::Player>(charLowGuid), BotManualCommand::Follow);
        if (handler)
            handler->PSendSysMessage("BotMgr: guid {} set to manual command Follow.", charLowGuid);
        return true;
    }

    static bool HandleBotStayCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid)
    {
        BotAI::SetManualCommand(ObjectGuid::Create<HighGuid::Player>(charLowGuid), BotManualCommand::Stay);
        if (handler)
            handler->PSendSysMessage("BotMgr: guid {} set to manual command Stay.", charLowGuid);
        return true;
    }

    static bool HandleBotStopAttackCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid)
    {
        BotAI::StopAttack(ObjectGuid::Create<HighGuid::Player>(charLowGuid));
        if (handler)
            handler->PSendSysMessage("BotMgr: guid {} attack stopped, manual command reset.", charLowGuid);
        return true;
    }

    static bool HandleBotKillCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid)
    {
        sBotMgr->Kill(charLowGuid, handler);
        return true;
    }

    static bool HandleBotFormationCommand(ChatHandler* handler, std::string const& formationName)
    {
        Player* player = handler->GetPlayer();
        if (!player)
        {
            handler->SendSysMessage("This command can only be used in-game.");
            return true;
        }

        Group* group = player->GetGroup();
        if (!group)
        {
            handler->SendSysMessage("You are not in a group.");
            return true;
        }

        if (group->GetLeaderGUID() != player->GetGUID())
        {
            handler->SendSysMessage("Only the group leader can set formation.");
            return true;
        }

        BotGroupFormation formation = ParseFormation(formationName);
        sBotMgr->SetGroupFormation(player->GetGUID(), formation);
        handler->PSendSysMessage("Bot formation set to: {}", FormationToString(formation));

        for (GroupReference* itr = group->GetFirstMember(); itr != nullptr; itr = itr->next())
        {
            Player* member = itr->GetSource();
            if (member && member != player && sBotMgr->FindBotPlayer(member->GetGUID().GetCounter()))
            {
                if (member->GetMotionMaster()->GetCurrentMovementGeneratorType() == FOLLOW_MOTION_TYPE)
                {
                    BotMovement::Follow(member, MoveOwner::Travel, player, BotAI::ComputeFollowDistance(member), BotAI::ComputeFollowAngle(member));
                }
            }
        }

        return true;
    }

    static bool HandleBotAutoDungeonCommand(ChatHandler* handler, std::string const& stateStr,
        Optional<ObjectGuid::LowType> botLeaderGuid)
    {
        Player* player = botLeaderGuid ? sBotMgr->FindBotPlayer(*botLeaderGuid) : handler->GetPlayer();
        if (!player)
        {
            handler->SendSysMessage("Supply an online bot group leader GUID when using the console.");
            return true;
        }

        Group* group = player->GetGroup();
        if (!group)
        {
            handler->SendSysMessage("You are not in a group.");
            return true;
        }

        if (group->GetLeaderGUID() != player->GetGUID())
        {
            handler->SendSysMessage("Only the group leader can toggle auto-dungeon mode.");
            return true;
        }

        bool enable = (stateStr == "on" || stateStr == "1" || stateStr == "true" || stateStr == "enable");
        sBotMgr->SetAutoDungeonMode(player->GetGUID(), enable);
        handler->PSendSysMessage("Auto-dungeon mode: {}", enable ? "ENABLED" : "DISABLED");

        if (!enable)
        {
            for (GroupReference* itr = group->GetFirstMember(); itr != nullptr; itr = itr->next())
            {
                Player* member = itr->GetSource();
                if (member && member != player && sBotMgr->FindBotPlayer(member->GetGUID().GetCounter()))
                {
                    BotMovement::Follow(member, MoveOwner::Travel, player, BotAI::ComputeFollowDistance(member), BotAI::ComputeFollowAngle(member));
                }
            }
        }

        return true;
    }

    // Lets any external tool that spawns a character through .botcmd spawnbot (reusing this
    // module's chassis for convenience, not because it wants an autonomous bot) immediately
    // opt that guid out of BotAI's own combat AI, closing the race window between "character
    // finishes logging in" and "the caller gets around to taking manual control of it" --
    // see BotAI::SetSuspended's doc comment for why this matters (AscensionClassTester hit a
    // real crash from exactly this gap).
    static bool HandleBotSuspendCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid)
    {
        BotAI::SetSuspended(ObjectGuid::Create<HighGuid::Player>(charLowGuid), true);
        if (handler)
            handler->PSendSysMessage("BotMgr: guid {} BotAI suspended.", charLowGuid);
        return true;
    }

    static bool HandleBotResumeCommand(ChatHandler* handler, ObjectGuid::LowType charLowGuid)
    {
        BotAI::SetSuspended(ObjectGuid::Create<HighGuid::Player>(charLowGuid), false);
        if (handler)
            handler->PSendSysMessage("BotMgr: guid {} BotAI resumed.", charLowGuid);
        return true;
    }

    static bool HandleBotEncounterCommand(ChatHandler* handler, Tail args)
    {
        std::string text(args);
        std::istringstream iss(text);
        std::string subcmd;
        iss >> subcmd;

        if (subcmd.empty() || subcmd == "stats" || subcmd == "status")
        {
            if (handler)
                handler->PSendSysMessage("{}", WorldEncounterDirector::DescribeStats());
            return true;
        }

        if (subcmd == "list")
        {
            if (handler)
                handler->PSendSysMessage("{}", WorldEncounterDirector::DescribeActiveList());
            return true;
        }

        if (subcmd == "debug")
        {
            std::string toggle;
            iss >> toggle;
            bool enable = (toggle == "1" || toggle == "on" || toggle == "true" ||
                          (toggle.empty() && !WorldEncounterDirector::IsDebugLogging()));
            WorldEncounterDirector::SetDebugLogging(enable);
            if (handler)
                handler->PSendSysMessage("DynamicEncounters: debug logging {}.", enable ? "ON" : "OFF");
            return true;
        }

        if (subcmd == "cooldown")
        {
            std::string action;
            std::string playerToken;
            iss >> action >> playerToken;
            ObjectGuid playerGuid;
            if (!playerToken.empty())
            {
                uint32 guidLow = static_cast<uint32>(std::strtoul(playerToken.c_str(), nullptr, 10));
                if (guidLow != 0)
                    playerGuid = ObjectGuid::Create<HighGuid::Player>(guidLow);
                else if (Player* p = ObjectAccessor::FindPlayerByName(playerToken))
                    playerGuid = p->GetGUID();
            }
            WorldEncounterDirector::ResetCooldowns(playerGuid);
            if (handler)
                handler->SendSysMessage("DynamicEncounters: cooldowns reset.");
            return true;
        }

        if (subcmd == "validate")
        {
            uint32 guidLow = 0;
            iss >> guidLow;
            ObjectGuid botGuid;
            if (guidLow != 0)
                botGuid = ObjectGuid::Create<HighGuid::Player>(guidLow);
            else if (handler && handler->getSelectedPlayer())
                botGuid = handler->getSelectedPlayer()->GetGUID();

            if (botGuid.IsEmpty())
            {
                if (handler)
                    handler->SendSysMessage("Usage: .botcmd encounter validate <botGuidLow>");
                return true;
            }
            std::string summary;
            bool ok = WorldEncounterDirector::ValidateEncounterCleanup(botGuid, summary);
            if (handler)
                handler->PSendSysMessage("Bot {} cleanup validation: {} ({})", botGuid.GetCounter(), ok ? "PASS" : "FAIL", summary);
            return true;
        }

        if (subcmd == "reload")
        {
            WorldEncounterDirector::LoadConfig();
            if (handler)
                handler->SendSysMessage("DynamicEncounters: configuration reloaded.");
            return true;
        }

        if (subcmd == "bot")
        {
            uint32 guidLow = 0;
            iss >> guidLow;
            ObjectGuid botGuid;
            if (guidLow != 0)
                botGuid = ObjectGuid::Create<HighGuid::Player>(guidLow);
            else if (handler && handler->getSelectedPlayer())
                botGuid = handler->getSelectedPlayer()->GetGUID();

            if (botGuid.IsEmpty())
            {
                if (handler)
                    handler->SendSysMessage("Usage: .botcmd encounter bot <botGuidLow>");
                return true;
            }
            if (handler)
                handler->PSendSysMessage("Bot {}: {}", botGuid.GetCounter(), WorldEncounterDirector::DescribeBot(botGuid));
            return true;
        }

        if (subcmd == "memory" || subcmd == "bounty" || subcmd == "nemesis")
        {
            uint32 guidLow = 0;
            iss >> guidLow;
            ObjectGuid playerGuid;
            if (guidLow != 0)
                playerGuid = ObjectGuid::Create<HighGuid::Player>(guidLow);
            else if (handler && handler->getSelectedPlayer())
                playerGuid = handler->getSelectedPlayer()->GetGUID();
            else if (handler && handler->GetPlayer())
                playerGuid = handler->GetPlayer()->GetGUID();

            if (playerGuid.IsEmpty())
            {
                if (handler)
                    handler->SendSysMessage("Usage: .botcmd encounter memory [playerGuidLow]");
                return true;
            }
            if (handler)
                handler->PSendSysMessage("{}", WorldEncounterDirector::DescribeBountyAndNemesis(playerGuid));
            return true;
        }

        if (subcmd == "stop")
        {
            std::string targetToken;
            iss >> targetToken;
            if (targetToken == "all" || targetToken.empty())
            {
                uint32 stopped = WorldEncounterDirector::StopAllEncounters();
                if (handler)
                    handler->PSendSysMessage("DynamicEncounters: stopped {} active encounter(s).", stopped);
                return true;
            }

            uint64 id = std::strtoull(targetToken.c_str(), nullptr, 10);
            std::string msg;
            WorldEncounterDirector::StopEncounter(id, msg);
            if (handler)
                handler->PSendSysMessage("{}", msg);
            return true;
        }

        if (subcmd == "start")
        {
            std::string typeToken;
            std::string playerToken;
            iss >> typeToken >> playerToken;
            EncounterType type = ParseEncounterType(typeToken);
            if (type == EncounterType::None)
            {
                if (handler)
                    handler->SendSysMessage("Usage: .botcmd encounter start <assassin|watcher|skirmish|ambush|bounty|nemesis|duel|caravan|deserter|hunter_prey|rival_party|rare_hunter|mystery> [playerNameOrGuid]");
                return true;
            }

            Player* targetPlayer = nullptr;
            if (!playerToken.empty())
            {
                uint32 guidLow = static_cast<uint32>(std::strtoul(playerToken.c_str(), nullptr, 10));
                if (guidLow != 0)
                    targetPlayer = ObjectAccessor::FindConnectedPlayer(ObjectGuid::Create<HighGuid::Player>(guidLow));
                if (!targetPlayer)
                    targetPlayer = ObjectAccessor::FindPlayerByName(playerToken);
            }
            else if (handler)
            {
                targetPlayer = handler->getSelectedPlayer();
                if (!targetPlayer)
                    targetPlayer = handler->GetPlayer();
            }

            if (!targetPlayer)
            {
                if (handler)
                    handler->SendSysMessage("DynamicEncounters: target/anchor player not found online.");
                return true;
            }

            std::string msg;
            WorldEncounterDirector::ForceStartEncounter(type, targetPlayer, msg);
            if (handler)
                handler->PSendSysMessage("{}", msg);
            return true;
        }

        if (handler)
            handler->SendSysMessage("Usage: .botcmd encounter <status|list|bot|validate|memory|start|stop|debug|cooldown|reload>");
        return true;
    }

    static bool HandleBotDialogueCommand(ChatHandler* handler, Tail args)
    {
        std::string text(args);
        std::istringstream iss(text);
        std::string subcmd;
        iss >> subcmd;

        if (subcmd.empty() || subcmd == "help" || subcmd == "status")
        {
            if (handler)
            {
                handler->PSendSysMessage("BotDialogue: pools active beats={}, debug={}",
                    sBotDialogueMgr.GetPool().BeatCount(),
                    sBotDialogueMgr.IsDebugLogging() ? "ON" : "OFF");
                handler->SendSysMessage("Usage: .botcmd dialogue <reload|debug on/off|say <beat>|status>");
            }
            return true;
        }

        if (subcmd == "reload")
        {
            sBotDialogueMgr.LoadAllData();
            if (handler)
                handler->PSendSysMessage("BotDialogue: reloaded data pools. Total active beats: {}",
                    sBotDialogueMgr.GetPool().BeatCount());
            return true;
        }

        if (subcmd == "debug")
        {
            std::string toggle;
            iss >> toggle;
            bool enable = (toggle == "1" || toggle == "on" || toggle == "true");
            sBotDialogueMgr.SetDebugLogging(enable);
            if (handler)
                handler->PSendSysMessage("BotDialogue: debug logging {}", enable ? "ENABLED" : "DISABLED");
            return true;
        }

        if (subcmd == "say")
        {
            std::string beatStr;
            iss >> beatStr;
            DialogueBeat beat = DialogueUtils::StringToBeat(beatStr);
            if (beat == DialogueBeat::None)
            {
                if (handler)
                    handler->PSendSysMessage("BotDialogue: unknown beat '{}'", beatStr);
                return true;
            }

            Player* speaker = nullptr;
            if (handler)
                speaker = handler->getSelectedPlayer();
            if (!speaker && handler)
                speaker = handler->GetPlayer();

            if (!speaker)
            {
                if (handler)
                    handler->SendSysMessage("BotDialogue: select a bot or player first.");
                return true;
            }

            DialogueContext ctx;
            ctx.speaker = speaker;
            ctx.channel = DialogueChannel::Say;
            ctx.priority = DialoguePriority::High;

            bool ok = sBotDialogueMgr.Emit(beat, ctx, GameTime::GetGameTimeMS().count());
            if (handler)
                handler->PSendSysMessage("BotDialogue: emit beat '{}' -> {}", beatStr, ok ? "SUCCESS" : "SUPPRESSED");
            return true;
        }

        if (handler)
            handler->SendSysMessage("Usage: .botcmd dialogue <reload|debug on/off|say <beat>|status>");
        return true;
    }
};

void AddSC_botcmd_commandscript()
{
    new botcmd_commandscript();
    new coa_bot_combat_observer();
    new coa_bot_battleground_observer();
    new coa_bot_graveyard_observer();
}
