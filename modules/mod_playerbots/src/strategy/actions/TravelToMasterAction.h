/*
 * Released under GNU GPL v2 license, you may redistribute it and/or modify it under version 2 of the License, or (at
 * your option), any later version.
 */

#ifndef _PLAYERBOT_TRAVELTOMASTERACTION_H
#define _PLAYERBOT_TRAVELTOMASTERACTION_H

#include "NewRpgBaseAction.h"

// Beyond AC: brings a far away bot to its master through the world (see Journey.h). Implemented in Journey.cpp.
class TravelToMasterAction : public NewRpgBaseAction
{
public:
    TravelToMasterAction(PlayerbotAI* botAI) : NewRpgBaseAction(botAI, "travel to master") {}

    bool Execute(Event event) override;
    bool isUseful() override;

private:
    bool TravelTo(WorldPosition const& dest, bool& arrived);
    bool CrossMap(WorldPosition const& dest);
    bool GiveUp(char const* why);
    void Finish(char const* why);
    void MountUp();
};

// SMSG_SUMMON_REQUEST arrived: remembers it, "summon pending" fires after a human reaction time.
class SummonRequestAction : public Action
{
public:
    SummonRequestAction(PlayerbotAI* botAI) : Action(botAI, "summon request") {}

    bool Execute(Event event) override;
};

// The answer to the summon dialog.
class AcceptSummonAction : public Action
{
public:
    AcceptSummonAction(PlayerbotAI* botAI) : Action(botAI, "accept summon") {}

    bool Execute(Event event) override;
};

// Walks to a group member's ritual portal (meeting stone, warlock summon, refreshment table) and clicks it.
class ClickGroupPortalAction : public MovementAction
{
public:
    ClickGroupPortalAction(PlayerbotAI* botAI) : MovementAction(botAI, "click group portal") {}

    bool Execute(Event event) override;
};

#endif
