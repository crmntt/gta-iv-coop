// Step 6: host / join / leave from the in-game phone, and joining a game that's already going.
// The phone's own script started before our native hooks, so the plugin watches the keyboard itself while the
// phone is on screen: number keys build the dialed number, Backspace deletes a digit, Enter "calls" it.
//   2667  (C-O-O-P)    host: the lobby (server/lobby.js) hands out a 6-digit room code, shown on screen
//   <6-digit code>     join that room
//   53283 (L-E-A-V-E)  leave the co-op game / stop hosting
// Other numbers are left to the game (cheats, contacts).
// Included by dllmain.cpp after cutscenes.inl (GameWindowInFront) and story.inl.

namespace coop
{
	static bool Restart(bool reloadIni); // dllmain.cpp
	static bool CoopMenuActive();         // phonemenu.inl

	static const char* const kDialHost = "2667";
	static const char* const kDialLeave = "53283";

	static std::string g_dial;              // what's been typed on the phone so far
	static bool g_keyPrev[256]{};
	static bool g_phoneUp = false;
	static double g_phoneMsgUntil = 0;
	static char g_phoneMsg[200] = "";
	static uint32_t g_shownCode = 0;        // host: the room code we last announced
	static bool g_wasJoined = false, g_wasFailed = false;
	static bool g_placed = false;           // client: put next to the host once after joining

	static void PhoneMsg(double ms, const char* fmt, ...)
	{
		va_list ap; va_start(ap, fmt);
		std::vsnprintf(g_phoneMsg, sizeof g_phoneMsg, fmt, ap);
		va_end(ap);
		g_phoneMsgUntil = NowMs() + ms;
		Log("phone: %s", g_phoneMsg);
	}

	static bool KeyEdge(int vk)
	{
		bool down = (GetAsyncKeyState(vk) & 0x8000) != 0;
		bool edge = down && !g_keyPrev[vk];
		g_keyPrev[vk] = down;
		return edge;
	}

	// change what this game is (solo / host / client) without touching the ini
	static bool SwitchMode(NetMode m, uint32_t code)
	{
		g_cfg.net.mode = m;
		g_cfg.net.joinCode = code;
		g_shownCode = 0; g_wasJoined = false; g_wasFailed = false; g_placed = false;
		return Restart(false);
	}

	static void Dialed(const std::string& num)
	{
		const NetStats& ns = NetGetStats();
		Log("phone: dialed %s", num.c_str());
		if (num == kDialHost)
		{
			if (g_cfg.net.mode == NetMode::Host)
			{
				if (ns.roomCode) PhoneMsg(12000, "You're hosting. Room code %06u - friends dial it on their phone", ns.roomCode);
				else PhoneMsg(8000, "You're hosting (no room code: lobby unreachable)");
				return;
			}
			if (g_cfg.net.mode == NetMode::Client && ns.joined) { PhoneMsg(8000, "You're in someone's game - dial %s to leave first", kDialLeave); return; }
			if (!SwitchMode(NetMode::Host, 0))
			{
				PhoneMsg(10000, "Couldn't host: %s", NetGetStats().lastEvent.c_str());
				SwitchMode(NetMode::Off, 0);
				return;
			}
			PhoneMsg(10000, "Hosting co-op - getting a room code...");
		}
		else if (num == kDialLeave)
		{
			if (g_cfg.net.mode == NetMode::Off || g_cfg.net.mode == NetMode::Echo) { PhoneMsg(6000, "You're not in a co-op game"); return; }
			SwitchMode(NetMode::Off, 0);
			PhoneMsg(8000, "Left co-op - back to your own game");
		}
		else if (num.size() == 6 && num[0] != '0')
		{
			if (g_cfg.net.mode == NetMode::Host && ns.connectedPlayers > 0) { PhoneMsg(8000, "You're hosting %d player(s) - dial %s to stop first", ns.connectedPlayers, kDialLeave); return; }
			uint32_t code = (uint32_t)std::strtoul(num.c_str(), nullptr, 10);
			if (!SwitchMode(NetMode::Client, code)) { PhoneMsg(10000, "Couldn't join: %s", NetGetStats().lastEvent.c_str()); SwitchMode(NetMode::Off, 0); return; }
			PhoneMsg(20000, "Calling room %06u...", code);
		}
	}

	static void UpdatePhone(double now)
	{
		bool up = S::CAN_PHONE_BE_SEEN_ON_SCREEN() != 0;
		if (up != g_phoneUp) { g_phoneUp = up; if (!up) g_dial.clear(); }
		bool use = up && GameWindowInFront();
		// read every key each frame (edges), so a key held while taking the phone out doesn't count
		for (int d = 0; d < 10; d++)
		{
			bool e = KeyEdge('0' + d);
			e = KeyEdge(VK_NUMPAD0 + d) || e;
			if (e && use && g_dial.size() < 12) g_dial += char('0' + d);
		}
		if (KeyEdge(VK_BACK) && use && !g_dial.empty()) g_dial.pop_back();
		if (KeyEdge(VK_RETURN) && use && !g_dial.empty() && !CoopMenuActive()) { std::string n = g_dial; g_dial.clear(); Dialed(n); }

		// tell the player what the network did
		const NetStats& ns = NetGetStats();
		if (g_cfg.net.mode == NetMode::Host && ns.roomCode && ns.roomCode != g_shownCode)
		{
			g_shownCode = ns.roomCode;
			PhoneMsg(15000, "Hosting co-op. Room code %06u - friends dial it on their phone", ns.roomCode);
		}
		if (g_cfg.net.mode == NetMode::Client)
		{
			if (ns.joined && !g_wasJoined) PhoneMsg(6000, "Joined the co-op game (player %d)", ns.myId);
			if (!ns.joined && g_wasJoined) PhoneMsg(8000, "Disconnected: %s", ns.lastEvent.c_str());
			if (ns.failed && !g_wasFailed) PhoneMsg(10000, "Couldn't join: %s", ns.lastEvent.c_str());
			g_wasJoined = ns.joined; g_wasFailed = ns.failed;
		}
	}

	// a player joining mid-game appears next to the host (once per join)
	static void UpdateJoinPlacement()
	{
		if (g_cfg.net.mode != NetMode::Client || !NetGetStats().joined) { g_placed = false; return; }
		if (g_placed || !g_cfg.joinTeleport || !g_me) return;
		Remote& r = g_remotes[kHostId];
		if (!r.active || r.interp.Empty()) return;
		g_placed = true;
		V3 p(r.interp.Newest().pos);
		float x = p.x + 2.5f, y = p.y + 1.5f, z = p.z;
		S::REQUEST_COLLISION_AT_POSN(x, y, z); S::LOAD_SCENE(x, y, z);
		if (S::IS_CHAR_IN_ANY_CAR(g_me)) S::WARP_CHAR_FROM_CAR_TO_COORD(g_me, x, y, z);
		else S::SET_CHAR_COORDINATES(g_me, x, y, z);
		Log("join: placed next to the host at %.1f %.1f %.1f", x, y, z);
	}

	// overlay lines (dllmain DrawOverlay)
	static void DrawPhoneText(double now)
	{
		if (now < g_phoneMsgUntil) Text(0.50f, 0.55f, 0.38f, g_phoneMsg, 255, 235, 120);
		else if (g_phoneUp && (g_cfg.net.mode == NetMode::Off || g_cfg.net.mode == NetMode::Echo))
			Text(0.50f, 0.55f, 0.30f, "Co-op: Menu > Co-op on the phone, or dial 2667 to host / a room code to join", 200, 220, 255);
		if (g_phoneUp && !g_dial.empty())
		{
			char line[64]; std::snprintf(line, sizeof line, "dialing %s", g_dial.c_str());
			Text(0.50f, 0.59f, 0.30f, line, 200, 220, 255);
		}
	}

	static void CmdPhone()
	{
		const NetStats& ns = NetGetStats();
		Log("cmd: phone up %d (CAN_PHONE_BE_SEEN_ON_SCREEN) dial '%s' | mode %d joined %d failed %d room %06u | %s", (int)g_phoneUp, g_dial.c_str(),
			(int)g_cfg.net.mode, (int)ns.joined, (int)ns.failed, ns.roomCode, ns.lastEvent.c_str());
	}
}
