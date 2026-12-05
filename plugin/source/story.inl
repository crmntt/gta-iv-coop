// Story sync: what the host's mission shows and says is shown and said on every game.
// Included into dllmain.cpp after cutscenes.inl.
//
//  * Dialogue. Mission scripts ask the always-running "speechcontrol" script to play conversations. That script was
//    loaded before our native-table hooks, so its calls skip the table: we catch them with CPU hardware breakpoints
//    on the four conversation natives (NEW / ADD_NEW_CONVERSATION_SPEAKER / ADD_LINE_TO_CONVERSATION /
//    START_SCRIPT_CONVERSATION) and send the whole conversation. Clients rebuild it with their copies of the
//    speakers (the host's Niko, Roman...) and start it, so the voices and subtitles play for everyone.
//  * Mission text, extra text banks, phone HUD items: the mission's PRINT_* / REQUEST_ADDITIONAL_TEXT / ...
//    calls are wrapped in the native table and replayed on clients as-is.
//  * Items: weapons and money the mission gives the host's player are given to each client's own player too.
//  * Animations: TASK_PLAY_ANIM* on the host's player or a shared mission character (also inside task sequences)
//    play on the copies; the copy's walking code leaves it alone while it plays.
//  * Realtime (in-engine) scenes: while the mission runs scripted cameras, the host streams its screen camera
//    (position, rotation, field of view) and the clients look through the same camera, with the widescreen
//    bars, their own character hidden and their controls off - until the host's scene ends.
namespace coop
{
	enum StoryOp : uint8_t { SO_NATIVE = 1, SO_CONV = 2, SO_CAM = 3, SO_GLOBAL = 4, SO_SKY = 5 };
	enum TargetKind : uint8_t { TK_NONE = 0, TK_PLAYER = 1, TK_NET = 2, TK_SELF = 3 };

#pragma pack(push, 1)
	struct StoryNative           // a native to replay
	{
		uint32_t serial;
		uint8_t op;              // SO_NATIVE
		uint8_t argc;
		uint8_t strMask;         // bit i: args[i] is a string (index into strs, in order)
		uint8_t targetKind;      // TargetKind for args[pedArg]
		int8_t pedArg;           // which argument is the character (-1 none)
		uint8_t pad[3];
		uint32_t target;         // player id or world netId
		uint32_t hash;
		uint32_t args[10];
		char strs[3][32];
	};
	struct ConvSpeaker { uint8_t id; uint8_t kind; uint16_t pad; uint32_t target; char voice[20]; };
	struct ConvLine { int32_t speaker; char root[16]; char label[24]; int32_t a, b; };
	constexpr int kConvSpeakers = 8, kConvLines = 16;
	struct StoryConv
	{
		uint32_t serial;
		uint8_t op;              // SO_CONV
		uint8_t nSpk, nLines;
		uint8_t startA, startB;  // START_SCRIPT_CONVERSATION flags
		uint8_t pad[3];
		ConvSpeaker spk[kConvSpeakers];
		ConvLine line[kConvLines];
	};
	struct StoryGlobal        // a story flag the host's scripts changed (e.g. "Niko has a phone")
	{
		uint32_t serial;
		uint8_t op;              // SO_GLOBAL
		uint8_t pad[3];
		int32_t index, value;
	};
	struct StoryCam
	{
		uint32_t serial;         // 0: not deduplicated (latest wins)
		uint8_t op;              // SO_CAM
		uint8_t active, widescreen, pad;
		float pos[3], rot[3], fov;
	};
	struct StorySky            // the host's clock and weather (everyone shares one sky)
	{
		uint32_t serial;         // 0: latest wins
		uint8_t op;              // SO_SKY
		uint8_t hour, minute;
		int8_t weather;
	};
#pragma pack(pop)
	static_assert(sizeof(WorldHeader) + sizeof(StoryConv) <= kMaxWorldPacket, "conversation packet too big");

	// ------------------------------------------------------------ shared helpers
	static uint32_t g_storySerial = 0;
	struct PendingSend { std::vector<uint8_t> data; double at; int left; };
	static std::vector<PendingSend> g_storyOut; // host: each message goes out twice (UDP may drop one)

	static bool StoryActive() { return g_cfg.net.mode == NetMode::Host && NetGetStats().connectedPlayers > 0; }

	static void StorySend(const void* body, int len)
	{
		std::vector<uint8_t> buf(sizeof(WorldHeader) + len);
		auto* wh = (WorldHeader*)buf.data();
		wh->h.type = PKT_STORY; wh->count = 1; wh->timeMs = (uint32_t)NowMs();
		std::memcpy(buf.data() + sizeof(WorldHeader), body, len);
		NetSendWorld(buf.data(), (int)buf.size());
		g_storyOut.push_back({ buf, NowMs() + 120.0, 1 });
	}

	static void CallNativeRaw(uint32_t hash, const uint32_t* args, int argc, uint32_t* ret = nullptr)
	{
		NativeContext ctx;
		for (int i = 0; i < argc; i++) ctx.Push(args[i]);
		NativeFn fn = (NativeFn)CTheScripts::FindNativeAddress(hash);
		if (fn) fn(&ctx);
		if (ret) *ret = ctx.GetResult<uint32_t>();
	}

	// the script thread running right now ("" for our own calls)
	static bool CalledByScript()
	{
		uint32_t th = CTheScripts::m_pCurrentThread;
		return th && ((const char*)th)[0x70] != 0;
	}

	// host: a character handle -> something every game can find
	static bool PedRef(int ped, uint8_t& kind, uint32_t& target)
	{
		if (!ped) return false;
		if (ped == (int)g_me) { kind = TK_PLAYER; target = kHostId; return true; }
		auto it = g_ownedPeds.find(ped);
		if (it != g_ownedPeds.end()) { kind = TK_NET; target = it->second.netId; return true; }
		for (int i = 0; i < 256; i++) if (g_remotes[i].active && g_remotes[i].ped == ped) { kind = TK_PLAYER; target = (uint32_t)i; return true; }
		for (auto& kv : g_proxies) if (kv.second.puppet.ped == ped) { kind = TK_NET; target = kv.first; return true; }
		return false;
	}

	// client: back to a handle here (and the copy's walking state, to pause it during animations)
	static Ped ResolveRef(uint8_t kind, uint32_t target, Remote** copy = nullptr)
	{
		if (copy) *copy = nullptr;
		if (kind == TK_SELF) return g_me;
		if (kind == TK_PLAYER)
		{
			if (target == NetGetStats().myId) return g_me;
			Remote& r = g_remotes[target & 0xFF];
			if (!r.active || !r.ped || !S::DOES_CHAR_EXIST(r.ped)) return 0;
			if (copy) *copy = &r;
			return r.ped;
		}
		if (kind == TK_NET)
		{
			auto it = g_proxies.find(target);
			if (it == g_proxies.end() || !it->second.puppet.ped || !S::DOES_CHAR_EXIST(it->second.puppet.ped)) return 0;
			if (copy) *copy = &it->second.puppet;
			return it->second.puppet.ped;
		}
		return 0;
	}

	// ------------------------------------------------------------ host: wrapped natives
	enum FwdKind : uint8_t
	{
		FK_PLAIN,      // replay as-is
		FK_ANIM,       // character animation: arg 0 is the character (0 = inside a task sequence)
		FK_ITEM,       // given to the host's player -> each client's own player
		FK_SCORE,      // ADD_SCORE(player, n) for the host's player -> each client's own player
		FK_SEQ_OPEN, FK_SEQ_CLOSE, FK_SEQ_PERFORM,
		FK_CAMS,       // ACTIVATE_SCRIPTED_CAMS: a realtime scene starts / ends
		FK_WIDE,       // SET_WIDESCREEN_BORDERS: sent with the camera
	};
	struct FwdNative { uint32_t hash; const char* name; uint8_t argc; uint8_t strMask; FwdKind kind; NativeFn orig; uint32_t sent; };
	static FwdNative g_fwd[] = {
		{ NATIVE_PRINT, "PRINT", 3, 1, FK_PLAIN },
		{ NATIVE_PRINT_NOW, "PRINT_NOW", 3, 1, FK_PLAIN },
		{ NATIVE_PRINT_BIG, "PRINT_BIG", 3, 1, FK_PLAIN },
		{ NATIVE_PRINT_HELP, "PRINT_HELP", 1, 1, FK_PLAIN },
		{ NATIVE_PRINT_HELP_FOREVER, "PRINT_HELP_FOREVER", 1, 1, FK_PLAIN },
		{ NATIVE_PRINT_HELP_WITH_NUMBER, "PRINT_HELP_WITH_NUMBER", 2, 1, FK_PLAIN },
		{ NATIVE_PRINT_WITH_NUMBER, "PRINT_WITH_NUMBER", 4, 1, FK_PLAIN },
		{ NATIVE_PRINT_WITH_NUMBER_NOW, "PRINT_WITH_NUMBER_NOW", 4, 1, FK_PLAIN },
		{ NATIVE_PRINT_STRING_IN_STRING, "PRINT_STRING_IN_STRING", 4, 3, FK_PLAIN },
		{ NATIVE_PRINT_STRING_IN_STRING_NOW, "PRINT_STRING_IN_STRING_NOW", 4, 3, FK_PLAIN },
		{ NATIVE_CLEAR_HELP, "CLEAR_HELP", 0, 0, FK_PLAIN },
		{ NATIVE_CLEAR_PRINTS, "CLEAR_PRINTS", 0, 0, FK_PLAIN },
		{ NATIVE_CLEAR_THIS_PRINT, "CLEAR_THIS_PRINT", 1, 1, FK_PLAIN },
		{ NATIVE_REQUEST_ADDITIONAL_TEXT, "REQUEST_ADDITIONAL_TEXT", 2, 1, FK_PLAIN },
		{ NATIVE_SET_PHONE_HUD_ITEM, "SET_PHONE_HUD_ITEM", 3, 2, FK_PLAIN },
		{ NATIVE_ABORT_SCRIPTED_CONVERSATION, "ABORT_SCRIPTED_CONVERSATION", 1, 0, FK_PLAIN },
		{ NATIVE_REQUEST_ANIMS, "REQUEST_ANIMS", 1, 1, FK_PLAIN },
		{ NATIVE_TASK_PLAY_ANIM, "TASK_PLAY_ANIM", 9, 6, FK_ANIM },
		{ NATIVE_TASK_PLAY_ANIM_UPPER_BODY, "TASK_PLAY_ANIM_UPPER_BODY", 9, 6, FK_ANIM },
		{ NATIVE_TASK_PLAY_ANIM_NON_INTERRUPTABLE, "TASK_PLAY_ANIM_NON_INTERRUPTABLE", 9, 6, FK_ANIM },
		{ NATIVE_TASK_PLAY_ANIM_SECONDARY, "TASK_PLAY_ANIM_SECONDARY", 9, 6, FK_ANIM },
		{ NATIVE_TASK_PLAY_ANIM_SECONDARY_UPPER_BODY, "TASK_PLAY_ANIM_SECONDARY_UPPER_BODY", 9, 6, FK_ANIM },
		{ NATIVE_TASK_PLAY_ANIM_WITH_FLAGS, "TASK_PLAY_ANIM_WITH_FLAGS", 6, 6, FK_ANIM },
		{ NATIVE_TASK_PLAY_ANIM_FACIAL, "TASK_PLAY_ANIM_FACIAL", 7, 6, FK_ANIM },
		{ NATIVE_SAY_AMBIENT_SPEECH, "SAY_AMBIENT_SPEECH", 5, 2, FK_ANIM },            // a character says a line (replayed by the copy)
		{ NATIVE_SAY_AMBIENT_SPEECH_WITH_VOICE, "SAY_AMBIENT_SPEECH_WITH_VOICE", 6, 6, FK_ANIM },
		{ NATIVE_GIVE_WEAPON_TO_CHAR, "GIVE_WEAPON_TO_CHAR", 4, 0, FK_ITEM },
		{ NATIVE_REMOVE_ALL_CHAR_WEAPONS, "REMOVE_ALL_CHAR_WEAPONS", 1, 0, FK_ITEM },
		{ NATIVE_REMOVE_WEAPON_FROM_CHAR, "REMOVE_WEAPON_FROM_CHAR", 2, 0, FK_ITEM },
		{ NATIVE_ADD_ARMOUR_TO_CHAR, "ADD_ARMOUR_TO_CHAR", 2, 0, FK_ITEM },
		{ NATIVE_ADD_SCORE, "ADD_SCORE", 2, 0, FK_SCORE },
		{ NATIVE_OPEN_SEQUENCE_TASK, "OPEN_SEQUENCE_TASK", 1, 0, FK_SEQ_OPEN },
		{ NATIVE_CLOSE_SEQUENCE_TASK, "CLOSE_SEQUENCE_TASK", 1, 0, FK_SEQ_CLOSE },
		{ NATIVE_TASK_PERFORM_SEQUENCE, "TASK_PERFORM_SEQUENCE", 2, 0, FK_SEQ_PERFORM },
		{ NATIVE_ACTIVATE_SCRIPTED_CAMS, "ACTIVATE_SCRIPTED_CAMS", 2, 0, FK_CAMS },
		{ NATIVE_SET_WIDESCREEN_BORDERS, "SET_WIDESCREEN_BORDERS", 1, 0, FK_WIDE },
	};
	constexpr int kFwdCount = (int)(sizeof(g_fwd) / sizeof(g_fwd[0]));

	// host state
	static bool g_sceneCams = false, g_sceneWide = false;   // the mission's scripted cameras are on / widescreen bars
	static double g_sceneCamSendMs = 0, g_sceneEndMs = 0;
	static double g_globResendMs = 0;
	static std::unordered_map<int, uint32_t> g_globOrig; // client: story flags the host overwrote -> our own values

	// client left the session: our own story's flags come back (the host's progress isn't ours)
	static void RestoreStoryGlobals()
	{
		uint32_t* g = CTheScripts::m_aGlobalVariables;
		if (g) for (auto& kv : g_globOrig) { Log("story: global [%d] back to our own %d", kv.first, (int)kv.second); g[kv.first] = kv.second; }
		g_globOrig.clear();
	}
	static bool g_seqBuilding = false;
	static int* g_seqVar = nullptr;
	static std::vector<StoryNative> g_seqTmp;
	static std::unordered_map<int, std::vector<StoryNative>> g_seqAnims; // task sequence -> the animations in it

	static StoryNative MakeNative(const FwdNative& F, const uint32_t* a)
	{
		StoryNative m{};
		m.op = SO_NATIVE; m.hash = F.hash; m.argc = F.argc; m.strMask = F.strMask; m.pedArg = -1;
		int si = 0;
		for (int i = 0; i < F.argc && i < 10; i++)
		{
			m.args[i] = a[i];
			if ((F.strMask >> i) & 1)
			{
				const char* s = (const char*)a[i];
				if (si < 3 && s && !IsBadReadPtr(s, 1)) strncpy_s(m.strs[si], s, _TRUNCATE);
				m.args[i] = (uint32_t)si++;
			}
		}
		return m;
	}
	static void SendNative(StoryNative m) { m.serial = ++g_storySerial; StorySend(&m, sizeof m); }

	static void HandleFwd(int idx, IVNativeCallContext* c)
	{
		HookTime ht_;
		FwdNative& F = g_fwd[idx];
		uint32_t a[12]{};
		if (c->m_pArgs) std::memcpy(a, c->m_pArgs, 4 * (std::min)(12u, c->m_nArgCount));
		F.orig(c);
		if (!StoryActive() || !CalledByScript()) return;
		bool mission = g_hostMission;
		switch (F.kind)
		{
		case FK_PLAIN:
			// text banks and animation sets are loaded before the script sets its mission flag
			if (!mission && F.hash != NATIVE_REQUEST_ADDITIONAL_TEXT && F.hash != NATIVE_REQUEST_ANIMS) return;
			{
				// scripts repeat these every frame (bowling clears its help texts 60 times a second): send each
				// one at most once a second; a print after a clear (or the other way round) always goes out
				static std::unordered_map<std::string, double> recentClear, recentOther;
				StoryNative m = MakeNative(F, a);
				bool isClear = F.hash == NATIVE_CLEAR_THIS_PRINT || F.hash == NATIVE_CLEAR_HELP || F.hash == NATIVE_CLEAR_PRINTS;
				std::string key((const char*)&m.hash, 4);
				key.append((const char*)m.args, sizeof m.args);
				key.append((const char*)m.strs, sizeof m.strs);
				auto& mine = isClear ? recentClear : recentOther;
				double t = NowMs();
				auto it = mine.find(key);
				if (it != mine.end() && t - it->second < 1000.0) return;
				if (mine.size() > 256) mine.clear();
				mine[key] = t;
				(isClear ? recentOther : recentClear).clear();
				SendNative(m); F.sent++;
			}
			break;
		case FK_ANIM:
		{
			if (!mission) return;
			StoryNative m = MakeNative(F, a);
			m.pedArg = 0;
			if (a[0] == 0) { if (g_seqBuilding) g_seqTmp.push_back(m); return; } // part of a task sequence
			if (!PedRef((int)a[0], m.targetKind, m.target)) return;
			SendNative(m); F.sent++;
			break;
		}
		case FK_ITEM:
			if (!mission || a[0] != (uint32_t)g_me) return;
			{ StoryNative m = MakeNative(F, a); m.pedArg = 0; m.targetKind = TK_SELF; SendNative(m); F.sent++; }
			break;
		case FK_SCORE:
		{
			if (!mission) return;
			Player me = S::CONVERT_INT_TO_PLAYERINDEX(S::GET_PLAYER_ID());
			if (a[0] != (uint32_t)me) return;
			StoryNative m = MakeNative(F, a); m.pedArg = -2; // -2: argument 0 is our player index
			SendNative(m); F.sent++;
			break;
		}
		case FK_SEQ_OPEN:
			g_seqBuilding = true; g_seqTmp.clear(); g_seqVar = (int*)a[0];
			break;
		case FK_SEQ_CLOSE:
			if (g_seqBuilding) { if (!g_seqTmp.empty()) g_seqAnims[(int)a[0]] = g_seqTmp; else g_seqAnims.erase((int)a[0]); }
			g_seqBuilding = false; g_seqTmp.clear();
			break;
		case FK_SEQ_PERFORM:
		{
			if (!mission) return;
			auto it = g_seqAnims.find((int)a[1]);
			if (it == g_seqAnims.end()) return;
			uint8_t kind; uint32_t target;
			if (!PedRef((int)a[0], kind, target)) return;
			for (auto m : it->second) { m.targetKind = kind; m.target = target; SendNative(m); }
			F.sent++;
			break;
		}
		case FK_CAMS:
			if (!mission) return;
			if ((a[0] & 0xFF) != 0) { if (!g_sceneCams) Log("story: realtime scene starts (scripted cameras on)"); g_sceneCams = true; }
			else { if (g_sceneCams) { Log("story: realtime scene ends"); g_sceneEndMs = NowMs(); } g_sceneCams = false; }
			g_sceneCamSendMs = 0;
			break;
		case FK_WIDE:
			g_sceneWide = (a[0] & 0xFF) != 0;
			break;
		}
	}

	template <int I> static void __cdecl FwdThunk(IVNativeCallContext* c) { HandleFwd(I, c); }
	template <int... Is> struct FwdThunkTable { static NativeFn Get(int i) { static const NativeFn t[] = { &FwdThunk<Is>... }; return t[i]; } };
	using FwdThunks = FwdThunkTable<0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35>;
	static_assert(kFwdCount == 36, "update the story thunk list");

	static void RegisterStoryHooks()
	{
		for (int k = 0; k < kFwdCount; k++) AddNativeHook(g_fwd[k].hash, FwdThunks::Get(k), &g_fwd[k].orig, g_fwd[k].name);
	}

	// ------------------------------------------------------------ host: conversations (hardware breakpoints)
	static StoryConv g_convBuild{};
	static bool g_convPending = false;

	static std::string CtxStr(IVNativeCallContext* c, int i)
	{
		uint32_t v = ((uint32_t*)c->m_pArgs)[i];
		const char* s = (const char*)v;
		if (!v || IsBadReadPtr(s, 1)) return "";
		char b[32]{}; strncpy_s(b, s, _TRUNCATE);
		return b;
	}
	static uint32_t CtxArg(IVNativeCallContext* c, int i) { return ((uint32_t*)c->m_pArgs)[i]; }

	static void OnConvNew(IVNativeCallContext*) { g_convBuild = StoryConv{}; g_convBuild.op = SO_CONV; }
	static void OnConvSpeaker(IVNativeCallContext* c)
	{
		if (g_convBuild.nSpk >= kConvSpeakers) return;
		ConvSpeaker& s = g_convBuild.spk[g_convBuild.nSpk++];
		s.id = (uint8_t)CtxArg(c, 0);
		if (!PedRef((int)CtxArg(c, 1), s.kind, s.target)) s.kind = TK_NONE;
		strncpy_s(s.voice, CtxStr(c, 2).c_str(), _TRUNCATE);
	}
	static void OnConvLine(IVNativeCallContext* c)
	{
		if (g_convBuild.nLines >= kConvLines) return;
		ConvLine& l = g_convBuild.line[g_convBuild.nLines++];
		l.speaker = (int32_t)CtxArg(c, 0);
		strncpy_s(l.root, CtxStr(c, 1).c_str(), _TRUNCATE);
		strncpy_s(l.label, CtxStr(c, 2).c_str(), _TRUNCATE);
		l.a = (int32_t)CtxArg(c, 3); l.b = (int32_t)CtxArg(c, 4);
	}
	static void OnConvStart(IVNativeCallContext* c)
	{
		g_convBuild.startA = (uint8_t)CtxArg(c, 0); g_convBuild.startB = (uint8_t)CtxArg(c, 1);
		if (g_convBuild.nLines) g_convPending = true; // sent from the frame update, not from inside the breakpoint
	}

	// ------------------------------------------------------------ client: missions start only on the host
	// The story's mission launcher is the "main" script: when Niko walks into a mission marker it calls
	// REQUEST_SCRIPT / START_NEW_SCRIPT("Roman2"...). It doesn't care about the mission flag we set, so on a
	// client in a session those calls from "main" are skipped (hardware breakpoints, like the conversations:
	// main started before our hooks). It just keeps waiting for the script, and works again when we leave.
	static double g_blockedUntil = 0;
	static char g_blockedName[32] = "";
	// story missions are named contact + number (+ letter): Roman2, Jacob1, Finale1a. Helpers (deatharrestHelp) aren't.
	static bool IsMissionScriptName(const char* n)
	{
		int i = 0;
		while (std::isalpha((unsigned char)n[i])) i++;
		if (i < 3 || !std::isdigit((unsigned char)n[i])) return false;
		while (std::isdigit((unsigned char)n[i])) i++;
		if (std::isalpha((unsigned char)n[i])) i++;
		return n[i] == 0;
	}
	static bool BlockMainScriptStart(IVNativeCallContext* c)
	{
		if (g_cfg.net.mode != NetMode::Client || !NetGetStats().joined) return false;
		uint32_t th = CTheScripts::m_pCurrentThread;
		if (!th || std::strcmp(ThreadName(th), "main") != 0) return false;
		const char* name = (const char*)((uint32_t*)c->m_pArgs)[0];
		char n[32] = "?";
		MEMORY_BASIC_INFORMATION mi{};
		if (name && VirtualQuery(name, &mi, sizeof mi) && mi.State == MEM_COMMIT) strncpy_s(n, name, _TRUNCATE);
		if (!IsMissionScriptName(n))
		{
			static std::string lastOk;
			if (lastOk != n) { lastOk = n; Log("missions: main starts %s (not a mission, allowed)", n); }
			return false;
		}
		g_hwbpSkip = true;
		double now = NowMs();
		if (std::strcmp(n, g_blockedName) != 0 || now > g_blockedUntil + 10000.0) Log("missions: blocked %s here - only the host starts missions", n);
		strncpy_s(g_blockedName, n, _TRUNCATE);
		g_blockedUntil = now + 4000.0;
		return true;
	}
	static void OnBlockStartScript(IVNativeCallContext* c) { if (BlockMainScriptStart(c) && c->m_pReturn) *(int*)c->m_pReturn = 0; }
	static const char* BlockedMissionText(double now)
	{
		if (now > g_blockedUntil) return "";
		static char line[96];
		std::snprintf(line, sizeof line, "Only the host can start missions (%s)", g_blockedName);
		return line;
	}
	static void InstallMissionBlockBreakpoints()
	{
		struct { uint32_t hash; const char* name; void(*cb)(IVNativeCallContext*); } want[2] = {
			{ NATIVE_START_NEW_SCRIPT, "START_NEW_SCRIPT", OnBlockStartScript },
			{ NATIVE_START_NEW_SCRIPT_WITH_ARGS, "START_NEW_SCRIPT_WITH_ARGS", OnBlockStartScript },
		};
		g_hwbpCount = 0;
		for (auto& w : want)
		{
			uint32_t fn = CTheScripts::FindNativeAddress(w.hash);
			if (!fn) { Log("missions: no handler for %s", w.name); continue; }
			g_hwbp[g_hwbpCount++] = { fn, w.name, 0, w.cb };
		}
		InstallHwBps();
	}

	static void InstallConversationBreakpoints()
	{
		struct { uint32_t hash; const char* name; void(*cb)(IVNativeCallContext*); } want[4] = {
			{ NATIVE_NEW_SCRIPTED_CONVERSATION, "NEW_SCRIPTED_CONVERSATION", OnConvNew },
			{ NATIVE_ADD_NEW_CONVERSATION_SPEAKER, "ADD_NEW_CONVERSATION_SPEAKER", OnConvSpeaker },
			{ NATIVE_ADD_LINE_TO_CONVERSATION, "ADD_LINE_TO_CONVERSATION", OnConvLine },
			{ NATIVE_START_SCRIPT_CONVERSATION, "START_SCRIPT_CONVERSATION", OnConvStart },
		};
		g_hwbpCount = 0;
		for (auto& w : want)
		{
			uint32_t fn = 0;
			for (int k = 0; k < kTraceCount; k++) if (g_traceEnts[k].hash == w.hash && g_traceEnts[k].orig) fn = (uint32_t)g_traceEnts[k].orig;
			if (!fn) fn = CTheScripts::FindNativeAddress(w.hash);
			if (!fn) { Log("story: no handler for %s", w.name); continue; }
			g_hwbp[g_hwbpCount++] = { fn, w.name, 0, w.cb };
		}
		InstallHwBps();
	}

	// ------------------------------------------------------------ host: per frame
	static void UpdateStoryHost(double now)
	{
		if (!StoryActive()) { g_convPending = false; return; }
		if (g_convPending)
		{
			g_convPending = false;
			if (g_hostMission)
			{
				StoryConv m = g_convBuild;
				m.serial = ++g_storySerial;
				StorySend(&m, sizeof m);
				Log("story: conversation %s/%s (%d lines, %d speakers) sent", m.line[0].root, m.line[0].label, m.nLines, m.nSpk);
			}
		}
		// realtime scene camera: whatever is on the host's screen
		bool scene = g_sceneCams && g_hostMission && !CCutsceneMgr::IsRunning();
		bool tail = !scene && now - g_sceneEndMs < 1000.0; // keep saying "over" for a second
		if ((scene || tail) && now - g_sceneCamSendMs >= 33.0)
		{
			g_sceneCamSendMs = now;
			StoryCam m{};
			m.op = SO_CAM; m.active = scene ? 1 : 0; m.widescreen = g_sceneWide ? 1 : 0;
			Scripting::Cam root = 0; S::GET_ROOT_CAM(&root);
			if (root)
			{
				S::GET_CAM_POS(root, &m.pos[0], &m.pos[1], &m.pos[2]);
				S::GET_CAM_ROT(root, &m.rot[0], &m.rot[1], &m.rot[2]);
				S::GET_CAM_FOV(root, &m.fov);
			}
			std::vector<uint8_t> buf(sizeof(WorldHeader) + sizeof m);
			auto* wh = (WorldHeader*)buf.data(); wh->h.type = PKT_STORY; wh->count = 1; wh->timeMs = (uint32_t)now;
			std::memcpy(buf.data() + sizeof(WorldHeader), &m, sizeof m);
			NetSendWorld(buf.data(), (int)buf.size()); // not repeated: the next one replaces it
		}
		// clock and weather: once a second (not repeated, the next one replaces it)
		static double lastSky = 0;
		if (now - lastSky >= 1000.0)
		{
			lastSky = now;
			StorySky m{}; m.op = SO_SKY;
			int h = 0, mi = 0, w = 0; S::GET_TIME_OF_DAY(&h, &mi); S::GET_CURRENT_WEATHER(&w);
			m.hour = (uint8_t)h; m.minute = (uint8_t)mi; m.weather = (int8_t)w;
			uint8_t buf[sizeof(WorldHeader) + sizeof(StorySky)]{};
			auto* wh = (WorldHeader*)buf; wh->h.type = PKT_STORY; wh->count = 1; wh->timeMs = (uint32_t)now;
			std::memcpy(buf + sizeof(WorldHeader), &m, sizeof m);
			NetSendWorld(buf, (int)sizeof buf);
		}
		// story globals (sync_globals in the ini): mirror changes
		static double lastGlob = 0;
		static std::unordered_map<int, uint32_t> sentGlob;
		if (now - lastGlob > 500.0 && CTheScripts::m_aGlobalVariables)
		{
			lastGlob = now;
			for (int idx : g_cfg.syncGlobals)
			{
				uint32_t v = CTheScripts::m_aGlobalVariables[idx];
				auto it = sentGlob.find(idx);
				bool resend = now - g_globResendMs > 5000.0; // late joiners / lost packets
				if (it != sentGlob.end() && it->second == v && !resend) continue;
				sentGlob[idx] = v;
				StoryGlobal m{}; m.op = SO_GLOBAL; m.index = idx; m.value = (int32_t)v; m.serial = ++g_storySerial;
				StorySend(&m, sizeof m);
			}
			if (now - g_globResendMs > 5000.0) g_globResendMs = now;
		}
		// second copy of each reliable message
		for (auto it = g_storyOut.begin(); it != g_storyOut.end();)
		{
			if (now >= it->at) { NetSendWorld(it->data.data(), (int)it->data.size()); if (--it->left <= 0) { it = g_storyOut.erase(it); continue; } it->at = now + 120.0; }
			++it;
		}
	}

	// ------------------------------------------------------------ client
	static std::unordered_set<uint32_t> g_storySeen;
	static std::vector<StoryNative> g_storyQueue;      // natives waiting for something (anims loading, copy not there yet)
	struct QueuedConv { StoryConv m; double since; };
	static std::vector<QueuedConv> g_convQueue;
	static StoryCam g_camRecv{};
	static double g_camRecvMs = 0;
	static int g_clientCam = 0;
	static bool g_clientScene = false;
	static float g_camCur[7]{};

	static StorySky g_skyRecv{};
	static double g_skyRecvMs = 0;
	static bool g_weatherForced = false;
	static int g_weatherSet = -1;

	// client: take the host's clock and weather. Our clock keeps running on its own (same speed as the host's), so
	// it is only set when it drifts more than 2 game minutes. The weather is held on the host's (FORCE_WEATHER keeps
	// our game from changing it by itself) and given back to our game when we leave.
	static void UpdateSkyClient(double now)
	{
		if (!g_skyRecvMs || now - g_skyRecvMs > 5000.0) return;
		const StorySky& m = g_skyRecv;
		if (m.hour > 23 || m.minute > 59) return;
		int h = 0, mi = 0; S::GET_TIME_OF_DAY(&h, &mi);
		int diff = std::abs((h * 60 + mi) - (m.hour * 60 + m.minute)); diff = (std::min)(diff, 1440 - diff);
		if (diff > 2)
		{
			S::SET_TIME_OF_DAY(m.hour, m.minute);
			if (diff > 10) Log("sky: clock set to the host's %02d:%02d (ours was %02d:%02d)", m.hour, m.minute, h, mi);
		}
		if (m.weather >= 0 && m.weather != g_weatherSet)
		{
			int w = -1; S::GET_CURRENT_WEATHER(&w);
			if (!g_weatherForced) S::FORCE_WEATHER_NOW((unsigned)m.weather); // first time: straight away
			else S::FORCE_WEATHER((unsigned)m.weather);                        // later changes: blend like the host's
			Log("sky: weather %d -> %d (the host's)", w, (int)m.weather);
			g_weatherForced = true; g_weatherSet = m.weather;
		}
	}

	static void ReleaseSky()
	{
		if (g_weatherForced) { S::RELEASE_WEATHER(); Log("sky: weather back to our own game"); }
		g_weatherForced = false; g_weatherSet = -1; g_skyRecvMs = 0;
	}

	static bool FirstTime(uint32_t serial)
	{
		if (!serial) return true;
		if (g_storySeen.count(serial)) return false;
		if (g_storySeen.size() > 4000) g_storySeen.clear();
		g_storySeen.insert(serial);
		return true;
	}

	static void OnStoryPacket(const uint8_t* data, int len)
	{
		auto* wh = (const WorldHeader*)data;
		if (wh->ownerId != kHostId || g_cfg.net.mode != NetMode::Client) return;
		const uint8_t* body = data + sizeof(WorldHeader);
		int blen = len - (int)sizeof(WorldHeader);
		if (blen < 5) return;
		uint8_t op = body[4];
		if (op == SO_SKY && blen >= (int)sizeof(StorySky)) { std::memcpy(&g_skyRecv, body, sizeof g_skyRecv); g_skyRecvMs = NowMs(); return; }
		if (op == SO_CAM && blen >= (int)sizeof(StoryCam)) { std::memcpy(&g_camRecv, body, sizeof g_camRecv); g_camRecvMs = NowMs(); return; }
		if (op == SO_NATIVE && blen >= (int)sizeof(StoryNative))
		{
			StoryNative m; std::memcpy(&m, body, sizeof m);
			if (FirstTime(m.serial)) g_storyQueue.push_back(m);
			return;
		}
		if (op == SO_GLOBAL && blen >= (int)sizeof(StoryGlobal))
		{
			StoryGlobal m; std::memcpy(&m, body, sizeof m);
			uint32_t* g = CTheScripts::m_aGlobalVariables;
			if (g && m.index >= 0 && m.index < 200000 && g[m.index] != (uint32_t)m.value)
			{
				if (!g_globOrig.count(m.index)) g_globOrig[m.index] = g[m.index]; // our own story's value, given back when we leave
				Log("story: global [%d] %d -> %d (from the host)", m.index, (int)g[m.index], m.value);
				g[m.index] = (uint32_t)m.value;
			}
			return;
		}
		if (op == SO_CONV && blen >= (int)sizeof(StoryConv))
		{
			QueuedConv q; std::memcpy(&q.m, body, sizeof q.m); q.since = NowMs();
			if (FirstTime(q.m.serial)) g_convQueue.push_back(q);
		}
	}

	// true = done (or given up), false = try again next frame
	static bool ApplyStoryNative(StoryNative& m, double now, double& firstTry)
	{
		uint32_t a[10]; std::memcpy(a, m.args, sizeof a);
		for (int i = 0; i < m.argc && i < 10; i++)
			if ((m.strMask >> i) & 1) { int si = (int)m.args[i]; a[i] = (uint32_t)(si >= 0 && si < 3 ? m.strs[si] : ""); }
		bool speech = m.hash == NATIVE_SAY_AMBIENT_SPEECH || m.hash == NATIVE_SAY_AMBIENT_SPEECH_WITH_VOICE;
		bool anim = m.pedArg == 0 && m.targetKind != TK_SELF && m.targetKind != TK_NONE && !speech;
		Remote* copy = nullptr;
		if (m.pedArg == -2)
		{
			a[0] = (uint32_t)S::CONVERT_INT_TO_PLAYERINDEX(S::GET_PLAYER_ID());
		}
		else if (m.pedArg >= 0)
		{
			Ped p = ResolveRef(m.targetKind, m.target, &copy);
			if (!p) return now - firstTry > 3000.0; // the copy may not exist yet
			a[m.pedArg] = (uint32_t)p;
		}
		if (anim)
		{
			const char* set = m.strs[1];
			if (set[0] && !S::HAVE_ANIMS_LOADED(set)) { S::REQUEST_ANIMS(set); return now - firstTry > 5000.0; }
			if (copy) { copy->animUntil = now + 10000.0; copy->moveState = -1; }
		}
		g_pc.story++; CallNativeRaw(m.hash, a, m.argc);
		Log("story: replayed %08X %s %s%s", m.hash, m.strs[0], m.strs[1], m.pedArg >= 0 ? (anim ? " (animation)" : " (item)") : "");
		return true;
	}

	static bool StartConversation(const StoryConv& m)
	{
		Ped peds[kConvSpeakers]{};
		for (int i = 0; i < m.nSpk && i < kConvSpeakers; i++)
		{
			peds[i] = ResolveRef(m.spk[i].kind, m.spk[i].target);
			if (!peds[i]) peds[i] = g_me; // speaker not here: still play the line (from us)
		}
		S::NEW_SCRIPTED_CONVERSATION();
		for (int i = 0; i < m.nSpk && i < kConvSpeakers; i++)
		{
			uint32_t a[3] = { m.spk[i].id, (uint32_t)peds[i], (uint32_t)m.spk[i].voice };
			CallNativeRaw(NATIVE_ADD_NEW_CONVERSATION_SPEAKER, a, 3);
		}
		for (int i = 0; i < m.nLines && i < kConvLines; i++)
		{
			const ConvLine& l = m.line[i];
			uint32_t a[5] = { (uint32_t)l.speaker, (uint32_t)l.root, (uint32_t)l.label, (uint32_t)l.a, (uint32_t)l.b };
			CallNativeRaw(NATIVE_ADD_LINE_TO_CONVERSATION, a, 5);
		}
		S::START_SCRIPT_CONVERSATION(m.startA != 0, m.startB != 0);
		Log("story: playing conversation %s/%s (%d lines)", m.line[0].root, m.line[0].label, m.nLines);
		return true;
	}

	static void EndClientScene(const char* why)
	{
		if (!g_clientScene) return;
		g_clientScene = false;
		S::ACTIVATE_SCRIPTED_CAMS(false, false);
		if (g_clientCam) { S::SET_CAM_ACTIVE(g_clientCam, false); S::DESTROY_CAM(g_clientCam); g_clientCam = 0; }
		S::SET_WIDESCREEN_BORDERS(false);
		Player pl = S::CONVERT_INT_TO_PLAYERINDEX(S::GET_PLAYER_ID());
		S::SET_PLAYER_CONTROL(pl, true);
		if (g_me) S::SET_CHAR_VISIBLE(g_me, true);
		Log("story: realtime scene over (%s) - camera and controls back", why);
	}

	static void UpdateStoryClient(double now)
	{
		// natives, in order; ones that wait keep their place
		static std::vector<double> tries;
		if (tries.size() < g_storyQueue.size()) tries.resize(g_storyQueue.size(), 0.0);
		for (size_t i = 0; i < g_storyQueue.size();)
		{
			if (tries[i] == 0.0) tries[i] = now;
			if (ApplyStoryNative(g_storyQueue[i], now, tries[i])) { g_storyQueue.erase(g_storyQueue.begin() + i); tries.erase(tries.begin() + i); }
			else ++i;
		}
		// conversations: one at a time, like the host (a new one replaces a running one)
		if (!g_convQueue.empty())
		{
			QueuedConv q = g_convQueue.front();
			g_convQueue.erase(g_convQueue.begin());
			if (S::IS_SCRIPTED_CONVERSATION_ONGOING()) { uint32_t no = 0; CallNativeRaw(NATIVE_ABORT_SCRIPTED_CONVERSATION, &no, 1); }
			StartConversation(q.m);
		}
		// realtime scene camera
		bool want = g_camRecv.active && now - g_camRecvMs < 1000.0 && !CCutsceneMgr::IsRunning();
		if (want)
		{
			float target[7] = { g_camRecv.pos[0], g_camRecv.pos[1], g_camRecv.pos[2], g_camRecv.rot[0], g_camRecv.rot[1], g_camRecv.rot[2], g_camRecv.fov };
			if (!g_clientScene)
			{
				g_clientScene = true;
				int cam = 0; S::CREATE_CAM(14, &cam); g_clientCam = cam;
				std::memcpy(g_camCur, target, sizeof g_camCur);
				S::SET_CAM_ACTIVE(cam, true); S::SET_CAM_PROPAGATE(cam, true);
				S::ACTIVATE_SCRIPTED_CAMS(true, true);
				Player pl = S::CONVERT_INT_TO_PLAYERINDEX(S::GET_PLAYER_ID());
				S::SET_PLAYER_CONTROL(pl, false);
				if (g_me) S::SET_CHAR_VISIBLE(g_me, false);
				Log("story: realtime scene - watching through the host's camera");
			}
			// smooth toward the newest sample (packets come ~30x a second; frames may be faster)
			for (int i = 0; i < 7; i++)
			{
				float d = target[i] - g_camCur[i];
				if (i >= 3 && i <= 5) { while (d > 180.f) d -= 360.f; while (d < -180.f) d += 360.f; }
				g_camCur[i] = (std::fabs(d) > (i < 3 ? 6.f : 40.f)) ? target[i] : g_camCur[i] + d * 0.5f; // a cut: jump
			}
			S::SET_CAM_POS(g_clientCam, g_camCur[0], g_camCur[1], g_camCur[2]);
			S::SET_CAM_ROT(g_clientCam, g_camCur[3], g_camCur[4], g_camCur[5]);
			S::SET_CAM_FOV(g_clientCam, g_camCur[6]);
			S::SET_WIDESCREEN_BORDERS(g_camRecv.widescreen != 0);
		}
		else if (g_clientScene) EndClientScene(g_camRecv.active ? "host went quiet" : "host's scene ended");
	}

	static void UpdateStory(double now)
	{
		// the 4 debug registers: the host watches conversations, a client blocks mission starts
		static int bpsFor = 0; // 0 none, 1 host, 2 client
		int want = g_cfg.net.mode == NetMode::Host ? 1 : g_cfg.net.mode == NetMode::Client ? 2 : 0;
		if (!g_cfg.storyBreakpoints) want = 0;
		// Only once the game is fully loaded and playable for a few seconds: setting the debug registers
		// while the save is still loading froze the host on the loading screen (a game thread spinning forever).
		static double playableSince = 0;
		bool playable = !S::IS_SCREEN_FADED_OUT() && !S::IS_SCREEN_FADING() && S::IS_PLAYER_CONTROL_ON(S::CONVERT_INT_TO_PLAYERINDEX(S::GET_PLAYER_ID()));
		if (!playable) playableSince = 0; else if (!playableSince) playableSince = now;
		if (bpsFor == 0 && want != 0 && (!playableSince || now - playableSince < 3000.0)) want = 0;
		if (want != bpsFor && g_mainTid)
		{
			bpsFor = want;
			if (want == 1) InstallConversationBreakpoints();
			else if (want == 2) InstallMissionBlockBreakpoints();
			else { g_hwbpCount = 0; InstallHwBps(); }
		}
		if (!NetIsMultiplayer()) return;
		if (g_cfg.net.mode == NetMode::Host) UpdateStoryHost(now);
		else if (g_cfg.net.mode == NetMode::Client)
		{
			if (!NetGetStats().joined) { if (!g_globOrig.empty()) RestoreStoryGlobals(); ReleaseSky(); return; }
			UpdateStoryClient(now);
			UpdateSkyClient(now);
		}
	}

	static void ResetStory()
	{
		g_storyQueue.clear(); g_convQueue.clear(); g_storySeen.clear(); g_storyOut.clear();
		EndClientScene("reset");
		RestoreStoryGlobals();
		ReleaseSky();
		g_sceneCams = false; g_seqAnims.clear();
	}

	static void CmdStory()
	{
		for (auto& F : g_fwd) if (F.sent) Log("cmd: story %s sent %u", F.name, F.sent);
		Log("cmd: story scene cams %d wide %d | client scene %d cam %d | queue %d convs %d | breakpoints %d", (int)g_sceneCams, (int)g_sceneWide,
			(int)g_clientScene, g_clientCam, (int)g_storyQueue.size(), (int)g_convQueue.size(), g_hwbpCount);
		for (int i = 0; i < g_hwbpCount; i++) Log("cmd: story breakpoint %s hits %u", g_hwbp[i].name, g_hwbp[i].hits);
	}
}
