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
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "Common/CommonTypes.h"
#include "Common/File/Path.h"

struct MIPSState;
struct HLEFunction;

// Records per-call input and output state of selected functions in the interpreter, and replays it
// against a candidate implementation.
struct VecSyscall {
	std::string module;
	std::string name;
	std::vector<u32> args;
	u32 ret;
	// False if the syscall switched threads, so its return value wasn't seen.
	bool hasRet;
};

// Byte state of one 4 KB page touched during a call.
struct VecPage {
	enum : u8 { READ = 1, WRITTEN = 2, TOUCHED = 4 };
	u8 flags[4096];
	// The value before the call's first access.
	u8 first[4096];
};

// a0-a3, t0-t3, sp, k0 (the thread-local pointer).
static const int VEC_REGS_IN = 10;

struct VecCapture {
	s32 func;
	u32 entryPC;
	u32 ra;
	u32 sp;
	// [stackLo, sp) is excluded from reads and writes (locals).
	u32 stackLo;
	u64 startCount;
	u64 callId;
	u32 regsIn[VEC_REGS_IN];
	u32 fregsIn[8];
	// v0, v1, f0 at entry: replay starts from them, so a function that leaves them alone still matches.
	u32 retIn[3];
	// s0-s7, gp, fp, f20-f31. Not arguments, but code can read their stale copies saved on the stack.
	u32 savedIn[22];
	u32 vfpuIn[128];
	std::unordered_map<u32, std::unique_ptr<VecPage>> pages;
	u32 lastPageIndex;
	VecPage *lastPage;
	std::vector<VecSyscall> syscalls;
	// Times another thread ran during the call. Its writes can't be replayed.
	u32 threadSwitches;
};

struct VecRange {
	u32 addr;
	std::vector<u8> data;
};

struct VecResult {
	u32 regsOut[2];
	u32 fregsOut[1];
	std::vector<VecRange> reads;
	std::vector<VecRange> writes;
	// Value before the call of each written byte, same layout as writes.
	std::vector<VecRange> writesBefore;
	std::vector<VecSyscall> syscalls;
	u64 icount;
};

struct VecFunc {
	u32 start;
	std::string name;
	u64 calls;
	u32 recorded;
	std::unordered_set<u64> inputHashes;
};

struct VecThread {
	// Innermost last.
	std::vector<VecCapture> captures;
	// Instructions run while this thread had a capture active.
	u64 icount;
};

struct FuncVectors {
	u32 baseAddr;
	std::vector<u32> bitmap;
	// Sorted by start.
	std::vector<VecFunc> funcs;
	std::unordered_map<u32, VecThread> threads;
	// The current PSP thread's.
	VecThread *cur;
	u32 thread;
	u32 syscallThread;
	std::thread::id hostThread;
	u32 prevPC;
	u32 maxPerFunc;
	bool includeStack;
	FILE *out;
	u64 written;
	u64 dropped;
};

extern FuncVectors *g_funcVectors;
// True while the current thread has an active capture. The memory hooks test only this.
extern bool g_funcVecCapturing;

bool FuncVectors_Init(const Path &funcList, const Path &outPath, u32 maxPerFunc, bool includeStack);
void FuncVectors_Shutdown();

void FuncVectors_Enter(FuncVectors *fv, const MIPSState *mips, u32 pc);
void FuncVectors_Leave(FuncVectors *fv, const MIPSState *mips, u32 pc);
void FuncVectors_RecordMemOp(const MIPSState *mips, u32 op, u32 addr);
void FuncVectors_RecordRange(u32 addr, u32 size, bool write);
void FuncVectors_RecordHLEAccess(u32 addr, u32 size, bool write);
void FuncVectors_RecordSyscall(const MIPSState *mips, std::string_view module, const HLEFunction *info);
void FuncVectors_RecordSyscallReturn(const MIPSState *mips);
void FuncVectors_SetThread(u32 thread);

// Runs the code at loadAddr (or each vector's entry_pc if objectPath is empty) on each vector in vectorsPath.
bool FuncVectors_Replay(const Path &vectorsPath, const std::string &objectPath, u32 loadAddr, u32 funcFilter);

// Called before each interpreted instruction.
inline void FuncVectors_CheckPC(const MIPSState *mips, u32 pc) {
	FuncVectors *fv = g_funcVectors;
	if (!fv)
		return;
	if (g_funcVecCapturing) {
		fv->cur->icount++;
		FuncVectors_Leave(fv, mips, pc);
	}
	const u32 index = (pc - fv->baseAddr) >> 2;
	if (index < fv->bitmap.size() * 32 && ((fv->bitmap[index >> 5] >> (index & 31)) & 1) != 0)
		FuncVectors_Enter(fv, mips, pc);
	fv->prevPC = pc;
}

// Called by the interpreter's load and store ops before they access memory.
inline void FuncVectors_CheckMemOp(const MIPSState *mips, u32 op, u32 addr) {
	if (g_funcVecCapturing)
		FuncVectors_RecordMemOp(mips, op, addr);
}

inline void FuncVectors_CheckHLEAccess(u32 addr, u32 size, bool write) {
	if (g_funcVecCapturing)
		FuncVectors_RecordHLEAccess(addr, size, write);
}

inline void FuncVectors_CheckThreadSwitch(u32 thread) {
	if (g_funcVectors)
		FuncVectors_SetThread(thread);
}
