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
#include <algorithm>
#include <cstdlib>

#include "Common/Log.h"
#include "Core/MemMap.h"
#include "Core/MIPS/MIPS.h"
#include "Core/MIPS/MIPSPoke.h"

PCPokeList *g_pcPokes = nullptr;

bool MemPoke_Parse(const std::vector<std::string> &parts, size_t first, MemPoke *poke) {
	if (parts.size() < first + 2)
		return false;
	poke->addr = (u32)strtoul(parts[first].c_str(), nullptr, 0);
	poke->value = (u32)strtoul(parts[first + 1].c_str(), nullptr, 0);
	poke->width = parts.size() > first + 2 ? (u32)strtoul(parts[first + 2].c_str(), nullptr, 0) : 4;
	return poke->width == 1 || poke->width == 2 || poke->width == 4;
}

bool MemPoke_Apply(const MemPoke &poke) {
	if ((poke.addr & (poke.width - 1)) != 0 || !Memory::IsValidRange(poke.addr, poke.width)) {
		ERROR_LOG(Log::CPU, "%s: bad address %08x for width %u", __func__, poke.addr, poke.width);
		return false;
	}
	switch (poke.width) {
	case 1: Memory::WriteUnchecked_U8((u8)poke.value, poke.addr); break;
	case 2: Memory::WriteUnchecked_U16((u16)poke.value, poke.addr); break;
	default: Memory::WriteUnchecked_U32(poke.value, poke.addr); break;
	}
	// The poke may patch code.
	mipsr4k.InvalidateICacheRangeDeferred(poke.addr & ~3, 4);
	return true;
}

void PCPoke_Init(const std::vector<PCPoke> &pokes) {
	PCPoke_Shutdown();
	if (pokes.empty())
		return;
	g_pcPokes = new PCPokeList();
	g_pcPokes->pending = pokes;
	g_pcPokes->minPC = 0xFFFFFFFF;
	g_pcPokes->maxPC = 0;
	for (const PCPoke &p : pokes) {
		g_pcPokes->minPC = std::min(g_pcPokes->minPC, p.pc);
		g_pcPokes->maxPC = std::max(g_pcPokes->maxPC, p.pc);
	}
}

void PCPoke_Apply(PCPokeList *list, u32 pc) {
	bool hit = false;
	for (const PCPoke &p : list->pending) {
		if (p.pc == pc) {
			hit = true;
			if (MemPoke_Apply(p.poke))
				fprintf(stderr, "poke %08x = %x (%u bytes) at pc %08x\n", p.poke.addr, p.poke.value, p.poke.width, pc);
		}
	}
	if (!hit)
		return;
	list->pending.erase(std::remove_if(list->pending.begin(), list->pending.end(), [pc](const PCPoke &p) { return p.pc == pc; }), list->pending.end());
	if (list->pending.empty()) {
		g_pcPokes = nullptr;
		delete list;
	}
}

void PCPoke_Shutdown() {
	delete g_pcPokes;
	g_pcPokes = nullptr;
}
