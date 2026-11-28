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

// Session record, little endian. func == 0 marks a tag: from = tag id, its text is in the tag list.
// count > 1 means that many identical entries in a row, at time_us of the first.
#pragma pack(push, 1)
struct FuncTraceRecord {
	u64 time_us;
	u32 func;
	u32 from;
	u32 ra;
	u32 count;
};
#pragma pack(pop)

struct FuncTraceSession;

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
	FuncTraceSession *session;
};

extern FuncTrace *g_funcTrace;

// funcList has one function per line, address first (hex, optional 0x). logPath and sessionDir may be empty.
// A session writes every entry with its emulated time to sessionDir/trace-NN.bin.zst and reads tags appended
// to sessionDir/tags.in ("wall_time<TAB>text" per line) into tags-NN.tsv.
bool FuncTrace_Init(const Path &funcList, const Path &logPath, u64 logMax, const Path &sessionDir);
// Called from the vblank handler: picks up new lines in tags.in.
void FuncTrace_PollTags();
// Starts and stops a trace from g_Config.sTraceFuncs/sTraceSession around a game run, if no trace is active.
// Returns true if tracing is on, so the caller runs the interpreter.
bool FuncTrace_StartFromConfig();
void FuncTrace_StopFromConfig();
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
