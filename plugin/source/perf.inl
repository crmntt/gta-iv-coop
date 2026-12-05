// Performance profiler. Included into dllmain.cpp after commands.inl.
//
// Every 10 s one "perf:" line: frame times (fps, p50/p95/p99/max, how many frames over 50 / 100 ms), how long our
// own code took (average, worst, and in which part), what we asked the game to do (characters / cars created and
// deleted, models requested, story calls replayed), network packets, CPU use of this game and of the whole machine,
// how many GTA IV copies are running, and how full the game's ped / car pools are.
// Every frame gap over 100 ms: one "spike:" line with what our code did in the second before it, so a freeze can be
// matched to a cause (our spawns making the game load models, the other copy on the same PC eating the CPU, ...).
#include <tlhelp32.h>
#include <algorithm>

namespace coop
{
	struct PerfFrameRec { double t, ours; int spawns, deletes, models, story; };

	static void PerfFrame(double now, double ourMs, const char* worstSec, double worstSecMs)
	{
		static PerfFrameRec ring[256]; static int ringN = 0;
		static double lastT = 0;
		static std::vector<double> gaps; static double oursSum = 0, oursMax = 0; static const char* oursMaxWhere = "";
		static int frames = 0; static double windowStart = 0;
		static PerfCounters prevCounters{};
		static double lastSpikeLog = 0;

		bool paused = S::IS_PAUSE_MENU_ACTIVE();
		PerfCounters d{};
		d.spawnPed = g_pc.spawnPed - prevCounters.spawnPed; d.spawnCar = g_pc.spawnCar - prevCounters.spawnCar;
		d.deletes = g_pc.deletes - prevCounters.deletes; d.modelReq = g_pc.modelReq - prevCounters.modelReq; d.story = g_pc.story - prevCounters.story;
		prevCounters = g_pc;

		if (!windowStart) windowStart = now;
		if (lastT > 0 && !paused)
		{
			double gap = now - lastT;
			gaps.push_back(gap);
			if (gap > 100.0 && now - lastSpikeLog > 500.0)
			{
				lastSpikeLog = now;
				int sp = 0, de = 0, mo = 0, so = 0; double oursPrev = 0;
				for (int i = 0; i < ringN && i < 256; i++)
				{
					const PerfFrameRec& f = ring[(ringN - 1 - i) & 255];
					if (lastT - f.t > 1000.0) break;
					sp += f.spawns; de += f.deletes; mo += f.models; so += f.story;
				}
				if (ringN) oursPrev = ring[(ringN - 1) & 255].ours;
				Log("spike: %.0f ms frame | our code in the frame before: %.1f ms | in the second before it we created %d, deleted %d, asked for %d models, replayed %d story calls",
					gap, oursPrev, sp, de, mo, so);
			}
		}
		lastT = now;
		ring[ringN & 255] = PerfFrameRec{ now, ourMs, d.spawnPed + d.spawnCar, d.deletes, d.modelReq, d.story };
		ringN++;
		frames++;
		oursSum += ourMs;
		if (ourMs > oursMax) { oursMax = ourMs; oursMaxWhere = worstSecMs >= 0.5 ? worstSec : "spread out"; }

		if (now - windowStart >= 10000.0)
		{
			double secs = (now - windowStart) / 1000.0;
			std::sort(gaps.begin(), gaps.end());
			auto pct = [&](double p) { return gaps.empty() ? 0.0 : gaps[(std::min)(gaps.size() - 1, (size_t)(p * gaps.size()))]; };
			int over50 = 0, over100 = 0;
			for (double g : gaps) { if (g > 50.0) over50++; if (g > 100.0) over100++; }
			static PerfCounters winStart{};
			PerfCounters w{};
			w.spawnPed = g_pc.spawnPed - winStart.spawnPed; w.spawnCar = g_pc.spawnCar - winStart.spawnCar; w.deletes = g_pc.deletes - winStart.deletes;
			w.modelReq = g_pc.modelReq - winStart.modelReq; w.story = g_pc.story - winStart.story;
			winStart = g_pc;

			// CPU: this game, and the whole machine
			static ULONGLONG pPrev = 0, sIdlePrev = 0, sTotPrev = 0; static double cpuWall = 0;
			FILETIME c0, e0, k0, u0, si, sk, su;
			double gameCpu = -1, machineCpu = -1;
			SYSTEM_INFO sysi; GetSystemInfo(&sysi);
			auto ft = [](const FILETIME& f) { return (ULONGLONG(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
			if (GetProcessTimes(GetCurrentProcess(), &c0, &e0, &k0, &u0) && GetSystemTimes(&si, &sk, &su))
			{
				ULONGLONG p = ft(k0) + ft(u0), idle = ft(si), tot = ft(sk) + ft(su); // kernel time includes idle
				if (cpuWall > 0)
				{
					double wallTicks = (now - cpuWall) * 10000.0 * sysi.dwNumberOfProcessors;
					gameCpu = 100.0 * double(p - pPrev) / wallTicks;
					if (tot > sTotPrev) machineCpu = 100.0 * (1.0 - double(idle - sIdlePrev) / double(tot - sTotPrev));
				}
				pPrev = p; sIdlePrev = idle; sTotPrev = tot; cpuWall = now;
			}
			int copies = 0;
			HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
			if (snap != INVALID_HANDLE_VALUE)
			{
				PROCESSENTRY32 pe{}; pe.dwSize = sizeof pe;
				for (BOOL ok = Process32First(snap, &pe); ok; ok = Process32Next(snap, &pe)) if (!_stricmp(pe.szExeFile, "GTAIV.exe")) copies++;
				CloseHandle(snap);
			}
			int peds = 0, cars = 0;
			for (CPed* p : CPools::ms_pPedPool) if (p) peds++;
			for (CVehicle* v : CPools::ms_pVehiclePool) if (v) cars++;
			static int64_t hookPrev = 0; static uint32_t hookCallsPrev = 0; LARGE_INTEGER qf; QueryPerformanceFrequency(&qf);
			double hookMs = double(g_hookTicks - hookPrev) * 1000.0 / double(qf.QuadPart); uint32_t hookCalls = g_hookCalls - hookCallsPrev;
			hookPrev = g_hookTicks; hookCallsPrev = g_hookCalls;
			static unsigned inPrev = 0, outPrev = 0;
			const NetStats& ns = NetGetStats();
			unsigned pin = ns.packetsIn - inPrev, pout = ns.packetsOut - outPrev; inPrev = ns.packetsIn; outPrev = ns.packetsOut;

			Log("perf: %.0f fps | frame ms p50 %.1f p95 %.1f p99 %.1f max %.0f | %d frames over 50 ms, %d over 100 ms | our code avg %.2f max %.1f ms (%s) | hooks %.2f ms/frame (%u calls/s) | "
				"created %d chars + %d cars, deleted %d, models asked %d, story calls %d | net %u in %u out | CPU this game %.0f%%, whole PC %.0f%% (%u cores) | %d GTA IV running | pools %d peds %d cars | copies %d",
				frames / secs, pct(0.5), pct(0.95), pct(0.99), gaps.empty() ? 0.0 : gaps.back(), over50, over100, frames ? oursSum / frames : 0.0, oursMax, oursMaxWhere, frames ? hookMs / frames : 0.0, (unsigned)(hookCalls / secs),
				w.spawnPed, w.spawnCar, w.deletes, w.modelReq, w.story, pin, pout, gameCpu, machineCpu, (unsigned)sysi.dwNumberOfProcessors, copies, peds, cars, (int)g_proxies.size());
			gaps.clear(); oursSum = 0; oursMax = 0; oursMaxWhere = ""; frames = 0; windowStart = now;
		}
	}
}
