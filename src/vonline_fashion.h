#pragma once
#include <stdint.h>

/* Combat archetype tags for Virtual Online NPC phantoms (drives spells, ammo, and rings). */
typedef enum {
    FASHION_ARCH_MELEE   = 0,
    FASHION_ARCH_BOW     = 1,
    FASHION_ARCH_PYRO    = 2,
    FASHION_ARCH_SORCERY = 3,
    FASHION_ARCH_HEX     = 4,
    FASHION_ARCH_MIRACLE = 5,
} FashionArchetype;

/* ---- Verified DS2 SotFS Fashion Souls Loadouts ----
 * Weapon/shield IDs match WeaponParam; Armor IDs are ArmorParam (= itemname ID - 10,000,000). */
typedef struct {
    uint32_t rh1, lh1;
    uint32_t head, chest, hands, legs;
    uint8_t  archetype;
} FashionLoadout;

static const FashionLoadout kFashionLoadouts[] = {
    /*  1. Faraam Knight: Longsword + Drangleic Shield */
    { 1220000u, 11230000u, 11320100u, 11320101u, 11320102u, 11320103u, FASHION_ARCH_MELEE },
    /*  2. Alva: Claymore + Royal Kite Shield */
    { 1820000u, 11430000u, 11490100u, 11490101u, 11490102u, 11490103u, FASHION_ARCH_MELEE },
    /*  3. Elite Knight: Sun Sword + Blossom Kite Shield */
    { 1360000u, 11730000u, 11060100u, 11060101u, 11060102u, 11060103u, FASHION_ARCH_MELEE },
    /*  4. Havel the Rock: Dragon Tooth + Havel's Greatshield */
    { 2680000u, 11590000u, 11160100u, 11160101u, 11160102u, 11160103u, FASHION_ARCH_MELEE },
    /*  5. Onion Knight (Catarina): Zweihander + Target Shield */
    { 5200000u, 11040000u, 11480100u, 11480101u, 11480102u, 11480103u, FASHION_ARCH_MELEE },
    /*  6. Heide Knight: Heide Knight Sword + Watchdragon Parma */
    { 1320000u, 11720000u, 13010100u, 13010101u, 13010102u, 13010103u, FASHION_ARCH_MELEE },
    /*  7. Drangleic Knight: Pursuer's Ultra Greatsword + Drangleic Shield */
    { 5270000u, 11230000u, 17240100u, 17240101u, 17240102u, 17240103u, FASHION_ARCH_MELEE },
    /*  8. Vengarl: Red Iron Twinblade + Buckler */
    { 5350000u, 11000000u, 13070100u, 13070101u, 13070102u, 13070103u, FASHION_ARCH_MELEE },
    /*  9. Alonne Knight: Blacksteel Katana + Alonne Greatbow */
    { 1730000u,  4400000u, 13061100u, 13061101u, 13061102u, 13061103u, FASHION_ARCH_BOW },
    /* 10. Sir Alonne: Bewitched Alonne Sword + bare offhand */
    { 1790000u,  3400000u, 16800100u, 16800101u, 16800102u, 16800103u, FASHION_ARCH_MELEE },
    /* 11. Desert Sorceress: Rapier + Pyromancy Flame */
    { 1500000u,  5400000u, 13160100u, 13160101u, 13160102u, 13160103u, FASHION_ARCH_PYRO },
    /* 12. Hexer: Sunset Staff + Chime of Want */
    { 3900000u,  4050000u, 17700100u, 17700101u, 17700102u, 17700103u, FASHION_ARCH_HEX },
    /* 13. Lucatiel of Mirrah: Espada Ropera + Mirrah Shield */
    { 1440000u, 11270000u, 17520100u, 17520101u, 17520102u, 17520103u, FASHION_ARCH_MELEE },
    /* 14. Benhart of Jugo: Greatsword + Royal Kite Shield */
    { 5210000u, 11430000u, 17430100u, 17430101u, 17430102u, 17430103u, FASHION_ARCH_MELEE },
    /* 15. Raime (Fume Knight): Fume Ultra Greatsword + Broadsword */
    { 5250000u,  1230000u, 16750100u, 16750101u, 16750102u, 16750103u, FASHION_ARCH_MELEE },
    /* 16. Forlorn: Scythe of Want + Pyromancy Flame */
    { 3070000u,  5400000u, 16940100u, 16940101u, 16940102u, 16940103u, FASHION_ARCH_PYRO },
    /* 17. Wanderer: Falchion + Short Bow */
    { 1600000u,  4200000u, 11030100u, 11030101u, 11030102u, 11030103u, FASHION_ARCH_BOW },
    /* 18. Darkwraith: Crypt Blacksword + Target Shield */
    { 5280000u, 11040000u, 12360100u, 12360101u, 12360102u, 12360103u, FASHION_ARCH_MELEE },
    /* 19. Syan's Knight: Mastodon Halberd + Tower Shield */
    { 3270000u, 11510000u, 12530100u, 12530101u, 12530102u, 12530103u, FASHION_ARCH_MELEE },
    /* 20. Looking Glass Knight: Thorned Greatsword + Tower Shield */
    { 1860000u, 11510000u, 15040100u, 15040101u, 15040102u, 15040103u, FASHION_ARCH_MELEE },
    /* 21. King Vendrick: Ruler's Sword + King's Shield */
    { 1900000u, 11260000u, 15130100u, 15130101u, 15130102u, 15130103u, FASHION_ARCH_MELEE },
    /* 22. Velstadt the Royal Aegis: Sacred Chime Hammer + Dragon Chime */
    { 2750000u,  4040000u, 13330100u, 13330101u, 13330102u, 13330103u, FASHION_ARCH_MIRACLE },
    /* 23. Throne Defender: Defender Greatsword + Rebel's Greatshield */
    { 1960000u, 11740000u, 13320100u, 13320101u, 13320102u, 13320103u, FASHION_ARCH_MELEE },
    /* 24. Throne Watcher: Watcher Greatsword + Llewellyn Shield */
    { 1970000u, 11080000u, 13340100u, 13340101u, 13340102u, 13340103u, FASHION_ARCH_MELEE },
    /* 25. Ivory King: Curved Dragon Greatsword + Loyce Shield */
    { 5040000u, 11290000u, 16900100u, 16900101u, 16900102u, 16900103u, FASHION_ARCH_MELEE },
    /* 26. Loyce Knight: Estoc + Loyce Shield */
    { 1400000u, 11290000u, 16880100u, 16880101u, 16880102u, 16880103u, FASHION_ARCH_MELEE },
    /* 27. Charred Loyce Knight: Smelter Sword + Vessel Shield */
    { 5220000u, 11320000u, 16890100u, 16890101u, 16890102u, 16890103u, FASHION_ARCH_MELEE },
    /* 28. Drakeblood Knight: Drakeblood Greatsword + Spirit Tree Shield */
    { 1990000u, 11300000u, 11600100u, 11600101u, 11600102u, 11600103u, FASHION_ARCH_MELEE },
    /* 29. Black Dragon Warrior: Curved Dragon Greatsword + Watchdragon Parma */
    { 5040000u, 11720000u, 11330100u, 11330101u, 11330102u, 11330103u, FASHION_ARCH_MELEE },
    /* 30. Smelter Demon: Smelter Sword + Demon's Great Hammer */
    { 5220000u,  2710000u, 13050100u, 13050101u, 13050102u, 13050103u, FASHION_ARCH_MELEE },
    /* 31. Dragonrider: Grand Lance + Twin Dragon Greatshield */
    { 2930000u, 11500000u, 16100100u, 16100101u, 16100102u, 16100103u, FASHION_ARCH_MELEE },
    /* 32. Ruin Sentinel: Craftsman's Hammer + Tower Shield */
    { 2440000u, 11510000u, 13250100u, 13250101u, 13250102u, 13250103u, FASHION_ARCH_MELEE },
    /* 33. Drakekeeper: Greataxe + Drakekeeper's Greatshield */
    { 2210000u, 11640000u, 13310100u, 13310101u, 13310102u, 13310103u, FASHION_ARCH_MELEE },
    /* 34. Old Knight: Old Knight Hammer + Rebel's Greatshield */
    { 2730000u, 11740000u, 13300100u, 13300101u, 13300102u, 13300103u, FASHION_ARCH_MELEE },
    /* 35. Ironclad Turtle: Malformed Shell + Twin Dragon Greatshield */
    { 2700000u, 11500000u, 12510100u, 12510101u, 12510102u, 12510103u, FASHION_ARCH_MELEE },
    /* 36. Jester Thomas: Dual Pyromancy Flames */
    { 5400000u,  5400000u, 11210100u, 11210101u, 11210102u, 11210103u, FASHION_ARCH_PYRO },
    /* 37. Moon Butterfly Poisoner: Spotted Whip + Sanctum Crossbow */
    { 3630000u,  4670000u, 11470100u, 11470101u, 11470102u, 11470103u, FASHION_ARCH_BOW },
    /* 38. Xanthous Scholar: Chaos Blade + Pyromancy Flame */
    { 1720000u,  5400000u, 11340100u, 11340101u, 11340102u, 11340103u, FASHION_ARCH_PYRO },
    /* 39. Black Witch: Blue Flame + Black Witch's Staff */
    { 1280000u,  4150000u, 11500100u, 11500101u, 11500102u, 11500103u, FASHION_ARCH_SORCERY },
    /* 40. Shadow Assassin: Manslayer + Manikin Sabre */
    { 1740000u,  1640000u, 12230100u, 12230101u, 12230102u, 12230103u, FASHION_ARCH_MELEE },
    /* 41. Mad Warrior: Uchigatana + Washing Pole */
    { 1700000u,  1710000u, 17550100u, 17550101u, 17550102u, 17550103u, FASHION_ARCH_MELEE },
    /* 42. Executioner: Chariot Lance + Notched Whip */
    { 2940000u,  3610000u, 16180100u, 16180101u, 16180102u, 16180103u, FASHION_ARCH_MELEE },
    /* 43. Creighton the Wanderer: Battle Axe + Bandit Axe */
    { 2010000u,  2020000u, 17420100u, 17420101u, 17420102u, 17420103u, FASHION_ARCH_MELEE },
    /* 44. Mild-Mannered Pate: Pate's Spear + Pate's Shield */
    { 2880000u, 11620000u, 11010100u, 11010101u, 11010102u, 11010103u, FASHION_ARCH_MELEE },
    /* 45. Blue Sentinel Targray: Blue Knight's Halberd + Spirit Tree Shield */
    { 3280000u, 11300000u, 17950100u, 17950101u, 17950102u, 17950103u, FASHION_ARCH_MELEE },
    /* 46. Archdrake Cleric: Mace + Cleric's Sacred Chime */
    { 2410000u,  4010000u, 12310100u, 12310101u, 12310102u, 12310103u, FASHION_ARCH_MIRACLE },
    /* 47. Bone King: Bone Scythe + Roaring Halberd */
    { 3060000u,  3320000u, 12540100u, 12540101u, 12540102u, 12540103u, FASHION_ARCH_MELEE },
    /* 48. Insolent Templar: Morning Star + Dragon Chime */
    { 2420000u,  4040000u, 15100100u, 15100101u, 15100102u, 15100103u, FASHION_ARCH_MIRACLE },
    /* 49. Imperious Twin-Shield Wall: Orma's + Reeve's Greatshields */
    {11530000u, 11540000u, 15110100u, 15110101u, 15110102u, 15110103u, FASHION_ARCH_MELEE },
    /* 50. Sanctum Knight: Puzzling Stone Sword + Sanctum Crossbow */
    { 1250000u,  4670000u, 16650100u, 16650101u, 16650102u, 16650103u, FASHION_ARCH_BOW },
    /* 51. Fume Sorcerer: Blue Flame + Staff of Wisdom */
    { 1280000u,  3890000u, 16510100u, 16510101u, 16510102u, 16510103u, FASHION_ARCH_SORCERY },
    /* 52. Rampart Golem: Heide Lance + Vessel Shield */
    { 2900000u, 11320000u, 16590100u, 16590101u, 16590102u, 16590103u, FASHION_ARCH_MELEE },
    /* 53. Monastery Martial Artist: Dual Bone Fists */
    { 3530000u,  3530000u, 11370100u, 11370101u, 11370102u, 11370103u, FASHION_ARCH_MELEE },
    /* 54. Velka / Judgment: Great Scythe + Llewellyn Shield */
    { 3000000u, 11080000u, 11350100u, 11350101u, 11350102u, 11350103u, FASHION_ARCH_MELEE },
    /* 55. Northwarder: Warped Sword + Avelyn */
    { 1620000u,  4660000u, 11610100u, 11610101u, 11610102u, 11610103u, FASHION_ARCH_BOW },
    /* 56. Straid / Black Mage: Ice Rapier + Staff of Wisdom */
    { 1580000u,  3890000u, 17680100u, 17680101u, 17680102u, 17680103u, FASHION_ARCH_SORCERY },
    /* 57. Navlaan / Chaos Mage: Silverblack Spear + Sunset Staff */
    { 2860000u,  3900000u, 17710100u, 17710101u, 17710102u, 17710103u, FASHION_ARCH_HEX },
    /* 58. Saint of Miracles: Partizan + Dragon Chime */
    { 2830000u,  4040000u, 17690100u, 17690101u, 17690102u, 17690103u, FASHION_ARCH_MIRACLE },
    /* 59. Gyrm Chicken-Wing Bruiser: Smelter Hammer + Gyrm Greatshield */
    { 2960000u, 11600000u, 12350100u, 12350101u, 12350102u, 12350103u, FASHION_ARCH_MELEE },
    /* 60. Steel Knight: King's Ultra Greatsword + Tower Shield */
    { 5240000u, 11510000u, 12220100u, 12220101u, 12220102u, 12220103u, FASHION_ARCH_MELEE },
    /* 61. Bell Keeper: Blacksmith's Hammer + Buckler */
    { 2520000u, 11000000u, 17530100u, 17530101u, 17530102u, 17530103u, FASHION_ARCH_MELEE },
    /* 62. Classic Haveljester (PvP meme): Ice Rapier + Target Shield */
    { 1580000u, 11040000u, 11160100u, 11210101u, 11160102u, 11160103u, FASHION_ARCH_MELEE },
    /* 63. Santier's Spin-to-Win: Santier's Spear + Blossom Kite Shield */
    { 3250000u, 11730000u, 11490100u, 11360101u, 11490102u, 11490103u, FASHION_ARCH_MELEE },
    /* 64. Butcher / Madman: Butcher's Knife + Spider's Silk */
    { 2090000u,  1430000u, 16260100u, 16260101u, 16260102u, 16260103u, FASHION_ARCH_MELEE },
};
#define FASHION_COUNT (sizeof(kFashionLoadouts) / sizeof(kFashionLoadouts[0]))
