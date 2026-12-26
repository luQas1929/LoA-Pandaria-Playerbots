/*
 * Released under GNU GPL v2 license, you may redistribute it and/or modify it under version 2 of the License, or (at
 * your option), any later version.
 */

#ifndef _PLAYERBOT_MASTERFARAWAYTRIGGER_H
#define _PLAYERBOT_MASTERFARAWAYTRIGGER_H

#include "Trigger.h"

class PlayerbotAI;

// Active while the bot has to travel to its master (Journey::ShouldTravel). Implemented in Journey.cpp.
class MasterFarAwayTrigger : public Trigger
{
public:
    MasterFarAwayTrigger(PlayerbotAI* botAI) : Trigger(botAI, "master far away") {}

    bool IsActive() override;
};

// A summon request (SMSG_SUMMON_REQUEST) waits for the bot's answer.
class SummonPendingTrigger : public Trigger
{
public:
    SummonPendingTrigger(PlayerbotAI* botAI) : Trigger(botAI, "summon pending") {}

    bool IsActive() override;
};

// A group member's ritual portal nearby still needs a click, and this bot is one of the nearest to give it.
class GroupPortalTrigger : public Trigger
{
public:
    GroupPortalTrigger(PlayerbotAI* botAI) : Trigger(botAI, "group portal") {}

    bool IsActive() override;
};

#endif
