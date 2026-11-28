// Copyright (c) 2026- PPSSPP Project.

// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, version 2.0 or later versions.

// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License 2.0 for more details.

// A copy of the GPL 2.0 should have been included with the program.
// If not, see http://www.gnu.org/licenses/

// Official git repository and contact information can be found at
// https://github.com/hrydgard/ppsspp and http://www.ppsspp.org/.
#pragma once

#include <string>
#include <vector>

#include "Common/CommonTypes.h"

// A write of 1, 2 or 4 bytes to emulated memory.
struct MemPoke {
	u32 addr;
	u32 value;
	u32 width;
};

// Applied the first time the interpreter reaches pc.
struct PCPoke {
	u32 pc;
	MemPoke poke;
};

struct PCPokeList {
	std::vector<PCPoke> pending;
	u32 minPC;
	u32 maxPC;
};

extern PCPokeList *g_pcPokes;

// Parses ADDR:VALUE[:WIDTH] from parts[first...] (hex with 0x or decimal).
bool MemPoke_Parse(const std::vector<std::string> &parts, size_t first, MemPoke *poke);
bool MemPoke_Apply(const MemPoke &poke);

void PCPoke_Init(const std::vector<PCPoke> &pokes);
void PCPoke_Apply(PCPokeList *list, u32 pc);
void PCPoke_Shutdown();

inline void PCPoke_CheckPC(u32 pc) {
	PCPokeList *list = g_pcPokes;
	if (list && pc >= list->minPC && pc <= list->maxPC)
		PCPoke_Apply(list, pc);
}
