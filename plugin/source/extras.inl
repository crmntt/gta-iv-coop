// Things that happen in the world besides characters and cars. Included into dllmain.cpp after appearance.inl.
//
//  - Thrown grenades, molotovs and rockets: the thrower's game sends where the projectile flies (the others show a
//    look-alike flying along) and where it went off; every game then makes the same explosion. Each game's
//    explosion hurts its own real characters and cars, so hits our own explosion does to copies aren't reported.
//  - Dropped weapons: characters don't drop their weapon by themselves any more. When one of our characters dies,
//    we put a weapon pickup where it fell and tell everyone; all games show the same pickup, and whoever picks it
//    up removes it everywhere.
//  - Knocked-over objects (lamp posts, boxes, barriers, hydrants...): the game whose player is closest sends where
//    a moving object is; the others move theirs (same model, same original spot) to match.
namespace coop
{
	enum EventKind : uint8_t { EV_PROJ = 1, EV_BLAST = 2, EV_PICKUP_ADD = 3, EV_PICKUP_GONE = 4, EV_OBJ = 5 };
	enum ProjType : uint8_t { PT_GRENADE = 0, PT_MOLOTOV = 1, PT_ROCKET = 2, PT_COUNT = 3 };
#pragma pack(push, 1)
	struct EvProj { uint8_t kind; uint8_t type; uint16_t pad; uint32_t id; float pos[3], vel[3]; };
	struct EvBlast { uint8_t kind; uint8_t type; uint16_t pad; uint32_t id; float pos[3]; };
	struct EvPickup { uint8_t kind; uint8_t pad; uint16_t ammo; uint32_t id; uint32_t model; float pos[3]; };
	struct EvPickupGone { uint8_t kind; uint8_t pad[3]; uint32_t id; };
	struct EvObj { uint8_t kind; uint8_t atRest; uint16_t pad; uint32_t model; float origin[3], pos[3], rot[9]; }; // rot: the object's right / forward / up axes
#pragma pack(pop)
	static int EventSize(uint8_t kind)
	{
		switch (kind)
		{
		case EV_PROJ: return sizeof(EvProj);
		case EV_BLAST: return sizeof(EvBlast);
		case EV_PICKUP_ADD: return sizeof(EvPickup);
		case EV_PICKUP_GONE: return sizeof(EvPickupGone);
		case EV_OBJ: return sizeof(EvObj);
		}
		return 0;
	}

	// ------------------------------------------------------------ sending (batched into world-sized packets)
	static std::vector<uint8_t> g_evBuf;
	static int g_evCount = 0;
	struct EvRepeat { std::vector<uint8_t> ev; double at; };
	static std::vector<EvRepeat> g_evRepeat; // important events go out a second time (UDP may drop one)

	static void EvFlush()
	{
		if (!g_evCount) return;
		std::vector<uint8_t> pkt(sizeof(WorldHeader) + g_evBuf.size());
		auto* wh = (WorldHeader*)pkt.data(); wh->h.type = PKT_EVENT; wh->count = (uint8_t)g_evCount; wh->timeMs = (uint32_t)NowMs();
		std::memcpy(pkt.data() + sizeof(WorldHeader), g_evBuf.data(), g_evBuf.size());
		NetSendWorld(pkt.data(), (int)pkt.size());
		g_evBuf.clear(); g_evCount = 0;
	}
	static void EvSend(const void* ev, int len, bool repeat = false)
	{
		if (!NetIsMultiplayer()) return;
		if ((int)(sizeof(WorldHeader) + g_evBuf.size()) + len > kMaxWorldPacket || g_evCount >= 250) EvFlush();
		const uint8_t* b = (const uint8_t*)ev;
		g_evBuf.insert(g_evBuf.end(), b, b + len); g_evCount++;
		if (repeat) g_evRepeat.push_back({ std::vector<uint8_t>(b, b + len), NowMs() + 120.0 });
	}

	static uint32_t g_evSerial = 0;
	static uint32_t NewEventId() { return (uint32_t(NetGetStats().myId) << 24) | (++g_evSerial & 0xFFFFFF); }

	static uint32_t ModelHashOf(CEntity* e)
	{
		if (!e || e->m_nModelIndex < 0) return 0;
		CBaseModelInfo* mi = CModelInfo::ms_modelInfoPtrs[e->m_nModelIndex];
		return mi ? mi->m_nHash : 0;
	}
	static V3 EntityPos(CEntity* e) { return e && e->m_pMatrix ? V3(e->m_pMatrix->pos.x, e->m_pMatrix->pos.y, e->m_pMatrix->pos.z) : V3(); }

	// characters that are copies of someone else's (thrown things near them are theirs, not ours)
	static bool NearCopy(const V3& p, float radius)
	{
		for (int i = 0; i < 256; i++)
		{
			const Remote& r = g_remotes[i];
			if (!r.active || r.interp.Empty()) continue;
			const PlayerState& st = r.interp.Newest();
			if ((V3(st.pos[0], st.pos[1], st.pos[2]) - p).Len() < radius) return true;
		}
		for (auto& kv : g_proxies)
		{
			const Proxy& px = kv.second;
			if (px.kind != EK_PED) continue;
			if ((V3(px.last.pos[0], px.last.pos[1], px.last.pos[2]) - p).Len() < radius) return true;
		}
		return false;
	}

	// any character within r (a grenade in a hand / a rocket in a launcher sits right next to its holder)
	static bool NearAnyPed(const V3& p, float r)
	{
		for (CPed* ped : CPools::ms_pPedPool) if (ped && ped->m_pMatrix && (EntityPos(ped) - p).Len() < r) return true;
		return false;
	}

	// ------------------------------------------------------------ projectiles and explosions
	static uint32_t g_projModel[PT_COUNT];
	static int g_blastType[PT_COUNT] = { 0, 1, 2 };
	static std::unordered_set<int> g_ourObjects; // objects we made (look-alikes): never sent
	static std::unordered_set<CObject*> g_ourObjectPtrs;
	static std::unordered_set<uint32_t> g_weaponModels; // weapons lying around / in hands: not "knocked-over objects"

	static void InitProjectiles()
	{
		static bool done = false;
		if (done) return;
		done = true;
		g_projModel[PT_GRENADE] = (uint32_t)S::GET_HASH_KEY("w_grenade");
		g_projModel[PT_MOLOTOV] = (uint32_t)S::GET_HASH_KEY("w_molotov");
		g_projModel[PT_ROCKET] = (uint32_t)S::GET_HASH_KEY("cj_rpg_rocket");
		for (unsigned w = 1; w < 21; w++) { unsigned int m = 0; S::GET_WEAPONTYPE_MODEL(w, &m); if (m) g_weaponModels.insert(m); }
		// explosion kinds: the one whose weapon is the grenade / molotov / rocket (weapon types 4, 5, 6 / 18)
		const uint32_t want[PT_COUNT][2] = { { 4, 4 }, { 5, 5 }, { 6, 18 } };
		for (int t = 0; t < PT_COUNT; t++)
			for (int i = 0; i < 25; i++)
			{
				const tExplosionInfo& e = CExplosion::ms_ExplosionInfo[i];
				if (e.m_nWeaponType == want[t][0] || e.m_nWeaponType == want[t][1]) { g_blastType[t] = i; break; }
			}
		Log("extras: explosion kinds grenade %d, molotov %d, rocket %d", g_blastType[0], g_blastType[1], g_blastType[2]);
	}
	static int ProjTypeOf(uint32_t hash) { for (int t = 0; t < PT_COUNT; t++) if (hash && hash == g_projModel[t]) return t; return -1; }

	struct FakeProj { Scripting::Object obj = 0; uint8_t type = 0; V3 pos, vel; double recv = 0; };
	static std::unordered_map<uint32_t, FakeProj> g_fakeProj;

	struct OwnProj { uint32_t id; uint8_t type; V3 pos, vel; double lastSend, lastSeen; bool theirs; bool flying; int frames; };
	static std::unordered_map<CObject*, OwnProj> g_ownProj;

	static void Blast(uint8_t type, const V3& p)
	{
		if (type >= PT_COUNT) return;
		S::ADD_EXPLOSION(p.x, p.y, p.z, g_blastType[type], 8.f, true, false, 1.f);
	}

	static void ScanOwnProjectiles(double now)
	{
		std::unordered_set<CObject*> alive;
		for (CObject* o : CPools::ms_pObjectPool)
		{
			if (!o) continue;
			int t = ProjTypeOf(ModelHashOf(o));
			if (t < 0) continue;
			int h = (int)CPools::ms_pObjectPool->GetIndex(o);
			if (g_ourObjects.count(h) || g_ourObjectPtrs.count(o)) continue;
			V3 pos = EntityPos(o);
			bool lookAlike = false; // ours flying along for someone else (whatever handle the game gave it)
			for (auto& kv : g_fakeProj) if (kv.second.obj && (kv.second.pos - pos).Len() < 4.f) lookAlike = true;
			if (lookAlike && !g_ownProj.count(o)) continue;
			alive.insert(o);
			auto it = g_ownProj.find(o);
			if (it == g_ownProj.end())
			{
				// thrown by a copy (their game sends it) or by us / our characters
				bool theirs = NearCopy(pos, 3.f);
				it = g_ownProj.emplace(o, OwnProj{ NewEventId(), (uint8_t)t, pos, V3(), 0, now, theirs, false, 0 }).first;
			}
			OwnProj& p = it->second;
			double dt = (now - p.lastSeen) / 1000.0;
			if (dt > 0.001) p.vel = (pos - p.pos) * (float)(1.0 / dt);
			p.pos = pos; p.lastSeen = now;
			// the grenade in a hand / the rocket loaded in the launcher is the same object: only a flying one counts
			p.frames++;
			if (!p.flying && dt > 0.001 && p.frames >= 3 && p.vel.Len() > 6.f && p.vel.Len() < 250.f && !NearAnyPed(pos, 1.5f))
			{
				p.flying = true;
				p.theirs = p.theirs || NearCopy(pos, 3.f);
				if (!p.theirs) Log("extras: %s thrown here (%08X)", t == PT_GRENADE ? "grenade" : t == PT_MOLOTOV ? "molotov" : "rocket", p.id);
			}
			if (p.flying && !p.theirs && now - p.lastSend >= 50.0)
			{
				p.lastSend = now;
				EvProj e{ EV_PROJ, p.type, 0, p.id, { pos.x, pos.y, pos.z }, { p.vel.x, p.vel.y, p.vel.z } };
				EvSend(&e, sizeof e);
			}
		}
		// gone from the pool: it went off where it was last
		for (auto it = g_ownProj.begin(); it != g_ownProj.end();)
		{
			if (alive.count(it->first)) { ++it; continue; }
			const OwnProj& p = it->second;
			if (!p.theirs && p.flying)
			{
				EvBlast b{ EV_BLAST, p.type, 0, p.id, { p.pos.x, p.pos.y, p.pos.z } };
				EvSend(&b, sizeof b, true);
				g_ownBlasts.push_back({ p.pos, now + 2500.0 });
				Log("extras: our %s went off at %.1f %.1f %.1f", p.type == PT_GRENADE ? "grenade" : p.type == PT_MOLOTOV ? "molotov" : "rocket", p.pos.x, p.pos.y, p.pos.z);
			}
			it = g_ownProj.erase(it);
		}
		if (g_ownBlasts.size() > 16) g_ownBlasts.erase(g_ownBlasts.begin(), g_ownBlasts.begin() + 8);
	}

	// someone else's projectile: a look-alike flying along (no collision), then the explosion (g_fakeProj, above)
	static std::unordered_set<uint32_t> g_blastSeen;

	static void DropFake(FakeProj& f)
	{
		if (f.obj && S::DOES_OBJECT_EXIST(f.obj)) { g_ourObjects.erase((int)f.obj); if (CObject* po = CPools::ms_pObjectPool->GetAt(f.obj)) g_ourObjectPtrs.erase(po); S::DELETE_OBJECT(&f.obj); }
		f.obj = 0;
	}
	static void OnProj(const EvProj& e, double now)
	{
		if (e.type >= PT_COUNT || g_blastSeen.count(e.id)) return;
		FakeProj& f = g_fakeProj[e.id];
		f.type = e.type; f.pos = V3(e.pos[0], e.pos[1], e.pos[2]); f.vel = V3(e.vel[0], e.vel[1], e.vel[2]); f.recv = now;
	}
	static void OnBlast(const EvBlast& e)
	{
		if (g_blastSeen.count(e.id)) return;
		if (g_blastSeen.size() > 2000) g_blastSeen.clear();
		g_blastSeen.insert(e.id);
		auto it = g_fakeProj.find(e.id);
		if (it != g_fakeProj.end()) { DropFake(it->second); g_fakeProj.erase(it); }
		Blast(e.type, V3(e.pos[0], e.pos[1], e.pos[2]));
		Log("extras: player %d's %s went off at %.1f %.1f %.1f", (int)(e.id >> 24), e.type == PT_GRENADE ? "grenade" : e.type == PT_MOLOTOV ? "molotov" : "rocket", e.pos[0], e.pos[1], e.pos[2]);
	}
	static void UpdateFakeProjectiles(double now)
	{
		for (auto it = g_fakeProj.begin(); it != g_fakeProj.end();)
		{
			FakeProj& f = it->second;
			if (now - f.recv > 3000.0) { DropFake(f); it = g_fakeProj.erase(it); continue; } // never heard of again
			uint32_t model = g_projModel[f.type];
			if (!f.obj)
			{
				if (RequestModel(model))
				{
					S::CREATE_OBJECT_NO_OFFSET(model, f.pos.x, f.pos.y, f.pos.z, &f.obj, true);
					if (f.obj) { g_ourObjects.insert((int)f.obj); if (CObject* po = CPools::ms_pObjectPool->GetAt(f.obj)) g_ourObjectPtrs.insert(po); S::SET_OBJECT_COLLISION(f.obj, false); S::FREEZE_OBJECT_POSITION(f.obj, true); }
				}
			}
			if (f.obj && S::DOES_OBJECT_EXIST(f.obj))
			{
				float ahead = (float)(std::min)(now - f.recv, 150.0) / 1000.f;
				V3 p = f.pos + f.vel * ahead;
				S::SET_OBJECT_COORDINATES(f.obj, p.x, p.y, p.z);
			}
			++it;
		}
	}

	// ------------------------------------------------------------ dropped weapons
	// pickup type for a weapon lying on the ground (the kind dead characters drop; set with "pickuptype" to try others)
	static unsigned g_pickupType = 3;
	struct NetPickup { Scripting::Pickup pk = 0; uint32_t model = 0; uint16_t ammo = 0; V3 pos; double made = 0, lastAnnounce = 0; bool ours = false; };
	static std::unordered_map<uint32_t, NetPickup> g_netPickups;
	static std::unordered_set<uint32_t> g_pickupGone;
	struct DropWatch { uint32_t weapon = 0, ammo = 0; bool dropped = false; void* ptr = nullptr; };
	static std::unordered_map<int, DropWatch> g_dropWatch;

	static bool MakePickup(NetPickup& n)
	{
		if (!CanCopyObjectModel(n.model) || !RequestModel(n.model)) return false; // only a real object model makes a pickup
		S::CREATE_PICKUP_WITH_AMMO(n.model, g_pickupType, n.ammo, n.pos.x, n.pos.y, n.pos.z, &n.pk);
		return n.pk != 0;
	}
	static void AnnouncePickup(uint32_t id, const NetPickup& n)
	{
		EvPickup e{ EV_PICKUP_ADD, 0, n.ammo, id, n.model, { n.pos.x, n.pos.y, n.pos.z } };
		EvSend(&e, sizeof e);
	}
	static void PickupGone(uint32_t id, const char* why)
	{
		auto it = g_netPickups.find(id);
		if (it != g_netPickups.end())
		{
			if (it->second.pk && S::DOES_PICKUP_EXIST(it->second.pk)) S::REMOVE_PICKUP(it->second.pk);
			g_netPickups.erase(it);
			Log("extras: dropped weapon %08X gone (%s)", id, why);
		}
		if (g_pickupGone.size() > 4000) g_pickupGone.clear();
		g_pickupGone.insert(id);
	}

	static void UpdateDrops(double now)
	{
		static double lastScan = 0;
		if (now - lastScan < 200.0) return;
		lastScan = now;
		// our characters: no drop of their own; remember what they carry, and drop it for everyone when they die
		for (auto& kv : g_ownedPeds)
		{
			int h = kv.first;
			Ped p = h;
			DropWatch& w = g_dropWatch[h];
			if (w.ptr != kv.second.ptr) { w = DropWatch{}; w.ptr = kv.second.ptr; if (S::DOES_CHAR_EXIST(p)) S::SET_CHAR_DROPS_WEAPONS_WHEN_DEAD(p, false); }
			if (!S::DOES_CHAR_EXIST(p) || w.dropped) continue;
			if (!S::IS_CHAR_DEAD(p))
			{
				unsigned int wep = 0; S::GET_CURRENT_CHAR_WEAPON(p, &wep);
				if (wep) { w.weapon = wep; unsigned int a = 0; S::GET_AMMO_IN_CHAR_WEAPON(p, wep, &a); w.ammo = a; }
				continue;
			}
			w.dropped = true;
			if (!w.weapon) continue;
			NetPickup n;
			unsigned int model = 0; S::GET_WEAPONTYPE_MODEL(w.weapon, &model);
			if (!model) continue;
			S::GET_DEAD_CHAR_PICKUP_COORDS(p, &n.pos.x, &n.pos.y, &n.pos.z);
			n.model = model; n.ammo = (uint16_t)(w.ammo ? (std::min)(w.ammo, 500u) : 30u); n.made = now; n.ours = true;
			uint32_t id = NewEventId();
			if (!MakePickup(n)) { Log("extras: couldn't put down weapon %u (model not loaded)", w.weapon); continue; }
			g_netPickups[id] = n;
			AnnouncePickup(id, n); g_netPickups[id].lastAnnounce = now;
			Log("extras: character dropped weapon %u -> pickup %08X", w.weapon, id);
		}
		for (auto it = g_dropWatch.begin(); it != g_dropWatch.end();) it = g_ownedPeds.count(it->first) ? std::next(it) : g_dropWatch.erase(it);

		// every shared pickup: picked up here -> gone everywhere; ours: re-announce now and then (late joiners), expire
		std::vector<std::pair<uint32_t, const char*>> gone;
		for (auto& kv : g_netPickups)
		{
			NetPickup& n = kv.second;
			if (!n.pk) { if (now - n.made > 10000.0) gone.push_back({ kv.first, "never appeared here" }); else MakePickup(n); continue; }
			if (S::HAS_PICKUP_BEEN_COLLECTED(n.pk) || !S::DOES_PICKUP_EXIST(n.pk)) { gone.push_back({ kv.first, "picked up here" }); continue; }
			if (n.ours && now - n.made > 60000.0) { gone.push_back({ kv.first, "lay there a minute" }); continue; }
			if (n.ours && now - n.lastAnnounce > 5000.0) { n.lastAnnounce = now; AnnouncePickup(kv.first, n); }
		}
		for (auto& g : gone)
		{
			EvPickupGone e{ EV_PICKUP_GONE, {}, g.first };
			EvSend(&e, sizeof e, true);
			PickupGone(g.first, g.second);
		}
	}
	static void OnPickupAdd(const EvPickup& e, double now)
	{
		if (g_pickupGone.count(e.id) || g_netPickups.count(e.id)) return;
		NetPickup n; n.model = e.model; n.ammo = e.ammo; n.pos = V3(e.pos[0], e.pos[1], e.pos[2]); n.made = now;
		MakePickup(n); // tried again every scan until the model is loaded
		g_netPickups[e.id] = n;
		Log("extras: player %d's dropped weapon %08X here too", (int)(e.id >> 24), e.id);
	}

	// ------------------------------------------------------------ knocked-over objects
	struct ObjTrack { uint32_t model = 0; V3 origin, last; double movedAt = 0, lastSend = 0, remoteAt = 0; int restSends = 0; };
	static std::unordered_map<CObject*, ObjTrack> g_objTrack;

	static void UpdateObjects(double now, const V3& myPos)
	{
		static double lastScan = 0;
		if (now - lastScan < 100.0) return;
		lastScan = now;
		if (g_objTrack.size() > 6000) g_objTrack.clear();
		// where the other players are (an object near them is theirs to send)
		std::vector<V3> others;
		for (int i = 0; i < 256; i++)
		{
			const Remote& r = g_remotes[i];
			if (r.active && !r.interp.Empty()) { const PlayerState& st = r.interp.Newest(); others.push_back(V3(st.pos[0], st.pos[1], st.pos[2])); }
		}
		for (CObject* o : CPools::ms_pObjectPool)
		{
			if (!o) continue;
			uint32_t model = ModelHashOf(o);
			if (!model || ProjTypeOf(model) >= 0) continue;
			V3 pos = EntityPos(o);
			ObjTrack& t = g_objTrack[o];
			if (t.model != model) { t = ObjTrack{}; t.model = model; t.origin = pos; t.last = pos; continue; } // new (or slot reused): where it stands
			bool moving = (pos - t.last).Len() > 0.03f;
			t.last = pos;
			if (moving) t.movedAt = now;
			if (!t.movedAt || now - t.remoteAt < 2500.0) continue;    // never moved / we're copying someone else's
			bool atRest = now - t.movedAt > 600.0;
			if (atRest && t.restSends >= 2) continue;
			// ours to send: near our player, and nobody else is closer
			float mine = (pos - myPos).Len();
			if (mine > 60.f) continue;
			bool closer = false; for (auto& q : others) if ((pos - q).Len() < mine) closer = true;
			if (closer) continue;
			int h = (int)CPools::ms_pObjectPool->GetIndex(o);
			if (g_ourObjects.count(h) || g_ourObjectPtrs.count(o) || g_weaponModels.count(model)) continue; // weapons / things carried move with their holder
			if (!atRest) t.restSends = 0;
			if (!atRest && now - t.lastSend < 100.0) continue;
			t.lastSend = now;
			if (atRest) t.restSends++;
			EvObj e{ EV_OBJ, (uint8_t)(atRest ? 1 : 0), 0, model, { t.origin.x, t.origin.y, t.origin.z }, { pos.x, pos.y, pos.z }, {} };
			const CMatrix& m = *o->m_pMatrix;
			const CVector_pad* axes[3] = { &m.right, &m.up, &m.at };
			for (int k = 0; k < 3; k++) { e.rot[k * 3] = axes[k]->x; e.rot[k * 3 + 1] = axes[k]->y; e.rot[k * 3 + 2] = axes[k]->z; }
			EvSend(&e, sizeof e);
		}
	}
	static void OnObj(const EvObj& e, double now)
	{
		V3 origin(e.origin[0], e.origin[1], e.origin[2]);
		CObject* best = nullptr; float bestD = 1.5f;
		for (auto& kv : g_objTrack)
		{
			if (kv.second.model != e.model) continue;
			float d = (kv.second.origin - origin).Len();
			if (d < bestD) { bestD = d; best = kv.first; }
		}
		if (!best) return; // not here (not streamed in, or a broken-off piece only their game has)
		// still in the pool as the same thing?
		bool there = false;
		for (CObject* o : CPools::ms_pObjectPool) if (o == best) { there = true; break; }
		if (!there || !best->m_pMatrix || ModelHashOf(best) != e.model) { g_objTrack.erase(best); return; }
		ObjTrack& t = g_objTrack[best];
		t.remoteAt = now;
		CMatrix m = *best->m_pMatrix;
		CVector_pad* axes[3] = { &m.right, &m.up, &m.at };
		for (int k = 0; k < 3; k++) { axes[k]->x = e.rot[k * 3]; axes[k]->y = e.rot[k * 3 + 1]; axes[k]->z = e.rot[k * 3 + 2]; }
		m.pos.x = e.pos[0]; m.pos.y = e.pos[1]; m.pos.z = e.pos[2];
		best->Teleport(&m, false, true);
		t.last = V3(e.pos[0], e.pos[1], e.pos[2]);
	}

	// ------------------------------------------------------------ receiving
	static void OnEventPacket(const uint8_t* data, int len)
	{
		auto* wh = (const WorldHeader*)data;
		if (wh->ownerId == NetGetStats().myId) return;
		InitProjectiles();
		WHERE("extras: receiving");
		double now = NowMs();
		const uint8_t* p = data + sizeof(WorldHeader);
		const uint8_t* end = data + len;
		for (int i = 0; i < wh->count && p < end; i++)
		{
			int sz = EventSize(*p);
			if (!sz || p + sz > end) break;
			switch (*p)
			{
			case EV_PROJ: { EvProj e; std::memcpy(&e, p, sizeof e); OnProj(e, now); break; }
			case EV_BLAST: { EvBlast e; std::memcpy(&e, p, sizeof e); OnBlast(e); break; }
			case EV_PICKUP_ADD: { EvPickup e; std::memcpy(&e, p, sizeof e); OnPickupAdd(e, now); break; }
			case EV_PICKUP_GONE: { EvPickupGone e; std::memcpy(&e, p, sizeof e); PickupGone(e.id, "picked up by another player"); break; }
			case EV_OBJ: { EvObj e; std::memcpy(&e, p, sizeof e); OnObj(e, now); break; }
			}
			p += sz;
		}
	}

	static void ResetExtras()
	{
		for (auto& kv : g_fakeProj) DropFake(kv.second);
		g_fakeProj.clear();
		for (auto& kv : g_netPickups) if (!kv.second.ours && kv.second.pk && S::DOES_PICKUP_EXIST(kv.second.pk)) S::REMOVE_PICKUP(kv.second.pk);
		g_netPickups.clear(); g_ownProj.clear(); g_evRepeat.clear(); g_evBuf.clear(); g_evCount = 0;
	}

	// ------------------------------------------------------------ per frame
	struct FakeTest { uint32_t id; uint8_t type; V3 pos, vel; double start; };
	static FakeTest g_fakeTest{}; // "fakeproj" test command: a projectile as if another player threw it

	static void UpdateExtras(double now, Ped me)
	{
		if (g_fakeTest.id)
		{
			double t = (now - g_fakeTest.start) / 1000.0;
			V3 p = g_fakeTest.pos + g_fakeTest.vel * (float)t;
			if (t < 1.0) { EvProj e{ EV_PROJ, g_fakeTest.type, 0, g_fakeTest.id, { p.x, p.y, p.z }, { g_fakeTest.vel.x, g_fakeTest.vel.y, g_fakeTest.vel.z } }; OnProj(e, now); }
			else { EvBlast b{ EV_BLAST, g_fakeTest.type, 0, g_fakeTest.id, { p.x, p.y, p.z } }; OnBlast(b); g_fakeTest.id = 0; }
			UpdateFakeProjectiles(now);
		}
		static bool wasMulti = false;
		bool multi = NetIsMultiplayer() && (g_cfg.net.mode == NetMode::Host ? NetGetStats().connectedPlayers > 0 : NetGetStats().joined);
		if (!multi) { if (wasMulti) ResetExtras(); wasMulti = false; return; }
		wasMulti = true;
		InitProjectiles();
		// fetched again: the player's character is swapped for the multiplayer one on joining (appearance.inl, just
		// before this), and the handle from the start of the frame is gone by now
		Ped self = 0; S::GET_PLAYER_CHAR(S::CONVERT_INT_TO_PLAYERINDEX(S::GET_PLAYER_ID()), &self); (void)me;
		if (!self || !S::DOES_CHAR_EXIST(self)) return;
		float x, y, z; S::GET_CHAR_COORDINATES(self, &x, &y, &z);
		WHERE("extras: projectiles"); ScanOwnProjectiles(now);
		WHERE("extras: look-alikes"); UpdateFakeProjectiles(now);
		WHERE("extras: dropped weapons"); UpdateDrops(now);
		WHERE("extras: objects"); UpdateObjects(now, V3(x, y, z));
		WHERE("extras");
		for (auto it = g_evRepeat.begin(); it != g_evRepeat.end();)
		{
			if (now < it->at) { ++it; continue; }
			EvSend(it->ev.data(), (int)it->ev.size());
			it = g_evRepeat.erase(it);
		}
		EvFlush();
	}
}
