// Appearance and feel: player models, ragdolls, shared car radio. Included into dllmain.cpp after phone.inl.
//
// Models: every player sends the model (and clothes) of their own character, and the copies use it.
//   The host stays Niko; a client changes its own character to client_model (M_Y_MULTIPLAYER) while
//   joined and back to the model it had when it leaves. So everybody sees the host as Niko and the
//   clients as the multiplayer character, on every screen.
// Ragdolls: a player or NPC falling over (hit by a car, knocked down, thrown from a bike) sends a flag, and
//   the copy goes ragdoll too; it is left alone until it stands up again.
// Radio: everyone in one car hears one station. Entering a car follows the station of whoever is driving;
//   anyone in the car changing it changes it for everybody in it.
namespace coop
{
	// ------------------------------------------------------------ models
	static uint32_t g_origModel = 0;     // our model before we became the client character (0 = not changed)
	static double g_lastModelTry = 0;

	static void CaptureAppearance(PlayerState& st, Ped me)
	{
		unsigned int model = 0; S::GET_CHAR_MODEL(me, &model); st.model = model;
		for (int c = 0; c < 11; c++)
		{
			st.var[c][0] = (uint8_t)S::GET_CHAR_DRAWABLE_VARIATION(me, c);
			st.var[c][1] = (uint8_t)S::GET_CHAR_TEXTURE_VARIATION(me, c);
		}
		if (S::IS_PED_RAGDOLL(me)) st.flags2 |= SF2_RAGDOLL;
		if (S::IS_CHAR_ON_FIRE(me)) st.flags2 |= SF2_ON_FIRE;
	}

	// change our own character's model, keeping weapons, health and armour
	static bool ChangeOwnModel(uint32_t model)
	{
		Player player = S::CONVERT_INT_TO_PLAYERINDEX(S::GET_PLAYER_ID());
		Ped me = 0; S::GET_PLAYER_CHAR(player, &me);
		if (!me || S::IS_CHAR_IN_ANY_CAR(me) || S::IS_CHAR_DEAD(me) || CCutsceneMgr::IsRunning()) return false;
		if (!RequestModel(model)) return false;
		Log("model: changing our character to %08X", model);
		unsigned int w[10]{}, a0[10]{}, a1[10]{}, cur = 0, hp = 0, armour = 0;
		for (unsigned s = 1; s < 10; s++) S::GET_CHAR_WEAPON_IN_SLOT(me, s, &w[s], &a0[s], &a1[s]);
		S::GET_CURRENT_CHAR_WEAPON(me, &cur);
		S::GET_CHAR_HEALTH(me, &hp); S::GET_CHAR_ARMOUR(me, &armour);
		S::CHANGE_PLAYER_MODEL(player, model);
		S::GET_PLAYER_CHAR(player, &me); // a new character
		if (!me) return false;
		S::SET_CHAR_DEFAULT_COMPONENT_VARIATION(me);
		for (unsigned s = 1; s < 10; s++) if (w[s] > 0 && w[s] < 60) S::GIVE_WEAPON_TO_CHAR(me, w[s], a0[s] + a1[s], false);
		if (cur) S::SET_CURRENT_CHAR_WEAPON(me, cur, true);
		if (hp) S::SET_CHAR_HEALTH(me, hp);
		if (armour) S::ADD_ARMOUR_TO_CHAR(me, armour);
		g_me = me;
		Log("model: our character is now %08X", model);
		return true;
	}

	static void UpdateOwnModel(Ped me, double now)
	{
		if (now - g_lastModelTry < 500.0) return;
		static double firstSeen = 0;
		if (!firstSeen) firstSeen = now;
		// not while the game is still loading / fading in, or in a cutscene: the player has to be fully in control
		if (now - firstSeen < 8000.0 || S::IS_SCREEN_FADED_OUT() || S::IS_SCREEN_FADING() || !S::IS_PLAYER_CONTROL_ON(S::CONVERT_INT_TO_PLAYERINDEX(S::GET_PLAYER_ID()))) return;
		const NetStats& ns = NetGetStats();
		bool wantClient = g_cfg.net.mode == NetMode::Client && ns.joined && !g_cfg.clientModel.empty();
		unsigned int cur = 0; S::GET_CHAR_MODEL(me, &cur);
		uint32_t want = 0;
		if (wantClient) want = S::GET_HASH_KEY(g_cfg.clientModel.c_str());
		else if (g_origModel) want = g_origModel;
		if (!want || want == cur) { if (!wantClient) g_origModel = 0; return; }
		g_lastModelTry = now;
		uint32_t before = cur;
		if (ChangeOwnModel(want) && wantClient && !g_origModel) g_origModel = before;
		else if (!wantClient && g_origModel) { unsigned int m = 0; Ped p = 0; S::GET_PLAYER_CHAR(S::CONVERT_INT_TO_PLAYERINDEX(S::GET_PLAYER_ID()), &p); if (p) S::GET_CHAR_MODEL(p, &m); if (m == g_origModel) g_origModel = 0; }
	}

	// the copy's model: what its player says (old versions / nothing sent: remote_model)
	static uint32_t WantedRemoteModel(const PlayerState& st)
	{
		static uint32_t niko = S::GET_HASH_KEY("PLAYER");
		// A second character with Niko's model (PLAYER) crashes the game soon after it's made (GTAIV.exe+9010A7,
		// tested early and 20 s in): that model only works as a real player. Niko's copy uses remote_model.
		if (st.model == niko) return (uint32_t)S::GET_HASH_KEY(g_cfg.remoteModel.c_str());
		// a model this game doesn't have (their model mod) or that isn't a character: the default copy model instead
		return st.model && CanCopyPedModel(st.model) ? st.model : (uint32_t)S::GET_HASH_KEY(g_cfg.remoteModel.c_str());
	}

	// model changed (a client joined and became the multiplayer character): make a new copy
	static void CheckRemoteModel(Remote& r, const PlayerState& st)
	{
		if (!r.ped || !r.model || !S::DOES_CHAR_EXIST(r.ped)) return;
		if (WantedRemoteModel(st) == r.model || S::IS_CHAR_IN_ANY_CAR(r.ped)) return;
		Log("model: %s changed character (%08X -> %08X)", r.name, r.model, WantedRemoteModel(st));
		if (r.blip && S::DOES_BLIP_EXIST(r.blip)) S::REMOVE_BLIP(r.blip);
		r.blip = 0;
		g_pc.deletes++, S::DELETE_CHAR(&r.ped);
		r.ped = 0; r.model = 0; r.moveState = -1; r.varSet = false;
	}

	static void ApplyRemoteClothes(Remote& r, const PlayerState& st)
	{
		if (!st.model || st.model != r.model) return; // clothes only fit the model they were read from
		if (r.varSet && std::memcmp(r.var, st.var, sizeof r.var) == 0) return;
		for (int c = 0; c < 11; c++) S::SET_CHAR_COMPONENT_VARIATION(r.ped, c, st.var[c][0], st.var[c][1]);
		std::memcpy(r.var, st.var, sizeof r.var); r.varSet = true;
	}

	// ------------------------------------------------------------ ragdolls
	// Returns true while the copy is (or should stay) ragdolled: the walking code leaves it alone.
	static bool ApplyRagdoll(Remote& r, bool want, const Sample& s)
	{
		Ped p = r.ped;
		bool is = S::IS_PED_RAGDOLL(p);
		if (want)
		{
			if (!is && !r.ragdolling)
			{
				if (S::IS_CHAR_IN_ANY_CAR(p)) return false;
				S::SWITCH_PED_TO_RAGDOLL(p, 1000, 8000, false, false, false, false);
				r.ragdolling = true;
				Log("copy %s: ragdoll like the real one", r.name[0] ? r.name : "of npc");
			}
			return true;
		}
		if (r.ragdolling)
		{
			r.ragdolling = false; r.moveState = -1;
			if (is) S::SWITCH_PED_TO_ANIMATED(p, true);
			// it may have rolled somewhere else than the real one
			float x, y, z; S::GET_CHAR_COORDINATES(p, &x, &y, &z);
			if ((s.pos - V3(x, y, z)).Len() > 2.5f) S::SET_CHAR_COORDINATES_NO_OFFSET(p, s.pos.x, s.pos.y, s.pos.z);
		}
		return false;
	}

	// ------------------------------------------------------------ phone / crouch / cover (players and NPC copies)
	// Cover is shown as crouching where the real one is (the cover tasks walk to a cover point of their own).
	static void ApplyPosture(Remote& r, bool duck, bool phone, bool cover, double now)
	{
		Ped p = r.ped;
		if (!p || S::IS_CHAR_IN_ANY_CAR(p)) return;
		uint8_t posture = (duck ? 1 : 0) | (phone ? 2 : 0) | (cover ? 4 : 0);
		if (posture != r.posture && r.name[0]) Log("copy of %s: %s%s%s%s", r.name, duck ? "crouching " : "", phone ? "on the phone " : "", cover ? "in cover " : "", posture ? "" : "standing normally");
		r.posture = posture;
		if (phone)
		{
			int sub = 0;
			bool has = S::GET_MOBILE_PHONE_TASK_SUB_TASK(p, &sub);
			if (!r.phoneOn || (!has && now - r.phoneTaskMs > 2000.0)) { S::TASK_USE_MOBILE_PHONE(p, true); r.phoneOn = true; r.phoneTaskMs = now; }
		}
		else if (r.phoneOn) { S::TASK_USE_MOBILE_PHONE(p, false); r.phoneOn = false; }
		if ((duck || cover) && now - r.duckMs > 300.0) { S::SET_CHAR_DUCKING_TIMED(p, 800); r.duckMs = now; }
	}

	// ------------------------------------------------------------ car radio
	static uint8_t g_radioSeq = 0;         // bumped when our player changes the station themselves
	static int g_lastStation = -1;         // what our radio played last frame (-1 = not in a car)
	static int g_expectStation = -1;       // a station we tuned to for the others (not "our" change)
	static Vehicle g_radioCar = 0;

	static int MyStation(Ped me)
	{
		if (!S::IS_CHAR_IN_ANY_CAR(me)) return -1;
		unsigned int st = S::GET_PLAYER_RADIO_STATION_INDEX();
		return st < 100 ? (int)st : -1; // radio off / no radio
	}

	static void CaptureRadio(PlayerState& st, Ped me)
	{
		int now = MyStation(me);
		Vehicle car = 0; if (S::IS_CHAR_IN_ANY_CAR(me)) S::STORE_CAR_CHAR_IS_IN_NO_SAVE(me, &car);
		if (now >= 0 && car == g_radioCar && g_lastStation >= 0 && now != g_lastStation && now != g_expectStation && !S::IS_RADIO_RETUNING())
			g_radioSeq++;
		if (now == g_expectStation) g_expectStation = -1;
		g_lastStation = now;
		st.radio = (uint8_t)(now < 0 ? 0xFF : now);
		st.radioSeq = g_radioSeq;
	}

	static void Tune(int station)
	{
		if (station < 0 || S::IS_RADIO_RETUNING()) return;
		g_expectStation = station;
		S::RETUNE_RADIO_TO_STATION_INDEX((unsigned)station);
	}

	// Same car = same station. Whoever changes the station (host or client), everyone in that car follows. When the
	// stations disagree without anyone having just changed it (getting in, a lost packet), the host's one wins.
	static void UpdateRadio(Ped me)
	{
		static double mismatchSince = 0, nextTry = 0, followUntil = 0;
		static int tries = 0, lastTarget = -1;
		double now = NowMs();
		Vehicle car = 0; if (S::IS_CHAR_IN_ANY_CAR(me) && !S::IS_CHAR_GETTING_IN_TO_A_CAR(me)) S::STORE_CAR_CHAR_IS_IN_NO_SAVE(me, &car);
		if (car != g_radioCar) { mismatchSince = 0; nextTry = 0; tries = 0; }
		g_radioCar = car;
		int mine = MyStation(me);
		bool client = g_cfg.net.mode == NetMode::Client;
		int hostStation = -1;
		static uint8_t mySeqSeen = 0; static double myChangeMs = 0;
		if (g_radioSeq != mySeqSeen) { mySeqSeen = g_radioSeq; myChangeMs = now; } // we changed it: the others follow us for a while
		for (int i = 0; i < 256; i++)
		{
			Remote& r = g_remotes[i];
			if (!r.active || r.interp.Empty()) continue;
			const PlayerState& st = r.interp.Newest();
			bool changed = r.radioInit && st.radioSeq != r.radioSeqSeen;
			r.radioSeqSeen = st.radioSeq; r.radioInit = true;
			if (!car || st.radio == 0xFF || !r.ped || !S::DOES_CHAR_EXIST(r.ped)) continue;
			if (r.car != car && !S::IS_CHAR_IN_CAR(r.ped, car)) continue;
			if (i == kHostId) hostStation = st.radio;
			if (changed)
			{
				// they turned the dial: take their station (and don't pull it back to the host's for a few seconds)
				followUntil = now + 4000.0;
				if (mine != st.radio && !S::IS_RADIO_RETUNING()) { Tune(st.radio); Log("radio: %s changed the station to %u - following", r.name, st.radio); }
				lastTarget = st.radio;
			}
		}
		if (!client || hostStation < 0 || !car || mine < 0) { mismatchSince = 0; return; }
		if (mine == hostStation || now < followUntil || now - myChangeMs < 4000.0) { mismatchSince = 0; if (mine == hostStation) tries = 0; return; }
		if (hostStation != lastTarget) { lastTarget = hostStation; tries = 0; }
		if (!mismatchSince) mismatchSince = now;
		// disagreeing for a while with nobody changing it: the host's station wins
		if (now - mismatchSince < 1500.0 || now < nextTry || tries >= 5 || S::IS_RADIO_RETUNING()) return;
		Tune(hostStation); tries++; nextTry = now + 2500.0;
		Log("radio: following the host's station %d (ours was %d)", hostStation, mine);
	}

	// ------------------------------------------------------------ per frame
	static void UpdateAppearance(double now, Ped me)
	{
		UpdateOwnModel(me, now);
		if (NetIsMultiplayer()) UpdateRadio(g_me ? g_me : me);
	}
}
