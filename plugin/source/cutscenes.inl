// Step 5: cutscenes for everyone, with a skip vote. Included into dllmain.cpp after objectives.inl.
//
// Host: the cutscene natives the mission script calls are wrapped (same native-table patch as step 4):
//   INIT_CUTSCENE(name)      -> "loading <name>" goes to everyone, they start loading it too
//   HAS_CUTSCENE_LOADED()    -> held at "no" until every client says it has loaded (max cutscene_wait_ms),
//                               so everybody starts on the same frame (give or take the ping)
//   START_CUTSCENE[_NOW]     -> "playing" goes to everyone
//   the cutscene ending      -> "none": clients stop theirs
// Client: plays the cutscene the host names (INIT_CUTSCENE / START_CUTSCENE from the plugin).
// Skip: nobody skips alone. The skip key is a vote; the host counts them and skips for everyone
// (the host's cutscene stops, the others follow).
//
// The game's own skip (a mouse click, Space, Enter...) reads the mouse and keyboard straight from DirectInput,
// not through the pad values, so during a co-op cutscene DirectInput hands the game "nothing pressed"
// (GetDeviceState / GetDeviceData wrapped in the device vtables). We read click / Space / Enter ourselves
// (GetAsyncKeyState, only while the game window is in front) and count them as skip votes.
#ifndef DIRECTINPUT_VERSION
#define DIRECTINPUT_VERSION 0x0800
#endif
#include <dinput.h>
#pragma comment(lib, "dinput8.lib")
#pragma comment(lib, "dxguid.lib")
#include <map>

namespace coop
{
	// ------------------------------------------------------------ DirectInput block
	static volatile bool g_blockInput = false;
	static volatile int g_injectSkip = 0; // frames left of our own "skip" press (everyone voted): >3 held, 1..3 released
	static double g_injectStartMs = 0;
	static volatile int g_injectReads = 0, g_injectEvents = 0; // how many device reads / buffered events carried our press
	typedef HRESULT(__stdcall* DiGetStateFn)(void*, DWORD, LPVOID);
	typedef HRESULT(__stdcall* DiGetDataFn)(void*, DWORD, LPDIDEVICEOBJECTDATA, LPDWORD, DWORD);
	struct DiOrig { DiGetStateFn getState; DiGetDataFn getData; };
	static std::map<void**, DiOrig> g_diOrig; // per device vtable (keyboard/mouse, A/W can differ)
	static std::map<void*, int> g_diKinds;    // device -> 1 mouse / 2 keyboard, learned from GetDeviceState sizes

	static HRESULT __stdcall H_DiGetState(void* self, DWORD size, LPVOID data)
	{
		auto it = g_diOrig.find(*(void***)self);
		if (it == g_diOrig.end()) return E_FAIL;
		HRESULT r = it->second.getState(self, size, data);
		if (!g_diKinds.count(self)) g_diKinds[self] = (size == 256) ? 2 : (size == sizeof(DIMOUSESTATE) || size == sizeof(DIMOUSESTATE2)) ? 1 : 0;
		if (g_blockInput && SUCCEEDED(r) && data) std::memset(data, 0, size);
		if (g_injectSkip > 0 && FAILED(r) && data && g_diKinds.count(self) && g_diKinds[self])
		{
			// window in the background: DirectInput refuses, but our own press must still reach the game
			std::memset(data, 0, size); r = DI_OK;
		}
		if (g_injectSkip > 0) g_injectReads++;
		if (g_injectSkip > 3 && SUCCEEDED(r) && data)
		{
			uint8_t* b = (uint8_t*)data;
			if (size == sizeof(DIMOUSESTATE) || size == sizeof(DIMOUSESTATE2)) b[12] = 0x80;   // left button
			else if (size == 256) { b[DIK_RETURN] = 0x80; b[DIK_SPACE] = 0x80; }
		}
		return r;
	}
	static HRESULT __stdcall H_DiGetData(void* self, DWORD objSize, LPDIDEVICEOBJECTDATA data, LPDWORD inOut, DWORD flags)
	{
		auto it = g_diOrig.find(*(void***)self);
		if (it == g_diOrig.end()) return E_FAIL;
		HRESULT r = it->second.getData(self, objSize, data, inOut, flags);
		if (g_blockInput && SUCCEEDED(r) && inOut && !(flags & DIGDD_PEEK)) *inOut = 0; // events read and dropped
		// our skip press as a buffered event too (mouse button 0 down, then up)
		static int lastSent = 0;
		if (g_injectSkip > 0 && FAILED(r) && data && inOut && !(flags & DIGDD_PEEK) && g_diKinds.count(self) && g_diKinds[self]) { *inOut = 0; r = DI_OK; }
		if (g_injectSkip > 0 && SUCCEEDED(r) && data && inOut && !(flags & DIGDD_PEEK) && *inOut == 0 && objSize >= sizeof(DIDEVICEOBJECTDATA))
		{
			int phase = g_injectSkip > 3 ? 1 : 2;
			if (lastSent != phase * 1000 + (int)(intptr_t)self % 997)
			{
				lastSent = phase * 1000 + (int)(intptr_t)self % 997;
				std::memset(data, 0, objSize);
				bool mouse = g_diKinds.count(self) && g_diKinds[self] == 1;
				data->dwOfs = mouse ? DIMOFS_BUTTON0 : DIK_RETURN;
				data->dwData = phase == 1 ? 0x80 : 0;
				data->dwTimeStamp = GetTickCount();
				*inOut = 1; g_injectEvents++;
			}
		}
		return r;
	}

	static void PatchDiVtable(void* device)
	{
		void** vt = *(void***)device;
		if (g_diOrig.count(vt)) return;
		g_diOrig[vt] = DiOrig{ (DiGetStateFn)vt[9], (DiGetDataFn)vt[10] };
		DWORD old; VirtualProtect(&vt[9], 8, PAGE_EXECUTE_READWRITE, &old);
		vt[9] = (void*)&H_DiGetState; vt[10] = (void*)&H_DiGetData;
		VirtualProtect(&vt[9], 8, old, &old);
	}

	static void HookDirectInput()
	{
		static bool done = false;
		if (done) return;
		done = true;
		int devices = 0;
		IDirectInput8A* a = nullptr;
		if (SUCCEEDED(DirectInput8Create(GetModuleHandleA(nullptr), DIRECTINPUT_VERSION, IID_IDirectInput8A, (void**)&a, nullptr)) && a)
		{
			for (const GUID* g : { &GUID_SysKeyboard, &GUID_SysMouse })
			{
				IDirectInputDevice8A* d = nullptr;
				if (SUCCEEDED(a->CreateDevice(*g, &d, nullptr)) && d) { PatchDiVtable(d); d->Release(); devices++; }
			}
			a->Release();
		}
		IDirectInput8W* w = nullptr;
		if (SUCCEEDED(DirectInput8Create(GetModuleHandleA(nullptr), DIRECTINPUT_VERSION, IID_IDirectInput8W, (void**)&w, nullptr)) && w)
		{
			for (const GUID* g : { &GUID_SysKeyboard, &GUID_SysMouse })
			{
				IDirectInputDevice8W* d = nullptr;
				if (SUCCEEDED(w->CreateDevice(*g, &d, nullptr)) && d) { PatchDiVtable(d); d->Release(); devices++; }
			}
			w->Release();
		}
		Log("cutscene: DirectInput wrapped (%d devices, %d vtables) - nobody skips a co-op cutscene alone", devices, (int)g_diOrig.size());
	}

	static bool GameWindowInFront()
	{
		DWORD pid = 0; GetWindowThreadProcessId(GetForegroundWindow(), &pid);
		return pid == GetCurrentProcessId();
	}
	struct CutState
	{
		uint8_t state = 0;       // 0 none, 1 loading, 2 playing
		uint32_t serial = 0;
		std::string name;
		double sinceMs = 0;      // when this state began
		std::unordered_set<int> loaded, votes; // host: player ids (host itself = kHostId)
		bool waitLogged = false;
	};
	static CutState g_cut;        // host: our cutscene; client: what the host says
	static double g_cutSendMs = 0, g_cutRecvMs = 0;
	static uint8_t g_cutVotesSeen = 0, g_cutNeededSeen = 0; // client: from the host
	static uint32_t g_cutSerialCounter = 0;

	// client: our own copy of the host's cutscene
	static uint8_t g_myCut = 0;   // 0 none, 1 loading, 2 playing, 3 finished (don't restart)
	static uint32_t g_myCutSerial = 0;
	static bool g_myVote = false, g_myLoadedSent = false;
	static double g_myCutReplyMs = 0;
	static double g_restoreAtMs = 0; // client: give the screen and controls back after our copy of a cutscene

	// test helpers: press pad inputs from code (padpress / padrange commands)
	static int g_padPressInput = -1, g_padPressFrames = 0;
	static int g_padPressTo = -1;         // test: press a whole range of inputs at once
	static bool g_padPressExempt = false; // the press is our own "everyone voted" skip: let it through the block

	// ------------------------------------------------------------ host: native wrappers
	static NativeFn o_INIT_CUTSCENE, o_START_CUTSCENE, o_START_CUTSCENE_NOW, o_HAS_CUTSCENE_LOADED, o_STOP_CUTSCENE, o_CLEAR_CUTSCENE,
		o_WAS_CUTSCENE_SKIPPED;

	static bool CutShared() { return g_cfg.net.mode == NetMode::Host && NetGetStats().connectedPlayers > 0; }

	static std::string ArgString(IVNativeCallContext* c)
	{
		const char* s = nullptr;
		if (c->m_pArgs) s = *(const char**)c->m_pArgs;
		if (!s || IsBadReadPtr(s, 1)) return "";
		char buf[32]{}; strncpy_s(buf, s, _TRUNCATE);
		return buf;
	}

	static void CutBegin(const std::string& name, uint8_t state)
	{
		g_cut.state = state; g_cut.name = name; g_cut.serial = ++g_cutSerialCounter; g_cut.sinceMs = NowMs();
		g_cut.loaded.clear(); g_cut.votes.clear(); g_cut.waitLogged = false;
		g_cutSendMs = 0;
	}

	static void __cdecl H_INIT_CUTSCENE(IVNativeCallContext* c)
	{
		HookTime ht_;
		std::string name = ArgString(c);
		o_INIT_CUTSCENE(c);
		Log("cutscene: INIT_CUTSCENE(%s)", name.c_str());
		if (g_cfg.net.mode == NetMode::Host) CutBegin(name, 1);
	}
	static void __cdecl H_START_CUTSCENE_NOW(IVNativeCallContext* c)
	{
		HookTime ht_;
		std::string name = ArgString(c);
		o_START_CUTSCENE_NOW(c);
		Log("cutscene: START_CUTSCENE_NOW(%s)", name.c_str());
		if (g_cfg.net.mode == NetMode::Host) CutBegin(name, 2);
	}
	static void __cdecl H_START_CUTSCENE(IVNativeCallContext* c)
	{
		HookTime ht_;
		o_START_CUTSCENE(c);
		Log("cutscene: START_CUTSCENE (%s)", g_cut.name.c_str());
		if (g_cfg.net.mode == NetMode::Host && g_cut.state == 1) { g_cut.state = 2; g_cut.sinceMs = NowMs(); g_cutSendMs = 0; }
	}
	static void __cdecl H_HAS_CUTSCENE_LOADED(IVNativeCallContext* c)
	{
		HookTime ht_;
		o_HAS_CUTSCENE_LOADED(c);
		uint32_t* ret = (uint32_t*)c->m_pReturn;
		if (!ret || !(ret[0] & 0xFF) || !CutShared() || g_cut.state != 1) return;
		int clients = 0, ready = 0;
		for (int i = 0; i < 256; i++) if (i != kHostId && g_remotes[i].active) { clients++; if (g_cut.loaded.count(i)) ready++; }
		if (ready >= clients) return;
		if (NowMs() - g_cut.sinceMs > g_cfg.cutWaitMs)
		{
			if (!g_cut.waitLogged) { Log("cutscene: %d of %d clients loaded after %d ms - starting anyway", ready, clients, g_cfg.cutWaitMs); g_cut.waitLogged = true; }
			return;
		}
		ret[0] = 0; // not yet: the others are still loading it
	}
	static void __cdecl H_STOP_CUTSCENE(IVNativeCallContext* c) { o_STOP_CUTSCENE(c); Log("cutscene: STOP_CUTSCENE"); }
	static void __cdecl H_CLEAR_CUTSCENE(IVNativeCallContext* c)
	{
		HookTime ht_;
		o_CLEAR_CUTSCENE(c);
		Log("cutscene: CLEAR_CUTSCENE");
		if (g_cfg.net.mode == NetMode::Host && g_cut.state) { g_cut.state = 0; g_cutSendMs = 0; }
	}
	static void __cdecl H_WAS_CUTSCENE_SKIPPED(IVNativeCallContext* c)
	{
		HookTime ht_;
		o_WAS_CUTSCENE_SKIPPED(c);
		uint32_t* ret = (uint32_t*)c->m_pReturn;
		static uint32_t last = 2; uint32_t v = ret ? (ret[0] & 0xFF) : 0;
		if (v != last) { last = v; Log("cutscene: WAS_CUTSCENE_SKIPPED -> %u", v); }
	}

	static void RegisterCutsceneHooks()
	{
		AddNativeHook(NATIVE_INIT_CUTSCENE, H_INIT_CUTSCENE, &o_INIT_CUTSCENE, "INIT_CUTSCENE");
		AddNativeHook(NATIVE_START_CUTSCENE_NOW, H_START_CUTSCENE_NOW, &o_START_CUTSCENE_NOW, "START_CUTSCENE_NOW");
		AddNativeHook(NATIVE_START_CUTSCENE, H_START_CUTSCENE, &o_START_CUTSCENE, "START_CUTSCENE");
		AddNativeHook(NATIVE_HAS_CUTSCENE_LOADED, H_HAS_CUTSCENE_LOADED, &o_HAS_CUTSCENE_LOADED, "HAS_CUTSCENE_LOADED");
		AddNativeHook(NATIVE_STOP_CUTSCENE, H_STOP_CUTSCENE, &o_STOP_CUTSCENE, "STOP_CUTSCENE");
		AddNativeHook(NATIVE_CLEAR_CUTSCENE, H_CLEAR_CUTSCENE, &o_CLEAR_CUTSCENE, "CLEAR_CUTSCENE");
		AddNativeHook(NATIVE_WAS_CUTSCENE_SKIPPED, H_WAS_CUTSCENE_SKIPPED, &o_WAS_CUTSCENE_SKIPPED, "WAS_CUTSCENE_SKIPPED");
	}

	// ------------------------------------------------------------ network
	static void SendCutInfo(double now)
	{
		uint8_t buf[sizeof(WorldHeader) + sizeof(CutInfo)]{};
		auto* wh = (WorldHeader*)buf;
		wh->h.type = PKT_CUTSCENE; wh->count = 1; wh->timeMs = (uint32_t)now;
		auto* ci = (CutInfo*)(buf + sizeof(WorldHeader));
		ci->state = g_cut.state; ci->serial = g_cut.serial;
		ci->votes = (uint8_t)g_cut.votes.size(); ci->needed = (uint8_t)(NetGetStats().connectedPlayers + 1);
		ci->cutMs = g_cut.state == 2 ? S::GET_CUTSCENE_TIME() : 0;
		strncpy_s(ci->name, g_cut.name.c_str(), _TRUNCATE);
		NetSendWorld(buf, (int)sizeof buf);
	}

	static void SendCutReply()
	{
		uint8_t buf[sizeof(WorldHeader) + sizeof(CutReply)]{};
		auto* wh = (WorldHeader*)buf;
		wh->h.type = PKT_CUT_CLIENT; wh->count = 1; wh->timeMs = (uint32_t)NowMs();
		auto* cr = (CutReply*)(buf + sizeof(WorldHeader));
		cr->serial = g_cut.serial; cr->loaded = g_myLoadedSent ? 1 : 0; cr->vote = g_myVote ? 1 : 0;
		NetSendWorld(buf, (int)sizeof buf);
	}

	static void OnCutPacket(const uint8_t* data, int len)
	{
		auto* wh = (const WorldHeader*)data;
		if (wh->h.type == PKT_CUTSCENE)
		{
			if (wh->ownerId != kHostId || g_cfg.net.mode != NetMode::Client || len < (int)(sizeof(WorldHeader) + sizeof(CutInfo))) return;
			auto* ci = (const CutInfo*)(data + sizeof(WorldHeader));
			g_cutRecvMs = NowMs();
			char name[25]{}; std::memcpy(name, ci->name, 24);
			if (ci->serial != g_cut.serial || ci->state != g_cut.state) g_cut.sinceMs = NowMs();
			g_cut.state = ci->state; g_cut.serial = ci->serial; g_cut.name = name;
			g_cutVotesSeen = ci->votes; g_cutNeededSeen = ci->needed;
			return;
		}
		// a client's answer: only the host counts them
		if (g_cfg.net.mode != NetMode::Host || len < (int)(sizeof(WorldHeader) + sizeof(CutReply))) return;
		auto* cr = (const CutReply*)(data + sizeof(WorldHeader));
		if (cr->serial != g_cut.serial || !g_cut.state) return;
		int id = wh->ownerId;
		if (cr->loaded && !g_cut.loaded.count(id)) { g_cut.loaded.insert(id); Log("cutscene: player %d has loaded %s", id, g_cut.name.c_str()); }
		if (cr->vote && !g_cut.votes.count(id)) { g_cut.votes.insert(id); Log("cutscene: player %d votes to skip", id); g_cutSendMs = 0; }
	}

	// ------------------------------------------------------------ skip input
	// true once when our player asks to skip (the keys are read here, not by the game, during co-op cutscenes)
	static bool g_forceVote = false; // "skipvote" test command
	static bool SkipPressed()
	{
		if (g_forceVote) { g_forceVote = false; return true; }
		// straight from Windows: the game itself sees nothing while we block it
		static bool was = false;
		bool down = GameWindowInFront() && ((GetAsyncKeyState(VK_LBUTTON) | GetAsyncKeyState(VK_SPACE) | GetAsyncKeyState(VK_RETURN)) & 0x8000);
		bool pressed = down && !was;
		was = down;
		return pressed;
	}

	static void ApplyPadPress()
	{
		if (g_padPressFrames <= 0 || g_padPressInput < 0) return;
		int to = g_padPressTo >= g_padPressInput ? g_padPressTo : g_padPressInput;
		for (int i = g_padPressInput; i <= to && i < 187; i++)
		{
			if (i == INPUT_FRONTEND_PAUSE) continue; // would open the pause menu
			auto& v = Pads[0].m_aValues[i];
			v.m_nLastValue = (g_padPressFrames % 2) ? 0 : 255; v.m_nCurrentValue = 255; // a fresh press every other frame
		}
		if (--g_padPressFrames == 0) { g_padPressInput = -1; g_padPressTo = -1; g_padPressExempt = false; }
	}

	// host: everybody voted -> skip for everyone
	static void SkipForEveryone()
	{
		Log("cutscene: everyone voted - skipping %s", g_cut.name.c_str());
		g_injectSkip = 8; g_injectStartMs = NowMs(); // the game skips it the normal way (one click / Enter only it sees)
	}

	static void ResetCutscenes()
	{
		g_cut = CutState{};
		g_myCut = 0; g_myCutSerial = 0; g_myVote = false; g_myLoadedSent = false;
	}

	// ------------------------------------------------------------ per frame
	static void RegisterStoryHooks(); // story.inl
	static void UpdateCutscenes(double now)
	{
		// (ApplyPadPress runs at the start of our frame, before CaptureLocal)
		UpdateTrace(now);
		g_blockInput = false;
		if (g_injectSkip > 0) g_injectSkip--;
		if (!NetIsMultiplayer()) return;
		HookDirectInput();
		bool host = g_cfg.net.mode == NetMode::Host;
		if (host)
		{
			static bool hostHooks = false;
			if (!hostHooks) { hostHooks = true; RegisterLocateHooks(); RegisterCutsceneHooks(); RegisterStoryHooks(); RegisterTraceHooks(g_cfg.traceNatives); }
			HookAllNatives();
			if (g_cfg.traceUnknown) { g_nativeTableHit = g_nativeTableHitAddr; TraceUnknownNatives(); }
			if (!CutShared()) return;
			if (g_cut.state)
			{
				// it ended (or the script never started it)
				bool running = CCutsceneMgr::IsRunning();
				if ((g_cut.state == 2 && !running && now - g_cut.sinceMs > 1500.0) || (g_cut.state == 1 && now - g_cut.sinceMs > 60000.0))
				{
					Log("cutscene: %s over", g_cut.name.c_str());
					g_cut.state = 0; g_cutSendMs = 0;
				}
				if (g_cut.state == 2 && running)
				{
					g_blockInput = g_injectSkip == 0;
					if (SkipPressed() && !g_cut.votes.count(kHostId)) { g_cut.votes.insert(kHostId); g_cutSendMs = 0; Log("cutscene: host votes to skip"); }
					if ((int)g_cut.votes.size() >= NetGetStats().connectedPlayers + 1 && !g_cut.votes.count(-1))
					{
						g_cut.votes.insert(-1); // done once
						SkipForEveryone();
					}
					// the game doesn't always take the first press (early in a cutscene, between shots): press again until it ends
					else if (g_cut.votes.count(-1) && g_injectSkip == 0 && now - g_injectStartMs > 600.0)
					{
						Log("cutscene: still running - pressing skip again (last press reached %d reads, %d events; window in front %d)", g_injectReads, g_injectEvents, (int)GameWindowInFront());
						g_injectReads = g_injectEvents = 0;
						g_injectSkip = 8; g_injectStartMs = now;
					}
				}
			}
			static uint8_t lastSentState = 0;
			if ((g_cut.state && now - g_cutSendMs >= 250.0) || (!g_cut.state && lastSentState))
			{
				g_cutSendMs = now; lastSentState = g_cut.state;
				SendCutInfo(now);
			}
			return;
		}

		// ---- client
		if (g_cut.state && now - g_cutRecvMs > 3000.0) g_cut.state = 0; // host went quiet
		if (g_myCutSerial != g_cut.serial && g_cut.state && !(g_myCut == 2 && CCutsceneMgr::IsRunning())) // (a running one is skipped first, below)
		{
			// a new cutscene from the host
			g_myCut = 0; g_myCutSerial = g_cut.serial; g_myVote = false; g_myLoadedSent = false;
		}
		// our copy ended: no mission script here to fade back in and hand control back, so we do it
		if (g_myCut == 3 && g_restoreAtMs == 0) g_restoreAtMs = now + 400.0;
		if (g_restoreAtMs > 0 && now >= g_restoreAtMs && !CCutsceneMgr::IsRunning())
		{
			g_restoreAtMs = -1; // once per cutscene
			Player pl = S::CONVERT_INT_TO_PLAYERINDEX(S::GET_PLAYER_ID());
			S::DO_SCREEN_FADE_IN(500);
			S::SET_PLAYER_CONTROL(pl, true);
			S::SET_CHAR_VISIBLE(g_me, true);
			S::DISPLAY_HUD(true); S::DISPLAY_RADAR(true);
			Log("cutscene: screen and controls back");
		}
		if (g_myCut != 3) g_restoreAtMs = 0;
		switch (g_myCut)
		{
		case 0:
			if (g_cut.state == 1)
			{
				WHERE("INIT_CUTSCENE (client)");
				S::INIT_CUTSCENE(g_cut.name.c_str());
				g_myCut = 1; Log("cutscene: loading %s with the host", g_cut.name.c_str());
			}
			else if (g_cut.state == 2)
			{
				WHERE("START_CUTSCENE_NOW (client)");
				S::START_CUTSCENE_NOW(g_cut.name.c_str());
				g_myCut = 2; Log("cutscene: joining %s late", g_cut.name.c_str());
			}
			break;
		case 1:
			if (!g_myLoadedSent && S::HAS_CUTSCENE_LOADED()) { g_myLoadedSent = true; Log("cutscene: %s loaded", g_cut.name.c_str()); }
			if (g_cut.state == 2 && S::HAS_CUTSCENE_LOADED()) { WHERE("START_CUTSCENE (client)"); S::START_CUTSCENE(); g_myCut = 2; Log("cutscene: playing %s", g_cut.name.c_str()); }
			else if (g_cut.state == 0) { g_myCut = 3; } // loaded but never played: left for the game to drop
			break;
		case 2:
			if (g_cut.state == 0 || g_myCutSerial != g_cut.serial)
			{
				// the host's ended: skip ours the game's own way (STOP/CLEAR_CUTSCENE from here can hang the game)
				if (CCutsceneMgr::IsRunning())
				{
					if (g_injectSkip == 0 && now - g_injectStartMs > 600.0)
					{
						if (g_injectStartMs < g_cut.sinceMs) Log("cutscene: the host's %s ended - skipping ours", g_cut.name.c_str());
						g_injectSkip = 8; g_injectStartMs = now;
					}
				}
				else { g_myCut = 3; Log("cutscene: ours is over too"); }
			}
			else if (CCutsceneMgr::IsRunning())
			{
				g_blockInput = true;
				if (SkipPressed() && !g_myVote) { g_myVote = true; g_myCutReplyMs = 0; Log("cutscene: we vote to skip"); }
			}
			else if (now - g_cut.sinceMs > 3000.0) { g_myCut = 3; Log("cutscene: ours ended before the host's"); }
			break;
		}
		if (g_cut.state && (g_myLoadedSent || g_myVote) && now - g_myCutReplyMs > 500.0) { g_myCutReplyMs = now; SendCutReply(); }
	}

	static const char* CutStatusText()
	{
		static char line[160];
		bool host = g_cfg.net.mode == NetMode::Host;
		if (host ? (g_cut.state != 2 || !CutShared()) : (g_myCut != 2 || !CCutsceneMgr::IsRunning())) return "";
		int votes = host ? (int)g_cut.votes.size() - (g_cut.votes.count(-1) ? 1 : 0) : g_cutVotesSeen;
		int needed = host ? NetGetStats().connectedPlayers + 1 : g_cutNeededSeen;
		bool mine = host ? g_cut.votes.count(kHostId) != 0 : g_myVote;
		std::snprintf(line, sizeof line, mine ? "Skip: you voted (%d/%d) - waiting for the others" : "Click / SPACE to vote skip (%d/%d)", votes, needed);
		return line;
	}

	static void CmdCut()
	{
		Log("cmd: cutscene running %d time %u finished %d loaded %d skipped %d | shared state %d serial %u name %s | mine %d votes %d",
			(int)CCutsceneMgr::IsRunning(), S::GET_CUTSCENE_TIME(), (int)S::HAS_CUTSCENE_FINISHED(), (int)S::HAS_CUTSCENE_LOADED(),
			(int)S::WAS_CUTSCENE_SKIPPED(), g_cut.state, g_cut.serial, g_cut.name.c_str(), g_myCut, (int)g_cut.votes.size());
	}
}
