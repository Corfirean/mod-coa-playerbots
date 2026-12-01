#ifndef COA_BATTLEGROUND_HUMANLIKE_H
#define COA_BATTLEGROUND_HUMANLIKE_H

#include "Common.h"
#include "ObjectGuid.h"
#include <string>

class Player;
class Unit;
class Battleground;
namespace BotBattlegroundHumanlike
{
    bool Active(Player* bot);
    bool Update(Player* bot, uint32 diff);
    void Recover(Player* bot);
    void RecordGraveyardWave(Player* bot, bool completed = false);
    void RecordCapture(Player* bot, Battleground* bg, uint32 count);
    Unit* Target(Player* bot);
    float HealPriority(Player* healer, Player* target);
    void Forget(ObjectGuid guid);
    std::string Snapshot(uint32 guid);
    std::string Recent(uint32 guid);
    std::string InspectPair(uint32 guid, uint32 target);
    std::string InspectDoors(uint32 guid);
}
#endif
