// Auto-generated from TF2Inj/data/tf2_weapons.json + engine_projectile_constants.json
// Do not edit by hand; regenerate from the JSON when the game data changes.
#pragma once

namespace projectile_data
{
    enum Kind : unsigned char
    {
        kProjOther     = 0, // generic body aim, gravity from data
        kProjRocket    = 1, // rocket-like: feet aim, explosive splash
        kProjPipebomb  = 2, // grenade/sticky: feet aim, explosive splash
        kProjArrow     = 3, // huntsman: head on sniper, body otherwise
        kProjCrossbow  = 4, // crossbow/rescue ranger: body aim
        kProjFlare     = 5,
        kProjSyringe   = 6,
        kProjJar       = 7,
        kProjCleaver   = 8,
        kProjMechanical= 9,
    };

    struct Entry
    {
        int           id;          // m_iItemDefinitionIndex
        float         speed;       // initial projectile speed, HU/s
        float         gravity;     // effective gravity, HU/s^2
        float         splashScale; // mult_explosion_radius
        unsigned char kind;        // Kind
    };

    constexpr Entry kWeapons[] = {
        { 17, 1000.0f, 240.0f, 1.0f, kProjSyringe }, // Syringe Gun
        { 18, 1100.0f, 0.0f, 1.0f, kProjRocket }, // Rocket Launcher
        { 19, 1216.6f, 320.0f, 1.0f, kProjPipebomb }, // Grenade Launcher
        { 20, 925.38f, 320.0f, 1.0f, kProjPipebomb }, // Stickybomb Launcher
        { 36, 1000.0f, 240.0f, 1.0f, kProjSyringe }, // Blutsauger
        { 39, 2000.0f, 240.0f, 1.0f, kProjFlare }, // Flare Gun
        { 44, 3000.0f, 320.0f, 1.0f, kProjCleaver }, // Sandman
        { 56, 2600.0f, 80.0f, 1.0f, kProjArrow }, // Huntsman
        { 58, 1017.9f, 320.0f, 1.0f, kProjJar }, // Jarate
        { 127, 1980.0f, 0.0f, 0.3f, kProjRocket }, // Direct Hit
        { 130, 925.38f, 320.0f, 1.0f, kProjPipebomb }, // Scottish Resistance
        { 204, 1000.0f, 240.0f, 1.0f, kProjSyringe }, // Syringe Gun
        { 205, 1100.0f, 0.0f, 1.0f, kProjRocket }, // Rocket Launcher
        { 206, 1216.6f, 320.0f, 1.0f, kProjPipebomb }, // Grenade Launcher
        { 207, 925.38f, 320.0f, 1.0f, kProjPipebomb }, // Stickybomb Launcher
        { 222, 1019.9f, 320.0f, 1.0f, kProjJar }, // Mad Milk
        { 228, 1100.0f, 0.0f, 1.0f, kProjRocket }, // Black Box
        { 237, 1100.0f, 0.0f, 1.0f, kProjRocket }, // Rocket Jumper
        { 265, 925.38f, 320.0f, 1.0f, kProjPipebomb }, // Sticky Jumper
        { 305, 2400.0f, 160.0f, 1.0f, kProjCrossbow }, // Crusader's Crossbow
        { 308, 1513.3f, 320.0f, 0.75f, kProjPipebomb }, // Loch-n-Load
        { 351, 2000.0f, 240.0f, 1.0f, kProjFlare }, // Detonator
        { 412, 1000.0f, 240.0f, 1.0f, kProjSyringe }, // Overdose
        { 414, 1540.0f, 0.0f, 1.0f, kProjRocket }, // Liberty Launcher
        { 441, 1100.0f, 0.0f, 1.0f, kProjRocket }, // Cow Mangler 5000
        { 442, 1200.0f, 0.0f, 1.0f, kProjRocket }, // Righteous Bison
        { 513, 1100.0f, 0.0f, 1.0f, kProjRocket }, // Original
        { 528, 700.0f, 0.0f, 1.0f, kProjMechanical }, // Short Circuit
        { 588, 1200.0f, 0.0f, 1.0f, kProjRocket }, // Pomson 6000
        { 595, 3000.0f, 240.0f, 1.0f, kProjFlare }, // Manmelter
        { 648, 3000.0f, 320.0f, 1.0f, kProjCleaver }, // Wrap Assassin
        { 658, 1100.0f, 0.0f, 1.0f, kProjRocket }, // Festive Rocket Launcher
        { 661, 925.38f, 320.0f, 1.0f, kProjPipebomb }, // Festive Stickybomb Launcher
        { 730, 1100.0f, 0.0f, 0.8f, kProjRocket }, // Beggar's Bazooka
        { 740, 2000.0f, 240.0f, 1.0f, kProjFlare }, // Scorch Shot
        { 797, 925.38f, 320.0f, 1.0f, kProjPipebomb }, // Silver Botkiller Stickybomb Launcher Mk.I
        { 800, 1100.0f, 0.0f, 1.0f, kProjRocket }, // Silver Botkiller Rocket Launcher Mk.I
        { 806, 925.38f, 320.0f, 1.0f, kProjPipebomb }, // Gold Botkiller Stickybomb Launcher Mk.I
        { 809, 1100.0f, 0.0f, 1.0f, kProjRocket }, // Gold Botkiller Rocket Launcher Mk.I
        { 812, 3000.0f, 320.0f, 1.0f, kProjCleaver }, // Flying Guillotine
        { 833, 3000.0f, 320.0f, 1.0f, kProjCleaver }, // Flying Guillotine
        { 886, 925.38f, 320.0f, 1.0f, kProjPipebomb }, // Rust Botkiller Stickybomb Launcher Mk.I
        { 889, 1100.0f, 0.0f, 1.0f, kProjRocket }, // Rust Botkiller Rocket Launcher Mk.I
        { 895, 925.38f, 320.0f, 1.0f, kProjPipebomb }, // Blood Botkiller Stickybomb Launcher Mk.I
        { 898, 1100.0f, 0.0f, 1.0f, kProjRocket }, // Blood Botkiller Rocket Launcher Mk.I
        { 904, 925.38f, 320.0f, 1.0f, kProjPipebomb }, // Carbonado Botkiller Stickybomb Launcher Mk.I
        { 907, 1100.0f, 0.0f, 1.0f, kProjRocket }, // Carbonado Botkiller Rocket Launcher Mk.I
        { 913, 925.38f, 320.0f, 1.0f, kProjPipebomb }, // Diamond Botkiller Stickybomb Launcher Mk.I
        { 916, 1100.0f, 0.0f, 1.0f, kProjRocket }, // Diamond Botkiller Rocket Launcher Mk.I
        { 962, 925.38f, 320.0f, 1.0f, kProjPipebomb }, // Silver Botkiller Stickybomb Launcher Mk.II
        { 965, 1100.0f, 0.0f, 1.0f, kProjRocket }, // Silver Botkiller Rocket Launcher Mk.II
        { 971, 925.38f, 320.0f, 1.0f, kProjPipebomb }, // Gold Botkiller Stickybomb Launcher Mk.II
        { 974, 1100.0f, 0.0f, 1.0f, kProjRocket }, // Gold Botkiller Rocket Launcher Mk.II
        { 996, 1453.9f, 320.0f, 1.0f, kProjPipebomb }, // Loose Cannon
        { 997, 2400.0f, 160.0f, 1.0f, kProjCrossbow }, // Rescue Ranger
        { 1005, 2600.0f, 80.0f, 1.0f, kProjArrow }, // Festive Huntsman
        { 1007, 1216.6f, 320.0f, 1.0f, kProjPipebomb }, // Festive Grenade Launcher
        { 1079, 2400.0f, 160.0f, 1.0f, kProjCrossbow }, // Festive Crusader's Crossbow
        { 1081, 2000.0f, 240.0f, 1.0f, kProjFlare }, // Festive Flare Gun
        { 1083, 1017.9f, 320.0f, 1.0f, kProjJar }, // Festive Jarate
        { 1085, 1100.0f, 0.0f, 1.0f, kProjRocket }, // Festive Black Box
        { 1092, 2600.0f, 80.0f, 1.0f, kProjArrow }, // Fortified Compound
        { 1104, 1100.0f, 0.0f, 0.9f, kProjRocket }, // Air Strike
        { 1105, 1017.9f, 320.0f, 1.0f, kProjJar }, // Self-Aware Beauty Mark
        { 1121, 1019.9f, 320.0f, 1.0f, kProjJar }, // Mutated Milk
        { 1150, 930.88f, 320.0f, 1.0f, kProjPipebomb }, // Quickiebomb Launcher
        { 1151, 1216.6f, 320.0f, 0.85f, kProjPipebomb }, // Iron Bomber
        { 1178, 3000.0f, 0.0f, 1.0f, kProjRocket }, // Dragon's Fury
        { 1180, 2009.2f, 320.0f, 1.0f, kProjJar }, // Gas Passer
        { 15006, 1100.0f, 0.0f, 1.0f, kProjRocket }, // Rocket Launcher
        { 15009, 925.38f, 320.0f, 1.0f, kProjPipebomb }, // Stickybomb Launcher
        { 15012, 925.38f, 320.0f, 1.0f, kProjPipebomb }, // Stickybomb Launcher
        { 15014, 1100.0f, 0.0f, 1.0f, kProjRocket }, // Rocket Launcher
        { 15024, 925.38f, 320.0f, 1.0f, kProjPipebomb }, // Stickybomb Launcher
        { 15028, 1100.0f, 0.0f, 1.0f, kProjRocket }, // Rocket Launcher
        { 15038, 925.38f, 320.0f, 1.0f, kProjPipebomb }, // Stickybomb Launcher
        { 15043, 1100.0f, 0.0f, 1.0f, kProjRocket }, // Rocket Launcher
        { 15045, 925.38f, 320.0f, 1.0f, kProjPipebomb }, // Stickybomb Launcher
        { 15048, 925.38f, 320.0f, 1.0f, kProjPipebomb }, // Stickybomb Launcher
        { 15052, 1100.0f, 0.0f, 1.0f, kProjRocket }, // Rocket Launcher
        { 15057, 1100.0f, 0.0f, 1.0f, kProjRocket }, // Rocket Launcher
        { 15077, 1216.6f, 320.0f, 1.0f, kProjPipebomb }, // Grenade Launcher
        { 15079, 1216.6f, 320.0f, 1.0f, kProjPipebomb }, // Grenade Launcher
        { 15081, 1100.0f, 0.0f, 1.0f, kProjRocket }, // Rocket Launcher
        { 15082, 925.38f, 320.0f, 1.0f, kProjPipebomb }, // Stickybomb Launcher
        { 15083, 925.38f, 320.0f, 1.0f, kProjPipebomb }, // Stickybomb Launcher
        { 15084, 925.38f, 320.0f, 1.0f, kProjPipebomb }, // Stickybomb Launcher
        { 15091, 1216.6f, 320.0f, 1.0f, kProjPipebomb }, // Grenade Launcher
        { 15092, 1216.6f, 320.0f, 1.0f, kProjPipebomb }, // Grenade Launcher
        { 15104, 1100.0f, 0.0f, 1.0f, kProjRocket }, // Rocket Launcher
        { 15105, 1100.0f, 0.0f, 1.0f, kProjRocket }, // Rocket Launcher
        { 15113, 925.38f, 320.0f, 1.0f, kProjPipebomb }, // Stickybomb Launcher
        { 15116, 1216.6f, 320.0f, 1.0f, kProjPipebomb }, // Grenade Launcher
        { 15117, 1216.6f, 320.0f, 1.0f, kProjPipebomb }, // Grenade Launcher
        { 15129, 1100.0f, 0.0f, 1.0f, kProjRocket }, // Rocket Launcher
        { 15130, 1100.0f, 0.0f, 1.0f, kProjRocket }, // Rocket Launcher
        { 15137, 925.38f, 320.0f, 1.0f, kProjPipebomb }, // Stickybomb Launcher
        { 15138, 925.38f, 320.0f, 1.0f, kProjPipebomb }, // Stickybomb Launcher
        { 15142, 1216.6f, 320.0f, 1.0f, kProjPipebomb }, // Grenade Launcher
        { 15150, 1100.0f, 0.0f, 1.0f, kProjRocket }, // Rocket Launcher
        { 15155, 925.38f, 320.0f, 1.0f, kProjPipebomb }, // Stickybomb Launcher
        { 15158, 1216.6f, 320.0f, 1.0f, kProjPipebomb }, // Grenade Launcher
    };

    // Linear scan is fine: the table has ~100 rows and is queried once per tick,
    // with the previous id cached by the caller.
    inline const Entry* Find(int itemDefIndex)
    {
        for (const Entry& e : kWeapons)
        {
            if (e.id == itemDefIndex)
                return &e;
        }
        return nullptr;
    }
} // namespace projectile_data
