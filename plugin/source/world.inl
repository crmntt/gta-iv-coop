// Step 2a: world sync (ambient traffic + pedestrians). Included into dllmain.cpp after the remote-player code.
//
// Spawn authority: when another player with a LOWER id is within kLeaderEnter metres, this game stops
// spawning its own population (density 0), deletes its ambient cars/peds once, and shows copies streamed
// from the other game instead. Above kLeaderExit metres it spawns its own again (hysteresis).
//
// Every game sends the ambient entities it owns (= its pools, minus copies and players) that are within
// kInterestRadius of any other player, 10x per second, batched into PKT_WORLD packets. Entities that
// disappear or leave interest are announced with PKT_WORLD_REMOVE. Receivers create "proxies": kinematic
// cars on the smoothed path, task-driven peds (same code as remote players). Proxies are locked and
// damage-proof until step 2b (ownership hand-over).
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace coop
{
	constexpr float kInterestRadius = 160.f;
	constexpr float kLeaderEnter = 60.f;  // closer than this: the higher player id spawns nothing (else: SplitPopulation)
	constexpr float kLeaderExit = 80.f;
	constexpr double kWorldSendIntervalMs = 100.0;
	constexpr double kProxyTimeoutMs = 3000.0;
	constexpr int kMaxProxySpawnsPerFrame = 4;
	constexpr uint8_t kCreatedByMission = 2; // eVehicleCreatedBy::MISSION_VEHICLE (peds: same value assumed, logged on first run)

	// ------------------------------------------------------------ owned (sent) entities
	struct Owned
	{
		uint32_t netId = 0;
		void* ptr = nullptr;  // entity pointer, to notice pool slot reuse
		uint32_t model = 0;
		bool seen = false;    // sent this cycle
		bool transferring = false; // being handed to another player (vehicles.inl): don't send
	};

	static std::unordered_set<int> g_adoptedCars, g_adoptedPeds; // handles we took over from another game (created as mission entities, still ours to send)

	static std::unordered_map<int, Owned> g_ownedCars, g_ownedPeds; // by script handle
	static uint32_t g_nextSerial = 1;
	static double g_lastWorldSend = 0;
	static bool g_suppressed = false;
	static int g_leaderId = -1;
	static int g_sentLastCycle = 0;
	static bool g_loggedCreatedBy = false;

	// ------------------------------------------------------------ proxies (copies of other games' entities)
	struct Proxy
	{
		uint32_t netId = 0;
		uint8_t kind = 0;
		uint32_t model = 0;
		EntityState last{};
		double lastRecv = 0;
		Interpolator interp;
		Remote puppet;          // peds: reuses the remote-player walking code (puppet.ped)
		Vehicle car = 0;        // cars
		CarDrive drive;
		unsigned int carBaseHealth = 0;
		bool killed = false;
		bool sirenOn = false;
		int lockApplied = -1;
		double stillSince = 0;  // peds: the real one stands still since (scenario idles)
		bool scenario = false;  // peds: told to use the scenario where it stands
		double spawnAt = 0;     // when our copy was made (fades in instead of popping)
		double deadSince = 0;   // peds: our copy died here although the real one lives (remade after a moment)
		int alpha = 255;
	};

	// a new copy starts invisible and fades in over kProxyFadeMs, so cars and people don't pop into view
	static const double kProxyFadeMs = 450.0;
	static void FadeInProxy(Proxy& p, double now)
	{
		if (p.alpha >= 255) return;
		int a = (int)(255.0 * (now - p.spawnAt) / kProxyFadeMs);
		if (a > 255) a = 255; if (a < 0) a = 0;
		if (a == p.alpha) return;
		p.alpha = a;
		if (p.kind == EK_CAR) { if (p.car) S::SET_VEHICLE_ALPHA(p.car, a); }
		else if (p.puppet.ped) S::SET_PED_ALPHA(p.puppet.ped, a);
	}

	// The real NPC stands still (sitting on a bench, eating at a stand, on the phone...). The game doesn't tell
	// what it's doing, but scenario spots are fixed in the world: the copy uses the nearest one to where the real
	// one stands, which is almost always the same. It is woken up again as soon as the real one moves.
	static bool ApplyProxyIdle(Proxy& p, const Sample& s, double now)
	{
		Ped ped = p.puppet.ped;
		V3 v(p.last.vel);
		bool still = v.Len() < 0.15f && !(p.last.flags & (EF_IN_CAR | EF_RAGDOLL | EF_PHONE)) && p.last.combatPlayer == kNoPlayer && !p.last.combatNetId;
		if (!still) { p.stillSince = 0; if (p.scenario) { p.scenario = false; S::CLEAR_CHAR_TASKS(ped); p.puppet.moveState = -1; } return false; }
		if (!p.stillSince) p.stillSince = now;
		if (!p.scenario && now - p.stillSince > 1500.0)
		{
			float x, y, z; S::GET_CHAR_COORDINATES(ped, &x, &y, &z);
			if ((s.pos - V3(x, y, z)).Len() > 1.5f) return false; // walk there first
			NativeInvoke::Invoke<Scripting::ScriptVoid>(NATIVE_TASK_USE_NEAREST_SCENARIO_TO_POS_WARP, ped, s.pos.x, s.pos.y, s.pos.z, 2.0f);
			p.scenario = true; p.puppet.moveState = -1;
		}
		if (p.scenario)
		{
			float x, y, z; S::GET_CHAR_COORDINATES(ped, &x, &y, &z);
			if ((s.pos - V3(x, y, z)).Len() > 4.f) { p.scenario = false; S::CLEAR_CHAR_TASKS(ped); p.puppet.moveState = -1; return false; }
			p.puppet.what = "idle (scenario)";
			return true;
		}
		return false;
	}

	static std::unordered_map<uint32_t, Proxy> g_proxies;
	static bool g_hostMission = false;      // missions.inl: we're the host and a mission runs here -> its entities are shared
	static bool g_shareStory = false;       // missions.inl: we're the host in a co-op game -> our script-made cars/characters are shared, mission or not
	static Vehicle g_passengerUnlockCar = 0; // vehicles.inl: car we're getting into with G (kept unlocked)

	// combat.inl
	static void OnHit(const HitPacket& hp);
	static void MirrorHealth(Remote& r, unsigned int want); // combat.inl
	static bool ApplyProxyCombat(Proxy& p, const Sample& s, double now);
	static void ProtectRealPed(Ped p);
	static void FillNpcCombat(Ped p, EntityState& e, const V3& pos);
	static void SetupNpcCopy(Remote& r); // combat.inl
	// vehicles.inl
	static void OnTakeMessage(const uint8_t* data, int len);
	static bool IsRetired(uint32_t netId);
	// missions.inl
	static void OnBlips(const uint8_t* data, int len);
	static void OnGate(const uint8_t* data, int len);
	static void OnMarkers(const uint8_t* data, int len);
	static void OnCutPacket(const uint8_t* data, int len);
	static void OnStoryPacket(const uint8_t* data, int len);
	static void OnEventPacket(const uint8_t* data, int len); // extras.inl
	static std::unordered_set<int> g_ignoreCars, g_ignorePeds; // (car and ped handles are separate pools: the same number can be both) // handles that are not ours to send or cull

	static void DespawnProxy(Proxy& p)
	{
		if (p.kind == EK_PED)
		{
			if (p.puppet.ped && S::DOES_CHAR_EXIST(p.puppet.ped))
			{
				if (S::IS_CHAR_IN_ANY_CAR(p.puppet.ped))
				{
					float x, y, z; S::GET_CHAR_COORDINATES(p.puppet.ped, &x, &y, &z);
					S::WARP_CHAR_FROM_CAR_TO_COORD(p.puppet.ped, x, y, z + 1.f);
				}
				g_pc.deletes++, S::DELETE_CHAR(&p.puppet.ped);
			}
			p.puppet.ped = 0;
		}
		else if (p.car && S::DOES_VEHICLE_EXIST(p.car))
		{
			EmptyCarForDelete(p.car); // e.g. we ride in the copy of the host's car and the host died / left
			g_pc.deletes++, S::DELETE_CAR(&p.car);
		}
		p.car = 0;
	}

	static void RemoveProxiesOfOwner(uint8_t ownerId)
	{
		for (auto it = g_proxies.begin(); it != g_proxies.end();)
		{
			if ((it->first >> 24) == ownerId) { DespawnProxy(it->second); it = g_proxies.erase(it); }
			else ++it;
		}
	}

	static void RemoveAllProxies()
	{
		for (auto& kv : g_proxies) DespawnProxy(kv.second);
		g_proxies.clear();
		g_ownedCars.clear(); g_ownedPeds.clear();
	}

	// ------------------------------------------------------------ receiving
	static void OnWorldPacket(const uint8_t* data, int len)
	{
		uint8_t type = ((const PacketHeader*)data)->type;
		if (type == PKT_HIT) { if (len >= (int)sizeof(HitPacket)) OnHit(*(const HitPacket*)data); return; }
		if (type == PKT_TAKE_REQ || type == PKT_TAKE_DENY || type == PKT_TAKE_OK || type == PKT_TAKEN) { OnTakeMessage(data, len); return; }
		if (type == PKT_BLIPS) { OnBlips(data, len); return; }
		if (type == PKT_GATE) { OnGate(data, len); return; }
		if (type == PKT_MARKERS) { OnMarkers(data, len); return; }
		if (type == PKT_CUTSCENE || type == PKT_CUT_CLIENT) { OnCutPacket(data, len); return; }
		if (type == PKT_STORY) { OnStoryPacket(data, len); return; }
		if (type == PKT_EVENT) { OnEventPacket(data, len); return; }
		auto* wh = (const WorldHeader*)data;
		double now = NowMs();
		if (wh->h.type == PKT_WORLD_REMOVE)
		{
			int n = wh->count;
			if ((int)sizeof(WorldHeader) + n * 4 > len) return;
			auto* ids = (const uint32_t*)(data + sizeof(WorldHeader));
			for (int i = 0; i < n; i++)
			{
				auto it = g_proxies.find(ids[i]);
				if (it != g_proxies.end()) { DespawnProxy(it->second); g_proxies.erase(it); }
			}
			return;
		}

		int n = wh->count;
		if ((int)sizeof(WorldHeader) + n * (int)sizeof(EntityState) > len) return;
		auto* es = (const EntityState*)(data + sizeof(WorldHeader));
		for (int i = 0; i < n; i++)
		{
			const EntityState& e = es[i];
			if ((e.netId >> 24) != wh->ownerId) continue; // owners may only speak for their own entities
			if (IsRetired(e.netId)) continue;            // handed over; the new id takes its place
			Proxy& p = g_proxies[e.netId];
			if (p.netId == 0 || p.kind != e.kind || p.model != e.model)
			{
				if (p.netId) DespawnProxy(p);
				p = Proxy{};
				p.netId = e.netId; p.kind = e.kind; p.model = e.model;
			}
			p.last = e;
			p.lastRecv = now;

			// feed the same interpolator the players use
			PlayerState ps{};
			ps.timeMs = wh->timeMs;
			std::memcpy(ps.pos, e.pos, sizeof(ps.pos));
			std::memcpy(ps.vel, e.vel, sizeof(ps.vel));
			ps.heading = e.heading;
			if (e.kind == EK_CAR)
			{
				ps.flags = SF_DRIVING;
				std::memcpy(ps.carQuat, e.quat, sizeof(ps.carQuat));
				std::memcpy(ps.carVel, e.vel, sizeof(ps.carVel));
				ps.carModel = e.model;
			}
			p.interp.Push(ps, now);
		}
	}

	// ------------------------------------------------------------ proxy update
	static bool EnsureProxyCar(Proxy& p, const Sample& s, int& spawnBudget, double now)
	{
		if (p.car && S::DOES_VEHICLE_EXIST(p.car)) return true;
		p.car = 0;
		if (spawnBudget <= 0) return false;
		if (!CanCopyCarModel(p.model)) return false; // trains and non-vehicles crash CREATE_CAR (an older host may still send them)
		if (!RequestModel(p.model)) return false;
		spawnBudget--;
		g_pc.spawnCar++, SafeCreateCar(p.model, s.pos.x, s.pos.y, s.pos.z, &p.car, "traffic copy");
		if (!p.car) return false;
		// CREATE_CAR treats the height as "about here" and drops the car from above the ground: put it exactly where
		// the real one is instead (the sent position is the car's own), so it doesn't fall or drive down into place
		S::SET_CAR_COORDINATES_NO_OFFSET(p.car, s.pos.x, s.pos.y, s.pos.z);
		S::SET_VEHICLE_ALPHA(p.car, 0); p.alpha = 0; p.spawnAt = now;
		S::SET_VEHICLE_QUATERNION(p.car, s.carQuat.x, s.carQuat.y, s.carQuat.z, s.carQuat.w);
		p.drive = CarDrive{};
		S::CHANGE_CAR_COLOUR(p.car, p.last.colour[0], p.last.colour[1]);
		S::SET_CAR_PROOFS(p.car, false, false, false, false, false); // hits are reported to the owner (vehicles.inl)
		S::SET_CAR_HEALTH(p.car, 1000);
		{ unsigned int hp = 0; S::GET_CAR_HEALTH(p.car, &hp); p.carBaseHealth = hp; }
		S::LOCK_CAR_DOORS(p.car, 1);                                 // can be taken: getting in asks the owner for it
		S::SET_CAR_ENGINE_ON(p.car, true, true);
		return true;
	}

	static bool EnsureProxyPed(Proxy& p, const Sample& s, int& spawnBudget, double now)
	{
		Ped& ped = p.puppet.ped;
		if (ped && S::DOES_CHAR_EXIST(ped)) return true;
		ped = 0; p.puppet.moveState = -1;
		if (spawnBudget <= 0) return false;
		if (!PoolHasRoom(false)) return false; // a full ped pool crashes CREATE_CHAR
		if (!CanCopyPedModel(p.model)) return false; // not a character model in this game: CREATE_CHAR would crash
		if (!RequestModel(p.model)) return false;
		spawnBudget--;
		g_pc.spawnPed++, S::CREATE_CHAR(26, p.model, s.pos.x, s.pos.y, s.pos.z, &ped, true);
		if (!ped) return false;
		S::SET_CHAR_COORDINATES_NO_OFFSET(ped, s.pos.x, s.pos.y, s.pos.z); // CREATE_CHAR lifts the spawn point
		S::SET_PED_ALPHA(ped, 0); p.alpha = 0; p.spawnAt = now;
		for (int c = 0; c < 11; c++) S::SET_CHAR_COMPONENT_VARIATION(ped, c, p.last.var[c][0], p.last.var[c][1]);
		S::SET_CHAR_INVINCIBLE(ped, true);
		S::SET_CHAR_PROOFS(ped, true, true, true, true, true);
		S::SET_CHAR_DROPS_WEAPONS_WHEN_DEAD(ped, false); S::SET_CHAR_MONEY(ped, 0); // drops come from the real one (extras.inl)
		S::SET_BLOCKING_OF_NON_TEMPORARY_EVENTS(ped, true);
		S::SET_CHAR_KEEP_TASK(ped, true);
		S::SET_CHAR_CANT_BE_DRAGGED_OUT(ped, false); // can be jacked
		S::SET_CHAR_WILL_FLY_THROUGH_WINDSCREEN(ped, false);
		S::SET_CHAR_DROPS_WEAPONS_WHEN_DEAD(ped, false);
		S::SET_CHAR_HEADING(ped, s.heading);
		SetupNpcCopy(p.puppet);
		return true;
	}

	static void UpdateProxies(double now)
	{
		int spawnBudget = kMaxProxySpawnsPerFrame;

		// timeouts
		for (auto it = g_proxies.begin(); it != g_proxies.end();)
		{
			// a car we sit in stays while its owner is quiet (dead, busted, in a menu); it goes when the owner leaves
			bool weRideIt = it->second.kind == EK_CAR && it->second.car && g_me && S::DOES_VEHICLE_EXIST(it->second.car) && S::IS_CHAR_IN_CAR(g_me, it->second.car);
			if (now - it->second.lastRecv > kProxyTimeoutMs && !weRideIt) { DespawnProxy(it->second); it = g_proxies.erase(it); }
			else ++it;
		}

		// cars first, so peds can be put into them
		for (int pass = 0; pass < 2; pass++)
		{
			for (auto& kv : g_proxies)
			{
				Proxy& p = kv.second;
				if ((pass == 0) != (p.kind == EK_CAR)) continue;
				Sample s;
				if (!p.interp.Get(now, g_cfg.interpDelayMs, s)) continue;

				if (p.kind == EK_CAR)
				{
					if (!EnsureProxyCar(p, s, spawnBudget, now)) continue;
					FadeInProxy(p, now);
					if (p.last.flags & EF_DEAD)
					{
						if (!p.killed) { p.killed = true; S::SET_CAR_PROOFS(p.car, false, false, false, false, false); S::EXPLODE_CAR(p.car, true, false); }
						continue;
					}
					bool siren = (p.last.flags & EF_SIREN) != 0;
					if (siren != p.sirenOn) { p.sirenOn = siren; S::SWITCH_CAR_SIREN(p.car, siren); }
					ApplyCarDoors(p.car, p.last.doors, now); // a door the owner left open stays open here too
					ApplyCarLook(p.car, p.last.look, now);
					if (g_remoteDriven.count(p.car)) { p.lockApplied = -1; continue; } // another player drives it: their state moves it (dllmain UpdateDriving)
					// same lock as the real car, so a locked car makes everyone smash the window
					if (p.lockApplied != p.last.lock && p.car != g_passengerUnlockCar) { S::LOCK_CAR_DOORS(p.car, p.last.lock); p.lockApplied = p.last.lock; }
					if (g_me && S::IS_CHAR_IN_CAR(g_me, p.car))
					{
						Ped d = 0; S::GET_DRIVER_OF_CAR(p.car, &d);
						if (d == g_me || d == 0) continue; // we're driving it, waiting for the owner's OK
					}
					CarControls ctl;
					ctl.steer = p.last.steer / 127.f; ctl.gas = p.last.gas / 255.f; ctl.brake = p.last.brake / 255.f; ctl.handbrake = p.last.handbrake != 0;
					DriveCarPhysics(p.car, p.drive, s.pos, s.carQuat, s.carVel, ctl, now);
				}
				else
				{
					if (!EnsureProxyPed(p, s, spawnBudget, now)) continue;
					FadeInProxy(p, now);
					Ped ped = p.puppet.ped;
					if (p.last.flags & EF_DEAD)
					{
						if (!p.killed) { p.killed = true; S::SET_CHAR_INVINCIBLE(ped, false); S::SET_CHAR_PROOFS(ped, false, false, false, false, false); S::SET_CHAR_HEALTH(ped, 0); }
						continue;
					}
					// our copy died from a hit here but the real one is still alive (the owner's game didn't agree):
					// give it a moment for the owner's result, then make a fresh copy
					if (S::IS_CHAR_DEAD(ped))
					{
						if (!p.deadSince) p.deadSince = now;
						else if (now - p.deadSince > 2000.0)
						{
							Log("world: copy of npc %08X died here but the real one lives - remaking it", kv.first);
							if (S::IS_CHAR_IN_ANY_CAR(ped)) { float x, y, z; S::GET_CHAR_COORDINATES(ped, &x, &y, &z); S::WARP_CHAR_FROM_CAR_TO_COORD(ped, x, y, z + 1.f); }
							g_pc.deletes++, S::DELETE_CHAR(&p.puppet.ped);
							p.puppet.ped = 0; p.deadSince = 0;
						}
						continue;
					}
					p.deadSince = 0;
					MirrorHealth(p.puppet, p.last.health);
					if (p.last.flags & EF_IN_CAR)
					{
						auto it = g_proxies.find(p.last.vehNetId);
						Vehicle car = (it != g_proxies.end()) ? it->second.car : 0;
						if (car && S::DOES_VEHICLE_EXIST(car))
						{
							Vehicle cur = 0;
							if (S::IS_CHAR_IN_ANY_CAR(ped)) S::STORE_CAR_CHAR_IS_IN_NO_SAVE(ped, &cur);
							if (p.last.flags & EF_EXITING)
							{
								// play the get-out animation like the real one does (warping only if it isn't sitting in it at all)
								if (cur == car && !p.puppet.leaveTasked) { S::TASK_LEAVE_CAR(ped, car); p.puppet.leaveTasked = true; p.puppet.leaveTaskMs = now; }
								continue;
							}
							if (p.puppet.leaveTasked && now - p.puppet.leaveTaskMs < 1500.0) continue; // let a started get-out finish
							p.puppet.leaveTasked = false;
							if (cur != car)
							{
								if (p.last.seat < 0) S::WARP_CHAR_INTO_CAR(ped, car);
								else S::WARP_CHAR_INTO_CAR_AS_PASSENGER(ped, car, (unsigned)p.last.seat);
							}
						}
						continue;
					}
					if (FinishGettingOut(p.puppet, s, now)) continue; // out of the car with the animation (warps only if stuck)
					ApplyCharFire(p.puppet.ped, (p.last.flags & EF_ON_FIRE) != 0, now);
				if (ApplyRagdoll(p.puppet, (p.last.flags & EF_RAGDOLL) != 0, s)) continue;
					if (S::IS_PED_RAGDOLL(ped)) { if (p.puppet.what == nullptr || std::strcmp(p.puppet.what, "hit reaction")) Log("copy of npc %08X: knocked over here (hit reaction)", kv.first); p.puppet.what = "hit reaction"; continue; } // knocked over by a copy's bullet here: let it play out
					ApplyPosture(p.puppet, false, (p.last.flags & EF_PHONE) != 0, false, now);
					if (ApplyProxyCombat(p, s, now)) { p.scenario = false; continue; }
					if (ApplyProxyIdle(p, s, now)) continue;
					UpdateOnFoot(p.puppet, s, now);
				}
			}
		}
	}

	// ------------------------------------------------------------ handles that aren't "our world"
	static void RebuildIgnoreSet()
	{
		g_ignoreCars.clear(); g_ignorePeds.clear();
		for (auto& r : g_remotes)
		{
			if (!r.active) continue;
			if (r.ped) g_ignorePeds.insert(r.ped);
			if (r.car && !r.carShared) g_ignoreCars.insert(r.car);
		}
		for (auto& kv : g_proxies)
		{
			if (kv.second.puppet.ped) g_ignorePeds.insert(kv.second.puppet.ped);
			if (kv.second.car) g_ignoreCars.insert(kv.second.car);
		}
	}

	// ------------------------------------------------------------ spawn authority
	static void DeleteLocalAmbient(Ped me, bool quiet = false)
	{
		Vehicle myCar = 0;
		if (S::IS_CHAR_IN_ANY_CAR(me)) S::STORE_CAR_CHAR_IS_IN_NO_SAVE(me, &myCar);
		int peds = 0, cars = 0;

		std::vector<int> pedHandles, carHandles;
		for (CPed* ped : CPools::ms_pPedPool)
		{
			if (!ped || ped->m_bIsPlayer || ped->m_nCreatedBy == kCreatedByMission) continue;
			int h = (int)CPools::ms_pPedPool->GetIndex(ped);
			if (g_ignorePeds.count(h) || g_adoptedPeds.count(h)) continue;
			pedHandles.push_back(h);
		}
		for (CVehicle* veh : CPools::ms_pVehiclePool)
		{
			if (!veh || veh->m_nCreatedBy == MISSION_VEHICLE || veh->m_nCreatedBy == PERMANENT_VEHICLE) continue; // trains run on their own in every game
			int h = (int)CPools::ms_pVehiclePool->GetIndex(veh);
			if (h == myCar || g_ignoreCars.count(h) || g_adoptedCars.count(h)) continue;
			// a car is only removed with ambient people in it: deleting it from under a player, a mission character or
			// one of our copies leaves that character pointing at a car that no longer exists (crash)
			auto keep = [](CPed* p) {
				if (!p) return false;
				if (p->m_bIsPlayer || p->m_nCreatedBy == kCreatedByMission) return true;
				int ph = (int)CPools::ms_pPedPool->GetIndex(p);
				return g_ignorePeds.count(ph) || g_adoptedPeds.count(ph);
			};
			bool protectedSeat = keep(veh->m_pDriver);
			for (CPed* pp : veh->m_pPassengers) if (keep(pp)) protectedSeat = true;
			if (protectedSeat) continue;
			carHandles.push_back(h);
		}
		for (int h : pedHandles)
		{
			Ped p = h;
			if (!S::DOES_CHAR_EXIST(p)) continue;
			if (S::IS_CHAR_IN_ANY_CAR(p)) continue; // people in cars go with their car (or stay: our passengers, mission cars)
			S::SET_CHAR_AS_MISSION_CHAR(p);
			g_pc.deletes++, S::DELETE_CHAR(&p);
			peds++;
		}
		for (int h : carHandles)
		{
			Vehicle v = h;
			if (!S::DOES_VEHICLE_EXIST(v)) continue;
			{
				static std::unordered_map<int, int> culled; // the same car coming back every cull: say which one
				if (culled.size() > 512) culled.clear();
				if (++culled[h] == 3) { int m = 0; S::GET_CAR_MODEL_VALUE(v, &m); Log("population: car %d (model %08X) keeps coming back after being removed", h, (unsigned)m); }
			}
			S::SET_CAR_AS_MISSION_CAR(v);
			g_pc.deletes++, S::DELETE_CAR(&v);
			cars++;
		}
		// (deleted ones drop out of g_ownedCars/Peds as "not seen" and are announced as removed)
		if (!quiet || peds || cars) Log("population handed to player %d: deleted %d local peds, %d local cars", g_leaderId, peds, cars);
	}

	// Players apart but not far: every game spawns its own people and cars, but only on its side. A newly spawned
	// ambient character or car that is closer to another player than to us is removed: that player's game fills
	// that area and we see its copies there. Things that wander across later stay with whoever made them.
	// (Very close together the higher player id spawns nothing at all, see g_suppressed.)
	constexpr float kSplitRadius = 400.f;
	static int g_splitDeleted[2] = { 0, 0 }; // peds, cars removed for being on another player's side (reported in the traffic line)
	static std::unordered_map<int, void*> g_splitSeenPeds, g_splitSeenCars;
	static bool g_splitActive = false;
	static void SplitPopulation(const V3& myPos, Ped me, double now)
	{
		static double last = 0;
		if (now - last < 250.0) return;
		last = now;
		std::vector<V3> others;
		for (int i = 0; i < 256; i++)
			if (g_remotes[i].active && !g_remotes[i].interp.Empty()) { V3 p(g_remotes[i].interp.Newest().pos); if ((p - myPos).Len() < kSplitRadius) others.push_back(p); }
		bool active = !g_suppressed && !others.empty() && !CCutsceneMgr::IsRunning();
		bool justStarted = active && !g_splitActive;
		g_splitActive = active;
		if (!active) { g_splitSeenPeds.clear(); g_splitSeenCars.clear(); return; }
		if (g_splitSeenPeds.size() > 4000) g_splitSeenPeds.clear();
		if (g_splitSeenCars.size() > 4000) g_splitSeenCars.clear();
		auto theirSide = [&](const V3& p) {
			float mine = (p - myPos).Len();
			for (auto& o : others) if ((p - o).Len() + 10.f < mine) return true; // 10 m margin: on the line both may keep theirs
			return false;
		};
		Vehicle myCar = 0;
		if (S::IS_CHAR_IN_ANY_CAR(me)) S::STORE_CAR_CHAR_IS_IN_NO_SAVE(me, &myCar);
		int peds = 0, cars = 0;
		for (CVehicle* veh : CPools::ms_pVehiclePool)
		{
			if (!veh || veh->m_nCreatedBy == MISSION_VEHICLE || veh->m_nCreatedBy == PERMANENT_VEHICLE) continue;
			int h = (int)CPools::ms_pVehiclePool->GetIndex(veh);
			if (h == myCar || g_ignoreCars.count(h) || g_adoptedCars.count(h)) continue;
			auto it = g_splitSeenCars.find(h);
			if (it != g_splitSeenCars.end() && it->second == veh) continue; // already judged
			g_splitSeenCars[h] = veh;
			if (justStarted) continue; // what exists when the split starts stays
			bool protectedSeat = false;
			auto keep = [](CPed* p) {
				if (!p) return false;
				if (p->m_bIsPlayer || p->m_nCreatedBy == kCreatedByMission) return true;
				int ph = (int)CPools::ms_pPedPool->GetIndex(p);
				return g_ignorePeds.count(ph) > 0 || g_adoptedPeds.count(ph) > 0;
			};
			if (keep(veh->m_pDriver)) protectedSeat = true;
			for (CPed* pp : veh->m_pPassengers) if (keep(pp)) protectedSeat = true;
			if (protectedSeat) continue;
			if (!theirSide(V3(veh->m_pMatrix->pos.x, veh->m_pMatrix->pos.y, veh->m_pMatrix->pos.z))) continue;
			Vehicle v = h;
			S::SET_CAR_AS_MISSION_CAR(v);
			g_pc.deletes++, S::DELETE_CAR(&v); // its ambient occupants go with it
			cars++;
		}
		for (CPed* ped : CPools::ms_pPedPool)
		{
			if (!ped || ped->m_bIsPlayer || ped->m_nCreatedBy == kCreatedByMission) continue;
			int h = (int)CPools::ms_pPedPool->GetIndex(ped);
			if (g_ignorePeds.count(h) || g_adoptedPeds.count(h)) continue;
			auto it = g_splitSeenPeds.find(h);
			if (it != g_splitSeenPeds.end() && it->second == ped) continue;
			g_splitSeenPeds[h] = ped;
			if (justStarted) continue;
			Ped p = h;
			if (S::IS_CHAR_IN_ANY_CAR(p)) continue; // goes (or stays) with its car
			if (!theirSide(V3(ped->m_pMatrix->pos.x, ped->m_pMatrix->pos.y, ped->m_pMatrix->pos.z))) continue;
			S::SET_CHAR_AS_MISSION_CHAR(p);
			g_pc.deletes++, S::DELETE_CHAR(&p);
			peds++;
		}
		g_splitDeleted[0] += peds; g_splitDeleted[1] += cars;
	}

	static void UpdateSpawnAuthority(const V3& myPos, Ped me)
	{
		uint8_t myId = NetGetStats().myId;
		float nearestLower = 1e9f; int lowerId = -1;
		for (int i = 0; i < 256; i++)
		{
			Remote& r = g_remotes[i];
			if (!r.active || r.interp.Empty() || i >= myId) continue;
			float d = (V3(r.interp.Newest().pos) - myPos).Len();
			if (d < nearestLower) { nearestLower = d; lowerId = i; }
		}
		bool want = g_suppressed ? nearestLower < kLeaderExit : nearestLower < kLeaderEnter;
		if (want && !g_suppressed)
		{
			g_suppressed = true; g_leaderId = lowerId;
			DeleteLocalAmbient(me);
		}
		else if (!want && g_suppressed)
		{
			g_suppressed = false; g_leaderId = -1;
			S::SET_PED_DENSITY_MULTIPLIER(1.f);
			S::SET_CAR_DENSITY_MULTIPLIER(1.f);
			S::SET_PARKED_CAR_DENSITY_MULTIPLIER(1.f);
			S::SET_RANDOM_CAR_DENSITY_MULTIPLIER(1.f);
			S::SET_SCENARIO_PED_DENSITY_MULTIPLIER(1.f, 1.f);
			Log("spawning our own population again");
		}
		static double lastCull = 0;
		if (g_suppressed && NowMs() - lastCull > 2000.0)
		{
			lastCull = NowMs();
			if (!CCutsceneMgr::IsRunning()) DeleteLocalAmbient(me, true); // anything that slipped in (spawned just before / while reconnecting); never a cutscene's characters
		}
		if (g_suppressed)
		{
			S::SET_PED_DENSITY_MULTIPLIER(0.f);
			S::SET_CAR_DENSITY_MULTIPLIER(0.f);
			S::SET_PARKED_CAR_DENSITY_MULTIPLIER(0.f);
			S::SET_RANDOM_CAR_DENSITY_MULTIPLIER(0.f);
			S::SET_SCENARIO_PED_DENSITY_MULTIPLIER(0.f, 0.f);
		}
	}

	// ------------------------------------------------------------ sending our world
	static uint32_t NetIdFor(std::unordered_map<int, Owned>& map, int handle, void* ptr, uint32_t model, bool* isNew = nullptr)
	{
		Owned& o = map[handle];
		if (isNew) *isNew = false;
		if (o.netId == 0 || o.ptr != ptr || o.model != model)
		{
			if (isNew) *isNew = true;
			o.netId = (uint32_t(NetGetStats().myId) << 24) | (g_nextSerial++ & 0xFFFFFF);
			o.ptr = ptr; o.model = model;
		}
		o.seen = true;
		return o.netId;
	}

	static void SendWorld(double now, Ped me, const std::vector<V3>& others)
	{
		if (now - g_lastWorldSend < kWorldSendIntervalMs) return;
		g_lastWorldSend = now;

		auto interesting = [&](const V3& p) {
			for (auto& o : others) if ((o - p).Len() < kInterestRadius) return true;
			return false;
		};

		if (!g_loggedCreatedBy)
		{
			g_loggedCreatedBy = true;
			int pedBy[256]{}, carBy[256]{};
			for (CPed* ped : CPools::ms_pPedPool) if (ped) pedBy[ped->m_nCreatedBy]++;
			for (CVehicle* v : CPools::ms_pVehiclePool) if (v) carBy[v->m_nCreatedBy]++;
			for (int i = 0; i < 256; i++) if (pedBy[i] || carBy[i]) Log("createdBy %d: %d peds, %d cars", i, pedBy[i], carBy[i]);
		}

		for (auto& kv : g_ownedCars) kv.second.seen = false;
		for (auto& kv : g_ownedPeds) kv.second.seen = false;

		std::vector<EntityState> out;
		out.reserve(128);

		// cars, and which ped sits where
		std::unordered_map<CPed*, std::pair<uint32_t, int8_t>> seatOf; // ped -> (car netId, seat)
		std::unordered_set<CPed*> skipPeds;                            // occupants of cars we don't send
		for (CVehicle* veh : CPools::ms_pVehiclePool)
		{
			if (!veh || veh->m_nCreatedBy == PERMANENT_VEHICLE) continue; // trains: every game runs its own
			int h = (int)CPools::ms_pVehiclePool->GetIndex(veh);
			bool playerInside = (veh->m_pDriver && veh->m_pDriver->m_bIsPlayer);
			for (CPed* pp : veh->m_pPassengers) if (pp && pp->m_bIsPlayer) playerInside = true;
			// the car our player is in is sent too (same id), so others see us get in/out of the real thing
			bool skip = g_ignoreCars.count(h) || (veh->m_nCreatedBy == MISSION_VEHICLE && !g_adoptedCars.count(h) && !playerInside && !g_shareStory);
			auto ownIt = g_ownedCars.find(h);
			if (!skip && ownIt != g_ownedCars.end() && ownIt->second.transferring) { ownIt->second.seen = true; skip = true; }
			Vehicle v = h;
			float x = 0, y = 0, z = 0;
			if (!skip) { S::GET_CAR_COORDINATES(v, &x, &y, &z); skip = !playerInside && !interesting(V3(x, y, z)); }
			if (skip)
			{
				if (veh->m_pDriver) skipPeds.insert(veh->m_pDriver);
				for (CPed* pp : veh->m_pPassengers) if (pp) skipPeds.insert(pp);
				continue;
			}

			EntityState e{};
			unsigned int model = 0; S::GET_CAR_MODEL(v, &model);
			if (!CanCopyCarModel(model)) // a mission's own train carriage: other games can't build it (CREATE_CAR crashes on trains)
			{
				if (veh->m_pDriver) skipPeds.insert(veh->m_pDriver);
				for (CPed* pp : veh->m_pPassengers) if (pp) skipPeds.insert(pp);
				continue;
			}
			e.netId = NetIdFor(g_ownedCars, h, veh, model);
			e.kind = EK_CAR; e.model = model;
			e.pos[0] = x; e.pos[1] = y; e.pos[2] = z;
			S::GET_VEHICLE_QUATERNION(v, &e.quat[0], &e.quat[1], &e.quat[2], &e.quat[3]);
			S::Vector3 vel{}; S::GET_CAR_SPEED_VECTOR(v, &vel, false);
			e.vel[0] = vel.x; e.vel[1] = vel.y; e.vel[2] = vel.z;
			S::ColourIndex c1 = 0, c2 = 0; S::GET_CAR_COLOURS(v, &c1, &c2);
			e.colour[0] = (uint8_t)c1; e.colour[1] = (uint8_t)c2;
			unsigned int hp = 0; S::GET_CAR_HEALTH(v, &hp); e.health = (uint16_t)(hp > 65535 ? 65535 : hp);
			if (S::IS_CAR_DEAD(v)) e.flags |= EF_DEAD;
			if (S::IS_CAR_SIREN_ON(v)) e.flags |= EF_SIREN;
			CarControls ctl = ReadControls(v);
			auto clampf = [](float f, float lo, float hi) { return f < lo ? lo : f > hi ? hi : f; };
			e.steer = (int8_t)(clampf(ctl.steer, -1.f, 1.f) * 127.f);
			e.gas = (uint8_t)(clampf(ctl.gas, 0.f, 1.f) * 255.f);
			e.brake = (uint8_t)(clampf(ctl.brake, 0.f, 1.f) * 255.f);
			e.handbrake = ctl.handbrake ? 1 : 0;
			WHERE("SendWorld: GET_CAR_DOOR_LOCK_STATUS");
			{ unsigned int lk = 0; S::GET_CAR_DOOR_LOCK_STATUS(v, &lk); e.lock = (uint8_t)lk; }
			ReadCarDoors(v, e.doors);
			ReadCarLook(v, veh->m_pDriver && veh->m_pDriver->m_bIsPlayer, e.look);
			WHERE("SendWorld");
			out.push_back(e);

			if (veh->m_pDriver) seatOf[veh->m_pDriver] = { e.netId, (int8_t)-1 };
			for (int s = 0; s < 8; s++) if (veh->m_pPassengers[s]) seatOf[veh->m_pPassengers[s]] = { e.netId, (int8_t)s };
		}

		// peds
		for (CPed* ped : CPools::ms_pPedPool)
		{
			if (!ped || ped->m_bIsPlayer || skipPeds.count(ped)) continue;
			int h = (int)CPools::ms_pPedPool->GetIndex(ped);
			if (g_ignorePeds.count(h) || (ped->m_nCreatedBy == kCreatedByMission && !g_adoptedPeds.count(h) && !g_shareStory)) continue;
			auto ownPed = g_ownedPeds.find(h);
			if (ownPed != g_ownedPeds.end() && ownPed->second.transferring) { ownPed->second.seen = true; continue; }
			Ped p = h;
			EntityState e{};
			S::GET_CHAR_COORDINATES(p, &e.pos[0], &e.pos[1], &e.pos[2]);
			auto seat = seatOf.find(ped);
			if (seat == seatOf.end() && !interesting(V3(e.pos))) continue;
			unsigned int model = 0; S::GET_CHAR_MODEL(p, &model);
			bool fresh = false;
			e.netId = NetIdFor(g_ownedPeds, h, ped, model, &fresh);
			if (fresh) ProtectRealPed(p); // copies can't hurt our real NPCs directly
			e.kind = EK_PED; e.model = model;
			S::GET_CHAR_VELOCITY(p, &e.vel[0], &e.vel[1], &e.vel[2]);
			S::GET_CHAR_HEADING(p, &e.heading);
			for (int c = 0; c < 11; c++)
			{
				e.var[c][0] = (uint8_t)S::GET_CHAR_DRAWABLE_VARIATION(p, c);
				e.var[c][1] = (uint8_t)S::GET_CHAR_TEXTURE_VARIATION(p, c);
			}
			unsigned int hp = 0; S::GET_CHAR_HEALTH(p, &hp); e.health = (uint16_t)hp;
			if (S::IS_CHAR_DEAD(p)) e.flags |= EF_DEAD;
			if (S::IS_PED_RAGDOLL(p)) e.flags |= EF_RAGDOLL;
			if (S::IS_CHAR_ON_FIRE(p)) e.flags |= EF_ON_FIRE;
			{ int sub = 0; if (!(e.flags & EF_DEAD) && S::GET_MOBILE_PHONE_TASK_SUB_TASK(p, &sub)) e.flags |= EF_PHONE; }
			FillNpcCombat(p, e, V3(e.pos));
			if (seat != seatOf.end())
			{
				e.flags |= EF_IN_CAR; e.vehNetId = seat->second.first; e.seat = seat->second.second;
				// still the car's driver/passenger but no longer sitting: the get-out animation is playing
				if (S::IS_CHAR_IN_ANY_CAR(p) && !S::IS_CHAR_SITTING_IN_ANY_CAR(p) && !S::IS_CHAR_GETTING_IN_TO_A_CAR(p)) e.flags |= EF_EXITING;
			}
			out.push_back(e);
		}
		g_sentLastCycle = (int)out.size();

		// batch and send
		uint8_t buf[kMaxWorldPacket];
		for (size_t i = 0; i < out.size(); i += kMaxEntitiesPerPacket)
		{
			int n = (int)std::min<size_t>(kMaxEntitiesPerPacket, out.size() - i);
			auto* wh = (WorldHeader*)buf;
			wh->h.type = PKT_WORLD; wh->count = (uint8_t)n; wh->timeMs = (uint32_t)now;
			std::memcpy(buf + sizeof(WorldHeader), &out[i], n * sizeof(EntityState));
			NetSendWorld(buf, (int)sizeof(WorldHeader) + n * (int)sizeof(EntityState));
		}

		// gone or out of range -> remove
		std::vector<uint32_t> removed;
		for (auto* map : { &g_ownedCars, &g_ownedPeds })
		{
			for (auto it = map->begin(); it != map->end();)
			{
				if (!it->second.seen) { removed.push_back(it->second.netId); it = map->erase(it); }
				else ++it;
			}
		}
		for (size_t i = 0; i < removed.size(); i += kMaxRemovesPerPacket)
		{
			int n = (int)std::min<size_t>(kMaxRemovesPerPacket, removed.size() - i);
			auto* wh = (WorldHeader*)buf;
			wh->h.type = PKT_WORLD_REMOVE; wh->count = (uint8_t)n; wh->timeMs = (uint32_t)now;
			std::memcpy(buf + sizeof(WorldHeader), &removed[i], n * 4);
			NetSendWorld(buf, (int)sizeof(WorldHeader) + n * 4);
		}
	}

	// ------------------------------------------------------------ per frame
	static void UpdateWorld(double now, Ped me, const V3& myPos)
	{
		if (!NetIsMultiplayer()) return;
		RebuildIgnoreSet();

		std::vector<V3> others;
		for (int i = 0; i < 256; i++)
			if (g_remotes[i].active && !g_remotes[i].interp.Empty()) others.push_back(V3(g_remotes[i].interp.Newest().pos));

		WHERE("UpdateSpawnAuthority"); UpdateSpawnAuthority(myPos, me);
		WHERE("SplitPopulation"); SplitPopulation(myPos, me, now);
		WHERE("UpdateProxies"); UpdateProxies(now);
		WHERE("UpdateWorld after proxies");

		static double lastStats = 0;
		if (now - lastStats > 10000.0)
		{
			lastStats = now;
			int pc = 0, pp = 0, spawned = 0; float worstErr = 0;
			for (auto& kv : g_proxies)
			{
				(kv.second.kind == EK_CAR ? pc : pp)++;
				if (kv.second.car || kv.second.puppet.ped) spawned++;
				if (kv.second.kind == EK_CAR && kv.second.drive.err > worstErr) worstErr = kv.second.drive.err;
			}
			Log("world: %s | copies %d cars + %d peds (%d spawned) | worst car err %.2fm | sending %d | removed on others' side %d peds %d cars | pools: cars %u/%u peds %u/%u",
				g_suppressed ? "traffic from other player" : g_splitActive ? "own traffic, split with others" : "own traffic", pc, pp, spawned, worstErr, g_sentLastCycle, g_splitDeleted[0], g_splitDeleted[1],
				CPools::ms_pVehiclePool->m_nUsed, CPools::ms_pVehiclePool->m_nCount, CPools::ms_pPedPool->m_nUsed, CPools::ms_pPedPool->m_nCount);
			g_splitDeleted[0] = g_splitDeleted[1] = 0;
		}
		RebuildIgnoreSet(); // proxies may have been created this frame
		WHERE("SendWorld"); if (!others.empty()) SendWorld(now, me, others);
	}
}
