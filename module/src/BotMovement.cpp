#include "BotPerformance.h"
#include "BotWorkBudget.h"
#include "Config.h"
#include "BotMovement.h"
#include "AreaDefines.h"
#include "Timer.h"
#include "AscensionCollectibleSpellData.h"
#include "Optional.h"
#include "GridTerrainData.h"
#include "GameTime.h"
#include "Group.h"
#include "Log.h"
#include "LocalLevelScaling.h"
#include "Map.h"
#include "MapCollisionData.h"
#include "MotionMaster.h"
#include "MoveSpline.h"
#include "ObjectAccessor.h"
#include "PathGenerator.h"
#include "Player.h"
#include "PlayerTraversal.h"
#include "SpellMgr.h"
#include "SpellInfo.h"
#include "StringFormat.h"
#include "UnitDefines.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace CoaDungeon;  // the scripted dungeon code, kept apart from mod-dungeon-clear

namespace
{
    // =========================================================================
    // Atomic Telemetry & Statistics
    // =========================================================================
    struct AtomicMovementStats
    {
        std::atomic<uint64> issued{0};
        std::atomic<uint64> redundantSkipped{0};
        std::atomic<uint64> stuckEvents{0};
        std::atomic<uint64> repaths{0};
        std::atomic<uint64> detours{0};
        std::atomic<uint64> backtracks{0};
        std::atomic<uint64> gaveUp{0};
        std::atomic<uint64> mountAttempts{0};
        std::atomic<uint64> mountSuccesses{0};
        std::atomic<uint64> dismounts{0};
        std::atomic<uint64> pathQueries{0};
        std::atomic<uint64> sharedNoPathHits{0};
        std::atomic<uint64> legSwitchbacksHandled{0};
        std::atomic<uint64> verticalRejections{0};

        MovementStats Snapshot() const
        {
            MovementStats s;
            s.issued = issued.load(std::memory_order_relaxed);
            s.redundantSkipped = redundantSkipped.load(std::memory_order_relaxed);
            s.stuckEvents = stuckEvents.load(std::memory_order_relaxed);
            s.repaths = repaths.load(std::memory_order_relaxed);
            s.detours = detours.load(std::memory_order_relaxed);
            s.backtracks = backtracks.load(std::memory_order_relaxed);
            s.gaveUp = gaveUp.load(std::memory_order_relaxed);
            s.mountAttempts = mountAttempts.load(std::memory_order_relaxed);
            s.mountSuccesses = mountSuccesses.load(std::memory_order_relaxed);
            s.dismounts = dismounts.load(std::memory_order_relaxed);
            s.pathQueries = pathQueries.load(std::memory_order_relaxed);
            s.sharedNoPathHits = sharedNoPathHits.load(std::memory_order_relaxed);
            s.legSwitchbacksHandled = legSwitchbacksHandled.load(std::memory_order_relaxed);
            s.verticalRejections = verticalRejections.load(std::memory_order_relaxed);
            return s;
        }
    };

    static AtomicMovementStats _stats;

    // Navigation & Hysteresis Constants
    constexpr float SAME_POINT_YARDS = 1.0f;
    constexpr float LEG_YARDS = 120.0f;
    constexpr float GOAL_MOVED_YARDS = 4.0f;
    constexpr uint32 MOUNT_FAIL_BACKOFF_MS = 1500;
    NavProgressRules const PROGRESS_RULES;
    namespace Navigation = Movement::PlayerNavigation;

    uint32 NowMs()
    {
        return uint32(GameTime::GetGameTimeMS().count());
    }

    float Dist2d(float ax, float ay, float bx, float by)
    {
        return std::hypot(ax - bx, ay - by);
    }

    MovementMapContext MapContext(Player const& bot)
    {
        return {bot.GetMapId(), bot.GetInstanceId(), bot.GetPhaseMask()};
    }

    float ResolveGroundZ(Player* bot, float x, float y, float z)
    {
        float groundZ = z;
        if (!bot->IsFlying())
            bot->UpdateAllowedPositionZ(x, y, groundZ);
        if (groundZ <= INVALID_HEIGHT)
            groundZ = z;
        return groundZ;
    }

    bool IsStartHeightRefusal(PlayerPathResult const& result)
    {
        return result.rejection == PlayerPathRejection::InvalidHeight && std::string_view(result.detail) == "start endpoint height";
    }

    bool IsStartTerrainRefusal(PlayerPathResult const& result)
    {
        return result.rejection == PlayerPathRejection::InvalidHeight && result.segment == 0 &&
            result.obstruction.kind == PlayerPathObstacle::Terrain;
    }

    bool FinishLandedFall(Player* bot)
    {
        if (!bot->IsFalling() || !bot->movespline->Finalized() || bot->HasUnitState(UNIT_STATE_JUMPING)
            || bot->CanFly() || bot->IsFlying() || bot->IsHovering() || bot->IsInFlight()
            || bot->IsInWater() || bot->GetVehicle())
            return false;
        float const groundZ = bot->GetMapHeight(bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ(),
            true, MAX_FALL_DISTANCE);
        float const clearance = bot->GetPositionZ() - groundZ;
        if (!(groundZ > INVALID_HEIGHT && clearance < 0.1f))
            return false;
        if (clearance < -PlayerTraversal::FallSurfaceTolerance)
        {
            // A stopped spline can leave the foot sample slightly inside a sloped support surface.
            G3D::Vector3 const feet{bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ()};
            G3D::Vector3 const support{feet.x, feet.y, groundZ};
            if (bot->GetTransport() || bot->IsBeingTeleported() || BotMovement::IsExternallyControlled(bot) ||
                !PathGenerator::IsWalkableClimb(feet.x, feet.y, feet.z, support.x, support.y, support.z,
                    bot->GetCollisionHeight()) ||
                !PlayerTraversal::CheckFallSegment(*bot, feet, support, true))
                return false;
        }
        MovementInfo landed = bot->m_movementInfo;
        landed.pos.Relocate(bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ(), bot->GetOrientation());
        landed.RemoveMovementFlag(MOVEMENTFLAG_FALLING | MOVEMENTFLAG_FALLING_FAR);
        bot->HandleFall(landed);
        bot->RemoveUnitMovementFlag(MOVEMENTFLAG_FALLING | MOVEMENTFLAG_FALLING_FAR);
        bot->m_movementInfo.SetFallTime(0);
        bot->SetFallInformation(0, bot->GetPositionZ());
        bot->RemoveAurasWithInterruptFlags(AURA_INTERRUPT_FLAG_LANDING);
        bot->SendMovementFlagUpdate();
        return true;
    }

    void RecordTransitionLocked(LocomotionShard& shard, ObjectGuid botGuid, LocomotionState oldState, LocomotionState newState,
        MoveOwner owner, MoveMode mode, char const* reason, float x, float y, float z, uint32 now)
    {
        HistoryBuffer& buf = shard.histories[botGuid];
        TransitionRecord rec;
        rec.timeMs = now;
        rec.oldState = oldState;
        rec.newState = newState;
        rec.owner = owner;
        rec.mode = mode;
        rec.x = x;
        rec.y = y;
        rec.z = z;
        std::strncpy(rec.reason, reason ? reason : "", sizeof(rec.reason) - 1);
        rec.reason[sizeof(rec.reason) - 1] = '\0';
        buf.Record(rec);
    }

    // Safely clears only bot-controlled normal locomotion generators without touching controlled motion.
    // Caller MUST ensure appropriate dispatch gate is held when clearing physical motion.
    void ClearAuthorizedMovement(Player* bot)
    {
        if (!bot || BotMovement::IsExternallyControlled(bot))
            return;

        MovementGeneratorType genType = bot->GetMotionMaster()->GetCurrentMovementGeneratorType();
        if (genType == POINT_MOTION_TYPE || genType == FOLLOW_MOTION_TYPE || genType == CHASE_MOTION_TYPE)
        {
            bot->StopMoving();
            bot->GetMotionMaster()->Clear();
        }
    }

    // Internal force stop executed while caller ALREADY holds dispatch gate.
    void ForceStopOwnerInternal(Player* bot, MoveOwner owner)
    {
        LocomotionShard& shard = LocomotionStateStore::GetShard(bot->GetGUID());
        bool matched = false;

        {
            std::lock_guard<std::mutex> lock(shard.mutex);
            LocomotionStateStore::AdvanceIntentEpochLocked(shard, bot->GetGUID(), owner);
            auto const cached = shard.nopathCache.find(bot->GetGUID());
            if (cached != shard.nopathCache.end() && (owner == MoveOwner::None || cached->second.owner == owner))
                shard.nopathCache.erase(cached);
            auto itr = shard.locomotion.find(bot->GetGUID());
            if (itr != shard.locomotion.end() && (itr->second.owner == owner || owner == MoveOwner::None))
            {
                RecordTransitionLocked(shard, bot->GetGUID(), itr->second.state, LocomotionState::Idle,
                    owner, MoveMode::Idle, "ForceStopOwner", bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ(), NowMs());

                itr->second.owner = MoveOwner::None;
                itr->second.mode = MoveMode::Idle;
                itr->second.state = LocomotionState::Idle;
                shard.requests.erase(bot->GetGUID());
                matched = true;
            }
        }

        if (matched)
            ClearAuthorizedMovement(bot);
    }

    // Internal release executed while caller ALREADY holds dispatch gate.
    bool ReleaseInternal(Player* bot, LocomotionToken const& token)
    {
        LocomotionShard& shard = LocomotionStateStore::GetShard(bot->GetGUID());
        bool matched = false;

        {
            std::lock_guard<std::mutex> lock(shard.mutex);
            auto itr = shard.locomotion.find(bot->GetGUID());
            if (itr != shard.locomotion.end() && LocomotionCommandValidator::IsTokenMatch(itr->second, token))
            {
                RecordTransitionLocked(shard, bot->GetGUID(), itr->second.state, LocomotionState::Idle,
                    token.owner, MoveMode::Idle, "ReleaseToken", bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ(), NowMs());

                itr->second.owner = MoveOwner::None;
                itr->second.mode = MoveMode::Idle;
                itr->second.state = LocomotionState::Idle;
                shard.requests.erase(bot->GetGUID());
                shard.nopathCache.erase(bot->GetGUID());
                matched = true;
            }
        }

        if (matched)
            ClearAuthorizedMovement(bot);

        return matched;
    }

    uint32 GetRacialGroundMountSpell(uint8 race)
    {
        switch (race)
        {
            case RACE_HUMAN:         return 458;   // Brown Horse
            case RACE_ORC:           return 6654;  // Brown Wolf
            case RACE_DWARF:         return 6777;  // Gray Ram
            case RACE_NIGHTELF:      return 10793; // Striped Nightsaber
            case RACE_UNDEAD_PLAYER: return 17462; // Red Skeletal Horse
            case RACE_TAUREN:        return 18990; // Brown Kodo
            case RACE_GNOME:         return 10873; // Red Mechanostrider
            case RACE_TROLL:         return 8395;  // Emerald Raptor
            case RACE_BLOODELF:      return 34795; // Red Hawkstrider
            case RACE_DRAENEI:       return 34406; // Brown Elekk
            default:                 return 0;
        }
    }

    uint32 GetDefaultFlyingMountSpell(Player const* bot)
    {
        return bot->GetTeamId() == TEAM_ALLIANCE ? 32235 : 32243;
    }

    bool IsMountSpellInfo(SpellInfo const* spellInfo)
    {
        return spellInfo && !spellInfo->IsPassive() && spellInfo->HasAura(SPELL_AURA_MOUNTED) &&
            spellInfo->GetMaxDuration() == -1;
    }

    bool IsFlyingMountSpellInfo(SpellInfo const* spellInfo)
    {
        if (!spellInfo || spellInfo->IsPassive() || spellInfo->GetMaxDuration() != -1)
            return false;

        if (spellInfo->HasAura(SPELL_AURA_FLY) ||
            spellInfo->HasAura(SPELL_AURA_MOD_INCREASE_MOUNTED_FLIGHT_SPEED) ||
            spellInfo->HasAura(SPELL_AURA_MOD_FLIGHT_SPEED_ALWAYS))
            return true;

        auto const& entries = AscensionCollectibles::MountWrappers;
        auto itr = std::lower_bound(entries.begin(), entries.end(), spellInfo->Id,
            [](AscensionCollectibles::MountWrapper const& entry, uint32 id) { return entry.SpellId < id; });
        if (itr != entries.end() && itr->SpellId == spellInfo->Id)
        {
            return (itr->Flying150 != 0 || itr->Flying280 != 0 || itr->Flying310 != 0);
        }

        return false;
    }

    // PathGenerator refuses a bot's path with NOPATH once it needs more than MAX_POINT_PATH_LENGTH smooth points (74 of 4 yards, about 300 yards of
    // walking). A winding cave is longer than that long before its end: from the Ragefire Chasm entrance the way to the first boss is some 470 yards
    // and to the last one over 1200, so a bot told to walk there never moved. Ask the navigation mesh for the whole corridor ourselves and return a
    // point on it that PathGenerator can still reach; the next leg continues from there.
    constexpr float ROUTE_STEP_YARDS = 150.0f;

    // A route waypoint already carries the navigation mesh's own height. Looking the ground up again would snap it to whatever floor lies under it in a
    // dungeon with stacked levels (a corridor at -37 became -52 below it) and the point would be off the mesh.
    thread_local bool g_trustGivenZ = false;

    std::optional<G3D::Vector3> RouteSurfacePoint(Player const& bot, dtNavMeshQuery const& query,
        dtPolyRef const* first, dtPolyRef const* last, std::array<float, 3> const& sample)
    {
        std::optional<G3D::Vector3> candidate;
        float closestHeight = std::numeric_limits<float>::infinity();
        for (dtPolyRef const* ref = first; ref <= last; ++ref)
        {
            dtMeshTile const* tile = nullptr;
            dtPoly const* poly = nullptr;
            float meshZ;
            if (dtStatusFailed(query.getAttachedNavMesh()->getTileAndPolyByRef(*ref, &tile, &poly)) ||
                poly->getType() != DT_POLYTYPE_GROUND)
                continue;

            std::array<float, 3> point = sample;
            if (dtStatusFailed(query.getPolyHeight(*ref, sample.data(), &meshZ)))
            {
                // Arathi's funnel can run along a polygon edge without a successful height lookup.
                if (bot.GetMapId() != MAP_ARATHI_BASIN ||
                    dtStatusFailed(query.closestPointOnPoly(*ref, sample.data(), point.data(), nullptr)) ||
                    std::nextafter(sample[0], point[0]) != point[0] ||
                    std::nextafter(sample[2], point[2]) != point[2])
                    continue;

                meshZ = point[1];
            }

            float const offset = std::abs(meshZ - sample[1]);
            if (!(offset < closestHeight))
                continue;
            closestHeight = offset;
            candidate = G3D::Vector3(point[2], point[0], sample[1]);
            if (poly->flags & NAV_GROUND)
            {
                float const surface = bot.GetMap()->GetHeight(bot.GetPhaseMask(), point[2], point[0],
                    meshZ + 1.0f, true, 2.0f);
                if (std::abs(surface - meshZ) >= SAME_POINT_YARDS || !Acore::IsValidMapCoord(point[2], point[0], surface))
                    candidate.reset();
                else
                    candidate->z = surface;
            }
        }
        return candidate;
    }

    bool RouteWaypoints(Player* bot, float gx, float gy, float gz, Movement::PointsArray* waypoints,
        float* routeDistance = nullptr)
    {
        Map* map = bot->GetMap();
        if (!map || bot->CanFly())
            return false;
        dtNavMeshQuery const* query = map->GetMapCollisionData().GetMMapData().GetNavMeshQuery();
        if (!query)
            return false;

        bool const battleground = map->GetId() == MAP_WARSONG_GULCH || map->GetId() == MAP_ARATHI_BASIN;
        bool const ground = battleground && !bot->HasUnitMovementFlag(MOVEMENTFLAG_SWIMMING) &&
            !PlayerTraversal::IsDeepWater(*bot, map->GetLiquidData(bot->GetPhaseMask(), gx, gy, gz,
                bot->GetCollisionHeight(), {}));
        dtQueryFilter filter;
        filter.setIncludeFlags(ground ? NAV_GROUND : NAV_GROUND | NAV_WATER);
        filter.setExcludeFlags(ground ? NAV_GROUND_STEEP | NAV_WATER | NAV_MAGMA | NAV_SLIME : 0);

        // Detour works in (y, z, x) of the world coordinates.
        float const start[3] = { bot->GetPositionY(), bot->GetPositionZ(), bot->GetPositionX() };
        float const end[3] = { gy, gz, gx };
        float const extents[3] = { 5.0f, 20.0f, 5.0f };
        dtPolyRef startRef = 0, endRef = 0;
        float startPt[3], endPt[3];
        if (dtStatusFailed(query->findNearestPoly(start, extents, &filter, &startRef, startPt)) || !startRef)
        {
            if (startedInWater)
                return false;
            ConfigureNavFilter(filter, true);
            if (dtStatusFailed(query->findNearestPoly(start, extents, &filter, &startRef, startPt)) || !startRef)
                return false;
        }
        if (dtStatusFailed(query->findNearestPoly(end, extents, &filter, &endRef, endPt)) || !endRef)
        {
            if (startedInWater)
                return false;
            ConfigureNavFilter(filter, true);
            if (dtStatusFailed(query->findNearestPoly(start, extents, &filter, &startRef, startPt)) || !startRef)
                return false;
            if (dtStatusFailed(query->findNearestPoly(end, extents, &filter, &endRef, endPt)) || !endRef)
                return false;
        }

        constexpr int MAX_POLYS = 1024;
        constexpr int MAX_POINTS = 512;
        dtPolyRef polys[MAX_POLYS];
        int polyCount = 0;
        dtStatus corridor = query->findPath(startRef, endRef, startPt, endPt, &filter, polys, &polyCount, MAX_POLYS);
        dtNavMeshQuery expandedQuery;
        if (dtStatusDetail(corridor, DT_OUT_OF_NODES))
        {
            // Retry only the exhausted search. A distance estimate and its subsequent leg use the same bound.
            int const retryNodeLimit = battleground ? 4096 : 2048;
            if (dtStatusFailed(expandedQuery.init(query->getAttachedNavMesh(), retryNodeLimit)))
                return false;
            query = &expandedQuery;
            corridor = query->findPath(startRef, endRef, startPt, endPt, &filter, polys, &polyCount, MAX_POLYS);
        }
        if (dtStatusFailed(corridor) || dtStatusDetail(corridor, DT_PARTIAL_RESULT | DT_BUFFER_TOO_SMALL | DT_OUT_OF_NODES) ||
            polyCount <= 0 || polys[polyCount - 1] != endRef)
            return false;

        float closestEnd[3];
        bool overPoly = false;
        if (dtStatusFailed(query->closestPointOnPoly(polys[polyCount - 1], endPt, closestEnd, &overPoly)))
            return false;

        float points[MAX_POINTS * 3];
        dtPolyRef pointRefs[MAX_POINTS];
        int pointCount = 0;
        dtStatus const straight = query->findStraightPath(startPt, closestEnd, polys, polyCount,
            points, nullptr, waypoints ? pointRefs : nullptr, &pointCount, MAX_POINTS);
        if (dtStatusFailed(straight) || dtStatusDetail(straight, DT_PARTIAL_RESULT | DT_BUFFER_TOO_SMALL) || pointCount < 2)
            return false;

        if (routeDistance)
        {
            *routeDistance = 0;
            for (int i = 1; i < pointCount; ++i)
            {
                float dx = points[i * 3] - points[(i - 1) * 3];
                float dy = points[i * 3 + 1] - points[(i - 1) * 3 + 1];
                float dz = points[i * 3 + 2] - points[(i - 1) * 3 + 2];
                *routeDistance += std::sqrt(dx * dx + dy * dy + dz * dz);
            }
        }

        if (!waypoints)
            return true;

        dtPolyRef const* const corridorBegin = polys;
        dtPolyRef const* const corridorEnd = polys + polyCount;
        constexpr float steps[] = { ROUTE_STEP_YARDS, ROUTE_STEP_YARDS / 2, ROUTE_STEP_YARDS / 4,
            ROUTE_STEP_YARDS / 8, ROUTE_STEP_YARDS / 16, ROUTE_STEP_YARDS / 32, ROUTE_STEP_YARDS / 64 };
        std::size_t const stepCount = map->GetId() == MAP_ARATHI_BASIN ? std::size(steps) : (battleground ? 5 : 3);
        for (float remaining : std::span(steps).first(stepCount))
        {
            for (int i = 1; i < pointCount; ++i)
            {
                float const* next = &points[3 * i];
                float const* prior = next - 3;
                float const length = std::hypot(next[0] - prior[0], next[1] - prior[1], next[2] - prior[2]);
                if (length < remaining && i + 1 < pointCount)
                {
                    remaining -= length;
                    continue;
                }

                float const t = length > 0.0f ? std::min(1.0f, remaining / length) : 0.0f;
                std::array<float, 3> const sample{ std::lerp(prior[0], next[0], t),
                    std::lerp(prior[1], next[1], t), std::lerp(prior[2], next[2], t) };
                // Funnel heights between corners can lie above or below the actual corridor surface.
                auto const* first = std::find(corridorBegin, corridorEnd, pointRefs[i - 1]);
                auto const* last = std::find(first, corridorEnd, pointRefs[i] ? pointRefs[i] : polys[polyCount - 1]);
                if (last != corridorEnd)
                    if (auto const point = RouteSurfacePoint(*bot, *query, first, last, sample);
                        point && (waypoints->empty() || waypoints->back() != *point))
                        waypoints->push_back(*point);
                break;
            }
        }
        return true;
    }

    NavSplineWindow CurrentSplineWindow(Player const& bot)
    {
        if (!bot.GetMotionMaster()->HasLaunchedPlayerPath())
            return {};

        auto const& spline = *bot.movespline;
        return NavSplineWindow::FromIndices(spline._currentSplineIdx(), spline._Spline().first(),
            spline._Spline().last());
    }

    LocomotionToken IssueLeg(Player* bot, MovementRequest& req, bool resumeStagedDetour)
    {
        float bx = bot->GetPositionX();
        float by = bot->GetPositionY();
        float bz = bot->GetPositionZ();

        float tx = req.x;
        float ty = req.y;
        float tz = req.z;
        bool usedRouteWaypoint = false;

        if (resumeStagedDetour || req.recoveryMode == RecoveryMode::DetourLeft || req.recoveryMode == RecoveryMode::DetourRight)
        {
            tx = req.detourX;
            ty = req.detourY;
            tz = req.detourZ;
        }
        else if (req.recoveryMode == RecoveryMode::Backtrack)
        {
            tx = req.backtrackX;
            ty = req.backtrackY;
            tz = req.backtrackZ;
        }
        else
        {
            float dist = Dist2d(bx, by, req.x, req.y);
            if (dist > LEG_YARDS)
            {
                // Prefer navmesh corridor waypoint first for long legs (>120 yd) instead of
                // guessing a straight-line 2D point that may land inside a wall, cliff, or wrong floor.
                float wx = 0.0f, wy = 0.0f, wz = 0.0f;
                if (RouteWaypoint(bot, req.x, req.y, req.z, wx, wy, wz) && Dist2d(bx, by, wx, wy) > SAME_POINT_YARDS)
                {
                    tx = wx;
                    ty = wy;
                    tz = wz;
                    usedRouteWaypoint = true;
                }
                else
                {
                    float t = LEG_YARDS / dist;
                    tx = bx + (req.x - bx) * t;
                    ty = by + (req.y - by) * t;
                    tz = bz;
                }
            }
        }

        // Token-safe: Issue leg under explicit Navigate MoveMode and carry request generation guard.
        MovementDispatchGuard guard{req.requestGeneration, req.goalId};
        Map* map = bot->FindMap();
        bool const preserveGoalHeight = req.preserveGoalHeight || (map && map->IsDungeon());
        std::optional<G3D::Vector3> stagedVia;
        auto issuePoint = [&](float px, float py, float pz, bool preserveHeight, bool allowStagedDetour)
        {
            bool const previousTrust = g_trustGivenZ;
            g_trustGivenZ = previousTrust || preserveHeight;
            LocomotionToken issued = BotMovement::MoveToInternal(bot, req.owner, px, py, pz, false,
                MoveMode::Navigate, guard, allowStagedDetour ? &stagedVia : nullptr);
            g_trustGivenZ = previousTrust;
            return issued;
        };
        bool const isGoal = tx == req.x && ty == req.y && tz == req.z;
        bool const preserveHeight = isGoal ? preserveGoalHeight : resumeStagedDetour;
        LocomotionToken token = issuePoint(tx, ty, tz, preserveHeight,
            isGoal && !resumeStagedDetour && req.recoveryMode == RecoveryMode::None);
        if (!token.IsValid() && !resumeStagedDetour && req.recoveryMode == RecoveryMode::None && !isGoal)
        {
            // The leg point is a straight-line guess towards the goal. In a cave or a corridor it lies inside rock, has no path, and the first leg
            // used to fail for good (an auto-dungeon tank stood at the entrance because of it). Ask for the path to the goal itself instead: the
            // navigation mesh finds the way, and the next leg continues from wherever that path ends.
            tx = req.x;
            ty = req.y;
            tz = req.z;
            token = issuePoint(tx, ty, tz, preserveGoalHeight, true);
        }
        if (!token.IsValid() && !resumeStagedDetour && req.recoveryMode == RecoveryMode::None)
        {
            Movement::PointsArray waypoints;
            RouteWaypoints(bot, req.x, req.y, req.z, &waypoints);
            for (auto const& point : waypoints)
            {
                if (Dist2d(bx, by, point.x, point.y) <= SAME_POINT_YARDS)
                    continue;
                tx = point.x;
                ty = point.y;
                tz = point.z;
                token = issuePoint(tx, ty, tz, true, true);
                if (token.IsValid())
                    break;
            }
            else if (tx != req.x || ty != req.y)
            {
                tx = req.x;
                ty = req.y;
                tz = req.z;
                token = BotMovement::MoveToInternal(bot, req.owner, tx, ty, tz, /*forceDestination=*/false, MoveMode::Navigate, guard, &failureKind);
            }
        }
        req.lastFailureKind = failureKind;
        if (!token.IsValid())
            return {};

        if (stagedVia)
        {
            req.detourX = tx;
            req.detourY = ty;
            req.detourZ = tz;
            tx = stagedVia->x;
            ty = stagedVia->y;
            req.recoveryMode = RecoveryMode::StagedDetour;
            _stats.detours.fetch_add(1, std::memory_order_relaxed);
        }
        NavigateTransaction::CommitLeg(req, token, tx, ty, NowMs());
        req.legProgress = {};
        NavSplineWindow const window = CurrentSplineWindow(*bot);
        req.legProgress.Observe(bot->movespline->GetId(), window.segment, bot->movespline->timePassed());
        if (req.recoveryMode == RecoveryMode::Backtrack)
            req.backtrackCommandId = token.commandId;

        return token;
    }
}

namespace BotMovement
{
    // =========================================================================
    // Controlled Movement Guard
    // =========================================================================

    bool IsExternallyControlled(Player const* bot)
    {
        if (!bot)
            return false;

        if (bot->IsInFlight() || bot->GetVehicle() || ((Unit const*)bot->m_mover != (Unit const*)bot))
            return true;

        if (bot->HasUnitState(UNIT_STATE_CONFUSED | UNIT_STATE_FLEEING | UNIT_STATE_CHARGING |
                              UNIT_STATE_JUMPING | UNIT_STATE_IN_FLIGHT | UNIT_STATE_POSSESSED |
                              UNIT_STATE_STUNNED | UNIT_STATE_DISTRACTED))
            return true;

        MovementGeneratorType genType = bot->GetMotionMaster()->GetCurrentMovementGeneratorType();
        if (genType == EFFECT_MOTION_TYPE || genType == FLEEING_MOTION_TYPE ||
            genType == TIMED_FLEEING_MOTION_TYPE || genType == CONFUSED_MOTION_TYPE ||
            genType == FLIGHT_MOTION_TYPE)
            return true;

        return false;
    }

    MoveOwner CurrentOwner(Player* bot)
    {
        if (!bot)
            return MoveOwner::None;

        LocomotionShard& shard = LocomotionStateStore::GetShard(bot->GetGUID());
        std::lock_guard<std::mutex> lock(shard.mutex);
        return LocomotionStateStore::CurrentOwnerLocked(shard, bot->GetGUID());
    }

    MoveMode CurrentMode(Player* bot)
    {
        if (!bot)
            return MoveMode::Idle;

        LocomotionShard& shard = LocomotionStateStore::GetShard(bot->GetGUID());
        std::lock_guard<std::mutex> lock(shard.mutex);
        return LocomotionStateStore::CurrentModeLocked(shard, bot->GetGUID());
    }

    LocomotionState CurrentState(Player* bot)
    {
        if (!bot)
            return LocomotionState::Idle;

        LocomotionShard& shard = LocomotionStateStore::GetShard(bot->GetGUID());
        std::lock_guard<std::mutex> lock(shard.mutex);
        return LocomotionStateStore::CurrentStateLocked(shard, bot->GetGUID());
    }

    bool CanClaim(Player* bot, MoveOwner owner)
    {
        if (!bot)
            return false;

        bool isControlled = IsExternallyControlled(bot);
        LocomotionShard& shard = LocomotionStateStore::GetShard(bot->GetGUID());
        std::lock_guard<std::mutex> lock(shard.mutex);
        return LocomotionStateStore::CanClaimLocked(shard, bot->GetGUID(), owner, isControlled);
    }

    std::optional<MovementRequest> GetRequestSnapshot(ObjectGuid botGuid)
    {
        LocomotionShard& shard = LocomotionStateStore::GetShard(botGuid);
        std::lock_guard<std::mutex> lock(shard.mutex);
        return LocomotionStateStore::GetRequestSnapshotLocked(shard, botGuid);
    }

    void ResetRequest(ObjectGuid botGuid)
    {
        LocomotionShard& shard = LocomotionStateStore::GetShard(botGuid);
        std::lock_guard<std::mutex> lock(shard.mutex);
        shard.requests.erase(botGuid);
    }

    MovementStats Stats()
    {
        return _stats.Snapshot();
    }

    std::size_t CachedPathFailures()
    {
        std::size_t count = 0;
        for (LocomotionShard& shard : LocomotionStateStore::GetAllShards())
        {
            std::lock_guard<std::mutex> lock(shard.mutex);
            count += shard.nopathCache.size();
        }
        return count;
    }

    // =========================================================================
    // Arbitrated Locomotion Primitives (Linearized Physical Dispatch & Token-Safe)
    // =========================================================================

    // Why a movement request of the auto-dungeon owner was refused: one line per bot and reason every 5 seconds. A bot that is told to walk and does not
    // gives no other trace, as every refusal below is a silent "return {}".
    static void NoteMoveRefusal(Player* bot, MoveOwner owner, char const* reason, float x, float y)
    {
        if (owner != MoveOwner::AutoDungeon && owner != MoveOwner::Corpse)
            return;
        static std::unordered_map<ObjectGuid, std::pair<std::string, uint32>> last;
        auto& entry = last[bot->GetGUID()];
        uint32 const now = getMSTime();
        std::string const key = Acore::StringFormat("{} {:.0f} {:.0f}", reason, x, y);
        // A corpse run tries several legs and fallbacks per second, most of which fail on the way to one that works: one line per minute and bot is
        // enough, the outcome is logged by the ghost handler itself.
        if (owner == MoveOwner::Corpse ? now - entry.second < 60000 : (entry.first == key && now - entry.second < 5000))
            return;
        entry = { key, now };
        LOG_INFO("module.coa-playerbots", "{}: movement of '{}' refused: {} (goal {:.0f} {:.0f}, now {:.0f} {:.0f} {:.0f}).",
            owner == MoveOwner::Corpse ? "CorpseRun" : "AutoDungeon", bot->GetName(), reason, x, y, bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ());
    }

    LocomotionToken MoveToInternal(Player* bot, MoveOwner owner, float x, float y, float z, bool forceDestination,
        MoveMode executionMode, std::optional<MovementDispatchGuard> guard, std::optional<G3D::Vector3>* stagedVia)
    {
        if (!bot)
            return {};
        if (!bot->IsInWorld() || !bot->FindMap() || bot->IsBeingTeleported())
        {
            bot->GetMotionMaster()->SetPlayerPathResult({PlayerPathRejection::InvalidMap});
            return {};
        }
        if (!Acore::IsValidMapCoord(x, y, z))
        {
            bot->GetMotionMaster()->SetPlayerPathResult({PlayerPathRejection::InvalidCoordinates});
            return {};
        }
        if (forceDestination)
        {
            bot->GetMotionMaster()->SetPlayerPathResult({PlayerPathRejection::InvalidMovementMode,
                PATHFIND_BLANK, -1, "forced destination"});
            return {};
        }

        // A released ghost is not alive, but walking back to its corpse is exactly what it has to do: refusing
        // every move of a dead bot meant no ghost ever reached its body and each came back only on the failsafe.
        if (!bot->IsAlive() && !(owner == MoveOwner::Corpse && bot->HasPlayerFlag(PLAYER_FLAGS_GHOST)))
        {
            setFailure(NavFailureKind::ExternallyControlled);
            return {};
        }

        // An active Auto Shot / Shoot (the auto-repeat slot) is not a cast in progress: it stays set for the whole fight and, counted here, kept every
        // ranged bot from walking anywhere (retreating from a target in its dead zone, following, auto-dungeon legs) while it was on.
        if (bot->IsNonMeleeSpellCast(false, false, /*skipAutorepeat=*/true))
        {
            bot->GetMotionMaster()->SetPlayerPathResult({PlayerPathRejection::InvalidMovementMode,
                PATHFIND_BLANK, -1, "casting"});
            NoteMoveRefusal(bot, owner, "the bot is casting a spell", x, y);
            return {};
        }

        if (IsExternallyControlled(bot))
        {
            bot->GetMotionMaster()->SetPlayerPathResult({PlayerPathRejection::InvalidMovementMode,
                PATHFIND_BLANK, -1, "external movement"});
            NoteMoveRefusal(bot, owner, "the bot is externally controlled (flight, stun, charge, ...)", x, y);
            return {};
        }

        uint32 now = NowMs();
        float startX, startY, startZ;
        bot->GetPosition(startX, startY, startZ);
        bool const swimming = bot->HasUnitMovementFlag(MOVEMENTFLAG_SWIMMING);
        float groundZ = g_trustGivenZ ? z : ResolveGroundZ(bot, x, y, z);
        if (!Acore::IsValidMapCoord(x, y, groundZ) || std::fabs(groundZ - z) >= SAME_POINT_YARDS)
        {
            bot->GetMotionMaster()->SetPlayerPathResult({PlayerPathRejection::InvalidHeight,
                PATHFIND_BLANK, -1, "goal projection changed floor"});
            return {};
        }
        MovementMapContext const map = MapContext(*bot);
        ObjectGuid const groupGuid = bot->GetGroup() ? bot->GetGroup()->GetGUID() : ObjectGuid::Empty;
        LocomotionShard& shard = LocomotionStateStore::GetShard(bot->GetGUID());

        // Step 1: Pre-validation and plan ticket allocation under shard state lock.
        // TRANSACTIONAL: Do NOT commit owner or increment commandId before PathGenerator succeeds!
        uint64 myPlanTicket = 0;
        std::optional<NopathCacheEntry> cachedPoint;
        {
            std::lock_guard<std::mutex> lock(shard.mutex);

            if (!LocomotionStateStore::CanClaimLocked(shard, bot->GetGUID(), owner, false))
            {
                setFailure(NavFailureKind::BlockedByOwner);
                NoteMoveRefusal(bot, owner, "another movement owner holds the bot", x, y);
                return {};
            }

            myPlanTicket = LocomotionStateStore::AllocatePlanTicketLocked(shard, bot->GetGUID(), owner);

            auto it = shard.locomotion.find(bot->GetGUID());
            if (it != shard.locomotion.end())
            {
                BotLocomotionRecord const& rec = it->second;
                // Redundancy check: if already walking to essentially the same point
                if (rec.owner == owner && (rec.mode == executionMode || (rec.mode == MoveMode::Point && executionMode == MoveMode::Navigate)) &&
                    bot->GetMotionMaster()->GetCurrentMovementGeneratorType() == POINT_MOTION_TYPE &&
                    bot->movespline->IsValidatedPlayerPath() && !bot->movespline->Finalized() &&
                    std::fabs(rec.destX - x) <= SAME_POINT_YARDS &&
                    std::fabs(rec.destY - y) <= SAME_POINT_YARDS &&
                    std::fabs(rec.destZ - groundZ) <= SAME_POINT_YARDS)
                {
                    _stats.redundantSkipped.fetch_add(1, std::memory_order_relaxed);
                    return LocomotionToken{bot->GetGUID(), owner, rec.commandId};
                }
            }

            auto cached = shard.nopathCache.find(bot->GetGUID());
            if (executionMode == MoveMode::Point && cached != shard.nopathCache.end() &&
                cached->second.owner == owner && cached->second.map == map && cached->second.groupGuid == groupGuid &&
                cached->second.swimming == swimming &&
                std::fabs(cached->second.startX - startX) <= SAME_POINT_YARDS &&
                std::fabs(cached->second.startY - startY) <= SAME_POINT_YARDS &&
                std::fabs(cached->second.startZ - startZ) <= SAME_POINT_YARDS &&
                std::fabs(cached->second.x - x) <= SAME_POINT_YARDS &&
                std::fabs(cached->second.y - y) <= SAME_POINT_YARDS &&
                std::fabs(cached->second.z - groundZ) <= SAME_POINT_YARDS)
                cachedPoint = cached->second;
        }

        Navigation::Recovery pointRecovery;
        if (cachedPoint)
        {
            pointRecovery = cachedPoint->recovery;
            auto before = pointRecovery.GetStatus();
            if (Navigation::RecheckDynamicObstacle(*bot, pointRecovery, now))
                Navigation::Trace(*bot, before, pointRecovery.GetStatus(), "recorded dynamic obstruction cleared");
            before = pointRecovery.GetStatus();
            bool const ready = pointRecovery.StartRetry(now);
            Navigation::Trace(*bot, before, pointRecovery.GetStatus(),
                ready ? "point request needs fresh validation" : "point request is deferred");
            std::lock_guard<std::mutex> lock(shard.mutex);
            if (!LocomotionStateStore::IsPlanCurrentLocked(shard, bot->GetGUID(), owner, myPlanTicket))
                return {};
            shard.nopathCache[bot->GetGUID()].recovery = pointRecovery;
            if (!ready)
            {
                bot->GetMotionMaster()->SetPlayerPathResult(cachedPoint->refusal);
                return {};
            }
            before = pointRecovery.GetStatus();
            pointRecovery.Planning(false);
            Navigation::Trace(*bot, before, pointRecovery.GetStatus(), "request checked point route");
        }

        // Cross-bot shared no-path corridor check: if multiple nearby bots in the same topology/phase/capability context
        // already confirmed this corridor has no path, skip repeating the expensive PathGenerator query until TTL expires.
        float const startX = bot->GetPositionX();
        float const startY = bot->GetPositionY();
        float const startZ = bot->GetPositionZ();
        SharedNoPathContext const noPathCtx = MakeSharedNoPathContext(bot, startX, startY, startZ);
        if (!bot->CanFly() && !forceDestination &&
            LocomotionStateStore::IsSharedCorridorBlocked(noPathCtx, startX, startY, startZ, x, y, groundZ, now))
        {
            setFailure(NavFailureKind::NoPath);
            _stats.sharedNoPathHits.fetch_add(1, std::memory_order_relaxed);
            NoteMoveRefusal(bot, owner, "no path to this corridor (shared cache)", x, y);
            return {};
        }

        // Step 2: Outside shard state lock AND outside dispatch gate: compute PathGenerator!
        // This ensures unrelated bots sharing the striped dispatch gate are not blocked during pathfinding.
        PathGenerator path(bot);
        std::optional<G3D::Vector3> via;
        PlayerPathResult const pathResult = path.CalculatePlayerPath(x, y, groundZ, stagedVia ? &via : nullptr);

        // Step 3: Handle path result under shard state lock
        if (!pathResult)
        {
            CoaBotPerf::Increment("path_failures");
            setFailure(NavFailureKind::NoPath);
            LocomotionStateStore::RecordSharedCorridorFailure(noPathCtx, startX, startY, startZ, x, y, groundZ, now);
            std::lock_guard<std::mutex> lock(shard.mutex);
            if (!LocomotionStateStore::IsPlanCurrentLocked(shard, bot->GetGUID(), owner, myPlanTicket))
                return {};
            if (executionMode == MoveMode::Point && Navigation::Classify(pathResult) != Navigation::Cause::MovementRestricted)
            {
                auto const before = pointRecovery.GetStatus();
                pointRecovery.Failure(now, pathResult);
                Navigation::Trace(*bot, before, pointRecovery.GetStatus(), pathResult.detail);
                shard.nopathCache[bot->GetGUID()] = {owner, map, x, y, groundZ, startX, startY, startZ, swimming,
                    groupGuid, pathResult, pointRecovery};
            }
            bot->GetMotionMaster()->SetPlayerPathResult(pathResult);
            NoteMoveRefusal(bot, owner, PlayerPathRejectionName(pathResult.rejection), x, y);
            return {};
        }

        if (!bot->CanFly())
        {
            LocomotionStateStore::RecordSharedCorridorSuccess(noPathCtx, startX, startY, startZ, x, y, groundZ);
        }

        // Step 4: Serialize physical MotionMaster dispatch under dispatch gate
        std::lock_guard<std::mutex> dispatchLock(LocomotionStateStore::GetDispatchGate(bot->GetGUID()));
        LocomotionToken token;

        {
            std::lock_guard<std::mutex> lock(shard.mutex);

            if (reusePath && (bot->GetMapId() != sourceMap || bot->GetInstanceId() != sourceInstance ||
                bot->GetPhaseMask() != sourcePhase))
            {
                CoaBotPerf::Increment("path_context_cancelled");
                setFailure(NavFailureKind::ExternallyControlled);
                return {};
            }

            // Revalidate CanClaim in case state changed during PathGenerator calculation
            if (!LocomotionStateStore::CanClaimLocked(shard, bot->GetGUID(), owner, false))
            {
                setFailure(NavFailureKind::BlockedByOwner);
                return {};
            }

            if (!(MapContext(*bot) == map) || bot->IsBeingTeleported())
            {
                bot->GetMotionMaster()->SetPlayerPathResult({bot->GetInstanceId() != map.instanceId ?
                    PlayerPathRejection::InvalidInstance : PlayerPathRejection::InvalidMap});
                return {};
            }

            // Planning ticket epoch check: older plan cannot overwrite newer intent
            if (!LocomotionStateStore::IsPlanCurrentLocked(shard, bot->GetGUID(), owner, myPlanTicket))
            {
                setFailure(NavFailureKind::BlockedByOwner);
                return {};
            }

            // Stale Navigate guard check: validate BEFORE physical commit and command bump!
            if (executionMode == MoveMode::Navigate && guard.has_value())
            {
                auto rItr = shard.requests.find(bot->GetGUID());
                if (rItr == shard.requests.end() ||
                    rItr->second.owner != owner ||
                    rItr->second.requestGeneration != guard->requestGeneration ||
                    rItr->second.goalId != guard->goalId)
                {
                    // Stale request! Zero physical mutation, zero commandId bump.
                    setFailure(NavFailureKind::BlockedByOwner);
                    return {};
                }
            }

        }

        if (!bot->GetMotionMaster()->MovePointAlongPath(uint32(owner), path.TakePath(), pathResult))
        {
            NoteMoveRefusal(bot, owner, "MotionMaster could not launch the checked route", x, y);
            return {};
        }

        if (via)
        {
            x = via->x;
            y = via->y;
            groundZ = via->z;
        }
        if (stagedVia)
            *stagedVia = via;

        {
            std::lock_guard<std::mutex> lock(shard.mutex);
            BotLocomotionRecord& rec = shard.locomotion[bot->GetGUID()];
            rec.commandId++;
            rec.owner = owner;
            rec.destX = x;
            rec.destY = y;
            rec.destZ = groundZ;
            rec.mode = executionMode;
            rec.state = LocomotionState::Moving;
            rec.issuedAtMs = now;
            rec.lastUpdateMs = now;
            token = LocomotionToken{bot->GetGUID(), owner, rec.commandId};

            if (executionMode != MoveMode::Navigate)
            {
                shard.requests.erase(bot->GetGUID());
                rec.pointMap = map;
                rec.pointGroup = groupGuid;
                auto const before = pointRecovery.GetStatus();
                pointRecovery.Launch(now, false);
                Navigation::Trace(*bot, before, pointRecovery.GetStatus(), "approved point spline launched");
                rec.pointNavigation = pointRecovery;
            }
            shard.nopathCache.erase(bot->GetGUID());

            RecordTransitionLocked(shard, bot->GetGUID(), LocomotionState::Planning, LocomotionState::Moving,
                owner, executionMode, (executionMode == MoveMode::Navigate ? "NavigateLegIssued" : "MovePointIssued"),
                x, y, groundZ, now);
        }

        _stats.issued.fetch_add(1, std::memory_order_relaxed);

        return token;
    }

    LocomotionToken MoveTo(Player* bot, MoveOwner owner, float x, float y, float z, bool forceDestination)
    {
        return MoveToInternal(bot, owner, x, y, z, forceDestination, MoveMode::Point);
    }

    NavStatus Navigate(Player* bot, MoveOwner owner, uint64 goalId, float x, float y, float z, float acceptRadius,
        LocomotionToken* outToken, bool allowMount, bool preserveGoalHeight)
    {
        if (!bot || !bot->IsInWorld() || bot->IsBeingTeleported())
            return NavStatus::Blocked;
        if (!Acore::IsValidMapCoord(x, y, z))
        {
            bot->GetMotionMaster()->SetPlayerPathResult({PlayerPathRejection::InvalidCoordinates});
            return NavStatus::Blocked;
        }

        // A released ghost walking back to its corpse (see MoveToInternal).
        if (!bot->IsAlive() && !(owner == MoveOwner::Corpse && bot->HasPlayerFlag(PLAYER_FLAGS_GHOST)))
            return NavStatus::Blocked;

        uint32 now = NowMs();
        float bx = bot->GetPositionX();
        float by = bot->GetPositionY();
        float bz = bot->GetPositionZ();
        float distToGoal = std::hypot(Dist2d(bx, by, x, y), bz - z);
        bool const atGoal = distToGoal <= acceptRadius && std::abs(bz - z) <= SAME_POINT_YARDS;
        MovementMapContext const map = MapContext(*bot);
        ObjectGuid const groupGuid = bot->GetGroup() ? bot->GetGroup()->GetGUID() : ObjectGuid::Empty;

        LocomotionShard& shard = LocomotionStateStore::GetShard(bot->GetGUID());

        // Arrival Check
        if (atGoal)
        {
            if (NavigateTransaction::IsWithin3dArrival(distToGoal, acceptRadius, distZ))
            {
                std::lock_guard<std::mutex> lock(shard.mutex);
                auto rItr = shard.requests.find(bot->GetGUID());
                if (rItr != shard.requests.end() && rItr->second.map == map)
                {
                    std::lock_guard<std::mutex> lock(shard.mutex);
                    auto rItr = shard.requests.find(bot->GetGUID());
                    if (rItr != shard.requests.end())
                    {
                        if (NavigateTransaction::ValidateArrival(rItr->second, owner, goalId, distToGoal, acceptRadius, tokenToRelease, distZ))
                        {
                            shard.requests.erase(rItr);
                        }
                    }
                }

                if (tokenToRelease.IsValid())
                {
                    Release(bot, tokenToRelease);
                    return NavStatus::Arrived;
                }
                else
                {
                    // Stale arrival: request was already superseded by newer goal or cleared.
                    // Do NOT touch any state or MotionMaster!
                    return NavStatus::Superseded;
                }
            }
            else
            {
                // Horizontally within acceptRadius, but on a different vertical floor/bridge/cave level!
                _stats.verticalRejections.fetch_add(1, std::memory_order_relaxed);
            }
        }

        // Step 1: Snapshot and prepare request under shard state lock
        MovementRequest reqCopy;
        uint64 expectedRequestGen = 0;
        uint64 obsoleteCommand = 0;
        bool isNewRequest = false;
        bool ownsLeg = false;

        {
            std::lock_guard<std::mutex> lock(shard.mutex);

            if (!LocomotionStateStore::CanClaimLocked(shard, bot->GetGUID(), owner, false))
            {
                auto rItr = shard.requests.find(bot->GetGUID());
                if (rItr != shard.requests.end() && rItr->second.owner == owner && rItr->second.goalId == goalId)
                {
                    rItr->second.progress.Hold(now);
                    rItr->second.holdReason = NavHoldReason::HigherPriorityOwner;
                    rItr->second.lastFailureKind = NavFailureKind::BlockedByOwner;
                }
                return NavStatus::Blocked;
            }

            auto rItr = shard.requests.find(bot->GetGUID());
            if (rItr == shard.requests.end() || rItr->second.goalId != goalId || rItr->second.owner != owner ||
                !(rItr->second.map == map) || rItr->second.groupGuid != groupGuid ||
                Dist2d(rItr->second.x, rItr->second.y, x, y) > GOAL_MOVED_YARDS ||
                std::abs(rItr->second.z - z) > SAME_POINT_YARDS || rItr->second.preserveGoalHeight != preserveGoalHeight)
            {
                isNewRequest = true;
                expectedRequestGen = LocomotionStateStore::AllocateRequestGenerationLocked(shard, bot->GetGUID());

                MovementRequest& req = shard.requests[bot->GetGUID()];
                req = MovementRequest{};
                req.botGuid = bot->GetGUID();
                req.owner = owner;
                req.map = map;
                req.goalId = goalId;
                req.groupGuid = groupGuid;
                req.requestGeneration = expectedRequestGen;
                req.movementCommandId = 0; // Not issued yet
                req.x = x;
                req.y = y;
                req.z = z;
                req.acceptRadius = acceptRadius;
                req.preserveGoalHeight = preserveGoalHeight;
                req.allowMount = allowMount;
                req.startedAt = now;
                req.lastCallAt = now;
                req.progress.Start(distToGoal, distZ, now);
                req.legs = 0;
                req.lastIssueAt = 0;
                req.legX = 0.0f;
                req.legY = 0.0f;
                req.legZ = 0.0f;
                req.detour = false;
                req.recoveryMode = RecoveryMode::None;
                req.backtrackAttempts = 0;
                req.consecutiveNoPath = 0;
                req.lastFailureKind = NavFailureKind::None;
                req.holdReason = NavHoldReason::None;

                reqCopy = req;
            }
            else
            {
                rItr->second.acceptRadius = acceptRadius;
                rItr->second.allowMount = allowMount;
                rItr->second.holdReason = NavHoldReason::None;
                expectedRequestGen = rItr->second.requestGeneration;
                // If previous first-leg attempt had no path (movementCommandId == 0), retry first leg when cooldown expires
                if (rItr->second.movementCommandId == 0)
                    isNewRequest = true;
                reqCopy = rItr->second;
                rItr->second.lastCallAt = now;
                auto const locomotion = shard.locomotion.find(bot->GetGUID());
                ownsLeg = reqCopy.movementCommandId != 0 && locomotion != shard.locomotion.end() &&
                    locomotion->second.commandId == reqCopy.movementCommandId &&
                    locomotion->second.owner == owner && locomotion->second.mode == MoveMode::Navigate;
            }
            if (!reqCopy.movementCommandId)
            {
                auto const command = shard.locomotion.find(bot->GetGUID());
                if (command != shard.locomotion.end() && command->second.owner == owner &&
                    command->second.mode == MoveMode::Navigate)
                    obsoleteCommand = command->second.commandId;
            }
        }

        auto const save = [&](NavStatus status)
        {
            std::lock_guard<std::mutex> lock(shard.mutex);
            auto request = shard.requests.find(bot->GetGUID());
            if (request == shard.requests.end() ||
                !NavigateTransaction::IsRequestCurrent(request->second, expectedRequestGen, goalId) ||
                request->second.movementCommandId != reqCopy.movementCommandId)
                return NavStatus::Superseded;
            request->second = reqCopy;
            if (outToken && reqCopy.movementCommandId != 0)
                *outToken = {bot->GetGUID(), owner, reqCopy.movementCommandId};
            return status;
        };

        Navigation::Recovery& recovery = reqCopy.navigation;
        auto const trace = [&](Navigation::Status const& before, char const* reason)
        {
            Navigation::Trace(*bot, before, recovery.GetStatus(), reason);
        };
        Navigation::Mode const mode = Navigation::CurrentMode(*bot);
        bool const paused = IsExternallyControlled(bot) || mode == Navigation::Mode::Native ||
            mode == Navigation::Mode::Restricted;
        if (paused || now - reqCopy.lastCallAt > Navigation::Recovery::RetryInterval)
        {
            auto const before = recovery.GetStatus();
            reqCopy.progress.Hold(now);
            recovery.Pause(now, mode);
            trace(before, "movement permission or inactive request");
        }
        reqCopy.lastCallAt = now;
        if (paused)
            return save(NavStatus::Blocked);

        MotionMaster* motion = bot->GetMotionMaster();
        auto const stopPointLeg = [&](uint64 commandId)
        {
            std::lock_guard<std::mutex> dispatch(LocomotionStateStore::GetDispatchGate(bot->GetGUID()));
            {
                std::lock_guard<std::mutex> lock(shard.mutex);
                auto command = shard.locomotion.find(bot->GetGUID());
                auto request = shard.requests.find(bot->GetGUID());
                if (command == shard.locomotion.end() || command->second.commandId != commandId ||
                    command->second.owner != owner || command->second.mode != MoveMode::Navigate ||
                    request == shard.requests.end() || request->second.requestGeneration != expectedRequestGen ||
                    request->second.movementCommandId != reqCopy.movementCommandId)
                    return false;
            }
            if (motion->GetCurrentMovementGeneratorType() == POINT_MOTION_TYPE && motion->HasLaunchedPlayerPath())
                bot->StopMoving();
            return true;
        };
        if (obsoleteCommand && !stopPointLeg(obsoleteCommand))
            return NavStatus::Superseded;

        bool const activeLeg = ownsLeg && motion->GetCurrentMovementGeneratorType() == POINT_MOTION_TYPE &&
            motion->HasLaunchedPlayerPath();
        float const distZ = std::abs(bz - z);
        if (activeLeg)
        {
            auto const before = recovery.GetStatus();
            auto const previousProgress = recovery.LastProgressAt();
            Navigation::Observe(*bot, recovery, now);
            trace(before, "committed spline sample");
            NavSplineWindow const window = CurrentSplineWindow(*bot);
            bool const cursorAdvanced = reqCopy.legProgress.Observe(bot->movespline->GetId(), window.segment,
                bot->movespline->timePassed());
            reqCopy.progress.Update(distToGoal, distZ, now, PROGRESS_RULES,
                cursorAdvanced && recovery.LastProgressAt() != previousProgress);
            if (!recovery.InRecovery())
                return save(NavStatus::Moving);

            if (!stopPointLeg(reqCopy.movementCommandId))
                return NavStatus::Superseded;
        }

        PlayerPathResult const lastPath = motion->GetPlayerPathResult();
        if (ownsLeg && !activeLeg && !lastPath && reqCopy.refusedCommandId != reqCopy.movementCommandId)
        {
            auto const before = recovery.GetStatus();
            reqCopy.refusedCommandId = reqCopy.movementCommandId;
            recovery.Failure(now, lastPath);
            trace(before, lastPath.detail);
        }

        bool const legArrived = ownsLeg && !activeLeg && lastPath && !bot->isMoving() &&
            motion->GetCurrentMovementGeneratorType() != POINT_MOTION_TYPE &&
            Dist2d(bx, by, reqCopy.legX, reqCopy.legY) <= 4.0f;
        bool const resumeStagedDetour = legArrived && reqCopy.recoveryMode == RecoveryMode::StagedDetour;
        if (legArrived)
        {
            auto const before = recovery.GetStatus();
            if (reqCopy.recoveryMode != RecoveryMode::Backtrack)
                recovery.Reset();
            reqCopy.recoveryMode = RecoveryMode::None;
            reqCopy.progress.Rebase(distToGoal, distZ, now);
            trace(before, "reached approved leg");
        }

        if (!isNewRequest && ownsLeg && !legArrived && !recovery.InRecovery())
        {
            if (reqCopy.progress.Update(distToGoal, distZ, now, PROGRESS_RULES) == NavRecovery::None)
                return save(NavStatus::Moving);
            auto const before = recovery.GetStatus();
            recovery.Suspect(now, Navigation::Cause::TemporaryBlock);
            trace(before, "issued leg ended before its destination");
        }

        {
            auto const before = recovery.GetStatus();
            if (Navigation::RecheckDynamicObstacle(*bot, recovery, now))
                trace(before, "recorded dynamic obstruction cleared");
        }

        auto const beforeRetry = recovery.GetStatus();
        if (!recovery.StartRetry(now))
        {
            trace(beforeRetry, "retry budget exhausted");
            if (recovery.Exhausted() && beforeRetry.state != Navigation::State::Unreachable)
                _stats.gaveUp.fetch_add(1, std::memory_order_relaxed);
            return save(recovery.Exhausted() ? NavStatus::Stuck : NavStatus::Moving);
        }
        trace(beforeRetry, "ready to validate new route");

        bool const retry = recovery.InRecovery();
        reqCopy.recoveryMode = RecoveryMode::None;
        if (retry)
        {
            reqCopy.progress.stage = recovery.GetStatus().attempts;
            if (reqCopy.progress.stage == 1)
                _stats.stuckEvents.fetch_add(1, std::memory_order_relaxed);
            _stats.repaths.fetch_add(1, std::memory_order_relaxed);
        }

        if (retry && recovery.GetStatus().attempts == Navigation::Recovery::MaxAttempts &&
            (mode == Navigation::Mode::Walk || mode == Navigation::Mode::Run) &&
            recovery.GetStatus().cause != Navigation::Cause::DynamicObstacle)
        {
            SafePositionHistory history;
            {
                std::lock_guard<std::mutex> lock(shard.mutex);
                auto positions = shard.safeHistories.find(bot->GetGUID());
                if (positions != shard.safeHistories.end())
                    history = positions->second;
            }
            std::optional<SafePosition> best;
            float bestDistance = std::numeric_limits<float>::infinity();
            for (uint32 index = 0; index < 3; ++index)
            {
                auto const candidate = history.FindBacktrackTarget(bx, by, bz, map.mapId, index,
                    map.instanceId, map.phaseMask);
                if (!candidate)
                    break;
                PathGenerator alternative(bot);
                auto const result = alternative.CalculatePlayerGroundPathVia({candidate->x, candidate->y, candidate->z},
                    {x, y, z});
                if (!result)
                    continue;
                auto const& points = alternative.GetPath();
                float length = 0.0f;
                for (std::size_t point = 1; point < points.size(); ++point)
                    length += (points[point] - points[point - 1]).length();
                if (length < bestDistance)
                {
                    best = candidate;
                    bestDistance = length;
                }
            }
            if (best)
            {
                reqCopy.recoveryMode = RecoveryMode::Backtrack;
                reqCopy.backtrackX = best->x;
                reqCopy.backtrackY = best->y;
                reqCopy.backtrackZ = best->z;
                ++reqCopy.backtrackAttempts;
                _stats.backtracks.fetch_add(1, std::memory_order_relaxed);
            }
        }

        bool const alternate = reqCopy.recoveryMode == RecoveryMode::Backtrack;
        auto const beforePlan = recovery.GetStatus();
        recovery.Planning(alternate);
        trace(beforePlan, alternate ? "compare checked return routes" : "plan from committed position");
        uint64 const previousCommand = reqCopy.movementCommandId;
        LocomotionToken const token = IssueLeg(bot, reqCopy, resumeStagedDetour);
        if (!token)
        {
            PlayerPathResult const refusal = motion->GetPlayerPathResult();
            if (refusal)
                return save(NavStatus::Blocked);
            auto const before = recovery.GetStatus();
            recovery.Failure(now, refusal);
            trace(before, refusal.detail);
            if (recovery.Exhausted())
                _stats.gaveUp.fetch_add(1, std::memory_order_relaxed);
            return save(recovery.Exhausted() ? NavStatus::Stuck : NavStatus::Moving);
        }

        auto const beforeLaunch = recovery.GetStatus();
        bool const stagedDetour = reqCopy.recoveryMode == RecoveryMode::StagedDetour;
        recovery.Launch(now, alternate || stagedDetour);
        if (stagedDetour)
            trace(beforeLaunch, "approved staged detour leg launched");
        else if (resumeStagedDetour)
            trace(beforeLaunch, "approved staged detour continuation launched");
        else
            trace(beforeLaunch, "approved leg launched");
        bool committed;
        {
            std::lock_guard<std::mutex> lock(shard.mutex);
            committed = LocomotionStateStore::CommitNavigateLegLocked(shard, bot->GetGUID(), expectedRequestGen,
                goalId, previousCommand, reqCopy, token);
            if (committed && outToken)
                *outToken = token;
        }
        if (!committed)
        {
            Release(bot, token);
            return NavStatus::Superseded;
        }
        return NavStatus::Moving;
    }

    static bool ValidateMovementTarget(Player* bot, Unit* target)
    {
        if (!bot || !target || bot == target)
            return false;

        PlayerPathRejection rejection = PlayerPathRejection::None;
        if (!bot->IsInWorld() || !target->IsInWorld() || bot->IsBeingTeleported() ||
            bot->GetMapId() != target->GetMapId() || !bot->InSamePhase(target->GetPhaseMask()))
            rejection = PlayerPathRejection::InvalidMap;
        else if (!bot->IsInMap(target))
            rejection = PlayerPathRejection::InvalidInstance;
        else if (!bot->IsAlive() || bot->HasUnitFlag(UNIT_FLAG_DISABLE_MOVE) || IsExternallyControlled(bot))
            rejection = PlayerPathRejection::InvalidMovementMode;

        if (rejection != PlayerPathRejection::None)
            bot->GetMotionMaster()->SetPlayerPathResult({rejection});
        return rejection == PlayerPathRejection::None;
    }

    LocomotionToken Follow(Player* bot, MoveOwner owner, Unit* target, float dist, float angle,
        std::optional<float> formationColumnRange)
    {
        if (!ValidateMovementTarget(bot, target))
            return {};

        bool const differentHeight = std::fabs(bot->GetPositionZ() - target->GetPositionZ()) > 5.0f;
        if (Map* map = bot->FindMap(); map && map->IsDungeon() && bot->IsInMap(target)
            && (differentHeight || bot->GetDistance(target) > std::max(60.0f, dist + 10.0f)))
        {
            LocomotionToken token;
            Navigate(bot, owner, target->GetGUID().GetRawValue(), target->GetPositionX(), target->GetPositionY(),
                target->GetPositionZ(), differentHeight ? 3.0f : std::max(3.0f, dist), &token, false);
            return token;
        }

        std::lock_guard<std::mutex> dispatchLock(LocomotionStateStore::GetDispatchGate(bot->GetGUID()));
        LocomotionShard& shard = LocomotionStateStore::GetShard(bot->GetGUID());
        LocomotionToken token;

        {
            std::lock_guard<std::mutex> lock(shard.mutex);

            if (!LocomotionStateStore::CanClaimLocked(shard, bot->GetGUID(), owner, false))
                return {};

            LocomotionStateStore::AdvanceIntentEpochLocked(shard, bot->GetGUID(), owner);

            BotLocomotionRecord& rec = shard.locomotion[bot->GetGUID()];

            // Hysteresis deadzone check: if already following same target within 0.5yd and 0.1 rad
            if (rec.owner == owner && rec.mode == MoveMode::Follow && rec.targetGuid == target->GetGUID() &&
                bot->GetMotionMaster()->GetCurrentMovementGeneratorType() == FOLLOW_MOTION_TYPE &&
                rec.formationColumnRange == formationColumnRange &&
                std::fabs(rec.targetDist - dist) <= 0.5f &&
                std::fabs(std::remainder(rec.targetAngle - angle, float(2.0 * M_PI))) <= 0.1f)
            {
                _stats.redundantSkipped.fetch_add(1, std::memory_order_relaxed);
                return LocomotionToken{bot->GetGUID(), owner, rec.commandId};
            }

            rec.commandId++;
            rec.owner = owner;
            rec.mode = MoveMode::Follow;
            rec.state = LocomotionState::Following;
            rec.targetGuid = target->GetGUID();
            rec.targetDist = dist;
            rec.targetAngle = angle;
            rec.formationColumnRange = formationColumnRange;
            rec.issuedAtMs = NowMs();
            rec.lastUpdateMs = NowMs();
            shard.requests.erase(bot->GetGUID());

            token = LocomotionToken{bot->GetGUID(), owner, rec.commandId};
            RecordTransitionLocked(shard, bot->GetGUID(), LocomotionState::Idle, LocomotionState::Following,
                owner, MoveMode::Follow, "FollowIssued", bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ(), NowMs());
        }

        ClearAuthorizedMovement(bot);
        bot->GetMotionMaster()->MoveFollow(target, dist, angle, MOTION_SLOT_ACTIVE, true, true, true,
            formationColumnRange);
        _stats.issued.fetch_add(1, std::memory_order_relaxed);

        return token;
    }

    LocomotionToken Chase(Player* bot, MoveOwner owner, Unit* target, float minRange, float maxRange, float angle)
    {
        if (!ValidateMovementTarget(bot, target))
            return {};

        bool const differentHeight = std::fabs(bot->GetPositionZ() - target->GetPositionZ()) > 5.0f;
        if (Map* map = bot->FindMap(); map && map->IsDungeon() && bot->IsInMap(target)
            && (differentHeight || bot->GetDistance(target) > std::max(60.0f, maxRange + 10.0f)))
        {
            LocomotionToken token;
            Navigate(bot, owner, target->GetGUID().GetRawValue(), target->GetPositionX(), target->GetPositionY(),
                target->GetPositionZ(), differentHeight ? 3.0f : std::max(3.0f, maxRange), &token, false);
            return token;
        }

        std::lock_guard<std::mutex> dispatchLock(LocomotionStateStore::GetDispatchGate(bot->GetGUID()));
        LocomotionShard& shard = LocomotionStateStore::GetShard(bot->GetGUID());
        LocomotionToken token;

        {
            std::lock_guard<std::mutex> lock(shard.mutex);

            if (!LocomotionStateStore::CanClaimLocked(shard, bot->GetGUID(), owner, false))
                return {};

            LocomotionStateStore::AdvanceIntentEpochLocked(shard, bot->GetGUID(), owner);

            BotLocomotionRecord& rec = shard.locomotion[bot->GetGUID()];

            // Range banding idempotency: check if chase command is effectively identical
            if (rec.owner == owner && rec.mode == MoveMode::Chase &&
                bot->GetMotionMaster()->GetCurrentMovementGeneratorType() == CHASE_MOTION_TYPE &&
                ChaseCommandComparator::IsIdempotent(rec.targetGuid, rec.chaseMinRange, rec.chaseMaxRange, rec.chaseAngle,
                                                     target->GetGUID(), minRange, maxRange, angle))
            {
                _stats.redundantSkipped.fetch_add(1, std::memory_order_relaxed);
                return LocomotionToken{bot->GetGUID(), owner, rec.commandId};
            }

            rec.commandId++;
            rec.owner = owner;
            rec.mode = MoveMode::Chase;
            rec.state = LocomotionState::Chasing;
            rec.targetGuid = target->GetGUID();
            rec.chaseMinRange = minRange;
            rec.chaseMaxRange = maxRange;
            rec.chaseAngle = angle;
            rec.issuedAtMs = NowMs();
            rec.lastUpdateMs = NowMs();
            shard.requests.erase(bot->GetGUID());

            token = LocomotionToken{bot->GetGUID(), owner, rec.commandId};
            RecordTransitionLocked(shard, bot->GetGUID(), LocomotionState::Idle, LocomotionState::Chasing,
                owner, MoveMode::Chase, "ChaseIssued", bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ(), NowMs());
        }

        ClearAuthorizedMovement(bot);

        // MotionMaster::MoveChase dispatch:
        // When range band is present, ALWAYS pass ChaseRange(minRange, maxRange) regardless of angle!
        if (minRange > 0.0f || maxRange > 0.0f)
        {
            std::optional<ChaseAngle> chaseAngle;
            if (angle != 0.0f)
                chaseAngle = ChaseAngle(angle, 0.5f);

            bot->GetMotionMaster()->MoveChase(target, ChaseRange(minRange, maxRange), chaseAngle, true);
        }
        else if (angle != 0.0f)
        {
            bot->GetMotionMaster()->MoveChase(target, {}, ChaseAngle(angle, 0.5f), true);
        }
        else
        {
            bot->GetMotionMaster()->MoveChase(target, {}, {}, true);
        }

        _stats.issued.fetch_add(1, std::memory_order_relaxed);
        return token;
    }

    LocomotionToken MoveForwards(Player* bot, MoveOwner owner, Unit* target, float dist)
    {
        if (!bot || !target)
            return {};

        float angle = target->GetRelativeAngle(bot);
        float x = bot->GetPositionX() + std::cos(angle) * dist;
        float y = bot->GetPositionY() + std::sin(angle) * dist;
        float z = ResolveGroundZ(bot, x, y, bot->GetPositionZ());

        return MoveTo(bot, owner, x, y, z);
    }

    LocomotionToken MoveBackwards(Player* bot, MoveOwner owner, Unit* target, float dist)
    {
        if (!bot || !target)
            return {};

        float angle = target->GetRelativeAngle(bot) + M_PI;
        float x = bot->GetPositionX() + std::cos(angle) * dist;
        float y = bot->GetPositionY() + std::sin(angle) * dist;
        float z = ResolveGroundZ(bot, x, y, bot->GetPositionZ());

        return MoveTo(bot, owner, x, y, z);
    }

    LocomotionToken Hold(Player* bot, MoveOwner owner, uint32 durationMs)
    {
        if (!bot)
            return {};

        std::lock_guard<std::mutex> dispatchLock(LocomotionStateStore::GetDispatchGate(bot->GetGUID()));
        LocomotionShard& shard = LocomotionStateStore::GetShard(bot->GetGUID());
        LocomotionToken token;

        {
            std::lock_guard<std::mutex> lock(shard.mutex);

            if (!LocomotionStateStore::CanClaimLocked(shard, bot->GetGUID(), owner, false))
                return {};

            LocomotionStateStore::AdvanceIntentEpochLocked(shard, bot->GetGUID(), owner);

            BotLocomotionRecord& rec = shard.locomotion[bot->GetGUID()];
            rec.commandId++;
            rec.owner = owner;
            rec.mode = MoveMode::Hold;
            rec.state = LocomotionState::Holding;
            rec.holdUntilMs = NowMs() + durationMs;
            rec.issuedAtMs = NowMs();
            rec.lastUpdateMs = NowMs();
            shard.requests.erase(bot->GetGUID());

            token = LocomotionToken{bot->GetGUID(), owner, rec.commandId};
            RecordTransitionLocked(shard, bot->GetGUID(), LocomotionState::Idle, LocomotionState::Holding,
                owner, MoveMode::Hold, "HoldIssued", bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ(), NowMs());
        }

        ClearAuthorizedMovement(bot);
        return token;
    }

    // =========================================================================
    // Cancellation & Cleanup (Token-Safe & Administrative Force)
    // =========================================================================

    bool Release(Player* bot, LocomotionToken const& token)
    {
        if (!bot || !token.IsValid())
            return false;

        std::lock_guard<std::mutex> dispatchLock(LocomotionStateStore::GetDispatchGate(bot->GetGUID()));
        return ReleaseInternal(bot, token);
    }

    bool Stop(Player* bot, LocomotionToken const& token)
    {
        return Release(bot, token);
    }

    void ForceStopOwner(Player* bot, MoveOwner owner)
    {
        if (!bot)
            return;

        std::lock_guard<std::mutex> dispatchLock(LocomotionStateStore::GetDispatchGate(bot->GetGUID()));
        ForceStopOwnerInternal(bot, owner);
    }

    void ForceReleaseOwner(Player* bot, MoveOwner owner)
    {
        ForceStopOwner(bot, owner);
    }

    // =========================================================================
    // Centralized Mount Controller Implementation
    // =========================================================================

    bool CanMount(Player const* bot, float travelDistance)
    {
        if (!bot || !bot->IsInWorld() || !bot->IsAlive())
            return false;

        bool isDungeon = bot->GetMap() && bot->GetMap()->IsDungeon();
        bool isRaid = bot->GetMap() && bot->GetMap()->IsRaid();
        bool isInWater = bot->IsInWater();
        bool isSwimming = bot->HasUnitMovementFlag(MOVEMENTFLAG_SWIMMING);

        LocomotionShard& shard = LocomotionStateStore::GetShard(bot->GetGUID());
        std::lock_guard<std::mutex> lock(shard.mutex);
        return LocomotionStateStore::CanMountLocked(shard, bot->GetGUID(), travelDistance, NowMs(),
            bot->IsOutdoors(), bot->IsInCombat(), bot->IsNonMeleeSpellCast(false),
            bot->GetLevel(), IsExternallyControlled(bot), isDungeon, isRaid, isInWater, isSwimming);
    }

    bool IsMounted(Player const* bot)
    {
        return bot && bot->IsMounted();
    }

    MountState GetMountState(Player const* bot)
    {
        if (!bot)
            return MountState::Unmounted;

        LocomotionShard& shard = LocomotionStateStore::GetShard(bot->GetGUID());
        std::lock_guard<std::mutex> lock(shard.mutex);
        auto itr = shard.mounts.find(bot->GetGUID());
        return (itr == shard.mounts.end()) ? MountState::Unmounted : itr->second.state;
    }

    uint32 GetPendingMountSpell(Player const* bot)
    {
        if (!bot)
            return 0;

        LocomotionShard& shard = LocomotionStateStore::GetShard(bot->GetGUID());
        std::lock_guard<std::mutex> lock(shard.mutex);
        auto itr = shard.mounts.find(bot->GetGUID());
        return (itr == shard.mounts.end()) ? 0 : itr->second.pendingMountSpellId;
    }

    uint32 SelectMountSpell(Player* bot, bool wantFlying)
    {
        if (!bot)
            return 0;

        LocomotionShard& shard = LocomotionStateStore::GetShard(bot->GetGUID());
        std::lock_guard<std::mutex> lock(shard.mutex);
        BotMountRecord const& mRec = shard.mounts[bot->GetGUID()];

        if (wantFlying)
        {
            uint32 defaultFly = GetDefaultFlyingMountSpell(bot);
            if (defaultFly && bot->HasSpell(defaultFly) && !mRec.knownBadMountSpells.count(defaultFly))
                return defaultFly;

            for (auto const& [spellId, playerSpell] : bot->GetSpellMap())
            {
                if (!playerSpell || playerSpell->State == PLAYERSPELL_REMOVED || !playerSpell->Active)
                    continue;
                if (!bot->HasSpell(spellId) || mRec.knownBadMountSpells.count(spellId))
                    continue;

                SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(spellId);
                if (IsMountSpellInfo(spellInfo) && IsFlyingMountSpellInfo(spellInfo))
                    return spellId;
            }

            return 0;
        }
        else
        {
            uint32 racialSpellId = GetRacialGroundMountSpell(bot->getRace());
            if (racialSpellId && bot->HasSpell(racialSpellId) && !mRec.knownBadMountSpells.count(racialSpellId))
                return racialSpellId;

            for (auto const& [spellId, playerSpell] : bot->GetSpellMap())
            {
                if (!playerSpell || playerSpell->State == PLAYERSPELL_REMOVED || !playerSpell->Active)
                    continue;
                if (!bot->HasSpell(spellId) || mRec.knownBadMountSpells.count(spellId))
                    continue;

                SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(spellId);
                if (IsMountSpellInfo(spellInfo) && !IsFlyingMountSpellInfo(spellInfo))
                    return spellId;
            }

            if (racialSpellId && bot->HasSpell(racialSpellId))
                return racialSpellId;

            return 0;
        }
    }

    bool CanAttemptFlyingMount(Player* bot)
    {
        if (!bot || !CanUseFlyingMount(bot->GetMapId(), bot->GetLevel(),
            uint8(60), bot->GetBaseSkillValue(SKILL_RIDING)))
            return false;
        return SelectMountSpell(bot, true) != 0;
    }

    float GroundRouteDistance(Player* bot, float x, float y, float z)
    {
        if (!bot || !bot->IsInWorld() || !bot->IsAlive())
            return 0;
        float distance = 0;
        RouteWaypoints(bot, x, y, z, nullptr, &distance);
        return distance;
    }

    MountTelemetry GetMountTelemetry(Player const* bot)
    {
        if (!bot)
            return {};
        LocomotionShard& shard = LocomotionStateStore::GetShard(bot->GetGUID());
        std::lock_guard<std::mutex> lock(shard.mutex);
        auto found = shard.mounts.find(bot->GetGUID());
        return found == shard.mounts.end() ? MountTelemetry{} : found->second.telemetry;
    }

    bool RequestMountInternal(Player* bot, MoveOwner owner, float travelDistance, bool wantFlying)
    {
        if (!bot || !bot->IsInWorld() || !bot->IsAlive())
            return false;

        if (IsExternallyControlled(bot))
            return false;

        uint32 now = NowMs();
        LocomotionShard& shard = LocomotionStateStore::GetShard(bot->GetGUID());

        bool isDungeon = bot->GetMap() && bot->GetMap()->IsDungeon();
        bool isRaid = bot->GetMap() && bot->GetMap()->IsRaid();
        bool isInWater = bot->IsInWater();
        bool isSwimming = bot->HasUnitMovementFlag(MOVEMENTFLAG_SWIMMING);

        // Step 1: Pre-validation under shard state lock
        {
            std::lock_guard<std::mutex> lock(shard.mutex);

            auto lItr = shard.locomotion.find(bot->GetGUID());
            if (lItr != shard.locomotion.end())
            {
                // Never mount during Hold!
                if (lItr->second.mode == MoveMode::Hold)
                    return false;
            }

            if (!LocomotionStateStore::CanMountLocked(shard, bot->GetGUID(), travelDistance, now,
                    bot->IsOutdoors(), bot->IsInCombat(), bot->IsNonMeleeSpellCast(false),
                    bot->GetLevel(), false, isDungeon, isRaid, isInWater, isSwimming))
                return false;

            if (!LocomotionStateStore::CanClaimLocked(shard, bot->GetGUID(), owner, false))
                return false;

            BotMountRecord const& mRec = shard.mounts[bot->GetGUID()];
            if (now < mRec.noMountAvailableUntilMs)
                return false;
        }

        // Step 2: Select mount spell BEFORE stopping locomotion!
        // If the bot has no valid mount spell, locomotion must NOT be disrupted.
        if (wantFlying)
        {
            if (!CanAttemptFlyingMount(bot))
                wantFlying = false;
        }

        uint32 spellId = SelectMountSpell(bot, wantFlying);
        if (!spellId)
        {
            std::lock_guard<std::mutex> lock(shard.mutex);
            shard.mounts[bot->GetGUID()].noMountAvailableUntilMs = now + 5000;
            return false;
        }

        uint32 castTime = sSpellMgr->GetSpellInfo(spellId)->CalcCastTime(bot);

        // Step 3: Valid mount spell is resolved -- stop active movement under this owner so cast succeeds.
        ForceStopOwnerInternal(bot, owner);
        if (bot->isMoving())
            return false;

        // Step 4: Record state under shard lock
        {
            std::lock_guard<std::mutex> lock(shard.mutex);
            BotMountRecord& mRec = shard.mounts[bot->GetGUID()];
            mRec.pendingMountSpellId = spellId;
            mRec.state = MountState::MountCasting;
            mRec.mountCastStartedAt = now;
            mRec.mountOwner = owner;
            mRec.mountGeneration++;
            mRec.castingGeneration = mRec.mountGeneration;
            ++mRec.telemetry.attempts;
            mRec.telemetry.attemptAt = getMSTime();
            mRec.telemetry.spell = spellId;
            mRec.telemetry.castTime = castTime;
            _stats.mountAttempts.fetch_add(1, std::memory_order_relaxed);
        }

        // Step 5: OUTSIDE shard lock: Cast Spell
        SpellCastResult result = bot->CastSpell(bot, spellId, false);
        {
            std::lock_guard<std::mutex> lock(shard.mutex);
            shard.mounts[bot->GetGUID()].telemetry.result = uint32(result);
        }
        if (result == SPELL_CAST_OK)
        {
            return true;
        }

        // Cast failed immediately: apply failure backoff cooldown (1500ms)
        {
            std::lock_guard<std::mutex> lock(shard.mutex);
            BotMountRecord& mRec = shard.mounts[bot->GetGUID()];
            MountStateMachine::TransitionCastFailed(mRec, now, MOUNT_FAIL_BACKOFF_MS);

            if (spellId != GetRacialGroundMountSpell(bot->getRace()) && spellId != GetDefaultFlyingMountSpell(bot))
            {
                if (result != SPELL_FAILED_ONLY_OUTDOORS && result != SPELL_FAILED_MOVING &&
                    result != SPELL_FAILED_SPELL_IN_PROGRESS && result != SPELL_FAILED_NOT_HERE)
                {
                    mRec.knownBadMountSpells.insert(spellId);
                }
            }
        }

        return false;
    }

    bool RequestMount(Player* bot, MoveOwner owner, float travelDistance, bool wantFlying)
    {
        if (!bot)
            return false;
        std::lock_guard<std::mutex> dispatchLock(LocomotionStateStore::GetDispatchGate(bot->GetGUID()));
        return RequestMountInternal(bot, owner, travelDistance, wantFlying);
    }

    void RequestDismountInternal(Player* bot, MoveOwner owner, DismountReason reason)
    {
        if (!bot)
            return;
        // Mechanics' native combat form uses a mounted aura. It is not a travel
        // mount: stripping it tears down Mechsuit and forces endless rebuilds.
        if (bot->IsInTinkerMechsuit())
            return;

        LocomotionShard& shard = LocomotionStateStore::GetShard(bot->GetGUID());
        MountTransitionResult trans;

        {
            std::lock_guard<std::mutex> lock(shard.mutex);
            BotMountRecord& mRec = shard.mounts[bot->GetGUID()];
            trans = MountStateMachine::TransitionDismount(mRec, NowMs());
            mRec.lastDismountReason = reason;

            RecordTransitionLocked(shard, bot->GetGUID(), LocomotionState::Moving, LocomotionState::Idle, owner, MoveMode::Idle,
                DismountReasonName(reason), bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ(), NowMs());
        }

        if (trans.interruptedSpellId != 0)
            bot->InterruptNonMeleeSpells(false);

        if (trans.shouldDismount || bot->IsMounted())
        {
            bot->RemoveAurasByType(SPELL_AURA_MOUNTED);
            _stats.dismounts.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void RequestDismount(Player* bot, MoveOwner owner, DismountReason reason)
    {
        if (!bot)
            return;
        std::lock_guard<std::mutex> dispatchLock(LocomotionStateStore::GetDispatchGate(bot->GetGUID()));
        RequestDismountInternal(bot, owner, reason);
    }

    void SetLeaderMountPreference(Player* bot, DesiredMountState pref)
    {
        if (!bot)
            return;

        LocomotionShard& shard = LocomotionStateStore::GetShard(bot->GetGUID());
        std::lock_guard<std::mutex> lock(shard.mutex);
        BotMountRecord& mRec = shard.mounts[bot->GetGUID()];
        if (mRec.leaderDesiredState != pref)
        {
            mRec.leaderDesiredState = pref;
            mRec.leaderStateObservedAt = NowMs();
        }
    }

    void TryMatchLeaderMountState(Player* bot)
    {
        if (!bot || !bot->IsInWorld() || !bot->IsAlive())
            return;

        Group* group = bot->GetGroup();
        if (!group)
        {
            SetLeaderMountPreference(bot, DesiredMountState::None);
            return;
        }

        ObjectGuid leaderGuid = group->GetLeaderGUID();
        if (leaderGuid.IsEmpty() || leaderGuid == bot->GetGUID())
        {
            SetLeaderMountPreference(bot, DesiredMountState::None);
            return;
        }

        Player* leader = ObjectAccessor::FindPlayer(leaderGuid);
        if (!leader || !leader->IsInWorld() || leader->GetMapId() != bot->GetMapId())
        {
            SetLeaderMountPreference(bot, DesiredMountState::None);
            return;
        }

        if (leader->IsFlying() || leader->HasAuraType(SPELL_AURA_MOD_INCREASE_MOUNTED_FLIGHT_SPEED))
        {
            SetLeaderMountPreference(bot, DesiredMountState::PreferFlying);
        }
        else if (leader->IsMounted())
        {
            SetLeaderMountPreference(bot, DesiredMountState::PreferGround);
        }
        else
        {
            SetLeaderMountPreference(bot, DesiredMountState::PreferUnmounted);
        }
    }

    void ResolveMountCast(Player* bot)
    {
        if (!bot)
            return;

        // Serialize mount resolution under per-bot dispatch gate
        std::lock_guard<std::mutex> dispatchLock(LocomotionStateStore::GetDispatchGate(bot->GetGUID()));

        LocomotionShard& shard = LocomotionStateStore::GetShard(bot->GetGUID());
        uint32 now = NowMs();
        bool removeStaleAura = false;

        {
            std::lock_guard<std::mutex> lock(shard.mutex);
            BotMountRecord& mRec = shard.mounts[bot->GetGUID()];

            if (mRec.state == MountState::MountCasting)
            {
                // Mount casts take ~1.5s. If bot is still non-melee casting, wait for it!
                if (bot->IsNonMeleeSpellCast(false))
                    return;

                uint64 castGen = mRec.castingGeneration;
                uint32 justTried = mRec.pendingMountSpellId;
                mRec.pendingMountSpellId = 0;

                // Generation check: if castingGeneration != mountGeneration, cast was cancelled/invalidated!
                if (castGen != mRec.mountGeneration)
                {
                    if (bot->IsMounted())
                    {
                        removeStaleAura = true;
                    }
                    // Do NOT count success, do NOT transition to Mounted!
                }
                else if (bot->IsMounted())
                {
                    mRec.state = bot->CanFly() ? MountState::MountedFlying : MountState::MountedGround;
                    _stats.mountSuccesses.fetch_add(1, std::memory_order_relaxed);
                    ++mRec.telemetry.successes;
                    mRec.telemetry.successAt = getMSTime();
                }
                else
                {
                    // Cast ended without becoming mounted (interrupted or failed)
                    MountStateMachine::TransitionCastFailed(mRec, now, MOUNT_FAIL_BACKOFF_MS);
                    if (!bot->IsInCombat() && !bot->isMoving() &&
                        justTried != GetRacialGroundMountSpell(bot->getRace()) &&
                        justTried != GetDefaultFlyingMountSpell(bot))
                    {
                        mRec.knownBadMountSpells.insert(justTried);
                    }
                }
            }
            else
            {
                // Bot is in Cooldown or Unmounted
                if (bot->IsMounted())
                {
                    // If in Cooldown or from an invalidated generation, strip stale mount aura!
                    if (mRec.state == MountState::Cooldown || (mRec.castingGeneration != 0 && mRec.castingGeneration != mRec.mountGeneration))
                    {
                        removeStaleAura = true;
                    }
                    else if (mRec.state == MountState::Unmounted && now >= mRec.remountCooldownUntilMs)
                    {
                        // Clean external mount sync
                        mRec.state = bot->CanFly() ? MountState::MountedFlying : MountState::MountedGround;
                    }
                }
            }
        }

        if (removeStaleAura && bot->IsMounted() && !bot->IsInTinkerMechsuit())
        {
            bot->RemoveAurasByType(SPELL_AURA_MOUNTED);
        }
    }

    // =========================================================================
    // Watchdog, Backtracking, & Periodic Maintenance
    // =========================================================================

    bool BacktrackToSafePosition(Player* bot, MoveOwner owner)
    {
        if (!bot || !bot->IsInWorld() || !bot->IsAlive())
            return false;

        float bx = bot->GetPositionX();
        float by = bot->GetPositionY();
        float bz = bot->GetPositionZ();
        std::optional<SafePosition> target;
        MotionMaster* motion = bot->GetMotionMaster();
        PlayerPathResult const blocked = motion->GetPlayerPathResult();
        bool const arathi = bot->GetMapId() == MAP_ARATHI_BASIN;
        bool const checkedWaypoints = arathi || bot->GetMapId() == MAP_WARSONG_GULCH;

        LocomotionShard& shard = LocomotionStateStore::GetShard(bot->GetGUID());
        {
            std::lock_guard<std::mutex> lock(shard.mutex);
            MovementMapContext const map = MapContext(*bot);
            target = shard.safeHistories[bot->GetGUID()].FindBacktrackTarget(bx, by, bz, map.mapId, 0,
                map.instanceId, map.phaseMask);
        }

        auto launchWaypoint = [&](G3D::Vector3 const& point)
        {
            if (Dist2d(bx, by, point.x, point.y) <= SAME_POINT_YARDS)
                return false;

            bool const previousTrust = g_trustGivenZ;
            g_trustGivenZ = true;
            std::optional<G3D::Vector3> stagedVia;
            LocomotionToken const step = MoveToInternal(bot, owner, point.x, point.y, point.z, false,
                MoveMode::Point, std::nullopt, &stagedVia);
            g_trustGivenZ = previousTrust;
            return step.IsValid();
        };
        if (target)
        {
            _stats.backtracks.fetch_add(1, std::memory_order_relaxed);
            if (MoveTo(bot, owner, target->x, target->y, target->z, false).IsValid())
                return true;
            if (!checkedWaypoints)
                return false;

            // A recorded position can be around the corner that also blocked the objective route.
            Movement::PointsArray waypoints;
            RouteWaypoints(bot, target->x, target->y, target->z, &waypoints);
            if (std::any_of(waypoints.begin(), waypoints.end(), launchWaypoint))
                return true;
        }

        bool const blockedAtFeet = blocked.segment == 0 &&
            (blocked.obstruction.kind == PlayerPathObstacle::StaticModel ||
                (blocked.rejection == PlayerPathRejection::InvalidHeight && std::string_view(blocked.detail) == "slope or step"));
        if (!arathi || !blockedAtFeet || bot->IsSitState() || bot->IsInWater() || motion->HasLaunchedPlayerPath() ||
            bot->HasUnitMovementFlag(MOVEMENTFLAG_SWIMMING | MOVEMENTFLAG_WATERWALKING))
            return false;

        Map* map = bot->FindMap();
        if (!map)
            return false;
        float const height = bot->GetCollisionHeight();
        float const tolerance = PlayerTraversal::FallSurfaceTolerance;
        float const support = map->GetHeight(bot->GetPhaseMask(), bx, by, bz + tolerance, true, height);
        if (support <= INVALID_HEIGHT || std::abs(support - bz) > tolerance)
            return false;

        // Step clear of a nearby model before the battleground retries the same assignment.
        auto tryExit = [&](G3D::Vector3 point)
        {
            bot->UpdateAllowedPositionZ(point.x, point.y, point.z);
            return launchWaypoint(point);
        };
        G3D::Vector3 const start{bx, by, bz};
        G3D::Vector3 const x{4.0f, 0.0f, 0.0f};
        G3D::Vector3 const y{0.0f, 4.0f, 0.0f};
        for (G3D::Vector3 const& point : {start + x, start - x, start + y, start - y,
            start + x + y, start - x + y, start + x - y, start - x - y})
            if (tryExit(point))
                return true;

        G3D::Vector3 const chord = blocked.obstruction.end - blocked.obstruction.start;
        float const horizontal = std::hypot(chord.x, chord.y);
        if (horizontal > 0.0f)
        {
            G3D::Vector3 const flank{-12.0f * chord.y / horizontal, 12.0f * chord.x / horizontal, 0.0f};
            G3D::Vector3 const center = start + 0.8f * std::min(1.0f, 4.0f / horizontal) * chord;
            if (tryExit(center + flank) || tryExit(center - flank))
                return true;
        }

        motion->SetPlayerPathResult(blocked);
        return false;
    }

    void ApplyMountPolicy(Player* bot, uint32 now)
    {
        if (!bot || !bot->IsInWorld() || !bot->IsAlive())
            return;

        std::lock_guard<std::mutex> dispatchLock(LocomotionStateStore::GetDispatchGate(bot->GetGUID()));
        LocomotionShard& shard = LocomotionStateStore::GetShard(bot->GetGUID());

        bool const canAttemptFlight = CanAttemptFlyingMount(bot);
        MountPolicyDecision decision;
        MoveOwner currentOwner = MoveOwner::None;
        float travelDist = 0.0f;

        {
            std::lock_guard<std::mutex> lock(shard.mutex);
            BotLocomotionRecord const& rec = shard.locomotion[bot->GetGUID()];
            BotMountRecord const& mRec = shard.mounts[bot->GetGUID()];
            currentOwner = rec.owner;

            // Travel distance is strictly tied to an active, matching Navigate request in Navigate mode!
            bool allowMount = true;
            if (rec.mode == MoveMode::Navigate)
            {
                auto reqIt = shard.requests.find(bot->GetGUID());
                if (reqIt != shard.requests.end() && reqIt->second.movementCommandId == rec.commandId)
                {
                    travelDist = Dist2d(bot->GetPositionX(), bot->GetPositionY(), reqIt->second.x, reqIt->second.y);
                    allowMount = reqIt->second.allowMount;
                }
            }

            bool isFollowingLeader = (rec.mode == MoveMode::Follow && bot->GetGroup() != nullptr);
            bool leaderPrefDebounced = (now - mRec.leaderStateObservedAt >= MountStateMachine::LEADER_DEBOUNCE_MS);
            bool isDungeon = bot->GetMap() && bot->GetMap()->IsDungeon();
            bool isRaid = bot->GetMap() && bot->GetMap()->IsRaid();
            bool isInWater = bot->IsInWater();
            bool isSwimming = bot->HasUnitMovementFlag(MOVEMENTFLAG_SWIMMING);

            decision = MountPolicyResolver::Evaluate(
                rec.owner,
                rec.mode,
                travelDist,
                isFollowingLeader,
                mRec.leaderDesiredState,
                leaderPrefDebounced,
                bot->IsOutdoors(),
                bot->IsInCombat(),
                bot->IsNonMeleeSpellCast(false),
                bot->GetLevel(),
                BotMovement::IsExternallyControlled(bot),
                mRec.state,
                mRec.remountCooldownUntilMs,
                now,
                canAttemptFlight,
                bot->IsMounted(),
                isDungeon,
                isRaid,
                isInWater,
                isSwimming,
                allowMount
            );
        }

        if (decision.action == MountAction::Dismount && (bot->IsMounted() || GetMountState(bot) == MountState::MountCasting))
        {
            RequestDismountInternal(bot, currentOwner, decision.dismountReason);
        }
        else if (decision.action == MountAction::MountGround && !bot->IsMounted() && GetMountState(bot) != MountState::MountCasting)
        {
            RequestMountInternal(bot, currentOwner, travelDist, false);
        }
        else if (decision.action == MountAction::MountFlying && !bot->IsMounted() && GetMountState(bot) != MountState::MountCasting)
        {
            RequestMountInternal(bot, currentOwner, travelDist, true);
        }
    }

    void Update(Player* bot, uint32 diff)
    {
        if (!bot || !bot->IsInWorld() || !bot->IsAlive())
            return;

        MotionMaster* motion = bot->GetMotionMaster();
        bool const validatedFall = motion->HasValidatedPlayerFall();
        bool const landed = FinishLandedFall(bot);
        if (landed && !bot->IsAlive())
            return;
        PlayerPathResult const& failedPath = motion->GetPlayerPathResult();
        bool const startHeightRefused = IsStartHeightRefusal(failedPath) || IsStartTerrainRefusal(failedPath);
        bool const recoveredGroundContact = landed && validatedFall && startHeightRefused;
        if (recoveredGroundContact)
            motion->SetPlayerPathResult({});

        uint32 now = NowMs();
        LocomotionShard& shard = LocomotionStateStore::GetShard(bot->GetGUID());

        struct DeferredAction
        {
            enum class Type { None, ClearAuthorized, StopPointRoute, AirborneRecover, GroundContactFall } type = Type::None;
            uint64 expectedCommandId = 0;
            MoveOwner expectedOwner = MoveOwner::None;
            MoveMode expectedMode = MoveMode::Idle;
            LocomotionState expectedState = LocomotionState::Idle;
        } deferred;

        // Update leader preference if in group
        TryMatchLeaderMountState(bot);

        // Step 1: Decision Snapshot under Shard State Lock (ZERO recursive locking!)
        {
            std::lock_guard<std::mutex> lock(shard.mutex);

            // 1. Maintain Mount Cooldown: Cooldown -> Unmounted
            BotMountRecord& mRec = shard.mounts[bot->GetGUID()];
            MountStateMachine::UpdateCooldown(mRec, now);

            BotLocomotionRecord& rec = shard.locomotion[bot->GetGUID()];

            // 2. Hold Expiration Check
            if (rec.state == LocomotionState::Holding && rec.holdUntilMs > 0 && now >= rec.holdUntilMs)
            {
                RecordTransitionLocked(shard, bot->GetGUID(), LocomotionState::Holding, LocomotionState::Idle,
                    rec.owner, MoveMode::Idle, "HoldExpired", bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ(), now);
                rec.state = LocomotionState::Idle;
                rec.owner = MoveOwner::None;
                rec.mode = MoveMode::Idle;
                rec.holdUntilMs = 0;
            }

            // 3. Generator Completion Reconciliation (Mode-aware: Point, Follow, Chase)
            MovementGeneratorType genType = bot->GetMotionMaster()->GetCurrentMovementGeneratorType();
            bool isMoving = bot->isMoving();

            MovementMapContext const map = MapContext(*bot);
            ObjectGuid const group = bot->GetGroup() ? bot->GetGroup()->GetGUID() : ObjectGuid::Empty;
            auto cached = shard.nopathCache.find(bot->GetGUID());
            if (cached != shard.nopathCache.end() && (!(cached->second.map == map) || cached->second.groupGuid != group))
                shard.nopathCache.erase(cached);
            if (auto request = shard.requests.find(bot->GetGUID()); request != shard.requests.end())
            {
                if (!(request->second.map == map) || request->second.groupGuid != group)
                    shard.requests.erase(request);
                else if (recoveredGroundContact && request->second.navigation.GetStatus().cause == Navigation::Cause::InvalidPath)
                    request->second.navigation.Reset();
            }

            if (rec.mode == MoveMode::Point && rec.pointMap == map && rec.pointGroup == group)
            {
                Navigation::Recovery& recovery = rec.pointNavigation;
                auto const before = recovery.GetStatus();
                Navigation::Mode const mode = Navigation::CurrentMode(*bot);
                if (BotMovement::IsExternallyControlled(bot) || mode == Navigation::Mode::Restricted ||
                    mode == Navigation::Mode::Native)
                {
                    recovery.Pause(now, mode);
                    Navigation::Trace(*bot, before, recovery.GetStatus(), "point movement paused by core");
                }
                else
                {
                    PlayerPathResult refusal = motion->GetPlayerPathResult();
                    if (genType == POINT_MOTION_TYPE && motion->HasLaunchedPlayerPath())
                    {
                        Navigation::Observe(*bot, recovery, now);
                        if (recovery.GetStatus().state == Navigation::State::SuspectedStuck)
                        {
                            refusal = {PlayerPathRejection::UnreachableDestination, PATHFIND_NORMAL,
                                recovery.GetStatus().sample.waypoint - 1, "committed point route stopped making progress"};
                            deferred = {DeferredAction::Type::StopPointRoute, rec.commandId, rec.owner, rec.mode, rec.state};
                        }
                    }
                    else if (!refusal && before.state == Navigation::State::Monitoring)
                        recovery.Failure(now, refusal);

                    Navigation::Trace(*bot, before, recovery.GetStatus(), "point sample or traversal refusal");
                    if (!refusal && recovery.InRecovery() && before.state != recovery.GetStatus().state)
                        shard.nopathCache[bot->GetGUID()] = {rec.owner, map, rec.destX, rec.destY, rec.destZ,
                            bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ(),
                            bot->HasUnitMovementFlag(MOVEMENTFLAG_SWIMMING), group, refusal, recovery};
                }
            }
            else
                rec.pointNavigation.Reset();

            MoveOwner oldOwner = rec.owner;
            MoveMode oldMode = rec.mode;
            LocomotionState oldState = rec.state;

            if (GeneratorReconciler::ReconcilePoint(rec, genType, isMoving, now))
            {
                RecordTransitionLocked(shard, bot->GetGUID(), oldState, LocomotionState::Idle,
                    oldOwner, oldMode, "PointArrivedReconciled", bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ(), now);
            }
            else if (GeneratorReconciler::ReconcileFollow(rec, genType, isMoving, now))
            {
                RecordTransitionLocked(shard, bot->GetGUID(), oldState, LocomotionState::Idle,
                    oldOwner, oldMode, "FollowEndedReconciled", bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ(), now);
            }
            else if (GeneratorReconciler::ReconcileChase(rec, genType, isMoving, now))
            {
                RecordTransitionLocked(shard, bot->GetGUID(), oldState, LocomotionState::Idle,
                    oldOwner, oldMode, "ChaseEndedReconciled", bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ(), now);
            }

            // 4. Invariant Check: If internal locomotion state is Idle but MotionMaster has active bot generator
            if (rec.state == LocomotionState::Idle &&
                (genType == POINT_MOTION_TYPE || genType == FOLLOW_MOTION_TYPE || genType == CHASE_MOTION_TYPE))
            {
                deferred.type = DeferredAction::Type::ClearAuthorized;
                deferred.expectedCommandId = rec.commandId;
                deferred.expectedOwner = rec.owner;
                deferred.expectedMode = rec.mode;
                deferred.expectedState = rec.state;
            }
        }

        // Step 2: Safe Position Maintenance & Airborne Watchdog (terrain query OUTSIDE shard lock)
        float bx = bot->GetPositionX();
        float by = bot->GetPositionY();
        float bz = bot->GetPositionZ();
        float groundZ = ResolveGroundZ(bot, bx, by, bz);
        bool wadingGroundContact = false;
        if (startHeightRefused && bot->GetMapId() == MAP_ARATHI_BASIN && !bot->IsSitState() &&
            !bot->IsInWater() && !bot->GetTransport() && !bot->GetVehicle() &&
            bot->movespline->Finalized() && !BotMovement::IsExternallyControlled(bot))
        {
            LiquidData const liquid = bot->GetMap()->GetLiquidData(bot->GetPhaseMask(), bx, by, bz,
                bot->GetCollisionHeight(), {});
            G3D::Vector3 landing;
            if ((liquid.Status == LIQUID_MAP_WATER_WALK || liquid.Status == LIQUID_MAP_IN_WATER) &&
                PlayerTraversal::CheckGroundContactFall(*bot, {bx, by, bz}, landing))
            {
                groundZ = landing.z;
                wadingGroundContact = true;
            }
        }

        {
            std::lock_guard<std::mutex> lock(shard.mutex);
            BotLocomotionRecord const& rec = shard.locomotion[bot->GetGUID()];

            // Safe position candidates: ground-confirmed recovery candidates
            uint32& lastSafe = shard.lastSafeCheck[bot->GetGUID()];
            if (now - lastSafe >= 500)
            {
                lastSafe = now;
                MovementMapContext const context = MapContext(*bot);
                if (!(shard.lastRecordedMap[bot->GetGUID()] == context))
                {
                    shard.safeHistories[bot->GetGUID()].Clear();
                    shard.lastRecordedMap[bot->GetGUID()] = context;
                }

                if (!bot->CanFly() && !bot->IsFlying() && !bot->IsInFlight() &&
                    !bot->IsInWater() && !bot->GetVehicle() && !BotMovement::IsExternallyControlled(bot) &&
                    !bot->IsFalling() && !bot->HasUnitState(UNIT_STATE_JUMPING) &&
                    !wadingGroundContact && std::abs(bz - groundZ) < 2.0f)
                {
                    shard.safeHistories[bot->GetGUID()].Push(bx, by, bz, context.mapId, now,
                        context.instanceId, context.phaseMask);
                }
            }

            // Airborne Watchdog: recover suspended ground bots and completed scripted falls.
            uint32& airTime = shard.airborneMs[bot->GetGUID()];
            if (!bot->CanFly() && !bot->IsInFlight() && !bot->IsInWater() && !bot->GetVehicle())
            {
                float const gap = bz - groundZ;
                bool const falling = bot->IsFalling();
                bool const rejectedStart = IsStartHeightRefusal(failedPath);
                float const height = bot->GetCollisionHeight();
                float const contactLimit = rejectedStart && bot->GetMapId() == MAP_WARSONG_GULCH ?
                    std::max(height, PlayerTraversal::GroundContactFallMaxDrop) : height;
                bool const groundContact = gap <= contactLimit && gap > PlayerTraversal::FallSurfaceTolerance &&
                    (falling || bot->Unit::IsFalling() || (!bot->IsSitState() &&
                        ((gap >= PlayerTraversal::PathEndpointHeightTolerance && rejectedStart) ||
                            IsStartTerrainRefusal(failedPath) || wadingGroundContact)));
                bool const isSuspended = groundContact || gap > PlayerTraversal::GroundContactFallMaxDrop ||
                    (falling && gap > 0.1f);
                bool const splineFinished = bot->movespline->Finalized()
                    && !bot->HasUnitState(UNIT_STATE_JUMPING);
                if (isSuspended && splineFinished && (!bot->isMoving() || falling || groundContact))
                {
                    airTime += diff;
                    if (airTime >= 1500)
                    {
                        deferred.type = groundContact ? DeferredAction::Type::GroundContactFall : DeferredAction::Type::AirborneRecover;
                        deferred.expectedCommandId = rec.commandId;
                        deferred.expectedOwner = rec.owner;
                        if (groundContact)
                            airTime = 0;
                    }
                }
                else
                {
                    airTime = 0;
                }
            }
            else
            {
                airTime = 0;
            }
        }

        // Step 3: Execute Deferred Actions under Dispatch Gate with Generation Revalidation
        if (deferred.type == DeferredAction::Type::ClearAuthorized ||
            deferred.type == DeferredAction::Type::StopPointRoute)
        {
            std::lock_guard<std::mutex> dispatchLock(LocomotionStateStore::GetDispatchGate(bot->GetGUID()));
            bool stillStale = false;
            {
                std::lock_guard<std::mutex> lock(shard.mutex);
                BotLocomotionRecord const& cur = shard.locomotion[bot->GetGUID()];
                if (LocomotionCommandValidator::ValidateDeferredAction(cur, deferred.expectedCommandId,
                        deferred.expectedOwner, deferred.expectedMode, deferred.expectedState))
                {
                    stillStale = true;
                }
            }
            if (stillStale)
            {
                if (deferred.type == DeferredAction::Type::StopPointRoute)
                {
                    Navigation::Mode const mode = Navigation::CurrentMode(*bot);
                    if (mode != Navigation::Mode::Restricted && mode != Navigation::Mode::Native &&
                        bot->GetMotionMaster()->GetCurrentMovementGeneratorType() == POINT_MOTION_TYPE)
                        bot->StopMoving();
                }
                else
                    ClearAuthorizedMovement(bot);
            }
        }
        else if (deferred.type == DeferredAction::Type::GroundContactFall ||
            deferred.type == DeferredAction::Type::AirborneRecover)
        {
            std::lock_guard<std::mutex> dispatchLock(LocomotionStateStore::GetDispatchGate(bot->GetGUID()));
            bool stillAirborne = false;
            {
                std::lock_guard<std::mutex> lock(shard.mutex);
                BotLocomotionRecord const& cur = shard.locomotion[bot->GetGUID()];
                if (cur.commandId == deferred.expectedCommandId)
                    stillAirborne = true;
            }
            if (stillAirborne && deferred.type == DeferredAction::Type::GroundContactFall)
            {
                if (bot->IsMounted() && startHeightRefused && !bot->IsSitState() && !IsExternallyControlled(bot) &&
                    !bot->IsMovementPreventedByCasting() && !bot->GetTransport())
                {
                    // The native fall requires a dismount. Confirm support and clearance before changing mount state.
                    G3D::Vector3 landing;
                    if (PlayerTraversal::CheckGroundContactFall(*bot, {bx, by, bz}, landing))
                        RequestDismountInternal(bot, deferred.expectedOwner, DismountReason::Obstacle);
                }
                PlayerPathResult const result = motion->MovePlayerGroundContactFall();
                if (!result)
                    LOG_DEBUG("movement.playerbots", "Ground contact refused for {} reason={} detail={}", bot->GetGUID().ToString(),
                        PlayerPathRejectionName(result.rejection), result.detail);
            }
            else if (stillAirborne)
            {
                ClearAuthorizedMovement(bot);
                motion->MoveFall();
            }
        }

        // Step 4: Resolve any pending mount cast
        ResolveMountCast(bot);

        // Step 5: Evaluate and apply mount policy atomically under serialized dispatch gate
        ApplyMountPolicy(bot, now);
    }

    Navigation::Status GetFollowRecovery(Player const* bot, MoveOwner owner, ObjectGuid target)
    {
        if (!bot)
            return {};
        LocomotionShard& shard = LocomotionStateStore::GetShard(bot->GetGUID());
        std::lock_guard<std::mutex> lock(shard.mutex);
        auto command = shard.locomotion.find(bot->GetGUID());
        if (command == shard.locomotion.end() || command->second.owner != owner ||
            command->second.mode != MoveMode::Follow || command->second.targetGuid != target)
            return {};
        return Navigation::TargetedStatus(*bot, target.GetRawValue());
    }

    std::string Describe(Player* bot)
    {
        if (!bot)
            return "Null bot";

        LocomotionShard& shard = LocomotionStateStore::GetShard(bot->GetGUID());
        std::lock_guard<std::mutex> lock(shard.mutex);
        auto lItr = shard.locomotion.find(bot->GetGUID());
        auto mItr = shard.mounts.find(bot->GetGUID());
        auto rItr = shard.requests.find(bot->GetGUID());

        uint32 now = static_cast<uint32>(GameTime::GetGameTimeMS().count());
        uint64 cmdId = lItr != shard.locomotion.end() ? lItr->second.commandId : 0;
        MoveOwner owner = lItr != shard.locomotion.end() ? lItr->second.owner : MoveOwner::None;
        MoveMode mode = lItr != shard.locomotion.end() ? lItr->second.mode : MoveMode::Idle;
        LocomotionState state = lItr != shard.locomotion.end() ? lItr->second.state : LocomotionState::Idle;
        MountState mState = mItr != shard.mounts.end() ? mItr->second.state : (bot->IsMounted() ? MountState::MountedGround : MountState::Unmounted);
        uint32 pendingSpell = mItr != shard.mounts.end() ? mItr->second.pendingMountSpellId : 0;
        uint32 cooldownLeft = (mItr != shard.mounts.end() && mItr->second.remountCooldownUntilMs > now) ? (mItr->second.remountCooldownUntilMs - now) : 0;
        DismountReason dReason = mItr != shard.mounts.end() ? mItr->second.lastDismountReason : DismountReason::Manual;
        uint64 navGoal = rItr != shard.requests.end() ? rItr->second.goalId : 0;
        uint8 navStage = rItr != shard.requests.end() ? rItr->second.progress.stage : 0;
        uint32 btAttempts = rItr != shard.requests.end() ? rItr->second.backtrackAttempts : 0;
        PlayerPathResult const result = bot->GetMotionMaster()->GetPlayerPathResult();
        NavSplineWindow const window = CurrentSplineWindow(*bot);
        Navigation::Status recovery = Navigation::TargetedStatus(*bot);
        if (mode == MoveMode::Navigate && rItr != shard.requests.end())
            recovery = rItr->second.navigation.GetStatus();
        else if (mode == MoveMode::Point)
            recovery = lItr->second.pointNavigation.GetStatus();
        else if (mode == MoveMode::Idle)
        {
            if (auto const cached = shard.nopathCache.find(bot->GetGUID()); cached != shard.nopathCache.end())
                recovery = cached->second.recovery.GetStatus();
        }

        return Acore::StringFormat(
            "cmdId={} owner={} mode={} state={} gen={} extCtrl={} target={} ranges=[{:.1f}, {:.1f}, ang={:.2f}] "
            "mountState={} pendingSpell={} cdLeft={}ms dismountReason={} navGoal={} navStage={} btAttempts={} "
            "pathResult={} pathType={} pathSegment={} pathDetail='{}' splineActive={} "
            "splineId={} splineSegment={} nextWaypoint={} lookaheadWaypoint={} splineElapsedMs={} "
            "recovery={} cause={} retries={} waypointDistance={:.2f} deviation={:.2f} movementMode={}",
            cmdId, MoveOwnerName(owner), MoveModeName(mode), LocomotionStateName(state),
            uint32(bot->GetMotionMaster()->GetCurrentMovementGeneratorType()),
            IsExternallyControlled(bot),
            (lItr != shard.locomotion.end() && !lItr->second.targetGuid.IsEmpty()) ? lItr->second.targetGuid.ToString() : "none",
            lItr != shard.locomotion.end() ? lItr->second.chaseMinRange : 0.0f,
            lItr != shard.locomotion.end() ? lItr->second.chaseMaxRange : 0.0f,
            lItr != shard.locomotion.end() ? lItr->second.chaseAngle : 0.0f,
            MountStateName(mState), pendingSpell, cooldownLeft, DismountReasonName(dReason),
            navGoal, navStage, btAttempts, PlayerPathRejectionName(result.rejection), uint32(result.pathType),
            result.segment, result.detail, bot->GetMotionMaster()->HasLaunchedPlayerPath(),
            window.segment >= 0 ? bot->movespline->GetId() : 0, window.segment, window.waypoint,
            window.lookahead, window.segment >= 0 ? bot->movespline->timePassed() : 0,
            Navigation::StateName(recovery.state), Navigation::CauseName(recovery.cause), uint32(recovery.attempts),
            recovery.sample.distance, recovery.sample.deviation, uint32(recovery.sample.mode));
    }

    std::string DescribeHistory(Player* bot)
    {
        if (!bot)
            return "Null bot";

        LocomotionShard& shard = LocomotionStateStore::GetShard(bot->GetGUID());
        std::lock_guard<std::mutex> lock(shard.mutex);
        auto itr = shard.histories.find(bot->GetGUID());
        if (itr == shard.histories.end() || itr->second.GetCount() == 0)
            return "No locomotion history";

        std::string out;
        size_t count = std::min<size_t>(itr->second.GetCount(), 8);
        for (size_t i = 0; i < count; ++i)
        {
            TransitionRecord const* rec = itr->second.GetRecent(i);
            if (!rec)
                continue;
            out += Acore::StringFormat("[{}ms] {}->{} owner={} mode={} reason='{}' at ({:.1f}, {:.1f}, {:.1f})\n",
                rec->timeMs, LocomotionStateName(rec->oldState), LocomotionStateName(rec->newState),
                MoveOwnerName(rec->owner), MoveModeName(rec->mode), rec->reason, rec->x, rec->y, rec->z);
        }
        return out;
    }

    void Forget(ObjectGuid botGuid)
    {
        LocomotionShard& shard = LocomotionStateStore::GetShard(botGuid);
        std::lock_guard<std::mutex> lock(shard.mutex);
        shard.locomotion.erase(botGuid);
        shard.mounts.erase(botGuid);
        shard.safeHistories.erase(botGuid);
        shard.lastSafeCheck.erase(botGuid);
        shard.lastRecordedMap.erase(botGuid);
        shard.airborneMs.erase(botGuid);
        shard.histories.erase(botGuid);
        shard.requests.erase(botGuid);
        shard.nopathCache.erase(botGuid);
        shard.nextRequestGen.erase(botGuid);
        shard.activePlanning.erase(botGuid);
        shard.nextPlanTicket.erase(botGuid);
    }

}
