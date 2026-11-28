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
#include <chrono>
#include <cinttypes>
#include <cstdlib>
#include <cstring>
#include <string>

#include <zstd.h>

#include "Common/File/FileUtil.h"
#include "Common/Log.h"
#include "Core/Config.h"
#include "Core/CoreTiming.h"
#include "Core/MIPS/MIPS.h"
#include "Core/MIPS/MIPSFuncTrace.h"

FuncTrace *g_funcTrace = nullptr;
static bool g_funcTraceFromConfig = false;

static const size_t SESSION_BUFFER_RECORDS = 65536;
// Vblanks between checks of tags.in, about 0.1 s.
static const u32 TAG_POLL_VBLANKS = 6;

struct FuncTraceSession {
	Path dir;
	int run;
	FILE *out;
	ZSTD_CCtx *cctx;
	std::vector<FuncTraceRecord> records;
	std::vector<u8> compressed;
	FuncTraceRecord last;
	bool haveLast;
	FILE *tagsIn;
	FILE *tagsOut;
	std::string partialLine;
	u32 numTags;
	u32 vblanks;
	u64 entries;
};

static double GetWallTime() {
	using namespace std::chrono;
	return duration_cast<microseconds>(system_clock::now().time_since_epoch()).count() / 1e6;
}

static void WriteCompressed(FuncTraceSession *session, const void *data, size_t size, ZSTD_EndDirective mode) {
	ZSTD_inBuffer in{ data, size, 0 };
	bool done = false;
	while (!done) {
		ZSTD_outBuffer out{ session->compressed.data(), session->compressed.size(), 0 };
		const size_t remaining = ZSTD_compressStream2(session->cctx, &out, &in, mode);
		if (ZSTD_isError(remaining)) {
			ERROR_LOG(Log::CPU, "%s: %s", __func__, ZSTD_getErrorName(remaining));
			return;
		}
		fwrite(session->compressed.data(), 1, out.pos, session->out);
		done = mode == ZSTD_e_continue ? in.pos == in.size : remaining == 0;
	}
}

static void FlushRecords(FuncTraceSession *session, ZSTD_EndDirective mode) {
	WriteCompressed(session, session->records.data(), session->records.size() * sizeof(FuncTraceRecord), mode);
	session->records.clear();
}

static void PushRecord(FuncTraceSession *session, const FuncTraceRecord &rec) {
	session->records.push_back(rec);
	if (session->records.size() >= SESSION_BUFFER_RECORDS)
		FlushRecords(session, ZSTD_e_continue);
}

static void PushLast(FuncTraceSession *session) {
	if (session->haveLast)
		PushRecord(session, session->last);
	session->haveLast = false;
}

static void AddSessionEntry(FuncTraceSession *session, u32 pc, u32 from, u32 ra) {
	session->entries++;
	FuncTraceRecord &last = session->last;
	if (session->haveLast && last.func == pc && last.from == from && last.ra == ra && last.count != 0xFFFFFFFF) {
		last.count++;
		return;
	}
	PushLast(session);
	last.time_us = CoreTiming::GetGlobalTimeUs();
	last.func = pc;
	last.from = from;
	last.ra = ra;
	last.count = 1;
	session->haveLast = true;
}

static FuncTraceSession *OpenSession(const Path &dir) {
	if (!File::Exists(dir) && !File::CreateFullPath(dir)) {
		ERROR_LOG(Log::CPU, "%s: can't create %s", __func__, dir.c_str());
		return nullptr;
	}
	// A game restart in the same session starts the next run number.
	int run = 0;
	char name[64];
	for (; run < 1000; run++) {
		snprintf(name, sizeof(name), "trace-%02d.bin.zst", run);
		if (!File::Exists(dir / name))
			break;
	}
	FuncTraceSession *session = new FuncTraceSession{};
	session->dir = dir;
	session->run = run;
	session->out = File::OpenCFile(dir / name, "wb");
	snprintf(name, sizeof(name), "tags-%02d.tsv", run);
	session->tagsOut = File::OpenCFile(dir / name, "w");
	if (!session->out || !session->tagsOut) {
		ERROR_LOG(Log::CPU, "%s: can't open run %d files in %s", __func__, run, dir.c_str());
		if (session->out)
			fclose(session->out);
		if (session->tagsOut)
			fclose(session->tagsOut);
		delete session;
		return nullptr;
	}
	fprintf(session->tagsOut, "id\temu_us\twall_sent\twall_seen\ttext\n");
	fflush(session->tagsOut);

	const Path tagsPath = dir / "tags.in";
	if (!File::Exists(tagsPath)) {
		FILE *f = File::OpenCFile(tagsPath, "a");
		if (f)
			fclose(f);
	}
	session->tagsIn = File::OpenCFile(tagsPath, "rb");
	// Tags sent before this run started belong to an earlier one.
	if (session->tagsIn)
		fseek(session->tagsIn, 0, SEEK_END);

	session->cctx = ZSTD_createCCtx();
	ZSTD_CCtx_setParameter(session->cctx, ZSTD_c_compressionLevel, 3);
	session->compressed.resize(ZSTD_CStreamOutSize());
	session->records.reserve(SESSION_BUFFER_RECORDS);

	// Header: magic, record size, version.
	u8 header[16];
	memcpy(header, "P2FTRC01", 8);
	const u32 recordSize = sizeof(FuncTraceRecord);
	const u32 version = 1;
	memcpy(header + 8, &recordSize, 4);
	memcpy(header + 12, &version, 4);
	WriteCompressed(session, header, sizeof(header), ZSTD_e_continue);
	INFO_LOG(Log::CPU, "Function trace session run %d in %s", run, dir.c_str());
	return session;
}

static void AddTag(FuncTraceSession *session, const std::string &line) {
	// "wall_time<TAB>text"; a line without a tab is all text.
	std::string sent, text = line;
	const size_t tab = line.find('\t');
	if (tab != std::string::npos) {
		sent = line.substr(0, tab);
		text = line.substr(tab + 1);
	}
	while (!text.empty() && (text.back() == '\r' || text.back() == ' '))
		text.pop_back();
	for (char &c : text) {
		if (c == '\t')
			c = ' ';
	}
	if (text.empty())
		return;

	PushLast(session);
	FuncTraceRecord rec{};
	rec.time_us = CoreTiming::GetGlobalTimeUs();
	rec.from = session->numTags;
	PushRecord(session, rec);
	FlushRecords(session, ZSTD_e_flush);
	fflush(session->out);

	fprintf(session->tagsOut, "%u\t%" PRIu64 "\t%s\t%.3f\t%s\n", session->numTags, rec.time_us,
		sent.empty() ? "-" : sent.c_str(), GetWallTime(), text.c_str());
	fflush(session->tagsOut);
	NOTICE_LOG(Log::CPU, "Trace tag %u at %.3f s: %s", session->numTags, rec.time_us / 1e6, text.c_str());
	session->numTags++;
}

void FuncTrace_PollTags() {
	FuncTrace *trace = g_funcTrace;
	if (!trace || !trace->session || !trace->session->tagsIn)
		return;
	FuncTraceSession *session = trace->session;
	if (++session->vblanks < TAG_POLL_VBLANKS)
		return;
	session->vblanks = 0;

	FILE *f = session->tagsIn;
	clearerr(f);
	char buf[512];
	while (fgets(buf, sizeof(buf), f)) {
		session->partialLine += buf;
		if (session->partialLine.back() != '\n')
			continue;
		session->partialLine.pop_back();
		AddTag(session, session->partialLine);
		session->partialLine.clear();
	}
}

static void CloseSession(FuncTraceSession *session) {
	PushLast(session);
	FlushRecords(session, ZSTD_e_end);
	fclose(session->out);
	fclose(session->tagsOut);
	if (session->tagsIn)
		fclose(session->tagsIn);
	ZSTD_freeCCtx(session->cctx);
	INFO_LOG(Log::CPU, "Function trace session run %d: %" PRIu64 " entries, %u tags", session->run, session->entries, session->numTags);
	delete session;
}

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

bool FuncTrace_Init(const Path &funcList, const Path &logPath, u64 logMax, const Path &sessionDir) {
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
	if (!sessionDir.empty()) {
		trace->session = OpenSession(sessionDir);
		if (!trace->session) {
			if (trace->log)
				fclose(trace->log);
			delete trace;
			return false;
		}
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
	if (trace->session)
		AddSessionEntry(trace->session, pc, from, ra);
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
	if (trace->session)
		CloseSession(trace->session);
	delete trace;
}

bool FuncTrace_StartFromConfig() {
	if (g_funcTrace)
		return true;
	if (g_Config.sTraceFuncs.empty())
		return false;
	if (!FuncTrace_Init(Path(g_Config.sTraceFuncs), Path(), 0, Path(g_Config.sTraceSession)))
		return false;
	g_funcTraceFromConfig = true;
	return true;
}

void FuncTrace_StopFromConfig() {
	if (!g_funcTraceFromConfig || !g_funcTrace)
		return;
	g_funcTraceFromConfig = false;
	const FuncTraceSession *session = g_funcTrace->session;
	if (session) {
		char name[64];
		snprintf(name, sizeof(name), "counts-%02d.tsv", session->run);
		FuncTrace_Write(session->dir / name);
	}
	FuncTrace_Shutdown();
}
