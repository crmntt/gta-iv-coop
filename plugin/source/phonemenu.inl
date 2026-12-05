// Co-op menu on the in-game phone.
// The phone's "Multiplayer" entry becomes "Co-op". Picking it opens a menu the mod draws on the phone's own screen:
// host a game, join one with a room code, see the players, leave.
//
// How it works (GTA IV 1.0.8, facts read from script.img):
// - The phone's menu scripts (SPcellphoneMain, SPcellphoneNetwork) are loaded when the phone comes out, after our
//   native hooks are in place (objectives.inl table patch), so their native calls go through the hooks below.
// - Main menu rows are drawn with DISPLAY_TEXT_SUBSTRING at y = 0.094 + 0.0814 * row; Multiplayer is the text label
//   CP_OPT_NETWORK, which reads "Co-op" through our detour of the game's text lookup (CText::Get, 1.0.8 0x8A4000).
//   Picking it makes SPcellphoneMain start the script SPcellphoneNetwork.
// - The phone manager (spcellphone, always running) closes the phone when its current menu script stops: global 555
//   says which one runs (0 main, 2 network) and global 557 + that holds its thread id. So while our menu is open the
//   network script is kept alive but parked in a very long WAIT (it never runs, so it draws and does nothing).
//   Back starts SPcellphoneMain again and removes the parked script, the way the game itself switches between them.
// Included by dllmain.cpp after phone.inl.
namespace coop
{
	static const char* const kCoopMenuName = "Co-op";

	enum PhoneKey { PK_NONE, PK_UP, PK_DOWN, PK_LEFT, PK_RIGHT, PK_ACCEPT, PK_BACK, PK_PUTAWAY, PK_COUNT };
	static int g_fakeKey = PK_NONE, g_fakeKeyFrames = 0;   // test command "phonekey": pressed for the phone scripts too

	enum CoopAction { CA_NONE, CA_HOST, CA_JOIN, CA_LEAVE, CA_PLAYERS, CA_JOIN_GO };
	struct CoopRow { std::string text; CoopAction act; };
	struct CoopMenu
	{
		bool active = false;     // our menu is on the phone screen
		int netTid = 0;          // the parked network script
		int screen = 0;          // 0 main, 1 type a room code, 2 players
		int sel = 0;
		bool exiting = false;    // waiting for SPcellphoneMain to load
		bool keyPrev[PK_COUNT]{};
		bool primed = false;     // the key that opened the menu is still held on the first frame
		size_t dialLenPrev = 0;  // digits typed before this frame (Backspace deletes one before it goes back)
		double openedMs = 0;
	};
	static CoopMenu g_cm;
	static bool g_cmPendingOpen = false;
	static double g_reopenListAt = 0;   // after Back: press "Menu" on the phone's home screen for the player
	static int g_reopenKey = PK_ACCEPT; // ... or put the phone away, if that's what closed our menu
	static int g_cmPendingTid = 0;
	static bool CoopMenuActive() { return g_cm.active; }

	static NativeFn g_origWait = nullptr, g_origStartScript = nullptr;
	static NativeFn g_origButton = nullptr, g_origControl = nullptr, g_origNav[4]{};

	// ------------------------------------------------------------ which script is calling
	static const char* CurThreadName()
	{
		uint32_t th = CTheScripts::m_pCurrentThread;
		if (!th || IsBadReadPtr((void*)(th + 0x70), 24)) return "";
		return (const char*)th + 0x70;
	}
	static bool InPhoneScript() { return _strnicmp(CurThreadName(), "spcellphone", 11) == 0; }
	static bool InNetworkScript() { return _stricmp(CurThreadName(), "spcellphonenetwork") == 0; }

	static uint32_t PArg(IVNativeCallContext* c, int i) { return ((uint32_t*)c->m_pArgs)[i]; }
	static bool FakeKey(int k) { return g_fakeKeyFrames > 0 && g_fakeKey == k; }

	// ------------------------------------------------------------ hooks
	static void __cdecl HookWait(IVNativeCallContext* c)
	{
		HookTime ht_;
		if (g_cm.active && InNetworkScript()) ((uint32_t*)c->m_pArgs)[0] = 100000000; // park it (more than a day)
		g_origWait(c);
	}

	static void __cdecl HookStartScript(IVNativeCallContext* c)
	{
		HookTime ht_;
		uint32_t a0 = PArg(c, 0);
		const char* name = (const char*)a0;
		bool net = g_cfg.phoneMenu && a0 > 0x10000 && !IsBadReadPtr(name, 19) && _stricmp(name, "SPcellphoneNetwork") == 0;
		g_origStartScript(c);
		if (net) { g_cmPendingOpen = true; g_cmPendingTid = *(int*)c->m_pReturn; }
	}

	// the game's text lookup: CP_OPT_NETWORK ("Multiplayer") reads "Co-op". __fastcall matches the game's __thiscall
	// (this in ecx, one stack argument, callee pops it); the trampoline runs the 8 bytes we overwrote, then jumps back.
	using TextGetFn = const wchar_t* (__fastcall*)(void* self, void* edx, const char* key);
	static TextGetFn g_textGetOrig = nullptr;
	static const wchar_t* __fastcall TextGetHook(void* self, void* edx, const char* key)
	{
		HookTime ht_;
		if (g_cfg.phoneMenu && key && key[0] == 'C' && std::strcmp(key, "CP_OPT_NETWORK") == 0) return L"Co-op";
		return g_textGetOrig(self, edx, key);
	}
	static void HookTextLookup()
	{
		uint8_t* f = (uint8_t*)AddressSetter::Get(0, 0x4A4000);
		static const uint8_t want[] = { 0x83, 0xEC, 0x44, 0xA1 };   // sub esp,44h ; mov eax,[security cookie]
		if (!f || std::memcmp(f, want, sizeof want) != 0) { Log("phone: the game's text lookup isn't where expected - the menu keeps the name Multiplayer"); return; }
		uint8_t* tramp = (uint8_t*)VirtualAlloc(nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
		if (!tramp) return;
		std::memcpy(tramp, f, 8);                                     // the two instructions (the cookie address is already relocated)
		tramp[8] = 0xE9; *(int32_t*)(tramp + 9) = (int32_t)((f + 8) - (tramp + 13));
		g_textGetOrig = (TextGetFn)tramp;
		DWORD old; VirtualProtect(f, 8, PAGE_EXECUTE_READWRITE, &old);
		f[0] = 0xE9; *(int32_t*)(f + 1) = (int32_t)((uint8_t*)&TextGetHook - (f + 5));
		f[5] = f[6] = f[7] = 0x90;
		VirtualProtect(f, 8, old, &old);
		FlushInstructionCache(GetCurrentProcess(), f, 8);
		Log("phone: text lookup hooked (Multiplayer reads Co-op)");
	}

	// test input for the phone scripts (pad: d-pad buttons 8-11; controls 77/181 accept, 78/182 back)
	static void __cdecl HookButton(IVNativeCallContext* c)
	{
		HookTime ht_;
		uint32_t b = PArg(c, 1);
		g_origButton(c);
		if (g_fakeKeyFrames <= 0 || !InPhoneScript()) return;
		static const int map[4] = { PK_UP, PK_DOWN, PK_LEFT, PK_RIGHT };
		if (b >= 8 && b <= 11 && FakeKey(map[b - 8])) *(uint32_t*)c->m_pReturn = 1;
	}
	static void __cdecl HookControl(IVNativeCallContext* c)
	{
		HookTime ht_;
		uint32_t id = PArg(c, 1);
		g_origControl(c);
		if (g_fakeKeyFrames <= 0 || !InPhoneScript()) return;
		if (((id == 77 || id == 181) && FakeKey(PK_ACCEPT)) || ((id == 78 || id == 182) && FakeKey(PK_BACK)) || (id == 22 && FakeKey(PK_PUTAWAY))) *(uint32_t*)c->m_pReturn = 1;
	}
	template <int K> static void __cdecl HookNav(IVNativeCallContext* c)
	{
		HookTime ht_;
		g_origNav[K](c);
		if (g_fakeKeyFrames > 0 && InPhoneScript() && FakeKey(PK_UP + K)) *(uint32_t*)c->m_pReturn = 1;
	}

	static void RegisterPhoneMenuHooks()
	{
		AddNativeHook(NATIVE_WAIT, &HookWait, &g_origWait, "WAIT");
		AddNativeHook(NATIVE_START_NEW_SCRIPT, &HookStartScript, &g_origStartScript, "START_NEW_SCRIPT");
		AddNativeHook(NATIVE_IS_BUTTON_PRESSED, &HookButton, &g_origButton, "IS_BUTTON_PRESSED");
		AddNativeHook(NATIVE_IS_CONTROL_PRESSED, &HookControl, &g_origControl, "IS_CONTROL_PRESSED");
		AddNativeHook(NATIVE_IS_GAME_KEYBOARD_NAV_UP_PRESSED, &HookNav<0>, &g_origNav[0], "IS_GAME_KEYBOARD_NAV_UP_PRESSED");
		AddNativeHook(NATIVE_IS_GAME_KEYBOARD_NAV_DOWN_PRESSED, &HookNav<1>, &g_origNav[1], "IS_GAME_KEYBOARD_NAV_DOWN_PRESSED");
		AddNativeHook(NATIVE_IS_GAME_KEYBOARD_NAV_LEFT_PRESSED, &HookNav<2>, &g_origNav[2], "IS_GAME_KEYBOARD_NAV_LEFT_PRESSED");
		AddNativeHook(NATIVE_IS_GAME_KEYBOARD_NAV_RIGHT_PRESSED, &HookNav<3>, &g_origNav[3], "IS_GAME_KEYBOARD_NAV_RIGHT_PRESSED");
	}

	// ------------------------------------------------------------ our menu
	static bool RawPhoneKey(int k)
	{
		if (FakeKey(k)) return true;
		switch (k)
		{
		case PK_UP: return S::IS_GAME_KEYBOARD_NAV_UP_PRESSED(true) || S::IS_BUTTON_PRESSED(0, 8);
		case PK_DOWN: return S::IS_GAME_KEYBOARD_NAV_DOWN_PRESSED(true) || S::IS_BUTTON_PRESSED(0, 9);
		case PK_LEFT: return S::IS_GAME_KEYBOARD_NAV_LEFT_PRESSED(true) || S::IS_BUTTON_PRESSED(0, 10);
		case PK_RIGHT: return S::IS_GAME_KEYBOARD_NAV_RIGHT_PRESSED(true) || S::IS_BUTTON_PRESSED(0, 11);
		case PK_ACCEPT: return S::IS_CONTROL_PRESSED(2, 77) || S::IS_CONTROL_PRESSED(2, 181);
		case PK_BACK: return S::IS_CONTROL_PRESSED(2, 78) || S::IS_CONTROL_PRESSED(2, 182);
		case PK_PUTAWAY: return S::IS_CONTROL_PRESSED(2, 22) != 0;
		}
		return false;
	}

	static std::vector<CoopRow> CoopRows(std::string& title)
	{
		std::vector<CoopRow> rows;
		const NetStats& ns = NetGetStats();
		char b[64];
		title = kCoopMenuName;
		if (g_cm.screen == 1)
		{
			title = "Join a game";
			rows.push_back({ "Type the room code", CA_NONE });
			std::snprintf(b, sizeof b, "%s_", g_dial.c_str());
			rows.push_back({ b, CA_JOIN_GO });
			return rows;
		}
		if (g_cm.screen == 2)
		{
			title = "Players";
			std::snprintf(b, sizeof b, "%s (you)", g_cfg.net.name.c_str());
			rows.push_back({ b, CA_NONE });
			for (int i = 0; i < 256; i++)
				if (g_remotes[i].active) { std::snprintf(b, sizeof b, "%s%s", g_remotes[i].name, i == kHostId && g_cfg.net.mode == NetMode::Client ? " (host)" : ""); rows.push_back({ b, CA_NONE }); }
			return rows;
		}
		switch (g_cfg.net.mode)
		{
		case NetMode::Host:
			if (ns.roomCode) std::snprintf(b, sizeof b, "Room code %06u", ns.roomCode);
			else std::snprintf(b, sizeof b, "Hosting...");
			rows.push_back({ b, CA_NONE });
			std::snprintf(b, sizeof b, "Players (%d)", ns.connectedPlayers + 1);
			rows.push_back({ b, CA_PLAYERS });
			rows.push_back({ "Stop hosting", CA_LEAVE });
			break;
		case NetMode::Client:
			if (ns.joined)
			{
				std::snprintf(b, sizeof b, "Players (%d)", ns.connectedPlayers + 1);
				rows.push_back({ b, CA_PLAYERS });
				rows.push_back({ "Leave the game", CA_LEAVE });
			}
			else
			{
				rows.push_back({ ns.failed ? "Couldn't join" : "Joining...", CA_NONE });
				rows.push_back({ "Cancel", CA_LEAVE });
			}
			break;
		default:
			rows.push_back({ "Host a game", CA_HOST });
			rows.push_back({ "Join a game", CA_JOIN });
			break;
		}
		return rows;
	}

	static void PhoneText(float x, float y, const char* s, int r, int g, int b, bool literal = true)
	{
		S::SET_TEXT_FONT(0);
		S::SET_TEXT_SCALE(g_cfg.phoneTextW, g_cfg.phoneTextH);
		S::SET_TEXT_COLOUR(r, g, b, 200);
		S::SET_TEXT_DROPSHADOW(false, 0, 0, 0, 0);
		S::SET_TEXT_WRAP(0.0f, 0.95f);
		if (literal) S::DISPLAY_TEXT_WITH_LITERAL_STRING(x, y, "STRING", s);
		else S::DISPLAY_TEXT(x, y, s);
	}

	// the same layout as the phone's own menus (sizes and colours copied from SPcellphoneMain's draw calls)
	static void DrawCoopMenu(const std::string& title, const std::vector<CoopRow>& rows)
	{
		unsigned phoneRt = 0, screenRt = 0;
		S::GET_MOBILE_PHONE_RENDER_ID(&phoneRt);
		S::GET_SCRIPT_RENDERTARGET_RENDER_ID(&screenRt);
		static bool logged = false;
		if (!logged) { logged = true; Log("phone: drawing the co-op menu on render target %u (screen %u)", phoneRt, screenRt); }
		S::SET_TEXT_RENDER_ID(phoneRt);
		S::DRAW_RECT(0.5f, 0.325f, 1.0f, 0.65f, 90, 110, 110, 255);     // list background
		S::DRAW_RECT(0.5f, 0.042f, 1.0f, 0.084f, 30, 50, 50, 255);      // title bar
		PhoneText(0.05f, 0.010f, title.c_str(), 255, 255, 255);
		const int kVisible = 6;
		int first = (std::max)(0, (std::min)(g_cm.sel - kVisible + 1, (int)rows.size() - kVisible));
		for (int i = first; i < (int)rows.size() && i < first + kVisible; i++)
		{
			float y = 0.094f + 0.0814f * (i - first);
			bool hi = i == g_cm.sel;
			if (hi) S::DRAW_RECT(0.475f, y + 0.029f, 0.95f, 0.081f, 40, 60, 60, 255);
			bool dim = rows[i].act == CA_NONE;
			if (hi) PhoneText(0.05f, y, rows[i].text.c_str(), 255, 255, 255);
			else if (dim) PhoneText(0.05f, y, rows[i].text.c_str(), 30, 50, 50);
			else PhoneText(0.05f, y, rows[i].text.c_str(), 0, 0, 0);
		}
		S::DRAW_RECT(0.5f, 0.611f, 1.0f, 0.078f, 20, 30, 30, 255);      // soft keys
		S::DRAW_RECT(0.5f, 0.572f, 1.0f, 0.006f, 40, 60, 60, 255);
		S::DRAW_RECT(0.5f, 0.611f, 0.010f, 0.078f, 40, 60, 60, 255);
		PhoneText(0.05f, 0.578f, g_cm.screen == 1 ? "CP_NAV_CALL" : "CP_NAV_SELECT", 0, 200, 0, false);
		PhoneText(0.741f, 0.578f, "CP_NAV_BACK", 200, 0, 0, false);
		S::SET_TEXT_RENDER_ID(screenRt);
	}

	// back to the phone's own main menu, the way the phone scripts switch between each other
	static void CloseCoopMenu(const char* why, int then = PK_ACCEPT)
	{
		g_reopenKey = then;
		if (!S::HAS_SCRIPT_LOADED("SPcellphoneMain")) { S::REQUEST_SCRIPT("SPcellphoneMain"); g_cm.exiting = true; return; }
		int tid = (int)S::START_NEW_SCRIPT("SPcellphoneMain", 16888);
		S::MARK_SCRIPT_AS_NO_LONGER_NEEDED("SPcellphoneMain");
		uint32_t* g = CTheScripts::m_aGlobalVariables;
		if (g) { g[555] = 0; g[557] = (uint32_t)tid; }
		int net = g_cm.netTid;
		g_cm = CoopMenu{};
		if (net) S::DESTROY_THREAD(net);
		g_dial.clear();
		g_reopenListAt = NowMs() + 350;
		Log("phone: co-op menu closed (%s), phone main menu back on thread %d", why, tid);
	}

	static void UpdateCoopMenu(double now)
	{
		if (g_fakeKeyFrames > 0) g_fakeKeyFrames--;
		if (!g_cfg.phoneMenu) return;
		// the hooks go in a few seconds after the game starts (a one-time ~2 s pause on every game)
		static double firstFrame = 0;
		if (!firstFrame) firstFrame = now;
		static bool hooksAdded = false;
		if (!hooksAdded && now - firstFrame > 5000 && g_me)
		{
			hooksAdded = true;
			RegisterPhoneMenuHooks();
			HookAllNatives();
			HookTextLookup();
			Log("phone: co-op menu hooks %s", g_origStartScript && g_origWait ? "in place" : "MISSING (the phone menu stays the game's own)");
		}

		if (g_reopenListAt && now >= g_reopenListAt)
		{
			g_reopenListAt = 0;
			if (g_phoneUp) { g_fakeKey = g_reopenKey; g_fakeKeyFrames = 3; }
		}
		if (g_cmPendingOpen)
		{
			g_cmPendingOpen = false;
			g_cm = CoopMenu{};
			g_cm.active = true; g_cm.netTid = g_cmPendingTid; g_cm.openedMs = now;
			g_dial.clear();
			S::REQUEST_SCRIPT("SPcellphoneMain");
			Log("phone: co-op menu opened (network script thread %d parked)", g_cm.netTid);
		}
		if (!g_cm.active) return;
		if (!g_phoneUp || (g_cm.netTid && !S::IS_THREAD_ACTIVE(g_cm.netTid)))
		{
			Log("phone: co-op menu gone (phone put away)");
			g_cm = CoopMenu{}; g_dial.clear();
			return;
		}
		if (g_cm.exiting) { CloseCoopMenu("back", g_reopenKey); if (!g_cm.active) return; }

		std::string title;
		std::vector<CoopRow> rows = CoopRows(title);
		// keep the highlight on a row that does something
		auto selectable = [&](int i) { return i >= 0 && i < (int)rows.size() && rows[i].act != CA_NONE; };
		if (!selectable(g_cm.sel)) { for (int i = 0; i < (int)rows.size(); i++) if (selectable(i)) { g_cm.sel = i; break; } }
		if (g_cm.sel >= (int)rows.size()) g_cm.sel = (int)rows.size() - 1;

		bool edge[PK_COUNT]{};
		for (int k = PK_UP; k < PK_COUNT; k++)
		{
			bool d = RawPhoneKey(k);
			edge[k] = d && !g_cm.keyPrev[k] && g_cm.primed;
			g_cm.keyPrev[k] = d;
		}
		g_cm.primed = true;

		if (edge[PK_PUTAWAY]) { CloseCoopMenu("put away", PK_PUTAWAY); return; }
		if (edge[PK_UP] || edge[PK_DOWN])
		{
			int dir = edge[PK_UP] ? -1 : 1;
			for (int i = g_cm.sel + dir; i >= 0 && i < (int)rows.size(); i += dir) if (selectable(i)) { g_cm.sel = i; break; }
		}
		if (edge[PK_ACCEPT] && selectable(g_cm.sel))
		{
			switch (rows[g_cm.sel].act)
			{
			case CA_HOST: Log("phone: co-op menu - host"); Dialed(kDialHost); break;
			case CA_LEAVE: Log("phone: co-op menu - leave"); Dialed(kDialLeave); break;
			case CA_JOIN: g_cm.screen = 1; g_cm.sel = 1; g_dial.clear(); break;
			case CA_PLAYERS: g_cm.screen = 2; g_cm.sel = 0; break;
			case CA_JOIN_GO:
				if (g_dial.size() == 6) { std::string code = g_dial; g_dial.clear(); Log("phone: co-op menu - join %s", code.c_str()); Dialed(code); g_cm.screen = 0; g_cm.sel = 0; }
				else PhoneMsg(4000, "A room code has 6 digits");
				break;
			default: break;
			}
		}
		else if (edge[PK_BACK])
		{
			if (g_cm.screen == 1 && g_cm.dialLenPrev > 0) { /* phone.inl deleted a digit (Backspace) */ }
			else if (g_cm.screen != 0) { g_cm.screen = 0; g_cm.sel = 0; g_dial.clear(); }
			else CloseCoopMenu("back");
		}
		if (g_cm.active) { g_cm.dialLenPrev = g_dial.size(); rows = CoopRows(title); DrawCoopMenu(title, rows); }
	}

	static void CmdPhoneType(std::istringstream& in)
	{
		std::string d; in >> d;
		for (char ch : d) if (ch >= '0' && ch <= '9' && g_dial.size() < 12) g_dial += ch;
		Log("cmd: typed on the phone, now '%s'", g_dial.c_str());
	}

	static void CmdPhoneScale(std::istringstream& in)
	{
		in >> g_cfg.phoneTextW >> g_cfg.phoneTextH;
		Log("cmd: phone menu text scale %.3f x %.3f", g_cfg.phoneTextW, g_cfg.phoneTextH);
	}

	static void CmdPhoneKey(std::istringstream& in)
	{
		std::string k; int frames = 3; in >> k >> frames;
		static const char* names[] = { "", "up", "down", "left", "right", "accept", "back", "putaway" };
		g_fakeKey = PK_NONE;
		for (int i = 1; i < PK_COUNT; i++) if (k == names[i]) g_fakeKey = i;
		g_fakeKeyFrames = g_fakeKey ? frames : 0;
		Log("cmd: phone key %s for %d frames (co-op menu %s, screen %d, row %d)", k.c_str(), g_fakeKeyFrames, g_cm.active ? "open" : "closed", g_cm.screen, g_cm.sel);
	}
}
