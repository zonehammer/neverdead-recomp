// Which game this runtime is built for. The runtime started as the WET recomp
// and was carried over to Conan, Fight Night Champion, Dark Sector, Fracture,
// Splatterhouse (2010), then NeverDead (2011); each game's hooks (guest functions
// overridden by address, its globals) are compiled only for that game: an override
// at another game's address would replace an unrelated function.
//
// TODO(step 2): the title ID 4E4D07F0 in main.cpp, achievements.cpp and
// launcher.cpp is still Splatterhouse's; replace it with NeverDead's once the
// disc has been extracted (tools/prepare_game.py prints it).
#pragma once
#define GAME_WET 0
#define GAME_CONAN 0
#define GAME_FNC 0
#define GAME_DS 0
#define GAME_FR 0
#define GAME_SH 0
#define GAME_ND 1
