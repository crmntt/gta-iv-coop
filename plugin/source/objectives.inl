// Step 4: mission objectives wait for every player. Included into dllmain.cpp after missions.inl.
//
// Mission scripts decide "the player reached the objective" with the LOCATE_* natives (go to the marker,
// get close to Roman, drive the car to the spot...). On the host we replace those natives in the game's
// native table with a wrapper: it runs the real check, and when that says "yes" for our player (or the car
// our player is in) it only lets it through if every other player is within objective_radius of the
// objective too. Otherwise the script sees "not yet" and simply keeps waiting - no script changes needed.
//
// Checks with a big area (objective_max_size) are left alone: missions use those as leashes ("don't leave
// Roman behind"), and saying "no" there would fail the mission instead of holding it.
//
// While an objective is held, the host tells everyone (PKT_GATE): the host sees who it waits for, the
// missing players get a message and a yellow map marker at the objective.
namespace coop
{
	typedef void(__cdecl* NativeFn)(IVNativeCallContext*);

	enum LocShape : uint8_t
	{
		LS_POS2,   // (subject, x, y, xa, ya, flag)
		LS_POS3,   // (subject, x, y, z, xa, ya, za, flag)
		LS_CHAR2,  // (subject, ped, xa, ya, flag)
		LS_CHAR3,  // (subject, ped, xa, ya, za, flag)
		LS_CAR2, LS_CAR3,
		LS_OBJ2, LS_OBJ3,
	};

	struct LocateHook
	{
		uint32_t hash;
		LocShape shape;
		bool subjectIsCar;
		const char* name;
		NativeFn orig;
		uint32_t calls, trues, passes, holds;
	};

	static LocateHook g_locates[] = {
		{ NATIVE_LOCATE_CHAR_ANY_MEANS_2D, LS_POS2, false, "LOCATE_CHAR_ANY_MEANS_2D" },
		{ NATIVE_LOCATE_CHAR_ANY_MEANS_3D, LS_POS3, false, "LOCATE_CHAR_ANY_MEANS_3D" },
		{ NATIVE_LOCATE_CHAR_ON_FOOT_2D, LS_POS2, false, "LOCATE_CHAR_ON_FOOT_2D" },
		{ NATIVE_LOCATE_CHAR_ON_FOOT_3D, LS_POS3, false, "LOCATE_CHAR_ON_FOOT_3D" },
		{ NATIVE_LOCATE_CHAR_IN_CAR_2D, LS_POS2, false, "LOCATE_CHAR_IN_CAR_2D" },
		{ NATIVE_LOCATE_CHAR_IN_CAR_3D, LS_POS3, false, "LOCATE_CHAR_IN_CAR_3D" },
		{ NATIVE_LOCATE_CHAR_ANY_MEANS_CHAR_2D, LS_CHAR2, false, "LOCATE_CHAR_ANY_MEANS_CHAR_2D" },
		{ NATIVE_LOCATE_CHAR_ANY_MEANS_CHAR_3D, LS_CHAR3, false, "LOCATE_CHAR_ANY_MEANS_CHAR_3D" },
		{ NATIVE_LOCATE_CHAR_ON_FOOT_CHAR_2D, LS_CHAR2, false, "LOCATE_CHAR_ON_FOOT_CHAR_2D" },
		{ NATIVE_LOCATE_CHAR_ON_FOOT_CHAR_3D, LS_CHAR3, false, "LOCATE_CHAR_ON_FOOT_CHAR_3D" },
		{ NATIVE_LOCATE_CHAR_IN_CAR_CHAR_2D, LS_CHAR2, false, "LOCATE_CHAR_IN_CAR_CHAR_2D" },
		{ NATIVE_LOCATE_CHAR_IN_CAR_CHAR_3D, LS_CHAR3, false, "LOCATE_CHAR_IN_CAR_CHAR_3D" },
		{ NATIVE_LOCATE_CHAR_ANY_MEANS_CAR_2D, LS_CAR2, false, "LOCATE_CHAR_ANY_MEANS_CAR_2D" },
		{ NATIVE_LOCATE_CHAR_ANY_MEANS_CAR_3D, LS_CAR3, false, "LOCATE_CHAR_ANY_MEANS_CAR_3D" },
		{ NATIVE_LOCATE_CHAR_ON_FOOT_CAR_2D, LS_CAR2, false, "LOCATE_CHAR_ON_FOOT_CAR_2D" },
		{ NATIVE_LOCATE_CHAR_ON_FOOT_CAR_3D, LS_CAR3, false, "LOCATE_CHAR_ON_FOOT_CAR_3D" },
		{ NATIVE_LOCATE_CHAR_IN_CAR_CAR_2D, LS_CAR2, false, "LOCATE_CHAR_IN_CAR_CAR_2D" },
		{ NATIVE_LOCATE_CHAR_IN_CAR_CAR_3D, LS_CAR3, false, "LOCATE_CHAR_IN_CAR_CAR_3D" },
		{ NATIVE_LOCATE_CHAR_ANY_MEANS_OBJECT_2D, LS_OBJ2, false, "LOCATE_CHAR_ANY_MEANS_OBJECT_2D" },
		{ NATIVE_LOCATE_CHAR_ANY_MEANS_OBJECT_3D, LS_OBJ3, false, "LOCATE_CHAR_ANY_MEANS_OBJECT_3D" },
		{ NATIVE_LOCATE_CHAR_ON_FOOT_OBJECT_2D, LS_OBJ2, false, "LOCATE_CHAR_ON_FOOT_OBJECT_2D" },
		{ NATIVE_LOCATE_CHAR_ON_FOOT_OBJECT_3D, LS_OBJ3, false, "LOCATE_CHAR_ON_FOOT_OBJECT_3D" },
		{ NATIVE_LOCATE_CHAR_IN_CAR_OBJECT_2D, LS_OBJ2, false, "LOCATE_CHAR_IN_CAR_OBJECT_2D" },
		{ NATIVE_LOCATE_CHAR_IN_CAR_OBJECT_3D, LS_OBJ3, false, "LOCATE_CHAR_IN_CAR_OBJECT_3D" },
		{ NATIVE_LOCATE_CAR_2D, LS_POS2, true, "LOCATE_CAR_2D" },
		{ NATIVE_LOCATE_CAR_3D, LS_POS3, true, "LOCATE_CAR_3D" },
	};
	constexpr int kLocateCount = (int)(sizeof(g_locates) / sizeof(g_locates[0]));

	// ------------------------------------------------------------ gate state
	struct GateState
	{
		bool active = false;
		double lastHoldMs = 0;   // host: last time a check was held back
		V3 pos; float radius = 0;
		uint8_t missing[31]{}; int missingCount = 0;
	};
	static GateState g_gate;        // host: what we hold; client: what the host told us
	static double g_lastGateSend = 0, g_gateRecvMs = 0;
	static bool g_gateSentActive = false;
	static Blip g_gateBlip = 0;


	static float ArgF(const uint32_t* a, int i) { float f; std::memcpy(&f, &a[i], 4); return f; }

	static bool EntityPos(LocShape shape, uint32_t h, V3& out)
	{
		float x = 0, y = 0, z = 0;
		switch (shape)
		{
		case LS_CHAR2: case LS_CHAR3: if (!S::DOES_CHAR_EXIST((Ped)h)) return false; S::GET_CHAR_COORDINATES((Ped)h, &x, &y, &z); break;
		case LS_CAR2: case LS_CAR3: if (!S::DOES_VEHICLE_EXIST((Vehicle)h)) return false; S::GET_CAR_COORDINATES((Vehicle)h, &x, &y, &z); break;
		case LS_OBJ2: case LS_OBJ3: if (!S::DOES_OBJECT_EXIST((Scripting::Object)h)) return false; S::GET_OBJECT_COORDINATES((Scripting::Object)h, &x, &y, &z); break;
		default: return false;
		}
		out = V3(x, y, z);
		return true;
	}

	static bool GateApplies()
	{
		return g_cfg.gate && g_cfg.net.mode == NetMode::Host && g_hostMission && NetGetStats().connectedPlayers > 0;
	}

	static void HandleLocate(int idx, IVNativeCallContext* c)
	{
		LocateHook& L = g_locates[idx];
		// the script VM writes the result over the first argument, so keep a copy of the arguments
		uint32_t a[8]{};
		if (c->m_pArgs) std::memcpy(a, c->m_pArgs, sizeof(uint32_t) * (std::min)(8u, c->m_nArgCount));
		L.orig(c);
		L.calls++;
		uint32_t* ret = (uint32_t*)c->m_pReturn;
		if (!ret || !(ret[0] & 0xFF)) return;
		L.trues++;
		if (!GateApplies() || !g_me) return;

		// only our own player (or the car we're in) reaching something counts as an objective
		if (L.subjectIsCar)
		{
			Vehicle mine = 0;
			if (!S::IS_CHAR_IN_ANY_CAR(g_me)) return;
			S::STORE_CAR_CHAR_IS_IN_NO_SAVE(g_me, &mine);
			if ((uint32_t)mine != a[0]) return;
		}
		else if (a[0] != (uint32_t)g_me) return;

		V3 center; float size;
		switch (L.shape)
		{
		case LS_POS2: center = V3(ArgF(a, 1), ArgF(a, 2), 0); size = (std::max)(ArgF(a, 3), ArgF(a, 4)); break;
		case LS_POS3: center = V3(ArgF(a, 1), ArgF(a, 2), ArgF(a, 3)); size = (std::max)(ArgF(a, 4), ArgF(a, 5)); break;
		default:
			if (!EntityPos(L.shape, a[1], center)) return;
			size = (std::max)(ArgF(a, 2), ArgF(a, 3));
			break;
		}
		if (!(size > 0.f) || size > g_cfg.gateMaxSize) return; // a leash, not an objective
		bool flat = (L.shape == LS_POS2 || L.shape == LS_CHAR2 || L.shape == LS_CAR2 || L.shape == LS_OBJ2);
		if (flat) { float x, y, z; S::GET_CHAR_COORDINATES(g_me, &x, &y, &z); center.z = z; }

		float radius = (std::max)(g_cfg.gateRadius, size * 2.f);
		uint8_t missing[31]; int n = 0;
		for (int i = 0; i < 256; i++)
		{
			Remote& r = g_remotes[i];
			if (!r.active || r.interp.Empty()) continue;
			V3 p(r.interp.Newest().pos);
			float dx = p.x - center.x, dy = p.y - center.y, dz = p.z - center.z;
			if (dx * dx + dy * dy > radius * radius || std::fabs(dz) > (std::max)(radius, 15.f))
				if (n < 31) missing[n++] = (uint8_t)i;
		}
		if (n == 0) { L.passes++; return; }

		ret[0] = 0; // "not yet" - the script keeps waiting
		L.holds++;
		bool fresh = !g_gate.active;
		g_gate.active = true; g_gate.lastHoldMs = NowMs(); g_gate.pos = center; g_gate.radius = radius;
		std::memcpy(g_gate.missing, missing, n); g_gate.missingCount = n;
		if (fresh) Log("objective: %s at %.1f %.1f %.1f (size %.1f) waits for %d player(s)", L.name, center.x, center.y, center.z, size, n);
	}

	template <int I> static void __cdecl LocateThunk(IVNativeCallContext* c) { HandleLocate(I, c); }

	template <int... Is> struct ThunkTable { static NativeFn Get(int i) { static const NativeFn t[] = { &LocateThunk<Is>... }; return t[i]; } };
	using Thunks = ThunkTable<0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25>;
	static_assert(kLocateCount == 26, "update the thunk list");

	// ------------------------------------------------------------ native table patch (shared: objectives + cutscenes)
	// The game finds a native's handler by hash in its command table ({hash, handler} next to each other).
	// We look the handler up the official way, then find that table slot in memory and point it at our thunk.
	// All requests are patched in one memory pass (about 2 s, once, at game start on the host).
	struct NativeHookReq { uint32_t hash; NativeFn thunk; NativeFn* orig; const char* name; uint32_t fn; };
	static std::vector<NativeHookReq> g_hookReqs;
	static bool g_nativesHooked = false;
	static uint8_t* g_nativeTableHitAddr = nullptr; // a patched slot inside the game's native table

	static void AddNativeHook(uint32_t hash, NativeFn thunk, NativeFn* orig, const char* name) { g_hookReqs.push_back({ hash, thunk, orig, name, 0 }); }

	static int PatchTableSlots(uint8_t* skipLo, uint8_t* skipHi, uint8_t* stackLo, uint8_t* stackHi, uint8_t** firstHit)
	{
		int patched = 0, count = 0;
		uint32_t fmin = 0xFFFFFFFF, fmax = 0;
		std::unordered_multimap<uint32_t, int> byFn; // handler -> requests (some natives share one handler)
		for (int k = 0; k < (int)g_hookReqs.size(); k++)
		{
			auto& r = g_hookReqs[k];
			if (!r.fn) continue;
			count++; byFn.emplace(r.fn, k);
			fmin = (std::min)(fmin, r.fn); fmax = (std::max)(fmax, r.fn);
		}
		MEMORY_BASIC_INFORMATION mbi;
		for (uint8_t* p = (uint8_t*)0x10000; p < (uint8_t*)0x7FFE0000 && VirtualQuery(p, &mbi, sizeof mbi); p = (uint8_t*)mbi.BaseAddress + mbi.RegionSize)
		{
			if (patched == count) break;               // all found (they sit in one table)
			if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS))) continue;
			if (!(mbi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_WRITECOPY))) continue;
			uint8_t* b = (uint8_t*)mbi.BaseAddress; uint8_t* e = b + mbi.RegionSize;
			if (b < skipHi && e > skipLo) continue;    // our own module
			if (b < stackHi && e > stackLo) continue;  // our stack (locals hold the same numbers)
			uint32_t* w = (uint32_t*)b; size_t nw = mbi.RegionSize / 4;
			for (size_t i = 1; i + 1 < nw; i++)
			{
				uint32_t v = w[i];
				if (v < fmin || v > fmax) continue;
				auto range = byFn.equal_range(v);
				for (auto it = range.first; it != range.second; ++it)
				{
					auto& r = g_hookReqs[it->second];
					if (*r.orig) continue;
					if (w[i - 1] != r.hash && w[i + 1] != r.hash) continue;
					DWORD old; VirtualProtect(&w[i], 4, PAGE_EXECUTE_READWRITE, &old);
					w[i] = (uint32_t)r.thunk;
					VirtualProtect(&w[i], 4, old, &old);
					*r.orig = (NativeFn)r.fn;
					if (firstHit && !*firstHit) *firstHit = (uint8_t*)&w[i];
					patched++;
					break;
				}
			}
		}
		return patched;
	}

	static void HookAllNatives()
	{
		if (g_nativesHooked) return;
		g_nativesHooked = true;
		for (auto& r : g_hookReqs) r.fn = CTheScripts::FindNativeAddress(r.hash);
		HMODULE self = nullptr;
		GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)&HookAllNatives, &self);
		IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)((uint8_t*)self + ((IMAGE_DOS_HEADER*)self)->e_lfanew);
		uint8_t* selfLo = (uint8_t*)self; uint8_t* selfHi = selfLo + nt->OptionalHeader.SizeOfImage;
		NT_TIB* tib = (NT_TIB*)NtCurrentTeb();
		double t0 = NowMs();
		uint8_t* first = nullptr;
		int n = PatchTableSlots(selfLo, selfHi, (uint8_t*)tib->StackLimit, (uint8_t*)tib->StackBase, &first);
		int verified = 0;
		for (auto& r : g_hookReqs)
		{
			if (!*r.orig) { if (g_hookReqs.size() < 200 && r.fn) Log("natives:   not hooked: %s (handler %08X)", r.name, r.fn); }
			else if (CTheScripts::FindNativeAddress(r.hash) == (uint32_t)r.thunk) verified++;
		}
		g_nativeTableHitAddr = first;
		Log("natives: hooked %d of %d in %.0f ms (table near %p), lookup verified for %d", n, (int)g_hookReqs.size(), NowMs() - t0, first, verified);
	}

	static void RegisterLocateHooks()
	{
		for (int k = 0; k < kLocateCount; k++) AddNativeHook(g_locates[k].hash, Thunks::Get(k), &g_locates[k].orig, g_locates[k].name);
	}

	// ------------------------------------------------------------ host -> everyone, client side
	static void ClearGate()
	{
		if (g_gateBlip && S::DOES_BLIP_EXIST(g_gateBlip)) S::REMOVE_BLIP(g_gateBlip);
		g_gateBlip = 0;
		g_gate = GateState{};
		g_gateSentActive = false;
	}

	static void SendGate(double now)
	{
		uint8_t buf[sizeof(WorldHeader) + sizeof(GateInfo)]{};
		auto* wh = (WorldHeader*)buf;
		wh->h.type = PKT_GATE; wh->count = g_gate.active ? 1 : 0; wh->timeMs = (uint32_t)now;
		auto* gi = (GateInfo*)(buf + sizeof(WorldHeader));
		gi->pos[0] = g_gate.pos.x; gi->pos[1] = g_gate.pos.y; gi->pos[2] = g_gate.pos.z; gi->radius = g_gate.radius;
		gi->missingCount = (uint8_t)g_gate.missingCount; std::memcpy(gi->missing, g_gate.missing, g_gate.missingCount);
		NetSendWorld(buf, (int)sizeof buf);
	}

	static void OnGate(const uint8_t* data, int len)
	{
		auto* wh = (const WorldHeader*)data;
		if (wh->ownerId != kHostId || len < (int)(sizeof(WorldHeader) + sizeof(GateInfo))) return;
		auto* gi = (const GateInfo*)(data + sizeof(WorldHeader));
		g_gateRecvMs = NowMs();
		g_gate.active = wh->count != 0;
		g_gate.pos = V3(gi->pos[0], gi->pos[1], gi->pos[2]); g_gate.radius = gi->radius;
		g_gate.missingCount = (std::min)((int)gi->missingCount, 31); std::memcpy(g_gate.missing, gi->missing, g_gate.missingCount);
	}

	static bool WeAreMissing()
	{
		uint8_t me = NetGetStats().myId;
		for (int i = 0; i < g_gate.missingCount; i++) if (g_gate.missing[i] == me) return true;
		return false;
	}

	static void UpdateObjectives(double now)
	{
		if (!NetIsMultiplayer()) return;
		if (g_cfg.net.mode == NetMode::Host)
		{
			// a hold counts as "waiting" until the script stops being held for a moment
			if (g_gate.active && now - g_gate.lastHoldMs > 750.0)
			{
				Log("objective: everyone is there (or the mission moved on)");
				g_gate.active = false; g_gate.missingCount = 0;
			}
			if (g_gate.active ? now - g_lastGateSend >= 500.0 : g_gateSentActive)
			{
				g_lastGateSend = now; g_gateSentActive = g_gate.active;
				SendGate(now);
			}
			return;
		}
		// client: the host's word, gone if it stops talking
		if (g_gate.active && now - g_gateRecvMs > 2000.0) g_gate.active = false;
		bool wantBlip = g_gate.active && WeAreMissing();
		if (wantBlip && !g_gateBlip)
		{
			S::ADD_BLIP_FOR_COORD(g_gate.pos.x, g_gate.pos.y, g_gate.pos.z, &g_gateBlip);
			if (g_gateBlip) { S::CHANGE_BLIP_COLOUR(g_gateBlip, 5); S::CHANGE_BLIP_SCALE(g_gateBlip, 1.2f); }
			Log("objective: the host waits for us at %.1f %.1f %.1f", g_gate.pos.x, g_gate.pos.y, g_gate.pos.z);
		}
		else if (!wantBlip && g_gateBlip) { if (S::DOES_BLIP_EXIST(g_gateBlip)) S::REMOVE_BLIP(g_gateBlip); g_gateBlip = 0; }
	}

	static void CmdLocates()
	{
		for (auto& L : g_locates) if (L.calls) Log("cmd:   %s: %u calls, %u true, %u let through, %u held", L.name, L.calls, L.trues, L.passes, L.holds);
		Log("cmd: gate %s, applies %d", g_gate.active ? "active" : "idle", (int)GateApplies());
	}

	static const char* GateStatusText(double now)
	{
		static char line[200];
		if (!g_gate.active) return "";
		if (g_cfg.net.mode == NetMode::Host)
		{
			std::string names;
			for (int i = 0; i < g_gate.missingCount; i++)
			{
				Remote& r = g_remotes[g_gate.missing[i]];
				if (!r.active) continue;
				float d = r.interp.Empty() ? 0.f : (V3(r.interp.Newest().pos) - g_gate.pos).Len();
				char one[64]; std::snprintf(one, sizeof one, "%s%s (%.0f m)", names.empty() ? "" : ", ", r.name, d);
				names += one;
			}
			std::snprintf(line, sizeof line, "Objective: waiting for %s", names.c_str());
			return line;
		}
		if (!WeAreMissing()) return "Objective: waiting for the others";
		float x, y, z; S::GET_CHAR_COORDINATES(g_me, &x, &y, &z);
		std::snprintf(line, sizeof line, "Objective: the host is waiting for you - get to the yellow marker (%.0f m)", (V3(x, y, z) - g_gate.pos).Len());
		return line;
	}
}
