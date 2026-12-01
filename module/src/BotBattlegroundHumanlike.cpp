#include "BotBattlegroundHumanlike.h"
#include "BattlegroundPolicy.h"
#include "BotAI.h"
#include "BotMovement.h"
#include "BattlegroundAB.h"
#include "BattlegroundEY.h"
#include "BattlegroundWS.h"
#include "Config.h"
#include "Creature.h"
#include "GameObject.h"
#include "GameObjectModel.h"
#include "Log.h"
#include "ObjectAccessor.h"
#include "Opcodes.h"
#include "Map.h"
#include "Player.h"
#include "Pet.h"
#include "PathGenerator.h"
#include "PlayerNavigationRecovery.h"
#include "Group.h"
#include "Spell.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "StringFormat.h"
#include "Timer.h"
#include "WorldPacket.h"
#include "WorldSession.h"
#include <map>
#include <list>
#include <mutex>
#include <tuple>
#include <unordered_map>

namespace
{
using namespace BattlegroundPolicy;
struct Options
{
    bool enabled = sConfigMgr->GetOption<bool>("CoaBots.BattlegroundAI.Humanlike.Enable", true);
    bool log = sConfigMgr->GetOption<bool>("CoaBots.BattlegroundAI.Log", false);
    unsigned seed = sConfigMgr->GetOption<unsigned>("CoaBots.BattlegroundAI.Humanlike.Seed", 0);
};
Options const& Config()
{
    static Options const options;
    return options;
}
Point PointOf(WorldObject const* object)
{
    return {object->GetPositionX(), object->GetPositionY(), object->GetPositionZ()};
}
struct State
{
    Assignment assignment, duty;
    EventHistory events;
    Guid regroupAnchor = 0;
    uint32 regroupAt = 0;
    uint32 decideAt = 0;
    bool retreating = false;
    ObjectGuid focus, pending;
    Point lastSeen, pursuitOrigin, spawn;
    uint32 seenAt = 0, focusedAt = 0, pendingAt = 0, assignedAt = 0, pursuitAt = 0, nextMoveAt = 0;
    uint32 lastUpdate = 0, lastLog = 0, switches = 0, paths = 0, failures = 0, captures = 0;
    uint32 instance = 0, map = 0, team = 0, seed = 0, sequence = 0;
    uint32 scoreA = 0, scoreH = 0, status = 0, members = 0, visible = 0;
    uint32 owned = 0, epoch = 0, targetHealth = 0;
    uint32 recoveryQueues = 0, resurrections = 0, recoverySpell = 0;
    Point point, lastGoal;
    float health = 100;
    bool alive = true, controlled = false, casting = false, searching = false;
    bool queuedRecovery = false;
    bool preciseGoal = false;
    bool useObjectiveCenter = false;
    uint32 nativeTeam = 0, bgTeam = 0, actualTeam = 0, faction = 0, petFaction = 0, group = 0;
    bool gmOn = false, pvp = false;
    Interaction interaction;
    uint32 lastProgress = 0, moveRevision = 0;
    uint32 interactionCastResult = 0;
    int capturePoint = -1, captureValue = -1;
    int interactionNode = -1;
    float interactionDistance = 0;
    char const* interactionBlock = "none";
    char const* interactionResult = "none";
    char const* recovery = "none";
    char const* source = "none";
    char const* reason = "objective";
    PreparationPhase prepPhase = PreparationPhase::None;
    Point stagingGoal;
    ObjectGuid stagingBarrier;
    uint32 prepEnteredAt = 0, stagedAt = 0, stageRetryAt = 0, openedAt = 0, mountEligibleAt = 0;
    unsigned stagingSquad = 0, stagingRoster = 0;
    int stagingNode = -2;
    bool stagingValid = false, prepInside = true, mounted = false, mountWanted = false, mountEligible = false;
    bool mountLegal = false;
    float mana = 0;
    uint64 combatVictim = 0;
    unsigned roleId = 0;
    bool inCombat = false;
    int startDelay = 0;
    float stagingDistance = 0;
    MountTelemetry mount;
    MountState mountState = MountState::Unmounted;
    char const* mountBlock = "none";
    char const* stagingBlock = "none";
    Point mountRouteGoal, mountRouteOrigin;
    uint32 mountRouteAt = 0;
    float mountRouteDistance = 0;
    uint32 navigationFailures = 0, backtracks = 0, recoveryUntil = 0, recoveryWindow = 0, navLoggedAt = 0;
    unsigned recoveriesInWindow = 0;
};
std::mutex mutex;
std::unordered_map<ObjectGuid, State> states;
struct Team
{
    uint32 plannedAt = 0;
    Guid ownFlag = 0, enemyFlag = 0;
    unsigned signature = 0;
    std::vector<Assignment> assignments;
};
std::map<std::pair<uint32, uint32>, Team> teams;
std::map<std::tuple<uint32, uint32, int>, std::pair<Guid, uint32>> bannerClaims;
std::map<std::pair<uint32, Guid>, uint32> capturedScores;
Role RoleOf(Player* player)
{
    BotRole role = BotAI::GetRole(player->GetGUID());
    return role == BotRole::Healer ? Role::Healer : role == BotRole::Tank ? Role::Tank : Role::Damage;
}
bool Carrier(Player* player)
{
    return player->HasAura(BG_WS_SPELL_WARSONG_FLAG) || player->HasAura(BG_WS_SPELL_SILVERWING_FLAG)
        || player->HasAura(BG_EY_NETHERSTORM_FLAG_SPELL);
}
uint32 NativeCaptures(Player* bot, Battleground* bg)
{
    if (bot->GetMapId() != 489 && bot->GetMapId() != 566)
        return 0;
    std::lock_guard lock(mutex);
    auto found = capturedScores.find({bg->GetInstanceID(), bot->GetGUID().GetRawValue()});
    return found == capturedScores.end() ? 0 : found->second;
}
char const* Name(Intent intent)
{
    static char const* names[] = {"attack", "defend", "escort", "intercept", "carry", "flag", "regroup", "search",
        "support"};
    return names[unsigned(intent)];
}
char const* PrepName(PreparationPhase phase)
{
    static char const* names[] = {"none", "preparing", "staging", "ready", "departing"};
    return names[unsigned(phase)];
}
Input ObserveTeam(Player* bot, Battleground* bg)
{
    Input input;
    input.map = bot->GetMapId();
    TeamId side = bot->GetBgTeamId();
    TeamId other = side == TEAM_ALLIANCE ? TEAM_HORDE : TEAM_ALLIANCE;
    for (auto const& [guid, player] : bg->GetPlayers())
        if (player && player->IsAlive() && player->IsInWorld() && player->IsInMap(bot)
            && player->GetBgTeamId() == side)
            input.members.push_back({guid.GetRawValue(), RoleOf(player), PointOf(player)});
    std::sort(input.members.begin(), input.members.end(), [](Member const& a, Member const& b)
    {
        return a.guid < b.guid;
    });
    if (auto ws = bg->ToBattlegroundWS())
    {
        input.center = {1225, 1475, 307};
        input.home = side == TEAM_ALLIANCE ? Point{1515, 1473, 352} : Point{933, 1433, 345};
        input.enemyHome = side == TEAM_ALLIANCE ? Point{933, 1433, 345} : Point{1515, 1473, 352};
        if (auto object = ws->GetBGObject(side == TEAM_ALLIANCE ? BG_WS_OBJECT_A_FLAG : BG_WS_OBJECT_H_FLAG))
            input.home = PointOf(object);
        if (auto object = ws->GetBGObject(side == TEAM_ALLIANCE ? BG_WS_OBJECT_H_FLAG : BG_WS_OBJECT_A_FLAG))
            input.enemyHome = PointOf(object);
        input.friendlyCarrier = ws->GetFlagPickerGUID(other).GetRawValue();
        input.enemyCarrier = ws->GetFlagPickerGUID(side).GetRawValue();
    }
    if (auto ab = bg->ToBattlegroundAB())
        for (uint8 i = 0; i < BG_AB_DYNAMIC_NODES_COUNT; ++i)
        {
            auto const& node = ab->GetCapturePointInfo(i);
            input.nodes.push_back({{BG_AB_NodePositions[i][0], BG_AB_NodePositions[i][1], BG_AB_NodePositions[i][2]},
                node._ownerTeamId == side && node._captured,
                node._state == BG_AB_NODE_STATE_ALLY_CONTESTED || node._state == BG_AB_NODE_STATE_HORDE_CONTESTED,
                node._state == uint32(BG_AB_NODE_STATE_ALLY_CONTESTED) + uint32(side)});
        }
    if (auto ey = bg->ToBattlegroundEY())
    {
        input.center = {2174, 1569, 1160};
        input.flagAvailable = ey->GetFlagPickerGUID().IsEmpty();
        for (uint8 i = 0; i < EY_POINTS_MAX; ++i)
            input.nodes.push_back({{BG_EY_TriggerPositions[i][0], BG_EY_TriggerPositions[i][1],
                BG_EY_TriggerPositions[i][2]}, ey->GetCapturePointInfo(i).IsUnderControl(side), false});
        if (auto player = ObjectAccessor::FindPlayer(ey->GetFlagPickerGUID()))
        {
            Guid guid = player->GetGUID().GetRawValue();
            (player->GetBgTeamId() == side ? input.friendlyCarrier : input.enemyCarrier) = guid;
        }
    }
    if (auto player = ObjectAccessor::FindPlayer(ObjectGuid(input.friendlyCarrier)))
        input.friendlyFlag = PointOf(player);
    if (auto player = ObjectAccessor::FindPlayer(ObjectGuid(input.enemyCarrier)))
        input.enemyFlag = PointOf(player);
    return input;
}
Assignment AssignTeam(Player* bot, Input const& input, uint32 now)
{
    unsigned signature = 0;
    for (auto const& member : input.members)
        signature ^= Mix(unsigned(member.guid));
    for (unsigned i = 0; i < input.nodes.size(); ++i)
        signature ^= Mix((i + 1) * 17 + (input.nodes[i].friendly ? 1 : 0)
            + (input.nodes[i].contested ? 2 : 0) + (input.nodes[i].pending ? 4 : 0));
    std::lock_guard lock(mutex);
    Team& team = teams[{bot->GetInstanceId(), uint32(bot->GetBgTeamId())}];
    if (team.signature != signature || team.ownFlag != input.friendlyCarrier || team.enemyFlag != input.enemyCarrier
        || (bot->GetBattleground()->GetStatus() != STATUS_WAIT_JOIN && CanSwitch(now - team.plannedAt, false)))
    {
        team.assignments = Assign(input);
        team.plannedAt = now;
        team.signature = signature;
        team.ownFlag = input.friendlyCarrier;
        team.enemyFlag = input.enemyCarrier;
    }
    if (bot->GetBattleground()->GetStatus() == STATUS_WAIT_JOIN)
        team.plannedAt = now;
    for (auto assignment : team.assignments)
        if (assignment.guid == bot->GetGUID().GetRawValue())
        {
            if (assignment.intent == Intent::Escort)
                assignment.goal = input.friendlyFlag;
            if (assignment.intent == Intent::Intercept)
                assignment.goal = input.enemyFlag;
            return assignment;
        }
    return {bot->GetGUID().GetRawValue(), 0, Intent::Regroup, -1, 0, PointOf(bot)};
}
bool Visible(Player* bot, Player* enemy)
{
    return enemy && enemy->IsAlive() && enemy->IsInWorld() && bot->IsInMap(enemy)
        && bot->InSamePhase(enemy) && bot->GetBgTeamId() != enemy->GetBgTeamId()
        && bot->GetDistance(enemy) <= 60 && bot->CanSeeOrDetect(enemy) && bot->IsWithinLOSInMap(enemy)
        && bot->IsValidAttackTarget(enemy);
}
void ObserveCapture(Player* bot, State& state, Battleground* bg)
{
    state.capturePoint = state.captureValue = -1;
    if (!bot->CanCaptureTowerPoint())
        return;
    if (auto ey = bg->ToBattlegroundEY())
        for (uint32 point = 0; point < EY_POINTS_MAX; ++point)
            if (auto object = ey->GetBGObject(BG_EY_OBJECT_TOWER_CAP_FEL_REAVER + point);
                object && bot->IsWithinDistInMap(object, BG_EY_POINT_RADIUS))
            {
                state.capturePoint = int(point);
                state.captureValue = ey->GetCapturePointInfo(point)._barStatus;
                return;
            }
}
float MountTravelDistance(Player* bot, State& state, Point goal)
{
    uint32 now = getMSTime();
    if (state.mountRouteAt && now - state.mountRouteAt < 1000
        && Distance(goal, state.mountRouteGoal) < 3 && Distance(PointOf(bot), state.mountRouteOrigin) < 3)
        return state.mountRouteDistance;
    PathGenerator path(bot);
    state.mountRouteDistance = path.CalculatePath(goal.x, goal.y, goal.z, false)
        && path.GetPathType() == PATHFIND_NORMAL ? path.getPathLength() : 0;
    if (state.mountRouteDistance <= 0)
        state.mountRouteDistance = BotMovement::GroundRouteDistance(bot, goal.x, goal.y, goal.z);
    state.mountRouteAt = now;
    state.mountRouteGoal = goal;
    state.mountRouteOrigin = PointOf(bot);
    return state.mountRouteDistance;
}

bool MountForTask(Player* bot, State& state, Point goal, bool preparation)
{
    state.mountWanted = !Carrier(bot) && !bot->IsInCombat() && !state.visible;
    state.mountEligible = false;
    state.mountLegal = false;
    if (!state.mountWanted)
    {
        state.mountEligibleAt = 0;
        state.mountBlock = Carrier(bot) ? "carrier" : bot->IsInCombat() || state.visible ? "danger" : "short_trip";
        return false;
    }
    state.mountBlock = "none";
    if (bot->IsMounted())
        return false;
    if (BotMovement::GetMountState(bot) == MountState::MountCasting)
    {
        state.mountBlock = "mount_cast";
        return true;
    }
    if (bot->IsNonMeleeSpellCast(false))
        state.mountBlock = "casting";
    else if (BotMovement::IsExternallyControlled(bot))
        state.mountBlock = "controlled";
    else if (!bot->IsOutdoors())
        state.mountBlock = "indoors";
    else if (bot->IsInWater() || bot->HasUnitMovementFlag(MOVEMENTFLAG_SWIMMING))
        state.mountBlock = "water";
    else
    {
        uint32 spellId = BotMovement::SelectMountSpell(bot, false);
        auto info = sSpellMgr->GetSpellInfo(spellId);
        if (!info)
            state.mountBlock = "no_spell";
        else if (bot->GetGlobalCooldownMgr().HasGlobalCooldown(info))
            state.mountBlock = "gcd";
        else if (!BotMovement::CanMount(bot, 0))
            state.mountBlock = "policy";
        else
        {
            state.mountLegal = true;
            float distance = preparation ? 0 : MountTravelDistance(bot, state, goal);
            state.mountWanted = TravelMountWanted(false, false, preparation, distance);
            if (!state.mountWanted)
            {
                state.mountBlock = distance <= 0 ? "route_unavailable" : "short_trip";
                state.mountEligibleAt = 0;
                return false;
            }
            if (!BotMovement::Hold(bot, MoveOwner::Battleground, 0).IsValid())
            {
                state.mountBlock = "movement_owner";
                state.mountEligibleAt = 0;
                return false;
            }
            BotMovement::ForceStopOwner(bot, MoveOwner::Battleground);
            state.mountEligible = true;
            if (!state.mountEligibleAt)
                state.mountEligibleAt = getMSTime();
            if (BotMovement::RequestMount(bot, MoveOwner::Battleground, distance, false))
                return true;
            state.mountBlock = "request_rejected";
        }
    }
    if (!state.mountEligible)
        state.mountEligibleAt = 0;
    return false;
}

void ObserveNavigationFailure(Player* bot, State& state, uint32 now)
{
    if (Config().log && (!state.navLoggedAt || now - state.navLoggedAt >= 5000))
    {
        state.navLoggedAt = now;
        LOG_INFO("module.coa-playerbots.bg", "BOT_BG_NAV guid={} time={} failures={} {}",
            bot->GetGUID().GetCounter(), now, state.navigationFailures, BotMovement::Describe(bot));
    }
}

void DismountForAction(Player* bot, DismountReason reason)
{
    if (bot->IsMounted() || BotMovement::GetMountState(bot) == MountState::MountCasting)
        BotMovement::RequestDismount(bot, MoveOwner::Battleground, reason);
}

bool YieldToHealing(Player* bot, State& state, Input const& input, bool urgent = false)
{
    if (RoleOf(bot) != Role::Healer)
        return false;
    for (auto const& member : input.members)
        if (auto ally = ObjectAccessor::FindPlayer(ObjectGuid(member.guid)); ally && ally->IsAlive()
            && ally->GetHealthPct() < (urgent ? 30 : 85) && bot->IsValidAssistTarget(ally)
            && bot->GetDistance(ally) < 35 && bot->IsWithinLOSInMap(ally))
        {
            DismountForAction(bot, DismountReason::ActionForbidden);
            BotMovement::ForceStopOwner(bot, MoveOwner::Battleground);
            state.reason = urgent ? "rescue" : "heal";
            return true;
        }
    return false;
}

bool Move(Player* bot, State& state, Point goal, uint32 now, bool precise = false)
{
    if (bot->IsNonMeleeSpellCast(false) || BotMovement::IsExternallyControlled(bot))
        return false;
    if (RecoveryActive(now, state.recoveryUntil))
    {
        state.reason = "backtrack";
        return true;
    }
    if (MountForTask(bot, state, goal, false))
        return true;
    Point const& assigned = state.assignment.goal;
    bool const warsongSupport = bot->GetMapId() == MAP_WARSONG_GULCH && state.assignment.intent == Intent::Support;
    bool const formationObjective = !precise && (state.assignment.node >= 0 || warsongSupport) &&
        goal.x == assigned.x && goal.y == assigned.y && goal.z == assigned.z;
    Point destination = precise || (formationObjective && state.useObjectiveCenter) ?
        goal : Formation(goal, state.spawn, state.seed, Distance(PointOf(bot), goal));
    bot->UpdateAllowedPositionZ(destination.x, destination.y, destination.z);
    if (!std::isfinite(destination.z))
        return false;
    if (now < state.nextMoveAt && state.preciseGoal == precise && Distance(destination, state.lastGoal) < 3)
        return true;
    BotMovement::ForceStopOwner(bot, MoveOwner::Combat);
    auto navigate = [&](Point const& point)
    {
        return BotMovement::Navigate(bot, MoveOwner::Battleground,
            TravelGoal(state.instance, state.assignment.squad, precise) ^ (uint64(state.moveRevision) << 16),
            point.x, point.y, point.z, precise ? 1.5f : 4.0f, nullptr, !Carrier(bot));
    };
    NavStatus result = navigate(destination);
    if (formationObjective && Distance(destination, goal) > 0.0f &&
        (result == NavStatus::Blocked || result == NavStatus::Stuck))
    {
        PlayerPathRejection const rejection = bot->GetMotionMaster()->GetPlayerPathResult().rejection;
        if (rejection == PlayerPathRejection::IncompletePath || rejection == PlayerPathRejection::UnreachableDestination
            || (warsongSupport && rejection == PlayerPathRejection::NoPath))
        {
            // A lateral slot can project onto disconnected ground beside the objective.
            // Keep the assignment and request a fully validated route to its native center.
            state.useObjectiveCenter = true;
            ++state.moveRevision;
            destination = goal;
            bot->UpdateAllowedPositionZ(destination.x, destination.y, destination.z);
            result = navigate(destination);
        }
    }
    state.lastGoal = destination;
    state.preciseGoal = precise;
    state.nextMoveAt = now + 1000;
    ++state.paths;
    bool const blocked = result == NavStatus::Stuck || result == NavStatus::Blocked;
    if (blocked)
    {
        ++state.failures;
        ++state.navigationFailures;
        ObserveNavigationFailure(bot, state, now);
    }
    else
        state.navigationFailures = 0;

    // Combat can replace a rejected leg before Navigate exhausts its retries.
    bool stalledAtModel = false;
    if (result == NavStatus::Moving && formationObjective
        && bot->GetMapId() == MAP_ARATHI_BASIN && !bot->IsInCombat() && !bot->IsSitState()
        && now - state.lastProgress >= Movement::PlayerNavigation::Recovery::StallInterval)
    {
        MotionMaster const* motion = bot->GetMotionMaster();
        PlayerPathResult const refusal = motion->GetPlayerPathResult();
        stalledAtModel = !motion->HasLaunchedPlayerPath() && refusal.rejection == PlayerPathRejection::CollisionFailure
            && refusal.segment == 0 && refusal.obstruction.kind == PlayerPathObstacle::StaticModel;
    }
    if (blocked || stalledAtModel)
    {
        if (now - state.recoveryWindow >= 60000)
        {
            state.recoveryWindow = now;
            state.recoveriesInWindow = 0;
        }
        if (state.status == STATUS_IN_PROGRESS && (state.navigationFailures >= 3 || stalledAtModel)
            && state.recoveriesInWindow < 2)
        {
            bool const moved = BotMovement::BacktrackToSafePosition(bot, MoveOwner::Battleground);
            bool const checkedWaypoints = bot->GetMapId() == MAP_WARSONG_GULCH || bot->GetMapId() == MAP_ARATHI_BASIN;
            state.recoveriesInWindow += moved || checkedWaypoints;
            if (moved)
            {
                ++state.backtracks;
                ++state.moveRevision;
                state.navigationFailures = 0;
                state.recoveryUntil = now + 4000;
                state.nextMoveAt = 0;
                state.reason = "backtrack";
                return true;
            }
        }
    }
    if (blocked)
        state.reason = "stuck";
    return !blocked;
}

bool SafeStagingPath(Player* bot, Point& goal, char const*& block)
{
    block = "height";
    bot->UpdateAllowedPositionZ(goal.x, goal.y, goal.z);
    if (!std::isfinite(goal.z))
        return false;
    PathGenerator path(bot);
    block = "mesh";
    if (!path.CalculatePath(goal.x, goal.y, goal.z, false) || path.GetPathType() != PATHFIND_NORMAL)
        return false;
    auto const& points = path.GetPath();
    if (bot->GetMapId() == 566)
    {
        block = "platform_bounds";
        auto start = bot->GetBattleground()->GetTeamStartPosition(bot->GetBgTeamId());
        for (auto const& point : points)
            if (!InsidePreparation({point.x, point.y, point.z}, {},
                {start->GetPositionX(), start->GetPositionY(), start->GetPositionZ()}, true))
                return false;
    }
    block = "collision";
    for (std::size_t i = 1; i < points.size(); ++i)
        if (!bot->GetMap()->isInLineOfSight(points[i - 1].x, points[i - 1].y, points[i - 1].z + 1,
            points[i].x, points[i].y, points[i].z + 1, bot->GetPhaseMask(), LINEOFSIGHT_ALL_CHECKS,
            VMAP::ModelIgnoreFlags(0)))
            return false;
    block = "none";
    return true;
}

bool SelectStaging(Player* bot, State& state, Input const& input)
{
    Battleground* bg = bot->GetBattleground();
    auto start = bg->GetTeamStartPosition(bot->GetBgTeamId());
    Point home{start->GetPositionX(), start->GetPositionY(), start->GetPositionZ()};
    unsigned slot = 0;
    for (auto const& member : input.members)
        if (member.guid < bot->GetGUID().GetRawValue())
            ++slot;
    std::vector<GameObject*> barriers;
    if (auto ws = bg->ToBattlegroundWS())
    {
        uint32 first = bot->GetBgTeamId() == TEAM_ALLIANCE ? BG_WS_OBJECT_DOOR_A_1 : BG_WS_OBJECT_DOOR_H_1;
        barriers = {ws->GetBGObject(first), ws->GetBGObject(first + 1)};
    }
    else if (auto ab = bg->ToBattlegroundAB())
        barriers = {ab->GetBGObject(bot->GetBgTeamId() == TEAM_ALLIANCE ? BG_AB_OBJECT_GATE_A : BG_AB_OBJECT_GATE_H)};
    else if (auto ey = bg->ToBattlegroundEY())
        barriers = {ey->GetBGObject(bot->GetBgTeamId() == TEAM_ALLIANCE ? BG_EY_OBJECT_DOOR_A : BG_EY_OBJECT_DOOR_H)};
    if (barriers.empty())
        return false;
    unsigned preferred = (state.assignment.squad + slot / 4) % barriers.size();
    for (unsigned attempt = 0; attempt < barriers.size(); ++attempt)
    {
        auto barrier = barriers[(preferred + attempt) % barriers.size()];
        if (!barrier)
            continue;
        Point origin = PointOf(barrier);
        if (bot->GetMapId() == 566)
        {
            float distance = std::max(1.0f, Distance(home, input.center));
            origin = {home.x + (input.center.x - home.x) * 3 / distance,
                home.y + (input.center.y - home.y) * 3 / distance, home.z};
        }
        if (bot->GetMapId() == 489 && state.assignment.intent == Intent::Defend)
            origin = home;
        Point goal = StagingSlot(origin, home, slot, bot->GetMapId() == 566);
        state.stagingGoal = goal;
        if (!SafeStagingPath(bot, goal, state.stagingBlock))
            continue;
        state.stagingGoal = goal;
        state.stagingBarrier = barrier->GetGUID();
        state.stagingValid = true;
        state.stagingSquad = state.assignment.squad;
        state.stagingNode = state.assignment.node;
        state.nextMoveAt = 0;
        ++state.moveRevision;
        return true;
    }
    return false;
}

void Prepare(Player* bot, State& state, uint32 now, uint32 diff)
{
    auto bg = bot->GetBattleground();
    Input input = ObserveTeam(bot, bg);
    state.assignment = state.duty = AssignTeam(bot, input, now);
    state.members = uint32(input.members.size());
    state.source = "preparation";
    state.reason = "prepare";
    unsigned roster = 0;
    for (auto const& member : input.members)
        roster ^= Mix(unsigned(member.guid));
    if (state.prepPhase == PreparationPhase::None)
    {
        state.prepEnteredAt = now;
        state.prepPhase = PreparationPhase::Preparing;
    }
    if (state.stagingSquad != state.assignment.squad || state.stagingNode != state.assignment.node
        || state.stagingRoster != roster)
    {
        state.stagingValid = false;
        state.stageRetryAt = now;
        state.stagingRoster = roster;
    }
    if (!state.stagingValid && int32(now - state.stageRetryAt) >= 0)
    {
        SelectStaging(bot, state, input);
        state.stageRetryAt = now + 3000;
    }
    if (PreparationBuffWindow(now - state.prepEnteredAt, bg->GetStartDelayTime()))
        BotAI::PrepareBattleground(bot, diff);
    if (bot->IsNonMeleeSpellCast(false))
    {
        state.reason = "prepare_cast";
        state.mountBlock = BotMovement::GetMountState(bot) == MountState::MountCasting ? "mount_cast" : "casting";
        return;
    }
    if (!state.stagingValid)
    {
        state.reason = "staging_path";
        return;
    }
    state.stagingDistance = Distance(PointOf(bot), state.stagingGoal);
    if (auto barrier = bot->GetMap()->GetGameObject(state.stagingBarrier))
    {
        auto home = bg->GetTeamStartPosition(bot->GetBgTeamId());
        state.prepInside = InsidePreparation(PointOf(bot), PointOf(barrier),
            {home->GetPositionX(), home->GetPositionY(), home->GetPositionZ()}, bot->GetMapId() == 566);
    }
    if (MountForTask(bot, state, state.stagingGoal, true))
    {
        state.reason = "prepare_mount";
        return;
    }
    if (state.stagingDistance > 2)
    {
        state.prepPhase = PreparationPhase::Staging;
        state.reason = "staging";
        if (!Move(bot, state, state.stagingGoal, now, true))
            if (!bot->IsNonMeleeSpellCast(false) && !BotMovement::IsExternallyControlled(bot))
                state.stagingValid = false;
    }
    else
    {
        if (state.prepPhase != PreparationPhase::Ready)
            state.stagedAt = now;
        state.prepPhase = PreparationPhase::Ready;
        state.reason = "ready";
        state.lastGoal = state.stagingGoal;
        BotMovement::ForceStopOwner(bot, MoveOwner::Battleground);
    }
}
void Trigger(Player* bot, uint32 id)
{
    WorldPacket packet(CMSG_AREATRIGGER, 4);
    packet << id;
    bot->GetSession()->HandleAreaTriggerOpcode(packet);
}
void UseObject(Player* bot, GameObject* object)
{
    WorldPacket packet(CMSG_GAMEOBJ_USE, 8);
    packet << object->GetGUID();
    bot->GetSession()->HandleGameObjectUseOpcode(packet);
}
void ReleaseBanner(Player* bot)
{
    std::lock_guard lock(mutex);
    for (auto it = bannerClaims.begin(); it != bannerClaims.end();)
        if (it->second.first == bot->GetGUID().GetRawValue())
            it = bannerClaims.erase(it);
        else
            ++it;
}
void ConfirmInteraction(Player* bot, State& state, uint32 now)
{
    state.interaction.Confirm(now);
    state.interactionResult = "confirmed";
    state.interactionBlock = "none";
    state.lastProgress = now;
    ReleaseBanner(bot);
}
void FailInteraction(Player* bot, State& state, uint32 now, char const* reason)
{
    state.interaction.Fail(now);
    state.interactionResult = "failed";
    state.interactionBlock = reason;
    state.nextMoveAt = 0;
    ++state.moveRevision;
    ReleaseBanner(bot);
}
void Reapproach(Player* bot, State& state, GameObject* object, uint32 now)
{
    Point point = PointOf(object);
    float angle = object->GetAngle(bot) + float((state.interaction.failures + state.seed) % 3) - 1;
    point.x += std::cos(angle) * 2.5f;
    point.y += std::sin(angle) * 2.5f;
    if (!Move(bot, state, point, now, true))
        FailInteraction(bot, state, now, "path_failed");
}
bool PrepareInteraction(Player* bot, State& state, GameObject* object, uint32 now, bool banner)
{
    state.interaction.Select(object->GetGUID().GetRawValue(), object->GetEntry());
    state.interactionDistance = bot->GetDistance(object);
    if (!state.interaction.CanRetry(now))
    {
        state.reason = "interaction_retry";
        if (state.interaction.phase == InteractionPhase::Backoff)
            Reapproach(bot, state, object, now);
        return false;
    }
    if (!bot->CanUseBattlegroundObject(object))
    {
        state.interaction.phase = InteractionPhase::Waiting;
        state.interactionBlock = bot->isTotalImmune() ? "immune"
            : bot->HasAura(SPELL_RECENTLY_DROPPED_FLAG) ? "recent_flag" : "object_faction";
        state.reason = "interaction_wait";
        ReleaseBanner(bot);
        return false;
    }
    if (!object->IsWithinDistInMap(bot, object->GetInteractionDistance())
        || (banner && state.interactionDistance > 3.5f))
    {
        state.interaction.phase = InteractionPhase::Approach;
        state.interactionBlock = "distance";
        if (!Move(bot, state, PointOf(object), now, true))
            FailInteraction(bot, state, now, "path_failed");
        return false;
    }
    if (banner && bot->GetExactDist2d(object) < 0.6f)
    {
        state.interaction.phase = InteractionPhase::Approach;
        state.interactionBlock = "overlap";
        Reapproach(bot, state, object, now);
        return false;
    }
    BotMovement::RequestDismount(bot, MoveOwner::Battleground, DismountReason::ActionForbidden);
    state.interactionBlock = "none";
    state.interactionResult = "none";
    return true;
}
void ObserveInteraction(Player* bot, State& state, Input const& input, uint32 now)
{
    if (state.interaction.phase != InteractionPhase::Casting)
        return;
    if (state.interactionNode >= 0 && unsigned(state.interactionNode) < input.nodes.size()
        && (input.nodes[state.interactionNode].friendly || input.nodes[state.interactionNode].pending))
        ConfirmInteraction(bot, state, now);
    else if (!bot->GetCurrentSpell(CURRENT_GENERIC_SPELL)
        || bot->GetCurrentSpell(CURRENT_GENERIC_SPELL)->GetSpellInfo()->Id != 21651
        || state.interaction.Expired(now))
        FailInteraction(bot, state, now, "cast_interrupted");
}
GameObject* CaptureBanner(BattlegroundAB* bg, int node)
{
    if (node < 0 || node >= BG_AB_DYNAMIC_NODES_COUNT)
        return nullptr;
    auto object = bg->GetBGObject(uint32(node) * BG_AB_OBJECTS_PER_NODE + bg->GetCapturePointInfo(node)._state);
    if (!object || !object->isSpawned())
        return nullptr;
    auto info = object->GetGOInfo();
    return (object->GetGoType() == GAMEOBJECT_TYPE_GOOBER && info->goober.losOK)
        || (object->GetGoType() == GAMEOBJECT_TYPE_BUTTON && info->button.noDamageImmune) ? object : nullptr;
}
bool Interact(Player* bot, State& state, Battleground* bg, Input const& input, uint32 now)
{
    if (auto ws = bg->ToBattlegroundWS())
    {
        TeamId side = bot->GetBgTeamId();
        if (Carrier(bot))
        {
            if (ws->GetFlagState(side) != BG_WS_FLAG_STATE_ON_BASE && Distance(PointOf(bot), input.home) < 8)
                state.reason = "flag_wait";
            if (Distance(PointOf(bot), input.home) < 5 && ws->GetFlagState(side) == BG_WS_FLAG_STATE_ON_BASE)
            {
                Trigger(bot, side == TEAM_ALLIANCE
                    ? BG_WS_TRIGGER_ALLIANCE_FLAG_SPAWN : BG_WS_TRIGGER_HORDE_FLAG_SPAWN);
                uint32 count = NativeCaptures(bot, bg);
                if (count > state.captures)
                    ConfirmInteraction(bot, state, now);
                state.captures = count;
            }
            return false;
        }
        for (TeamId flagSide : {TEAM_ALLIANCE, TEAM_HORDE})
            if (auto object = bot->GetMap()->GetGameObject(ws->GetDroppedFlagGUID(flagSide));
                object && object->isSpawned() && bot->CanSeeOrDetect(object) && bot->GetDistance(object) < 30)
            {
                if (!PrepareInteraction(bot, state, object, now, false))
                    return true;
                BotMovement::ForceStopOwner(bot, MoveOwner::Battleground);
                state.interaction.Submit(now, 0);
                UseObject(bot, object);
                if (Carrier(bot) || (flagSide == side && ws->GetFlagState(side) == BG_WS_FLAG_STATE_ON_BASE))
                    ConfirmInteraction(bot, state, now);
                else
                    FailInteraction(bot, state, now, "native_rejected");
                return true;
            }
        uint32 id = side == TEAM_ALLIANCE ? BG_WS_OBJECT_H_FLAG : BG_WS_OBJECT_A_FLAG;
        if (auto object = ws->GetBGObject(id); object && object->isSpawned() && bot->GetDistance(object) < 15)
        {
            if (!PrepareInteraction(bot, state, object, now, false))
                return true;
            BotMovement::ForceStopOwner(bot, MoveOwner::Battleground);
            state.interaction.Submit(now, 0);
            UseObject(bot, object);
            if (Carrier(bot))
                ConfirmInteraction(bot, state, now);
            else
                FailInteraction(bot, state, now, "native_rejected");
            return true;
        }
    }
    if (auto ey = bg->ToBattlegroundEY())
    {
        if (Carrier(bot) && state.assignment.node < 0)
            state.reason = "flag_wait";
        if (Carrier(bot) && state.assignment.node >= 0
            && Distance(PointOf(bot), state.assignment.goal) < 8)
        {
            static uint32 const triggers[] = {AT_FEL_REAVER_POINT, AT_BLOOD_ELF_POINT,
                AT_DRAENEI_RUINS_POINT, AT_MAGE_TOWER_POINT};
            Trigger(bot, triggers[state.assignment.node]);
            uint32 count = NativeCaptures(bot, bg);
            if (count > state.captures)
                ConfirmInteraction(bot, state, now);
            state.captures = count;
        }
        if (!Carrier(bot) && state.assignment.intent == Intent::Flag)
        {
            auto object = bot->GetMap()->GetGameObject(ey->GetDroppedFlagGUID());
            if (!object || !object->isSpawned())
                object = ey->GetBGObject(BG_EY_OBJECT_FLAG_NETHERSTORM);
            if (object && object->isSpawned() && bot->CanSeeOrDetect(object))
            {
                if (!PrepareInteraction(bot, state, object, now, false))
                    return true;
                BotMovement::ForceStopOwner(bot, MoveOwner::Battleground);
                state.interaction.Submit(now, 0);
                UseObject(bot, object);
                if (Carrier(bot))
                    ConfirmInteraction(bot, state, now);
                else
                    FailInteraction(bot, state, now, "native_rejected");
                return true;
            }
        }
    }
    if (auto ab = bg->ToBattlegroundAB(); ab && state.assignment.node >= 0)
    {
        int node = state.assignment.node;
        if (!input.nodes[node].friendly && !input.nodes[node].pending
            && Distance(PointOf(bot), input.nodes[node].position) < 35)
            if (auto object = CaptureBanner(ab, node))
            {
                if (!PrepareInteraction(bot, state, object, now, true))
                    return true;
                uint32 castTime = sSpellMgr->GetSpellInfo(21651)->CalcCastTime(bot);
                bool claimed = false;
                {
                    std::lock_guard lock(mutex);
                    auto& claim = bannerClaims[{bg->GetInstanceID(), uint32(bot->GetBgTeamId()), node}];
                    claimed = claim.first && claim.first != bot->GetGUID().GetRawValue()
                        && int32(now - claim.second) < 0;
                    if (!claimed)
                        claim = {bot->GetGUID().GetRawValue(), now + castTime + 2000};
                }
                if (claimed)
                {
                    state.interaction.phase = InteractionPhase::Waiting;
                    state.interactionBlock = "teammate_capturing";
                    state.reason = "capture_cover";
                    return false;
                }
                BotMovement::ForceStopOwner(bot, MoveOwner::Battleground);
                state.interactionNode = node;
                state.interaction.Submit(now, castTime);
                SpellCastResult result = bot->CastSpell(object, 21651, false);
                state.interactionCastResult = uint32(result);
                if (result != SPELL_CAST_OK)
                    FailInteraction(bot, state, now, "cast_rejected");
                else
                    state.interactionResult = "submitted";
                return true;
            }
    }
    return false;
}
void Publish(Player* bot, State const& incoming)
{
    State state = incoming;
    state.mount = BotMovement::GetMountTelemetry(bot);
    state.mountState = BotMovement::GetMountState(bot);
    if (state.mounted && !bot->IsMounted())
        state.mountEligibleAt = 0;
    state.mounted = bot->IsMounted();
    state.casting = bot->IsNonMeleeSpellCast(false);
    bool emit = false;
    std::string event;
    {
        std::lock_guard lock(mutex);
        State copy = state;
        std::string decision = Acore::StringFormat("{}:{}:{}:{}:{}:{}:{}:{}:{}", Name(state.assignment.intent),
            state.assignment.node, state.assignment.anchor, state.focus.GetCounter(), state.reason,
            state.recoveryQueues, state.resurrections, state.captures, state.recovery);
        decision += Acore::StringFormat(":{}:{}:{}:{}:{}", InteractionName(state.interaction.phase),
            state.interaction.entry, state.interactionBlock, state.interactionResult, state.interaction.failures);
        decision += Acore::StringFormat(":{}:{}:{}:{}", PrepName(state.prepPhase), state.mount.attempts,
            state.mount.successes, state.mountBlock);
        if (copy.events.Observe(decision, state.lastUpdate))
            event = copy.events.recent.back();
        auto found = states.find(bot->GetGUID());
        uint32 lastLog = found == states.end() ? 0 : found->second.lastLog;
        emit = Config().log && (state.lastUpdate - lastLog >= 1000
            || (found != states.end() && found->second.status != state.status));
        copy.lastLog = emit ? state.lastUpdate : lastLog;
        states[bot->GetGUID()] = copy;
    }
    if (emit)
        LOG_INFO("module.coa-playerbots.bg", "{}", BotBattlegroundHumanlike::Snapshot(bot->GetGUID().GetCounter()));
    if (Config().log && !event.empty())
        LOG_INFO("module.coa-playerbots.bg", "BOT_BG_DECISION guid={} event={}", bot->GetGUID().GetCounter(), event);
}
}

bool BotBattlegroundHumanlike::Active(Player* bot)
{
    return bot && bot->InBattleground() && bot->GetBattleground()
        && Enabled(Config().enabled, bot->GetMapId(), bot->GetBattleground()->isArena());
}

void BotBattlegroundHumanlike::RecordCapture(Player* bot, Battleground* bg, uint32 count)
{
    if (!bot || !bot->IsBot() || !bg || bg != bot->GetBattleground() || !count || !Active(bot)
        || (bot->GetMapId() != 489 && bot->GetMapId() != 566))
        return;
    std::lock_guard lock(mutex);
    capturedScores[{bg->GetInstanceID(), bot->GetGUID().GetRawValue()}] += count;
}

bool BotBattlegroundHumanlike::Update(Player* bot, uint32 diff)
{
    Battleground* bg = bot->GetBattleground();
    uint32 now = getMSTime();
    State state;
    {
        std::lock_guard lock(mutex);
        state = states[bot->GetGUID()];
    }
    if (state.instance != bg->GetInstanceID() || state.team != uint32(bot->GetBgTeamId()))
    {
        ReleaseBanner(bot);
        {
            std::lock_guard lock(mutex);
            teams.erase({state.instance, state.team});
            teams.erase({bg->GetInstanceID(), uint32(bot->GetBgTeamId())});
        }
        state = {};
        uint32 seed = Config().seed ? Config().seed ^ bot->GetGUID().GetCounter() : BotAI::GetBattlegroundSeed(bot);
        state.seed = Mix(seed ^ bg->GetInstanceID());
        state.spawn = PointOf(bot);
    }
    bool releaseTeam = ReleaseTeam(state.alive, bot->IsAlive(),
        state.status == STATUS_WAIT_LEAVE, bg->GetStatus() == STATUS_WAIT_LEAVE);
    state.map = bot->GetMapId();
    state.instance = bg->GetInstanceID();
    state.team = bot->GetBgTeamId();
    state.nativeTeam = bot->GetTeamId(true);
    state.bgTeam = bot->GetBgTeamId();
    state.actualTeam = bot->GetTeamId();
    state.faction = bot->GetFaction();
    state.petFaction = bot->GetPet() ? bot->GetPet()->GetFaction() : 0;
    state.group = bot->GetGroup() ? bot->GetGroup()->GetGUID().GetCounter() : 0;
    state.gmOn = bot->IsGameMaster();
    state.pvp = bot->IsPvP();
    state.mana = bot->GetMaxPower(POWER_MANA)
        ? 100.0f * bot->GetPower(POWER_MANA) / bot->GetMaxPower(POWER_MANA) : 0;
    state.combatVictim = bot->GetVictim() ? bot->GetVictim()->GetGUID().GetCounter() : 0;
    state.roleId = unsigned(BotAI::GetRole(bot->GetGUID()));
    state.inCombat = bot->IsInCombat();
    if (state.mounted && !bot->IsMounted())
        state.mountEligibleAt = 0;
    state.mounted = bot->IsMounted();
    state.mount = BotMovement::GetMountTelemetry(bot);
    state.mountState = BotMovement::GetMountState(bot);
    state.mountEligible = state.mountWanted = false;
    state.mountLegal = false;
    state.mountBlock = state.mountState == MountState::MountCasting ? "mount_cast" : "none";
    state.startDelay = bg->GetStartDelayTime();
    state.scoreA = bg->GetTeamScore(TEAM_ALLIANCE);
    state.scoreH = bg->GetTeamScore(TEAM_HORDE);
    state.captures = NativeCaptures(bot, bg);
    state.status = bg->GetStatus();
    if (Distance(state.point, PointOf(bot)) > 0.75f)
        state.lastProgress = now;
    state.point = PointOf(bot);
    state.health = bot->GetHealthPct();
    bool resurrected = !state.alive && bot->IsAlive();
    state.alive = bot->IsAlive();
    if (!state.alive && bot->isResurrectRequested())
        state.recoverySpell = bot->GetResurrectRequestSpellId();
    if (resurrected)
    {
        ++state.resurrections;
        state.recovery = RecoverySource(bg->GetStatus() == STATUS_WAIT_LEAVE,
            state.queuedRecovery, state.recoverySpell != 0);
        state.queuedRecovery = false;
        state.recoverySpell = 0;
    }
    state.casting = bot->IsNonMeleeSpellCast(false);
    state.controlled = BotMovement::IsExternallyControlled(bot) || bot->HasUnitState(UNIT_STATE_ROOT);
    state.lastUpdate = now;
    ObserveCapture(bot, state, bg);
    if (bg->GetStatus() == STATUS_WAIT_JOIN && bot->IsAlive())
    {
        Prepare(bot, state, now, diff);
        state.mount = BotMovement::GetMountTelemetry(bot);
        state.mountState = BotMovement::GetMountState(bot);
        state.casting = bot->IsNonMeleeSpellCast(false);
        Publish(bot, state);
        return true;
    }
    if (!bot->IsAlive())
    {
        state.prepPhase = PreparationPhase::None;
        state.stagingValid = false;
        state.stagingBarrier.Clear();
    }
    else if (bg->GetStatus() == STATUS_IN_PROGRESS && state.prepPhase != PreparationPhase::None
        && state.prepPhase != PreparationPhase::Departing)
    {
        state.prepPhase = PreparationPhase::Departing;
        state.openedAt = now;
        state.decideAt = now + Reaction(state.seed, ++state.sequence, false);
        state.nextMoveAt = 0;
    }
    if (bg->GetStatus() == STATUS_IN_PROGRESS && state.stagingBarrier)
        if (auto barrier = bot->GetMap()->GetGameObject(state.stagingBarrier);
            barrier && barrier->isSpawned() && barrier->GetGoState() == GO_STATE_READY)
        {
            state.reason = "gate_closed";
            Publish(bot, state);
            return true;
        }
    if (bg->GetStatus() != STATUS_IN_PROGRESS || !bot->IsAlive())
    {
        state.focus.Clear();
        if (releaseTeam)
        {
            std::lock_guard lock(mutex);
            teams.erase({state.instance, state.team});
            for (auto it = bannerClaims.begin(); it != bannerClaims.end();)
                if (it->second.first == bot->GetGUID().GetRawValue())
                    it = bannerClaims.erase(it);
                else
                    ++it;
            state.reason = bot->IsAlive() ? "finished" : "dead";
        }
        Publish(bot, state);
        return false;
    }
    Input input = ObserveTeam(bot, bg);
    ObserveInteraction(bot, state, input, now);
    state.owned = state.epoch = 0;
    for (unsigned i = 0; i < input.nodes.size(); ++i)
    {
        state.owned |= input.nodes[i].friendly ? 1U << i : 0;
        state.epoch ^= Mix(i * 17 + (input.nodes[i].friendly ? 1 : 0) + (input.nodes[i].contested ? 2 : 0)
            + (input.nodes[i].pending ? 4 : 0));
    }
    for (auto const& member : input.members)
        state.epoch ^= Mix(unsigned(member.guid));
    state.epoch ^= Mix(unsigned(input.friendlyCarrier)) ^ Mix(unsigned(input.enemyCarrier) + 1);
    state.members = uint32(input.members.size());
    Assignment planned = AssignTeam(bot, input, now);
    bool changed = state.duty.intent != planned.intent || state.duty.node != planned.node
        || state.duty.anchor != planned.anchor || state.duty.squad != planned.squad
        || state.duty.leader != planned.leader;
    if (changed)
    {
        if (state.interaction.phase == InteractionPhase::Casting && state.interactionNode != planned.node)
        {
            bot->InterruptNonMeleeSpells(false, 21651);
            FailInteraction(bot, state, now, "task_changed");
        }
        else if (state.interaction.phase != InteractionPhase::Casting)
            ReleaseBanner(bot);
        if (state.interaction.phase != InteractionPhase::Casting)
        {
            state.interaction.phase = InteractionPhase::Idle;
            state.interactionBlock = "none";
        }
        ++state.switches;
        state.assignedAt = now;
        state.nextMoveAt = 0;
        state.useObjectiveCenter = false;
        state.focus.Clear();
        state.pursuitAt = 0;
        bool urgent = planned.intent == Intent::Carry || planned.intent == Intent::Escort
            || planned.intent == Intent::Intercept;
        state.decideAt = now + Reaction(state.seed, ++state.sequence, urgent);
    }
    state.assignment = state.duty = planned;
    state.reason = "objective";
    state.source = planned.anchor ? "public_flag" : "public_objective";
    Player* best = nullptr;
    float bestScore = -1e9f;
    unsigned enemies = 0, allies = 0;
    for (auto const& member : input.members)
        allies += Distance(member.position, state.point) < 30;
    for (auto const& [guid, enemy] : bg->GetPlayers())
    {
        if (!Visible(bot, enemy))
            continue;
        if (bot->GetDistance(enemy) < 30)
            ++enemies;
        if (BotAI::IsCombatTargetIgnored(bot, enemy))
            continue;
        Unit* victim = enemy->GetVictim();
        bool healerVictim = victim && victim->IsPlayer() && victim->ToPlayer()->GetBgTeamId() == bot->GetBgTeamId()
            && RoleOf(victim->ToPlayer()) == Role::Healer;
        float score = EnemyScore(bot->GetDistance(enemy), Carrier(enemy), enemy->GetHealthPct() < 35,
            victim && victim->GetGUID().GetRawValue() == planned.anchor, healerVictim,
            planned.intent == Intent::Escort);
        if (auto spell = enemy->GetCurrentSpell(CURRENT_GENERIC_SPELL))
            if (spell->GetSpellInfo()->HasEffect(SPELL_EFFECT_HEAL))
                score += 40;
        if (score > bestScore)
        {
            best = enemy;
            bestScore = score;
        }
    }
    state.visible = enemies;
    state.targetHealth = best ? best->GetHealth() : 0;
    auto ws = bg->ToBattlegroundWS();
    bool deliveryAvailable = ws ? ws->GetFlagState(bot->GetBgTeamId()) == BG_WS_FLAG_STATE_ON_BASE
        : planned.node >= 0 && unsigned(planned.node) < input.nodes.size() && input.nodes[planned.node].friendly;
    bool deliver = CanDeliver(state.map, Carrier(bot), deliveryAvailable, Distance(state.point, planned.goal));
    if (deliver)
    {
        uint32 captures = state.captures;
        Interact(bot, state, bg, input, now);
        if (state.captures == captures)
            Move(bot, state, planned.goal, now, true);
        state.reason = state.captures > captures ? "capture" : "deliver";
        Publish(bot, state);
        return true;
    }
    if (YieldToHealing(bot, state, input, true))
    {
        state.focus.Clear();
        state.assignment.intent = RescueIntent(planned.intent, state.retreating);
        Publish(bot, state);
        return false;
    }
    bool retreat = HoldRegroup(Regroup(bot->GetHealthPct(), allies, enemies), state.retreating,
        now - state.regroupAt, deliver);
    Point anchor = state.assignment.goal;
    for (auto const& member : input.members)
        if (member.guid != bot->GetGUID().GetRawValue()
            && (member.role == Role::Healer || retreat)
            && Distance(state.point, member.position) < Distance(state.point, anchor))
            anchor = member.position;
    if (retreat)
    {
        if (!state.retreating)
        {
            state.regroupAt = now;
            state.regroupAnchor = 0;
            ++state.switches;
        }
        state.retreating = true;
        anchor = state.spawn;
        auto selected = std::find_if(input.members.begin(), input.members.end(), [&](Member const& member)
            { return member.guid == state.regroupAnchor; });
        if (selected == input.members.end())
        {
            float nearest = 1e9f;
            for (auto it = input.members.begin(); it != input.members.end(); ++it)
            {
                float score = Distance(state.point, it->position) - (it->role == Role::Healer ? 30 : 0);
                if (it->guid != bot->GetGUID().GetRawValue() && score < nearest)
                {
                    nearest = score;
                    selected = it;
                }
            }
        }
        if (selected != input.members.end())
        {
            state.regroupAnchor = selected->guid;
            anchor = selected->position;
        }
        state.assignment.intent = Intent::Regroup;
        state.reason = "outnumbered";
        state.focus.Clear();
        bot->AttackStop();
        Move(bot, state, anchor, now);
        Publish(bot, state);
        return true;
    }
    if (state.retreating)
        ++state.switches;
    state.retreating = false;
    auto isUrgent = [&](Player* candidate)
    {
        Unit* threatened = candidate ? candidate->GetVictim() : nullptr;
        bool friendly = threatened && threatened->IsPlayer()
            && threatened->ToPlayer()->GetBgTeamId() == bot->GetBgTeamId();
        return candidate && UrgentTarget(Carrier(candidate),
            threatened && threatened->GetGUID().GetRawValue() == planned.anchor,
            friendly, threatened ? threatened->GetHealthPct() : 100);
    };
    if (auto current = ObjectAccessor::FindPlayer(state.focus); current && Visible(bot, current)
        && !BotAI::IsCombatTargetIgnored(bot, current)
        && KeepTarget(now - state.focusedAt, true, isUrgent(best)))
        best = current;
    bool urgent = isUrgent(best);
    bool allowed = best && bot->GetDistance(best) <= (Carrier(bot) ? 8.0f : 35.0f);
    if (allowed && !urgent)
    {
        if (!state.pursuitAt)
        {
            state.pursuitAt = now;
            state.pursuitOrigin = state.point;
        }
        bool defending = Distance(state.point, planned.goal) < 20;
        Point pursuitAnchor = state.pursuitOrigin;
        for (auto const& member : input.members)
            if (member.guid == planned.leader && member.guid != bot->GetGUID().GetRawValue())
                pursuitAnchor = member.position;
        if (!defending && PursuitExpired(now - state.pursuitAt, Distance(state.point, pursuitAnchor), false))
        {
            allowed = false;
            state.reason = "pursuit_limit";
        }
    }
    if (allowed)
    {
        if (state.focus != best->GetGUID())
        {
            if (state.pending != best->GetGUID())
            {
                state.pending = best->GetGUID();
                state.pendingAt = now + Reaction(state.seed, ++state.sequence, urgent);
            }
            if (int32(now - state.pendingAt) >= 0)
            {
                state.focus = best->GetGUID();
                state.focusedAt = now;
            }
        }
        if (state.focus == best->GetGUID())
        {
            DismountForAction(bot, DismountReason::Combat);
            state.searching = false;
            state.lastSeen = PointOf(best);
            state.seenAt = now;
            state.source = "visible";
            state.reason = "fight";
            BotMovement::ForceStopOwner(bot, MoveOwner::Battleground);
            Publish(bot, state);
            return false;
        }
    }
    else
    {
        bool search = (state.focus || state.searching) && Remember(now, state.seenAt) && !best && !Carrier(bot);
        state.searching = search;
        state.focus.Clear();
        state.pending.Clear();
        bot->AttackStop();
        if (search)
        {
            state.source = "memory";
            state.reason = "search";
            Move(bot, state, state.lastSeen, now);
            Publish(bot, state);
            return true;
        }
        if (!best)
            state.pursuitAt = 0;
    }
    if (state.casting)
    {
        if (BotMovement::GetMountState(bot) == MountState::MountCasting
            && YieldToHealing(bot, state, input, true))
        {
            state.reason = "mount_emergency";
            Publish(bot, state);
            return false;
        }
        Publish(bot, state);
        return BotMovement::GetMountState(bot) == MountState::MountCasting
            || (bot->GetCurrentSpell(CURRENT_GENERIC_SPELL)
                && bot->GetCurrentSpell(CURRENT_GENERIC_SPELL)->GetSpellInfo()->Id == 21651);
    }
    if (YieldToHealing(bot, state, input))
    {
        Publish(bot, state);
        return false;
    }
    if (int32(now - state.decideAt) < 0)
    {
        state.reason = "deciding";
        Publish(bot, state);
        return true;
    }
    if (!Interact(bot, state, bg, input, now))
    {
        float hold = planned.intent == Intent::Defend || planned.intent == Intent::Support ? 10
            : planned.intent == Intent::Escort ? 8 : 3;
        if (Distance(state.point, planned.goal) > hold)
            Move(bot, state, planned.goal, now, planned.intent == Intent::Carry || planned.intent == Intent::Flag);
        else
        {
            state.lastGoal = planned.goal;
            BotMovement::ForceStopOwner(bot, MoveOwner::Battleground);
            if (planned.intent == Intent::Support)
                state.reason = "screen";
            auto protectedPlayer = ObjectAccessor::FindPlayer(ObjectGuid(planned.anchor));
            if (ProtectionHold(planned.intent, Distance(state.point, planned.goal),
                protectedPlayer && protectedPlayer->IsAlive() && Carrier(protectedPlayer)))
                state.reason = "guard_carrier";
        }
    }
    Publish(bot, state);
    return true;
}

Unit* BotBattlegroundHumanlike::Target(Player* bot)
{
    ObjectGuid guid;
    {
        std::lock_guard lock(mutex);
        if (auto found = states.find(bot->GetGUID()); found != states.end())
            guid = found->second.focus;
    }
    auto player = ObjectAccessor::FindPlayer(guid);
    return Visible(bot, player) && !BotAI::IsCombatTargetIgnored(bot, player) ? player : nullptr;
}

void BotBattlegroundHumanlike::RecordGraveyardWave(Player* bot, bool completed)
{
    if (!Active(bot) || !bot->IsBot() || bot->IsAlive() != completed
        || (!completed && !bot->GetBattleground()->IsPlayerInResurrectQueue(bot->GetGUID())))
        return;
    std::lock_guard lock(mutex);
    auto found = states.find(bot->GetGUID());
    if (found == states.end() || found->second.instance != bot->GetBattleground()->GetInstanceID()
        || found->second.team != uint32(bot->GetBgTeamId()))
        return;
    found->second.alive = false;
    if (!found->second.queuedRecovery)
    {
        found->second.queuedRecovery = true;
        ++found->second.recoveryQueues;
    }
    found->second.reason = "graveyard_wave";
}

void BotBattlegroundHumanlike::Recover(Player* bot)
{
    if (!Active(bot) || bot->IsAlive() || !bot->HasPlayerFlag(PLAYER_FLAGS_GHOST))
        return;
    bool waiting = bot->HasAura(SPELL_WAITING_FOR_RESURRECT);
    if (!waiting)
    {
        std::list<Creature*> guides;
        uint32 entry = bot->GetBgTeamId() == TEAM_ALLIANCE ? BG_CREATURE_ENTRY_A_SPIRITGUIDE
            : BG_CREATURE_ENTRY_H_SPIRITGUIDE;
        bot->GetCreatureListWithEntryInGrid(guides, entry, 60);
        Creature* nearest = nullptr;
        for (Creature* guide : guides)
            if (guide->IsSpiritService() && (!nearest || bot->GetDistance(guide) < bot->GetDistance(nearest)))
                nearest = guide;
        if (!nearest)
            return;
        if (bot->GetDistance(nearest) > INTERACTION_DISTANCE || !bot->IsWithinLOSInMap(nearest))
        {
            BotMovement::ForceStopOwner(bot, MoveOwner::Battleground);
            BotMovement::ForceStopOwner(bot, MoveOwner::Combat);
            BotMovement::MoveTo(bot, MoveOwner::Corpse, nearest->GetPositionX(), nearest->GetPositionY(),
                nearest->GetPositionZ(), false);
            return;
        }
        WorldPacket request(CMSG_AREA_SPIRIT_HEALER_QUEUE, 8);
        request << nearest->GetGUID();
        bot->GetSession()->HandleAreaSpiritHealerQueueOpcode(request);
        waiting = bot->HasAura(SPELL_WAITING_FOR_RESURRECT);
    }
    if (waiting)
    {
        std::lock_guard lock(mutex);
        auto found = states.find(bot->GetGUID());
        if (found != states.end() && !found->second.queuedRecovery)
        {
            found->second.queuedRecovery = true;
            ++found->second.recoveryQueues;
            found->second.reason = "graveyard_queue";
        }
    }
}

float BotBattlegroundHumanlike::HealPriority(Player* healer, Player* target)
{
    if (!Active(healer))
        return 0;
    if (target->GetHealthPct() < 30)
        return 300;
    if (Carrier(target))
        return 180;
    std::lock_guard lock(mutex);
    auto a = states.find(healer->GetGUID()), b = states.find(target->GetGUID());
    return a != states.end() && b != states.end() && a->second.assignment.squad == b->second.assignment.squad ? 30 : 0;
}

void BotBattlegroundHumanlike::Forget(ObjectGuid guid)
{
    std::lock_guard lock(mutex);
    for (auto it = capturedScores.begin(); it != capturedScores.end();)
        if (it->first.second == guid.GetRawValue())
            it = capturedScores.erase(it);
        else
            ++it;
    auto found = states.find(guid);
    if (found == states.end())
        return;
    uint32 instance = found->second.instance, team = found->second.team;
    states.erase(found);
    for (auto it = bannerClaims.begin(); it != bannerClaims.end();)
        if (it->second.first == guid.GetRawValue())
            it = bannerClaims.erase(it);
        else
            ++it;
    if (std::none_of(states.begin(), states.end(), [&](auto const& entry)
        { return entry.second.instance == instance && entry.second.team == team; }))
        teams.erase({instance, team});
}

std::string BotBattlegroundHumanlike::Snapshot(uint32 guid)
{
    std::lock_guard lock(mutex);
    auto found = states.find(ObjectGuid::Create<HighGuid::Player>(guid));
    if (found == states.end())
        return Acore::StringFormat("BOT_BG_STATE guid={} active=0", guid);
    State const& s = found->second;
    return Acore::StringFormat("BOT_BG_STATE guid={} active=1 map={} instance={} team={} status={} intent={} node={} "
        "squad={} anchor={} target={} source={} reason={} x={} y={} z={} hp={} alive={} controlled={} casting={} "
        "switches={} paths={} failures={} captures={} members={} enemies={} scoreA={} scoreH={} time={} "
        "owned={} epoch={} targetHealth={} goalX={} goalY={} recoveryQueues={} resurrections={} recovery={} "
        "nativeTeam={} bgTeam={} actualTeam={} faction={} petFaction={} group={} gmOn={} pvp={} "
        "interactionObject={} interactionEntry={} interactionDistance={} interactionPhase={} "
        "interactionBlock={} interactionResult={} interactionAttempts={} interactionFailures={} lastProgress={} "
        "interactionCastResult={} capturePoint={} captureValue={} prepPhase={} prepEnteredAt={} stagedAt={} "
        "stageValid={} stageX={} stageY={} stageZ={} stagingDistance={} startDelay={} openedAt={} "
        "mounted={} mountState={} mountWanted={} mountEligible={} mountAttempts={} mountSuccesses={} "
        "mountAttemptAt={} mountSpell={} mountCastTime={} mountCastResult={} mountBlock={} "
        "mountEligibleAt={} prepInside={} mountSuccessAt={} stagingBlock={} mountRouteDistance={} "
        "navigationFailures={} backtracks={} recoveryUntil={} mountLegal={} mana={} combatVictim={} "
        "roleId={} inCombat={}",
        guid, s.map, s.instance, s.team, s.status, Name(s.assignment.intent), s.assignment.node, s.assignment.squad,
        s.assignment.anchor, s.focus.GetCounter(), s.source, s.reason, s.point.x, s.point.y, s.point.z, s.health,
        s.alive ? 1 : 0, s.controlled ? 1 : 0, s.casting ? 1 : 0, s.switches, s.paths, s.failures, s.captures,
        s.members, s.visible, s.scoreA, s.scoreH, s.lastUpdate, s.owned, s.epoch, s.targetHealth,
        s.lastGoal.x, s.lastGoal.y, s.recoveryQueues, s.resurrections, s.recovery, s.nativeTeam, s.bgTeam,
        s.actualTeam, s.faction, s.petFaction, s.group, uint32(s.gmOn), uint32(s.pvp), s.interaction.object,
        s.interaction.entry, s.interactionDistance, InteractionName(s.interaction.phase), s.interactionBlock,
        s.interactionResult, s.interaction.attempts, s.interaction.failures, s.lastProgress, s.interactionCastResult,
        s.capturePoint, s.captureValue, PrepName(s.prepPhase), s.prepEnteredAt, s.stagedAt,
        uint32(s.stagingValid), s.stagingGoal.x, s.stagingGoal.y, s.stagingGoal.z, s.stagingDistance,
        s.startDelay, s.openedAt, uint32(s.mounted), MountStateName(s.mountState), uint32(s.mountWanted),
        uint32(s.mountEligible), s.mount.attempts, s.mount.successes, s.mount.attemptAt, s.mount.spell,
        s.mount.castTime, s.mount.result, s.mountBlock, s.mountEligibleAt, uint32(s.prepInside),
        s.mount.successAt, s.stagingBlock, s.mountRouteDistance, s.navigationFailures, s.backtracks,
        s.recoveryUntil, uint32(s.mountLegal), s.mana, s.combatVictim, s.roleId, uint32(s.inCombat));
}

std::string BotBattlegroundHumanlike::Recent(uint32 guid)
{
    std::lock_guard lock(mutex);
    auto found = states.find(ObjectGuid::Create<HighGuid::Player>(guid));
    std::string events;
    if (found != states.end())
        for (auto const& event : found->second.events.recent)
        {
            if (!events.empty())
                events += ';';
            events += event;
        }
    return Acore::StringFormat("BOT_BG_EVENTS guid={} events={}", guid, events.empty() ? "none" : events);
}

std::string BotBattlegroundHumanlike::InspectPair(uint32 guid, uint32 target)
{
    auto player = ObjectAccessor::FindPlayer(ObjectGuid::Create<HighGuid::Player>(guid));
    auto other = ObjectAccessor::FindPlayer(ObjectGuid::Create<HighGuid::Player>(target));
    if (!player || !other || !player->FindMap() || !other->FindMap())
        return Acore::StringFormat("BOT_BG_PAIR guid={} target={} available=0", guid, target);
    return Acore::StringFormat("BOT_BG_PAIR guid={} target={} available=1 instance={} targetInstance={} "
        "bgTeam={} targetBgTeam={} actualTeam={} targetActualTeam={} nativeTeam={} targetNativeTeam={} "
        "faction={} targetFaction={} attack={} assist={} reaction={} reverseReaction={} sameGroup={} "
        "pvp={} targetPvp={} gmOn={} targetGmOn={} distance={} los={} visible={} alive={} targetAlive={} "
        "petFaction={} targetPetFaction={} charmed={} targetCharmed={} factionAura={} targetFactionAura={}",
        guid, target, player->GetInstanceId(), other->GetInstanceId(),
        uint32(player->GetBgTeamId()), uint32(other->GetBgTeamId()), uint32(player->GetTeamId()),
        uint32(other->GetTeamId()), uint32(player->GetTeamId(true)), uint32(other->GetTeamId(true)),
        player->GetFaction(), other->GetFaction(), uint32(player->IsValidAttackTarget(other)),
        uint32(player->IsValidAssistTarget(other)), uint32(player->GetReactionTo(other)),
        uint32(other->GetReactionTo(player)), uint32(player->IsInSameRaidWith(other)), uint32(player->IsPvP()),
        uint32(other->IsPvP()), uint32(player->IsGameMaster()), uint32(other->IsGameMaster()),
        player->GetDistance(other), uint32(player->IsWithinLOSInMap(other)), uint32(player->CanSeeOrDetect(other)),
        uint32(player->IsAlive()), uint32(other->IsAlive()), player->GetPet() ? player->GetPet()->GetFaction() : 0,
        other->GetPet() ? other->GetPet()->GetFaction() : 0, uint32(player->IsCharmed()),
        uint32(other->IsCharmed()), uint32(player->HasAuraType(SPELL_AURA_MOD_FACTION)),
        uint32(other->HasAuraType(SPELL_AURA_MOD_FACTION)));
}

std::string BotBattlegroundHumanlike::InspectDoors(uint32 guid)
{
    auto player = ObjectAccessor::FindPlayer(ObjectGuid::Create<HighGuid::Player>(guid));
    auto bg = player ? player->GetBattleground() : nullptr;
    if (!bg || (player->GetMapId() != 489 && player->GetMapId() != 529 && player->GetMapId() != 566))
        return Acore::StringFormat("BOT_BG_DOOR guid={} available=0", guid);
    std::vector<uint32> indices;
    if (bg->ToBattlegroundWS())
        for (uint32 i = BG_WS_OBJECT_DOOR_A_1; i <= BG_WS_OBJECT_DOOR_H_4; ++i)
            indices.push_back(i);
    else if (bg->ToBattlegroundAB())
        indices = {BG_AB_OBJECT_GATE_A, BG_AB_OBJECT_GATE_H};
    else
        indices = {BG_EY_OBJECT_DOOR_A, BG_EY_OBJECT_DOOR_H};
    std::string result;
    for (uint32 index : indices)
        if (auto object = bg->GetBGObject(index))
        {
            float dx = std::cos(object->GetOrientation()) * 4;
            float dy = std::sin(object->GetOrientation()) * 4;
            bool clear = object->GetMap()->isInLineOfSight(object->GetPositionX() - dx,
                object->GetPositionY() - dy, object->GetPositionZ() + 1.5f,
                object->GetPositionX() + dx, object->GetPositionY() + dy, object->GetPositionZ() + 1.5f,
                object->GetPhaseMask(), LINEOFSIGHT_CHECK_GOBJECT_ALL, VMAP::ModelIgnoreFlags(0));
            result += Acore::StringFormat("BOT_BG_DOOR guid={} available=1 instance={} status={} index={} "
                "entry={} spawned={} state={} loot={} x={} y={} z={} orientation={} collision={} clear={}\n",
                guid, bg->GetInstanceID(),
                uint32(bg->GetStatus()), index, object->GetEntry(), uint32(object->isSpawned()),
                uint32(object->GetGoState()), uint32(object->getLootState()), object->GetPositionX(),
                object->GetPositionY(), object->GetPositionZ(), object->GetOrientation(),
                uint32(object->m_model && object->m_model->isEnabled()), uint32(clear));
        }
    return result;
}
