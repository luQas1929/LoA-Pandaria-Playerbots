/*
 * Released under GNU GPL v2 license, you may redistribute it and/or modify it under version 2 of the License, or (at
 * your option), any later version.
 *
 * Beyond AC: bots that travel on their own instead of being teleported or left behind.
 *  1. AiPlayerbot.TravelToMaster: a grouped, following bot that is far from its master flies, rides, takes a flight
 *     path / boat / portal (NewRpgRoamTransport, needs EnableTravelNodes) or hearths to reach it.
 *  2. AiPlayerbot.LeaveWilderness: an ungrouped roaming bot in a zone with nothing for its level goes to a fitting town.
 *  3. MovementMaster: a master the bot does not follow at the moment does not decide whether it mounts or flies.
 */

#ifndef _PLAYERBOT_JOURNEY_H
#define _PLAYERBOT_JOURNEY_H

#include "Define.h"

class Player;
class WorldPosition;

namespace Journey
{
    /// AiPlayerbot.TravelToMaster
    bool Enabled();
    /// True when the bot will travel, so that the automatic summon at login / invitation must not teleport it.
    bool ReplacesSummon(Player* bot);
    /// The bot is alive, follows a grouped master and that master is too far away for the follow action.
    bool ShouldTravel(Player* bot, Player* master);
    /// The master as far as mounting and flying are concerned; nullptr while the bot is on its own way.
    Player* MovementMaster(Player* bot, Player* master);
    /// Ends the journey of a bot that is no longer grouped. True when there was one.
    bool AbortIfUngrouped(Player* bot);

    /// True when the bot should reach dest by flying: chosen by StartFlight, or now because the ground leads nowhere.
    bool WantsFlight(Player* bot, WorldPosition const& dest, bool groundStuck);
    void StartFlight(Player* bot, WorldPosition const& dest);
    void EndFlight(Player* bot);
    /// False while a journey goes by land: with the flying flag set, MoveTo takes straight lines through walls and floors.
    bool MayFly(Player* bot);
    /// In the air on such a flight.
    bool Flying(Player* bot);
}

#endif
