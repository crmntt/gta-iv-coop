// Test commands: write lines into GTAIVCoop_cmd.txt (GTAIVCoop_cmd_2.txt for copy 2) in the game folder.
// The plugin runs them and deletes the file; results go to the normal log, prefixed "cmd:".
//   mark <text>          log a separator (test step names)
//   pos                  our position / car / flags
//   dump                 players, copies, mission state
//   tp x y z             teleport (loads the area; in a car: the car with everyone in it)
//   tpnear <id> [dist]   teleport next to player <id>
//   enter                walk to the nearest car and get in as driver (jacks / smashes like the player would)
//   ride                 same as pressing G (ride along in another player's car)
//   exit                 get out of the car
//   punch                fight the nearest character for 3 s
//   weapon <id>          give and equip a weapon
//   heal                 full health
//   script <name>        start a game script (e.g. a mission script) - host
//   missionflag 0|1      set the game's mission flag
//   blips                list radar blips
//   locates              how often each hooked LOCATE native ran / was let through / was held (step 4)
//   cut                  cutscene state (step 5)
//   playcut <name>       play a cutscene here (e.g. Rom2_a) / stopcut stops it
//   skipvote             same as pressing SPACE during a co-op cutscene (vote to skip)
//   padpress <in> [n]    hold pad input <in> (ePadControls number) for n frames - to find the game's skip input
//   near                 every car and character within 20 m (copy or our own, who made it, who drives)
//   raise                cause an access violation we catch (tests error logging and, with log=0, GTAIVCoop_crash.log)
#include <sstream>
#include <fstream>

namespace coop
{
	static double g_lastCmdPoll = 0;

	// "raise": an access violation we catch ourselves, so the error logging (and with log=0 the crash report) can be tested
	static void RaiseCaughtError()
	{
		__try { *(volatile int*)8 = 1; }
		__except (EXCEPTION_EXECUTE_HANDLER) {}
	}

	// ---- "shot": the game saves its own picture (GTAIVCoop_shot[_2].bmp, half size) from the render hook
	static volatile int g_shotState = 0; // 0 idle, 1 requested, 2.. counting draw calls

	static void SaveBackbuffer()
	{
		IDirect3DDevice9* dev = rage::g_pDirect3DDevice;
		if (!dev) return;
		IDirect3DSurface9* bb = nullptr;
		if (FAILED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) || !bb) { Log("cmd: shot: no back buffer"); return; }
		D3DSURFACE_DESC d; bb->GetDesc(&d);
		IDirect3DSurface9* src = bb; IDirect3DSurface9* rt = nullptr;
		if (d.MultiSampleType != D3DMULTISAMPLE_NONE)
		{
			if (SUCCEEDED(dev->CreateRenderTarget(d.Width, d.Height, d.Format, D3DMULTISAMPLE_NONE, 0, FALSE, &rt, nullptr)))
			{ dev->StretchRect(bb, nullptr, rt, nullptr, D3DTEXF_NONE); src = rt; }
		}
		IDirect3DSurface9* sys = nullptr;
		bool ok = SUCCEEDED(dev->CreateOffscreenPlainSurface(d.Width, d.Height, d.Format, D3DPOOL_SYSTEMMEM, &sys, nullptr)) && sys
			&& SUCCEEDED(dev->GetRenderTargetData(src, sys));
		D3DLOCKED_RECT lr;
		if (ok && SUCCEEDED(sys->LockRect(&lr, nullptr, D3DLOCK_READONLY)))
		{
			int w = d.Width / 2, h = d.Height / 2, stride = (w * 3 + 3) & ~3;
			std::vector<uint8_t> px((size_t)stride * h);
			for (int y = 0; y < h; y++)
			{
				const uint8_t* row = (const uint8_t*)lr.pBits + (size_t)(y * 2) * lr.Pitch;
				uint8_t* out = &px[(size_t)(h - 1 - y) * stride];
				for (int x = 0; x < w; x++) { const uint8_t* p = row + x * 8; out[x * 3] = p[0]; out[x * 3 + 1] = p[1]; out[x * 3 + 2] = p[2]; }
			}
			sys->UnlockRect();
			std::string path = g_dir + "\\GTAIVCoop_shot" + InstSuffix() + ".bmp";
			if (FILE* f = std::fopen(path.c_str(), "wb"))
			{
				uint32_t dataSize = (uint32_t)px.size(), fileSize = 54 + dataSize;
				uint8_t hdr[54] = { 'B','M' };
				std::memcpy(hdr + 2, &fileSize, 4); uint32_t off = 54; std::memcpy(hdr + 10, &off, 4);
				uint32_t ih = 40; std::memcpy(hdr + 14, &ih, 4); std::memcpy(hdr + 18, &w, 4); std::memcpy(hdr + 22, &h, 4);
				uint16_t planes = 1, bpp = 24; std::memcpy(hdr + 26, &planes, 2); std::memcpy(hdr + 28, &bpp, 2);
				std::memcpy(hdr + 34, &dataSize, 4);
				std::fwrite(hdr, 1, 54, f); std::fwrite(px.data(), 1, px.size(), f); std::fclose(f);
				Log("cmd: shot saved (%dx%d, format %d)", w, h, (int)d.Format);
			}
		}
		else Log("cmd: shot failed (format %d, ms %d)", (int)d.Format, (int)d.MultiSampleType);
		if (sys) sys->Release();
		if (rt) rt->Release();
		bb->Release();
	}

	static void OnDraw()
	{
		if (g_shotState == 0) return;
		if (++g_shotState < 4) return; // a couple of draw passes after the request, so the HUD is in
		g_shotState = 0;
		SaveBackbuffer();
	}
	static std::string g_scriptToStart;
	static double g_scriptRequested = 0;

	static Vehicle NearestCar(const V3& at, float maxD)
	{
		Vehicle best = 0; float bestD = maxD;
		for (CVehicle* veh : CPools::ms_pVehiclePool)
		{
			if (!veh) continue;
			Vehicle h = (Vehicle)CPools::ms_pVehiclePool->GetIndex(veh);
			float x, y, z; S::GET_CAR_COORDINATES(h, &x, &y, &z);
			float d = (V3(x, y, z) - at).Len();
			if (d < bestD && !S::IS_CAR_DEAD(h)) { bestD = d; best = h; }
		}
		return best;
	}

	static Ped NearestChar(const V3& at, float maxD)
	{
		Ped best = 0; float bestD = maxD;
		for (CPed* ped : CPools::ms_pPedPool)
		{
			if (!ped || ped->m_bIsPlayer) continue;
			Ped h = (Ped)CPools::ms_pPedPool->GetIndex(ped);
			if (S::IS_CHAR_DEAD(h)) continue;
			float x, y, z; S::GET_CHAR_COORDINATES(h, &x, &y, &z);
			float d = (V3(x, y, z) - at).Len();
			if (d < bestD) { bestD = d; best = h; }
		}
		return best;
	}

	static V3 MyPos() { float x, y, z; S::GET_CHAR_COORDINATES(g_me, &x, &y, &z); return V3(x, y, z); }

	static void CmdDump()
	{
		const NetStats& ns = NetGetStats();
		V3 me = MyPos();
		Log("cmd: me id %d at %.1f %.1f %.1f in car %d | mission flag %d | cutscene %d | host state %d | others %d | faded out %d in %d | control %d",
			ns.myId, me.x, me.y, me.z, (int)S::IS_CHAR_IN_ANY_CAR(g_me), (int)S::GET_MISSION_FLAG(), (int)CutsceneRunning(), g_hostState, ns.connectedPlayers,
			(int)S::IS_SCREEN_FADED_OUT(), (int)S::IS_SCREEN_FADED_IN(), (int)S::IS_PLAYER_CONTROL_ON(S::CONVERT_INT_TO_PLAYERINDEX(S::GET_PLAYER_ID())));
		for (int i = 0; i < 256; i++)
		{
			Remote& r = g_remotes[i];
			if (!r.active) continue;
			float x = 0, y = 0, z = 0; if (r.ped && S::DOES_CHAR_EXIST(r.ped)) S::GET_CHAR_COORDINATES(r.ped, &x, &y, &z);
			V3 n = r.interp.Empty() ? V3(0, 0, 0) : V3(r.interp.Newest().pos);
			Log("cmd:   player %d %s: %s | copy at %.1f %.1f %.1f | real at %.1f %.1f %.1f | flags %02X | car %d shared %d | in car %d",
				i, r.name, r.what, x, y, z, n.x, n.y, n.z, r.interp.Empty() ? 0 : r.interp.Newest().flags, r.car, (int)r.carShared,
				(r.ped && S::DOES_CHAR_EXIST(r.ped)) ? (int)S::IS_CHAR_IN_ANY_CAR(r.ped) : -1);
		}
		int pc = 0, pp = 0, ownMissionCars = 0, ownMissionPeds = 0;
		for (auto& kv : g_proxies) (kv.second.kind == EK_CAR ? pc : pp)++;
		for (CVehicle* v : CPools::ms_pVehiclePool) if (v && v->m_nCreatedBy == MISSION_VEHICLE && !g_ignoreCars.count((int)CPools::ms_pVehiclePool->GetIndex(v))) ownMissionCars++;
		for (CPed* p : CPools::ms_pPedPool) if (p && !p->m_bIsPlayer && p->m_nCreatedBy == kCreatedByMission && !g_ignorePeds.count((int)CPools::ms_pPedPool->GetIndex(p))) ownMissionPeds++;
		Log("cmd:   copies: %d cars %d peds | ours sent: %d cars %d peds | our script-made: %d cars %d peds | sharing mission: %d",
			pc, pp, (int)g_ownedCars.size(), (int)g_ownedPeds.size(), ownMissionCars, ownMissionPeds, (int)g_hostMission);
	}

	// which remote player / copy holds handle h (for "near")
	static std::string WhoHolds(int h)
	{
		char b[96]; std::string out;
		for (int i = 0; i < 256; i++)
		{
			Remote& r = g_remotes[i];
			if (!r.active) continue;
			if (r.ped == h) { std::snprintf(b, sizeof b, " player%d.ped", i); out += b; }
			if (r.car == h) { std::snprintf(b, sizeof b, " player%d.car(shared %d)", i, (int)r.carShared); out += b; }
		}
		for (auto& kv : g_proxies)
		{
			if (kv.second.car == h) { std::snprintf(b, sizeof b, " proxy%08X.car(kind %d)", kv.first, kv.second.kind); out += b; }
			if (kv.second.puppet.ped == h) { std::snprintf(b, sizeof b, " proxy%08X.ped(kind %d)", kv.first, kv.second.kind); out += b; }
			if (kv.second.puppet.car == h) { std::snprintf(b, sizeof b, " proxy%08X.puppetcar", kv.first); out += b; }
		}
		return out.empty() ? " -" : out;
	}

	static void CmdBlips()
	{
		int n = 0;
		for (int i = 0; i < 1500; i++)
		{
			sRadarTrace* t = CRadar::RadarTrace[i];
			if (!t) continue;
			n++;
			int h = BlipHandleAt(i);
			Log("cmd:   blip slot %d handle %d type %d display %d pos %.1f %.1f %.1f colour %u sprite %d scale %.2f baseline %d",
				i, h, BlipType(h), NativeInvoke::Invoke<int>(NATIVE_GET_BLIP_INFO_ID_DISPLAY, h), t->m_vPos.x, t->m_vPos.y, t->m_vPos.z, t->m_nColour,
				t->m_pProperties ? (int)t->m_pProperties->m_nSprite : -1, t->m_fScale, (int)g_blipBaseline.count(h));
			{ char hx[200]; int o = 0; const uint8_t* b = (const uint8_t*)t; for (int k = 0; k < 0x30; k++) o += std::snprintf(hx + o, sizeof hx - o, "%02X%s", b[k], (k % 4 == 3) ? " " : ""); Log("cmd:     raw %s", hx); }
		}
		for (int i = 0; i < 256; i++) if (g_remotes[i].active) Log("cmd:   our blip for player %d = handle %d", i, g_remotes[i].blip);
		Log("cmd: %d blips", n);
	}

	// research: where does an NPC keep the character it fights? Look for a pointer to `want` inside the ped, its
	// intelligence, and one pointer hop further (SEH: some words aren't pointers).
	static bool ReadU32(const void* a, uint32_t& v) { __try { v = *(const uint32_t*)a; return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; } }
	static bool LooksHeap(uint32_t v) { return v >= 0x01000000 && v < 0x7FFF0000 && (v & 3) == 0; }
	static void FindRefs(Ped npc, uint32_t want, const char* what)
	{
		CPed* p = CPools::ms_pPedPool->GetAt(npc);
		if (!p) return;
		int found = 0;
		auto scan = [&](const uint8_t* base, int size, const char* path, int depth, auto& self) -> void
		{
			for (int o = 0; o < size && found < 40; o += 4)
			{
				uint32_t v; if (!ReadU32(base + o, v)) return;
				if (v == want) { Log("cmd:   %s: %s+%X", what, path, o); found++; }
				else if (depth > 0 && LooksHeap(v) && v != (uint32_t)p)
				{
					char sub[96]; std::snprintf(sub, sizeof sub, "%s+%X->", path, o);
					self((const uint8_t*)v, 0x200, sub, depth - 1, self);
				}
			}
		};
		scan((const uint8_t*)p, 0xF00, "ped", 0, scan);
		uint32_t intel = 0; ReadU32((const uint8_t*)p + 0x224, intel);
		if (intel) scan((const uint8_t*)intel, 0x1000, "intel", 1, scan);
		Log("cmd: %s: %d refs (intel %08X)", what, found, intel);
	}

	static void RunCommand(const std::string& line)
	{
		std::istringstream in(line);
		std::string c; in >> c;
		if (c.empty() || c[0] == '#') return;
		Log("cmd> %s", line.c_str());
		Player player = S::CONVERT_INT_TO_PLAYERINDEX(S::GET_PLAYER_ID());

		if (c == "mark") Log("cmd: ===== %s =====", line.size() > 5 ? line.c_str() + 5 : "");
		else if (c == "pos" || c == "dump") CmdDump();
		else if (c == "blips") CmdBlips();
		else if (c == "locates") CmdLocates();
		else if (c == "timewatch") CmdTimeWatch();
		else if (c == "pausekey") { g_pauseKeyUntil = NowMs() + 120.0; Log("cmd: pause key (menu active %d, user pause %d, code pause %d)", (int)S::IS_PAUSE_MENU_ACTIVE(), (int)CTimer::m_UserPause, (int)CTimer::m_CodePause); }
		else if (c == "pausestate") Log("cmd: menu active %d, user pause %d, code pause %d, game time %u ms", (int)S::IS_PAUSE_MENU_ACTIVE(), (int)CTimer::m_UserPause, (int)CTimer::m_CodePause, CTimer::m_snTimeInMilliseconds);
		else if (c == "showmarker") { float dx = 0, dy = 0; std::string w; in >> w; if (w == "off") g_testMarkerOn = false; else { dx = (float)std::atof(w.c_str()); in >> dy; V3 m = MyPos(); g_testMarker = V3(m.x + dx, m.y + dy, m.z); g_testMarkerOn = true; } Log("cmd: test marker %d at %.1f %.1f %.1f", (int)g_testMarkerOn, g_testMarker.x, g_testMarker.y, g_testMarker.z); }
		else if (c == "routetest") { int on = 1; in >> on; float x, y, z; S::GET_CHAR_COORDINATES(g_me, &x, &y, &z); static Blip b = 0; if (b && S::DOES_BLIP_EXIST(b)) S::REMOVE_BLIP(b); b = 0; S::ADD_BLIP_FOR_COORD(x + 300.f, y + 200.f, z, &b); if (on) S::SET_ROUTE(b, true); Log("cmd: routetest blip %d route %d", b, on); CmdBlips(); }
		else if (c == "cut") CmdCut();
		else if (c == "tracecount") { std::string f; in >> f; CmdTraceCount(f); }
		else if (c == "hwbp") CmdHwBp(in);
		else if (c == "story") CmdStory();
		else if (c == "gset") { int i = 0, v = 0; in >> i >> v; if (i >= 0 && i < GlobalCount()) { Log("cmd: global [%d] %d -> %d", i, (int)CTheScripts::m_aGlobalVariables[i], v); CTheScripts::m_aGlobalVariables[i] = (uint32_t)v; } }
		else if (c == "gget") { int i = 0; in >> i; if (i >= 0 && i < GlobalCount()) Log("cmd: global [%d] = %d", i, (int)CTheScripts::m_aGlobalVariables[i]); }
		else if (c == "gsnap") CmdGlobSnap();
		else if (c == "dial") { std::string n; in >> n; Dialed(n); }   // as if typed on the phone + Enter
		else if (c == "phone") CmdPhone();
		else if (c == "phonekey") CmdPhoneKey(in);
		else if (c == "phonescale") CmdPhoneScale(in);
		else if (c == "phonetype") CmdPhoneType(in);
		else if (c == "time") { int h = 12, m = 0; in >> h >> m; S::SET_TIME_OF_DAY(h, m); Log("cmd: time set to %02d:%02d", h, m); }
		else if (c == "raise") { Log("cmd: raising a caught access violation (tests the error logging / crash report)"); RaiseCaughtError(); Log("cmd: back from the error, game goes on"); }
		else if (c == "pools") // how full the vehicle and ped pools are
		{
			auto* vp = CPools::ms_pVehiclePool; auto* pp = CPools::ms_pPedPool;
			Log("cmd: pools: vehicles %u used of %u, peds %u used of %u", vp->m_nUsed, vp->m_nCount, pp->m_nUsed, pp->m_nCount);
		}
		else if (c == "fillcars") // stress test: create n cars of a loaded model next to us, logging the pool as it fills
		{
			int n = 0; in >> n;
			uint32_t model = S::GET_HASH_KEY("admiral"); // or the model of the car we sit in
			if (S::IS_CHAR_IN_ANY_CAR(g_me)) { Vehicle v = 0; S::STORE_CAR_CHAR_IS_IN_NO_SAVE(g_me, &v); S::GET_CAR_MODEL(v, &model); }
			if (!S::HAS_MODEL_LOADED(model)) { CStreaming::ScriptRequestModel((int32_t)model); Log("cmd: fillcars: model %08X not loaded yet, try again", model); }
			else
			{
				float x, y, z; S::GET_CHAR_COORDINATES(g_me, &x, &y, &z);
				for (int i = 0; i < n; i++)
				{
					Log("cmd: fillcars %d: vehicles %u of %u", i, CPools::ms_pVehiclePool->m_nUsed, CPools::ms_pVehiclePool->m_nCount);
					if (!PoolHasRoom(true, 1)) { Log("cmd: fillcars: stopping 2 short of a full pool (a full one crashes the game)"); break; }
					Vehicle v = 0; S::CREATE_CAR(model, x + 6.f * (i % 10) - 30.f, y + 8.f + 6.f * (i / 10), z + 2.f, &v, true);
					if (!v) { Log("cmd: fillcars: CREATE_CAR gave no car at %d", i); break; }
				}
				Log("cmd: fillcars done: vehicles %u of %u", CPools::ms_pVehiclePool->m_nUsed, CPools::ms_pVehiclePool->m_nCount);
			}
		}
		else if (c == "trycar") // test: can CREATE_CAR build this model? (call twice: first loads it)
		{
			std::string name; in >> name;
			uint32_t model = S::GET_HASH_KEY(name.c_str());
			if (!S::HAS_MODEL_LOADED(model)) { CStreaming::ScriptRequestModel((int32_t)model); Log("cmd: trycar %s: loading", name.c_str()); }
			else
			{
				float x, y, z; S::GET_CHAR_COORDINATES(g_me, &x, &y, &z);
				std::string sx, sy, sz; // optional position (relative to us is "8 8 1"): "nan" or huge numbers test bad input
				if (in >> sx >> sy >> sz) { x = std::stof(sx) - 8.f; y = std::stof(sy) - 8.f; z = std::stof(sz) - 1.f; }
				Log("cmd: trycar %s (%08X) at %.1f %.1f %.1f: creating, vehicle %d train %d plane %d heli %d boat %d bike %d", name.c_str(), model, x + 8.f, y + 8.f, z + 1.f,
					(int)S::IS_THIS_MODEL_A_VEHICLE(model), (int)S::IS_THIS_MODEL_A_TRAIN(model), (int)S::IS_THIS_MODEL_A_PLANE(model),
					(int)S::IS_THIS_MODEL_A_HELI(model), (int)S::IS_THIS_MODEL_A_BOAT(model), (int)S::IS_THIS_MODEL_A_BIKE(model));
				Vehicle v = 0; S::CREATE_CAR(model, x + 8.f, y + 8.f, z + 1.f, &v, true);
				Log("cmd: trycar %s: ok, car %d", name.c_str(), (int)v);
				if (v) S::DELETE_CAR(&v);
				S::MARK_MODEL_AS_NO_LONGER_NEEDED(model);
			}
		}
		else if (c == "weather") { int w = 0; in >> w; S::FORCE_WEATHER_NOW(w); Log("cmd: weather forced to %d", w); }
		else if (c == "gxt")
		{
			std::string k;
			while (in >> k)
			{
				const wchar_t* t = TheText.Get(k.c_str());
				char b[300]{};
				if (t) WideCharToMultiByte(CP_UTF8, 0, t, -1, b, sizeof b - 1, nullptr, nullptr);
				Log("cmd: gxt %s = \"%s\"", k.c_str(), b);
			}
		}
		else if (c == "gdiff") CmdGlobDiff();
		else if (c == "camlog") { g_camLog = !g_camLog; Log("cmd: camlog %d", (int)g_camLog); }
		else if (c == "trace") { std::string f; in >> f; if (f == "off") f.clear(); for (auto& ch : f) ch = (char)tolower(ch); g_traceFilter = f; Log("cmd: trace filter now '%s' (tracer %s)", f.c_str(), g_traceInstalled ? "installed" : "not installed - set trace_natives in the ini"); }
		else if (c == "skipvote") g_forceVote = true;
		else if (c == "playcut") { std::string n; in >> n; S::START_CUTSCENE_NOW(n.c_str()); Log("cmd: started cutscene %s", n.c_str()); }
		else if (c == "stopcut") { if (CCutsceneMgr::IsRunning()) { S::STOP_CUTSCENE(); S::CLEAR_CUTSCENE(); } else Log("cmd: no cutscene running (STOP/CLEAR with none hangs the game)"); }
		else if (c == "padpress") { int in_ = -1, frames = 6; in >> in_ >> frames; g_padPressInput = in_; g_padPressTo = -1; g_padPressFrames = frames; Log("cmd: pressing input %d for %d frames", in_, frames); }
		else if (c == "padrange") { int a = -1, b = -1, frames = 6; in >> a >> b >> frames; g_padPressInput = a; g_padPressTo = b; g_padPressFrames = frames; Log("cmd: pressing inputs %d..%d for %d frames", a, b, frames); }
		else if (c == "cars")
		{
			for (auto& kv : g_proxies)
			{
				Proxy& p = kv.second;
				if (p.kind != EK_CAR) continue;
				float x = 0, y = 0, z = 0; bool ex = p.car && S::DOES_VEHICLE_EXIST(p.car);
				if (ex) S::GET_CAR_COORDINATES(p.car, &x, &y, &z);
				Log("cmd:   copy %08X model %08X handle %d exists %d at %.1f %.1f %.1f | owner says %.1f %.1f %.1f | err %.1f | lock %u | flags %02X | remote-driven %d",
					kv.first, p.model, p.car, (int)ex, x, y, z, p.last.pos[0], p.last.pos[1], p.last.pos[2], p.drive.err, p.last.lock, p.last.flags, (int)g_remoteDriven.count(p.car));
			}
			for (auto& kv : g_ownedCars)
			{
				float x = 0, y = 0, z = 0; Vehicle v = kv.first; if (S::DOES_VEHICLE_EXIST(v)) S::GET_CAR_COORDINATES(v, &x, &y, &z);
				CVehicle* veh = CPools::ms_pVehiclePool->GetAt(v);
				Log("cmd:   ours %08X handle %d at %.1f %.1f %.1f createdBy %d", kv.second.netId, kv.first, x, y, z, veh ? (int)veh->m_nCreatedBy : -1);
			}
		}
		else if (c == "near")
		{
			V3 me = MyPos();
			for (CVehicle* v : CPools::ms_pVehiclePool)
			{
				if (!v) continue;
				int h = (int)CPools::ms_pVehiclePool->GetIndex(v);
				float x, y, z; S::GET_CAR_COORDINATES(h, &x, &y, &z);
				if ((V3(x, y, z) - me).Len() > 20.f) continue;
				Ped drv = 0; S::GET_DRIVER_OF_CAR(h, &drv);
				bool copy = false; for (auto& kv : g_proxies) if (kv.second.kind == EK_CAR && kv.second.car == h) copy = true;
				Log("cmd:   car %d at %.1f %.1f %.1f createdBy %d | %s | driver %d | hidden %d ignored %d adopted %d | held by%s", h, x, y, z, (int)v->m_nCreatedBy, copy ? "COPY" : (g_ownedCars.count(h) ? "ours (sent)" : "ours (not sent)"), drv, (int)g_hiddenCars.count(h), (int)g_ignoreCars.count(h), (int)g_adoptedCars.count(h), WhoHolds(h).c_str());
			}
			for (CPed* p : CPools::ms_pPedPool)
			{
				if (!p) continue;
				int h = (int)CPools::ms_pPedPool->GetIndex(p);
				float x, y, z; S::GET_CHAR_COORDINATES(h, &x, &y, &z);
				if ((V3(x, y, z) - me).Len() > 20.f) continue;
				bool copy = false; for (auto& kv : g_proxies) if (kv.second.kind != EK_CAR && kv.second.puppet.ped == h) copy = true;
				bool puppet = false; for (auto& r : g_remotes) if (r.active && r.ped == h) puppet = true;
				Log("cmd:   char %d at %.1f %.1f %.1f createdBy %d player %d | %s | in car %d | hidden %d ignored %d | held by%s", h, x, y, z, (int)p->m_nCreatedBy, (int)p->m_bIsPlayer,
					puppet ? "PLAYER COPY" : copy ? "COPY" : (g_ownedPeds.count(h) ? "ours (sent)" : "ours (not sent)"), (int)S::IS_CHAR_IN_ANY_CAR(h), (int)g_hiddenPeds.count(h), (int)g_ignorePeds.count(h), WhoHolds(h).c_str());
			}
		}		else if (c == "tp")
		{
			float x, y, z; in >> x >> y >> z;
			S::REQUEST_COLLISION_AT_POSN(x, y, z); S::LOAD_SCENE(x, y, z);
			if (S::IS_CHAR_IN_ANY_CAR(g_me)) { Vehicle v = 0; S::STORE_CAR_CHAR_IS_IN_NO_SAVE(g_me, &v); S::SET_CAR_COORDINATES(v, x, y, z); } // car, passengers and all
			else S::SET_CHAR_COORDINATES(g_me, x, y, z);
		}
		else if (c == "bumpdebug") { int f = 1; in >> f; g_debugBumps = f != 0; }
		else if (c == "carspeed") // test: "carspeed 15 [heading]" our car goes forward at 15 m/s (ram tests)
		{
			if (!S::IS_CHAR_IN_ANY_CAR(g_me)) { Log("cmd: not in a car"); return; }
			float v = 10.f, h = -1.f; in >> v >> h;
			Vehicle car = 0; S::STORE_CAR_CHAR_IS_IN_NO_SAVE(g_me, &car);
			if (h >= 0.f) S::SET_CAR_HEADING(car, h);
			S::SET_CAR_FORWARD_SPEED(car, v);
		}
		else if (c == "warpout") // test: out of the car in one frame, like a mission does it
		{
			if (!S::IS_CHAR_IN_ANY_CAR(g_me)) { Log("cmd: not in a car"); return; }
			V3 p = MyPos(); S::WARP_CHAR_FROM_CAR_TO_COORD(g_me, p.x, p.y + 4.f, p.z);
		}
		else if (c == "tpnear")
		{
			int id = 0; float dist = 3.f; in >> id >> dist;
			Remote& r = g_remotes[id & 255];
			if (!r.active || r.interp.Empty()) { Log("cmd: no player %d", id); return; }
			V3 p(r.interp.Newest().pos);
			S::REQUEST_COLLISION_AT_POSN(p.x, p.y, p.z); S::LOAD_SCENE(p.x, p.y, p.z);
			if (S::IS_CHAR_IN_ANY_CAR(g_me)) S::WARP_CHAR_FROM_CAR_TO_COORD(g_me, p.x + dist, p.y, p.z);
			else S::SET_CHAR_COORDINATES(g_me, p.x + dist, p.y, p.z);
		}
		else if (c == "drivecar") // test: a fresh car beside us, warped into the driver seat
		{
			uint32_t m = S::GET_HASH_KEY("admiral");
			if (!RequestModel(m)) { Log("cmd: car model loading, try again"); return; }
			V3 p = MyPos(); Vehicle v = 0;
			S::CREATE_CAR(m, p.x + 3.f, p.y, p.z, &v, true);
			if (v) S::WARP_CHAR_INTO_CAR(g_me, v);
			Log("cmd: drivecar -> %d", (int)v);
		}
		else if (c == "enter")
		{
			Vehicle v = NearestCar(MyPos(), 25.f);
			if (!v) { Log("cmd: no car near"); return; }
			S::TASK_ENTER_CAR_AS_DRIVER(g_me, v, 15000);
			unsigned int lk = 0; S::GET_CAR_DOOR_LOCK_STATUS(v, &lk);
			Log("cmd: entering car %d (lock %u, copy of world car: %d)", v, lk, (int)(WorldIdOfCar(v) >> 24 != NetGetStats().myId && WorldIdOfCar(v) != 0));
		}
		else if (c == "freezecopy") { int id = 0, on = 1; in >> id >> on; Remote& r = g_remotes[id & 255]; if (r.ped) S::FREEZE_CHAR_POSITION(r.ped, on != 0); Log("cmd: copy %d frozen %d", id, on); }
		else if (c == "runto") { float dx = 0, dy = 0; in >> dx >> dy; V3 m = MyPos(); S::TASK_GO_STRAIGHT_TO_COORD(g_me, m.x + dx, m.y + dy, m.z, 3, 20000); Log("cmd: running %.0f %.0f", dx, dy); }
		else if (c == "modelcheck") { std::string n; while (in >> n) { uint32_t h = S::GET_HASH_KEY(n.c_str()); Log("cmd: %s (%08X) copyable %d", n.c_str(), h, (int)CanCopyCarModel(h)); } }
		else if (c == "hurtnear")
		{
			int amount = 50; in >> amount;
			Ped t = 0; float best = 30.f; V3 m = MyPos();
			for (auto& kv : g_ownedPeds)
			{
				if (!S::DOES_CHAR_EXIST(kv.first) || S::IS_CHAR_DEAD(kv.first)) continue;
				float x, y, z; S::GET_CHAR_COORDINATES(kv.first, &x, &y, &z);
				float d = (V3(x, y, z) - m).Len(); if (d < best) { best = d; t = kv.first; }
			}
			if (!t) { Log("cmd: nobody near"); return; }
			S::DAMAGE_CHAR(t, amount, false);
			unsigned int hp = 0; S::GET_CHAR_HEALTH(t, &hp);
			auto it = g_ownedPeds.find(t);
			Log("cmd: hurt ped %d (net %08X) by %d -> health %u", t, it != g_ownedPeds.end() ? it->second.netId : 0, amount, hp);
		}
		else if (c == "copyhp")
		{
			V3 m = MyPos();
			for (auto& kv : g_proxies)
			{
				Proxy& p = kv.second;
				if (p.kind != EK_PED || !p.puppet.ped || !S::DOES_CHAR_EXIST(p.puppet.ped)) continue;
				float x, y, z; S::GET_CHAR_COORDINATES(p.puppet.ped, &x, &y, &z);
				if ((V3(x, y, z) - m).Len() > 25.f) continue;
				unsigned int hp = 0; S::GET_CHAR_HEALTH(p.puppet.ped, &hp);
				Log("cmd:   copy %08X health %u (real %u, kept at %u, max %u)%s", kv.first, hp, p.last.health, p.puppet.baseHealth, p.puppet.healthPeak, S::IS_CHAR_DEAD(p.puppet.ped) ? " DEAD" : "");
			}
		}
		else if (c == "ride") TryRideAlong(NowMs());
		else if (c == "exit")
		{
			if (!S::IS_CHAR_IN_ANY_CAR(g_me)) { Log("cmd: not in a car"); return; }
			Vehicle v = 0; S::STORE_CAR_CHAR_IS_IN_NO_SAVE(g_me, &v);
			S::TASK_LEAVE_CAR(g_me, v);
		}
		else if (c == "punch")
		{
			Ped t = NearestChar(MyPos(), 10.f);
			if (!t) { Log("cmd: nobody near"); return; }
			S::TASK_COMBAT_TIMED(g_me, t, 3000);
			Log("cmd: fighting ped %d", t);
		}
		else if (c == "weapon")
		{
			unsigned int w = 0; in >> w;
			S::GIVE_WEAPON_TO_CHAR(g_me, w, 500, false); S::SET_CURRENT_CHAR_WEAPON(g_me, w, true);
		}
		else if (c == "shot") g_shotState = 1;
		else if (c == "fadein") S::DO_SCREEN_FADE_IN(500);
		else if (c == "heal") S::SET_CHAR_HEALTH(g_me, 200);
		else if (c == "fakeclimb") { int f = 1; in >> f; g_fakeClimb = f != 0; Log("cmd: fake climbing %d", (int)g_fakeClimb); }
		else if (c == "missionlock") { int f = 1; in >> f; g_testNoMissionLock = f == 0; Log("cmd: client mission lock %s", f ? "on (normal)" : "OFF (test)"); }
		else if (c == "climb") { Log("cmd: climbing ped %d player %d | mission flag %d | global %d = %d", (int)S::IS_PED_CLIMBING(g_me), (int)S::IS_PLAYER_CLIMBING(S::CONVERT_INT_TO_PLAYERINDEX(S::GET_PLAYER_ID())), (int)S::GET_MISSION_FLAG(), kMainOnMissionGlobal, (int)CTheScripts::m_aGlobalVariables[kMainOnMissionGlobal]); }
		else if (c == "missionflag") { int f = 0; in >> f; S::SET_MISSION_FLAG(f != 0); }
		else if (c == "script")
		{
			in >> g_scriptToStart;
			S::REQUEST_SCRIPT(g_scriptToStart.c_str());
			g_scriptRequested = NowMs();
		}
		else if (c == "control") { int f = 1; in >> f; S::SET_PLAYER_CONTROL(player, f != 0); }
		// ---- extras / car look tests
		else if (c == "door" || c == "doors")
		{
			Vehicle v = 0;
			if (S::IS_CHAR_IN_ANY_CAR(g_me)) S::STORE_CAR_CHAR_IS_IN_NO_SAVE(g_me, &v); else v = NearestCar(MyPos(), 15.f);
			if (!v) { Log("cmd: no car"); return; }
			if (c == "door") { int d = 0, mode = 0; float r = 1.f; in >> d >> mode >> r;
				if (mode == 1) S::OPEN_CAR_DOOR(v, (unsigned)d); else if (mode == 2) S::SHUT_CAR_DOOR(v, (unsigned)d); else S::CONTROL_CAR_DOOR(v, (unsigned)d, (unsigned)(mode - 2 > 0 ? mode - 3 : 0), r);
				Log("cmd: door %d mode %d ratio %.2f", d, mode, r); }
			uint8_t dr[6]; ReadCarDoors(v, dr);
				if (CVehicle* cv = CPools::ms_pVehiclePool->GetAt(v)) if (cv->m_pDoors) for (uint32_t i = 0; i < cv->m_nDoorCount && i < 8; i++)
				{
					CVehicleDoor& dd = cv->m_pDoors[i];
					Log("cmd: door[%u] bone %u grp %u f8 %.2f f10 %u f11 %u f12 %u f13 %u f14 %.2f f18 %.2f f1c %.2f f24 %.2f f28 %.2f", i, dd.m_nBoneID, dd.m_nGroupID, dd._f8, dd._f10, dd._f11, dd._f12, dd._f13, dd._f14, dd._f18, dd._f1c, dd._f24, dd._f28);
				}
				{ float raw[6]; for (int i = 0; i < 6; i++) { raw[i] = 0; S::GET_DOOR_ANGLE_RATIO(v, (unsigned)i, &raw[i]); }
				  Log("cmd: raw door ratios %.2f %.2f %.2f %.2f %.2f %.2f | fully open %d%d%d%d%d%d", raw[0], raw[1], raw[2], raw[3], raw[4], raw[5],
					(int)S::IS_CAR_DOOR_FULLY_OPEN(v, 0), (int)S::IS_CAR_DOOR_FULLY_OPEN(v, 1), (int)S::IS_CAR_DOOR_FULLY_OPEN(v, 2), (int)S::IS_CAR_DOOR_FULLY_OPEN(v, 3), (int)S::IS_CAR_DOOR_FULLY_OPEN(v, 4), (int)S::IS_CAR_DOOR_FULLY_OPEN(v, 5)); }
			float x, y, z; S::GET_CAR_COORDINATES(v, &x, &y, &z);
			Log("cmd: car %d at %.1f %.1f %.1f doors %d %d %d %d %d %d", (int)v, x, y, z, dr[0], dr[1], dr[2], dr[3], dr[4], dr[5]);
		}
		else if (c == "look" || c == "dent" || c == "lights" || c == "tyre" || c == "carfire")
		{
			Vehicle v = 0;
			if (S::IS_CHAR_IN_ANY_CAR(g_me)) S::STORE_CAR_CHAR_IS_IN_NO_SAVE(g_me, &v);
			else v = NearestCar(MyPos(), 15.f);
			if (!v) { Log("cmd: no car"); return; }
			if (c == "dent") { int i = 0; float force = 400.f; in >> i >> force; V3 pts[kDentPoints]; DentPoints(v, pts); i = i < 0 ? 0 : i % kDentPoints; S::SET_CAR_CAN_BE_VISIBLY_DAMAGED(v, true); S::DAMAGE_CAR(v, pts[i].x, pts[i].y, pts[i].z, force, force, true); Log("cmd: DAMAGE_CAR point %d (%.2f %.2f %.2f) force %.0f", i, pts[i].x, pts[i].y, pts[i].z, force); }
			else if (c == "lights") { int n = 2; in >> n; S::FORCE_CAR_LIGHTS(v, n); Log("cmd: FORCE_CAR_LIGHTS %d", n); }
			else if (c == "tyre") { int t = 0; in >> t; S::BURST_CAR_TYRE(v, (unsigned)t); Log("cmd: burst tyre %d", t); }
			else if (c == "carfire") { uint32_t arg = (uint32_t)v, ret = 0; CallNativeRaw(kNativeStartCarFire, &arg, 1, &ret); Log("cmd: START_CAR_FIRE -> %u", ret); }
			{ CVehicle* cv = CPools::ms_pVehiclePool->GetAt(v); Log("cmd: horn: in car %d, pad %d, pressing %d, counter %d", (int)S::IS_CHAR_IN_ANY_CAR(g_me), (int)Pads[0].m_aValues[INPUT_VEH_HORN].m_nCurrentValue, (int)S::IS_PLAYER_PRESSING_HORN(S::CONVERT_INT_TO_PLAYERINDEX(S::GET_PLAYER_ID())), cv ? (int)cv->m_nHornCounter : -1); }
			CarLook l; ReadCarLook(v, false, l);
			uint8_t d[kDentPoints]; ReadDents(v, d);
			Log("cmd: car %d look: flags %02X (engine %d lights %d high %d hazard %d indicator %d horn %d fire %d) tyres %02X engine %d dents %d %d %d %d %d %d %d %d", (int)v, l.flags,
				!!(l.flags & CL_ENGINE), !!(l.flags & CL_LIGHTS), !!(l.flags & CL_HIGHBEAM), !!(l.flags & CL_HAZARD), !!(l.flags & CL_INDICATOR), !!(l.flags & CL_HORN), !!(l.flags & CL_FIRE),
				l.tyres, l.engine, d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]);
		}
		else if (c == "explinfo")
		{
			InitProjectiles();
			for (int i = 0; i < 25; i++) { const tExplosionInfo& e = CExplosion::ms_ExplosionInfo[i]; Log("cmd: explosion %d: weapon %u radius %.1f damage %.0f fires %u-%u type %u", i, e.m_nWeaponType, e.m_fEndRadius, e.m_fDamageAtCentre, e.m_nNumFiresMin, e.m_nNumFiresMax, e.m_nType); }
		}
		else if (c == "fakeproj") // as if another player threw one: flies 12 m ahead of us for a second, then goes off
		{
			int t = 0; in >> t; t = t < 0 || t >= PT_COUNT ? 0 : t;
			InitProjectiles();
			static uint32_t n = 0; uint32_t id = 0xEE000000u | ++n;
			float h = 0; S::GET_CHAR_HEADING(g_me, &h);
			V3 p = MyPos(), dir(-std::sin(h * 0.0174533f), std::cos(h * 0.0174533f), 0.f);
			g_fakeTest = { id, (uint8_t)t, p + dir * 2.f + V3(0, 0, 1.5f), dir * 12.f, NowMs() };
			Log("cmd: fake %d projectile %08X", t, id);
		}
		else if (c == "enemy") // test: a gunman 10 m ahead who attacks our player
		{
			uint32_t m = S::GET_HASH_KEY("M_Y_THIEF");
			if (!RequestModel(m)) { Log("cmd: enemy model loading, try again"); return; }
			float h = 0; S::GET_CHAR_HEADING(g_me, &h);
			V3 p = MyPos() + V3(-std::sin(h * 0.0174533f), std::cos(h * 0.0174533f), 0.f) * 10.f;
			Ped e = 0; S::CREATE_CHAR(26, m, p.x, p.y, p.z, &e, true);
			if (!e) { Log("cmd: enemy create failed"); return; }
			S::SET_CHAR_MAX_HEALTH(e, 400); S::SET_CHAR_HEALTH(e, 400);
			S::GIVE_WEAPON_TO_CHAR(e, 7, 500, false); S::SET_CURRENT_CHAR_WEAPON(e, 7, true);
			S::TASK_COMBAT(e, g_me);
			Log("cmd: enemy %d at %.1f %.1f %.1f", e, p.x, p.y, p.z);
		}
		else if (c == "shootnear") // test: our player shoots the nearest of our own characters (n shots)
		{
			int n = 1; in >> n;
			Ped t = 0; float best = 40.f; V3 m = MyPos();
			for (auto& kv : g_ownedPeds)
			{
				if (!S::DOES_CHAR_EXIST(kv.first) || S::IS_CHAR_DEAD(kv.first)) continue;
				float x, y, z; S::GET_CHAR_COORDINATES(kv.first, &x, &y, &z);
				float d = (V3(x, y, z) - m).Len(); if (d < best) { best = d; t = kv.first; }
			}
			if (!t) { Log("cmd: nobody to shoot"); return; }
			S::GIVE_WEAPON_TO_CHAR(g_me, 7, 500, false); S::SET_CURRENT_CHAR_WEAPON(g_me, 7, true);
			float x, y, z; S::GET_CHAR_COORDINATES(t, &x, &y, &z);
			for (int i = 0; i < n; i++) S::FIRE_PED_WEAPON(g_me, x, y, z + 0.3f);
			unsigned int hp = 0; S::GET_CHAR_HEALTH(t, &hp);
			Log("cmd: shot ped %d (%.1f m) x%d, health now %u", t, best, n, hp);
		}
		else if (c == "findtarget") // research: nearest fighting NPC of ours -> where it points at our player / the other players' copies
		{
			int want = 0; in >> want;
			Ped t = want; float best = want ? 0.f : 60.f; V3 m = MyPos();
			for (auto& kv : g_ownedPeds)
			{
				if (want) break;
				if (!S::DOES_CHAR_EXIST(kv.first) || S::IS_CHAR_DEAD(kv.first) || !S::IS_PED_IN_COMBAT(kv.first)) continue;
				float x, y, z; S::GET_CHAR_COORDINATES(kv.first, &x, &y, &z);
				float d = (V3(x, y, z) - m).Len(); if (d < best) { best = d; t = kv.first; }
			}
			if (!t) { Log("cmd: no fighting npc near"); return; }
			Log("cmd: findtarget npc %d (%.1f m)", t, best);
			FindRefs(t, (uint32_t)CPools::ms_pPedPool->GetAt(g_me), "our player");
			for (int i = 0; i < 256; i++) if (g_remotes[i].active && g_remotes[i].ped) { char w[32]; std::snprintf(w, sizeof w, "copy of player %d", i); FindRefs(t, (uint32_t)CPools::ms_pPedPool->GetAt(g_remotes[i].ped), w); }
		}
		else if (c == "enemyat") // test: a gunman that attacks player <id>'s copy (or us)
		{
			int id = 0, nearMe = 0; in >> id >> nearMe;
			uint32_t m = S::GET_HASH_KEY("M_Y_THIEF");
			if (!RequestModel(m)) { Log("cmd: enemy model loading, try again"); return; }
			Ped target = (id == NetGetStats().myId) ? g_me : (g_remotes[id & 255].active ? g_remotes[id & 255].ped : 0);
			if (!target) { Log("cmd: no player %d", id); return; }
			float tx, ty, tz; S::GET_CHAR_COORDINATES(nearMe ? g_me : target, &tx, &ty, &tz);
			Ped e = 0; S::CREATE_CHAR(26, m, tx + (nearMe ? 3.f : 8.f), ty + (nearMe ? 2.f : 6.f), tz, &e, true);
			if (!e) return;
			S::GIVE_WEAPON_TO_CHAR(e, 7, 500, false); S::SET_CURRENT_CHAR_WEAPON(e, 7, true);
			S::TASK_COMBAT(e, target);
			Log("cmd: enemy %d attacks player %d", e, id);
		}
		else if (c == "fireat") // our player fires the weapon in hand 15 m ahead (grenade / molotov / rocket test)
		{
			float h = 0; S::GET_CHAR_HEADING(g_me, &h);
			V3 p = MyPos() + V3(-std::sin(h * 0.0174533f), std::cos(h * 0.0174533f), 0.f) * 15.f;
			S::FIRE_PED_WEAPON(g_me, p.x, p.y, p.z);
			Log("cmd: fired at %.1f %.1f %.1f", p.x, p.y, p.z);
		}
		else if (c == "pickuptype") { in >> g_pickupType; Log("cmd: dropped weapons use pickup type %u", g_pickupType); }
		else if (c == "pickuptest") // a shared pickup (AK-47) 3 m ahead, as if one of our characters dropped it
		{
			float h = 0; S::GET_CHAR_HEADING(g_me, &h);
			NetPickup n; n.pos = MyPos() + V3(-std::sin(h * 0.0174533f), std::cos(h * 0.0174533f), 0.f) * 3.f; n.model = 0; S::GET_WEAPONTYPE_MODEL(14, &n.model);
			n.ammo = 60; n.made = NowMs(); n.ours = true;
			bool ok = MakePickup(n);
			uint32_t id = NewEventId(); g_netPickups[id] = n; AnnouncePickup(id, n);
			Log("cmd: pickup type %u -> handle %d exists %d (made %d)", g_pickupType, (int)n.pk, n.pk ? (int)S::DOES_PICKUP_EXIST(n.pk) : 0, (int)ok);
		}
		else if (c == "objs") // moving / moved objects we track
		{
			int moved = 0;
			for (auto& kv : g_objTrack) if (kv.second.movedAt) { moved++; Log("cmd: object %08X origin %.1f %.1f %.1f now %.1f %.1f %.1f", kv.second.model, kv.second.origin.x, kv.second.origin.y, kv.second.origin.z, kv.second.last.x, kv.second.last.y, kv.second.last.z); }
			Log("cmd: %d objects tracked, %d have moved", (int)g_objTrack.size(), moved);
		}
		else Log("cmd: unknown command '%s'", c.c_str());
	}

	static void PollCommands(double now)
	{
		if (!g_scriptToStart.empty())
		{
			if (S::HAS_SCRIPT_LOADED(g_scriptToStart.c_str()))
			{
				int id = NativeInvoke::Invoke<int>(NATIVE_START_NEW_SCRIPT, g_scriptToStart.c_str(), 1024);
				S::MARK_SCRIPT_AS_NO_LONGER_NEEDED(g_scriptToStart.c_str());
				Log("cmd: started script %s (thread %d)", g_scriptToStart.c_str(), id);
				g_scriptToStart.clear();
			}
			else if (now - g_scriptRequested > 10000.0) { Log("cmd: script %s didn't load", g_scriptToStart.c_str()); g_scriptToStart.clear(); }
		}
		if (now - g_lastCmdPoll < 300.0 || !g_me) return;
		g_lastCmdPoll = now;
		std::string path = g_dir + "\\GTAIVCoop_cmd" + InstSuffix() + ".txt";
		std::vector<std::string> lines;
		{
			std::ifstream f(path);
			if (!f) return;
			std::string l;
			while (std::getline(f, l)) { if (!l.empty() && l.back() == '\r') l.pop_back(); lines.push_back(l); }
		}
		std::remove(path.c_str());
		for (auto& l : lines) RunCommand(l);
	}
}
