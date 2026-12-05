// Step 2b: combat between games. Included into dllmain.cpp after world.inl.
//
// Rule: copies ("puppets": other players' Nikos and copied NPCs) can never hurt real characters.
//   - All puppets are in relationship group kPuppetGroup; the local player, our own NPCs and the puppets
//     themselves are "not damaged by" that group. So a puppet's punches/bullets are only visual.
//   - Puppets themselves CAN be hurt. Every frame we compare each puppet's health to the level we keep it
//     at; a drop caused by our player (or by one of our own NPCs) becomes a HitPacket to the puppet's owner,
//     and the puppet's health is restored. The owner applies the damage to the real character, which then
//     dies/reacts in the normal game way, and that result streams back to everyone.
//   - Animations: players send weapon / aim point / shot counter / melee target; NPCs send who they fight.
namespace coop
{
	constexpr int kPuppetGroup = 25;            // RELATIONSHIP_GROUP mission 8: rarely used by story scripts
	constexpr unsigned int kPuppetHealth = 1000;
	constexpr uint32_t kWeaponCarBump = 0xC0B0; // HitPacket.weapon: our car touched them, no damage on our copy

	struct NpcFight { uint8_t player; double until; };
	static std::unordered_map<int, NpcFight> g_npcFights; // our real NPC handle -> player it's fighting
	static bool ApplyCarHit(const HitPacket& hp); // vehicles.inl
	static double g_lastProtect = 0;

	// ------------------------------------------------------------ setup
	static void SetupPuppet(Remote& r)
	{
		Ped p = r.ped;
		S::SET_CHAR_INVINCIBLE(p, false);
		S::SET_CHAR_PROOFS(p, false, true, false, false, false); // no fall damage; bullets/melee/explosions count
		S::SET_CHAR_RELATIONSHIP_GROUP(p, kPuppetGroup);
		S::SET_CHAR_NOT_DAMAGED_BY_RELATIONSHIP_GROUP(p, kPuppetGroup, true);
		S::SET_CHAR_WILL_USE_CARS_IN_COMBAT(p, false); // a combat task must never make a copy jack a car
		S::SET_CHAR_WILL_DO_DRIVEBYS(p, false);
		S::SET_CHAR_HEALTH(p, kPuppetHealth);
		unsigned int hp = 0; S::GET_CHAR_HEALTH(p, &hp);
		r.baseHealth = hp; // may be clamped by the game; whatever it is, that's our baseline
		r.weapon = 0; r.shotInit = false; r.inCombat = false; r.healthPeak = 0; r.aimTarget = 0;
	}

	// A copied NPC also takes the other copies' bullets (a remote player's copy shooting it, copies shooting each
	// other): only for the look - the hit reaction / ragdoll plays here, the health comes back (CheckPuppetHit only
	// reports hits by our own player) and the real one's owner decides who dies.
	static void SetupNpcCopy(Remote& r)
	{
		SetupPuppet(r);
		S::SET_CHAR_NOT_DAMAGED_BY_RELATIONSHIP_GROUP(r.ped, kPuppetGroup, false);
	}

	static void ProtectRealPed(Ped p)
	{
		S::SET_CHAR_NOT_DAMAGED_BY_RELATIONSHIP_GROUP(p, kPuppetGroup, true);
	}

	// ------------------------------------------------------------ handles <-> network ids
	static Ped PedForTarget(uint32_t netId, uint8_t player)
	{
		uint8_t myId = NetGetStats().myId;
		if (player != kNoPlayer)
		{
			if (player == myId) return g_me;
			return g_remotes[player].active ? g_remotes[player].ped : 0;
		}
		if (!netId) return 0;
		if ((netId >> 24) == myId)
		{
			for (auto& kv : g_ownedPeds) if (kv.second.netId == netId) return kv.first;
			return 0;
		}
		auto it = g_proxies.find(netId);
		return it != g_proxies.end() ? it->second.puppet.ped : 0;
	}

	static uint32_t OwnedNetIdOfPtr(void* ptr)
	{
		for (auto& kv : g_ownedPeds) if (kv.second.ptr == ptr) return kv.second.netId;
		return 0;
	}

	static bool IsThrownWeapon(uint32_t w) { return w == 4 || w == 5 || w == 18; } // grenade, molotov, rocket launcher

	static void GiveWeapon(Ped p, uint32_t weapon, uint32_t& current)
	{
		if (weapon == current) return;
		current = weapon;
		if (weapon > 0) S::GIVE_WEAPON_TO_CHAR(p, weapon, 9999, false);
		S::SET_CURRENT_CHAR_WEAPON(p, weapon, true);
	}

	// ------------------------------------------------------------ hits we cause -> owners
	// Returns true if a hit was sent (the caller restores the puppet's health).
	static void CheckPuppetHit(Remote& r, uint8_t destId, bool victimIsPlayer, uint32_t victimNetId)
	{
		if (!r.ped || !r.baseHealth || !S::DOES_CHAR_EXIST(r.ped)) return;
		unsigned int hp = 0; S::GET_CHAR_HEALTH(r.ped, &hp);
		if (hp >= r.baseHealth) return;
		unsigned int dmg = r.baseHealth - hp;

		CPed* victim = CPools::ms_pPedPool->GetAt(r.ped);
		CEntity* who = victim ? victim->m_pLastDamageEntity : nullptr;
		uint32_t weapon = victim ? (uint32_t)victim->m_nLastDamageWeapon : 0;
		CPed* mePtr = CPools::ms_pPedPool->GetAt(g_me);

		HitPacket hp_{};
		hp_.destId = destId; hp_.victimIsPlayer = victimIsPlayer ? 1 : 0; hp_.victimNetId = victimNetId;
		hp_.amount = (uint16_t)(dmg > 65535 ? 65535 : dmg); hp_.weapon = weapon;
		hp_.attackerPlayer = kNoPlayer; hp_.attackerNetId = 0;

		bool report = false;
		if (who && who == (CEntity*)mePtr) { hp_.attackerPlayer = NetGetStats().myId; report = true; }
		else if (who)
		{
			// run over by a car we drive?
			CVehicle* myCar = nullptr;
			if (S::IS_CHAR_IN_ANY_CAR(g_me)) { Vehicle c = 0; S::STORE_CAR_CHAR_IS_IN_NO_SAVE(g_me, &c); myCar = c ? CPools::ms_pVehiclePool->GetAt(c) : nullptr; }
			if (myCar && who == (CEntity*)myCar) { hp_.attackerPlayer = NetGetStats().myId; report = true; if (victimIsPlayer) r.carHitSentMs = NowMs(); }
			else if (uint32_t npc = OwnedNetIdOfPtr(who)) // one of our NPCs hit a puppet (e.g. beating a remote player)
			{
				hp_.attackerNetId = npc; report = true;
				if (victimIsPlayer) g_npcFights[(int)CPools::ms_pPedPool->GetIndex((CPed*)who)] = { destId, NowMs() + 8000.0 };
			}
		}
		// our own grenade / rocket: each owner's game makes the same explosion and hurts its real ones itself
		if (report && victim && NearOwnBlast(V3(victim->m_pMatrix->pos.x, victim->m_pMatrix->pos.y, victim->m_pMatrix->pos.z))) report = false;
		if (report)
		{
			NetSendHit(hp_);
			Log("hit -> player %d %s %u: %u dmg (weapon %u, by %s)", destId, victimIsPlayer ? "himself" : "entity", victimNetId, dmg, weapon,
				hp_.attackerPlayer != kNoPlayer ? "our player" : "our npc");
		}
		if (!S::IS_CHAR_DEAD(r.ped)) S::SET_CHAR_HEALTH(r.ped, r.baseHealth);
		else r.baseHealth = 0; // died here from our hit: reported once, the owner's result decides the rest
		S::CLEAR_CHAR_LAST_WEAPON_DAMAGE(r.ped);
	}

	// A copied NPC shows the real one's health (the lock-on ring is coloured by health: a copy kept at full health
	// looked green/"friendly" while the real one was nearly dead). Only changed when no hit of ours is waiting to be
	// reported (its health is still the level we set). Max health follows the highest health the real one had.
	static void MirrorHealth(Remote& r, unsigned int want)
	{
		if (!r.ped || !r.baseHealth || !want || S::IS_CHAR_DEAD(r.ped)) return;
		if (want == r.baseHealth) return;
		unsigned int hp = 0; S::GET_CHAR_HEALTH(r.ped, &hp);
		if (hp != r.baseHealth) return;
		if (want > r.healthPeak || !r.healthPeak) { r.healthPeak = want > 200 ? want : 200; S::SET_CHAR_MAX_HEALTH(r.ped, r.healthPeak); }
		S::SET_CHAR_HEALTH(r.ped, want);
		S::GET_CHAR_HEALTH(r.ped, &hp);
		r.baseHealth = hp;
	}

	// Our car touched another player's copy at speed without hurting it (a copy kept at high health shrugs off a
	// bump the real one would fall over from): still tell that player "you were hit" so their game knocks them down.
	static bool g_debugBumps = false; // test command "bumpdebug 1"
	static void CheckCarBumps(double now)
	{
		if (!S::IS_CHAR_IN_ANY_CAR(g_me)) return;
		Vehicle car = 0; S::STORE_CAR_CHAR_IS_IN_NO_SAVE(g_me, &car);
		Ped drv = 0; if (car) S::GET_DRIVER_OF_CAR(car, &drv);
		if (!car || drv != g_me) return;
		float spd = 0; S::GET_CAR_SPEED(car, &spd);
		if (spd < 4.f) return;
		for (int i = 0; i < 256; i++)
		{
			Remote& r = g_remotes[i];
			if (!r.active || !r.ped || !S::DOES_CHAR_EXIST(r.ped) || S::IS_CHAR_IN_ANY_CAR(r.ped)) continue;
			if (g_debugBumps)
			{
				float px, py, pz, cx, cy, cz; S::GET_CHAR_COORDINATES(r.ped, &px, &py, &pz); S::GET_CAR_COORDINATES(car, &cx, &cy, &cz);
				float d = (V3(px, py, pz) - V3(cx, cy, cz)).Len();
				unsigned int hp = 0; S::GET_CHAR_HEALTH(r.ped, &hp);
				if (d < 5.f) Log("bump debug: copy %d %.1f m from our car, touching %d, damaged by car %d, health %u/%u, ragdoll %d", i, d,
					(int)S::IS_CHAR_TOUCHING_VEHICLE(r.ped, car), (int)S::HAS_CHAR_BEEN_DAMAGED_BY_CAR(r.ped, car), hp, r.baseHealth, (int)S::IS_PED_RAGDOLL(r.ped));
			}
			if (now - r.carHitSentMs < 1500.0 || !(S::IS_CHAR_TOUCHING_VEHICLE(r.ped, car) || S::HAS_CHAR_BEEN_DAMAGED_BY_CAR(r.ped, car))) continue;
			r.carHitSentMs = now;
			HitPacket h{};
			h.destId = (uint8_t)i; h.victimIsPlayer = 1; h.amount = 0; h.weapon = kWeaponCarBump;
			h.attackerPlayer = NetGetStats().myId;
			NetSendHit(h);
			Log("hit -> player %d: our car bumped them at %.0f m/s", i, spd);
		}
	}

	static void CheckAllPuppetHits()
	{
		CheckCarBumps(NowMs());
		for (int i = 0; i < 256; i++)
			if (g_remotes[i].active && g_remotes[i].ped) CheckPuppetHit(g_remotes[i], (uint8_t)i, true, 0);
		for (auto& kv : g_proxies)
			if (kv.second.kind == EK_PED && kv.second.puppet.ped && !kv.second.killed)
				CheckPuppetHit(kv.second.puppet, (uint8_t)(kv.first >> 24), false, kv.first);
	}

	// ------------------------------------------------------------ hits others report -> our real characters
	// Another player's car hit us on their screen: fall over here too, pushed the way their car was going. (Their
	// copy of us was where we were ~100 ms + ping ago, so our game may not have seen the car touch us at all.)
	static double g_knockedAt = 0;
	static void KnockedByPlayerCar(const HitPacket& hp)
	{
		if (hp.attackerPlayer == kNoPlayer || hp.attackerPlayer == NetGetStats().myId) return;
		Remote& a = g_remotes[hp.attackerPlayer];
		if (!a.active || a.interp.Empty() || !(a.interp.Newest().flags & SF_DRIVING)) return;
		if (S::IS_CHAR_IN_ANY_CAR(g_me) || S::IS_CHAR_DEAD(g_me) || S::IS_PED_RAGDOLL(g_me) || NowMs() - g_knockedAt < 1500.0) return;
		V3 v(a.interp.Newest().carVel);
		float spd = v.Len();
		if (spd < 3.f) return;
		g_knockedAt = NowMs();
		V3 push = v * (1.f / spd) * (std::min)(spd, 20.f) * 0.6f;
		S::SWITCH_PED_TO_RAGDOLL(g_me, 1000, 2500, false, false, false, false);
		S::SET_CHAR_VELOCITY(g_me, push.x, push.y, push.z + 2.f);
		Log("knocked down by player %d's car (%.0f m/s)", hp.attackerPlayer, spd);
	}

	static void OnHit(const HitPacket& hp)
	{
		Ped attacker = PedForTarget(hp.attackerNetId, hp.attackerPlayer);
		if (hp.victimIsPlayer)
		{
			if (!g_me) return;
			Log("we were hit by %s: %u dmg (weapon %u)", hp.attackerPlayer != kNoPlayer ? "a player" : "an npc", hp.amount, hp.weapon);
			if (hp.amount) S::DAMAGE_CHAR(g_me, hp.amount, false);
			KnockedByPlayerCar(hp);
			return;
		}
		if (ApplyCarHit(hp)) return;
		Ped victim = PedForTarget(hp.victimNetId, kNoPlayer);
		if (!victim || !S::DOES_CHAR_EXIST(victim) || S::IS_CHAR_DEAD(victim)) return;
		S::DAMAGE_CHAR(victim, hp.amount, false);
		if (S::IS_CHAR_DEAD(victim) || !attacker || hp.attackerPlayer == kNoPlayer) return;

		// a mission character, or one already fighting, keeps what it's doing (the story script / its own AI decide:
		// telling a mission enemy to run away made it stop attacking, like it changed sides)
		CPed* vp = CPools::ms_pPedPool->GetAt(victim);
		if ((vp && vp->m_nCreatedBy == kCreatedByMission) || S::IS_PED_IN_COMBAT(victim)) return;

		// react like an NPC would: some fight back, some run
		auto it = g_npcFights.find(victim);
		if (it != g_npcFights.end() && it->second.until > NowMs()) { it->second.until = NowMs() + 15000.0; return; }
		bool fights = ((hp.victimNetId * 2654435761u) >> 31) == 0; // stable per NPC, ~50/50
		if (fights)
		{
			S::TASK_COMBAT(victim, attacker);
			g_npcFights[victim] = { hp.attackerPlayer, NowMs() + 15000.0 };
		}
		else S::TASK_SMART_FLEE_CHAR(victim, attacker, 100.f, 20000);
	}

	// ------------------------------------------------------------ what our NPCs are doing (sent in EntityState)
	// Shots: IS_CHAR_SHOOTING is only true in the frame of a shot, and states go out ~20 times a second, so every
	// frame we count the shots of our NPCs that are fighting; copies fire once per count step.
	struct NpcShots { uint8_t count = 0; bool was = false; double at = 0; };
	static std::unordered_map<int, NpcShots> g_npcShots;
	struct NpcTarget { uint8_t player; double until; };
	static std::unordered_map<int, NpcTarget> g_npcTargets; // our NPC -> the player it's after (kept 2 s: no flicker)
	static double g_lastShotsClean = 0;

	static bool IsGunWeapon(uint32_t w) { return w >= 7 && !IsThrownWeapon(w); } // 0 fists, 1-3 bat/cue/knife

	static void CountNpcShots(double now)
	{
		if (NetGetStats().connectedPlayers == 0 && g_cfg.net.mode == NetMode::Host) return;
		for (auto& kv : g_ownedPeds)
		{
			Ped p = kv.first;
			if (!S::DOES_CHAR_EXIST(p) || S::IS_CHAR_DEAD(p)) continue;
			auto it = g_npcShots.find(p);
			if (it == g_npcShots.end() && !S::IS_PED_IN_COMBAT(p)) continue; // only fighters
			bool s = S::IS_CHAR_SHOOTING(p);
			NpcShots& n = g_npcShots[p];
			if (s && (!n.was || now - n.at > 150.0)) { n.count++; n.at = now; if (n.count % 5 == 1) Log("our npc %d shoots (%u)", p, n.count); } // held trigger (automatic): a shot per 150 ms
			n.was = s;
		}
		// whoever just hurt our player is after us (more reliable than where it faces)
		static unsigned int lastHp = 0;
		unsigned int hp = 0; S::GET_CHAR_HEALTH(g_me, &hp);
		if (hp < lastHp)
			if (CPed* me = CPools::ms_pPedPool->GetAt(g_me))
				if (CEntity* who = me->m_pLastDamageEntity)
					for (auto& kv : g_ownedPeds)
						if (kv.second.ptr == (void*)who) { g_npcTargets[kv.first] = { NetGetStats().myId, now + 10000.0 }; break; }
		lastHp = hp;
		if (now - g_lastShotsClean > 5000.0)
		{
			g_lastShotsClean = now;
			for (auto it = g_npcShots.begin(); it != g_npcShots.end();) it = g_ownedPeds.count(it->first) ? std::next(it) : g_npcShots.erase(it);
			for (auto it = g_npcTargets.begin(); it != g_npcTargets.end();) it = it->second.until < now ? g_npcTargets.erase(it) : std::next(it);
		}
	}

	// Which player an NPC in a fight is after: the one most in front of it (it faces / aims at its target), else
	// the closest. Mission enemies fight with their own AI, which we can't ask for its target.
	static uint8_t GuessNpcTarget(Ped p, const V3& pos, uint8_t current)
	{
		float h = 0; S::GET_CHAR_HEADING(p, &h);
		float rad = h * 3.14159265f / 180.f;
		V3 fwd(-std::sin(rad), std::cos(rad), 0);
		uint8_t best = kNoPlayer, nearest = kNoPlayer; float bestDot = 0.6f, nearD = 30.f;
		auto consider = [&](uint8_t id, const V3& at)
		{
			V3 d = at - pos; d.z = 0; float len = d.Len();
			if (len > 90.f || len < 0.01f) return;
			float dot = (d.x * fwd.x + d.y * fwd.y) / len;
			if (id == current) dot += 0.5f; // keep the one it had unless another is clearly more in front
			if (dot > bestDot) { bestDot = dot; best = id; }
			if (len < nearD) { nearD = len; nearest = id; }
		};
		float x, y, z; S::GET_CHAR_COORDINATES(g_me, &x, &y, &z); consider(NetGetStats().myId, V3(x, y, z));
		for (int i = 0; i < 256; i++)
			if (g_remotes[i].active && !g_remotes[i].interp.Empty()) consider((uint8_t)i, V3(g_remotes[i].interp.Newest().pos));
		return best != kNoPlayer ? best : nearest;
	}

	// The character an NPC is really fighting, read from its intelligence (GTAIV 1.0.8, found 2026-12-04 with the
	// `findtarget` scan: an enemy placed next to the host but told to attack the client pointed at the client's copy
	// here, while intel+0x168/+0x1A8 just hold the nearest character):
	//   CPed+0x224 -> intelligence; +0x50 -> active task, whose +0x3C and +0x40 = target (combat task);
	//   +0x2E0 -> targeting data, +0x14 = target.
	static bool SafeU32(uint32_t addr, uint32_t& v) { __try { v = *(const uint32_t*)addr; return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; } }
	static bool PtrOk(uint32_t v) { return v >= 0x10000 && v < 0x7FFF0000 && (v & 3) == 0; }
	// a CPed* -> player id or a world id (0/kNoPlayer = not one we know)
	static bool IdentifyPed(uint32_t ptr, uint8_t& player, uint32_t& netId)
	{
		player = kNoPlayer; netId = 0;
		if (!ptr) return false;
		if (ptr == (uint32_t)CPools::ms_pPedPool->GetAt(g_me)) { player = NetGetStats().myId; return true; }
		for (int i = 0; i < 256; i++)
			if (g_remotes[i].active && g_remotes[i].ped && ptr == (uint32_t)CPools::ms_pPedPool->GetAt(g_remotes[i].ped)) { player = (uint8_t)i; return true; }
		for (auto& kv : g_ownedPeds) if ((uint32_t)kv.second.ptr == ptr) { netId = kv.second.netId; return true; }
		for (auto& kv : g_proxies)
			if (kv.second.kind == EK_PED && kv.second.puppet.ped && ptr == (uint32_t)CPools::ms_pPedPool->GetAt(kv.second.puppet.ped)) { netId = kv.first; return true; }
		return false;
	}
	static bool RealNpcTarget(Ped p, uint8_t& player, uint32_t& netId)
	{
		CPed* cp = CPools::ms_pPedPool->GetAt(p);
		uint32_t intel = 0, task = 0, a = 0, b = 0, tgt = 0;
		if (!cp || !SafeU32((uint32_t)cp + 0x224, intel) || !PtrOk(intel)) return false;
		if (SafeU32(intel + 0x50, task) && PtrOk(task) && SafeU32(task + 0x3C, a) && SafeU32(task + 0x40, b) && a == b && PtrOk(a) && a != (uint32_t)cp)
			if (IdentifyPed(a, player, netId)) return true;
		if (SafeU32(intel + 0x2E0, tgt) && PtrOk(tgt) && SafeU32(tgt + 0x14, a) && PtrOk(a) && a != (uint32_t)cp)
			if (IdentifyPed(a, player, netId)) return true;
		return false;
	}

	static void FillNpcCombat(Ped p, EntityState& e, const V3& pos)
	{
		unsigned int w = 0; S::GET_CURRENT_CHAR_WEAPON(p, &w); e.weapon = w;
		bool dead = S::IS_CHAR_DEAD(p);
		bool melee = !dead && S::IS_CHAR_IN_MELEE_COMBAT(p), fighting = !dead && S::IS_PED_IN_COMBAT(p);
		if (melee) e.combatFlags |= CF_MELEE;
		if (S::IS_CHAR_SHOOTING(p)) e.combatFlags |= CF_SHOOT;
		if (fighting && IsGunWeapon(w)) e.combatFlags |= CF_AIM;
		auto sh = g_npcShots.find(p);
		e.shotCount = sh != g_npcShots.end() ? sh->second.count : 0;
		e.combatPlayer = kNoPlayer; e.combatNetId = 0;
		if (dead) return;
		if (fighting || e.combatFlags)
		{
			uint8_t pl; uint32_t nid;
			if (RealNpcTarget(p, pl, nid))
			{
				e.combatPlayer = pl; e.combatNetId = nid;
				if (pl != kNoPlayer) g_npcTargets[p] = { pl, NowMs() + 2000.0 };
				return;
			}
		}

		auto it = g_npcFights.find(p);
		if (it != g_npcFights.end())
		{
			if (it->second.until > NowMs()) { e.combatPlayer = it->second.player; return; }
			g_npcFights.erase(it);
		}
		if (!e.combatFlags && !fighting) return;
		double now = NowMs();
		auto t = g_npcTargets.find(p);
		if (t != g_npcTargets.end() && t->second.until > now) { e.combatPlayer = t->second.player; return; }
		uint8_t target = GuessNpcTarget(p, pos, t != g_npcTargets.end() ? t->second.player : kNoPlayer);
		if (target != kNoPlayer) g_npcTargets[p] = { target, now + 2000.0 };
		e.combatPlayer = target;
	}

	// ------------------------------------------------------------ puppets acting out combat
	// Copied NPC: fight the player its owner says it's fighting. Returns true when combat overrides walking.
	static bool ApplyProxyCombat(Proxy& p, const Sample& s, double now)
	{
		Remote& r = p.puppet;
		GiveWeapon(r.ped, p.last.weapon, r.weapon);
		if (!r.shotInit) { r.lastShot = p.last.shotCount; r.shotInit = true; }
		bool shot = p.last.shotCount != r.lastShot;
		r.lastShot = p.last.shotCount;
		if (p.last.combatPlayer == kNoPlayer && !p.last.combatNetId)
		{
			if (r.inCombat) { r.inCombat = false; S::CLEAR_CHAR_TASKS(r.ped); r.moveState = -1; r.aimTarget = 0; }
			return false;
		}
		Ped target = PedForTarget(p.last.combatPlayer == kNoPlayer ? p.last.combatNetId : 0, p.last.combatPlayer);
		if (!target || !S::DOES_CHAR_EXIST(target)) return false;
		// guns: aim at the player the real one is after and fire when it fires (its own combat AI here ran around
		// and shot whenever it liked, so nobody could tell who it was shooting at)
		if (IsGunWeapon(p.last.weapon) && !(p.last.combatFlags & CF_MELEE))
		{
			float tx, ty, tz; S::GET_CHAR_COORDINATES(target, &tx, &ty, &tz);
			V3 aim(tx, ty, tz + 0.3f);
			if (shot && (r.lastShot % 5) == 0) Log("copy of npc %08X: shot %u at player %d", p.last.netId, r.lastShot, p.last.combatPlayer);
			if (shot) { float j = (float)((r.lastShot * 37) % 11 - 5) * 0.12f; S::FIRE_PED_WEAPON(r.ped, aim.x + j, aim.y - j, aim.z + j * 0.5f); }
			if (s.vel.Len2D() > 1.2f)
			{
				// running while shooting: walk like the real one, the shots still come
				if (r.inCombat) { r.inCombat = false; S::CLEAR_CHAR_TASKS(r.ped); r.moveState = -1; r.aimTarget = 0; }
				return false;
			}
			if (!r.inCombat || now - r.lastCombatTask > 1500.0 || r.aimTarget != target)
			{
				if (r.aimTarget != target) Log("copy of npc %08X: aims at %s %d/%08X (weapon %u)", p.last.netId, p.last.combatPlayer != kNoPlayer ? "player" : "npc", p.last.combatPlayer, p.last.combatNetId, p.last.weapon);
				S::TASK_AIM_GUN_AT_CHAR(r.ped, target, 2500);
				r.inCombat = true; r.lastCombatTask = now; r.moveState = -1; r.aimTarget = target;
			}
			float x, y, z; S::GET_CHAR_COORDINATES(r.ped, &x, &y, &z);
			if ((s.pos - V3(x, y, z)).Len() > 1.5f) S::SET_CHAR_COORDINATES_NO_OFFSET(r.ped, s.pos.x, s.pos.y, s.pos.z);
			r.what = shot ? "shooting" : "aiming";
			return true;
		}
		if (!r.inCombat || now - r.lastCombatTask > 3000.0)
		{
			S::TASK_COMBAT(r.ped, target);
			r.inCombat = true; r.lastCombatTask = now; r.moveState = -1;
		}
		// keep it roughly where the real one is
		float x, y, z; S::GET_CHAR_COORDINATES(r.ped, &x, &y, &z);
		if ((s.pos - V3(x, y, z)).Len() > 3.f) S::SET_CHAR_COORDINATES_NO_OFFSET(r.ped, s.pos.x, s.pos.y, s.pos.z);
		r.what = "fighting";
		return true;
	}

	// Other player's Niko: weapon, aiming, shots, melee. Returns true when combat overrides walking.
	static bool ApplyPlayerCombat(Remote& r, const Sample& s, double now)
	{
		const PlayerState& st = *s.latest;
		GiveWeapon(r.ped, st.weapon, r.weapon);

		if (!r.shotInit) { r.lastShot = st.shotCount; r.shotInit = true; }
		bool shot = st.shotCount != r.lastShot;
		r.lastShot = st.shotCount;

		if (!r.meleeInit) { r.lastMelee = st.meleeCount; r.meleeInit = true; }
		bool punched = st.meleeCount != r.lastMelee;
		r.lastMelee = st.meleeCount;

		// Melee: the copy only swings when the real player swung (a punch event), at the character the player
		// aimed at, for one short burst. No standing AI fight: that made the copy chase people (the host too)
		// and drag drivers out of cars like an angry NPC.
		if (punched)
		{
			Ped target = PedForTarget(st.meleeNetId, st.meleePlayer);
			bool ok = target && target != r.ped && S::DOES_CHAR_EXIST(target) && !S::IS_CHAR_DEAD(target) && !S::IS_CHAR_IN_ANY_CAR(target);
			if (ok)
			{
				float x, y, z, tx, ty, tz;
				S::GET_CHAR_COORDINATES(r.ped, &x, &y, &z); S::GET_CHAR_COORDINATES(target, &tx, &ty, &tz);
				ok = (V3(tx, ty, tz) - V3(x, y, z)).Len() < 4.f;
			}
			if (ok)
			{
				S::TASK_COMBAT_TIMED(r.ped, target, 900);
				r.inCombat = true; r.lastCombatTask = now; r.moveState = -1; r.what = "melee";
			}
			else if (st.weapon == 0 && !S::IS_CHAR_IN_ANY_CAR(r.ped))
			{
				// swinging at nobody: play the punch itself (MeleeAnims.dat: MELEE_UNARMED_BASE is always loaded)
				static const char* kSwings[] = { "Jab", "Cross_R", "Jab", "Low_Kick_R" };
				const char* set = "melee_unarmed_base";
				if (!S::HAVE_ANIMS_LOADED(set)) S::REQUEST_ANIMS(set);
				else
				{
					S::SET_CHAR_HEADING(r.ped, s.heading);
					NativeInvoke::Invoke<Scripting::ScriptVoid>(NATIVE_TASK_PLAY_ANIM, r.ped, kSwings[r.swing++ & 3], set, 8.0f, 0, 0, 0, 0, -1);
					r.inCombat = true; r.lastCombatTask = now; r.moveState = -1; r.what = "melee";
				}
			}
		}
		if (r.inCombat && r.what && !std::strcmp(r.what, "melee"))
		{
			if (now - r.lastCombatTask < 700.0)
			{
				float x, y, z; S::GET_CHAR_COORDINATES(r.ped, &x, &y, &z);
				if ((s.pos - V3(x, y, z)).Len() > 2.f) S::SET_CHAR_COORDINATES_NO_OFFSET(r.ped, s.pos.x, s.pos.y, s.pos.z);
				return true;
			}
			r.inCombat = false; S::CLEAR_CHAR_TASKS(r.ped); r.moveState = -1; r.what = "";
		}
		// the character the player is locked on / aiming at (if any): aim and shoot at it rather than at the camera point
		Ped aimed = 0;
		if ((st.combatFlags & (CF_AIM | CF_SHOOT)) && (st.meleeNetId || st.meleePlayer != kNoPlayer))
		{
			aimed = PedForTarget(st.meleeNetId, st.meleePlayer);
			if (aimed == r.ped || (aimed && !S::DOES_CHAR_EXIST(aimed))) aimed = 0;
		}
		V3 aim(st.aim[0], st.aim[1], st.aim[2]);
		if (aimed) { float x, y, z; S::GET_CHAR_COORDINATES(aimed, &x, &y, &z); aim = V3(x, y, z + 0.4f); }
		if ((st.combatFlags & (CF_AIM | CF_SHOOT)) && s.vel.Len2D() > 1.0f)
		{
			// aiming / shooting on the move: walk normally (the aim task stands still and got pulled along every
			// 1.5 m - on other screens the player looked like they were teleporting)
			if (shot && !IsThrownWeapon(st.weapon)) S::FIRE_PED_WEAPON(r.ped, aim.x, aim.y, aim.z); // thrown things come from extras.inl
			if (r.inCombat) { r.inCombat = false; S::CLEAR_CHAR_TASKS(r.ped); r.moveState = -1; }
			return false;
		}
		if (st.combatFlags & (CF_AIM | CF_SHOOT))
		{
			if (shot && !IsThrownWeapon(st.weapon)) S::FIRE_PED_WEAPON(r.ped, aim.x, aim.y, aim.z); // thrown things come from extras.inl
			// re-task only when the target / aim moved or the task is running out (restarting it restarts the raise-gun animation)
			if (aimed)
			{
				if (!r.inCombat || now - r.lastCombatTask > 1500.0 || aimed != r.aimTarget)
				{
					S::TASK_AIM_GUN_AT_CHAR(r.ped, aimed, 2500);
					r.inCombat = true; r.lastCombatTask = now; r.moveState = -1; r.aimTarget = aimed; r.lastAim = aim;
				}
			}
			else if (!r.inCombat || now - r.lastCombatTask > 1500.0 || (aim - r.lastAim).Len() > 3.f || r.aimTarget)
			{
				S::TASK_AIM_GUN_AT_COORD(r.ped, aim.x, aim.y, aim.z, 2500);
				r.inCombat = true; r.lastCombatTask = now; r.moveState = -1; r.lastAim = aim; r.aimTarget = 0;
			}
			float x, y, z; S::GET_CHAR_COORDINATES(r.ped, &x, &y, &z);
			if ((s.pos - V3(x, y, z)).Len() > 1.5f) S::SET_CHAR_COORDINATES_NO_OFFSET(r.ped, s.pos.x, s.pos.y, s.pos.z);
			r.what = shot ? "shooting" : "aiming";
			return true;
		}
		if (r.inCombat) { r.inCombat = false; S::CLEAR_CHAR_TASKS(r.ped); r.moveState = -1; }
		return false;
	}

	// ------------------------------------------------------------ our player: what to tell the others
	static uint8_t g_shotCount = 0;
	static uint8_t g_meleeCount = 0;

	static void CaptureLocalCombat(PlayerState& st, Player player, Ped me)
	{
		unsigned int w = 0; S::GET_CURRENT_CHAR_WEAPON(me, &w); st.weapon = w;
		bool shooting = S::IS_CHAR_SHOOTING(me);
		if (shooting) g_shotCount++;
		st.shotCount = g_shotCount;
		if (shooting) st.combatFlags |= CF_SHOOT;
		// aiming: lock-on, or the aim button held with a gun (PC free aim isn't "targetting")
		auto held = [](int c) { return Pads[0].m_aValues[c].m_nCurrentValue > 32; };
		auto pressed = [](int c) { return Pads[0].m_aValues[c].m_nCurrentValue > 32 && Pads[0].m_aValues[c].m_nLastValue <= 32; };
		bool gun = w >= 7; // 0 fists, 1 bat, 2 cue, 3 knife, 4 grenade, 5 molotov
		bool onFoot = !S::IS_CHAR_IN_ANY_CAR(me);
		if (S::IS_PLAYER_TARGETTING_ANYTHING(player) || (onFoot && gun && (held(INPUT_AIM) || held(INPUT_FREE_AIM)))) st.combatFlags |= CF_AIM;
		bool melee = S::IS_CHAR_IN_MELEE_COMBAT(me);
		if (melee) st.combatFlags |= CF_MELEE;
		// a punch / kick / swing is an event (counter) so short ones aren't missed
		bool punched = onFoot && !gun && (pressed(INPUT_ATTACK) || pressed(INPUT_MELEE_ATTACK1) || pressed(INPUT_MELEE_ATTACK2) ||
			pressed(INPUT_MELEE_ATTACK3) || pressed(INPUT_MELEE_ATTACK4) || pressed(INPUT_MELEE_KICK));
		if (punched) g_meleeCount++;
		st.meleeCount = g_meleeCount;

		// aim point: 40 m along the camera
		int cam = 0; S::GET_GAME_CAM(&cam);
		float cx, cy, cz, rx, ry, rz;
		S::GET_CAM_POS(cam, &cx, &cy, &cz); S::GET_CAM_ROT(cam, &rx, &ry, &rz);
		float pitch = rx * 3.14159265f / 180.f, yaw = rz * 3.14159265f / 180.f;
		st.aim[0] = cx - std::sin(yaw) * std::cos(pitch) * 40.f;
		st.aim[1] = cy + std::cos(yaw) * std::cos(pitch) * 40.f;
		st.aim[2] = cz + std::sin(pitch) * 40.f;

		st.meleeNetId = 0; st.meleePlayer = kNoPlayer;
		// lock-on / free-aim target (sent in the melee target fields: "the character we're going for"), so the
		// copy on other screens aims and shoots at that character instead of at a point along our camera
		if (st.combatFlags & (CF_AIM | CF_MELEE))
		{
			V3 mePos(st.pos);
			auto aimedAt = [&](Ped p) {
				if (!p || !S::DOES_CHAR_EXIST(p)) return false;
				float x, y, z; S::GET_CHAR_COORDINATES(p, &x, &y, &z);
				if ((V3(x, y, z) - mePos).Len() > 80.f) return false;
				return S::IS_PLAYER_TARGETTING_CHAR(player, p) || S::IS_PLAYER_FREE_AIMING_AT_CHAR(player, p);
			};
			bool found = false;
			for (int i = 0; i < 256 && !found; i++) if (g_remotes[i].active && aimedAt(g_remotes[i].ped)) { st.meleePlayer = (uint8_t)i; found = true; }
			for (auto& kv : g_proxies) { if (found) break; if (kv.second.kind == EK_PED && aimedAt(kv.second.puppet.ped)) { st.meleeNetId = kv.first; found = true; } }
			for (auto& kv : g_ownedPeds) { if (found) break; if (aimedAt(kv.first)) { st.meleeNetId = kv.second.netId; found = true; } }
			if (found) return;
		}
		if (!melee && !punched) return;
		// melee target: closest character in front of us within 2.5 m
		V3 mePos(st.pos), fwd(-std::sin(st.heading * 3.14159265f / 180.f), std::cos(st.heading * 3.14159265f / 180.f), 0);
		float best = 2.5f;
		auto consider = [&](Ped p, uint32_t netId, uint8_t pl) {
			if (!p || !S::DOES_CHAR_EXIST(p)) return;
			float x, y, z; S::GET_CHAR_COORDINATES(p, &x, &y, &z);
			V3 d = V3(x, y, z) - mePos; float len = d.Len();
			if (len < best && (d.x * fwd.x + d.y * fwd.y) > 0) { best = len; st.meleeNetId = netId; st.meleePlayer = pl; }
		};
		for (int i = 0; i < 256; i++) if (g_remotes[i].active) consider(g_remotes[i].ped, 0, (uint8_t)i);
		for (auto& kv : g_proxies) if (kv.second.kind == EK_PED) consider(kv.second.puppet.ped, kv.first, kNoPlayer);
		for (auto& kv : g_ownedPeds) consider(kv.first, kv.second.netId, kNoPlayer);
	}

	// ------------------------------------------------------------ per frame
	static void UpdateCombat(double now)
	{
		if (!NetIsMultiplayer() || !g_me) return;
		if (now - g_lastProtect > 1000.0)
		{
			g_lastProtect = now;
			ProtectRealPed(g_me); // our player can't be hurt by puppets directly
		}
		CheckAllPuppetHits();
		CountNpcShots(now);
	}
}
