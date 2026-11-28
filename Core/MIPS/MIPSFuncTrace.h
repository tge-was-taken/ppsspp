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

#include <cstdio>
#include <vector>

#include "Common/CommonTypes.h"
#include "Common/File/Path.h"

struct MIPSState;

// Counts entries into a list of function start addresses. The interpreter run loops check each PC.
struct FuncTraceStats {
	u32 start;
	// The next listed start, so a branch back to this function's start from its own body isn't a call.
	u32 end;
	u64 count;
	u32 numCallers;
	u32 callers[4];
	u32 numArgs;
	// a0, a1, a2, a3, ra at the first entries.
	u32 args[4][5];
};

struct FuncTrace {
	u32 baseAddr;
	// One bit per instruction word from baseAddr, set at each function start.
	std::vector<u32> bitmap;
	// Sorted by start.
	std::vector<FuncTraceStats> funcs;
	u32 prevPC;
	FILE *log;
	u64 logCount;
	u64 logMax;
};

extern FuncTrace *g_funcTrace;

// funcList has one function per line, address first (hex, optional 0x). logPath may be empty.
bool FuncTrace_Init(const Path &funcList, const Path &logPath, u64 logMax);
void FuncTrace_RecordEntry(FuncTrace *trace, const MIPSState *mips, u32 pc);
bool FuncTrace_Write(const Path &outPath);
void FuncTrace_Shutdown();

inline void FuncTrace_CheckPC(const MIPSState *mips, u32 pc) {
	FuncTrace *trace = g_funcTrace;
	if (!trace)
		return;
	const u32 index = (pc - trace->baseAddr) >> 2;
	if (index < trace->bitmap.size() * 32 && ((trace->bitmap[index >> 5] >> (index & 31)) & 1) != 0)
		FuncTrace_RecordEntry(trace, mips, pc);
	trace->prevPC = pc;
}
