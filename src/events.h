#pragma once

// Game event system (IGameEventManager2).
//
// The engine dispatches client-side events such as player_death through a
// listener interface. Unlike health/score polling, the event carries the
// attacker and victim userids, so a kill can be attributed exactly instead of
// guessing from "someone died recently". Only events credited to the local
// player are queued.
namespace events
{
    // Resolves GAMEEVENTSMANAGER002 and installs the player_death listener.
    // Safe to call every frame after the game modules are loaded; only the
    // first call does any work. Returns true once the listener is installed.
    bool EnsureInit();
    bool Ready();

    struct Kill
    {
        int victim   = -1; // entity index, -1 when the userid could not be mapped
        int attacker = 0;  // attacker userid (local player)
    };

    // Pops one kill credited to the local player. False when the queue is empty.
    bool PollKill(Kill& out);

    // Pops one victim index from our own player_hurt events (used for the hit
    // marker). False when the queue is empty.
    bool PollHit(int& victim);

    // Removes the listener. Must run before this module is unloaded, otherwise
    // the engine would call into freed code on the next event.
    void Shutdown();

    struct Diag
    {
        bool ready   = false;
        bool mapping = false; // player-resource userid mapping verified
        int  deaths  = 0;     // player_death events seen
        int  kills   = 0;     // player_death events credited to us
        int  hits    = 0;     // player_hurt events credited to us
        int  faults  = 0;     // SEH faults while reading the event
    };
}
