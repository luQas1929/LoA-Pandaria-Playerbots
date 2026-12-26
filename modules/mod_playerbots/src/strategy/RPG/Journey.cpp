/*
 * Released under GNU GPL v2 license, you may redistribute it and/or modify it under version 2 of the License, or (at
 * your option), any later version.
 */

#include "Journey.h"

#include "Config.h"
#include "Creature.h"
#include "DBCEnums.h"
#include "DBCStores.h"
#include "DBCStructure.h"
#include "BotScenario.h"
#include "Event.h"
#include "GameObject.h"
#include "Group.h"
#include "Item.h"
#include "LastMovementValue.h"
#include "Map.h"
#include "MasterFarAwayTrigger.h"
#include "NewRpgBaseAction.h"
#include "NewRpgRoamTransport.h"
#include "ObjectMgr.h"
#include "Player.h"
#include "Playerbots.h"
#include "Spell.h"
#include "Timer.h"
#include "Transport.h"
#include "TravelMgr.h"
#include "TravelToMasterAction.h"

#include <algorithm>
#include <mutex>
#include <unordered_map>

// CheckMountStateAction.cpp / TravelMgr.cpp, forward-declared like the module's other cross-file helpers
bool BotCanUseFlyingMount(Player* bot);
void DismountBot(Player* bot);
bool PlayerbotZoneLevelBracketContains(uint32 zoneId, uint32 level);
void PlayerbotSetRouteToGoalMap(bool on);  // TravelNode.cpp

namespace
{
    constexpr uint32 ZONE_DALARAN = 4395;
    constexpr uint32 MAP_NORTHREND = 571;
    constexpr uint32 ITEM_HEARTHSTONE = 6948;
    constexpr uint32 SPELL_HEARTHSTONE = 8690;

    constexpr uint32 kApartMs = 4 * IN_MILLISECONDS;           // master on another map: wait for loading screens
    constexpr uint32 kStateFreshMs = 60 * IN_MILLISECONDS;     // a journey not driven for longer is over
    constexpr uint32 kMountTryMs = 15 * IN_MILLISECONDS;       // no flying mount after this: go on by land
    constexpr uint32 kNoFlyMs = 60 * IN_MILLISECONDS;
    constexpr uint32 kSameMapMaxMs = 12 * MINUTE * IN_MILLISECONDS;
    constexpr uint32 kCrossMapMaxMs = 30 * MINUTE * IN_MILLISECONDS;
    constexpr uint32 kGiveUpRetryMs = 30 * IN_MILLISECONDS;
    constexpr uint32 kHoldMs = 2 * MINUTE * IN_MILLISECONDS;
    constexpr uint32 kAskAgainMs = 10 * MINUTE * IN_MILLISECONDS;
    constexpr uint32 kSummonExpireMs = 115 * IN_MILLISECONDS;  // MAX_PLAYER_SUMMON_DELAY is 2 minutes
    constexpr float kPortalSight = 40.0f;
    constexpr float kCruiseHeight = 35.0f;
    constexpr float kFlyLeg = 100.0f;

    // The bot's own map thread is the only one that changes its entry; the lock guards the container.
    struct State
    {
        bool active = false;          // on the way to the master
        uint32 startMs = 0;
        uint32 mapMs = 0;             // since when on this map: the time limit is per continent
        uint32 mapId = 0;
        uint32 lastMs = 0;
        WorldPosition dest{};
        uint32 noRoute = 0;           // failed cross-map route searches in a row
        uint32 noRouteMs = 0;
        uint32 graphTries = 0;        // same-map tries of a flight path / elevator route
        uint32 giveUpMs = 0;
        uint32 hearthMs = 0;          // last hearthstone try

        uint32 apartMs = 0;           // since when the master has been on this other map
        uint32 apartMap = 0;
        uint32 apartInstance = 0;

        bool wantsFlight = false;     // MoveFarTo flights
        WorldPosition flightFor{};
        WorldPosition flyDest{};      // the running flight and its landing spot
        WorldPosition landing{};
        bool landingKnown = false;
        uint32 mountTryMs = 0;
        uint32 noFlyMs = 0;
        bool noFlyMount = false;      // ... only because mounting up failed
        bool airborne = false;
        uint32 summonMs = 0;          // an unanswered summon request
        ObjectGuid portal{};          // ritual portal this bot is about to click / has clicked
        uint32 portalMs = 0;
        bool portalClicked = false;
        uint32 holdMs = 0;            // found no route: wait for a summon, search again later
        uint32 doorMs = 0;            // last try to walk into the instance
        uint32 stoneMs = 0;           // last hearthstone cast; kept across journeys
        float bestDist = 0.0f;
        uint32 progressMs = 0;
    };

    std::mutex g_mutex;
    std::unordered_map<ObjectGuid, State> g_states;

    State& StateFor(Player* bot)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        return g_states[bot->GetGUID()];  // node based: the reference survives other insertions
    }

    State* FindState(Player* bot)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto itr = g_states.find(bot->GetGUID());
        return itr == g_states.end() ? nullptr : &itr->second;
    }

    uint32 Now()
    {
        uint32 const now = getMSTime();
        return now ? now : 1;
    }

    bool CfgFallbackTeleport()
    {
        static bool const v = sConfigMgr->GetBoolDefault("AiPlayerbot.TravelToMasterFallbackTeleport", false);
        return v;
    }

    bool CfgLeaveWilderness()
    {
        static bool const v = sConfigMgr->GetBoolDefault("AiPlayerbot.LeaveWilderness", true);
        return v;
    }

    bool IsActive(State const& st)
    {
        return st.active && getMSTimeDiff(st.lastMs, Now()) < kStateFreshMs;
    }

    bool IsDungeonMap(uint32 mapId)
    {
        MapEntry const* entry = sMapStore.LookupEntry(mapId);
        return entry && entry->IsDungeon();
    }

    bool IsPvpMap(uint32 mapId)
    {
        MapEntry const* entry = sMapStore.LookupEntry(mapId);
        return !entry || entry->IsBattlegroundOrArena();
    }

    float Dist2d(Player* bot, WorldPosition const& p)
    {
        return bot->GetExactDist2d(p.GetPositionX(), p.GetPositionY());
    }

    // Nobody can fly inside Dalaran: Krasus' Landing is where one lands and takes off.
    WorldPosition KrasusLanding()
    {
        return WorldPosition(MAP_NORTHREND, 5813.0f, 448.0f, 658.8f, 0.0f);
    }

    // Some of the city's subareas (Runeweaver Square) lack the no-fly flag: a bot taking off there flew through the
    // streets' floor and dropped below the city.
    bool OnDalaranStreets(Player* bot)
    {
        return bot->GetMapId() == MAP_NORTHREND && bot->GetZoneId() == ZONE_DALARAN && bot->GetPositionZ() > 595.0f &&
               bot->GetPositionZ() < 700.0f && bot->GetExactDist2d(5807.0f, 640.0f) < 260.0f &&
               Dist2d(bot, KrasusLanding()) > 45.0f;
    }

    uint32 ZoneAt(Player* bot, WorldPosition const& p)
    {
        return bot->GetMap()->GetZoneId(bot->GetPhaseMask(), p.GetPositionX(), p.GetPositionY(), p.GetPositionZ());
    }

    // Outside an instance's door. ObjectMgr::GetGoBackTrigger finds none for Icecrown Citadel and the Ruby Sanctum
    // (instance_template.parent is 0 here) nor for Naxxramas and the Siege of Orgrimmar (Map.dbc names no entrance map):
    // for those take any exit trigger that leads to the open world.
    AreaTriggerStruct const* InstanceDoor(uint32 instanceMapId)
    {
        if (AreaTriggerStruct const* door = sObjectMgr->GetGoBackTrigger(instanceMapId))
            return door;
        for (uint32 i = 0; i < sAreaTriggerStore.GetNumRows(); ++i)
        {
            AreaTriggerEntry const* trigger = sAreaTriggerStore.LookupEntry(i);
            if (!trigger || trigger->ContinentID != instanceMapId)
                continue;
            AreaTriggerStruct const* door = sObjectMgr->GetAreaTrigger(trigger->ID);
            if (door && !IsDungeonMap(door->target_mapId) && !IsPvpMap(door->target_mapId))
                return door;
        }
        return nullptr;
    }

    // A ritual portal of a group member that still needs this bot's click.
    GameObject* FindGroupPortal(Player* bot, PlayerbotAI* botAI)
    {
        Group* group = bot->GetGroup();
        State& st = StateFor(bot);
        for (ObjectGuid const& guid : botAI->GetAiObjectContext()->GetValue<GuidVector>("nearest game objects")->Get())
        {
            GameObject* go = botAI->GetGameObject(guid);
            if (!go || !go->isSpawned() || go->GetGoType() != GAMEOBJECT_TYPE_SUMMONING_RITUAL ||
                (st.portal == guid && st.portalClicked))
                continue;
            auto const& ritual = go->GetGOInfo()->summoningRitual;
            if (ritual.casterTargetSpell > 1 || go->GetUniqueUseCount() >= ritual.reqParticipants)  // Ritual of Doom kills
                continue;
            Unit* owner = go->GetOwner();
            if (!owner || owner == bot || owner->GetTypeId() != TYPEID_PLAYER ||
                !bot->IsInSameRaidWith(owner->ToPlayer()) || !owner->GetCurrentSpell(CURRENT_CHANNELED_SPELL))
                continue;
            float const dist = bot->GetExactDist(go);
            if (dist > kPortalSight)
                continue;
            // Only the nearest bots go, as many as clicks are missing and one to spare: not the whole raid.
            uint32 nearer = 0;
            for (GroupReference* itr = group->GetFirstMember(); itr; itr = itr->next())
            {
                Player* member = itr->GetSource();
                if (!member || member == bot || member == owner || !member->IsInWorld() || member->GetMap() != bot->GetMap() ||
                    !member->IsAlive() || member->IsInCombat() || !GET_PLAYERBOT_AI(member))
                    continue;
                float const other = member->GetExactDist(go);
                if (other < dist || (other == dist && member->GetGUID() < bot->GetGUID()))
                    ++nearer;
            }
            if (nearer <= ritual.reqParticipants - go->GetUniqueUseCount())
                return go;
        }
        return nullptr;
    }

    // An open spot at (or, when dest is under a roof, near) dest. Every bot gets its own angle, so a raid does not land
    // on one point.
    WorldPosition FindLanding(Player* bot, WorldPosition const& dest)
    {
        Map const* map = bot->GetMap();
        float const x = dest.GetPositionX();
        float const y = dest.GetPositionY();
        float const z = dest.GetPositionZ();
        float const base = float(bot->GetGUID().GetCounter() % 360) * float(M_PI) / 180.0f;
        for (float const radius : {5.0f, 9.0f, 20.0f, 35.0f, 50.0f, 70.0f})
        {
            float const maxStep = radius < 10.0f ? 3.0f : 20.0f;
            for (uint32 i = 0; i < 12; ++i)
            {
                float const angle = base + float(i) * float(M_PI) / 6.0f;
                float const px = x + std::cos(angle) * radius;
                float const py = y + std::sin(angle) * radius;
                float const pz = map->GetHeight(bot->GetPhaseMask(), px, py, z + maxStep, true, 2.0f * maxStep + 1.0f);
                if (pz <= INVALID_HEIGHT || std::fabs(pz - z) > maxStep || map->GetWaterLevel(px, py) > pz + 0.5f)
                    continue;
                if (!map->IsOutdoors(px, py, pz + 1.0f))
                    continue;
                return WorldPosition(dest.GetMapId(), px, py, pz, dest.GetOrientation());
            }
        }
        return dest;
    }
}

namespace Journey
{
    bool Enabled()
    {
        static bool const v = sConfigMgr->GetBoolDefault("AiPlayerbot.TravelToMaster", true);
        return v;
    }

    bool ReplacesSummon(Player* bot)
    {
        return Enabled() && bot && !IsPvpMap(bot->GetMapId());
    }

    Player* MovementMaster(Player* bot, Player* master)
    {
        if (!bot || !master || master == bot)
            return master;

        if (!bot->GetGroup())
        {
            // A bot that was added by a player keeps that player as its master after the group broke up. While it roams
            // it must not copy the player's (missing) mount: it never took off then.
            auto botAI = GET_PLAYERBOT_AI(bot);
            return botAI && botAI->HasStrategy("new rpg", BOT_STATE_NON_COMBAT) ? nullptr : master;
        }

        State const* st = FindState(bot);
        return st && IsActive(*st) ? nullptr : master;
    }

    bool ShouldTravel(Player* bot, Player* master)
    {
        if (!Enabled() || !master || master == bot || !bot->IsAlive() || bot->IsInCombat() || bot->GetVehicle() ||
            bot->IsBeingTeleported())
            return false;

        Group* group = bot->GetGroup();
        if (!group || group->isLFGGroup() || group->isBGGroup() || group->isBFGroup() || group != master->GetGroup())
            return false;

        if (!master->IsInWorld() || master->IsBeingTeleported() || !master->IsAlive() || IsPvpMap(bot->GetMapId()) ||
            IsPvpMap(master->GetMapId()))
            return false;

        auto botAI = GET_PLAYERBOT_AI(bot);
        if (!botAI || !botAI->HasStrategy("follow", BOT_STATE_NON_COMBAT))
            return false;

        State& st = StateFor(bot);
        if (bot->GetMapId() == master->GetMapId() && bot->GetInstanceId() == master->GetInstanceId())
        {
            st.apartMs = 0;
            if (IsDungeonMap(bot->GetMapId()))  // inside an instance the follow action walks
                return false;
            if (IsActive(st))
                return true;
            // A master on a taxi or a ship is on its way somewhere else: decide when it is there.
            if (master->IsInFlight() || master->GetTransport())
                return false;
            return bot->GetExactDist(master) > sPlayerbotAIConfig->sightDistance;
        }

        uint32 const now = Now();
        if (!st.apartMs || st.apartMap != master->GetMapId() || st.apartInstance != master->GetInstanceId())
        {
            st.apartMs = now;
            st.apartMap = master->GetMapId();
            st.apartInstance = master->GetInstanceId();
        }
        return IsActive(st) || getMSTimeDiff(st.apartMs, now) >= kApartMs;
    }

    bool AbortIfUngrouped(Player* bot)
    {
        if (bot->GetGroup())
            return false;
        State* st = FindState(bot);
        if (!st || !st->active)
            return false;
        st->active = false;
        RoamTransport::Forget(bot);
        // Drop a leg towards the former master (follow may have started a long one after the group broke up).
        if (!bot->IsInFlight() && !bot->GetTransport() && !bot->GetVehicle() && bot->isMoving())
            bot->StopMoving();
        if (auto botAI = GET_PLAYERBOT_AI(bot))
            botAI->GetAiObjectContext()->GetValue<LastMovement&>("last movement")->Get().clear();
        return true;
    }

    bool WantsFlight(Player* bot, WorldPosition const& dest, bool groundStuck)
    {
        State* st = FindState(bot);
        bool const chosen = st && st->wantsFlight && st->flightFor == dest;
        if (chosen)
            return true;
        if (!groundStuck || !BotCanUseFlyingMount(bot) || !bot->IsOutdoors() || OnDalaranStreets(bot) ||
            (st && st->noFlyMs && getMSTimeDiff(st->noFlyMs, Now()) < kNoFlyMs))
            return false;
        StartFlight(bot, dest);
        TC_LOG_DEBUG("playerbots", "[JOURNEY] %s takes off, no way by land map=%u (%.1f,%.1f,%.1f)", bot->GetName().c_str(),
                     bot->GetMapId(), bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ());
        return true;
    }

    void StartFlight(Player* bot, WorldPosition const& dest)
    {
        State& st = StateFor(bot);
        st.wantsFlight = true;
        st.flightFor = dest;
    }

    void EndFlight(Player* bot)
    {
        if (State* st = FindState(bot))
            st->wantsFlight = false;
    }

    bool MayFly(Player* bot)
    {
        State const* st = FindState(bot);
        return !st || !IsActive(*st) || st->airborne;
    }

    bool Flying(Player* bot)
    {
        State const* st = FindState(bot);
        return st && st->wantsFlight && bot->IsFlying();
    }
}

bool SummonPendingTrigger::IsActive()
{
    State* st = FindState(bot);
    if (!st || !st->summonMs)
        return false;
    uint32 const waited = getMSTimeDiff(st->summonMs, Now());
    if (waited > kSummonExpireMs)
    {
        st->summonMs = 0;
        return false;
    }
    // 2-5 s to notice the dialog; like for a player there is no accepting while dead or in combat.
    return waited > 2000 + bot->GetGUID().GetCounter() % 3000 && bot->IsAlive() && !bot->IsInCombat() &&
           !bot->IsBeingTeleported();
}

bool GroupPortalTrigger::IsActive()
{
    if (!Journey::Enabled() || !bot->GetGroup() || !bot->IsAlive() || bot->IsInCombat() || bot->IsInFlight() ||
        bot->GetVehicle() || bot->IsBeingTeleported() || !botAI->HasRealPlayerMaster())
        return false;
    return FindGroupPortal(bot, botAI) != nullptr;
}

bool SummonRequestAction::Execute(Event /*event*/)
{
    if (!Journey::Enabled() || !bot->GetGroup())
        return false;
    StateFor(bot).summonMs = Now();
    TC_LOG_DEBUG("playerbots", "[JOURNEY] %s got a summon request", bot->GetName().c_str());
    return true;
}

bool AcceptSummonAction::Execute(Event /*event*/)
{
    State& st = StateFor(bot);
    st.summonMs = 0;
    bot->InterruptNonMeleeSpells(false);
    TC_LOG_DEBUG("playerbots", "[JOURNEY] %s accepts the summon map=%u (%.1f,%.1f,%.1f)", bot->GetName().c_str(),
                 bot->GetMapId(), bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ());
    st.active = st.wantsFlight = st.airborne = false;
    st.apartMs = 0;
    RoamTransport::Forget(bot);
    if (botAI->GetRpgInfo().GetStatus() == RPG_GO_CAMP)
        botAI->GetRpgInfo().ChangeToIdle();
    if (Transport* transport = bot->GetTransport())
        transport->RemovePassenger(bot, true);
    if (!bot->IsInFlight())
        bot->StopMoving();
    AI_VALUE(LastMovement&, "last movement").clear();
    bot->SummonIfPossible(true);
    return true;
}

bool ClickGroupPortalAction::Execute(Event /*event*/)
{
    GameObject* go = bot->GetGroup() ? FindGroupPortal(bot, botAI) : nullptr;
    if (!go)
        return false;

    State& st = StateFor(bot);
    uint32 const now = Now();
    if (st.portal != go->GetGUID())
    {
        st.portal = go->GetGUID();
        st.portalMs = now;
        st.portalClicked = false;
    }
    if (bot->GetExactDist(go) > INTERACTION_DISTANCE - 1.0f)
    {
        if (!bot->isMoving())
            MoveNear(go, INTERACTION_DISTANCE - 2.0f);
        return true;
    }
    if (getMSTimeDiff(st.portalMs, now) < 1000 + bot->GetGUID().GetCounter() % 2000)
        return true;
    if (bot->IsMounted())
        DismountBot(bot);
    bot->StopMoving();
    bot->SetFacingToObject(go);
    st.portalClicked = true;
    TC_LOG_DEBUG("playerbots", "[JOURNEY] %s clicks the portal %u (%u of %u)", bot->GetName().c_str(), go->GetEntry(),
                 go->GetUniqueUseCount() + 1, go->GetGOInfo()->summoningRitual.reqParticipants);
    go->Use(bot);
    return true;
}

bool MasterFarAwayTrigger::IsActive() { return Journey::ShouldTravel(bot, botAI->GetMaster()); }

NewRpgBaseAction::FlyResult NewRpgBaseAction::FlyFarTo(WorldPosition const& dest)
{
    State& st = StateFor(bot);
    uint32 const now = Now();
    Map const* map = bot->GetMap();
    if (dest.GetMapId() != bot->GetMapId() || bot->GetTransport() || bot->GetVehicle())
        return FLY_NOT_POSSIBLE;
    if (st.noFlyMs && getMSTimeDiff(st.noFlyMs, now) < kNoFlyMs &&
        !(st.noFlyMount && bot->HasIncreaseMountedFlightSpeedAura()))
        return FLY_NOT_POSSIBLE;

    if (!st.airborne && OnDalaranStreets(bot))
        return FLY_NOT_POSSIBLE;

    auto noFly = [&](char const* why) -> FlyResult
    {
        TC_LOG_DEBUG("playerbots", "[JOURNEY] %s can't fly: %s map=%u zone=%u (%.1f,%.1f,%.1f)", bot->GetName().c_str(), why,
                     bot->GetMapId(), bot->GetZoneId(), bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ());
        st.noFlyMs = now;
        st.noFlyMount = false;
        st.mountTryMs = 0;
        st.airborne = false;
        return FLY_NOT_POSSIBLE;
    };

    if (!bot->HasIncreaseMountedFlightSpeedAura())
    {
        bool const possible = BotCanUseFlyingMount(bot) && bot->IsOutdoors();
        bool const lost = st.airborne;
        st.airborne = false;
        // Flew into a no-fly area (Argent Tournament): taking off again at its border would only repeat that.
        if (lost && !possible)
            return noFly("flew into a no-fly area");
        if (!possible || bot->IsInCombat())
            return FLY_NOT_POSSIBLE;
        if (bot->IsNonMeleeSpellCasted(true))
            return FLY_ON_THE_WAY;
        if (!st.mountTryMs)
            st.mountTryMs = now;
        else if (getMSTimeDiff(st.mountTryMs, now) > kMountTryMs)
        {
            noFly("no flying mount");
            st.noFlyMount = true;
            return FLY_NOT_POSSIBLE;
        }
        if (bot->IsMounted())
            DismountBot(bot);
        if (bot->isMoving())
            bot->StopMoving();
        // An arrival point (instance exit) can lie a little below the floor, and "check mount state" never mounts there.
        float const floor = bot->GetMapWaterOrGroundLevel(bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ());
        if (bot->GetPositionZ() < floor && floor - bot->GetPositionZ() < 3.0f)
            bot->UpdatePosition(bot->GetPositionX(), bot->GetPositionY(), floor + 0.05f, bot->GetOrientation());
        botAI->DoSpecificAction("check mount state", Event(), true);
        return FLY_ON_THE_WAY;
    }
    st.mountTryMs = 0;
    st.airborne = true;

    if (!(st.flyDest == dest))
    {
        st.flyDest = dest;
        st.landing = dest;
        st.landingKnown = false;
        st.bestDist = FLT_MAX;
        st.progressMs = now;
    }
    // Terrain and buildings around dest are looked up once the bot is near and they are loaded.
    if (!st.landingKnown && Dist2d(bot, dest) < 150.0f)
    {
        st.landing = FindLanding(bot, dest);
        st.landingKnown = true;
        st.bestDist = FLT_MAX;
    }

    float const bx = bot->GetPositionX();
    float const by = bot->GetPositionY();
    float const bz = bot->GetPositionZ();
    float const lx = st.landing.GetPositionX();
    float const ly = st.landing.GetPositionY();
    float const lz = st.landing.GetPositionZ();
    float const d2 = Dist2d(bot, st.landing);
    if (d2 < 3.0f && std::fabs(bz - lz) < 3.0f)
        return FLY_LANDED;

    float const d3 = bot->GetExactDist(lx, ly, lz);
    if (d3 + 5.0f < st.bestDist)
    {
        st.bestDist = d3;
        st.progressMs = now;
    }
    else if (getMSTimeDiff(st.progressMs, now) > 45 * IN_MILLISECONDS)
        return noFly("no progress");

    if (IsWaitingForLastMove(MovementPriority::MOVEMENT_NORMAL))
        return FLY_ON_THE_WAY;

    float tx = lx, ty = ly, tz = lz + 0.3f;
    if (d2 > 25.0f)
    {
        // Cruise over the highest ground of the next stretch, come in from above, touch down with the last leg.
        float const leg = std::min(d2 - 12.0f, kFlyLeg);
        float const ux = (lx - bx) / d2;
        float const uy = (ly - by) / d2;
        float top = lz;
        if (d2 > 400.0f)
            top = -FLT_MAX;
        for (float s = 0.0f; s <= std::min(d2, 2.0f * kFlyLeg); s += 20.0f)
        {
            float const ground = map->GetHeight(bot->GetPhaseMask(), bx + ux * s, by + uy * s, MAX_HEIGHT);
            if (ground > INVALID_HEIGHT)
                top = std::max(top, std::max(ground, map->GetWaterLevel(bx + ux * s, by + uy * s)));
        }
        if (top == -FLT_MAX)
            top = bz - kCruiseHeight;
        tz = top + (d2 > 150.0f ? kCruiseHeight : 15.0f);
        float along = leg;
        if (tz - bz > leg)          // steep: climb first
        {
            along = std::min(leg, 30.0f);
            tz = std::min(tz, bz + 90.0f);
        }
        else if (bz - tz > leg)     // no nose dives
            tz = bz - leg;
        tx = bx + ux * along;
        ty = by + uy * along;
    }
    MoveTo(bot->GetMapId(), tx, ty, tz, false, false, false, true);
    return FLY_ON_THE_WAY;
}

bool NewRpgBaseAction::UseHearthstone()
{
    Item* stone = bot->GetItemByEntry(ITEM_HEARTHSTONE);
    if (!stone || bot->HasSpellCooldown(SPELL_HEARTHSTONE) || !bot->IsAlive() || bot->IsInCombat() || bot->IsFlying() ||
        bot->IsInFlight() || bot->GetTransport() || bot->GetVehicle() || bot->IsNonMeleeSpellCasted(false) ||
        bot->CanUseItem(stone) != EQUIP_ERR_OK)
        return false;

    // The item cast leaves no cooldown on a bot, so keep the stone's 15 minutes here; and never hearth from home to home.
    State& st = StateFor(bot);
    if (st.stoneMs && getMSTimeDiff(st.stoneMs, Now()) < 15 * MINUTE * IN_MILLISECONDS)
        return false;
    if (bot->m_homebindMapId == bot->GetMapId() && bot->GetExactDist2d(bot->m_homebindX, bot->m_homebindY) < 500.0f)
        return false;

    if (bot->IsMounted())
        DismountBot(bot);
    if (!bot->IsStandState())
        bot->SetStandState(UNIT_STAND_STATE_STAND);
    bot->StopMoving();
    bot->GetMotionMaster()->Clear();
    AI_VALUE(LastMovement&, "last movement").clear();

    SpellCastTargets targets;
    targets.SetUnitTarget(bot);
    bot->CastItemUseSpell(stone, targets, 1, 0);
    bool const casting = bot->IsNonMeleeSpellCasted(false);
    TC_LOG_DEBUG("playerbots", "[JOURNEY] %s hearthstone %s map=%u zone=%u -> map=%u area=%u", bot->GetName().c_str(),
                 casting ? "cast" : "refused", bot->GetMapId(), bot->GetZoneId(), bot->m_homebindMapId,
                 uint32(bot->m_homebindAreaId));
    if (casting)
    {
        st.stoneMs = Now();
        botAI->SetNextCheckDelay(10500);  // the 10 s cast: any other action would interrupt it
    }
    return casting;
}

bool NewRpgBaseAction::LeaveWilderness()
{
    if (!CfgLeaveWilderness() || bot->GetGroup() || !bot->IsAlive() || bot->IsInCombat() || bot->GetLevel() < 10 ||
        bot->IsInFlight() || bot->GetTransport() || bot->GetVehicle() || bot->InBattlegroundQueue() ||
        BotScenario::IsStatusLocked(bot) || !WorldPosition(bot).isOverworld())
        return false;

    uint32 const level = bot->GetLevel();
    auto fits = [level](uint32 zoneId)
    {
        AreaTableEntry const* zone = sAreaTableStore.LookupEntry(zoneId);
        return (zone && (zone->Flags & AREA_FLAG_CAPITAL)) || PlayerbotZoneLevelBracketContains(zoneId, level);
    };
    if (fits(bot->GetZoneId()))
        return false;
    if (SelectRandomGrindPos(bot) != WorldPosition())
        return false;

    // The three nearest towns for the bot's level on this continent
    std::vector<std::pair<float, WorldPosition>> towns;
    for (WorldLocation const& loc : sTravelMgr.GetTravelHubs(bot))
        if (loc.GetMapId() == bot->GetMapId())
            towns.emplace_back(bot->GetExactDist2d(loc.GetPositionX(), loc.GetPositionY()), WorldPosition(loc));
    std::sort(towns.begin(), towns.end(), [](auto const& a, auto const& b) { return a.first < b.first; });
    if (towns.size() > 3)
        towns.resize(3);

    uint32 homeZone = bot->m_homebindAreaId;
    if (AreaTableEntry const* area = sAreaTableStore.LookupEntry(homeZone))
        if (area->ParentAreaID)
            homeZone = area->ParentAreaID;
    bool const canFly = BotCanUseFlyingMount(bot);

    // A home that suits the bot is as good as a flight. Any other home (a racial starting zone) only helps a bot that
    // has no better way out.
    if (fits(homeZone) ? (towns.empty() || !canFly || urand(0, 1)) : (towns.empty() || !canFly))
        if (UseHearthstone())
        {
            botAI->GetRpgInfo().ChangeToRest();  // the arrival resets it to idle
            return true;
        }

    if (towns.empty())
        return false;

    WorldPosition const town = towns[urand(0, uint32(towns.size() - 1))].second;
    TC_LOG_DEBUG("playerbots", "[JOURNEY] %s leaves zone=%u (level %u) for map=%u (%.1f,%.1f,%.1f) fly=%d",
                 bot->GetName().c_str(), bot->GetZoneId(), level, town.GetMapId(), town.GetPositionX(), town.GetPositionY(),
                 town.GetPositionZ(), canFly ? 1 : 0);
    if (canFly)
        Journey::StartFlight(bot, town);
    botAI->GetRpgInfo().ChangeToGoCamp(town);
    return true;
}

bool TravelToMasterAction::isUseful() { return Journey::ShouldTravel(bot, botAI->GetMaster()); }

void TravelToMasterAction::Finish(char const* why)
{
    State& st = StateFor(bot);
    TC_LOG_DEBUG("playerbots", "[JOURNEY] %s end %s map=%u (%.1f,%.1f,%.1f) t=%us", bot->GetName().c_str(), why, bot->GetMapId(),
                 bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ(),
                 getMSTimeDiff(st.startMs, Now()) / IN_MILLISECONDS);
    st.active = false;
    st.wantsFlight = false;
    st.apartMs = 0;
    RoamTransport::Forget(bot);
    if (botAI->GetRpgInfo().GetStatus() == RPG_GO_CAMP)
        botAI->GetRpgInfo().ChangeToIdle();
}

bool TravelToMasterAction::GiveUp(char const* why)
{
    State& st = StateFor(bot);
    uint32 const now = Now();
    if (!CfgFallbackTeleport())
    {
        // Like a player: say so and wait for a summon (meeting stone, warlock); look for a way again later.
        st.holdMs = now;
        if (!st.giveUpMs || getMSTimeDiff(st.giveUpMs, now) > kAskAgainMs)
        {
            st.giveUpMs = now;
            TC_LOG_DEBUG("playerbots", "[JOURNEY] %s waits for a summon: %s", bot->GetName().c_str(), why);
            botAI->TellMasterNoFacing("I can't find a way to you. Please summon me.");
        }
        return false;
    }
    if (st.giveUpMs && getMSTimeDiff(st.giveUpMs, now) < kGiveUpRetryMs)
        return false;
    st.giveUpMs = now;
    TC_LOG_DEBUG("playerbots", "[JOURNEY] %s gives up: %s", bot->GetName().c_str(), why);
    if (Transport* transport = bot->GetTransport())
        transport->RemovePassenger(bot, true);
    if (!botAI->DoSpecificAction("teleport to master", Event(), true))
        return false;
    botAI->TellMasterNoFacing("I found no way to you, so I teleported.");
    Finish("teleport");
    return true;
}

void TravelToMasterAction::MountUp()
{
    if (!bot->IsMounted() && bot->IsOutdoors() && !bot->GetTransport() && !RoamTransport::HoldsForTransportLeg(bot))
        botAI->DoSpecificAction("check mount state", Event(), true);
}

bool TravelToMasterAction::CrossMap(WorldPosition const& dest)
{
    State& st = StateFor(bot);
    uint32 const now = Now();

    if (st.holdMs && getMSTimeDiff(st.holdMs, now) < kHoldMs)
        return true;
    st.holdMs = 0;

    // Home is on the master's continent: that is the short way.
    if (bot->m_homebindMapId == dest.GetMapId() &&
        (!st.hearthMs || getMSTimeDiff(st.hearthMs, now) > MINUTE * IN_MILLISECONDS))
    {
        st.hearthMs = now;
        if (UseHearthstone())
            return true;
    }

    MountUp();
    if (bot->IsNonMeleeSpellCasted(true))
        return true;

    st.airborne = false;
    if (st.noRouteMs && getMSTimeDiff(st.noRouteMs, now) < 3 * IN_MILLISECONDS)
        return true;
    PlayerbotSetRouteToGoalMap(true);
    int32 const trip = RoamTransportMove(dest, true, false);
    PlayerbotSetRouteToGoalMap(false);
    if (trip >= 0)
    {
        st.noRoute = 0;
        return true;
    }
    st.noRouteMs = now;
    if (++st.noRoute < 3)
        return true;
    st.noRoute = 0;
    // No route from here (the far side of the Dark Portal): there may be one from home.
    if (UseHearthstone())
        return true;
    GiveUp("no route to the other map");
    return true;
}

bool TravelToMasterAction::TravelTo(WorldPosition const& dest, bool& arrived)
{
    State& st = StateFor(bot);
    arrived = false;

    if (dest.GetMapId() != bot->GetMapId())
        return CrossMap(dest);

    // Dalaran: walk to Krasus' Landing before taking off, and land there before walking on.
    WorldPosition goal = dest;
    if (bot->GetMapId() == MAP_NORTHREND)
    {
        bool const botInside = bot->GetZoneId() == ZONE_DALARAN;
        bool const destInside = ZoneAt(bot, dest) == ZONE_DALARAN;
        if (botInside != destInside && !(botInside && (st.airborne || (BotCanUseFlyingMount(bot) && !OnDalaranStreets(bot)))))
            goal = KrasusLanding();
    }

    // Close enough for the follow action, or to walk through an instance's door.
    float const arriveDist = IsDungeonMap(botAI->GetMaster()->GetMapId()) ? 15.0f : 25.0f;
    float const dist = bot->GetExactDist(goal);
    if (bot->IsFlying() || dist > 60.0f)
    {
        switch (FlyFarTo(goal))
        {
            case FLY_ON_THE_WAY:
                return true;
            case FLY_LANDED:
                if (goal == dest && dist < arriveDist)
                {
                    arrived = true;
                    return true;
                }
                // Landed in front of a building (or on Krasus' Landing): on foot from here.
                st.noFlyMs = Now();
                st.noFlyMount = false;
                break;
            default:
                break;
        }
    }
    else if (goal == dest && dist < arriveDist)
    {
        arrived = true;
        return true;
    }

    st.airborne = false;

    // By land; a flight path or an elevator first if the graph knows one.
    MountUp();
    if (bot->IsNonMeleeSpellCasted(true))
        return true;
    if (dist > 600.0f && st.graphTries < 5 && !bot->isMoving())
    {
        ++st.graphTries;
        if (RoamTransportMove(goal, true, true) >= 0)
            return true;
    }
    if (!MoveFarTo(goal) && !bot->isMoving() && !IsWaitingForLastMove(MovementPriority::MOVEMENT_NORMAL))
        MoveRandomNear(10.0f);
    return true;
}

bool TravelToMasterAction::Execute(Event /*event*/)
{
    Player* master = botAI->GetMaster();
    if (!master)
        return false;

    State& st = StateFor(bot);
    uint32 const now = Now();
    if (!IsActive(st))
    {
        st.active = true;
        st.startMs = st.mapMs = now;
        st.mapId = bot->GetMapId();
        st.dest = WorldPosition();
        st.noRoute = st.graphTries = 0;
        st.noRouteMs = st.giveUpMs = st.holdMs = st.hearthMs = st.noFlyMs = st.mountTryMs = 0;
        st.wantsFlight = st.airborne = false;
        RoamTransport::Forget(bot);
        TC_LOG_DEBUG("playerbots", "[JOURNEY] %s starts to %s map=%u (%.1f,%.1f,%.1f) -> map=%u (%.1f,%.1f,%.1f)",
                     bot->GetName().c_str(), master->GetName().c_str(), bot->GetMapId(), bot->GetPositionX(),
                     bot->GetPositionY(), bot->GetPositionZ(), master->GetMapId(), master->GetPositionX(),
                     master->GetPositionY(), master->GetPositionZ());
        botAI->TellMasterNoFacing("I'm on my way to you!");
    }
    st.lastMs = now;
    if (st.mapId != bot->GetMapId())
    {
        st.mapId = bot->GetMapId();
        st.mapMs = now;
    }

    if (bot->IsInFlight() || bot->IsNonMeleeSpellCasted(true))
        return true;
    if (!bot->IsStandState())
        bot->SetStandState(UNIT_STAND_STATE_STAND);

    bool const sameMap = bot->GetMapId() == master->GetMapId();
    if (CfgFallbackTeleport() && getMSTimeDiff(st.mapMs, now) > (sameMap ? kSameMapMaxMs : kCrossMapMaxMs))
        if (GiveUp("too long"))
            return true;

    // Out of an instance the master is not in: through its entrance.
    if (IsDungeonMap(bot->GetMapId()))
    {
        if (sameMap)  // the door led into another copy of the master's instance
        {
            if (botAI->DoSpecificAction("teleport to master", Event(), true))
                Finish("instance copy");
            return true;
        }
        AreaTriggerStruct const* exit = InstanceDoor(bot->GetMapId());
        if (!exit)
        {
            if (!UseHearthstone())
                GiveUp("no way out of the instance");
            return true;
        }
        return bot->TeleportTo(exit->target_mapId, exit->target_X, exit->target_Y, exit->target_Z, exit->target_Orientation);
    }

    WorldPosition target(master);
    bool const toInstance = IsDungeonMap(master->GetMapId());
    if (toInstance)
    {
        AreaTriggerStruct const* entrance = InstanceDoor(master->GetMapId());
        if (!entrance)
        {
            GiveUp("no entrance known");
            return true;
        }
        target = WorldPosition(entrance->target_mapId, entrance->target_X, entrance->target_Y, entrance->target_Z,
                               entrance->target_Orientation);
        if (bot->GetMapId() == target.GetMapId() && bot->GetExactDist(target) < 20.0f)
        {
            if (st.doorMs && getMSTimeDiff(st.doorMs, now) < 5 * IN_MILLISECONDS)
                return true;
            st.doorMs = now;
            // The core lets a party into the older raids and then throws it out again.
            MapEntry const* instance = sMapStore.LookupEntry(master->GetMapId());
            if (instance && instance->IsRaid() && !bot->GetGroup()->isRaidGroup())
            {
                if (!st.giveUpMs || getMSTimeDiff(st.giveUpMs, now) > kAskAgainMs)
                {
                    st.giveUpMs = now;
                    botAI->TellMasterNoFacing("I'm at the entrance, but we need a raid group to go in.");
                }
                return true;
            }
            // Through the door, like a player: the bot starts at the entrance and follows from there.
            AreaTriggerStruct const* inside = sObjectMgr->GetMapEntranceTrigger(master->GetMapId());
            if (bot->IsMounted())
                DismountBot(bot);
            bool const entered = inside ? bot->TeleportTo(inside->target_mapId, inside->target_X, inside->target_Y,
                                                          inside->target_Z, inside->target_Orientation)
                                        : botAI->DoSpecificAction("teleport to master", Event(), true);
            TC_LOG_DEBUG("playerbots", "[JOURNEY] %s at the door of map=%u entered=%d", bot->GetName().c_str(),
                         master->GetMapId(), entered ? 1 : 0);
            if (entered)
                Finish("entered the instance");
            return true;
        }
    }

    // A route is planned to a fixed point: follow the master's steps only when they matter.
    float const slack = target.GetMapId() != bot->GetMapId() ? 500.0f
                        : bot->GetExactDist(target) > 600.0f ? 200.0f : 25.0f;
    if (st.dest == WorldPosition() || st.dest.GetMapId() != target.GetMapId() || st.dest.GetExactDist(target) > slack)
        st.dest = target;

    // The roam trip belongs to the RPG status that drives it.
    NewRpgInfo& info = botAI->GetRpgInfo();
    auto const* camp = std::get_if<NewRpgInfo::GoCamp>(&info.data);
    if (!camp || !(camp->pos == st.dest))
        info.ChangeToGoCamp(st.dest);

    bool arrived = false;
    bool const result = TravelTo(st.dest, arrived);
    if (arrived && !toInstance)
        Finish("arrived");
    return result;
}
