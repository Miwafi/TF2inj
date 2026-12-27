#pragma once

#include <vector>

// Persistent "marked player" list. Marks are keyed by SteamID64 (xuid); bots
// and listen-server hosts have no xuid, so they fall back to a hash of the
// name. The list is written to %USERPROFILE%\MifiInj_marks.txt immediately on
// every change, so a mark survives disconnects and new matches.
namespace marked
{
    struct Row
    {
        int                index  = 0;
        int                team   = 0;
        int                cls    = 0;
        int                health = 0;
        unsigned long long key    = 0;
        char               name[64] = {};
        bool               marked = false;
    };

    // xuid when available, otherwise a name hash with the top bit set so it
    // can never collide with a real SteamID64.
    unsigned long long KeyFor(unsigned long long xuid, const char* name);

    bool IsMarked(unsigned long long key);
    void SetMarked(unsigned long long key, const char* name, bool on);

    // Live players of the current match, for the scoreboard-style menu.
    void CollectRows(std::vector<Row>& out);
}
