// Step 2b: taking over copied cars, passengers in other players' cars, car damage.
// Included into dllmain.cpp after combat.inl.
//
// Hand-over (A owns the car, B's player starts getting into B's copy of it):
//   B -> A  TAKE_REQ(netId)
//   A       refuses if a player is inside; otherwise holds back updates for the car and its occupants
//   A -> B  TAKE_OK(netId)
//   B       turns its copies (car + occupants) into real entities with new netIds
//   B -> *  TAKEN(old->new pairs)
//   A       turns its real car + occupants into copies under the new ids (same handles, nothing respawns)
//   others  re-key their copies to the new ids
// Old ids are "retired" for a few seconds so late packets don't resurrect them.
namespace coop
{
	static std::unordered_map<uint32_t, double> g_pendingTake;  // netId -> when we asked
	static std::unordered_map<uint32_t, double> g_retired;      // netId -> until
	static std::unordered_map<uint32_t, double> g_transferOut;  // netId we said OK to -> until (A side)
	static double g_passengerUnlockUntil = 0;
	static int g_passengerSeat = 0;

	// world car <-> net id (a copy of another game's car, or one of ours that we send)
	static Vehicle ResolveWorldCar(uint32_t netId)
	{
		if (!netId) return 0;
		if ((netId >> 24) == NetGetStats().myId)
		{
			for (auto& kv : g_ownedCars) if (kv.second.netId == netId) return S::DOES_VEHICLE_EXIST(kv.first) ? (Vehicle)kv.first : 0;
			return 0;
		}
		auto it = g_proxies.find(netId);
		if (it == g_proxies.end() || it->second.kind != EK_CAR || !it->second.car) return 0;
		return S::DOES_VEHICLE_EXIST(it->second.car) ? it->second.car : 0;
	}

	static uint32_t WorldIdOfCar(Vehicle car)
	{
		auto it = g_ownedCars.find(car);
		if (it != g_ownedCars.end()) return it->second.netId;
		for (auto& kv : g_proxies) if (kv.second.kind == EK_CAR && kv.second.car == car) return kv.first;
		return 0;
	}

	static bool IsRetired(uint32_t netId)
	{
		auto it = g_retired.find(netId);
		if (it == g_retired.end()) return false;
		if (it->second < NowMs()) { g_retired.erase(it); return false; }
		return true;
	}

	static uint32_t NewNetId() { return (uint32_t(NetGetStats().myId) << 24) | (g_nextSerial++ & 0xFFFFFF); }

	static Proxy* ProxyCarByHandle(Vehicle h, uint32_t* netIdOut)
	{
		for (auto& kv : g_proxies)
			if (kv.second.kind == EK_CAR && kv.second.car == h) { if (netIdOut) *netIdOut = kv.first; return &kv.second; }
		return nullptr;
	}

	static void SendTake(uint8_t type, uint8_t dest, uint32_t netId)
	{
		TakePacket tp{}; tp.destId = dest; tp.netId = netId;
		NetSendDirected(&tp, sizeof(tp), type);
	}

	// ------------------------------------------------------------ B: copy -> real
	static void AdoptCar(uint32_t carNetId)
	{
		auto it = g_proxies.find(carNetId);
		if (it == g_proxies.end() || !it->second.car || !S::DOES_VEHICLE_EXIST(it->second.car)) { Log("take: car %08X vanished before OK", carNetId); return; }

		std::vector<std::pair<uint32_t, uint32_t>> pairs;
		// occupants first (their proxies point at the car's old id)
		std::vector<uint32_t> occupants;
		for (auto& kv : g_proxies)
			if (kv.second.kind == EK_PED && (kv.second.last.flags & EF_IN_CAR) && kv.second.last.vehNetId == carNetId) occupants.push_back(kv.first);

		for (uint32_t oid : occupants)
		{
			Proxy& p = g_proxies[oid];
			Ped ped = p.puppet.ped;
			if (ped && S::DOES_CHAR_EXIST(ped))
			{
				S::SET_BLOCKING_OF_NON_TEMPORARY_EVENTS(ped, false);
				S::SET_CHAR_KEEP_TASK(ped, false);
				S::SET_CHAR_HEALTH(ped, p.last.health > 100 ? p.last.health : 200);
				ProtectRealPed(ped);
				uint32_t nid = NewNetId();
				CPed* ptr = CPools::ms_pPedPool->GetAt(ped);
				g_ownedPeds[ped] = Owned{ nid, ptr, p.model, true, false };
				g_adoptedPeds.insert(ped);
				pairs.push_back({ oid, nid });
				S::MARK_CHAR_AS_NO_LONGER_NEEDED(&ped);
			}
			g_retired[oid] = NowMs() + 5000.0;
			g_proxies.erase(oid);
		}

		Proxy& car = g_proxies[carNetId];
		Vehicle v = car.car;
		S::LOCK_CAR_DOORS(v, 1);
		S::SET_CAR_PROOFS(v, false, false, false, false, false);
		S::SET_CAR_ENGINE_ON(v, true, true);
		uint32_t nid = NewNetId();
		g_ownedCars[v] = Owned{ nid, CPools::ms_pVehiclePool->GetAt(v), car.model, true, false };
		g_adoptedCars.insert(v);
		pairs.insert(pairs.begin(), { carNetId, nid });
		g_retired[carNetId] = NowMs() + 5000.0;
		g_proxies.erase(carNetId);
		Vehicle tmp = v; S::MARK_CAR_AS_NO_LONGER_NEEDED(&tmp);

		// tell everyone
		uint8_t buf[kMaxWorldPacket];
		auto* wh = (WorldHeader*)buf;
		wh->h.type = PKT_TAKEN; wh->count = (uint8_t)pairs.size(); wh->timeMs = (uint32_t)NowMs();
		std::memcpy(buf + sizeof(WorldHeader), pairs.data(), pairs.size() * 8);
		NetSendWorld(buf, (int)sizeof(WorldHeader) + (int)pairs.size() * 8);
		Log("take: adopted car %08X -> %08X with %d occupant(s)", carNetId, nid, (int)occupants.size());
	}

	// ------------------------------------------------------------ A: real -> copy
	static void ReleaseToCopy(uint32_t oldId, uint32_t newId, double now)
	{
		for (auto* map : { &g_ownedCars, &g_ownedPeds })
		{
			for (auto it = map->begin(); it != map->end(); ++it)
			{
				if (it->second.netId != oldId) continue;
				int h = it->first;
				bool isCar = (map == &g_ownedCars);
				Proxy& p = g_proxies[newId];
				p = Proxy{};
				p.netId = newId; p.kind = isCar ? EK_CAR : EK_PED; p.model = it->second.model; p.lastRecv = now;
				p.last.netId = newId; p.last.kind = p.kind; p.last.model = p.model;
				if (isCar)
				{
					Vehicle v = h;
					S::SET_CAR_AS_MISSION_CAR(v);   // keep the game from removing it under us
					S::LOCK_CAR_DOORS(v, 1);
					S::SET_CAR_HEALTH(v, 1000);
					unsigned int hp = 0; S::GET_CAR_HEALTH(v, &hp); p.carBaseHealth = hp;
					p.car = v;
				}
				else
				{
					Ped ped = h;
					S::SET_CHAR_AS_MISSION_CHAR(ped);
					S::CLEAR_CHAR_TASKS(ped);
					S::SET_BLOCKING_OF_NON_TEMPORARY_EVENTS(ped, true);
					S::SET_CHAR_KEEP_TASK(ped, true);
					p.puppet.ped = ped;
					SetupNpcCopy(p.puppet);
				}
				(isCar ? g_adoptedCars : g_adoptedPeds).erase(h);
				map->erase(it);
				Log("take: our %s %08X is now a copy %08X", isCar ? "car" : "ped", oldId, newId);
				return;
			}
		}
	}

	static void OnTakeMessage(const uint8_t* data, int len)
	{
		uint8_t type = ((const PacketHeader*)data)->type;
		double now = NowMs();

		if (type == PKT_TAKEN)
		{
			auto* wh = (const WorldHeader*)data;
			int n = wh->count;
			if ((int)sizeof(WorldHeader) + n * 8 > len) return;
			auto* pairs = (const uint32_t*)(data + sizeof(WorldHeader));
			uint8_t myId = NetGetStats().myId;
			for (int i = 0; i < n; i++)
			{
				uint32_t oldId = pairs[i * 2], newId = pairs[i * 2 + 1];
				if ((newId >> 24) != wh->ownerId) continue;
				g_retired[oldId] = now + 5000.0;
				g_transferOut.erase(oldId);
				if ((oldId >> 24) == myId) { ReleaseToCopy(oldId, newId, now); continue; }
				auto it = g_proxies.find(oldId);
				if (it == g_proxies.end()) continue;
				Proxy moved = std::move(it->second);
				g_proxies.erase(it);
				moved.netId = newId; moved.last.netId = newId; moved.lastRecv = now;
				moved.interp.Clear();                   // new owner, new clock
				g_proxies[newId] = std::move(moved);
			}
			// copies of peds in the car still point at the old car id until the new owner's next update
			return;
		}

		if (len < (int)sizeof(TakePacket)) return;
		const TakePacket& tp = *(const TakePacket*)data;

		if (type == PKT_TAKE_REQ)
		{
			for (auto& kv : g_ownedCars)
			{
				if (kv.second.netId != tp.netId || kv.second.transferring) continue;
				CVehicle* veh = CPools::ms_pVehiclePool->GetAt(kv.first);
				bool playerInside = veh && veh->m_pDriver && veh->m_pDriver->m_bIsPlayer;
				if (veh) for (CPed* pp : veh->m_pPassengers) if (pp && pp->m_bIsPlayer) playerInside = true;
				if (!veh || playerInside) break;
				// a mission character inside (Michelle on a date, a passenger the script drives): it belongs to our
				// mission script - in another game it'd be a plain ped that wanders off
				bool missionPed = false;
				for (auto& op : g_ownedPeds)
				{
					CPed* ptr = (CPed*)op.second.ptr;
					if (!ptr || ptr->m_nCreatedBy != kCreatedByMission || g_adoptedPeds.count(op.first)) continue;
					if (ptr == veh->m_pDriver) missionPed = true;
					for (CPed* pp : veh->m_pPassengers) if (pp && ptr == pp) missionPed = true;
				}
				if (missionPed) { Log("take: car %08X has a mission character inside - keeping it", tp.netId); break; }
				// hold back the car and its occupants until TAKEN arrives
				kv.second.transferring = true;
				for (auto& op : g_ownedPeds)
				{
					CPed* ptr = (CPed*)op.second.ptr;
					if (ptr == veh->m_pDriver) op.second.transferring = true;
					for (CPed* pp : veh->m_pPassengers) if (pp && ptr == pp) op.second.transferring = true;
				}
				g_transferOut[tp.netId] = now + 3000.0;
				SendTake(PKT_TAKE_OK, tp.fromId, tp.netId);
				Log("take: player %d may have our car %08X", tp.fromId, tp.netId);
				return;
			}
			SendTake(PKT_TAKE_DENY, tp.fromId, tp.netId);
			Log("take: refused car %08X to player %d", tp.netId, tp.fromId);
		}
		else if (type == PKT_TAKE_OK)
		{
			g_pendingTake.erase(tp.netId);
			AdoptCar(tp.netId);
		}
		else if (type == PKT_TAKE_DENY)
		{
			g_pendingTake[tp.netId] = now + 3000.0; // don't ask again for ~5 s
			uint32_t id = 0; Vehicle using_ = 0; S::GET_CAR_CHAR_IS_USING(g_me, &using_);
			if (using_ && ProxyCarByHandle(using_, &id) && id == tp.netId)
			{
				if (S::IS_CHAR_IN_CAR(g_me, using_)) { float x, y, z; S::GET_CHAR_COORDINATES(g_me, &x, &y, &z); S::WARP_CHAR_FROM_CAR_TO_COORD(g_me, x + 2.f, y, z); }
				else S::CLEAR_CHAR_TASKS_IMMEDIATELY(g_me);
			}
			Log("take: owner refused car %08X", tp.netId);
		}
	}

	// ------------------------------------------------------------ B: notice our player getting into a copy
	static void UpdateTakeover(double now)
	{
		// expire stale requests / hand-overs that never completed
		for (auto it = g_pendingTake.begin(); it != g_pendingTake.end();)
			it = (now - it->second > 2000.0) ? g_pendingTake.erase(it) : std::next(it);
		for (auto it = g_transferOut.begin(); it != g_transferOut.end();)
		{
			if (it->second < now)
			{
				for (auto* map : { &g_ownedCars, &g_ownedPeds }) for (auto& kv : *map) if (kv.second.transferring) kv.second.transferring = false;
				Log("take: hand-over of %08X timed out, keeping it", it->first);
				it = g_transferOut.erase(it);
			}
			else ++it;
		}

		Vehicle using_ = 0;
		S::GET_CAR_CHAR_IS_USING(g_me, &using_);
		if (!using_) return;
		if (g_remoteDriven.count(using_) || using_ == g_passengerUnlockCar) return; // riding along, not taking
		// only when getting in, or sitting at the wheel: a passenger climbing out of a car whose driver just left
		// isn't taking it (that handed the host's mission car, and Michelle in it, to the client)
		if (!S::IS_CHAR_GETTING_IN_TO_A_CAR(g_me))
		{
			if (!S::IS_CHAR_SITTING_IN_CAR(g_me, using_)) return;
			Ped drv = 0; S::GET_DRIVER_OF_CAR(using_, &drv);
			if (drv != g_me) return;
		}
		uint32_t netId = 0;
		if (!ProxyCarByHandle(using_, &netId)) return;
		if (g_pendingTake.count(netId)) return;
		g_pendingTake[netId] = now;
		SendTake(PKT_TAKE_REQ, (uint8_t)(netId >> 24), netId);
		Log("take: asking player %d for car %08X", netId >> 24, netId);
	}

	// ------------------------------------------------------------ passengers
	// G next to another player's car: get in as passenger (their car is locked otherwise, so F can't jack them).
	static void TryRideAlong(double now);
	static void UpdatePassengerKey(double now)
	{
		if (g_passengerUnlockCar && now > g_passengerUnlockUntil)
		{
			if (S::DOES_VEHICLE_EXIST(g_passengerUnlockCar) && !S::IS_CHAR_IN_CAR(g_me, g_passengerUnlockCar) && g_remoteDriven.count(g_passengerUnlockCar))
				S::LOCK_CAR_DOORS(g_passengerUnlockCar, 2);
			g_passengerUnlockCar = 0;
		}
		if (S::IS_GAME_KEYBOARD_KEY_JUST_PRESSED(KEY_G)) TryRideAlong(now);
	}

	static void TryRideAlong(double now)
	{
		if (S::IS_CHAR_IN_ANY_CAR(g_me)) return;
		float x, y, z; S::GET_CHAR_COORDINATES(g_me, &x, &y, &z);
		Vehicle best = 0; float bestD = 7.f;
		for (auto& r : g_remotes)
		{
			if (!r.active || !r.car || !S::DOES_VEHICLE_EXIST(r.car)) continue;
			float cx, cy, cz; S::GET_CAR_COORDINATES(r.car, &cx, &cy, &cz);
			float d = (V3(cx, cy, cz) - V3(x, y, z)).Len();
			if (d < bestD) { bestD = d; best = r.car; }
		}
		if (!best) { Log("passenger: no other player's car within 7 m"); return; }
		unsigned int maxSeats = 0; S::GET_MAXIMUM_NUMBER_OF_PASSENGERS(best, &maxSeats);
		for (unsigned int seat = 0; seat < maxSeats; seat++)
		{
			if (!S::IS_CAR_PASSENGER_SEAT_FREE(best, seat)) continue;
			S::LOCK_CAR_DOORS(best, 1);
			g_passengerUnlockCar = best; g_passengerUnlockUntil = now + 8000.0; g_passengerSeat = (int)seat;
			S::TASK_ENTER_CAR_AS_PASSENGER(g_me, best, 8000, seat);
			Log("passenger: getting into seat %u", seat);
			return;
		}
		Log("passenger: no free seat");
	}

	// our player sitting as a passenger in another player's car -> tell the others where
	// which passenger seat we sit in (-1 none). Compares the car's seat slots with our character directly: asking
	// the game for "the character in seat N" reads that character, and a seat can still point at one that was just
	// deleted (crashed the client when a mission ended)
	static int MySeat(Vehicle car, Ped me)
	{
		CVehicle* v = CPools::ms_pVehiclePool->GetAt(car);
		CPed* p = CPools::ms_pPedPool->GetAt(me);
		if (!v || !p) return -1;
		for (int s = 0; s < 8; s++) if (v->m_pPassengers[s] == p) return s;
		return -1;
	}

	static void CapturePassenger(PlayerState& st, Ped me)
	{
		if (!S::IS_CHAR_IN_ANY_CAR(me) || (st.flags & SF_DRIVING)) return;
		Vehicle car = 0; S::STORE_CAR_CHAR_IS_IN_NO_SAVE(me, &car);
		for (int i = 0; i < 256; i++)
		{
			if (!g_remotes[i].active || g_remotes[i].car != car) continue;
			int seat = MySeat(car, me);
			if (seat >= 0)
			{
				st.flags |= SF_PASSENGER; st.passengerOf = (uint8_t)i; st.seat = (int8_t)seat;
				S::GET_CAR_COORDINATES(car, &st.pos[0], &st.pos[1], &st.pos[2]);
				return;
			}
		}
		// Not another player's car (any more): e.g. the driver got out and left us sitting in it. Still a
		// passenger - of the world car itself - or the others would see us climb out while we sit here.
		uint32_t netId = WorldIdOfCar(car);
		if (!netId) return;
		int seat = MySeat(car, me);
		if (seat >= 0)
		{
			st.flags |= SF_PASSENGER; st.passengerOf = kNoPlayer; st.seat = (int8_t)seat; st.carNetId = netId;
			S::GET_CAR_COORDINATES(car, &st.pos[0], &st.pos[1], &st.pos[2]);
			return;
		}
	}

	// another player is a passenger: put their Niko in the right seat of the right car
	static void ApplyPassenger(Remote& r, const Sample& s, double now)
	{
		const PlayerState& st = *s.latest;
		Vehicle car = 0;
		if (st.passengerOf == NetGetStats().myId) { if (S::IS_CHAR_IN_ANY_CAR(g_me)) S::STORE_CAR_CHAR_IS_IN_NO_SAVE(g_me, &car); }
		else if (st.passengerOf != kNoPlayer && g_remotes[st.passengerOf].active) car = g_remotes[st.passengerOf].car;
		if (!car && st.carNetId) car = ResolveWorldCar(st.carNetId);
		// the car they were driving before stays a world car / their private copy goes away
		if (r.car && r.car != car)
		{
			if (S::IS_CHAR_IN_CAR(r.ped, r.car)) S::WARP_CHAR_FROM_CAR_TO_COORD(r.ped, s.pos.x, s.pos.y, s.pos.z + 1.f);
			if (r.carShared) { if (S::DOES_VEHICLE_EXIST(r.car)) S::LOCK_CAR_DOORS(r.car, 1); }
			else if (S::DOES_VEHICLE_EXIST(r.car)) { EmptyCarForDelete(r.car); g_pc.deletes++, S::DELETE_CAR(&r.car); }
			r.car = 0; r.carModel = 0; r.carShared = false;
		}
		r.what = "passenger";
		if (!car || !S::DOES_VEHICLE_EXIST(car)) return;
		if (st.flags & SF_EXITING)
		{
			if (!r.leaveTasked && S::IS_CHAR_IN_CAR(r.ped, car)) { S::TASK_LEAVE_CAR(r.ped, car); r.leaveTasked = true; r.leaveTaskMs = now; }
			r.what = "getting out";
			return;
		}
		r.leaveTasked = false; r.leftCarMs = 0;
		if (S::IS_CHAR_IN_CAR(r.ped, car)) return;
		Vehicle using_ = 0; S::GET_CAR_CHAR_IS_USING(r.ped, &using_);
		if (using_ == car && now - r.enterStart < 6000.0) { r.what = "getting in"; return; } // enter animation still playing
		if (S::IS_CHAR_IN_ANY_CAR(r.ped)) S::WARP_CHAR_FROM_CAR_TO_COORD(r.ped, s.pos.x, s.pos.y, s.pos.z + 1.f);
		S::WARP_CHAR_INTO_CAR_AS_PASSENGER(r.ped, car, (unsigned)st.seat);
		r.moveState = -1;
	}

	// ------------------------------------------------------------ getting in / out (animations for the others)
	// ours: report when we start getting into a car (and which) or start getting out
	static void CaptureCarTransitions(PlayerState& st, Ped me)
	{
		st.enterPlayer = kNoPlayer; st.enterSeat = -1; st.enterNetId = 0;
		bool gettingIn = S::IS_CHAR_GETTING_IN_TO_A_CAR(me);
		if (S::IS_CHAR_IN_ANY_CAR(me))
		{
			Vehicle car = 0; S::STORE_CAR_CHAR_IS_IN_NO_SAVE(me, &car);
			if (car) st.carNetId = WorldIdOfCar(car);
			if (!gettingIn && !S::IS_CHAR_SITTING_IN_ANY_CAR(me)) st.flags |= SF_EXITING;
		}
		if (!gettingIn) return;
		Vehicle car = 0; S::GET_CAR_CHAR_IS_USING(me, &car);
		if (!car) return;
		st.flags |= SF_ENTERING;
		st.enterNetId = WorldIdOfCar(car);
		if (!st.enterNetId)
			for (int i = 0; i < 256; i++) if (g_remotes[i].active && g_remotes[i].car == car) { st.enterPlayer = (uint8_t)i; break; }
		st.enterSeat = (car == g_passengerUnlockCar) ? (int8_t)g_passengerSeat : (int8_t)-1;
	}

	// theirs: play the enter (or jack) animation on our copy of that car
	static bool ApplyEntering(Remote& r, const Sample& s, double now)
	{
		const PlayerState& st = *s.latest;
		Vehicle car = 0;
		if (st.enterPlayer != kNoPlayer)
		{
			if (st.enterPlayer == NetGetStats().myId) { if (S::IS_CHAR_IN_ANY_CAR(g_me)) S::STORE_CAR_CHAR_IS_IN_NO_SAVE(g_me, &car); }
			else if (g_remotes[st.enterPlayer].active) car = g_remotes[st.enterPlayer].car;
		}
		else car = ResolveWorldCar(st.enterNetId);
		if (!car || !S::DOES_VEHICLE_EXIST(car)) return false;
		r.what = "getting in";
		if (S::IS_CHAR_IN_CAR(r.ped, car)) return true;
		Vehicle using_ = 0; S::GET_CAR_CHAR_IS_USING(r.ped, &using_);
		if (r.enterCar == car && (using_ == car || now - r.enterStart < 1500.0)) return true;
		float x, y, z; S::GET_CHAR_COORDINATES(r.ped, &x, &y, &z);
		float cx, cy, cz; S::GET_CAR_COORDINATES(car, &cx, &cy, &cz);
		if ((V3(cx, cy, cz) - V3(x, y, z)).Len() > 10.f) S::SET_CHAR_COORDINATES_NO_OFFSET(r.ped, s.pos.x, s.pos.y, s.pos.z);
		if (st.enterSeat >= 0)
		{
			S::LOCK_CAR_DOORS(car, 1); // a player's car is locked against jacking; riding along is fine
			S::TASK_ENTER_CAR_AS_PASSENGER(r.ped, car, 8000, (unsigned)st.enterSeat);
		}
		else S::TASK_ENTER_CAR_AS_DRIVER(r.ped, car, 8000);
		r.enterCar = car; r.enterStart = now; r.moveState = -1; r.inCombat = false;
		return true;
	}

	// ------------------------------------------------------------ car damage
	// Our player shot / blew up a copied car: report it, restore the copy (the owner decides what happens).
	static void CheckProxyCarHits()
	{
		CPed* mePtr = CPools::ms_pPedPool->GetAt(g_me);
		for (auto& kv : g_proxies)
		{
			Proxy& p = kv.second;
			if (p.kind != EK_CAR || !p.car || p.killed || !p.carBaseHealth || !S::DOES_VEHICLE_EXIST(p.car)) continue;
			if (S::IS_CHAR_IN_CAR(g_me, p.car)) continue;
			unsigned int hp = 0; S::GET_CAR_HEALTH(p.car, &hp);
			if (hp >= p.carBaseHealth) continue;
			CVehicle* veh = CPools::ms_pVehiclePool->GetAt(p.car);
			CEntity* who = veh ? veh->m_pLastDamageEntity : nullptr;
			// rams are left to physics: the owner's game sees our car hit its real one by itself
			bool ourBlast = veh && veh->m_pMatrix && NearOwnBlast(V3(veh->m_pMatrix->pos.x, veh->m_pMatrix->pos.y, veh->m_pMatrix->pos.z)); // its owner's game blows it up itself
			if (who && who == (CEntity*)mePtr && !ourBlast)
			{
				HitPacket h{};
				h.destId = (uint8_t)(kv.first >> 24); h.victimIsPlayer = 0; h.victimNetId = kv.first;
				unsigned int dmg = p.carBaseHealth - hp;
				h.amount = (uint16_t)(dmg > 65535 ? 65535 : dmg);
				h.weapon = veh ? (uint32_t)veh->m_nLastDamageWeapon : 0;
				h.attackerPlayer = NetGetStats().myId;
				NetSendHit(h);
				Log("hit -> player %d car %08X: %u dmg (weapon %u)", h.destId, kv.first, dmg, h.weapon);
			}
			S::SET_CAR_HEALTH(p.car, p.carBaseHealth);
			S::SET_PETROL_TANK_HEALTH(p.car, 1000.f);
			S::SET_ENGINE_HEALTH(p.car, 1000.f);
			S::CLEAR_CAR_LAST_WEAPON_DAMAGE(p.car);
		}
	}

	// owner side: a hit on one of our cars
	static bool ApplyCarHit(const HitPacket& hp)
	{
		for (auto& kv : g_ownedCars)
		{
			if (kv.second.netId != hp.victimNetId) continue;
			Vehicle v = kv.first;
			if (!S::DOES_VEHICLE_EXIST(v) || S::IS_CAR_DEAD(v)) return true;
			unsigned int cur = 0; S::GET_CAR_HEALTH(v, &cur);
			int left = (int)cur - (int)hp.amount;
			bool explosive = hp.amount >= 400; // rockets, grenades, sticky bombs
			if (left <= 0 || explosive) S::EXPLODE_CAR(v, true, false);
			else S::SET_CAR_HEALTH(v, (unsigned)left);
			Log("car %08X hit by player %d: %u dmg -> %d", hp.victimNetId, hp.fromId, hp.amount, left);
			return true;
		}
		return false;
	}

	// ------------------------------------------------------------ per frame
	static void UpdateVehicles(double now)
	{
		if (!NetIsMultiplayer() || !g_me) return;
		WHERE("UpdateTakeover"); UpdateTakeover(now);
		WHERE("UpdatePassengerKey"); UpdatePassengerKey(now);
		WHERE("CheckProxyCarHits"); CheckProxyCarHits();
	}
}
