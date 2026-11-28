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
#include <cinttypes>
#include <cstdlib>

#include "Common/File/FileUtil.h"
#include "Common/Log.h"
#include "Core/MIPS/MIPS.h"
#include "Core/MIPS/MIPSFuncTrace.h"

FuncTrace *g_funcTrace = nullptr;

static bool LoadFuncStarts(const Path &funcList, std::vector<u32> *starts) {
	FILE *f = File::OpenCFile(funcList, "r");
	if (!f) {
		ERROR_LOG(Log::CPU, "%s: can't open %s", __func__, funcList.c_str());
		return false;
	}
	char line[512];
	while (fgets(line, sizeof(line), f)) {
		char *end = nullptr;
		const unsigned long addr = strtoul(line, &end, 16);
		if (end != line && addr != 0 && (addr & 3) == 0)
			starts->push_back((u32)addr);
	}
	fclose(f);
	std::sort(starts->begin(), starts->end());
	starts->erase(std::unique(starts->begin(), starts->end()), starts->end());
	return !starts->empty();
}

bool FuncTrace_Init(const Path &funcList, const Path &logPath, u64 logMax) {
	std::vector<u32> starts;
	if (!LoadFuncStarts(funcList, &starts))
		return false;

	FuncTrace *trace = new FuncTrace{};
	trace->baseAddr = starts.front();
	const u32 numWords = ((starts.back() - trace->baseAddr) >> 2) + 1;
	trace->bitmap.resize((numWords + 31) / 32);
	trace->funcs.resize(starts.size());
	for (size_t i = 0; i < starts.size(); i++) {
		const u32 index = (starts[i] - trace->baseAddr) >> 2;
		trace->bitmap[index >> 5] |= 1U << (index & 31);
		trace->funcs[i].start = starts[i];
		trace->funcs[i].end = i + 1 < starts.size() ? starts[i + 1] : 0xFFFFFFFF;
	}
	if (!logPath.empty()) {
		trace->log = File::OpenCFile(logPath, "w");
		if (!trace->log)
			ERROR_LOG(Log::CPU, "%s: can't open %s", __func__, logPath.c_str());
		trace->logMax = logMax;
	}
	g_funcTrace = trace;
	INFO_LOG(Log::CPU, "Function trace on: %d starts", (int)starts.size());
	return true;
}

void FuncTrace_RecordEntry(FuncTrace *trace, const MIPSState *mips, u32 pc) {
	const u32 prev = trace->prevPC;
	// Straight-line flow into the next function is not a call.
	if (prev + 4 == pc)
		return;
	auto it = std::lower_bound(trace->funcs.begin(), trace->funcs.end(), pc, [](const FuncTraceStats &s, u32 addr) {
		return s.start < addr;
	});
	FuncTraceStats &stats = *it;
	const u32 ra = mips->r[MIPS_REG_RA];
	// A branch from the function's own body to its start is a loop, unless it linked (recursion).
	// After a jal or jalr, prev is the delay slot and ra is the address after it.
	if (prev >= stats.start && prev < stats.end && ra != prev + 4)
		return;

	stats.count++;
	// prev is the delay slot of the jump that got here, unless a thread switch or HLE call did.
	const u32 from = prev - 4;
	bool known = false;
	for (u32 i = 0; i < stats.numCallers; i++)
		known = known || stats.callers[i] == from;
	if (!known && stats.numCallers < 4)
		stats.callers[stats.numCallers++] = from;
	if (stats.numArgs < 4) {
		u32 *args = stats.args[stats.numArgs++];
		for (int i = 0; i < 4; i++)
			args[i] = mips->r[MIPS_REG_A0 + i];
		args[4] = ra;
	}

	if (trace->log && trace->logCount < trace->logMax) {
		fprintf(trace->log, "%08x %08x %08x %08x %08x %08x %08x\n", pc, from, ra,
			mips->r[MIPS_REG_A0], mips->r[MIPS_REG_A0 + 1], mips->r[MIPS_REG_A0 + 2], mips->r[MIPS_REG_A0 + 3]);
		trace->logCount++;
	}
}

bool FuncTrace_Write(const Path &outPath) {
	const FuncTrace *trace = g_funcTrace;
	if (!trace)
		return false;
	FILE *f = File::OpenCFile(outPath, "w");
	if (!f) {
		ERROR_LOG(Log::CPU, "%s: can't open %s", __func__, outPath.c_str());
		return false;
	}
	// callers: address of the jump or branch. args: a0,a1,a2,a3,ra per entry, ';' between entries.
	fprintf(f, "addr\tcount\tcallers\targs\n");
	for (const FuncTraceStats &stats : trace->funcs) {
		if (stats.count == 0)
			continue;
		fprintf(f, "0x%08X\t%" PRIu64 "\t", stats.start, stats.count);
		for (u32 i = 0; i < stats.numCallers; i++)
			fprintf(f, "%s0x%08X", i ? "," : "", stats.callers[i]);
		fprintf(f, "\t");
		for (u32 i = 0; i < stats.numArgs; i++) {
			const u32 *args = stats.args[i];
			fprintf(f, "%s%08X,%08X,%08X,%08X,%08X", i ? ";" : "", args[0], args[1], args[2], args[3], args[4]);
		}
		fprintf(f, "\n");
	}
	fclose(f);
	return true;
}

void FuncTrace_Shutdown() {
	FuncTrace *trace = g_funcTrace;
	g_funcTrace = nullptr;
	if (!trace)
		return;
	if (trace->log)
		fclose(trace->log);
	delete trace;
}
