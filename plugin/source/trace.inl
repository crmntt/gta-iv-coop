// Native-call tracer (research tool, host only, off by default).
// With trace_natives=<part of a script name> in the ini (or the "trace <name>" test command), every native the
// matching game scripts call is written to GTAIVCoop_trace.log with its arguments and result. It is how we learn
// what a mission really does (dialogue lines, animations, cameras, items) before copying it to the other players.
//
// Every native in the game's table is pointed at a tiny generated stub ("mov eax, index; jmp TraceCommon"),
// so this costs a few instructions per native call while it's installed. It's only installed when the ini asks.
namespace coop
{
	struct TraceEnt { uint32_t hash; const char* name; NativeFn orig; uint32_t lastSig; double windowMs; int inWindow; uint32_t calls, scriptCalls; };
	static TraceEnt g_traceEnts[] = {
#include "natives_all.inc"
	};
	constexpr int kTraceCount = (int)(sizeof(g_traceEnts) / sizeof(g_traceEnts[0]));
	// natives in the game's table that iv-sdk has no name for (named "#hash")
	constexpr int kTraceExtraMax = 1024;
	static TraceEnt g_traceExtra[kTraceExtraMax];
	static char g_traceExtraNames[kTraceExtraMax][12];
	static int g_traceExtraCount = 0;
	static uint8_t* g_traceCode = nullptr;
	static TraceEnt& TE(int idx) { return idx < kTraceCount ? g_traceEnts[idx] : g_traceExtra[idx - kTraceCount]; }
	static std::string g_traceFilter;       // part of a script name, lower case ("" = off)
	static FILE* g_traceLog = nullptr;
	static double g_traceFlushMs = 0;
	static std::unordered_map<uint32_t, std::string> g_threadNames;
	static bool g_traceInstalled = false;

	static bool TraceNoisy(const char* n)
	{
		static const char* noisy[] = { "TIMERA", "TIMERB", "TIMERC", "GET_GAME_TIMER", "GET_FRAME_TIME", "TIMESTEP", "WAIT", "GENERATE_RANDOM_INT_IN_RANGE",
			"GENERATE_RANDOM_FLOAT_IN_RANGE", "GET_CHAR_COORDINATES", "GET_CAR_COORDINATES", "GET_CHAR_HEADING", "GET_CAR_HEADING", "GET_DISTANCE_BETWEEN_COORDS_3D",
			"GET_DISTANCE_BETWEEN_COORDS_2D", "VDIST", "VMAG", "VMAG2", "VDIST2", "GET_CAR_SPEED", "GET_CHAR_SPEED", "SIN", "COS", "SQRT", "ABSF", "ABSI", "ATAN2", "TO_FLOAT", "FLOOR", "ROUND", "CEIL",
			"GET_CURRENT_SCRIPTED_CONVERSATION_LINE", "SETTIMERA", "SETTIMERB", "GET_CHAR_HEALTH", "GET_CAR_HEALTH", "GET_ENGINE_HEALTH", "GET_PETROL_TANK_HEALTH", "GET_CAM_POS", "GET_CAM_ROT" };
		for (auto* s : noisy) if (!std::strcmp(n, s)) return true;
		return false;
	}

	// GtaThread keeps its script name (char[24]) at +0x70 in 1.0.8.0. Threads are reused for new scripts, so read it every time.
	static const char* ThreadName(uint32_t th)
	{
		static char buf[32];
		const char* p = (const char*)th + 0x70;
		int n = 0;
		for (; n < 24 && p[n]; n++) buf[n] = (char)tolower((unsigned char)p[n]);
		buf[n] = 0;
		if (!n) return "?";
		if (!g_threadNames.count(th) || g_threadNames[th] != buf) { g_threadNames[th] = buf; Log("trace: script %s runs on thread %08X", buf, th); }
		return buf;
	}

	static void TraceArg(char*& o, char* end, uint32_t v)
	{
		const char* s = (const char*)v;
		MEMORY_BASIC_INFORMATION mbi;
		bool readable = v > 0x10000 && v < 0xFFFE0000 && VirtualQuery(s, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS))
			&& (uint32_t)mbi.BaseAddress + mbi.RegionSize >= v + 41;
		if (readable && s[0] >= 0x20 && s[0] < 0x7F)
		{
			int n = 0; bool ok = true;
			while (n < 40 && s[n]) { if (s[n] < 0x20 || s[n] >= 0x7F) { ok = false; break; } n++; }
			if (ok && n < 40 && n >= 1) { o += std::snprintf(o, end - o, "\"%.*s\"", n, s); return; }
		}
		int32_t i = (int32_t)v;
		float f; std::memcpy(&f, &v, 4);
		uint32_t ex = (v >> 23) & 0xFF;
		if (i > -100000 && i < 100000) o += std::snprintf(o, end - o, "%d", i);
		else if (ex > 0x60 && ex < 0x98) o += std::snprintf(o, end - o, "%.3ff", f);
		else o += std::snprintf(o, end - o, "0x%08X", v);
	}

	static void __cdecl TraceHandle(IVNativeCallContext* c, int idx)
	{
		HookTime ht_;
		TraceEnt& t = TE(idx);
		uint32_t a[16]{}; int n = 0;
		if (c->m_pArgs) { n = (int)(std::min)(16u, c->m_nArgCount); std::memcpy(a, c->m_pArgs, n * 4); }
		const char* prevNative = g_nativeNow; g_nativeNow = t.name;
		t.orig(c);
		g_nativeNow = prevNative;
		t.calls++;
		if (g_traceFilter.empty() || !g_traceLog) return;
		uint32_t th = CTheScripts::m_pCurrentThread;
		if (!th) return;
		const char* tn = ThreadName(th);
		if (!std::strstr(tn, g_traceFilter.c_str())) return;
		t.scriptCalls++;
		uint32_t ret = c->m_pReturn ? *(uint32_t*)c->m_pReturn : 0;
		uint32_t sig = 2166136261u;
		for (int i = 0; i < n; i++) sig = (sig ^ a[i]) * 16777619u;
		sig = (sig ^ ret) * 16777619u;
		if (sig == t.lastSig) return;
		t.lastSig = sig;
		if (TraceNoisy(t.name)) return;
		double now = NowMs();
		if (now - t.windowMs > 1000.0) { t.windowMs = now; t.inWindow = 0; }
		if (++t.inWindow > 6) return; // a busy poll: a few lines a second is enough
		char line[600]; char* o = line; char* end = line + sizeof line - 64;
		o += std::snprintf(o, end - o, "[%9.1f] %s: %s(", now / 1000.0, tn, t.name);
		for (int i = 0; i < n && o < end; i++) { if (i) *o++ = ','; TraceArg(o, end, a[i]); }
		o += std::snprintf(o, line + sizeof line - o, ") -> ");
		TraceArg(o, line + sizeof line - 8, ret);
		std::fputs(line, g_traceLog); std::fputc('\n', g_traceLog);
	}

	static __declspec(naked) void TraceCommon()
	{
		__asm
		{
			push eax              // index (put there by the stub)
			push dword ptr[esp + 8] // the call context (our caller's argument)
			call TraceHandle
			add esp, 8
			ret
		}
	}

	// Only the native families we study: wrapping all of them crashes ZolikaPatch when a mission script loads.
	static bool TraceWanted(const char* n)
	{
		static const char* parts[] = { "CONVERSATION", "PRINT", "HELP", "ANIM", "_CAM", "CAM_", "WEAPON", "SCORE", "PHONE", "MOBILE", "TASK_", "GIVE_",
			"SET_PLAYER", "FADE", "WIDESCREEN", "HUD", "RADAR", "SET_CHAR_COORDINATES", "SET_CHAR_HEADING", "FREEZE", "VISIBLE", "CREATE_CHAR", "CREATE_CAR",
			"WARP_CHAR", "SAY_AMBIENT", "SPEECH", "MONEY", "CONTACT", "STAT", "AUDIO", "SOUND", "CUTSCENE", "LOAD_SCENE", "REQUEST_ANIMS", "SET_INT_STAT", "REGISTER_", "DISPLAY_TEXT", "DRAW_RECT", "DRAW_SPRITE", "SET_TEXT_", "IS_CONTROL_", "IS_BUTTON_", "KEYBOARD", "START_NEW_SCRIPT", "TERMINATE", "GET_STRING_WIDTH", "NETWORK_" };
		for (auto* p : parts) if (std::strstr(n, p)) return true;
		return false;
	}

	static void RegisterTraceHooks(const std::string& filter)
	{
		if (filter.empty() || g_traceInstalled) return;
		g_traceInstalled = true;
		g_traceFilter = filter;
		for (auto& ch : g_traceFilter) ch = (char)tolower(ch);
		std::string path = g_dir + "\\GTAIVCoop_trace" + InstSuffix() + ".log";
		g_traceLog = _fsopen(path.c_str(), "w", _SH_DENYNO);
		std::unordered_set<uint32_t> taken;
		for (auto& r : g_hookReqs) taken.insert(r.hash);
		uint8_t* code = g_traceCode = (uint8_t*)VirtualAlloc(nullptr, (kTraceCount + kTraceExtraMax) * 10, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
		int added = 0;
		for (int i = 0; i < kTraceCount; i++)
		{
			if (taken.count(g_traceEnts[i].hash)) continue; // already wrapped by objectives / cutscenes
			if (!TraceWanted(g_traceEnts[i].name) && !(i >= g_cfg.traceLo && i < g_cfg.traceHi)) continue;
			uint8_t* s = code + i * 10;
			s[0] = 0xB8; std::memcpy(s + 1, &i, 4);                       // mov eax, i
			int32_t rel = (int32_t)((uint8_t*)&TraceCommon - (s + 10));
			s[5] = 0xE9; std::memcpy(s + 6, &rel, 4);                     // jmp TraceCommon
			AddNativeHook(g_traceEnts[i].hash, (NativeFn)s, &g_traceEnts[i].orig, g_traceEnts[i].name);
			added++;
		}
		FlushInstructionCache(GetCurrentProcess(), code, kTraceCount * 10);
		Log("trace: tracing natives called by scripts named *%s* -> %s (%d natives)", g_traceFilter.c_str(), path.c_str(), added);
	}

	// Wrap the natives iv-sdk doesn't know: walk the game's native hash table ({hash, handler} pairs, found by
	// HookAllNatives) and wrap every entry whose handler is game code and whose hash isn't wrapped yet.
	static uint8_t* g_nativeTableHit = nullptr;
	static void TraceUnknownNatives()
	{
		static bool done = false;
		if (done || !g_traceInstalled || !g_nativeTableHit || !g_traceCode) return;
		done = true;
		std::unordered_set<uint32_t> known;
		for (auto& t : g_traceEnts) known.insert(t.hash);
		for (auto& r : g_hookReqs) known.insert(r.hash);
		HMODULE exe = GetModuleHandleA(nullptr);
		IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)((uint8_t*)exe + ((IMAGE_DOS_HEADER*)exe)->e_lfanew);
		uint32_t lo = (uint32_t)exe, hi = lo + nt->OptionalHeader.SizeOfImage;
		// the table is a run of {hash, handler} pairs (empty ones CDCDCDCD): walk out from the slot we know until it stops looking like one
		auto pairOk = [](uint32_t* q) -> bool {
			MEMORY_BASIC_INFORMATION m;
			if (!VirtualQuery(q - 1, &m, sizeof m) || m.State != MEM_COMMIT || (m.Protect & (PAGE_GUARD | PAGE_NOACCESS))) return false;
			if (!VirtualQuery(q, &m, sizeof m) || m.State != MEM_COMMIT || (m.Protect & (PAGE_GUARD | PAGE_NOACCESS))) return false;
			if (q[0] == 0xCDCDCDCD && q[-1] == 0xCDCDCDCD) return true;
			if (q[0] < 0x10000) return false;
			if (!VirtualQuery((void*)q[0], &m, sizeof m) || m.State != MEM_COMMIT) return false;
			return (m.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
		};
		uint32_t* hit = (uint32_t*)g_nativeTableHit;
		uint32_t* first = hit; uint32_t* last = hit;
		for (int bad = 0; bad < 8 && hit - first < 200000; ) { uint32_t* q = first - 2 - 2 * bad; if (pairOk(q)) { first = q; bad = 0; } else bad++; }
		for (int bad = 0; bad < 8 && last - hit < 200000; ) { uint32_t* q = last + 2 + 2 * bad; if (pairOk(q)) { last = q; bad = 0; } else bad++; }
		uint8_t* b = (uint8_t*)(first - 1); uint8_t* e = (uint8_t*)(last + 1);
		uint8_t* p0 = (uint8_t*)first;
		int skippedOther = 0;
		for (uint32_t* p = (uint32_t*)p0; p <= last && g_traceExtraCount < kTraceExtraMax; p += 2)
		{
			if (!pairOk(p)) continue;
			uint32_t fn = *p, hash = p[-1];
			if (fn < lo || fn >= hi) { if (fn >= 0x10000000 && fn < 0x80000000 && (fn < (uint32_t)g_traceCode || fn >= (uint32_t)g_traceCode + (kTraceCount + kTraceExtraMax) * 10)) skippedOther++; continue; }
			if (known.count(hash)) continue;
			known.insert(hash);
			int idx = kTraceCount + g_traceExtraCount;
			TraceEnt& t = g_traceExtra[g_traceExtraCount];
			std::snprintf(g_traceExtraNames[g_traceExtraCount], 12, "#%08X", hash);
			t.hash = hash; t.name = g_traceExtraNames[g_traceExtraCount]; t.orig = (NativeFn)fn;
			uint8_t* s = g_traceCode + idx * 10;
			s[0] = 0xB8; std::memcpy(s + 1, &idx, 4);
			int32_t rel = (int32_t)((uint8_t*)&TraceCommon - (s + 10));
			s[5] = 0xE9; std::memcpy(s + 6, &rel, 4);
			DWORD old; VirtualProtect(p, 4, PAGE_EXECUTE_READWRITE, &old);
			*p = (uint32_t)s;
			VirtualProtect(p, 4, old, &old);
			g_traceExtraCount++;
		}
		FlushInstructionCache(GetCurrentProcess(), g_traceCode, (kTraceCount + kTraceExtraMax) * 10);
		Log("trace: wrapped %d unnamed natives from the table %p..%p (%d entries point outside the game, left alone)", g_traceExtraCount, b, e, skippedOther);
	}

	static void UpdateCamLog(double now);
	static void UpdateTrace(double now)
	{
		UpdateCamLog(now);
		if (g_traceLog && now - g_traceFlushMs > 1000.0) { g_traceFlushMs = now; std::fflush(g_traceLog); }
	}

	// ---- research commands
	static void CmdTraceCount(const std::string& part)
	{
		int n = 0;
		for (int k = 0; k < kTraceCount + g_traceExtraCount; k++)
			if (auto& t = TE(k); t.orig && std::strstr(t.name, part.c_str()) && (!part.empty() || t.scriptCalls)) { Log("cmd: tracecount %s: %u calls (%u by traced scripts)", t.name, t.calls, t.scriptCalls); n++; }
		Log("cmd: tracecount %s: %d natives", part.c_str(), n);
	}

	// script globals: snapshot, then list what changed (finds story flags such as "Niko has a phone")
	static std::vector<uint32_t> g_globSnap;
	static int GlobalCount()
	{
		uint32_t* g = CTheScripts::m_aGlobalVariables;
		if (!g) return 0;
		MEMORY_BASIC_INFORMATION mbi;
		if (!VirtualQuery(g, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) return 0;
		size_t bytes = (uint8_t*)mbi.BaseAddress + mbi.RegionSize - (uint8_t*)g;
		return (int)(std::min)(bytes / 4, (size_t)200000);
	}
	static void CmdGlobSnap()
	{
		int n = GlobalCount();
		g_globSnap.assign(CTheScripts::m_aGlobalVariables, CTheScripts::m_aGlobalVariables + n);
		Log("cmd: gsnap %d globals at %p", n, CTheScripts::m_aGlobalVariables);
	}
	static void CmdGlobDiff()
	{
		int n = (std::min)(GlobalCount(), (int)g_globSnap.size());
		uint32_t* g = CTheScripts::m_aGlobalVariables;
		int changed = 0;
		for (int i = 0; i < n; i++)
			if (g[i] != g_globSnap[i])
			{
				if (++changed <= 300) { float f0, f1; std::memcpy(&f0, &g_globSnap[i], 4); std::memcpy(&f1, &g[i], 4); Log("cmd: gdiff [%d] %d -> %d   (%08X -> %08X, %.3f -> %.3f)", i, (int)g_globSnap[i], (int)g[i], g_globSnap[i], g[i], f0, f1); }
			}
		Log("cmd: gdiff %d of %d globals changed", changed, n);
		g_globSnap.assign(g, g + n);
	}

	// what the screen camera is doing (to copy script camera scenes)
	static bool g_camLog = false;
	static void UpdateCamLog(double now)
	{
		static double last = 0;
		if (!g_camLog || now - last < 500.0) return;
		last = now;
		Scripting::Cam root = 0; S::GET_ROOT_CAM(&root);
		int game = 0; S::GET_GAME_CAM(&game);
		float x = 0, y = 0, z = 0, rx = 0, ry = 0, rz = 0, fov = 0, gx = 0, gy = 0, gz = 0;
		if (root) { S::GET_CAM_POS(root, &x, &y, &z); S::GET_CAM_ROT(root, &rx, &ry, &rz); S::GET_CAM_FOV(root, &fov); }
		if (game) S::GET_CAM_POS(game, &gx, &gy, &gz);
		Log("camlog: root %d pos %.2f %.2f %.2f rot %.2f %.2f %.2f fov %.2f | game %d pos %.2f %.2f %.2f", (int)root, x, y, z, rx, ry, rz, fov, game, gx, gy, gz);
	}

	// ---- hardware breakpoints on native handlers (research): catches calls that don't go through the native table
	struct HwBp { uint32_t addr; const char* name; uint32_t hits; void(*cb)(IVNativeCallContext*); };
	static HwBp g_hwbp[4];
	static int g_hwbpCount = 0;
	static volatile bool g_timeWatch = false; // research: data breakpoint on the game clock (below)
	static bool g_hwbpSkip = false; // a callback sets it: the native doesn't run, the script just goes on
	static LONG CALLBACK HwBpHandler(EXCEPTION_POINTERS* e)
	{
		HookTime ht_;
		if (e->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP) return EXCEPTION_CONTINUE_SEARCH;
		uint32_t eip = e->ContextRecord->Eip;
		for (int i = 0; i < g_hwbpCount; i++)
			if (g_hwbp[i].addr == eip)
			{
				HwBp& b = g_hwbp[i];
				++b.hits;
				g_hwbpSkip = false;
				if (b.cb) { IVNativeCallContext* cc = (IVNativeCallContext*)((uint32_t*)e->ContextRecord->Esp)[1]; if (cc && cc->m_pArgs) b.cb(cc); }
				if ((g_traceInstalled || !b.cb) && b.hits <= 400)
				{
					uint32_t* sp = (uint32_t*)e->ContextRecord->Esp;
					IVNativeCallContext* c = (IVNativeCallContext*)sp[1];
					char line[600]; char* o = line; char* end = line + sizeof line - 64;
					uint32_t th = CTheScripts::m_pCurrentThread;
					o += std::snprintf(o, end - o, "[%9.1f] HWBP %s: %s(", NowMs() / 1000.0, th ? ThreadName(th) : "-", b.name);
					if (c && c->m_pArgs)
						for (int k = 0; k < (int)(std::min)(12u, c->m_nArgCount) && o < end; k++) { if (k) *o++ = ','; TraceArg(o, end, ((uint32_t*)c->m_pArgs)[k]); }
					std::snprintf(o, line + sizeof line - o, ") from %s", AddrName(sp[0]).c_str());
					Log("%s", line);
					if (g_traceLog) { std::fputs(line, g_traceLog); std::fputc(10, g_traceLog); }
				}
				if (g_hwbpSkip)
				{
					// we're on the handler's first instruction: return to the caller (cdecl, the caller pops the argument)
					g_hwbpSkip = false;
					uint32_t* sp = (uint32_t*)e->ContextRecord->Esp;
					e->ContextRecord->Eip = sp[0];
					e->ContextRecord->Esp += 4;
					e->ContextRecord->Dr6 = 0;
					return EXCEPTION_CONTINUE_EXECUTION;
				}
				e->ContextRecord->EFlags |= 0x10000; // resume flag: run the instruction without breaking again
				e->ContextRecord->Dr6 = 0;
				return EXCEPTION_CONTINUE_EXECUTION;
			}
		// A debug-register hit we have no entry for: the table was changed (switching host / client / solo) but the
		// registers are only rewritten a moment later by HwBpApply's thread. Nobody else handles it, and an unhandled
		// single step closes the game, so step over it. (The time watch uses DR0 for data and handles its own.)
		if ((e->ContextRecord->Dr6 & 0xF) && !g_timeWatch)
		{
			static int logged = 0;
			if (logged++ < 5) Log("hwbp: breakpoint at %s hit after it was removed - stepped over", AddrName(eip).c_str());
			e->ContextRecord->EFlags |= 0x10000; // resume flag
			e->ContextRecord->Dr6 = 0;
			return EXCEPTION_CONTINUE_EXECUTION;
		}
		return EXCEPTION_CONTINUE_SEARCH;
	}
	static DWORD WINAPI HwBpApply(void*)
	{
		HANDLE t = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT, FALSE, g_mainTid);
		if (!t) return 1;
		SuspendThread(t);
		CONTEXT ctx{}; ctx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
		GetThreadContext(t, &ctx);
		DWORD* dr[4] = { &ctx.Dr0, &ctx.Dr1, &ctx.Dr2, &ctx.Dr3 };
		ctx.Dr7 = 0;
		for (int i = 0; i < 4; i++) { *dr[i] = i < g_hwbpCount ? g_hwbp[i].addr : 0; if (i < g_hwbpCount) ctx.Dr7 |= 1u << (i * 2); } // execute, len 1
		BOOL ok = SetThreadContext(t, &ctx);
		ResumeThread(t); CloseHandle(t);
		Log("hwbp: %d breakpoints set on the game thread (%s)", g_hwbpCount, ok ? "ok" : "FAILED");
		return 0;
	}
	// ---- research: who writes the game clock backwards (data write breakpoint on CTimer::m_snTimeInMilliseconds)
	static uint32_t g_twLast = 0; static int g_twLogs = 0;
	static LONG CALLBACK TimeWatchHandler(EXCEPTION_POINTERS* e)
	{
		if (!g_timeWatch || e->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP || !(e->ContextRecord->Dr6 & 1)) return EXCEPTION_CONTINUE_SEARCH;
		uint32_t v = CTimer::m_snTimeInMilliseconds;
		if (g_twLast && v + 500 < g_twLast && g_twLogs < 20)
		{
			g_twLogs++;
			uint32_t* sp = (uint32_t*)e->ContextRecord->Esp;
			Log("timewatch: game time %u -> %u by code before %08X | stack %08X %08X %08X %08X %08X %08X %08X %08X", g_twLast, v, e->ContextRecord->Eip, sp[0], sp[1], sp[2], sp[3], sp[4], sp[5], sp[6], sp[7]);
		}
		g_twLast = v;
		e->ContextRecord->Dr6 = 0;
		return EXCEPTION_CONTINUE_EXECUTION;
	}
	static DWORD WINAPI TimeWatchApply(void*)
	{
		HANDLE t = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT, FALSE, g_mainTid);
		if (!t) return 1;
		SuspendThread(t);
		CONTEXT ctx{}; ctx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
		GetThreadContext(t, &ctx);
		ctx.Dr0 = (DWORD)&CTimer::m_snTimeInMilliseconds;
		ctx.Dr7 = 1u | (1u << 16) | (3u << 18); // DR0 on, break on write, 4 bytes
		BOOL ok = SetThreadContext(t, &ctx);
		ResumeThread(t); CloseHandle(t);
		Log("timewatch: watching %08X (%s)", (uint32_t)&CTimer::m_snTimeInMilliseconds, ok ? "ok" : "FAILED");
		return 0;
	}
	static void CmdTimeWatch()
	{
		static bool veh = false;
		if (!veh) { AddVectoredExceptionHandler(1, TimeWatchHandler); veh = true; }
		g_twLast = 0; g_twLogs = 0; g_timeWatch = true;
		CloseHandle(CreateThread(nullptr, 0, TimeWatchApply, nullptr, 0, nullptr));
	}
	static void InstallHwBps()
	{
		static bool veh = false;
		if (!veh) { AddVectoredExceptionHandler(1, HwBpHandler); veh = true; }
		CloseHandle(CreateThread(nullptr, 0, HwBpApply, nullptr, 0, nullptr)); // debug registers must be set from another thread
	}
	static void CmdHwBp(std::istringstream& in)
	{
		g_hwbpCount = 0;
		std::string n;
		while (g_hwbpCount < 4 && in >> n)
		{
			for (int k = 0; k < kTraceCount; k++)
				if (n == g_traceEnts[k].name)
				{
					uint32_t fn = g_traceEnts[k].orig ? (uint32_t)g_traceEnts[k].orig : CTheScripts::FindNativeAddress(g_traceEnts[k].hash);
					g_hwbp[g_hwbpCount++] = { fn, g_traceEnts[k].name, 0, nullptr };
					Log("hwbp: %s handler %08X (%s)", g_traceEnts[k].name, fn, AddrName(fn).c_str());
				}
		}
		InstallHwBps();
	}
}
