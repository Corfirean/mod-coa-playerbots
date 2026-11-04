#ifndef COA_BATTLEGROUND_POLICY_H
#define COA_BATTLEGROUND_POLICY_H

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace BattlegroundPolicy
{
using Guid = std::uint64_t;
enum class Role
{
    Damage,
    Tank,
    Healer
};
enum class Intent
{
    Attack,
    Defend,
    Escort,
    Intercept,
    Carry,
    Flag,
    Regroup,
    Search,
    Support
};
struct Point
{
    float x = 0, y = 0, z = 0;
};
inline float Distance(Point a, Point b)
{
    return std::hypot(a.x - b.x, a.y - b.y);
}
enum class PreparationPhase
{
    None,
    Preparing,
    Staging,
    Ready,
    Departing
};
inline bool PreparationBuffWindow(unsigned elapsed, int remaining)
{
    return elapsed < 8000 && remaining > 15000;
}
inline Point StagingSlot(Point barrier, Point home, unsigned slot, bool platform)
{
    float length = std::max(1.0f, Distance(barrier, home));
    float dx = Distance(barrier, home) < 1 ? 1 : (home.x - barrier.x) / length;
    float dy = Distance(barrier, home) < 1 ? 0 : (home.y - barrier.y) / length;
    float side = (int(slot % 5) - 2) * (platform ? 1.5f : 2.0f);
    float back = (platform ? 0.0f : 6.0f) + (slot / 5) * (platform ? 1.8f : 2.5f);
    return {barrier.x + dx * back - dy * side, barrier.y + dy * back + dx * side, barrier.z};
}
inline bool TravelMountWanted(bool carrier, bool emergency, bool preparation, float distance)
{
    return !carrier && !emergency && (preparation || distance >= 90.0f);
}
inline bool InsidePreparation(Point player, Point barrier, Point home, bool platform)
{
    if (platform)
        return Distance(player, home) <= 14 && std::abs(player.z - home.z) <= 12;
    return (player.x - barrier.x) * (home.x - barrier.x)
        + (player.y - barrier.y) * (home.y - barrier.y) >= 0;
}
inline bool RecoveryActive(unsigned now, unsigned until)
{
    return until && std::int32_t(now - until) < 0;
}
struct Member
{
    Guid guid = 0;
    Role role = Role::Damage;
    Point position;
};
struct Node
{
    Point position;
    bool friendly = false, contested = false;
    bool pending = false;
};
struct Assignment
{
    Guid guid = 0, anchor = 0;
    Intent intent = Intent::Attack;
    int node = -1;
    unsigned squad = 0;
    Point goal;
    Guid leader = 0;
};
struct Input
{
    unsigned map = 0;
    std::vector<Member> members;
    std::vector<Node> nodes;
    Guid friendlyCarrier = 0, enemyCarrier = 0;
    Point home, enemyHome, center, friendlyFlag, enemyFlag;
    bool flagAvailable = false;
};
struct EventHistory
{
    std::string current;
    std::vector<std::string> recent;
    bool Observe(std::string const& value, unsigned now)
    {
        if (value == current)
            return false;
        current = value;
        if (recent.size() == 32)
            recent.erase(recent.begin());
        recent.push_back(std::to_string(now) + ":" + value);
        return true;
    }
};
enum class InteractionPhase
{
    Idle,
    Approach,
    Waiting,
    Submitted,
    Casting,
    Confirmed,
    Backoff
};
struct Interaction
{
    Guid object = 0;
    InteractionPhase phase = InteractionPhase::Idle;
    unsigned entry = 0, attempts = 0, failures = 0, submittedAt = 0, retryAt = 0, duration = 0;
    void Select(Guid guid, unsigned id)
    {
        if (object == guid)
            return;
        object = guid;
        entry = id;
        phase = InteractionPhase::Approach;
        submittedAt = retryAt = duration = 0;
    }
    bool CanRetry(unsigned now) const
    {
        return !retryAt || std::int32_t(now - retryAt) >= 0;
    }
    void Submit(unsigned now, unsigned castTime)
    {
        ++attempts;
        submittedAt = now;
        duration = castTime + 2000;
        phase = castTime ? InteractionPhase::Casting : InteractionPhase::Submitted;
    }
    bool Expired(unsigned now) const
    {
        return now - submittedAt >= duration;
    }
    void Fail(unsigned now)
    {
        ++failures;
        phase = InteractionPhase::Backoff;
        retryAt = now + 1000;
    }
    void Confirm(unsigned now)
    {
        phase = InteractionPhase::Confirmed;
        retryAt = now + 1000;
    }
};
inline char const* InteractionName(InteractionPhase phase)
{
    static char const* names[] = {"idle", "approach", "waiting", "submitted", "casting", "confirmed", "backoff"};
    return names[unsigned(phase)];
}
inline bool ProtectionHold(Intent intent, float distance, bool liveCarrier)
{
    return intent == Intent::Escort && distance <= 8 && liveCarrier;
}
inline bool ReleaseTeam(bool wasAlive, bool alive, bool wasFinished, bool finished)
{
    return (wasAlive && !alive) || (!wasFinished && finished);
}
inline std::uint64_t TravelGoal(unsigned instance, unsigned squad, bool precise)
{
    return (std::uint64_t(instance) << 32) | ((squad + 1) * 2 + unsigned(precise));
}
inline char const* RecoverySource(bool finished, bool queued, bool spell)
{
    return finished ? "match_end" : queued ? "graveyard" : spell ? "spell" : "unknown";
}
inline bool Enabled(bool enabled, unsigned map, bool arena)
{
    return enabled && !arena && (map == 489 || map == 529 || map == 566);
}
inline unsigned Mix(unsigned value)
{
    value ^= value >> 16;
    value *= 0x7feb352dU;
    value ^= value >> 15;
    value *= 0x846ca68bU;
    return value ^ (value >> 16);
}
inline unsigned Reaction(unsigned seed, unsigned sequence, bool urgent)
{
    return (urgent ? 100 : 250) + Mix(seed ^ sequence) % (urgent ? 151 : 401);
}
inline bool Remember(unsigned now, unsigned seen)
{
    return now - seen <= 5000;
}
inline bool CanUseFlag(bool own, bool dropped)
{
    return !own || dropped;
}
inline bool PursuitExpired(unsigned elapsed, float anchorDistance, bool carrier)
{
    return !carrier && (elapsed >= 8000 || anchorDistance > 40);
}
inline bool Regroup(float health, unsigned allies, unsigned enemies)
{
    return (allies <= 1 && enemies >= 3) || (health < 30 && enemies > allies);
}
inline bool HoldRegroup(bool requested, bool retreating, unsigned elapsed, bool urgent)
{
    return !urgent && (requested || (retreating && elapsed < 8000));
}
inline bool CanSwitch(unsigned elapsed, bool urgent)
{
    return urgent || elapsed >= 8000;
}
inline bool KeepTarget(unsigned elapsed, bool valid, bool urgent)
{
    return valid && !urgent && elapsed < 2000;
}
inline bool UrgentTarget(bool carrier, bool protectedVictim, bool friendlyVictim, float victimHealth)
{
    return carrier || protectedVictim || (friendlyVictim && victimHealth < 30);
}
inline float EnemyScore(float distance, bool carrier, bool lowHealth, bool protectedVictim,
    bool healerVictim, bool escort)
{
    return 60 - distance + (carrier ? 250 : 0) + (lowHealth ? 50 : 0)
        + (protectedVictim ? (escort ? 600 : 140) : 0) + (healerVictim ? (escort ? 500 : 100) : 0);
}
inline bool CanDeliver(unsigned map, bool carrier, bool available, float distance)
{
    return carrier && available && ((map == 489 && distance < 5) || (map == 566 && distance < 8));
}
inline bool EmergencyHeal(bool healer, float health, float distance, bool lineOfSight)
{
    return healer && health < 30 && distance < 35 && lineOfSight;
}
inline Intent RescueIntent(Intent duty, bool retreating)
{
    return retreating ? Intent::Regroup : duty;
}
inline unsigned CombatRetryDelay(bool humanlike)
{
    return humanlike ? 1000 : 90000;
}
inline bool ReleaseStalledTarget(bool humanlike, float targetHealth, bool threatensSelf)
{
    return !threatensSelf && (humanlike || targetHealth >= 99.0f);
}
inline Point Formation(Point goal, Point origin, unsigned seed, float distance)
{
    if (distance <= 12)
        return goal;
    float angle = std::atan2(goal.y - origin.y, goal.x - origin.x);
    float side = (seed & 1U) ? 1.0f : -1.0f;
    float offset = (2 + Mix(seed) % 400 / 100.0f) * std::min(1.0f, (distance - 12) / 18);
    goal.x += std::cos(angle + side * 1.5707963f) * offset;
    goal.y += std::sin(angle + side * 1.5707963f) * offset;
    return goal;
}
inline std::vector<Assignment> Assign(Input const& in)
{
    std::vector<Assignment> out;
    auto remaining = in.members;
    auto assign = [&](Intent intent, Point goal, unsigned count, Role preference, Guid anchor, int node)
    {
        unsigned squad = unsigned(out.size() + 1);
        unsigned first = unsigned(out.size());
        for (unsigned n = 0; n < count && !remaining.empty(); ++n)
        {
            auto best = std::min_element(remaining.begin(), remaining.end(), [&](Member const& a, Member const& b)
            {
                auto cost = [&](Member const& m)
                {
                    return Distance(m.position, goal) + (m.role == preference ? -80.0f : 0.0f)
                        + (intent == Intent::Defend && m.role == Role::Healer ? 200.0f : 0.0f);
                };
                return cost(a) < cost(b);
            });
            out.push_back({best->guid, anchor, intent, node, squad, goal});
            remaining.erase(best);
            preference = Role::Damage;
        }
        for (unsigned i = first; i < out.size(); ++i)
            out[i].leader = out[first].guid;
    };
    if (in.friendlyCarrier)
    {
        auto carrier = std::find_if(remaining.begin(), remaining.end(), [&](Member const& m)
        {
            return m.guid == in.friendlyCarrier;
        });
        if (carrier != remaining.end())
        {
            Point goal = in.home;
            int node = -1;
            if (in.map == 566)
            {
                float closest = 1e9f;
                goal = carrier->position;
                for (unsigned i = 0; i < in.nodes.size(); ++i)
                    if (in.nodes[i].friendly && Distance(carrier->position, in.nodes[i].position) < closest)
                    {
                        closest = Distance(carrier->position, in.nodes[i].position);
                        goal = in.nodes[i].position;
                        node = int(i);
                    }
            }
            out.push_back({carrier->guid, carrier->guid, Intent::Carry, node, 0, goal});
            remaining.erase(carrier);
        }
        assign(Intent::Escort, in.friendlyFlag, 3, Role::Healer, in.friendlyCarrier, -1);
    }
    if (in.map == 489)
    {
        if (in.enemyCarrier)
            assign(Intent::Intercept, in.enemyFlag, 4, Role::Damage, in.enemyCarrier, -1);
        assign(Intent::Defend, in.home, std::min<unsigned>(2, unsigned(remaining.size())), Role::Tank, 0, -1);
        Point goal = in.enemyHome;
        if (in.friendlyCarrier)
        {
            goal = in.home;
            goal.x += (in.center.x - in.home.x) * 0.25f;
            goal.y += (in.center.y - in.home.y) * 0.25f;
        }
        assign(in.friendlyCarrier ? Intent::Support : Intent::Attack, goal,
            unsigned(remaining.size()), Role::Healer, 0, -1);
        return out;
    }
    for (unsigned i = 0; i < in.nodes.size(); ++i)
        if ((in.nodes[i].friendly || in.nodes[i].pending) && remaining.size() > 3)
            assign(Intent::Defend, in.nodes[i].position, 1, Role::Tank, 0, int(i));
    bool owned = std::any_of(in.nodes.begin(), in.nodes.end(), [](Node const& n) { return n.friendly; });
    if (in.map == 566 && owned && in.enemyCarrier)
        assign(Intent::Intercept, in.enemyFlag, std::min<unsigned>(4, unsigned(remaining.size()) / 2),
            Role::Healer, in.enemyCarrier, -1);
    if (in.map == 566 && owned && in.flagAvailable)
        assign(Intent::Flag, in.center, std::min<unsigned>(4, unsigned(remaining.size()) / 2), Role::Damage, 0, -1);
    std::vector<unsigned> loads(in.nodes.size());
    while (!remaining.empty() && !in.nodes.empty())
    {
        unsigned best = 0;
        float score = 1e9f;
        for (unsigned i = 0; i < in.nodes.size(); ++i)
        {
            bool assaultAvailable = std::any_of(in.nodes.begin(), in.nodes.end(), [](Node const& node)
                { return !node.friendly && !node.pending; });
            if (assaultAvailable && (in.nodes[i].friendly || in.nodes[i].pending))
                continue;
            float candidate = Distance(remaining.front().position, in.nodes[i].position) + loads[i] * 160
                + (in.nodes[i].friendly ? 400 : 0) - (in.nodes[i].contested ? 100 : 0);
            if (candidate < score)
            {
                score = candidate;
                best = i;
            }
        }
        unsigned count = std::min<unsigned>(5, unsigned(remaining.size()));
        if (remaining.size() > 5 && remaining.size() < 8)
            count = unsigned(remaining.size()) / 2;
        loads[best] += count;
        Intent intent = in.nodes[best].friendly || in.nodes[best].pending ? Intent::Defend : Intent::Attack;
        assign(intent, in.nodes[best].position, count, Role::Healer, 0, int(best));
    }
    return out;
}
}
#endif
