// Step 3: shared missions. Included into dllmain.cpp after vehicles.inl.
//
// Only the host's game runs story missions:
//  - a client's game keeps the "on a mission" flag set while connected, so its mission markers / phone
//    calls never start a mission there (the game itself checks that flag before starting one);
//  - while a mission runs on the host, the host also sends its mission cars and characters (normally left
//    out of world sync), so everyone sees and fights the same ones;
//  - the host's state carries SF_ON_MISSION / SF_CUTSCENE so clients can show what's going on.
// Cutscenes for everyone + skip vote are step 5; objective gates are step 4.
namespace coop
{
	static bool g_weLockedMissions = false; // client: we set the mission flag
	static bool g_testNoMissionLock = false; // test command "missionlock 0"
	// main.sco's own "a mission is running" global. The game's mission flag isn't enough: "main" still starts the
	// mission (fade, title, cutscene) when Niko walks into a marker unless this is 1. Found by diffing the globals
	// when the host walked into Roman's marker, then testing each changed one on a client (2026-12-02).
	constexpr int kMainOnMissionGlobal = 10978;
	static int g_onMissionOrig = -1; // client: our own value, given back when we leave
	static bool g_wasHostMission = false;
	static uint8_t g_hostState = 0;          // client: host's SF_ON_MISSION | SF_CUTSCENE

	static bool CutsceneRunning() { return CCutsceneMgr::IsRunning(); }

	// ------------------------------------------------------------ mission map markers (blips)
	// Host: every 0.5 s, the markers that appeared since the mission started (not ours) go to everyone,
	// tied to the shared car/character when they follow one, plus the host's own map waypoint (any time), each with
	// its GPS route when it has one. Clients mirror the list.
	constexpr uint8_t kTraceRouteFlag = 0x10; // sRadarTrace::m_nFlags bit set by SET_ROUTE (found 2026-12-04: 0x40 -> 0x50)
	// A blip handle is (trace.ReferenceIndex << 16) | slot in CRadar::RadarTrace.
	static std::unordered_set<int> g_blipBaseline;
	static double g_lastBlipSend = 0;
	static bool g_blipsSent = false;

	static int BlipHandleAt(int slot)
	{
		sRadarTrace* t = CRadar::RadarTrace[slot];
		return t ? (((int)t->ReferenceIndex << 16) | slot) : 0;
	}
	static int BlipType(int h) { return NativeInvoke::Invoke<int>(NATIVE_GET_BLIP_INFO_ID_TYPE, h); }

	static void SnapshotBlipBaseline()
	{
		g_blipBaseline.clear();
		for (int i = 0; i < 1500; i++) if (int h = BlipHandleAt(i)) g_blipBaseline.insert(h);
	}

	static bool IsPlayerBlip(int h)
	{
		for (auto& r : g_remotes) if (r.active && r.blip == (Blip)h) return true;
		return false;
	}

	static void SendMissionBlips(double now)
	{
		if (now - g_lastBlipSend < 500.0) return;
		g_lastBlipSend = now;
		std::vector<BlipEntry> out;
		if (NetGetStats().connectedPlayers > 0)
		{
			for (int i = 0; i < 1500 && (int)out.size() < kMaxBlipsPerPacket; i++)
			{
				int h = BlipHandleAt(i);
				if (!h || IsPlayerBlip(h)) continue;
				sRadarTrace* t = CRadar::RadarTrace[i];
				bool waypoint = t->m_pProperties && t->m_pProperties->m_nSprite == SPRITE_WAYPOINT;
				if (!waypoint && (!g_hostMission || g_blipBaseline.count(h))) continue;
				BlipEntry e{};
				int type = BlipType(h);
				if (type == 1)
				{
					Vehicle v = NativeInvoke::Invoke<Vehicle>(NATIVE_GET_BLIP_INFO_ID_CAR_INDEX, h);
					if (v && (e.netId = WorldIdOfCar(v))) e.kind = 1;
				}
				else if (type == 2)
				{
					Ped p = NativeInvoke::Invoke<Ped>(NATIVE_GET_BLIP_INFO_ID_PED_INDEX, h);
					auto it = g_ownedPeds.find(p);
					if (it != g_ownedPeds.end()) { e.kind = 2; e.netId = it->second.netId; }
				}
				S::Vector3 v{}; S::GET_BLIP_COORDS((Blip)h, &v);
				e.pos[0] = v.x; e.pos[1] = v.y; e.pos[2] = v.z;
				e.sprite = (uint16_t)(t->m_pProperties ? t->m_pProperties->m_nSprite : 0);
				e.colour = (uint8_t)t->m_nColour;
				e.scale = t->m_fScale;
				e.display = (uint8_t)NativeInvoke::Invoke<int>(NATIVE_GET_BLIP_INFO_ID_DISPLAY, h);
				if (t->m_nFlags & kTraceRouteFlag) e.flags |= BF_ROUTE;
				out.push_back(e);
			}
		}
		if (out.empty() && !g_blipsSent) return;
		g_blipsSent = !out.empty();
		uint8_t buf[kMaxWorldPacket];
		auto* wh = (WorldHeader*)buf;
		wh->h.type = PKT_BLIPS; wh->count = (uint8_t)out.size(); wh->timeMs = (uint32_t)now;
		if (!out.empty()) std::memcpy(buf + sizeof(WorldHeader), out.data(), out.size() * sizeof(BlipEntry));
		NetSendWorld(buf, (int)sizeof(WorldHeader) + (int)(out.size() * sizeof(BlipEntry)));
	}

	struct MirrorBlip { uint64_t key; Blip blip; bool attached; };
	static std::vector<MirrorBlip> g_mirrorBlips;

	static void ClearMirrorBlips()
	{
		for (auto& m : g_mirrorBlips) if (m.blip && S::DOES_BLIP_EXIST(m.blip)) S::REMOVE_BLIP(m.blip);
		g_mirrorBlips.clear();
	}

	static void OnBlips(const uint8_t* data, int len)
	{
		auto* wh = (const WorldHeader*)data;
		if (wh->ownerId != kHostId) return;
		int n = wh->count;
		if ((int)sizeof(WorldHeader) + n * (int)sizeof(BlipEntry) > len) return;
		auto* es = (const BlipEntry*)(data + sizeof(WorldHeader));
		std::vector<MirrorBlip> next;
		for (int i = 0; i < n; i++)
		{
			const BlipEntry& e = es[i];
			uint64_t key = (e.kind ? (uint64_t(e.kind) << 32 | e.netId)
				: (uint64_t(3) << 40 | uint64_t(e.sprite) << 32 | (uint32_t((int)std::floor(e.pos[0])) * 73856093u ^ uint32_t((int)std::floor(e.pos[1])) * 19349663u)))
				| uint64_t(e.flags & BF_ROUTE) << 56; // route switched on/off -> made again
			// keep an existing one (unless it waits to be attached to its car/character)
			bool kept = false;
			for (auto& m : g_mirrorBlips)
			{
				if (m.key != key || !m.blip) continue;
				if (!m.attached && e.kind)
				{
					bool ready = (e.kind == 1 && ResolveWorldCar(e.netId)) || (e.kind == 2 && PedForTarget(e.netId, kNoPlayer));
					if (ready) break; // recreate attached below
				}
				next.push_back(m); m.blip = 0; kept = true; break;
			}
			if (kept) continue;
			MirrorBlip m{ key, 0, false };
			if (e.kind == 1) { if (Vehicle v = ResolveWorldCar(e.netId)) { S::ADD_BLIP_FOR_CAR(v, &m.blip); m.attached = true; } }
			else if (e.kind == 2) { Ped p = PedForTarget(e.netId, kNoPlayer); if (p && S::DOES_CHAR_EXIST(p)) { S::ADD_BLIP_FOR_CHAR(p, &m.blip); m.attached = true; } }
			if (!m.blip) S::ADD_BLIP_FOR_COORD(e.pos[0], e.pos[1], e.pos[2], &m.blip);
			if (!m.blip) continue;
			if (!e.kind && e.sprite) S::CHANGE_BLIP_SPRITE(m.blip, e.sprite);
			S::CHANGE_BLIP_COLOUR(m.blip, e.colour);
			if (e.scale > 0.1f && e.scale < 3.f) S::CHANGE_BLIP_SCALE(m.blip, e.scale);
			if (e.display) S::CHANGE_BLIP_DISPLAY(m.blip, e.display);
			if (e.flags & BF_ROUTE) S::SET_ROUTE(m.blip, true); // the host's GPS line, drawn on our map too
			next.push_back(m);
		}
		for (auto& m : g_mirrorBlips) if (m.blip && S::DOES_BLIP_EXIST(m.blip)) S::REMOVE_BLIP(m.blip); // gone (kept ones were zeroed)
		g_mirrorBlips = std::move(next);
	}

	// ------------------------------------------------------------ client: hide our own game's mission cars/characters
	// Mission trigger scripts place the contact (Roman waiting by his car, ...) on every game before the mission
	// starts. While the host runs the mission everyone sees the host's ones, so a client hides its own (hidden, no
	// collision, frozen - not deleted, their script still owns them) and shows them again once the mission is over.
	static std::unordered_set<int> g_hiddenCars, g_hiddenPeds;
	static double g_lastHideScan = 0;

	static void ShowHiddenMissionEntities()
	{
		for (int h : g_hiddenCars) if (S::DOES_VEHICLE_EXIST(h)) { S::SET_CAR_VISIBLE(h, true); S::SET_CAR_COLLISION(h, true); S::FREEZE_CAR_POSITION(h, false); }
		for (int h : g_hiddenPeds) if (S::DOES_CHAR_EXIST(h)) { S::SET_CHAR_VISIBLE(h, true); S::SET_CHAR_COLLISION(h, true); S::FREEZE_CHAR_POSITION(h, false); }
		if (!g_hiddenCars.empty() || !g_hiddenPeds.empty()) Log("missions: showing our own mission cars/characters again (%d/%d)", (int)g_hiddenCars.size(), (int)g_hiddenPeds.size());
		g_hiddenCars.clear(); g_hiddenPeds.clear();
	}

	static void HideLocalMissionEntities(double now)
	{
		if (now - g_lastHideScan < 1000.0) return;
		g_lastHideScan = now;
		WHERE("HideLocalMissionEntities");
		Vehicle myCar = 0; if (S::IS_CHAR_IN_ANY_CAR(g_me)) S::STORE_CAR_CHAR_IS_IN_NO_SAVE(g_me, &myCar);
		int added = 0;
		for (CVehicle* v : CPools::ms_pVehiclePool)
		{
			if (!v || v->m_nCreatedBy != MISSION_VEHICLE) continue;
			int h = (int)CPools::ms_pVehiclePool->GetIndex(v);
			if (h == myCar || g_ignoreCars.count(h) || g_adoptedCars.count(h) || g_hiddenCars.count(h)) continue;
			bool shared = false; for (auto& r : g_remotes) if (r.active && r.car == h) shared = true;
			if (shared) continue;
			S::SET_CAR_VISIBLE(h, false); S::SET_CAR_COLLISION(h, false); S::FREEZE_CAR_POSITION(h, true);
			g_hiddenCars.insert(h); added++;
			{ float x, y, z; S::GET_CAR_COORDINATES(h, &x, &y, &z); Log("missions:   hid car %d at %.1f %.1f %.1f", h, x, y, z); }
		}
		for (CPed* p : CPools::ms_pPedPool)
		{
			if (!p || p->m_bIsPlayer || p->m_nCreatedBy != kCreatedByMission) continue;
			int h = (int)CPools::ms_pPedPool->GetIndex(p);
			if (h == g_me || g_ignorePeds.count(h) || g_adoptedPeds.count(h) || g_hiddenPeds.count(h)) continue;
			S::SET_CHAR_VISIBLE(h, false); S::SET_CHAR_COLLISION(h, false); S::FREEZE_CHAR_POSITION(h, true);
			g_hiddenPeds.insert(h); added++;
		}
		if (added) Log("missions: hid %d of our own mission cars/characters (the host's are the real ones)", added);
	}

	static void CaptureMissionState(PlayerState& st)
	{
		if (g_cfg.net.mode == NetMode::Host && S::GET_MISSION_FLAG()) st.flags |= SF_ON_MISSION;
		if (CutsceneRunning()) st.flags |= SF_CUTSCENE;
	}

	static void UpdateHostTeleport(double now, bool client); // below
	static void UpdateMissions(double now)
	{
		const NetStats& ns = NetGetStats();
		bool host = g_cfg.net.mode == NetMode::Host;
		// test command "missionlock 0": the client doesn't lock missions (to find out whether the lock breaks ladders)
		bool client = g_cfg.net.mode == NetMode::Client && ns.joined;
		bool lock = client && !g_testNoMissionLock;

		uint32_t* G = CTheScripts::m_aGlobalVariables;
		if (lock && G)
		{
			if (g_onMissionOrig < 0) { g_onMissionOrig = (int)G[kMainOnMissionGlobal]; Log("missions: main's mission markers off here (global %d was %d)", kMainOnMissionGlobal, g_onMissionOrig); }
			G[kMainOnMissionGlobal] = 1;
		}
		else if (g_onMissionOrig >= 0)
		{
			if (G) G[kMainOnMissionGlobal] = (uint32_t)g_onMissionOrig;
			Log("missions: main's mission markers back on (global %d = %d)", kMainOnMissionGlobal, g_onMissionOrig);
			g_onMissionOrig = -1;
		}
		if (lock)
		{
			if (!S::GET_MISSION_FLAG())
			{
				WHERE("SET_MISSION_FLAG");
				S::SET_MISSION_FLAG(true);
				if (!g_weLockedMissions) Log("missions: locked on this game (the host starts missions)");
				g_weLockedMissions = true;
			}
		}
		else if (g_weLockedMissions)
		{
			S::SET_MISSION_FLAG(false);
			g_weLockedMissions = false;
			Log("missions: unlocked");
		}

		g_hostMission = host && S::GET_MISSION_FLAG();
		g_shareStory = host && ns.connectedPlayers > 0; // story contacts waiting before a mission (Roman at the depot, ...) are the host's too
		if (g_hostMission != g_wasHostMission)
		{
			g_wasHostMission = g_hostMission;
			if (g_hostMission) SnapshotBlipBaseline();
			Log(g_hostMission ? "missions: a mission started here - sharing its cars and characters" : "missions: mission over");
		}

		if (host) SendMissionBlips(now);

		g_hostState = 0;
		if (client && g_remotes[kHostId].active && !g_remotes[kHostId].interp.Empty())
			g_hostState = g_remotes[kHostId].interp.Newest().flags & (SF_ON_MISSION | SF_CUTSCENE);
		if ((!client || !g_remotes[kHostId].active) && !g_mirrorBlips.empty()) ClearMirrorBlips(); // host gone (mission over: the host's empty list removes them)
		// the host's script cars/characters are the real ones all the time (mission contacts waiting at their spot, mission
		// entities), so a joined client hides its own copies made by its own scripts - not deleted, its scripts still own them
		if (client && g_remotes[kHostId].active && !CCutsceneMgr::IsRunning()) HideLocalMissionEntities(now); // (a cutscene's own characters must stay)
		else if (!g_hiddenCars.empty() || !g_hiddenPeds.empty()) ShowHiddenMissionEntities();
		UpdateHostTeleport(now, client);
	}

	// ------------------------------------------------------------ host teleports (client side)
	// A mission moves the host somewhere else in one frame (after a cutscene, a skip, "go to the safehouse"...).
	// The client sees the host's copy jump and follows: into a free seat of the host's car, or next to the host.
	// The host pulled out of their car by the mission (not getting out themself) takes the riders out too.
	struct HostTeleport
	{
		bool have = false;
		uint32_t seq = 0, timeMs = 0;
		V3 pos;
		uint8_t flags = 0;
		Vehicle car = 0;          // the host's car while they drive it
		bool pending = false;     // a jump seen, not acted on yet
		double since = 0;
	};
	static HostTeleport g_ht;

	static bool HostTeleportBlocked()
	{
		return (g_hostState & SF_CUTSCENE) || CCutsceneMgr::IsRunning() || S::IS_SCREEN_FADED_OUT() || S::IS_CHAR_DEAD(g_me);
	}

	static void PlaceNextToHost(const PlayerState& h, const char* why)
	{
		float a = h.heading * 3.14159265f / 180.f;
		V3 right(std::cos(a), std::sin(a), 0), fwd(-std::sin(a), std::cos(a), 0);
		V3 p = V3(h.pos) + right * 2.5f - fwd * 1.0f;
		if (h.flags & (SF_DRIVING | SF_PASSENGER)) p = V3(h.pos) + right * 3.5f; // beside the car, not under it
		S::REQUEST_COLLISION_AT_POSN(p.x, p.y, p.z); S::LOAD_SCENE(p.x, p.y, p.z);
		if (S::IS_CHAR_IN_ANY_CAR(g_me)) S::WARP_CHAR_FROM_CAR_TO_COORD(g_me, p.x, p.y, p.z);
		else S::SET_CHAR_COORDINATES(g_me, p.x, p.y, p.z);
		S::SET_CHAR_HEADING(g_me, h.heading);
		Log("mission teleport: %s - placed next to the host at %.1f %.1f %.1f", why, p.x, p.y, p.z);
	}

	// true = done (seated, or no point waiting any more), false = keep waiting for the host's car
	static bool FollowHostTeleport(double now)
	{
		Remote& r = g_remotes[kHostId];
		const PlayerState& h = r.interp.Newest();
		float x, y, z; S::GET_CHAR_COORDINATES(g_me, &x, &y, &z);
		if ((V3(h.pos) - V3(x, y, z)).Len() < 25.f) { Log("mission teleport: already near the host"); return true; }
		if (!(h.flags & SF_DRIVING)) { PlaceNextToHost(h, "host on foot"); return true; }
		Vehicle car = r.car;
		bool carHere = car && S::DOES_VEHICLE_EXIST(car);
		if (carHere) { float cx, cy, cz; S::GET_CAR_COORDINATES(car, &cx, &cy, &cz); carHere = (V3(cx, cy, cz) - V3(h.pos)).Len() < 15.f; }
		if (!carHere) { if (now - g_ht.since < 3000.0) return false; PlaceNextToHost(h, "host's car not here yet"); return true; }
		if (S::IS_CHAR_IN_CAR(g_me, car)) return true;
		unsigned int maxSeats = 0; S::GET_MAXIMUM_NUMBER_OF_PASSENGERS(car, &maxSeats);
		int myId = NetGetStats().myId;
		for (unsigned int i = 0; i < maxSeats; i++)
		{
			unsigned int seat = (unsigned)((myId - 1 + (int)i) % (int)maxSeats); // player 1 front, 2 back left, ...
			if (!S::IS_CAR_PASSENGER_SEAT_FREE(car, seat)) continue;
			S::REQUEST_COLLISION_AT_POSN(h.pos[0], h.pos[1], h.pos[2]); S::LOAD_SCENE(h.pos[0], h.pos[1], h.pos[2]);
			if (S::IS_CHAR_IN_ANY_CAR(g_me)) S::WARP_CHAR_FROM_CAR_TO_COORD(g_me, h.pos[0], h.pos[1], h.pos[2] + 3.f);
			S::WARP_CHAR_INTO_CAR_AS_PASSENGER(g_me, car, seat);
			Log("mission teleport: host is driving - seated in their car (seat %u)", seat);
			return true;
		}
		PlaceNextToHost(h, "no free seat in the host's car");
		return true;
	}

	static void UpdateHostTeleport(double now, bool client)
	{
		Remote& r = g_remotes[kHostId];
		if (!client || !g_cfg.missionTeleport || !g_me || !r.active || r.interp.Empty()) { g_ht = HostTeleport{}; return; }
		const PlayerState& n = r.interp.Newest();
		if (n.flags & SF_DRIVING) { if (r.car) g_ht.car = r.car; }
		if (g_ht.have && n.seq != g_ht.seq)
		{
			bool mission = ((n.flags | g_ht.flags) & SF_ON_MISSION) != 0;
			float d = (V3(n.pos) - g_ht.pos).Len();
			float dt = (std::max)(1.f, float(int32_t(n.timeMs - g_ht.timeMs))) / 1000.f;
			if (mission && n.health > 0 && d > 30.f && d / dt > 150.f && !g_ht.pending)
			{
				g_ht.pending = true; g_ht.since = now;
				Log("mission teleport: host jumped %.0f m in %.2f s", d, dt);
			}
			// pulled out of the car by the mission: was driving (not getting out), now on foot with no exit
			bool wasIn = (g_ht.flags & SF_DRIVING) && !(g_ht.flags & SF_EXITING);
			bool nowOut = !(n.flags & (SF_DRIVING | SF_EXITING | SF_ENTERING | SF_PASSENGER));
			if (mission && wasIn && nowOut && g_ht.car && S::DOES_VEHICLE_EXIST(g_ht.car) && S::IS_CHAR_IN_CAR(g_me, g_ht.car) && !HostTeleportBlocked())
			{
				float cx, cy, cz; S::GET_CAR_COORDINATES(g_ht.car, &cx, &cy, &cz);
				if ((V3(n.pos) - V3(cx, cy, cz)).Len() > 30.f) g_ht.pending = true, g_ht.since = now; // host put far away: follow them
				else { V3 p = V3(cx, cy, cz); S::WARP_CHAR_FROM_CAR_TO_COORD(g_me, p.x + 2.5f, p.y, p.z + 0.5f); Log("mission teleport: host taken out of the car - out too"); }
			}
			if (!(n.flags & SF_DRIVING) && !(n.flags & SF_EXITING)) g_ht.car = 0;
		}
		g_ht.have = true; g_ht.seq = n.seq; g_ht.timeMs = n.timeMs; g_ht.pos = V3(n.pos); g_ht.flags = n.flags;

		if (!g_ht.pending) return;
		if (now - g_ht.since > 60000.0) { g_ht.pending = false; Log("mission teleport: gave up (waited a minute)"); return; }
		if (HostTeleportBlocked()) { g_ht.since = (std::max)(g_ht.since, now - 2000.0); return; } // cutscene / fade: after it (the car wait restarts)
		if (FollowHostTeleport(now)) g_ht.pending = false;
	}

	// one line for the overlay (empty = nothing to say)
	static const char* MissionStatusText()
	{
		if (g_cfg.net.mode == NetMode::Client)
		{
			if (g_hostState & SF_CUTSCENE) return "Host is watching a cutscene";
			if (g_hostState & SF_ON_MISSION) return "Host is on a mission - you're in it";
			return "Missions: the host starts them";
		}
		if (g_hostMission) return "Mission running - shared with everyone";
		return "";
	}
}
