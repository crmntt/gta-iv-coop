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
		r.weapon = 0; r.shotInit = false; r.inCombat = false;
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
			if (myCar && who == (CEntity*)myCar) { hp_.attackerPlayer = NetGetStats().myId; report = true; }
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
		S::CLEAR_CHAR_LAST_WEAPON_DAMAGE(r.ped);
	}

	static void CheckAllPuppetHits()
	{
		for (int i = 0; i < 256; i++)
			if (g_remotes[i].active && g_remotes[i].ped) CheckPuppetHit(g_remotes[i], (uint8_t)i, true, 0);
		for (auto& kv : g_proxies)
			if (kv.second.kind == EK_PED && kv.second.puppet.ped && !kv.second.killed)
				CheckPuppetHit(kv.second.puppet, (uint8_t)(kv.first >> 24), false, kv.first);
	}

	// ------------------------------------------------------------ hits others report -> our real characters
	static void OnHit(const HitPacket& hp)
	{
		Ped attacker = PedForTarget(hp.attackerNetId, hp.attackerPlayer);
		if (hp.victimIsPlayer)
		{
			if (!g_me) return;
			Log("we were hit by %s: %u dmg (weapon %u)", hp.attackerPlayer != kNoPlayer ? "a player" : "an npc", hp.amount, hp.weapon);
			S::DAMAGE_CHAR(g_me, hp.amount, false);
			return;
		}
		if (ApplyCarHit(hp)) return;
		Ped victim = PedForTarget(hp.victimNetId, kNoPlayer);
		if (!victim || !S::DOES_CHAR_EXIST(victim) || S::IS_CHAR_DEAD(victim)) return;
		S::DAMAGE_CHAR(victim, hp.amount, false);
		if (S::IS_CHAR_DEAD(victim) || !attacker || hp.attackerPlayer == kNoPlayer) return;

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
	static void FillNpcCombat(Ped p, EntityState& e, const V3& pos)
	{
		unsigned int w = 0; S::GET_CURRENT_CHAR_WEAPON(p, &w); e.weapon = w;
		if (S::IS_CHAR_IN_MELEE_COMBAT(p)) e.combatFlags |= CF_MELEE;
		if (S::IS_CHAR_SHOOTING(p)) e.combatFlags |= CF_SHOOT;
		e.combatPlayer = kNoPlayer;

		auto it = g_npcFights.find(p);
		if (it != g_npcFights.end())
		{
			if (it->second.until > NowMs() && !S::IS_CHAR_DEAD(p)) { e.combatPlayer = it->second.player; return; }
			g_npcFights.erase(it);
		}
		if (!e.combatFlags) return;
		// fighting on its own (e.g. attacking our player): pick the closest player character
		float best = 20.f;
		float x, y, z; S::GET_CHAR_COORDINATES(g_me, &x, &y, &z);
		if ((V3(x, y, z) - pos).Len() < best) { best = (V3(x, y, z) - pos).Len(); e.combatPlayer = NetGetStats().myId; }
		for (int i = 0; i < 256; i++)
		{
			if (!g_remotes[i].active || g_remotes[i].interp.Empty()) continue;
			float d = (V3(g_remotes[i].interp.Newest().pos) - pos).Len();
			if (d < best) { best = d; e.combatPlayer = (uint8_t)i; }
		}
	}

	// ------------------------------------------------------------ puppets acting out combat
	// Copied NPC: fight the player its owner says it's fighting. Returns true when combat overrides walking.
	static bool ApplyProxyCombat(Proxy& p, const Sample& s, double now)
	{
		Remote& r = p.puppet;
		GiveWeapon(r.ped, p.last.weapon, r.weapon);
		if (p.last.combatPlayer == kNoPlayer)
		{
			if (r.inCombat) { r.inCombat = false; S::CLEAR_CHAR_TASKS(r.ped); r.moveState = -1; }
			return false;
		}
		Ped target = PedForTarget(0, p.last.combatPlayer);
		if (!target || !S::DOES_CHAR_EXIST(target)) return false;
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
		if ((st.combatFlags & (CF_AIM | CF_SHOOT)) && s.vel.Len2D() > 1.0f)
		{
			// aiming / shooting on the move: walk normally (the aim task stands still and got pulled along every
			// 1.5 m - on other screens the player looked like they were teleporting)
			if (shot && !IsThrownWeapon(st.weapon)) S::FIRE_PED_WEAPON(r.ped, st.aim[0], st.aim[1], st.aim[2]); // thrown things come from extras.inl
			if (r.inCombat) { r.inCombat = false; S::CLEAR_CHAR_TASKS(r.ped); r.moveState = -1; }
			return false;
		}
		if (st.combatFlags & (CF_AIM | CF_SHOOT))
		{
			if (shot && !IsThrownWeapon(st.weapon)) S::FIRE_PED_WEAPON(r.ped, st.aim[0], st.aim[1], st.aim[2]); // thrown things come from extras.inl
			// re-task only when the aim moved or the task is running out (restarting it restarts the raise-gun animation)
			V3 aim(st.aim[0], st.aim[1], st.aim[2]);
			if (!r.inCombat || now - r.lastCombatTask > 1500.0 || (aim - r.lastAim).Len() > 3.f)
			{
				S::TASK_AIM_GUN_AT_COORD(r.ped, aim.x, aim.y, aim.z, 2500);
				r.inCombat = true; r.lastCombatTask = now; r.moveState = -1; r.lastAim = aim;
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
	}
}
