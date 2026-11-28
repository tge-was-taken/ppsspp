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
#include <cstring>
#include <map>

#include "Common/Data/Format/JSONReader.h"
#include "Common/File/FileUtil.h"
#include "Common/Log.h"
#include "Common/StringUtils.h"
#include "Core/Core.h"
#include "Core/ELF/PSPElfTypes.h"
#include "Core/HLE/HLE.h"
#include "Core/HLE/sceKernelMemory.h"
#include "Core/HLE/sceKernelThread.h"
#include "Core/MemMap.h"
#include "Core/MIPS/MIPS.h"
#include "Core/MIPS/MIPSFuncVectors.h"
#include "Core/SaveState.h"

FuncVectors *g_funcVectors = nullptr;
bool g_funcVecCapturing = false;

static const u32 MAX_DEPTH = 32;
static const u64 MAX_CALL_INSTRUCTIONS = 50000000;
static const u32 TRAP_ADDR = 0x08000000;
static const char *const REG_IN_NAMES[VEC_REGS_IN] = { "a0", "a1", "a2", "a3", "t0", "t1", "t2", "t3", "sp", "k0" };
static const int REG_IN_INDEX[VEC_REGS_IN] = { 4, 5, 6, 7, 8, 9, 10, 11, MIPS_REG_SP, MIPS_REG_K0 };
// The PSP EABI passes floats in f12-f19.
static const char *const FREG_IN_NAMES[8] = { "f12", "f13", "f14", "f15", "f16", "f17", "f18", "f19" };
static const int SAVED_REGS[10] = { 16, 17, 18, 19, 20, 21, 22, 23, MIPS_REG_GP, MIPS_REG_FP };
static const char *const SAVED_NAMES[22] = { "s0", "s1", "s2", "s3", "s4", "s5", "s6", "s7", "gp", "fp",
	"f20", "f21", "f22", "f23", "f24", "f25", "f26", "f27", "f28", "f29", "f30", "f31" };

static bool LoadFuncList(const Path &funcList, std::vector<VecFunc> *funcs) {
	FILE *f = File::OpenCFile(funcList, "r");
	if (!f) {
		ERROR_LOG(Log::CPU, "%s: can't open %s", __func__, funcList.c_str());
		return false;
	}
	char line[512];
	while (fgets(line, sizeof(line), f)) {
		char *end = nullptr;
		const unsigned long addr = strtoul(line, &end, 16);
		if (end == line || addr == 0 || (addr & 3) != 0)
			continue;
		while (*end == ' ' || *end == '\t')
			end++;
		const size_t len = strcspn(end, " \t\r\n");
		VecFunc func{};
		func.start = (u32)addr;
		func.name = len ? std::string(end, len) : StringFromFormat("func_%08x", (u32)addr);
		funcs->push_back(func);
	}
	fclose(f);
	std::sort(funcs->begin(), funcs->end(), [](const VecFunc &a, const VecFunc &b) { return a.start < b.start; });
	funcs->erase(std::unique(funcs->begin(), funcs->end(), [](const VecFunc &a, const VecFunc &b) { return a.start == b.start; }), funcs->end());
	return !funcs->empty();
}

static FuncVectors *CreateFuncVectors(u32 maxPerFunc, bool includeStack) {
	FuncVectors *fv = new FuncVectors{};
	fv->maxPerFunc = maxPerFunc;
	fv->includeStack = includeStack;
	fv->cur = &fv->threads[0];
	return fv;
}

bool FuncVectors_Init(const Path &funcList, const Path &outPath, u32 maxPerFunc, bool includeStack) {
	std::vector<VecFunc> funcs;
	if (!LoadFuncList(funcList, &funcs))
		return false;
	FILE *out = File::OpenCFile(outPath, "w");
	if (!out) {
		ERROR_LOG(Log::CPU, "%s: can't open %s", __func__, outPath.c_str());
		return false;
	}
	FuncVectors *fv = CreateFuncVectors(maxPerFunc, includeStack);
	fv->out = out;
	fv->funcs = std::move(funcs);
	fv->baseAddr = fv->funcs.front().start;
	const u32 numWords = ((fv->funcs.back().start - fv->baseAddr) >> 2) + 1;
	fv->bitmap.resize((numWords + 31) / 32);
	for (const VecFunc &func : fv->funcs) {
		const u32 index = (func.start - fv->baseAddr) >> 2;
		fv->bitmap[index >> 5] |= 1U << (index & 31);
	}
	g_funcVectors = fv;
	INFO_LOG(Log::CPU, "Function vectors on: %d functions", (int)fv->funcs.size());
	return true;
}

void FuncVectors_Shutdown() {
	FuncVectors *fv = g_funcVectors;
	g_funcVectors = nullptr;
	g_funcVecCapturing = false;
	if (!fv)
		return;
	if (fv->out) {
		fclose(fv->out);
		u32 funcsWithVectors = 0;
		for (const VecFunc &func : fv->funcs)
			funcsWithVectors += func.recorded != 0;
		fprintf(stderr, "Function vectors: %llu written for %u functions, %llu duplicates skipped\n", fv->written, funcsWithVectors, fv->dropped);
	}
	delete fv;
}

static void PushCapture(FuncVectors *fv, const MIPSState *mips, s32 func, u32 pc, u32 stackLo) {
	fv->hostThread = std::this_thread::get_id();
	fv->cur->captures.emplace_back();
	VecCapture &c = fv->cur->captures.back();
	c.func = func;
	c.entryPC = pc;
	c.ra = mips->r[MIPS_REG_RA];
	c.sp = mips->r[MIPS_REG_SP];
	c.stackLo = stackLo;
	c.startCount = fv->cur->icount;
	c.lastPage = nullptr;
	c.threadSwitches = 0;
	for (int i = 0; i < VEC_REGS_IN; i++)
		c.regsIn[i] = mips->r[REG_IN_INDEX[i]];
	for (int i = 0; i < 8; i++)
		c.fregsIn[i] = mips->fi[12 + i];
	c.retIn[0] = mips->r[MIPS_REG_V0];
	c.retIn[1] = mips->r[MIPS_REG_V1];
	c.retIn[2] = mips->fi[0];
	for (int i = 0; i < 10; i++)
		c.savedIn[i] = mips->r[SAVED_REGS[i]];
	for (int i = 0; i < 12; i++)
		c.savedIn[10 + i] = mips->fi[20 + i];
	memcpy(c.vfpuIn, mips->vi, sizeof(c.vfpuIn));
	g_funcVecCapturing = true;
}

void FuncVectors_Enter(FuncVectors *fv, const MIPSState *mips, u32 pc) {
	// Straight-line flow into the next function is not a call.
	if (fv->prevPC + 4 == pc || fv->cur->captures.size() >= MAX_DEPTH)
		return;
	// The thread switch hook can miss the thread a savestate starts on.
	if ((u32)__KernelGetCurThread() != fv->thread)
		FuncVectors_SetThread((u32)__KernelGetCurThread());
	const u32 sp = mips->r[MIPS_REG_SP];
	if (!fv->cur->captures.empty()) {
		const VecCapture &top = fv->cur->captures.back();
		// A loop back to the start, or a tail call to itself.
		if (top.entryPC == pc && top.sp == sp && top.ra == mips->r[MIPS_REG_RA])
			return;
	}
	auto it = std::lower_bound(fv->funcs.begin(), fv->funcs.end(), pc, [](const VecFunc &f, u32 addr) {
		return f.start < addr;
	});
	VecFunc &func = *it;
	func.calls++;
	if (func.recorded >= fv->maxPerFunc)
		return;
	const u32 stackLo = fv->includeStack ? sp : __KernelGetCurThreadStackStart();
	PushCapture(fv, mips, (s32)(it - fv->funcs.begin()), pc, stackLo);
	fv->cur->captures.back().callId = func.calls - 1;
}

static void CollectRanges(const VecCapture &c, u8 flag, bool before, std::vector<VecRange> *ranges) {
	std::vector<u32> pageIndexes;
	for (const auto &page : c.pages)
		pageIndexes.push_back(page.first);
	std::sort(pageIndexes.begin(), pageIndexes.end());
	for (u32 pageIndex : pageIndexes) {
		const VecPage *page = c.pages.at(pageIndex).get();
		for (u32 i = 0; i < 4096; i++) {
			if ((page->flags[i] & flag) == 0)
				continue;
			const u32 addr = (pageIndex << 12) | i;
			// Locals aren't outputs, but stack bytes read before being written (padding, say) are inputs.
			if (flag == VecPage::WRITTEN && addr >= c.stackLo && addr < c.sp)
				continue;
			const u8 value = before ? page->first[i] : Memory::ReadUnchecked_U8(addr);
			if (ranges->empty() || ranges->back().addr + (u32)ranges->back().data.size() != addr)
				ranges->push_back(VecRange{ addr, {} });
			ranges->back().data.push_back(value);
		}
	}
}

static void CollectResult(const VecCapture &c, const MIPSState *mips, VecResult *res) {
	res->regsOut[0] = mips->r[MIPS_REG_V0];
	res->regsOut[1] = mips->r[MIPS_REG_V1];
	res->fregsOut[0] = mips->fi[0];
	CollectRanges(c, VecPage::READ, true, &res->reads);
	CollectRanges(c, VecPage::WRITTEN, false, &res->writes);
	CollectRanges(c, VecPage::WRITTEN, true, &res->writesBefore);
	res->syscalls = c.syscalls;
}

static u64 HashInput(const VecCapture &c, const VecResult &res) {
	u64 h = 0xcbf29ce484222325ULL;
	auto mix = [&h](const void *p, size_t n) {
		for (size_t i = 0; i < n; i++)
			h = (h ^ ((const u8 *)p)[i]) * 0x100000001b3ULL;
	};
	mix(c.regsIn, sizeof(c.regsIn));
	mix(c.fregsIn, sizeof(c.fregsIn));
	for (const VecRange &r : res.reads) {
		mix(&r.addr, sizeof(r.addr));
		mix(r.data.data(), r.data.size());
	}
	return h;
}

static void WriteRanges(FILE *f, const std::vector<VecRange> &ranges) {
	fputc('[', f);
	for (size_t i = 0; i < ranges.size(); i++) {
		fprintf(f, "%s[\"%08x\",%u,\"", i ? "," : "", ranges[i].addr, (u32)ranges[i].data.size());
		for (u8 b : ranges[i].data)
			fprintf(f, "%02x", b);
		fputs("\"]", f);
	}
	fputc(']', f);
}

static void WriteVector(FuncVectors *fv, const VecCapture &c, const VecResult &res) {
	FILE *f = fv->out;
	const VecFunc &func = fv->funcs[c.func];
	fprintf(f, "{\"func\":\"%s\",\"entry_pc\":\"%08x\",\"call_id\":%llu,\"regs_in\":{", func.name.c_str(), c.entryPC, c.callId);
	for (int i = 0; i < VEC_REGS_IN; i++)
		fprintf(f, "%s\"%s\":\"%08x\"", i ? "," : "", REG_IN_NAMES[i], c.regsIn[i]);
	fputs("},\"fregs_in\":{", f);
	for (int i = 0; i < 8; i++)
		fprintf(f, "%s\"%s\":\"%08x\"", i ? "," : "", FREG_IN_NAMES[i], c.fregsIn[i]);
	fprintf(f, "},\"ret_in\":{\"v0\":\"%08x\",\"v1\":\"%08x\",\"f0\":\"%08x\"},\"stack_lo\":\"%08x\",", c.retIn[0], c.retIn[1], c.retIn[2], c.stackLo);
	fputs("\"saved_in\":{", f);
	for (int i = 0; i < 22; i++)
		fprintf(f, "%s\"%s\":\"%08x\"", i ? "," : "", SAVED_NAMES[i], c.savedIn[i]);
	fputs("},\"vfpu_in\":\"", f);
	for (int i = 0; i < 128; i++)
		fprintf(f, "%08x", c.vfpuIn[i]);
	fputs("\",\"reads\":", f);
	WriteRanges(f, res.reads);
	fprintf(f, ",\"regs_out\":{\"v0\":\"%08x\",\"v1\":\"%08x\"},\"fregs_out\":{\"f0\":\"%08x\"},\"writes\":", res.regsOut[0], res.regsOut[1], res.fregsOut[0]);
	WriteRanges(f, res.writes);
	fputs(",\"syscalls\":[", f);
	for (size_t i = 0; i < res.syscalls.size(); i++) {
		const VecSyscall &s = res.syscalls[i];
		fprintf(f, "%s{\"module\":\"%s\",\"name\":\"%s\",\"args\":[", i ? "," : "", s.module.c_str(), s.name.c_str());
		for (size_t j = 0; j < s.args.size(); j++)
			fprintf(f, "%s\"%08x\"", j ? "," : "", s.args[j]);
		if (s.hasRet)
			fprintf(f, "],\"ret\":\"%08x\"}", s.ret);
		else
			fputs("],\"ret\":null}", f);
	}
	fprintf(f, "],\"icount\":%llu,\"thread_switches\":%u}\n", res.icount, c.threadSwitches);
}

static void FinishCapture(FuncVectors *fv, const VecCapture &c, const MIPSState *mips) {
	VecResult res;
	CollectResult(c, mips, &res);
	res.icount = fv->cur->icount - c.startCount;
	VecFunc &func = fv->funcs[c.func];
	if (func.recorded >= fv->maxPerFunc || !func.inputHashes.insert(HashInput(c, res)).second) {
		fv->dropped++;
		return;
	}
	func.recorded++;
	fv->written++;
	WriteVector(fv, c, res);
}

void FuncVectors_Leave(FuncVectors *fv, const MIPSState *mips, u32 pc) {
	const u32 sp = mips->r[MIPS_REG_SP];
	while (!fv->cur->captures.empty()) {
		const VecCapture &top = fv->cur->captures.back();
		if (pc == top.ra && sp == top.sp) {
			FinishCapture(fv, top, mips);
		} else if (sp <= top.sp && fv->cur->icount - top.startCount <= MAX_CALL_INSTRUCTIONS) {
			break;
		}
		// Finished, or left without returning (stack popped past the entry, or never returned).
		fv->cur->captures.pop_back();
	}
	g_funcVecCapturing = !fv->cur->captures.empty();
}

static VecPage *GetPage(VecCapture &c, u32 pageIndex) {
	if (c.lastPage && c.lastPageIndex == pageIndex)
		return c.lastPage;
	std::unique_ptr<VecPage> &page = c.pages[pageIndex];
	if (!page)
		page = std::make_unique<VecPage>();
	c.lastPageIndex = pageIndex;
	c.lastPage = page.get();
	return c.lastPage;
}

void FuncVectors_RecordRange(u32 addr, u32 size, bool write) {
	FuncVectors *fv = g_funcVectors;
	addr &= 0x3FFFFFFF;
	if (!fv || !Memory::IsValidRange(addr, size))
		return;
	const u8 *mem = Memory::GetPointerUnchecked(addr);
	for (VecCapture &c : fv->cur->captures) {
		for (u32 i = 0; i < size; i++) {
			const u32 a = addr + i;
			VecPage *page = GetPage(c, a >> 12);
			u8 &flags = page->flags[a & 4095];
			if ((flags & VecPage::TOUCHED) == 0) {
				flags = VecPage::TOUCHED | (write ? VecPage::WRITTEN : VecPage::READ);
				page->first[a & 4095] = mem[i];
			} else if (write) {
				flags |= VecPage::WRITTEN;
			}
		}
	}
}

// Bytes touched by lwl/lwr/swl/swr and lvl.q/lvr.q/svl.q/svr.q.
static void GetUnalignedRange(u32 op, u32 addr, u32 *start, u32 *size) {
	switch (op >> 26) {
	case 34: case 42:
		*start = addr & ~3;
		*size = (addr & 3) + 1;
		break;
	case 38: case 46:
		*start = addr;
		*size = 4 - (addr & 3);
		break;
	default: {
		const u32 offset = (addr >> 2) & 3;
		if ((op & 2) == 0) {
			*start = (addr & ~3) - 4 * offset;
			*size = 4 * (offset + 1);
		} else {
			*start = addr & ~3;
			*size = 4 * (4 - offset);
		}
		break;
	}
	}
}

void FuncVectors_RecordMemOp(const MIPSState *mips, u32 op, u32 addr) {
	u32 start = addr;
	u32 size = 4;
	bool write = false;
	switch (op >> 26) {
	case 32: case 36: size = 1; break;
	case 33: case 37: size = 2; break;
	case 35: case 48: case 49: case 50: break;
	case 54: size = 16; break;
	case 40: size = 1; write = true; break;
	case 41: size = 2; write = true; break;
	case 43: case 56: case 57: case 58: write = true; break;
	case 62: size = 16; write = true; break;
	case 34: case 38: case 53:
		GetUnalignedRange(op, addr, &start, &size);
		break;
	case 42: case 46: case 61:
		GetUnalignedRange(op, addr, &start, &size);
		write = true;
		break;
	default:
		return;
	}
	FuncVectors_RecordRange(start, size, write);
}

void FuncVectors_RecordHLEAccess(u32 addr, u32 size, bool write) {
	FuncVectors *fv = g_funcVectors;
	// The GPU notifies from its own thread, and GE writes to VRAM aren't the call's.
	if (!fv || std::this_thread::get_id() != fv->hostThread || Memory::IsVRAMAddress(addr))
		return;
	FuncVectors_RecordRange(addr, size, write);
}

void FuncVectors_RecordSyscall(const MIPSState *mips, std::string_view module, const HLEFunction *info) {
	FuncVectors *fv = g_funcVectors;
	VecSyscall s{};
	s.module = module;
	s.name = info->name ? info->name : "";
	const size_t numArgs = std::min(info->argmask ? strlen(info->argmask) : 0, (size_t)8);
	for (size_t i = 0; i < numArgs; i++)
		s.args.push_back(mips->r[MIPS_REG_A0 + i]);
	for (VecCapture &c : fv->cur->captures)
		c.syscalls.push_back(s);
	fv->syscallThread = fv->thread;
}

void FuncVectors_RecordSyscallReturn(const MIPSState *mips) {
	FuncVectors *fv = g_funcVectors;
	if (!fv || (u32)__KernelGetCurThread() != fv->syscallThread)
		return;
	for (VecCapture &c : fv->cur->captures) {
		if (!c.syscalls.empty()) {
			c.syscalls.back().ret = mips->r[MIPS_REG_V0];
			c.syscalls.back().hasRet = true;
		}
	}
}

void FuncVectors_SetThread(u32 thread) {
	FuncVectors *fv = g_funcVectors;
	if (thread != fv->thread && fv->cur) {
		for (VecCapture &c : fv->cur->captures)
			c.threadSwitches++;
	}
	fv->thread = thread;
	fv->cur = &fv->threads[thread];
	g_funcVecCapturing = !fv->cur->captures.empty();
}

struct ReplayVector {
	std::string func;
	u32 entryPC;
	u64 callId;
	u32 regsIn[VEC_REGS_IN];
	u32 fregsIn[8];
	u32 retIn[3];
	u32 savedIn[22];
	bool hasSavedIn;
	u32 vfpuIn[128];
	bool hasVfpuIn;
	u32 stackLo;
	std::vector<VecRange> reads;
	std::vector<VecRange> writes;
	u32 regsOut[2];
	u32 fregsOut[1];
	std::vector<std::string> syscalls;
	u64 icount;
};

static u32 ParseHex(const char *s) {
	return s ? (u32)strtoul(s, nullptr, 16) : 0;
}

static bool ParseRanges(const json::JsonGet &obj, const char *name, std::vector<VecRange> *ranges) {
	const JsonNode *node = obj.getArray(name);
	if (!node)
		return false;
	for (const JsonNode *item : node->value) {
		std::vector<JsonValue> fields;
		for (const JsonNode *field : item->value)
			fields.push_back(field->value);
		if (fields.size() != 3 || fields[0].getTag() != JSON_STRING || fields[2].getTag() != JSON_STRING)
			return false;
		VecRange range{ ParseHex(fields[0].toString()), {} };
		const char *hex = fields[2].toString();
		for (size_t i = 0; hex[i] && hex[i + 1]; i += 2) {
			const char byte[3] = { hex[i], hex[i + 1], 0 };
			range.data.push_back((u8)strtoul(byte, nullptr, 16));
		}
		ranges->push_back(std::move(range));
	}
	return true;
}

static std::string DescribeSyscall(const std::string &module, const std::string &name, const std::vector<u32> &args) {
	std::string s = module + "::" + name + "(";
	for (size_t i = 0; i < args.size(); i++)
		s += StringFromFormat("%s%08x", i ? "," : "", args[i]);
	return s + ")";
}

static bool ParseVector(const std::string &line, ReplayVector *v) {
	json::JsonReader reader(line.data(), line.size());
	if (!reader.ok())
		return false;
	const json::JsonGet root = reader.root();
	v->func = root.getStringOr("func", "");
	v->entryPC = ParseHex(root.getStringOrNull("entry_pc"));
	v->callId = (u64)root.getFloat("call_id", 0.0);
	const json::JsonGet regsIn = root.getDict("regs_in");
	for (int i = 0; i < VEC_REGS_IN; i++)
		v->regsIn[i] = ParseHex(regsIn.getStringOrNull(REG_IN_NAMES[i]));
	const json::JsonGet fregsIn = root.getDict("fregs_in");
	for (int i = 0; i < 8; i++)
		v->fregsIn[i] = ParseHex(fregsIn.getStringOrNull(FREG_IN_NAMES[i]));
	const json::JsonGet retIn = root.getDict("ret_in");
	v->retIn[0] = ParseHex(retIn.getStringOrNull("v0"));
	v->retIn[1] = ParseHex(retIn.getStringOrNull("v1"));
	v->retIn[2] = ParseHex(retIn.getStringOrNull("f0"));
	v->stackLo = ParseHex(root.getStringOrNull("stack_lo"));
	v->hasSavedIn = root.hasChild("saved_in", JSON_OBJECT);
	if (v->hasSavedIn) {
		const json::JsonGet savedIn = root.getDict("saved_in");
		for (int i = 0; i < 22; i++)
			v->savedIn[i] = ParseHex(savedIn.getStringOrNull(SAVED_NAMES[i]));
	}
	const char *vfpuIn = root.getStringOrNull("vfpu_in");
	v->hasVfpuIn = vfpuIn && strlen(vfpuIn) == 128 * 8;
	for (int i = 0; v->hasVfpuIn && i < 128; i++) {
		char word[9] = {};
		memcpy(word, vfpuIn + i * 8, 8);
		v->vfpuIn[i] = (u32)strtoul(word, nullptr, 16);
	}
	const json::JsonGet regsOut = root.getDict("regs_out");
	v->regsOut[0] = ParseHex(regsOut.getStringOrNull("v0"));
	v->regsOut[1] = ParseHex(regsOut.getStringOrNull("v1"));
	v->fregsOut[0] = ParseHex(root.getDict("fregs_out").getStringOrNull("f0"));
	v->icount = (u64)root.getFloat("icount", 0.0);
	if (const JsonNode *syscalls = root.getArray("syscalls")) {
		for (const JsonNode *item : syscalls->value) {
			const json::JsonGet s(item->value);
			std::vector<u32> args;
			if (const JsonNode *argList = s.getArray("args")) {
				for (const JsonNode *arg : argList->value)
					args.push_back(arg->value.getTag() == JSON_STRING ? ParseHex(arg->value.toString()) : 0);
			}
			v->syscalls.push_back(DescribeSyscall(s.getStringOr("module", ""), s.getStringOr("name", ""), args));
		}
	}
	return v->entryPC != 0 && ParseRanges(root, "reads", &v->reads) && ParseRanges(root, "writes", &v->writes);
}

static bool CopyToRAM(u32 addr, const char *src, u32 fileSize, u32 memSize) {
	if (!Memory::IsValidRange(addr, memSize)) {
		fprintf(stderr, "%s: %08x+%x is not valid memory\n", __func__, addr, memSize);
		return false;
	}
	if (userMemory.AllocAt(addr, memSize, "FuncVectorsReplay") == (u32)-1)
		fprintf(stderr, "%s: warning: %08x+%x is not free user memory\n", __func__, addr, memSize);
	u8 *dst = Memory::GetPointerWriteUnchecked(addr);
	memcpy(dst, src, fileSize);
	memset(dst + fileSize, 0, memSize - fileSize);
	return true;
}

// Copies the candidate into RAM: an ELF's PT_LOAD segments at their addresses, or a raw binary at loadAddr.
static bool LoadObject(const std::string &path, u32 loadAddr) {
	std::string data;
	if (!File::ReadBinaryFileToString(Path(path), &data)) {
		fprintf(stderr, "%s: can't read %s\n", __func__, path.c_str());
		return false;
	}
	const Elf32_Ehdr *ehdr = (const Elf32_Ehdr *)data.data();
	if (data.size() < sizeof(Elf32_Ehdr) || memcmp(data.data(), "\x7f" "ELF", 4) != 0)
		return CopyToRAM(loadAddr, data.data(), (u32)data.size(), (u32)data.size());
	if (ehdr->e_type != ET_EXEC || ehdr->e_phoff + (size_t)ehdr->e_phnum * sizeof(Elf32_Phdr) > data.size()) {
		fprintf(stderr, "%s: %s is not a linked ELF executable\n", __func__, path.c_str());
		return false;
	}
	const Elf32_Phdr *phdrs = (const Elf32_Phdr *)(data.data() + ehdr->e_phoff);
	for (int i = 0; i < ehdr->e_phnum; i++) {
		const Elf32_Phdr &ph = phdrs[i];
		if (ph.p_type != PT_LOAD || ph.p_memsz == 0)
			continue;
		if (ph.p_offset + (size_t)ph.p_filesz > data.size() || ph.p_filesz > ph.p_memsz)
			return false;
		if (!CopyToRAM(ph.p_vaddr, data.data() + ph.p_offset, ph.p_filesz, ph.p_memsz))
			return false;
	}
	return true;
}

// Returns an empty string if the run matches the vector, else what differs first.
static std::string CompareRun(const ReplayVector &v, const VecResult &res, const u32 *savedIn, const MIPSState *mips) {
	if (res.regsOut[0] != v.regsOut[0])
		return StringFromFormat("v0 %08x, want %08x", res.regsOut[0], v.regsOut[0]);
	if (res.regsOut[1] != v.regsOut[1])
		return StringFromFormat("v1 %08x, want %08x", res.regsOut[1], v.regsOut[1]);
	if (res.fregsOut[0] != v.fregsOut[0])
		return StringFromFormat("f0 %08x, want %08x", res.fregsOut[0], v.fregsOut[0]);
	for (int i = 0; i < 10; i++) {
		if (mips->r[SAVED_REGS[i]] != savedIn[i])
			return StringFromFormat("callee-saved r%d %08x, want %08x", SAVED_REGS[i], mips->r[SAVED_REGS[i]], savedIn[i]);
	}
	for (int i = 0; i < 12; i++) {
		if (mips->fi[20 + i] != savedIn[10 + i])
			return StringFromFormat("callee-saved f%d %08x, want %08x", 20 + i, mips->fi[20 + i], savedIn[10 + i]);
	}
	// Final memory: the recorded writes, and the old value wherever only the candidate wrote.
	std::map<u32, u8> want;
	for (const VecRange &r : v.writes) {
		for (u32 i = 0; i < (u32)r.data.size(); i++)
			want[r.addr + i] = r.data[i];
	}
	for (const VecRange &r : res.writesBefore) {
		for (u32 i = 0; i < (u32)r.data.size(); i++)
			want.emplace(r.addr + i, r.data[i]);
	}
	for (const auto &byte : want) {
		const u8 got = Memory::IsValidAddress(byte.first) ? Memory::ReadUnchecked_U8(byte.first) : 0;
		if (got != byte.second)
			return StringFromFormat("memory at %08x %02x, want %02x", byte.first, got, byte.second);
	}
	std::vector<std::string> syscalls;
	for (const VecSyscall &s : res.syscalls)
		syscalls.push_back(DescribeSyscall(s.module, s.name, s.args));
	for (size_t i = 0; i < std::max(syscalls.size(), v.syscalls.size()); i++) {
		const std::string got = i < syscalls.size() ? syscalls[i] : "none";
		const std::string expected = i < v.syscalls.size() ? v.syscalls[i] : "none";
		if (got != expected)
			return StringFromFormat("syscall %d %s, want %s", (int)i, got.c_str(), expected.c_str());
	}
	return "";
}

static std::string DescribeReadsOutside(const std::vector<VecRange> &reads, const ReplayVector &v) {
	auto covered = [](const std::vector<VecRange> &ranges, u32 addr) {
		for (const VecRange &r : ranges) {
			if (addr >= r.addr && addr - r.addr < (u32)r.data.size())
				return true;
		}
		return false;
	};
	u32 count = 0;
	u32 first = 0;
	for (const VecRange &r : reads) {
		for (u32 i = 0; i < (u32)r.data.size(); i++) {
			if (!covered(v.reads, r.addr + i) && !covered(v.writes, r.addr + i)) {
				if (count++ == 0)
					first = r.addr + i;
			}
		}
	}
	return count ? StringFromFormat(" (read %u bytes outside the vector, first at %08x)", count, first) : "";
}

bool FuncVectors_Replay(const Path &vectorsPath, const std::string &objectPath, u32 loadAddr, u32 funcFilter) {
	std::string text;
	if (!File::ReadTextFileToString(vectorsPath, &text)) {
		fprintf(stderr, "%s: can't read %s\n", __func__, vectorsPath.c_str());
		return false;
	}
	std::vector<ReplayVector> vectors;
	std::vector<std::string> lines;
	SplitString(text, '\n', lines);
	for (size_t i = 0; i < lines.size(); i++) {
		if (lines[i].empty())
			continue;
		ReplayVector v{};
		if (!ParseVector(lines[i], &v)) {
			fprintf(stderr, "%s: bad vector on line %d\n", __func__, (int)i + 1);
			return false;
		}
		if (funcFilter == 0 || v.entryPC == funcFilter)
			vectors.push_back(std::move(v));
	}
	if (vectors.empty()) {
		fprintf(stderr, "%s: no vectors\n", __func__);
		return false;
	}
	if (!objectPath.empty()) {
		for (const ReplayVector &v : vectors) {
			if (v.entryPC != vectors[0].entryPC) {
				fprintf(stderr, "%s: vectors for more than one function, pick one with --replay-func\n", __func__);
				return false;
			}
		}
		if (!LoadObject(objectPath, loadAddr))
			return false;
	}

	std::vector<u8> baseState;
	if (SaveState::SaveToRam(baseState) != CChunkFileReader::ERROR_NONE) {
		fprintf(stderr, "%s: can't save the base state\n", __func__);
		return false;
	}
	FuncVectors *fv = CreateFuncVectors(0, false);
	g_funcVectors = fv;
	MIPSState *mips = currentMIPS;
	int passed = 0;
	for (const ReplayVector &v : vectors) {
		std::string error;
		if (SaveState::LoadFromRam(baseState, &error) != CChunkFileReader::ERROR_NONE) {
			fprintf(stderr, "%s: can't restore the base state: %s\n", __func__, error.c_str());
			break;
		}
		coreState = CORE_RUNNING_CPU;
		for (const VecRange &r : v.reads) {
			if (Memory::IsValidRange(r.addr, (u32)r.data.size()))
				memcpy(Memory::GetPointerWriteUnchecked(r.addr), r.data.data(), r.data.size());
		}
		for (int i = 0; i < VEC_REGS_IN; i++)
			mips->r[REG_IN_INDEX[i]] = v.regsIn[i];
		for (int i = 0; i < 8; i++)
			mips->fi[12 + i] = v.fregsIn[i];
		mips->r[MIPS_REG_V0] = v.retIn[0];
		mips->r[MIPS_REG_V1] = v.retIn[1];
		mips->fi[0] = v.retIn[2];
		if (v.hasSavedIn) {
			for (int i = 0; i < 10; i++)
				mips->r[SAVED_REGS[i]] = v.savedIn[i];
			for (int i = 0; i < 12; i++)
				mips->fi[20 + i] = v.savedIn[10 + i];
		}
		if (v.hasVfpuIn)
			memcpy(mips->vi, v.vfpuIn, sizeof(v.vfpuIn));
		mips->r[MIPS_REG_RA] = TRAP_ADDR;
		const u32 target = objectPath.empty() ? v.entryPC : loadAddr;
		mips->pc = target;
		mips->nextPC = target + 4;
		mips->inDelaySlot = false;
		u32 savedIn[22];
		for (int i = 0; i < 10; i++)
			savedIn[i] = mips->r[SAVED_REGS[i]];
		for (int i = 0; i < 12; i++)
			savedIn[10 + i] = mips->fi[20 + i];

		FuncVectors_SetThread((u32)__KernelGetCurThread());
		fv->cur->captures.clear();
		fv->cur->icount = 0;
		PushCapture(fv, mips, -1, target, v.stackLo);
		VecThread *thread = fv->cur;
		const u64 maxSteps = v.icount * 100 + 1000000;
		u64 steps = 0;
		while ((mips->pc != TRAP_ADDR || mips->inDelaySlot) && steps < maxSteps && coreState == CORE_RUNNING_CPU && fv->cur == thread) {
			mips->SingleStep();
			steps++;
		}
		VecResult res;
		CollectResult(thread->captures.back(), mips, &res);
		res.icount = steps;
		thread->captures.clear();
		g_funcVecCapturing = false;

		if (fv->cur != thread)
			error = StringFromFormat("a syscall switched threads at %08x", mips->pc);
		else if (mips->pc != TRAP_ADDR)
			error = coreState != CORE_RUNNING_CPU ? StringFromFormat("CPU stopped at %08x", mips->pc) : StringFromFormat("no return after %llu instructions", steps);
		else
			error = CompareRun(v, res, savedIn, mips);
		if (error.empty())
			passed++;
		// Bytes the run read that the recorded call didn't: they come from the base state, not the vector.
		const std::string outside = DescribeReadsOutside(res.reads, v);
		printf("%s call %llu: %s, %llu instructions (recorded %llu)%s%s%s\n", v.func.c_str(), v.callId,
			error.empty() ? "PASS" : "FAIL", steps, v.icount, error.empty() ? "" : ": ", error.c_str(), outside.c_str());
	}
	printf("%d of %d vectors match\n", passed, (int)vectors.size());
	g_funcVectors = nullptr;
	delete fv;
	std::string error;
	SaveState::LoadFromRam(baseState, &error);
	return passed == (int)vectors.size();
}
