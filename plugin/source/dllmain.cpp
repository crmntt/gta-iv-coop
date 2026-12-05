// GTA IV Story Co-op - step 1: free-roam sync (on foot + driving), smooth remote players.
//
// Config: GTAIVCoop.ini next to the .asi (created with defaults on first run).
//   mode=echo   solo test: your own state goes through a fake laggy network and comes back as a ghost Niko
//   mode=host   others join you on UDP <port>
//   mode=client join <host>:<port>
// Keys: F10 = show/hide the mod's status texts, F9 = more detail in them, F11 = reload ini and restart networking.
#include "../../vendor/iv-sdk/include/IVSDK.cpp"
#include <cstdio>
#include <tlhelp32.h>
#include <share.h>
#include <cstdarg>
#include <cmath>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <sstream>
#include "net.h"
#include "interp.h"

namespace coop
{
	using Scripting::Player;
	using Scripting::Ped;
	using Scripting::Vehicle;
	using Scripting::Blip;
	namespace S = Scripting;

	// ---------------------------------------------------------------- config
	struct Config
	{
		NetConfig net;
		std::string remoteModel = "M_Y_MULTIPLAYER"; // copies of players that don't send their model
		std::string clientModel = "M_Y_MULTIPLAYER"; // a client's own character while joined ("" = stay Niko)
		bool traceSpawns = false;
		bool storyBreakpoints = true; // debug registers: host watches conversations, client blocks mission starts
		float interpDelayMs = 100.f;
		int sendRate = 30;
		float echoOffset = 3.0f;
		bool debug = true;
		bool showOverlay = false;  // F10: the status / debug texts (gameplay prompts always show)
		bool gate = true;          // step 4: mission objectives wait for every player
		bool phoneMenu = true;          // the phone's Multiplayer entry becomes the co-op menu (phonemenu.inl)
		float phoneTextW = 1.55f, phoneTextH = 1.007f; // text size on the phone screen
		bool keepRunningPaused = true; // co-op: the pause menu doesn't stop the game (everyone else's world runs on yours)
		float gateRadius = 30.f;   // how close the others must be to the objective
		float gateMaxSize = 12.f;  // only checks smaller than this count as objectives (bigger ones are "don't leave" leashes)
		int cutWaitMs = 10000;     // step 5: how long the host's cutscene waits for the others to load it
		bool joinTeleport = true;  // step 6: a client appears next to the host when it joins
		bool missionTeleport = true; // a client follows the host when a mission moves the host far away
		std::vector<int> syncGlobals; // story.inl: script globals the host mirrors to clients (story flags)
		bool traceUnknown = false;
		int traceLo = 0, traceHi = 0; // research: also wrap natives with these indexes
		std::string traceNatives;  // research: log natives called by scripts with this in their name (host)
	};

	extern std::string g_instanceTag; // instance.cpp: "" or "2" when running a second copy for testing
	static std::string InstSuffix() { return g_instanceTag.empty() ? std::string() : "_" + g_instanceTag; }

	static Config g_cfg;
	static FILE* g_log = nullptr;
	static std::string g_dir;

	// log=0: nothing is written while things go well, but the last lines are kept in memory, and an error (exception)
	// or a frozen game writes them to GTAIVCoop_crash.log (see CrashReport) - a crash always leaves something to read.
	constexpr int kRecentLines = 80;
	static char g_recent[kRecentLines][700]; // an EXCEPTION line with its stack is ~500 characters
	static int g_recentN = 0;
	static CRITICAL_SECTION g_logLock;
	static bool g_logLockInit = [] { InitializeCriticalSection(&g_logLock); return true; }();
	static FILE* g_crashLog = nullptr;

	static void Log(const char* fmt, ...)
	{
		va_list ap; va_start(ap, fmt);
		if (g_log)
		{
			std::fprintf(g_log, "[%9.1f] ", NowMs() / 1000.0);
			std::vfprintf(g_log, fmt, ap);
			std::fputc('\n', g_log);
			std::fflush(g_log);
		}
		else
		{
			EnterCriticalSection(&g_logLock);
			char* line = g_recent[g_recentN++ % kRecentLines];
			int n = std::snprintf(line, sizeof g_recent[0], "[%9.1f] ", NowMs() / 1000.0);
			std::vsnprintf(line + n, sizeof g_recent[0] - n, fmt, ap);
			if (g_crashLog) { std::fputs(line, g_crashLog); std::fputc('\n', g_crashLog); std::fflush(g_crashLog); } // after the report started
			LeaveCriticalSection(&g_logLock);
		}
		va_end(ap);
	}

	// with the log off: start GTAIVCoop_crash.log (once per run) with the lines kept in memory; later lines follow
	static void CrashReport(const char* why)
	{
		if (g_log || g_dir.empty()) return;
		EnterCriticalSection(&g_logLock);
		if (!g_crashLog)
		{
			g_crashLog = std::fopen((g_dir + "\\GTAIVCoop_crash" + InstSuffix() + ".log").c_str(), "w");
			if (g_crashLog)
			{
				SYSTEMTIME t; GetLocalTime(&t);
				std::fprintf(g_crashLog, "GTA IV Co-op problem report (the log was off, so only this was written) - %04d-%02d-%02d %02d:%02d:%02d, reason: %s\n"
					"Send this file with your bug report. The last %d log lines before it happened:\n\n", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, why, kRecentLines);
				int first = g_recentN > kRecentLines ? g_recentN - kRecentLines : 0;
				for (int i = first; i < g_recentN; i++) { std::fputs(g_recent[i % kRecentLines], g_crashLog); std::fputc('\n', g_crashLog); }
				std::fflush(g_crashLog);
			}
		}
		LeaveCriticalSection(&g_logLock);
	}

	// step-by-step trace for crash hunting: logs (flushed) every game call for a few hundred frames after a spawn
	static int g_trace = 0;
#define TR(...) do { if (g_trace > 0) Log(__VA_ARGS__); } while (0)

	// watchdog: if a frame doesn't finish within 3 s, log where it is stuck (WHERE breadcrumbs)
	static const char* volatile g_where = "startup";
	static const char* volatile g_nativeNow = nullptr; // trace.inl: the native being run right now
	static volatile LONG g_frames = 0;
	static volatile DWORD g_mainTid = 0;
	static std::string AddrName(uint32_t a)
	{
		HMODULE m = nullptr; char path[MAX_PATH] = "?";
		if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)a, &m) && m)
		{
			GetModuleFileNameA(m, path, MAX_PATH);
			const char* b = std::strrchr(path, 0x5C); char out[96];
			std::snprintf(out, sizeof out, "%s+%X", b ? b + 1 : path, a - (uint32_t)m);
			return out;
		}
		return "";
	}
	// first-chance exceptions (access violations etc.): log where, so crashes leave a trace in our log
	static volatile LONG g_exLogged = 0;
	static LONG CALLBACK ExceptionLogger(EXCEPTION_POINTERS* e)
	{
		DWORD code = e->ExceptionRecord->ExceptionCode;
		if (code < 0x80000000 || code == DBG_PRINTEXCEPTION_C || code == 0x406D1388) return EXCEPTION_CONTINUE_SEARCH;
		if (InterlockedIncrement(&g_exLogged) > 12) return EXCEPTION_CONTINUE_SEARCH;
		uint32_t eip = e->ContextRecord->Eip;
		uint32_t addr = e->ExceptionRecord->NumberParameters > 1 ? (uint32_t)e->ExceptionRecord->ExceptionInformation[1] : 0;
		uint32_t* sp = (uint32_t*)e->ContextRecord->Esp;
		std::string st;
		int found = 0;
		for (int i = 0; i < 1024 && found < 14; i++)
		{
			MEMORY_BASIC_INFORMATION mbi;
			if (!VirtualQuery(sp + i, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) break;
			uint32_t v = sp[i];
			if (v < 0x400000 || v > 0x7FFF0000) continue;
			if (!VirtualQuery((void*)v, &mbi, sizeof mbi) || !(mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE))) continue;
			std::string n = AddrName(v); if (n.empty()) { char b[16]; std::snprintf(b, sizeof b, "%08X", v); n = b; }
			st += " " + n; found++;
		}
		CrashReport("an error (exception) in the game");
		Log("EXCEPTION %08X at %s (data %08X) thread %u in %s native %s eax=%08X ecx=%08X edx=%08X esi=%08X edi=%08X | stack:%s", code, AddrName(eip).c_str(), addr,
			GetCurrentThreadId(), g_where ? (const char*)g_where : "-", g_nativeNow ? (const char*)g_nativeNow : "-", e->ContextRecord->Eax, e->ContextRecord->Ecx, e->ContextRecord->Edx, e->ContextRecord->Esi, e->ContextRecord->Edi, st.c_str());
		return EXCEPTION_CONTINUE_SEARCH;
	}

	// where the game thread is: EIP plus the code addresses found on its stack (a rough call stack)
	static void DumpMainStack(const char* tag = "WATCHDOG")
	{
		if (!g_mainTid) return;
		HANDLE t = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, g_mainTid);
		if (!t) return;
		SuspendThread(t);
		CONTEXT ctx{}; ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
		uint32_t addrs[24]; int found = 0; uint32_t eip = 0;
		if (GetThreadContext(t, &ctx))
		{
			// only raw reads while it's stopped (it may hold the heap / loader lock)
			eip = ctx.Eip;
			uint32_t* sp = (uint32_t*)ctx.Esp;
			for (int i = 0; i < 4096 && found < 24; i++)
			{
				MEMORY_BASIC_INFORMATION mbi;
				if (!VirtualQuery(sp + i, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) break;
				uint32_t v = sp[i];
				if (v < 0x400000 || v > 0x7FFF0000) continue;
				if (!VirtualQuery((void*)v, &mbi, sizeof mbi) || !(mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE))) continue;
				addrs[found++] = v;
			}
		}
		ResumeThread(t);
		std::string out = "eip " + AddrName(eip) + " | stack:";
		for (int i = 0; i < found; i++) { std::string n = AddrName(addrs[i]); if (n.empty()) { char b[16]; std::snprintf(b, sizeof b, "%08X", addrs[i]); n = b; } out += " " + n; }
		Log("%s: %s", tag, out.c_str());
		CloseHandle(t);
	}
#define WHERE(s) (g_where = (s))
	static DWORD WINAPI Watchdog(void*)
	{
		LONG last = -1; int stuck = 0;
		for (;;)
		{
			Sleep(500);
			LONG f = g_frames;
			if (f == last && f > 0) { if (++stuck == 6) CrashReport("the game froze (no frame for 3 s)"); if (stuck == 6) Log("WATCHDOG: no frame finished for 3 s - stuck at: %s (native %s)", (const char*)g_where, g_nativeNow ? (const char*)g_nativeNow : "-"); if (stuck == 6 || stuck == 12) DumpMainStack(); }
			else { if (stuck >= 6) Log("WATCHDOG: frames running again (was stuck at %s)", (const char*)g_where); stuck = 0; }
			last = f;
		}
	}

	// Co-op pause: the pause menu sets the game's "user pause" and the whole world stops - and since the others see
	// our cars/characters (and the host runs the missions), it stopped for them too. While we're in a co-op game this
	// thread keeps clearing it, so the menu opens over a running game (like online play). Scripts keep running, so our
	// state keeps going out and the others keep moving.
	static volatile double g_pauseKeyUntil = 0; // test command "pausekey": hold the pause key until then
	// Opening the pause menu also saves the game clocks (the game's only CTimer "store timers" call, GTAIV 1.0.8 at
	// 0x7C5A9C) and closing it puts them back (the only "restore", 0x7C5C4D) - with the game kept running that would
	// turn the clock back by the time the menu was open (seen: -5 s after a 5 s menu). This byte says "stored";
	// clearing it makes the restore skip.
	static uint8_t& TimersStored() { return AddressSetter::GetRef<uint8_t>(0xDDDF40, 0xCFCC38); }
	static bool KeepRunningPaused() { return g_cfg.keepRunningPaused && NetIsMultiplayer() && NetGetStats().joined; }
	static DWORD WINAPI NoPauseThread(void*)
	{
		long cleared = 0, logged = 0; double lastLog = 0; bool held = false;
		for (;;)
		{
			Sleep(1);
			double now = NowMs();
			if (now < g_pauseKeyUntil) { auto& v = Pads[0].m_aValues[INPUT_FRONTEND_PAUSE]; v.m_nLastValue = 0; v.m_nCurrentValue = 255; held = true; }
			else if (held) { auto& v = Pads[0].m_aValues[INPUT_FRONTEND_PAUSE]; v.m_nLastValue = 255; v.m_nCurrentValue = 0; held = false; }
			if (!KeepRunningPaused()) continue;
			if (CTimer::m_UserPause) { CTimer::m_UserPause = 0; TimersStored() = 0; cleared++; }
			if (cleared != logged && now - lastLog > 5000.0) { Log("pause: kept the game running under the pause menu (%ld)", cleared); logged = cleared; lastLog = now; }
		}
	}

	// The minimap draws the GPS route only when the car's driver is a real player (GTAIV 1.0.8 0x8919A0: driver ==
	// us, or driver->m_bIsPlayer). A client riding with the host sits behind the host's copy, an NPC, so the route
	// the host follows never showed. In a co-op game the check becomes "the car has a driver".
	static void UpdateGpsPassengerPatch()
	{
		static uint8_t* site = nullptr; static bool checked = false, patched = false;
		if (!checked)
		{
			checked = true;
			uint8_t* a = (uint8_t*)AddressSetter::Get(0, 0x491A4D); // cmp byte ptr [esi+219h],0 ; jne (route on)
			static const uint8_t want[] = { 0x80, 0xBE, 0x19, 0x02, 0x00, 0x00, 0x00, 0x75 };
			if (a && std::memcmp(a, want, sizeof want) == 0) site = a + 7;
			else Log("gps: the route's driver check isn't where expected - passengers won't see the host's route");
		}
		bool on = NetIsMultiplayer() && NetGetStats().joined;
		if (!site || on == patched) return;
		DWORD old; VirtualProtect(site, 1, PAGE_EXECUTE_READWRITE, &old);
		*site = on ? 0xEB : 0x75;
		VirtualProtect(site, 1, old, &old);
		patched = on;
		Log("gps: route shown to passengers of other players %s", on ? "on" : "off");
	}

	// Freeze sampler: while one game frame takes over 120 ms, look at where the game thread is (once per frame,
	// at most every 2 s). The "spike:" lines say our code wasn't busy; this says what the game was doing instead.
	// Every other thread of the game: where it is, plus the first code addresses on its stack. Threads sitting in a
	// wait are listed in one short line; the busy ones get their stacks.
	static void DumpOtherThreads()
	{
		DWORD me = GetCurrentThreadId(), pid = GetCurrentProcessId();
		HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
		if (snap == INVALID_HANDLE_VALUE) return;
		THREADENTRY32 te{}; te.dwSize = sizeof te;
		std::string waiting;
		int idle = 0;
		for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te))
		{
			if (te.th32OwnerProcessID != pid || te.th32ThreadID == me || te.th32ThreadID == g_mainTid) continue;
			HANDLE t = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
			if (!t) continue;
			FILETIME c, e, k, u; ULONGLONG cpu = 0;
			if (GetThreadTimes(t, &c, &e, &k, &u)) cpu = ((ULONGLONG(k.dwHighDateTime) << 32 | k.dwLowDateTime) + (ULONGLONG(u.dwHighDateTime) << 32 | u.dwLowDateTime)) / 10000;
			uint32_t addrs[10]; int found = 0; uint32_t eip = 0;
			if (SuspendThread(t) != (DWORD)-1)
			{
				CONTEXT ctx{}; ctx.ContextFlags = CONTEXT_CONTROL;
				if (GetThreadContext(t, &ctx))
				{
					eip = ctx.Eip;
					uint32_t* sp = (uint32_t*)ctx.Esp;
					for (int i = 0; i < 2048 && found < 10; i++)
					{
						MEMORY_BASIC_INFORMATION mbi;
						if (!VirtualQuery(sp + i, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) break;
						uint32_t v = sp[i];
						if (v < 0x400000 || v > 0x7FFF0000) continue;
						if (!VirtualQuery((void*)v, &mbi, sizeof mbi) || !(mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE))) continue;
						addrs[found++] = v;
					}
				}
				ResumeThread(t);
			}
			CloseHandle(t);
			// threads whose first frames are all in ntdll / kernelbase are blocked in a wait
			std::string first = AddrName(eip);
			bool inWait = first.rfind("ntdll", 0) == 0 || first.rfind("KERNELBASE", 0) == 0 || first.rfind("win32u", 0) == 0;
			std::string line = "  thread " + std::to_string(te.th32ThreadID) + " (cpu " + std::to_string((unsigned)cpu) + " ms) eip " + first + " |";
			int shown = 0;
			for (int i = 0; i < found && shown < 8; i++) { std::string n = AddrName(addrs[i]); if (n.empty()) continue; line += " " + n; shown++; }
			Log("HITCH thread%s: %s", inWait ? " (waiting)" : " (BUSY)", line.c_str());
			if (inWait) idle++;
		}
		CloseHandle(snap);
	}

	static DWORD WINAPI HitchSampler(void*)
	{
		LONG last = -1; double since = 0, lastDump = 0; bool sampled = false;
		for (;;)
		{
			Sleep(10);
			LONG f = g_frames; double now = NowMs();
			if (f != last) { last = f; since = now; sampled = false; continue; }
			if (f <= 0 || sampled || now - since < 120.0 || now - lastDump < 2000.0 || now - since > 2500.0) continue;
			sampled = true; lastDump = now;
			DumpMainStack("HITCH sample (frame stuck 120 ms)");
			static int full = 0;
			if (full++ < 8) DumpOtherThreads(); // the game thread usually just waits on another one: who is busy
		}
	}

	static std::string ModuleDir()
	{
		HMODULE mod = nullptr;
		GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)&ModuleDir, &mod);
		char path[MAX_PATH]{};
		GetModuleFileNameA(mod, path, MAX_PATH);
		std::string s = path;
		size_t slash = s.find_last_of("\\/");
		return slash == std::string::npos ? std::string(".") : s.substr(0, slash);
	}

	static void WriteDefaultIni(const std::string& ini)
	{
		FILE* f = std::fopen(ini.c_str(), "w");
		if (!f) return;
		std::fputs(
			"; GTA IV Story Co-op settings. F10 in game reloads this file.\n"
			"[coop]\n"
			"; off | echo | host | client. Normally off: dial 2667 on the phone to host, or a room code to join\n"
			"mode=off\n"
			"; room-code lobby (server/lobby.js), host[:port]\n"
			"lobby=127.0.0.1:27950\n"
			"; client: host address. host: ignored\n"
			"host=127.0.0.1\n"
			"port=27960\n"
			"name=Niko\n"
			"; model used for other players. PLAYER (Niko) crashes the game as an NPC; real Niko players need player peds (todo)\n"
			"remote_model=M_Y_MULTIPLAYER\n"
			"; how far in the past remote players are shown (ms). Higher = smoother on bad connections, more lag\n"
			"interp_delay_ms=100\n"
			"send_rate=30\n"
			"debug=1\n"
			"; F10 in game toggles the status texts; 1 = shown from the start\n"
			"show_overlay=0\n"
			"\n"
			"; echo test mode: fake network applied to your own movement\n"
			"echo_delay_ms=120\n"
			"echo_jitter_ms=40\n"
			"echo_loss_pct=5\n"
			"echo_offset=3.0\n", f);
		std::fclose(f);
	}

	static void LoadConfig()
	{
		std::string ini = g_dir + "\\GTAIVCoop" + InstSuffix() + ".ini";
		if (GetFileAttributesA(ini.c_str()) == INVALID_FILE_ATTRIBUTES) WriteDefaultIni(ini);
		char buf[256];
		auto str = [&](const char* key, const char* def) { GetPrivateProfileStringA("coop", key, def, buf, sizeof(buf), ini.c_str()); return std::string(buf); };
		auto num = [&](const char* key, int def) { return (int)GetPrivateProfileIntA("coop", key, def, ini.c_str()); };
		auto flt = [&](const char* key, float def) { std::string v = str(key, ""); return v.empty() ? def : (float)std::atof(v.c_str()); };

		std::string mode = str("mode", "echo");
		for (auto& c : mode) c = (char)tolower(c);
		g_cfg.net.mode = mode == "host" ? NetMode::Host : mode == "client" ? NetMode::Client : mode == "echo" ? NetMode::Echo : NetMode::Off;
		g_cfg.net.hostAddr = str("host", "127.0.0.1");
		{
			std::string lob = str("lobby", "127.0.0.1:27950");
			size_t colon = lob.find(':');
			g_cfg.net.lobbyHost = lob.substr(0, colon);
			g_cfg.net.lobbyPort = colon == std::string::npos ? kDefaultLobbyPort : std::atoi(lob.c_str() + colon + 1);
			g_cfg.net.joinCode = g_cfg.net.mode == NetMode::Client ? (uint32_t)num("join_code", 0) : 0; // launcher: join by room code
		}
		g_cfg.joinTeleport = num("join_teleport", 1) != 0;
		g_cfg.missionTeleport = num("mission_teleport", 1) != 0;
		g_cfg.net.port = num("port", 27960);
		g_cfg.net.name = str("name", "Niko");
		g_cfg.net.echoDelayMs = num("echo_delay_ms", 120);
		g_cfg.net.echoJitterMs = num("echo_jitter_ms", 40);
		g_cfg.net.echoLossPct = num("echo_loss_pct", 5);
		g_cfg.remoteModel = str("remote_model", "M_Y_MULTIPLAYER");
		g_cfg.clientModel = str("client_model", "M_Y_MULTIPLAYER");
		g_cfg.traceSpawns = num("trace_spawns", 0) != 0;
		g_cfg.storyBreakpoints = num("story_breakpoints", 1) != 0;
		g_cfg.interpDelayMs = (float)num("interp_delay_ms", 100);
		g_cfg.sendRate = num("send_rate", 30);
		if (g_cfg.sendRate < 5) g_cfg.sendRate = 5; if (g_cfg.sendRate > 60) g_cfg.sendRate = 60;
		g_cfg.echoOffset = flt("echo_offset", 3.0f);
		g_cfg.debug = num("debug", 1) != 0;
		g_cfg.showOverlay = num("show_overlay", 0) != 0;
		g_cfg.gate = num("objective_gate", 1) != 0;
		g_cfg.keepRunningPaused = num("keep_running_when_paused", 1) != 0;
		g_cfg.phoneMenu = num("phone_menu", 1) != 0;
		g_cfg.gateRadius = (float)num("objective_radius", 30);
		g_cfg.gateMaxSize = (float)num("objective_max_size", 12);
		g_cfg.cutWaitMs = num("cutscene_wait_ms", 10000);
		g_cfg.traceNatives = str("trace_natives", "");
		g_cfg.traceUnknown = num("trace_unknown", 0) != 0;
		{
			g_cfg.syncGlobals.clear();
			std::string list = str("sync_globals", ""), cur;
			for (char ch : list + ",") { if (ch == ',' || ch == ' ') { if (!cur.empty()) g_cfg.syncGlobals.push_back(std::atoi(cur.c_str())); cur.clear(); } else cur += ch; }
		}
		g_cfg.traceLo = num("trace_lo", 0); g_cfg.traceHi = num("trace_hi", 0);
		Log("config: mode=%s host=%s port=%d name=%s model=%s delay=%.0f rate=%d", mode.c_str(), g_cfg.net.hostAddr.c_str(),
			g_cfg.net.port, g_cfg.net.name.c_str(), g_cfg.remoteModel.c_str(), g_cfg.interpDelayMs, g_cfg.sendRate);
	}

	// ---------------------------------------------------------------- helpers
	// perf.inl: what we asked the game to do (counted, reported every 10 s and around frame spikes)
	// ------------------------------------------------------------ car doors
	// Each game reads how far its cars' doors are open and the others copy it. Doors swing during getting in / out
	// on every game anyway, so a door is only moved once its state has held for half a second (a door left open,
	// a door shut again) - never in the middle of an animation.
	static void ReadCarDoors(Vehicle car, uint8_t out[6])
	{
		for (int d = 0; d < 6; d++)
		{
			float r = 0; S::GET_DOOR_ANGLE_RATIO(car, (unsigned)d, &r); r = std::fabs(r); // some doors (driver's) open to a negative angle
			if (!(r >= 0.f)) r = 0.f; if (r > 1.f) r = 1.f;
			out[d] = (uint8_t)(r * 250.f + 0.5f);
		}
	}
	struct DoorTrack { uint8_t want[6]; double since[6], lastApply[6]; double seen; };
	static std::unordered_map<int, DoorTrack> g_doorTrack;
	static void ApplyCarDoors(Vehicle car, const uint8_t want[6], double now)
	{
		if (!car) return;
		if (g_doorTrack.size() > 600) { for (auto it = g_doorTrack.begin(); it != g_doorTrack.end();) it = now - it->second.seen > 10000.0 ? g_doorTrack.erase(it) : std::next(it); }
		auto ins = g_doorTrack.try_emplace((int)car);
		DoorTrack& t = ins.first->second;
		if (ins.second) for (int d = 0; d < 6; d++) { t.want[d] = want[d]; t.since[d] = now; t.lastApply[d] = 0; }
		t.seen = now;
		for (int d = 0; d < 6; d++)
		{
			// a door left open swings a little: only a real change restarts the wait
			if (std::abs((int)want[d] - (int)t.want[d]) > 40) { t.want[d] = want[d]; t.since[d] = now; continue; }
			if (now - t.since[d] < 500.0 || now - t.lastApply[d] < 1000.0) continue;
			float target = t.want[d] / 250.f;
			float cur = 0; S::GET_DOOR_ANGLE_RATIO(car, (unsigned)d, &cur); cur = std::fabs(cur);
			// checked again every second: the copy's own getting-out animation shuts the door after we opened it
			if (std::fabs(cur - target) < 0.2f) continue;
			t.lastApply[d] = now;
			if (target < 0.1f) S::SHUT_CAR_DOOR(car, (unsigned)d);
			else S::CONTROL_CAR_DOOR(car, (unsigned)d, 1, target); // 1: held at that angle (0 left it swinging shut)
		}
	}

	// ------------------------------------------------------------ car look: lights, horn, engine, tyres, dents, fire
	static void CallNativeRaw(uint32_t hash, const uint32_t* args, int argc, uint32_t* ret); // story.inl
	constexpr uint32_t kNativeStartCharFire = 0x5FB31295, kNativeStartCarFire = 0x3D703ED7;

	// 8 points around the body (front, back, left, right, corners) at bumper height, in the car's own space
	static void DentPoints(Vehicle car, V3 out[kDentPoints])
	{
		static std::unordered_map<unsigned, std::pair<V3, V3>> dims;
		unsigned model = 0; S::GET_CAR_MODEL(car, &model);
		auto it = dims.find(model);
		if (it == dims.end())
		{
			S::Vector3 mn{}, mx{}; S::GET_MODEL_DIMENSIONS(model, &mn, &mx);
			it = dims.emplace(model, std::make_pair(V3(mn.x, mn.y, mn.z), V3(mx.x, mx.y, mx.z))).first;
		}
		V3 mn = it->second.first, mx = it->second.second;
		float z = mn.z + (mx.z - mn.z) * 0.4f;
		out[0] = V3(0, mx.y * 0.95f, z); out[1] = V3(0, mn.y * 0.95f, z); out[2] = V3(mn.x * 0.95f, 0, z); out[3] = V3(mx.x * 0.95f, 0, z);
		out[4] = V3(mn.x * 0.8f, mx.y * 0.8f, z); out[5] = V3(mx.x * 0.8f, mx.y * 0.8f, z); out[6] = V3(mn.x * 0.8f, mn.y * 0.8f, z); out[7] = V3(mx.x * 0.8f, mn.y * 0.8f, z);
	}
	static void ReadDents(Vehicle car, uint8_t out[kDentPoints])
	{
		V3 pts[kDentPoints]; DentPoints(car, pts);
		for (int i = 0; i < kDentPoints; i++)
		{
			S::Vector3 d{}; S::GET_CAR_DEFORMATION_AT_POS(car, pts[i].x, pts[i].y, pts[i].z, &d);
			float cm = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z) * 100.f;
			out[i] = (uint8_t)(cm > 255.f ? 255.f : cm);
		}
	}
	static void ReadCarLook(Vehicle car, bool ourPlayerDrives, CarLook& l)
	{
		l = CarLook{};
		CVehicle* v = CPools::ms_pVehiclePool->GetAt(car);
		if (!v) return;
		if (v->m_nVehicleFlags.bEngineOn) l.flags |= CL_ENGINE;
		if (v->m_nVehicleFlags.bLightsOn) l.flags |= CL_LIGHTS;
		if (v->m_nVehicleFlags2.bLongLight) l.flags |= CL_HIGHBEAM;
		if (v->m_nVehicleFlags3.bHazardLights) l.flags |= CL_HAZARD;
		if (v->m_nVehicleFlags3.bIndicatorLights) l.flags |= CL_INDICATOR;
		// our player: the horn button itself (IS_PLAYER_PRESSING_HORN stays 0 for us); others: the car's horn timer
		bool horn = v->m_nHornCounter != 0;
		if (ourPlayerDrives) horn = horn || Pads[0].m_aValues[INPUT_VEH_HORN].m_nCurrentValue > 127 || S::IS_PLAYER_PRESSING_HORN(S::CONVERT_INT_TO_PLAYERINDEX(S::GET_PLAYER_ID()));
		if (horn) l.flags |= CL_HORN;
		if (S::IS_CAR_ON_FIRE(car)) l.flags |= CL_FIRE;
		for (int t = 0; t < 6; t++) if (S::IS_CAR_TYRE_BURST(car, (unsigned)t)) l.tyres |= 1 << t;
		float e = v->m_fEngineHealth; l.engine = (int16_t)(e < -4000.f ? -4000.f : e > 1000.f ? 1000.f : e);
		// dents: 8 lookups, so only every half second per car
		struct DentCache { uint8_t d[kDentPoints]; double at; };
		static std::unordered_map<int, DentCache> cache;
		double now = NowMs();
		if (cache.size() > 800) cache.clear();
		DentCache& dc = cache[(int)car];
		if (now - dc.at > 500.0) { ReadDents(car, dc.d); dc.at = now; }
		std::memcpy(l.dent, dc.d, sizeof l.dent);
	}

	struct LookApplied { uint8_t flags = 0, tyres = 0; int16_t engine = 1000; uint8_t dentTries[kDentPoints]{}; double hornAt = 0, fireAt = 0, dentAt = 0, seen = 0; bool init = false; };
	static std::unordered_map<int, LookApplied> g_lookApplied;
	static void ApplyCarLook(Vehicle car, const CarLook& l, double now)
	{
		CVehicle* v = car ? CPools::ms_pVehiclePool->GetAt(car) : nullptr;
		if (!v) return;
		if (g_lookApplied.size() > 800) { for (auto it = g_lookApplied.begin(); it != g_lookApplied.end();) it = now - it->second.seen > 10000.0 ? g_lookApplied.erase(it) : std::next(it); }
		LookApplied& a = g_lookApplied[(int)car];
		a.seen = now;
		if (!a.init) { a.init = true; a.flags = (uint8_t)~l.flags; a.tyres = 0; S::SET_CAR_CAN_BE_VISIBLY_DAMAGED(car, true); }
		uint8_t changed = a.flags ^ l.flags;
		if (changed & CL_ENGINE) S::SET_CAR_ENGINE_ON(car, (l.flags & CL_ENGINE) != 0, true);
		if (changed & (CL_LIGHTS | CL_ENGINE)) S::FORCE_CAR_LIGHTS(car, (l.flags & CL_LIGHTS) ? 2 : 1); // 2 on, 1 off
		v->m_nVehicleFlags2.bLongLight = (l.flags & CL_HIGHBEAM) ? 1 : 0;
		if (changed & CL_HAZARD) S::SET_VEH_HAZARDLIGHTS(car, (l.flags & CL_HAZARD) != 0);
		if (changed & CL_INDICATOR) S::SET_VEH_INDICATORLIGHTS(car, (l.flags & CL_INDICATOR) != 0);
		// held horn: keep it sounding without gaps (a short SOUND_CAR_HORN ran out between calls -> it stuttered)
		if (l.flags & CL_HORN)
		{
			if (now - a.hornAt > 100.0) { a.hornAt = now; S::SOUND_CAR_HORN(car, 400); }
			if (v->m_nHornCounter < 8) v->m_nHornCounter = 8;
		}
		if ((l.flags & CL_FIRE) && !S::IS_CAR_ON_FIRE(car) && now - a.fireAt > 2000.0) { a.fireAt = now; uint32_t arg = (uint32_t)car, ret = 0; CallNativeRaw(kNativeStartCarFire, &arg, 1, &ret); }
		if (!(l.flags & CL_FIRE) && (a.flags & CL_FIRE) && S::IS_CAR_ON_FIRE(car)) S::EXTINGUISH_CAR_FIRE(car);
		a.flags = l.flags;
		for (int t = 0; t < 6; t++)
		{
			bool want = (l.tyres >> t) & 1, have = (a.tyres >> t) & 1;
			if (want && !have) S::BURST_CAR_TYRE(car, (unsigned)t);
			else if (!want && have) S::FIX_CAR_TYRE(car, (unsigned)t);
		}
		a.tyres = l.tyres;
		// engine smoke (kept above 0: below that the engine burns and the copy would blow up by itself)
		float wantEngine = (float)(l.engine < 1 ? 1 : l.engine);
		if (std::fabs(v->m_fEngineHealth - wantEngine) > 40.f) { a.engine = l.engine; S::SET_ENGINE_HEALTH(car, wantEngine); }
		// dents: push the body in where the real one is dented more (a few tries per point, a few times a second)
		if (now - a.dentAt > 300.0)
		{
			a.dentAt = now;
			uint8_t mine[kDentPoints]; ReadDents(car, mine);
			V3 pts[kDentPoints]; DentPoints(car, pts);
			bool dented = false;
			for (int i = 0; i < kDentPoints; i++)
			{
				int missing = (int)l.dent[i] - (int)mine[i];
				if (missing < 6 || a.dentTries[i] >= 4) { if (missing < 6) a.dentTries[i] = 0; continue; }
				a.dentTries[i]++;
				float force = 60.f + missing * 11.f; // tested: 600 pushes the front in ~46 cm
				if (force > 1500.f) force = 1500.f;
				S::DAMAGE_CAR(car, pts[i].x, pts[i].y, pts[i].z, force, force, true);
				dented = true;
			}
			// denting also hurts the engine / tank: keep the real car's
			if (dented) { S::SET_ENGINE_HEALTH(car, wantEngine); S::SET_PETROL_TANK_HEALTH(car, 1000.f); }
		}
	}

	static void ApplyCharFire(Ped ped, bool burning, double now)
	{
		static std::unordered_map<int, double> lastStart;
		if (!ped || !burning) return;
		if (S::IS_CHAR_ON_FIRE(ped)) return;
		double& t = lastStart[(int)ped];
		if (now - t < 2000.0) return;
		t = now;
		if (lastStart.size() > 400) lastStart.clear();
		uint32_t arg = (uint32_t)ped, ret = 0; CallNativeRaw(kNativeStartCharFire, &arg, 1, &ret);
	}

	// explosions of our own grenades / rockets (extras.inl): the other games replay them and each owner's game
	// hurts its own real characters and cars, so the hits our explosion does to copies here are not reported
	struct OwnBlast { V3 pos; double until; };
	static std::vector<OwnBlast> g_ownBlasts;
	static bool NearOwnBlast(const V3& p)
	{
		double now = NowMs();
		for (auto& b : g_ownBlasts) if (now < b.until && (b.pos - p).Len() < 15.f) return true;
		return false;
	}

	struct PerfCounters { int spawnPed = 0, spawnCar = 0, deletes = 0, modelReq = 0, story = 0; };
	static PerfCounters g_pc;
	static bool g_fakeClimb = false; // test command "fakeclimb 1": we report climbing (tests the copy's climb handling without a ladder)
	// time spent inside our native hooks (the game's scripts call them; not part of "our code" in the perf line).
	// Includes the game's own native we pass the call on to, so it's an upper bound. Game thread only.
	static int64_t g_hookTicks = 0; static uint32_t g_hookCalls = 0; static int g_hookDepth = 0;
	struct HookTime
	{
		LARGE_INTEGER t0;
		HookTime() { if (!g_hookDepth++) QueryPerformanceCounter(&t0); }
		~HookTime() { if (!--g_hookDepth) { LARGE_INTEGER t1; QueryPerformanceCounter(&t1); g_hookTicks += t1.QuadPart - t0.QuadPart; g_hookCalls++; } }
	};

	// CREATE_CAR can only build cars, bikes, boats and helicopters; a hash that isn't a vehicle here fails. (Trains were blamed
	// for a crash at GTAIV.exe+106440 once, but they create fine in tests: see SafeCreateCar.) Checked once per model.
	static bool CanCopyCarModel(uint32_t model)
	{
		static std::unordered_map<uint32_t, bool> known;
		auto it = known.find(model);
		if (it != known.end()) return it->second;
		bool ok = model && S::IS_MODEL_IN_CDIMAGE(model) && S::IS_THIS_MODEL_A_VEHICLE(model) && !S::IS_THIS_MODEL_A_TRAIN(model) && !S::IS_THIS_MODEL_A_PLANE(model);
		known[model] = ok;
		if (!ok) Log("world: vehicle model %08X can't be copied (train/plane/unknown) - skipped", model);
		return ok;
	}

	// A full vehicle or ped pool crashes CREATE_CAR / CREATE_CHAR inside the game (tested with "fillcars": GTAIV.exe+80BAFE
	// at 140 of 140 cars). Copies of other players' things stop being made a little before that, which leaves room for
	// the game's own cars and people and for mission scripts.
	// Deleting a car with someone in it leaves that character pointing at a car that no longer exists (crash, often
	// later). Everyone in it - our player, other players' copies, anyone - is put on the street next to it first.
	static void EmptyCarForDelete(Vehicle car)
	{
		if (!car || !S::DOES_VEHICLE_EXIST(car)) return;
		float x, y, z; S::GET_CAR_COORDINATES(car, &x, &y, &z);
		auto out = [&](Ped p, float side) {
			if (!p || !S::DOES_CHAR_EXIST(p) || !S::IS_CHAR_IN_ANY_CAR(p)) return;
			S::WARP_CHAR_FROM_CAR_TO_COORD(p, x + side, y, z + 1.f);
		};
		Ped d = 0; S::GET_DRIVER_OF_CAR(car, &d); out(d, -2.f);
		unsigned int seats = 0; S::GET_MAXIMUM_NUMBER_OF_PASSENGERS(car, &seats);
		for (unsigned int i = 0; i < seats && i < 8; i++)
		{
			if (S::IS_CAR_PASSENGER_SEAT_FREE(car, i)) continue;
			Ped p = 0; S::GET_CHAR_IN_CAR_PASSENGER_SEAT(car, i, &p); out(p, 2.f + i);
		}
	}

	static bool PoolHasRoom(bool car, uint32_t spare = 12)
	{
		if (car) { auto* p = CPools::ms_pVehiclePool; return p && p->m_nUsed + spare < p->m_nCount; }
		auto* p = CPools::ms_pPedPool; return p && p->m_nUsed + spare < p->m_nCount;
	}

	// CREATE_CAR for copies, guarded. A friend's game crashed inside it while copying the host's traffic
	// (GTAIV.exe+10644A, writing to a garbage address). Every vehicle model, far-off and NaN positions all create fine
	// here, so the cause is the game's state at that moment, not the car. If it happens again, this copy is lost instead of
	// the whole game, and the log says which model and where. Kept free of C++ objects (needed for __try).
	static char g_spawnNote[128];
	static double g_carSpawnPauseUntil = 0;
	static int CreateCarGuarded(uint32_t model, float x, float y, float z, Vehicle* out)
	{
		__try { S::CREATE_CAR(model, x, y, z, out, true); return 1; }
		__except (EXCEPTION_EXECUTE_HANDLER) { *out = 0; return 0; }
	}
	static bool SafeCreateCar(uint32_t model, float x, float y, float z, Vehicle* out, const char* what, uint32_t spare = 12)
	{
		*out = 0;
		if (NowMs() < g_carSpawnPauseUntil || !PoolHasRoom(true, spare)) return false;
		std::snprintf(g_spawnNote, sizeof g_spawnNote, "%s CREATE_CAR %08X at %.1f %.1f %.1f (cars %u/%u)", what, model, x, y, z,
			CPools::ms_pVehiclePool->m_nUsed, CPools::ms_pVehiclePool->m_nCount);
		const char* was = g_where; g_where = g_spawnNote; // the exception log names it
		int ok = CreateCarGuarded(model, x, y, z, out);
		g_where = was;
		if (!ok)
		{
			g_carSpawnPauseUntil = NowMs() + 10000.0;
			Log("world: the game crashed inside %s - skipped it, no new car copies for 10 s", g_spawnNote);
			return false;
		}
		return *out != 0;
	}

	// Models come from other players' games (a model mod there, an older version, a bad packet): anything the game
	// doesn't have is never requested or created, and characters / pickups must be built from the right kind of model.
	static bool ModelExists(uint32_t hash)
	{
		static std::unordered_map<uint32_t, bool> known;
		auto it = known.find(hash);
		if (it != known.end()) return it->second;
		bool ok = hash && S::IS_MODEL_IN_CDIMAGE(hash);
		known[hash] = ok;
		if (!ok) Log("models: %08X isn't in this game (another player's model mod?) - not used", hash);
		return ok;
	}
	static bool CanCopyPedModel(uint32_t hash) { return ModelExists(hash) && S::IS_THIS_MODEL_A_PED(hash); }
	static bool CanCopyObjectModel(uint32_t hash) { return ModelExists(hash) && !S::IS_THIS_MODEL_A_PED(hash) && !S::IS_THIS_MODEL_A_VEHICLE(hash); }

	static bool RequestModel(uint32_t hash)
	{
		if (!ModelExists(hash)) return false;
		if (S::HAS_MODEL_LOADED(hash)) return true;
		g_pc.modelReq++;
		CStreaming::ScriptRequestModel((int32_t)hash);
		return false;
	}

	// GTA vehicles face +Y; rotate (0,1,0) by the quaternion
	static V3 ForwardFromQuat(const Q4& q)
	{
		return V3(2 * (q.x * q.y - q.w * q.z), 1 - 2 * (q.x * q.x + q.z * q.z), 2 * (q.y * q.z + q.w * q.x));
	}

	// ---------------------------------------------------------------- driving copies with physics
	// The car is pushed along the smoothed path by writing its physics velocity and rotation velocity each
	// frame (remote velocity + a pull toward the right spot), so the wheels roll, suspension works and it
	// collides properly. It only teleports when far off (spawn, lag spike, crash).
	struct CarControls { float steer = 0, gas = 0, brake = 0; bool handbrake = false; };

	struct CarDrive
	{
		bool init = false;
		Q4 prevTarget;
		double prevMs = 0;
		float err = 0;
	};

	static inline Q4 QMul(const Q4& a, const Q4& b)
	{
		Q4 r;
		r.w = a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z;
		r.x = a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y;
		r.y = a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x;
		r.z = a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w;
		return r;
	}
	static inline Q4 QConj(const Q4& q) { Q4 r; r.x = -q.x; r.y = -q.y; r.z = -q.z; r.w = q.w; return r; }

	// rotation taking `from` to `to`, as axis*angle (world space), angle in radians
	static V3 RotationBetween(const Q4& from, const Q4& to, float* angleOut = nullptr)
	{
		Q4 d = QMul(to, QConj(from));
		if (d.w < 0) { d.x = -d.x; d.y = -d.y; d.z = -d.z; d.w = -d.w; }
		float w = d.w > 1.f ? 1.f : d.w;
		float angle = 2.f * std::acos(w);
		if (angleOut) *angleOut = angle;
		float s = std::sqrt(1.f - w * w);
		if (s < 1e-4f) return V3(0, 0, 0);
		return V3(d.x / s, d.y / s, d.z / s) * angle;
	}

	static CarControls ReadControls(Vehicle h)
	{
		CarControls c;
		if (CVehicle* v = CPools::ms_pVehiclePool->GetAt(h))
		{
			c.steer = v->m_fSteerActual; c.gas = v->m_fGasPedal; c.brake = v->m_fBrakePedal;
			c.handbrake = v->m_nVehicleFlags.bIsHandbrakeOn;
		}
		return c;
	}

	// Pedals/steering of the cars we move: the game's own AI for the (puppet) driver would set its own
	// (an idle NPC driver holds the handbrake -> locked rear wheels / burnouts), so they're written again
	// right after CAutomobile::Process.
	struct CtlOverride { CarControls ctl; double until; };
	static std::unordered_map<CVehicle*, CtlOverride> g_ctlOverride;

	static void OnProcessAutomobile(CVehicle* veh)
	{
		auto it = g_ctlOverride.find(veh);
		if (it == g_ctlOverride.end()) return;
		if (it->second.until < NowMs()) { g_ctlOverride.erase(it); return; }
		const CarControls& c = it->second.ctl;
		veh->m_fSteerDesired = c.steer; veh->m_fSteerActual = c.steer;
		veh->m_fGasPedal = c.gas; veh->m_fBrakePedal = c.brake;
		veh->m_nVehicleFlags.bIsHandbrakeOn = c.handbrake;
	}

	static void DriveCarPhysics(Vehicle h, CarDrive& d, const V3& pos, const Q4& quat, const V3& vel, const CarControls& ctl, double now)
	{
		float x, y, z; S::GET_CAR_COORDINATES(h, &x, &y, &z);
		Q4 cur; S::GET_VEHICLE_QUATERNION(h, &cur.x, &cur.y, &cur.z, &cur.w);
		V3 err = pos - V3(x, y, z);
		float rotErr = 0; V3 rotFix = RotationBetween(cur, quat, &rotErr);
		d.err = err.Len();

		CVehicle* veh = CPools::ms_pVehiclePool->GetAt(h);
		auto collider = veh ? veh->GetConstrainedCollider() : nullptr;
		auto params = (collider && collider->m_pUnkParameters) ? collider->m_pUnkParameters->m_pParams2 : nullptr;

		// target angular velocity from how the smoothed rotation moved since last frame
		V3 targetSpin(0, 0, 0);
		double dt = (now - d.prevMs) / 1000.0;
		if (d.init && dt > 0.0005 && dt < 0.25) targetSpin = RotationBetween(d.prevTarget, quat) * float(1.0 / dt);
		d.prevTarget = quat; d.prevMs = now;

		if (!d.init && params && d.err < 1.5f && rotErr < 0.35f) d.init = true; // a world car already where it should be: no teleport (that looked like a respawn)
		if (!d.init || !params || d.err > 4.f || rotErr > 1.05f) // ~60 degrees
		{
			S::SET_CAR_COORDINATES_NO_OFFSET(h, pos.x, pos.y, pos.z);
			S::SET_VEHICLE_QUATERNION(h, quat.x, quat.y, quat.z, quat.w);
			V3 fwd = ForwardFromQuat(quat);
			S::SET_CAR_FORWARD_SPEED(h, vel.x * fwd.x + vel.y * fwd.y + vel.z * fwd.z); // also wakes the physics up
			d.init = true;
		}
		else
		{
			V3 pull = err * 5.f;                          // close the gap in ~0.2 s
			float pl = pull.Len(); if (pl > 10.f) pull = pull * (10.f / pl);
			V3 v = vel + pull;
			V3 spin = targetSpin + rotFix * 8.f;
			params->m_vVelocity.x = v.x; params->m_vVelocity.y = v.y; params->m_vVelocity.z = v.z;
			params->m_vRotationVelocity.x = spin.x; params->m_vRotationVelocity.y = spin.y; params->m_vRotationVelocity.z = spin.z;
		}

		if (veh)
		{
			veh->m_fSteerDesired = ctl.steer; veh->m_fSteerActual = ctl.steer;
			veh->m_fGasPedal = ctl.gas; veh->m_fBrakePedal = ctl.brake;
			veh->m_nVehicleFlags.bIsHandbrakeOn = ctl.handbrake;
			g_ctlOverride[veh] = CtlOverride{ ctl, now + 250.0 };
		}
	}

	static void Text(float x, float y, float scale, const char* s, int r = 255, int g = 255, int b = 255)
	{
		S::SET_TEXT_SCALE(scale * 0.7f, scale);
		S::SET_TEXT_COLOUR(r, g, b, 255);
		S::SET_TEXT_DROPSHADOW(true, 0, 0, 0, 255);
		S::DISPLAY_TEXT_WITH_LITERAL_STRING(x, y, "STRING", s);
	}

	// ---------------------------------------------------------------- remote players
	struct Remote
	{
		bool active = false;
		Interpolator interp;
		Ped ped = 0;
		Vehicle car = 0;
		uint32_t carModel = 0;
		Blip blip = 0;
		uint8_t lastJump = 0;
		bool jumpInit = false;
		int moveState = -1;
		double lastTaskMs = 0;
		double carHitSentMs = 0; // combat.inl: our car hit this player's copy (reported, once per 1.5 s)
		double lastRecvMs = 0;
		char name[24]{};
		// debug
		float err = 0, bufferMs = 0, extrapMs = 0;
		const char* what = "";
		CarDrive drive;
		// combat (combat.inl)
		unsigned int baseHealth = 0;   // health we keep the copy at; drops = hits to report
		uint32_t weapon = 0;           // weapon currently given to the copy
		uint8_t lastShot = 0;
		bool shotInit = false;
		double lastCombatTask = 0;
		bool inCombat = false;
		uint8_t lastMelee = 0;
		bool meleeInit = false;
		V3 lastAim;
		// cars (vehicles.inl)
		bool carShared = false;        // r.car is a world car (copy or ours), not a private copy: never delete it
		Vehicle enterCar = 0;          // car we told the copy to get into
		double enterStart = 0;
		bool leaveTasked = false;      // told the copy to get out
		double leaveTaskMs = 0;
		double leftCarMs = 0;
		// story.inl: playing a mission animation until then (the walking code leaves the copy alone)
		double animUntil = 0;
		// appearance.inl
		uint32_t model = 0;            // model the copy was made with
		uint8_t var[11][2]{};          // clothes applied
		bool varSet = false;
		bool phoneOn = false; double phoneTaskMs = 0, duckMs = 0; uint8_t posture = 0; // appearance.inl ApplyPosture
		bool ragdolling = false; uint8_t climbMode = 0; double climbStart = 0; uint8_t swing = 0; double unknownCarSince = 0, driveStart = 0; // swing: next punch animation (combat.inl); vehicles: hand-over in flight / started driving a world car
		uint8_t radioSeqSeen = 0;
		bool radioInit = false;
		// walking watchdog (UpdateOnFoot): the player moves but the copy's walk doesn't move it
		double stuckSince = 0, lastUnstickMs = 0;
		int nudges = 0;                // sideways corrections (look like small teleports), reported every 10 s
		unsigned int healthPeak = 0;   // combat.inl MirrorHealth: max health given to a copied NPC
		Ped aimTarget = 0;             // combat.inl: character the copy was told to aim at
	};

	static Remote g_remotes[256];
	static Ped g_me = 0; // our player's ped, updated every frame

	// appearance.inl
	static uint32_t WantedRemoteModel(const PlayerState& st);
	static void CheckRemoteModel(Remote& r, const PlayerState& st);
	static void ApplyRemoteClothes(Remote& r, const PlayerState& st);
	static bool ApplyRagdoll(Remote& r, bool want, const Sample& s);
	static void ApplyPosture(Remote& r, bool duck, bool phone, bool cover, double now); // appearance.inl
	// combat.inl
	static void SetupPuppet(Remote& r);
	static bool ApplyPlayerCombat(Remote& r, const Sample& s, double now);
	static void ApplyPassenger(Remote& r, const Sample& s, double now);
	static bool ApplyEntering(Remote& r, const Sample& s, double now);
	static Vehicle ResolveWorldCar(uint32_t netId); // world car handle for a net id (copy or ours), 0 if none
	static std::unordered_set<int> g_remoteDriven;  // world cars another player is driving this frame

	static void DespawnRemote(Remote& r)
	{
		if (r.blip && S::DOES_BLIP_EXIST(r.blip)) S::REMOVE_BLIP(r.blip);
		r.blip = 0;
		if (r.ped && S::DOES_CHAR_EXIST(r.ped))
		{
			if (S::IS_CHAR_IN_ANY_CAR(r.ped)) // driver or passenger (a passenger copy has no r.car): never delete it seated
			{
				float x, y, z; S::GET_CHAR_COORDINATES(r.ped, &x, &y, &z);
				S::WARP_CHAR_FROM_CAR_TO_COORD(r.ped, x, y, z + 1.f);
			}
			g_pc.deletes++, S::DELETE_CHAR(&r.ped);
		}
		r.ped = 0;
		if (r.car && r.carShared && S::DOES_VEHICLE_EXIST(r.car)) S::LOCK_CAR_DOORS(r.car, 1);
		else if (r.car && S::DOES_VEHICLE_EXIST(r.car)) { EmptyCarForDelete(r.car); g_pc.deletes++, S::DELETE_CAR(&r.car); } // we may ride in it
		r.car = 0; r.carModel = 0; r.moveState = -1; r.carShared = false;
	}

	// The copy is still in / climbing out of a car while the real player is already on foot:
	// let the exit animation play instead of teleporting (that put it on the roof).
	static bool FinishGettingOut(Remote& r, const Sample& s, double now)
	{
		if (r.leaveTasked && now - r.leaveTaskMs < 1500.0) { r.what = "getting out"; return true; }
		if (!S::IS_CHAR_IN_ANY_CAR(r.ped)) { r.leftCarMs = 0; r.leaveTasked = false; return false; }
		Vehicle c = 0; S::STORE_CAR_CHAR_IS_IN_NO_SAVE(r.ped, &c);
		if (r.leftCarMs == 0) r.leftCarMs = now;
		if (!r.leaveTasked && c) { S::TASK_LEAVE_CAR(r.ped, c); r.leaveTasked = true; r.leaveTaskMs = now; return true; }
		if (now - r.leftCarMs < 2500.0) { r.what = "getting out"; return true; }
		S::WARP_CHAR_FROM_CAR_TO_COORD(r.ped, s.pos.x, s.pos.y, s.pos.z);
		r.leftCarMs = 0; r.leaveTasked = false; r.moveState = -1;
		return false;
	}

	// done with the car we were driving: a world car stays (just unlocked), a private copy goes
	static void ReleaseCar(Remote& r)
	{
		if (!r.car) return;
		if (S::DOES_VEHICLE_EXIST(r.car))
		{
			if (S::IS_CHAR_IN_CAR(r.ped, r.car)) { float x, y, z; S::GET_CHAR_COORDINATES(r.ped, &x, &y, &z); S::WARP_CHAR_FROM_CAR_TO_COORD(r.ped, x + 2.f, y, z); }
			if (r.carShared) S::LOCK_CAR_DOORS(r.car, 1);
			else g_pc.deletes++, S::DELETE_CAR(&r.car);
		}
		r.car = 0; r.carModel = 0; r.carShared = false; r.moveState = -1;
	}

	static void OnRemoteState(const PlayerState& in)
	{
		PlayerState s = in;
		if (s.playerId == kEchoId) // shift the ghost sideways so it doesn't stand inside you
		{
			s.pos[0] += g_cfg.echoOffset;
		}
		Remote& r = g_remotes[s.playerId];
		if (!r.active)
		{
			r = Remote{};
			r.active = true;
			Log("player %d (%s) appeared", s.playerId, s.name);
		}
		std::memcpy(r.name, s.name, sizeof(r.name)); r.name[23] = 0;
		r.lastRecvMs = NowMs();
		r.interp.Push(s, r.lastRecvMs);
	}

	static void RemoveProxiesOfOwner(uint8_t ownerId); // world.inl

	static void OnRemoteLeave(uint8_t id)
	{
		RemoveProxiesOfOwner(id); // their cars/peds go with them
		Remote& r = g_remotes[id];
		if (!r.active) return;
		Log("player %d (%s) left", id, r.name);
		DespawnRemote(r);
		r = Remote{};
	}

	static bool EnsurePed(Remote& r, const Sample& s)
	{
		if (r.ped && S::DOES_CHAR_EXIST(r.ped)) return true;
		r.ped = 0; r.car = 0; r.carModel = 0; r.blip = 0; r.moveState = -1; r.climbMode = 0; // handles die on game reload
		// a full ped pool crashes CREATE_CHAR; another player matters more than a traffic copy, so a smaller margin
		if (!PoolHasRoom(false, 2)) { r.what = "no room for characters"; return false; }
		uint32_t model = WantedRemoteModel(*s.latest);
		if (!RequestModel(model)) { r.what = "loading model"; return false; }
		if (g_cfg.traceSpawns) g_trace = 300; // per-call trace (each line is a flushed disk write: only when asked for)
		TR("CREATE_CHAR model=%s (%08X)", g_cfg.remoteModel.c_str(), model);
		g_pc.spawnPed++, S::CREATE_CHAR(26, model, s.pos.x, s.pos.y, s.pos.z, &r.ped, true);
		TR(" -> ped handle %d", r.ped);
		if (!r.ped) { r.what = "create failed"; return false; }
		r.model = model; r.varSet = false; r.ragdolling = false;
		TR("SET_CHAR_INVINCIBLE"); S::SET_CHAR_INVINCIBLE(r.ped, true);
		TR("SET_CHAR_PROOFS"); S::SET_CHAR_PROOFS(r.ped, true, true, true, true, true);
		S::SET_CHAR_DROPS_WEAPONS_WHEN_DEAD(r.ped, false); S::SET_CHAR_MONEY(r.ped, 0); // drops come from the real one (extras.inl)
		TR("SET_BLOCKING_OF_NON_TEMPORARY_EVENTS"); S::SET_BLOCKING_OF_NON_TEMPORARY_EVENTS(r.ped, true); // don't react to the world on its own
		TR("SET_CHAR_KEEP_TASK"); S::SET_CHAR_KEEP_TASK(r.ped, true);
		TR("SET_CHAR_CANT_BE_DRAGGED_OUT"); S::SET_CHAR_CANT_BE_DRAGGED_OUT(r.ped, true);
		TR("SET_CHAR_NEVER_TARGETTED"); S::SET_CHAR_NEVER_TARGETTED(r.ped, true);
		TR("SET_CHAR_WILL_FLY_THROUGH_WINDSCREEN"); S::SET_CHAR_WILL_FLY_THROUGH_WINDSCREEN(r.ped, false);
		TR("SET_CHAR_DROPS_WEAPONS_WHEN_DEAD"); S::SET_CHAR_DROPS_WEAPONS_WHEN_DEAD(r.ped, false);
		TR("SET_CHAR_HEADING"); S::SET_CHAR_HEADING(r.ped, s.heading);
		TR("ADD_BLIP_FOR_CHAR"); S::ADD_BLIP_FOR_CHAR(r.ped, &r.blip);
		TR(" -> blip %d", r.blip);
		if (r.blip) { TR("CHANGE_BLIP_COLOUR"); S::CHANGE_BLIP_COLOUR(r.blip, 3); TR("CHANGE_BLIP_NAME_FROM_ASCII"); S::CHANGE_BLIP_NAME_FROM_ASCII(r.blip, r.name); }
		if (NetIsMultiplayer()) SetupPuppet(r);
		Log("spawned ped for %s", r.name);
		return true;
	}

	// The copy was told to walk/run but doesn't move. Something left it unable to walk (a task that won't end, frozen,
	// stuck in a car state...) and it only got the small position corrections, which look like teleporting.
	// First time: clear everything on it and walk again. Again within 10 s: remake the copy from scratch.
	static void UnstickCopy(Remote& r, float wantSpd, float hasSpd, double now)
	{
		Ped p = r.ped;
		bool again = now - r.lastUnstickMs < 10000.0;
		r.lastUnstickMs = now;
		unsigned int hp = 0; S::GET_CHAR_HEALTH(p, &hp);
		Log("copy of %s: not walking although the player moves (%.1f m/s, copy %.1f m/s) | in car %d ragdoll %d injured %d hp %u | mission anim %d combat %d getting out %d | %s",
			r.name, wantSpd, hasSpd, (int)S::IS_CHAR_IN_ANY_CAR(p), (int)S::IS_PED_RAGDOLL(p), (int)S::IS_CHAR_FATALLY_INJURED(p), hp,
			(int)(r.animUntil > now), (int)r.inCombat, (int)r.leaveTasked, again ? "remaking the copy" : "clearing its tasks");
		r.moveState = -1; r.animUntil = 0; r.inCombat = false; r.leaveTasked = false; r.leftCarMs = 0;
		if (!again)
		{
			S::FREEZE_CHAR_POSITION(p, false);
			S::CLEAR_CHAR_TASKS_IMMEDIATELY(p);
			return;
		}
		if (r.blip && S::DOES_BLIP_EXIST(r.blip)) S::REMOVE_BLIP(r.blip);
		r.blip = 0;
		if (S::DOES_CHAR_EXIST(p)) g_pc.deletes++, S::DELETE_CHAR(&r.ped);
		r.ped = 0; // EnsurePed makes a new one next frame
	}

	// The player is climbing (ladder, wall): walking the copy to that spot makes it fall and get snapped up again
	// and again. First the game's own ladder task is tried (real animation, when the copy stands at the ladder);
	// if the copy isn't climbing 0.5 s later, it's held in the air (frozen, no fall) and moved along with the player.
	enum { CLIMB_NONE, CLIMB_TRY, CLIMB_GAME, CLIMB_HOLD };
	static void ApplyClimbing(Remote& r, const Sample& s, double now)
	{
		Ped p = r.ped;
		if (r.climbMode == CLIMB_NONE)
		{
			r.climbMode = CLIMB_TRY; r.climbStart = now; r.moveState = -1;
			S::TASK_CLIMB_LADDER(p, 0);
			Log("copy of %s: climbing", r.name);
		}
		if (r.climbMode == CLIMB_TRY && now - r.climbStart > 500.0)
		{
			r.climbMode = S::IS_PED_CLIMBING(p) ? CLIMB_GAME : CLIMB_HOLD;
			if (r.climbMode == CLIMB_HOLD) S::FREEZE_CHAR_POSITION(p, true);
			Log("copy of %s: %s", r.name, r.climbMode == CLIMB_GAME ? "climbs with the game's animation" : "held and moved along (no ladder here)");
		}
		float x, y, z; S::GET_CHAR_COORDINATES(p, &x, &y, &z);
		V3 err = s.pos - V3(x, y, z);
		r.err = err.Len2D();
		// the game's climb keeps its own pace: only pulled back when it drifts; held: follows exactly
		if (r.climbMode != CLIMB_GAME || err.Len2D() > 1.0f || std::fabs(err.z) > 1.5f)
		{
			S::SET_CHAR_COORDINATES_NO_OFFSET(p, s.pos.x, s.pos.y, s.pos.z);
			S::SET_CHAR_HEADING(p, s.heading);
		}
		r.what = r.climbMode == CLIMB_GAME ? "climbing" : "climbing (held)";
	}
	static void EndClimbing(Remote& r)
	{
		if (r.climbMode == CLIMB_NONE) return;
		if (r.ped && S::DOES_CHAR_EXIST(r.ped)) S::FREEZE_CHAR_POSITION(r.ped, false);
		r.climbMode = CLIMB_NONE; r.moveState = -1;
	}

	static void UpdateOnFoot(Remote& r, const Sample& s, double now)
	{
		Ped p = r.ped;
		if (r.car) ReleaseCar(r); // just got out

		TR("GET_CHAR_COORDINATES");
		float x, y, z, h; S::GET_CHAR_COORDINATES(p, &x, &y, &z); S::GET_CHAR_HEADING(p, &h);
		V3 cur(x, y, z), err = s.pos - cur;
		float e = err.Len2D();
		r.err = e;

		// far off (teleport, respawn, missed a lot): snap
		if (e > 5.f || std::fabs(err.z) > 3.f)
		{
			TR("SET_CHAR_COORDINATES_NO_OFFSET");
			S::SET_CHAR_COORDINATES_NO_OFFSET(p, s.pos.x, s.pos.y, s.pos.z);
			TR("SET_CHAR_HEADING");
			S::SET_CHAR_HEADING(p, s.heading);
			r.moveState = -1; r.what = "snap";
			return;
		}

		// a mission animation is playing on this copy: leave it alone until the player moves
		if (r.animUntil > now)
		{
			if (s.vel.Len2D() < 0.6f) { r.what = "animation"; return; }
			r.animUntil = 0;
		}

		// jumps are an event (counter), so a lost packet doesn't lose the jump
		uint8_t jc = s.latest->jumpCount;
		if (!r.jumpInit) { r.lastJump = jc; r.jumpInit = true; }
		TR("TASK_JUMP");
		if (jc != r.lastJump) { r.lastJump = jc; S::TASK_JUMP(p, true); r.moveState = -1; r.lastTaskMs = now; r.what = "jump"; return; }

		// let the game animate the walk: task it toward where the player is heading
		float spd = s.vel.Len2D();
		int ms = spd < 0.5f ? 0 : spd < 2.6f ? 2 : spd < 5.6f ? 3 : 4; // stand / walk / run / sprint
		if (ms == 0 && e > 0.35f) ms = 2; // stopped but not quite there: walk the last bit

		if (ms == 0)
		{
			TR("CLEAR_CHAR_TASKS");
			if (r.moveState != 0) { S::CLEAR_CHAR_TASKS(p); r.moveState = 0; }
			TR("SET_CHAR_HEADING");
			S::SET_CHAR_HEADING(p, LerpAngleDeg(h, s.heading, 0.25f));
			TR("SET_CHAR_MOVE_ANIM_SPEED_MULTIPLIER");
			S::SET_CHAR_MOVE_ANIM_SPEED_MULTIPLIER(p, 1.0f);
			r.stuckSince = 0;
			r.what = "idle";
			return;
		}

		V3 goal = s.pos + s.vel * 0.5f; // aim a bit ahead so the ped never "arrives" and stops mid-run
		if (ms != r.moveState || now - r.lastTaskMs > 150.0)
		{
			TR("TASK_GO_STRAIGHT_TO_COORD");
			S::TASK_GO_STRAIGHT_TO_COORD(p, goal.x, goal.y, goal.z, ms, 45000);
			r.moveState = ms; r.lastTaskMs = now;
		}

		// catch up / slow down smoothly instead of teleporting: scale the animation speed by how far behind we are
		V3 dir = spd > 0.01f ? s.vel * (1.f / spd) : V3(0, 0, 0);
		float along = err.x * dir.x + err.y * dir.y; // + = remote is ahead of our ped
		float mult = 1.f + along * 0.35f;
		if (mult < 0.75f) mult = 0.75f; if (mult > 1.4f) mult = 1.4f;
		TR("SET_CHAR_MOVE_ANIM_SPEED_MULTIPLIER");
		S::SET_CHAR_MOVE_ANIM_SPEED_MULTIPLIER(p, mult);

		// sideways drift the animation can't fix: small nudge, rarely
		float side = std::fabs(err.x * -dir.y + err.y * dir.x);
		TR("SET_CHAR_COORDINATES_NO_OFFSET");
		if (side > 1.2f) { S::SET_CHAR_COORDINATES_NO_OFFSET(p, x + err.x * 0.25f, y + err.y * 0.25f, z); r.nudges++; }

		// watchdog: the player clearly moves but the copy has stood still for a while despite being told to walk
		float mySpd = 0; S::GET_CHAR_SPEED(p, &mySpd);
		if (spd > 1.2f && mySpd < 0.3f) { if (!r.stuckSince) r.stuckSince = now; }
		else r.stuckSince = 0;
		if (r.stuckSince && now - r.stuckSince > 1200.0) { r.stuckSince = 0; UnstickCopy(r, spd, mySpd, now); return; }

		r.what = ms == 2 ? "walk" : ms == 3 ? "run" : "sprint";
	}

	static void UpdateDriving(Remote& r, const Sample& s, double now)
	{
		const PlayerState& st = *s.latest;
		// drive the same world car everyone sees when there is one (so entering, jacking and getting out
		// are real animations on a real car); otherwise a private copy just for this player
		Vehicle shared = (NetIsMultiplayer() && st.carNetId) ? ResolveWorldCar(st.carNetId) : 0;
		// The car's id we don't know (yet): it was just handed over to this player and the hand-over message is
		// still on its way. Keep the world car we have, or wait - don't make a private copy (that popped up as a
		// second car and then jumped into place when the hand-over arrived).
		if (NetIsMultiplayer() && st.carNetId && !shared)
		{
			if (!r.unknownCarSince) r.unknownCarSince = now;
			if (now - r.unknownCarSince < 3000.0)
			{
				if (r.car && r.carShared && S::DOES_VEHICLE_EXIST(r.car)) shared = r.car;
				else { r.what = "waiting for the car"; return; }
			}
		}
		else r.unknownCarSince = 0;
		if (shared && r.car != shared)
		{
			if (r.car && !r.carShared)
			{
				if (S::IS_CHAR_IN_ANY_CAR(r.ped)) S::WARP_CHAR_FROM_CAR_TO_COORD(r.ped, s.pos.x, s.pos.y, s.pos.z + 1.f);
				if (S::DOES_VEHICLE_EXIST(r.car)) g_pc.deletes++, S::DELETE_CAR(&r.car);
			}
			else if (r.car && S::DOES_VEHICLE_EXIST(r.car)) S::LOCK_CAR_DOORS(r.car, 1);
			r.car = shared; r.carShared = true; r.carModel = st.carModel; r.drive = CarDrive{}; r.driveStart = now;
			S::LOCK_CAR_DOORS(shared, 2); // no jacking a player (G = ride along)
			Log("%s drives world car %08X", r.name, st.carNetId);
		}
		else if (!shared && r.carShared)
		{
			if (r.car && S::DOES_VEHICLE_EXIST(r.car))
			{
				if (S::IS_CHAR_IN_CAR(r.ped, r.car)) S::WARP_CHAR_FROM_CAR_TO_COORD(r.ped, s.pos.x, s.pos.y, s.pos.z + 1.f);
				S::LOCK_CAR_DOORS(r.car, 1);
			}
			r.car = 0; r.carShared = false; r.carModel = 0;
		}
		TR("DOES_VEHICLE_EXIST");
		if (r.car && r.carShared && !S::DOES_VEHICLE_EXIST(r.car)) { r.car = 0; r.carShared = false; r.carModel = 0; }
		if (r.car && !r.carShared && (!S::DOES_VEHICLE_EXIST(r.car) || r.carModel != st.carModel))
		{
			TR("DOES_VEHICLE_EXIST");
			if (S::DOES_VEHICLE_EXIST(r.car))
			{
				TR("IS_CHAR_IN_ANY_CAR");
				if (S::IS_CHAR_IN_ANY_CAR(r.ped)) S::WARP_CHAR_FROM_CAR_TO_COORD(r.ped, s.pos.x, s.pos.y, s.pos.z + 1.f);
				TR("DELETE_CAR");
				g_pc.deletes++, S::DELETE_CAR(&r.car);
			}
			r.car = 0; r.carModel = 0;
		}
		if (!r.car)
		{
			if (!CanCopyCarModel(st.carModel)) { r.what = "car can't be copied"; return; } // check before loading anything
			if (!RequestModel(st.carModel)) { r.what = "loading car"; return; }
			TR("CREATE_CAR");
			g_pc.spawnCar++, SafeCreateCar(st.carModel, s.pos.x, s.pos.y, s.pos.z, &r.car, "player car", 2);
			if (!r.car) { r.what = "car create failed"; return; }
			r.carModel = st.carModel;
			TR("CHANGE_CAR_COLOUR");
			S::CHANGE_CAR_COLOUR(r.car, st.carColour[0], st.carColour[1]);
			TR("SET_CAR_PROOFS");
			S::SET_CAR_PROOFS(r.car, true, true, true, true, true); // damage sync comes in step 2
			TR("LOCK_CAR_DOORS");
			S::LOCK_CAR_DOORS(r.car, 2);                           // no jacking other players (yet)
			TR("SET_CAR_ENGINE_ON");
			S::SET_CAR_ENGINE_ON(r.car, true, true);
			TR("WARP_CHAR_INTO_CAR");
			S::WARP_CHAR_INTO_CAR(r.ped, r.car);
			S::SET_VEHICLE_QUATERNION(r.car, s.carQuat.x, s.carQuat.y, s.carQuat.z, s.carQuat.w);
			r.drive = CarDrive{};
			Log("spawned car %08X for %s", st.carModel, r.name);
		}
		if (r.carShared) g_remoteDriven.insert(r.car);

		if (st.flags & SF_EXITING)
		{
			if (!r.leaveTasked && S::IS_CHAR_IN_CAR(r.ped, r.car)) { S::TASK_LEAVE_CAR(r.ped, r.car); r.leaveTasked = true; r.leaveTaskMs = now; }
		}
		else
		{
			r.leaveTasked = false; r.leftCarMs = 0;
			if (!S::IS_CHAR_IN_CAR(r.ped, r.car))
			{
				Vehicle using_ = 0; S::GET_CAR_CHAR_IS_USING(r.ped, &using_);
				bool gettingIn = using_ == r.car && now - r.enterStart < 5000.0; // still playing the enter / jack animation
				if (!gettingIn) { S::WARP_CHAR_INTO_CAR(r.ped, r.car); r.enterCar = 0; }
			}
		}

		ApplyCarDoors(r.car, st.carDoors, now);
		ApplyCarLook(r.car, st.carLook, now);
		CarControls ctl; ctl.steer = st.carSteer; ctl.gas = st.carGas; ctl.brake = st.carBrake; ctl.handbrake = st.carHandbrake != 0;
		// just got in: the smoothed path still blends in the on-foot positions (beside the door) - leave the
		// parked world car alone until it's all driving samples
		if (r.carShared && now - r.driveStart < g_cfg.interpDelayMs + 150.0) { r.what = "driving (world car)"; return; }
		DriveCarPhysics(r.car, r.drive, s.pos, s.carQuat, s.carVel, ctl, now);
		r.err = r.drive.err;
		r.what = (st.flags & SF_EXITING) ? "getting out" : r.carShared ? "driving (world car)" : "driving";
	}

	static void UpdateRemotes(double now)
	{
		g_remoteDriven.clear();
		for (int i = 0; i < 256; i++)
		{
			Remote& r = g_remotes[i];
			if (!r.active || r.interp.Empty()) continue;
			Sample s;
			if (!r.interp.Get(now, g_cfg.interpDelayMs, s)) continue;
			r.bufferMs = s.bufferMs; r.extrapMs = s.extrapolatedMs;
			CheckRemoteModel(r, *s.latest);
			if (!EnsurePed(r, s)) continue;
			ApplyRemoteClothes(r, *s.latest);
			if (!(s.latest->flags2 & SF2_CLIMBING)) EndClimbing(r); // also when they go straight into a car
			uint8_t f = s.latest->flags;
			if (f & SF_PASSENGER) { ApplyPassenger(r, s, now); continue; }
			if (f & SF_DRIVING) { UpdateDriving(r, s, now); continue; }
			if (FinishGettingOut(r, s, now)) continue;
			if (r.car) ReleaseCar(r);
			ApplyCharFire(r.ped, (s.latest->flags2 & SF2_ON_FIRE) != 0, now);
			if (ApplyRagdoll(r, (s.latest->flags2 & SF2_RAGDOLL) != 0, s)) { EndClimbing(r); r.what = "ragdoll"; continue; }
			if (s.latest->flags2 & SF2_CLIMBING) { ApplyClimbing(r, s, now); continue; }
			EndClimbing(r);
			if ((f & SF_ENTERING) && NetIsMultiplayer() && ApplyEntering(r, s, now)) continue;
			r.enterCar = 0;
			ApplyPosture(r, (f & SF_DUCKING) != 0, (s.latest->flags2 & SF2_PHONE) != 0, (s.latest->flags2 & SF2_COVER) != 0, now);
			if (NetIsMultiplayer() && ApplyPlayerCombat(r, s, now)) continue;
			else UpdateOnFoot(r, s, now);
		}
		// diagnostics: what each copy is doing when it isn't plain walking, and how often it had to be snapped
		static const char* lastWhat[256]; static int snaps[256]; static double lastReport = 0;
		for (int i = 0; i < 256; i++)
		{
			Remote& r = g_remotes[i];
			if (!r.active) continue;
			const char* w = r.what ? r.what : "";
			if (!std::strcmp(w, "snap")) snaps[i]++;
			bool plain = !*w || !std::strcmp(w, "idle") || !std::strcmp(w, "walk") || !std::strcmp(w, "run") || !std::strcmp(w, "sprint") || !std::strcmp(w, "snap") || !std::strcmp(w, "jump");
			bool lastPlain = !lastWhat[i] || !*lastWhat[i] || !std::strcmp(lastWhat[i], "idle") || !std::strcmp(lastWhat[i], "walk") || !std::strcmp(lastWhat[i], "run") || !std::strcmp(lastWhat[i], "sprint") || !std::strcmp(lastWhat[i], "snap") || !std::strcmp(lastWhat[i], "jump");
			if (lastWhat[i] && std::strcmp(w, lastWhat[i]) && !(plain && lastPlain)) Log("copy of %s: %s", r.name, plain ? "walking normally" : w);
			lastWhat[i] = w;
		}
		if (now - lastReport > 10000.0)
		{
			lastReport = now;
			for (int i = 0; i < 256; i++) if (g_remotes[i].active && g_remotes[i].nudges > 15) { Log("copy of %s: pushed sideways %d times in 10 s (its walk drifts off the player's path)", g_remotes[i].name, g_remotes[i].nudges); g_remotes[i].nudges = 0; } else g_remotes[i].nudges = 0;
			for (int i = 0; i < 256; i++) if (snaps[i] > 3) { Log("copy of %s: snapped into place %d times in 10 s (couldn't keep up by walking)", g_remotes[i].name, snaps[i]); snaps[i] = 0; } else snaps[i] = 0;
		}
	}
}

#include "world.inl"
#include "combat.inl"
#include "vehicles.inl"
#include "missions.inl"
#include "objectives.inl"
#include "trace.inl"
#include "cutscenes.inl"
#include "story.inl"
#include "phone.inl"
#include "phonemenu.inl"
#include "appearance.inl"
#include "extras.inl"
#include "commands.inl"
#include "perf.inl"

namespace coop
{
	// ---------------------------------------------------------------- local player
	static uint8_t g_jumpCount = 0;
	static bool g_wasInAir = false;
	static double g_lastSendMs = 0;

	static bool CaptureLocal(PlayerState& st, Ped& outPed)
	{
		Player player = S::CONVERT_INT_TO_PLAYERINDEX(S::GET_PLAYER_ID());
		if (!S::IS_PLAYER_PLAYING(player)) return false;
		Ped ped = 0; S::GET_PLAYER_CHAR(player, &ped);
		if (!ped) return false;
		outPed = ped;

		std::memset(&st, 0, sizeof(st));
		st.timeMs = (uint32_t)NowMs();
		S::GET_CHAR_COORDINATES(ped, &st.pos[0], &st.pos[1], &st.pos[2]);
		S::GET_CHAR_VELOCITY(ped, &st.vel[0], &st.vel[1], &st.vel[2]);
		S::GET_CHAR_HEADING(ped, &st.heading);
		unsigned int hp = 0; S::GET_CHAR_HEALTH(ped, &hp); st.health = (uint16_t)hp;

		if (S::IS_CHAR_IN_ANY_CAR(ped))
		{
			Vehicle car = 0; S::STORE_CAR_CHAR_IS_IN_NO_SAVE(ped, &car);
			Ped driver = 0; if (car) S::GET_DRIVER_OF_CAR(car, &driver);
			if (car && driver == ped)
			{
				st.flags |= SF_DRIVING;
				S::GET_CAR_COORDINATES(car, &st.pos[0], &st.pos[1], &st.pos[2]);
				S::GET_VEHICLE_QUATERNION(car, &st.carQuat[0], &st.carQuat[1], &st.carQuat[2], &st.carQuat[3]);
				S::Vector3 v{}; S::GET_CAR_SPEED_VECTOR(car, &v, false);
				st.carVel[0] = v.x; st.carVel[1] = v.y; st.carVel[2] = v.z;
				st.vel[0] = v.x; st.vel[1] = v.y; st.vel[2] = v.z;
				unsigned int model = 0; S::GET_CAR_MODEL(car, &model); st.carModel = model;
				S::ColourIndex c1 = 0, c2 = 0; S::GET_CAR_COLOURS(car, &c1, &c2);
				st.carColour[0] = (uint8_t)c1; st.carColour[1] = (uint8_t)c2;
				CarControls ctl = ReadControls(car);
				st.carSteer = ctl.steer; st.carGas = ctl.gas; st.carBrake = ctl.brake; st.carHandbrake = ctl.handbrake;
				ReadCarDoors(car, st.carDoors);
				ReadCarLook(car, true, st.carLook);
			}
			else if (NetIsMultiplayer()) CapturePassenger(st, ped);
		}
		else
		{
			bool inAir = S::IS_CHAR_IN_AIR(ped);
			bool climbing = S::IS_PED_CLIMBING(ped) || g_fakeClimb; // ladder, wall, fence: the copy is moved along instead of walked (fakeclimb: test)
			if (climbing) st.flags2 |= SF2_CLIMBING;
			if (inAir && !g_wasInAir && st.vel[2] > 1.5f && !climbing) g_jumpCount++; // took off going up = jump (not a fall, not a climb)
			g_wasInAir = inAir;
			if (inAir) st.flags |= SF_IN_AIR;
			if (S::IS_CHAR_DUCKING(ped)) st.flags |= SF_DUCKING;
			if (S::IS_PED_IN_COVER(ped)) st.flags2 |= SF2_COVER;
			int phoneSub = 0; if (S::GET_MOBILE_PHONE_TASK_SUB_TASK(ped, &phoneSub)) st.flags2 |= SF2_PHONE;
		}
		st.jumpCount = g_jumpCount;
		if (NetIsMultiplayer()) { CaptureCarTransitions(st, ped); CaptureLocalCombat(st, player, ped); CaptureMissionState(st); CaptureAppearance(st, ped); CaptureRadio(st, ped); }
		return true;
	}

	// ---------------------------------------------------------------- overlay
	static void DrawOverlay(double now)
	{
		const NetStats& ns = NetGetStats();
		const char* mode = g_cfg.net.mode == NetMode::Host ? "HOST" : g_cfg.net.mode == NetMode::Client ? "CLIENT" :
			g_cfg.net.mode == NetMode::Echo ? "ECHO TEST" : "OFF";
		char line[200];
		char room[32] = "";
		if (g_cfg.net.mode == NetMode::Host && ns.roomCode) std::snprintf(room, sizeof room, "  |  room %06u", ns.roomCode);
		std::snprintf(line, sizeof(line), "CO-OP %s%s  |  others: %d  |  %s", mode, room, ns.connectedPlayers,
			g_cfg.net.mode == NetMode::Client && !ns.joined && !ns.failed ? "connecting..." : ns.lastEvent.c_str());
		// prompts needed to play: always
		DrawPhoneText(now);
		if (NetIsMultiplayer() && *GateStatusText(now)) Text(0.30f, 0.80f, 0.40f, GateStatusText(now), 255, 230, 60);
		if (NetIsMultiplayer() && *BlockedMissionText(now)) Text(0.30f, 0.85f, 0.40f, BlockedMissionText(now), 255, 120, 90);
		if (NetIsMultiplayer() && *CutStatusText()) Text(0.30f, 0.90f, 0.35f, CutStatusText(), 255, 255, 255);
		// status and debug texts: only after F10
		if (!g_cfg.showOverlay) return;
		Text(0.02f, 0.02f, 0.30f, line, 120, 220, 255);
		if (NetIsMultiplayer() && *MissionStatusText()) Text(0.02f, 0.045f, 0.30f, MissionStatusText(), 255, 200, 90);
		if (!g_cfg.debug) return;

		float y = 0.075f;
		for (int i = 0; i < 256; i++)
		{
			Remote& r = g_remotes[i];
			if (!r.active) continue;
			std::snprintf(line, sizeof(line), "%s [%d]  %s  err %.2fm  buffer %.0fms  extrap %.0fms  last pkt %.0fms ago",
				r.name, i, r.what, r.err, r.bufferMs, r.extrapMs, now - r.lastRecvMs);
			Text(0.02f, y, 0.25f, line);
			y += 0.025f;
		}
		if (NetIsMultiplayer())
		{
			int proxyCars = 0, proxyPeds = 0;
			for (auto& kv : g_proxies) (kv.second.kind == EK_CAR ? proxyCars : proxyPeds)++;
			if (g_suppressed) std::snprintf(line, sizeof(line), "world: traffic from player %d  |  copies: %d cars, %d peds  |  sending %d", g_leaderId, proxyCars, proxyPeds, g_sentLastCycle);
			else std::snprintf(line, sizeof(line), "world: our own traffic  |  copies: %d cars, %d peds  |  sending %d", proxyCars, proxyPeds, g_sentLastCycle);
			Text(0.02f, y, 0.25f, line, 255, 220, 120);
			y += 0.025f;
		}
		std::snprintf(line, sizeof(line), "pkts in %u / out %u   delay %.0fms   F9 detail  F10 hide  F11 reload ini", ns.packetsIn, ns.packetsOut, g_cfg.interpDelayMs);
		Text(0.02f, y, 0.22f, line, 180, 180, 180);
	}

	// ---------------------------------------------------------------- main loop
	static bool Restart(bool reloadIni)
	{
		RemoveAllProxies();
		ClearMirrorBlips();
		ClearGate();
		ResetCutscenes(); ResetStory();
		for (auto& r : g_remotes) if (r.active) { DespawnRemote(r); r = Remote{}; }
		g_suppressed = false; g_leaderId = -1;
		if (reloadIni) LoadConfig();
		if (!NetStart(g_cfg.net)) { Log("network start failed: %s", NetGetStats().lastEvent.c_str()); return false; }
		Log("network: %s", NetGetStats().lastEvent.c_str());
		return true;
	}

	static void Tick()
	{
		static bool started = false;
		if (!started) { started = true; Restart(true); }

		if (S::IS_GAME_KEYBOARD_KEY_JUST_PRESSED(KEY_F9)) g_cfg.debug = !g_cfg.debug;
		if (S::IS_GAME_KEYBOARD_KEY_JUST_PRESSED(KEY_F10)) g_cfg.showOverlay = !g_cfg.showOverlay;
		if (S::IS_GAME_KEYBOARD_KEY_JUST_PRESSED(KEY_F11)) { Log("F11: reloading"); bool show = g_cfg.showOverlay; Restart(true); g_cfg.showOverlay = show; }

		if (g_trace > 0) g_trace--;
		double now = NowMs();

		// hitch profiler: time each part of our frame; log the slow frames (ours) and long gaps (the game's)
		static double secMs[16]; static const char* secName[16]; static int nSec = 0; static double secStart = 0;
		static double lastTickStart = 0, lastOurMs = 0, lastHitchLog = 0; static const char* curSec = "";
		nSec = 0; secStart = now; curSec = "NetPoll+CaptureLocal";
		auto mark = [&](const char* name) {
			double t = NowMs();
			if (nSec < 16) { secName[nSec] = curSec; secMs[nSec] = t - secStart; nSec++; }
			secStart = t; curSec = name; WHERE(name);
		};
		// (frame gaps / spikes: perf.inl)
		lastTickStart = now;
		ApplyPadPress(); // test presses (cutscenes.inl): before CaptureLocal, so what we send sees them too
		if (KeepRunningPaused() && S::IS_PAUSE_MENU_ACTIVE()) TimersStored() = 0;
		UpdateGpsPassengerPatch(); // (NoPauseThread) no clock rewind on close
		WHERE("NetPoll");
		NetPoll(now, OnRemoteState, OnRemoteLeave, OnWorldPacket);

		PlayerState st; Ped me = 0;
		WHERE("CaptureLocal");
		if (CaptureLocal(st, me))
		{
			if (now - g_lastSendMs >= 1000.0 / g_cfg.sendRate)
			{
				g_lastSendMs = now;
				NetSendState(st, now);
			}
			g_me = me;
			mark("UpdateRemotes"); UpdateRemotes(now);
			mark("UpdateWorld"); UpdateWorld(now, me, V3(st.pos));
			mark("UpdateCombat"); UpdateCombat(now);
			mark("UpdateVehicles"); UpdateVehicles(now);
			mark("UpdateMissions"); UpdateMissions(now);
			mark("UpdateObjectives"); UpdateObjectives(now);
			mark("UpdateCutscenes"); UpdateCutscenes(now);
			mark("UpdateStory"); UpdateStory(now);
			mark("UpdateJoinPlacement"); UpdateJoinPlacement();
			mark("UpdateAppearance"); UpdateAppearance(now, me);
		mark("UpdateExtras"); UpdateExtras(now, me);
		}
		else if (NetIsMultiplayer()) NetKeepAlive(now); // dead / busted: stay in the session
		mark("UpdatePhone"); UpdatePhone(now);
		mark("UpdateCoopMenu"); UpdateCoopMenu(now);
		mark("DrawOverlay"); DrawOverlay(now);
		mark("PollCommands"); if (g_me) PollCommands(now);
		mark("between frames"); g_mainTid = GetCurrentThreadId(); InterlockedIncrement(&g_frames);
		lastOurMs = NowMs() - now;
		{
			int w = -1; for (int i = 0; i < nSec; i++) if (w < 0 || secMs[i] > secMs[w]) w = i;
			PerfFrame(now, lastOurMs, w >= 0 ? secName[w] : "", w >= 0 ? secMs[w] : 0.0);
		}
		if (lastOurMs > 12.0 && NowMs() - lastHitchLog > 2000.0)
		{
			lastHitchLog = NowMs();
			std::string parts;
			for (int i = 0; i < nSec; i++) if (secMs[i] >= 1.0) { char b[64]; std::snprintf(b, sizeof b, " %s %.1f", secName[i], secMs[i]); parts += b; }
			Log("slow frame: our code took %.1f ms:%s", lastOurMs, parts.c_str());
		}
	}
}

void plugin::gameStartupEvent()
{
	coop::g_dir = coop::ModuleDir();
	{
		// keep the previous run's log (GTAIVCoop.prev.log): a restart must not wipe the session someone asks about
		// log=0 in the ini (launcher: "Write a log file") writes no log at all
		std::string base = coop::g_dir + "\\GTAIVCoop" + coop::InstSuffix();
		if (GetPrivateProfileIntA("coop", "log", 1, (base + ".ini").c_str()) != 0)
		{
			MoveFileExA((base + ".log").c_str(), (base + ".prev.log").c_str(), MOVEFILE_REPLACE_EXISTING);
			coop::g_log = std::fopen((base + ".log").c_str(), "w");
		}
	}
	coop::Log("plugin started, pid %lu", GetCurrentProcessId());
	plugin::processScriptsEvent::Add(coop::Tick);
	CreateThread(nullptr, 0, coop::Watchdog, nullptr, 0, nullptr);
	CreateThread(nullptr, 0, coop::NoPauseThread, nullptr, 0, nullptr);
	CreateThread(nullptr, 0, coop::HitchSampler, nullptr, 0, nullptr);
	AddVectoredExceptionHandler(1, coop::ExceptionLogger);
	plugin::processAutomobileEvent::Add(coop::OnProcessAutomobile);
	plugin::drawingEvent::Add(coop::OnDraw);
}
