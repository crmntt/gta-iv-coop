#define WIN32_LEAN_AND_MEAN
#define _WINSOCK_DEPRECATED_NO_WARNINGS
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <cstring>
#include <cstdio>
#include <random>
#include <vector>
#include "net.h"

#pragma comment(lib, "ws2_32.lib")

namespace coop
{
	namespace
	{
		constexpr double kTimeoutMs = 5000.0;
		constexpr double kHelloIntervalMs = 1000.0;

		struct Peer
		{
			bool used = false;
			sockaddr_in addr{};
			double lastSeen = 0;
			char name[24]{};
			uint32_t session = 0;
		};

		struct EchoItem
		{
			double deliverAt;
			PlayerState s;
		};

		NetConfig g_cfg;
		NetStats g_stats;
		SOCKET g_sock = INVALID_SOCKET;
		bool g_wsa = false;
		uint32_t g_seq = 0;

		// host
		Peer g_peers[kMaxPlayers]; // index = player id, 0 = host itself (unused)

		// client
		sockaddr_in g_hostAddr{};
		double g_lastHello = -1e9;
		double g_hostLastSeen = 0;
		bool g_seen[256]{}; // player ids we've delivered states for (to fire leaves)
		sockaddr_in g_cand[2]{}; // where the host may be (public + LAN address from the lobby, or the ini address)
		int g_candCount = 0;
		uint32_t g_session = 0; // client: our hello's session id
		double g_joinStartMs = 0;

		// lobby
		sockaddr_in g_lobby{};
		bool g_haveLobby = false;
		double g_lastLobbyMs = -1e9;
		uint32_t g_token = 0;      // host: keeps the same room code across re-registrations
		SOCKET g_disc = INVALID_SOCKET; // host: LAN discovery (UDP kLanDiscoveryPort)
		double g_lastLanQueryMs = -1e9;
		volatile double g_lastPollMs = 0; // keep-alive thread: the game is paused when this stops moving

		// echo
		std::vector<EchoItem> g_echoQueue;
		std::mt19937 g_rng{ 12345 };

		PacketHeader MakeHeader(PacketType t) { return PacketHeader{ kMagic, kProtocolVersion, (uint8_t)t }; }

		bool SameAddr(const sockaddr_in& a, const sockaddr_in& b)
		{
			return a.sin_addr.s_addr == b.sin_addr.s_addr && a.sin_port == b.sin_port;
		}

		void SendTo(const void* data, int len, const sockaddr_in& to)
		{
			if (g_sock == INVALID_SOCKET) return;
			sendto(g_sock, (const char*)data, len, 0, (const sockaddr*)&to, sizeof(to));
			g_stats.packetsOut++;
		}

		int CountPeers()
		{
			int n = 0;
			for (int i = 1; i < kMaxPlayers; i++) if (g_peers[i].used) n++;
			return n;
		}

		bool Resolve(const std::string& host, int port, sockaddr_in& out)
		{
			addrinfo hints{}, * res = nullptr; hints.ai_family = AF_INET; hints.ai_socktype = SOCK_DGRAM;
			if (getaddrinfo(host.c_str(), nullptr, &hints, &res) != 0 || !res) return false;
			out = *(sockaddr_in*)res->ai_addr; out.sin_port = htons((u_short)port);
			freeaddrinfo(res);
			return true;
		}

		uint32_t LocalIp() // first LAN IPv4 of this PC (network byte order), for players behind the same router
		{
			char name[256]{};
			if (gethostname(name, sizeof name) != 0) return 0;
			addrinfo hints{}, * res = nullptr; hints.ai_family = AF_INET;
			if (getaddrinfo(name, nullptr, &hints, &res) != 0) return 0;
			uint32_t ip = 0;
			for (addrinfo* a = res; a && !ip; a = a->ai_next)
			{
				uint32_t v = ((sockaddr_in*)a->ai_addr)->sin_addr.s_addr;
				if ((v & 0xFF) != 127) ip = v;
			}
			freeaddrinfo(res);
			return ip;
		}

		bool IsCandidate(const sockaddr_in& a) { for (int i = 0; i < g_candCount; i++) if (SameAddr(a, g_cand[i])) return true; return false; }

		void SendLobbyRegister(uint8_t type)
		{
			LobbyRegister r{ { kLobbyMagic, kLobbyVersion, type } };
			r.token = g_token; r.localIp = LocalIp(); r.localPort = htons((u_short)g_cfg.port);
			r.players = (uint8_t)(1 + CountPeers()); r.maxPlayers = kMaxPlayers; r.gameVersion = kProtocolVersion;
			strncpy_s(r.name, g_cfg.name.c_str(), _TRUNCATE);
			r.wantCode = g_stats.roomCode; // our own code: same one works on the LAN and through the lobby
			SendTo(&r, sizeof r, g_lobby);
		}

		// sends "still here" while the game thread is stuck in a pause / save menu (scripts don't run then)
		DWORD WINAPI KeepAliveThread(void*)
		{
			for (;;)
			{
				Sleep(1000);
				SOCKET s = g_sock;
				if (s == INVALID_SOCKET || !g_stats.joined || NowMs() - g_lastPollMs < 1500.0) continue;
				PacketHeader ping = PacketHeader{ kMagic, kProtocolVersion, (uint8_t)PKT_PING };
				if (g_cfg.mode == NetMode::Host) { for (int i = 1; i < kMaxPlayers; i++) if (g_peers[i].used) sendto(s, (const char*)&ping, sizeof ping, 0, (const sockaddr*)&g_peers[i].addr, sizeof(sockaddr_in)); }
				else if (g_cfg.mode == NetMode::Client) sendto(s, (const char*)&ping, sizeof ping, 0, (const sockaddr*)&g_hostAddr, sizeof(sockaddr_in));
				if (g_cfg.mode == NetMode::Host && g_haveLobby && NowMs() - g_lastLobbyMs > 4000.0) { g_lastLobbyMs = NowMs(); SendLobbyRegister(LB_REGISTER); }
			}
		}

		bool IsDirected(uint8_t t) { return t == PKT_HIT || t == PKT_TAKE_REQ || t == PKT_TAKE_DENY || t == PKT_TAKE_OK; }
		bool IsWorldBroadcast(uint8_t t) { return t == PKT_WORLD || t == PKT_WORLD_REMOVE || t == PKT_TAKEN || t == PKT_BLIPS || t == PKT_GATE || t == PKT_CUTSCENE || t == PKT_CUT_CLIENT || t == PKT_STORY || t == PKT_EVENT || t == PKT_MARKERS; }

		void SetEvent(const char* fmt, const char* a = "", int b = 0)
		{
			char buf[128];
			std::snprintf(buf, sizeof(buf), fmt, a, b);
			g_stats.lastEvent = buf;
		}
	}

	double NowMs()
	{
		static LARGE_INTEGER freq{}, start{};
		if (!freq.QuadPart) { QueryPerformanceFrequency(&freq); QueryPerformanceCounter(&start); }
		LARGE_INTEGER now; QueryPerformanceCounter(&now);
		return double(now.QuadPart - start.QuadPart) * 1000.0 / double(freq.QuadPart);
	}

	bool NetStart(const NetConfig& cfg)
	{
		NetStop();
		g_cfg = cfg;
		g_stats = NetStats{};
		if (cfg.mode == NetMode::Off) return true;
		if (cfg.mode == NetMode::Echo) { g_stats.joined = true; g_stats.lastEvent = "echo test mode"; return true; }
		static bool kaStarted = false;
		if (!kaStarted) { kaStarted = true; CloseHandle(CreateThread(nullptr, 0, KeepAliveThread, nullptr, 0, nullptr)); }
		g_lastPollMs = NowMs();

		WSADATA wsa;
		if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { g_stats.lastEvent = "WSAStartup failed"; return false; }
		g_wsa = true;
		g_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
		if (g_sock == INVALID_SOCKET) { g_stats.lastEvent = "socket() failed"; return false; }
		u_long nb = 1; ioctlsocket(g_sock, FIONBIO, &nb);
		// ignore ICMP "port unreachable" resets on UDP (otherwise recvfrom fails when a peer closes)
		BOOL off = FALSE; DWORD ret = 0;
		WSAIoctl(g_sock, _WSAIOW(IOC_VENDOR, 12) /*SIO_UDP_CONNRESET*/, &off, sizeof(off), nullptr, 0, &ret, nullptr, nullptr);

		if (cfg.mode == NetMode::Host)
		{
			sockaddr_in local{}; local.sin_family = AF_INET; local.sin_addr.s_addr = INADDR_ANY; local.sin_port = htons((u_short)cfg.port);
			if (bind(g_sock, (sockaddr*)&local, sizeof(local)) != 0) { SetEvent("bind to port %s%d failed (in use?)", "", cfg.port); return false; }
			g_stats.joined = true; g_stats.myId = kHostId;
			// our room code: made here, so LAN games work with no internet; the lobby is asked to use the same one
			{
				static uint32_t code = 0;
				if (!code) { std::random_device rd; code = 100000 + rd() % 900000; }
				g_stats.roomCode = code;
			}
			SetEvent("hosting - room code %s%06d", "", (int)g_stats.roomCode);
			g_disc = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			if (g_disc != INVALID_SOCKET)
			{
				BOOL yes = TRUE; setsockopt(g_disc, SOL_SOCKET, SO_REUSEADDR, (const char*)&yes, sizeof yes);
				u_long nb2 = 1; ioctlsocket(g_disc, FIONBIO, &nb2);
				sockaddr_in d{}; d.sin_family = AF_INET; d.sin_addr.s_addr = INADDR_ANY; d.sin_port = htons((u_short)kLanDiscoveryPort);
				if (bind(g_disc, (sockaddr*)&d, sizeof d) != 0) { closesocket(g_disc); g_disc = INVALID_SOCKET; }
			}
			if (!cfg.lobbyHost.empty())
			{
				if (!g_token) { std::random_device rd; g_token = rd() | 1; }
				g_haveLobby = Resolve(cfg.lobbyHost, cfg.lobbyPort, g_lobby);
				if (!g_haveLobby) SetEvent("hosting - room code %s%06d (LAN only: no lobby)", "", (int)g_stats.roomCode);
				g_lastLobbyMs = -1e9;
			}
		}
		else if (cfg.joinCode)
		{
			g_haveLobby = !cfg.lobbyHost.empty() && Resolve(cfg.lobbyHost, cfg.lobbyPort, g_lobby); // no lobby: LAN only
			BOOL yes = TRUE; setsockopt(g_sock, SOL_SOCKET, SO_BROADCAST, (const char*)&yes, sizeof yes);
			g_candCount = 0; g_joinStartMs = NowMs(); g_lastLobbyMs = -1e9; g_lastLanQueryMs = -1e9;
			{ std::random_device rd; g_session = rd() | 1; }
			SetEvent("looking up room %s%06d", "", (int)cfg.joinCode);
		}
		else
		{
			if (!Resolve(cfg.hostAddr, cfg.port, g_hostAddr)) { SetEvent("can't resolve %s", cfg.hostAddr.c_str()); return false; }
			g_cand[0] = g_hostAddr; g_candCount = 1;
			{ std::random_device rd; g_session = rd() | 1; }
			SetEvent("joining %s:%d", cfg.hostAddr.c_str(), cfg.port);
		}
		return true;
	}

	void NetStop()
	{
		if (g_sock != INVALID_SOCKET)
		{
			ByePacket bye{ MakeHeader(PKT_BYE), g_stats.myId };
			if (g_cfg.mode == NetMode::Client && g_stats.joined) SendTo(&bye, sizeof(bye), g_hostAddr);
			if (g_cfg.mode == NetMode::Host) for (int i = 1; i < kMaxPlayers; i++) if (g_peers[i].used) SendTo(&bye, sizeof(bye), g_peers[i].addr);
			if (g_cfg.mode == NetMode::Host && g_haveLobby) SendLobbyRegister(LB_CLOSE);
			SOCKET s = g_sock; g_sock = INVALID_SOCKET; closesocket(s);
			if (g_disc != INVALID_SOCKET) { closesocket(g_disc); g_disc = INVALID_SOCKET; }
		}
		if (g_wsa) { WSACleanup(); g_wsa = false; }
		for (auto& p : g_peers) p = Peer{};
		std::memset(g_seen, 0, sizeof(g_seen));
		g_candCount = 0; g_haveLobby = false;
		g_echoQueue.clear();
	}

	void NetPoll(double nowMs, const StateHandler& onState, const LeaveHandler& onLeave, const WorldHandler& onWorld)
	{
		if (g_cfg.mode == NetMode::Off) return;

		if (g_cfg.mode == NetMode::Echo)
		{
			// deliver due items (jitter means they can arrive out of order, like a real network)
			for (size_t i = 0; i < g_echoQueue.size();)
			{
				if (g_echoQueue[i].deliverAt <= nowMs)
				{
					PlayerState s = g_echoQueue[i].s; s.playerId = kEchoId;
					g_stats.packetsIn++;
					onState(s);
					g_echoQueue[i] = g_echoQueue.back(); g_echoQueue.pop_back();
				}
				else i++;
			}
			g_stats.connectedPlayers = 1;
			return;
		}

		g_lastPollMs = nowMs;
		// host: stay registered with the lobby (also keeps our NAT mapping toward it open)
		if (g_cfg.mode == NetMode::Host && g_haveLobby && nowMs - g_lastLobbyMs > 4000.0) { g_lastLobbyMs = nowMs; SendLobbyRegister(LB_REGISTER); }
		// client with a room code: ask the lobby where the host is
		if (g_cfg.mode == NetMode::Client && g_cfg.joinCode && !g_candCount && !g_stats.failed)
		{
			if (nowMs - g_joinStartMs > 15000.0) { g_stats.failed = true; SetEvent("nobody has room %s%06d (not on this network, and the lobby didn't answer)", "", (int)g_cfg.joinCode); }
			else if (nowMs - g_lastLobbyMs > 1000.0)
			{
				g_lastLobbyMs = nowMs;
				if (g_haveLobby)
				{
					LobbyJoin j{ { kLobbyMagic, kLobbyVersion, LB_JOIN }, g_cfg.joinCode, kProtocolVersion };
					SendTo(&j, sizeof j, g_lobby);
				}
				// and ask the local network (works with no internet)
				LobbyRoom q{ { kLobbyMagic, kLobbyVersion, LB_LANQUERY }, g_cfg.joinCode };
				sockaddr_in b{}; b.sin_family = AF_INET; b.sin_port = htons((u_short)kLanDiscoveryPort);
				b.sin_addr.s_addr = INADDR_BROADCAST; SendTo(&q, sizeof q, b);
				b.sin_addr.s_addr = htonl(INADDR_LOOPBACK); SendTo(&q, sizeof q, b); // a host on this PC
			}
		}
		// client: keep saying hello until welcomed (to every address the host may have)
		if (g_cfg.mode == NetMode::Client && !g_stats.joined && !g_stats.failed && g_candCount && nowMs - g_lastHello > kHelloIntervalMs)
		{
			HelloPacket hp{ MakeHeader(PKT_HELLO) };
			strncpy_s(hp.name, g_cfg.name.c_str(), _TRUNCATE);
			hp.session = g_session;
			for (int i = 0; i < g_candCount; i++) SendTo(&hp, sizeof(hp), g_cand[i]);
			g_lastHello = nowMs;
			if (g_cfg.joinCode && nowMs - g_joinStartMs > 20000.0) { g_stats.failed = true; SetEvent("room %s%06d found, but the host doesn't answer (firewall/NAT)", "", (int)g_cfg.joinCode); }
		}

		char buf[1500];
		// host: LAN "who has room X?" -> answer from the game socket, so the joiner learns our game address
		while (g_cfg.mode == NetMode::Host && g_disc != INVALID_SOCKET)
		{
			sockaddr_in from{}; int fromLen = sizeof(from);
			int n = recvfrom(g_disc, buf, sizeof(buf), 0, (sockaddr*)&from, &fromLen);
			if (n <= 0) break;
			auto* q = (LobbyRoom*)buf;
			if (n >= (int)sizeof(LobbyRoom) && q->h.magic == kLobbyMagic && q->h.type == LB_LANQUERY && q->code == g_stats.roomCode && g_stats.roomCode)
			{
				LobbyRoom r{ { kLobbyMagic, kLobbyVersion, LB_LANREPLY }, g_stats.roomCode };
				SendTo(&r, sizeof r, from);
			}
		}
		for (;;)
		{
			sockaddr_in from{}; int fromLen = sizeof(from);
			int n = recvfrom(g_sock, buf, sizeof(buf), 0, (sockaddr*)&from, &fromLen);
			if (n <= 0) break;
			if (n < (int)sizeof(PacketHeader)) continue;
			if (g_cfg.mode == NetMode::Client && g_cfg.joinCode && n >= (int)sizeof(LobbyRoom) && ((LobbyHeader*)buf)->magic == kLobbyMagic
				&& ((LobbyHeader*)buf)->type == LB_LANREPLY && ((LobbyRoom*)buf)->code == g_cfg.joinCode)
			{
				g_stats.packetsIn++;
				if (!g_stats.joined && !IsCandidate(from) && g_candCount < 2)
				{
					g_cand[g_candCount++] = from; g_lastHello = -1e9;
					SetEvent("room found on the local network - joining%s");
				}
				continue;
			}
			if (g_haveLobby && SameAddr(from, g_lobby) && n >= (int)sizeof(LobbyHeader) && ((LobbyHeader*)buf)->magic == kLobbyMagic)
			{
				uint8_t lt = ((LobbyHeader*)buf)->type;
				g_stats.packetsIn++;
				if (lt == LB_ROOM && n >= (int)sizeof(LobbyRoom) && g_cfg.mode == NetMode::Host)
				{
					uint32_t code = ((LobbyRoom*)buf)->code;
					if (code != g_stats.roomCode) { g_stats.roomCode = code; SetEvent("hosting - room code %s%06d (ours was taken)", "", (int)code); }
				}
				else if (lt == LB_PEER && n >= (int)sizeof(LobbyPeer) && g_cfg.mode == NetMode::Host)
				{
					sockaddr_in to{}; to.sin_family = AF_INET; to.sin_addr.s_addr = ((LobbyPeer*)buf)->ip; to.sin_port = ((LobbyPeer*)buf)->port;
					PacketHeader p = MakeHeader(PKT_PUNCH);
					SendTo(&p, sizeof p, to); SendTo(&p, sizeof p, to); // opens our NAT toward the joiner
				}
				else if (lt == LB_HOSTADDR && n >= (int)sizeof(LobbyHostAddr) && g_cfg.mode == NetMode::Client && !g_stats.joined && g_candCount < 2)
				{
					auto* ha = (LobbyHostAddr*)buf;
					auto add = [](uint32_t ip, uint16_t port) {
						sockaddr_in a{}; a.sin_family = AF_INET; a.sin_addr.s_addr = ip; a.sin_port = port;
						if (ip && g_candCount < 2 && !IsCandidate(a)) g_cand[g_candCount++] = a;
					};
					add(ha->publicIp, ha->publicPort);
					add(ha->localIp, ha->localPort);
					g_lastHello = -1e9;
					char nm[25]{}; std::memcpy(nm, ha->name, 24);
					SetEvent("room found (%s's game) - joining", nm);
				}
				else if (lt == LB_NOROOM && g_cfg.mode == NetMode::Client)
				{
					g_stats.failed = true; SetEvent("there's no room %s%06d", "", (int)g_cfg.joinCode);
				}
				continue;
			}
			auto* h = (PacketHeader*)buf;
			if (h->magic != kMagic) continue;
			g_stats.packetsIn++;

			if (h->version != kProtocolVersion)
			{
				if (g_cfg.mode == NetMode::Host && h->type == PKT_HELLO) { PacketHeader f = MakeHeader(PKT_FULL); SendTo(&f, sizeof(f), from); }
				continue;
			}

			if (g_cfg.mode == NetMode::Host)
			{
				int id = -1;
				for (int i = 1; i < kMaxPlayers; i++) if (g_peers[i].used && SameAddr(g_peers[i].addr, from)) { id = i; break; }

				if (h->type == PKT_HELLO && n >= (int)sizeof(HelloPacket))
				{
					uint32_t session = ((HelloPacket*)buf)->session;
					if (id < 0 && session)
					{
						// the same player saying hello on another path (LAN + public address): it already has an id
						bool dup = false;
						for (int i = 1; i < kMaxPlayers; i++) if (g_peers[i].used && g_peers[i].session == session) dup = true;
						if (dup) continue;
					}
					if (id < 0)
					{
						for (int i = 1; i < kMaxPlayers; i++) if (!g_peers[i].used) { id = i; break; }
						if (id < 0) { PacketHeader f = MakeHeader(PKT_FULL); SendTo(&f, sizeof(f), from); continue; }
						g_peers[id].used = true; g_peers[id].addr = from; g_peers[id].session = session;
						std::memcpy(g_peers[id].name, ((HelloPacket*)buf)->name, sizeof(g_peers[id].name));
						g_peers[id].name[23] = 0;
						SetEvent("%s joined (id %d)", g_peers[id].name, id);
					}
					g_peers[id].lastSeen = nowMs;
					WelcomePacket w{ MakeHeader(PKT_WELCOME), (uint8_t)id };
					SendTo(&w, sizeof(w), from);
				}
				else if (h->type == PKT_STATE && n >= (int)sizeof(StatePacket) && id > 0)
				{
					auto* sp = (StatePacket*)buf;
					sp->s.playerId = (uint8_t)id; // never trust the id a client claims
					g_peers[id].lastSeen = nowMs;
					onState(sp->s);
					for (int i = 1; i < kMaxPlayers; i++) if (i != id && g_peers[i].used) SendTo(sp, sizeof(StatePacket), g_peers[i].addr);
				}
				else if (IsWorldBroadcast(h->type) && n >= (int)sizeof(WorldHeader) && id > 0)
				{
					((WorldHeader*)buf)->ownerId = (uint8_t)id; // never trust the owner a client claims
					g_peers[id].lastSeen = nowMs;
					onWorld((const uint8_t*)buf, n);
					for (int i = 1; i < kMaxPlayers; i++) if (i != id && g_peers[i].used) SendTo(buf, n, g_peers[i].addr);
				}
				else if (IsDirected(h->type) && n >= (int)sizeof(DirectedHeader) && id > 0)
				{
					auto* hp = (DirectedHeader*)buf;
					hp->fromId = (uint8_t)id;
					if (hp->destId == kHostId) onWorld((const uint8_t*)buf, n);
					else if (hp->destId < kMaxPlayers && g_peers[hp->destId].used) SendTo(buf, n, g_peers[hp->destId].addr);
				}
				else if (h->type == PKT_BYE && id > 0)
				{
					g_peers[id].lastSeen = -1e18; // timeout handler below removes it
				}
				else if (h->type == PKT_PING && id > 0) g_peers[id].lastSeen = nowMs;
			}
			else // client
			{
				if (!(g_stats.joined ? SameAddr(from, g_hostAddr) : IsCandidate(from))) continue;
				if (!g_stats.joined && h->type != PKT_WELCOME && h->type != PKT_FULL) continue; // (punches etc.)
				g_hostLastSeen = nowMs;
				if (h->type == PKT_WELCOME && n >= (int)sizeof(WelcomePacket))
				{
					g_hostAddr = from; // whichever of the host's addresses answered
					if (!g_stats.joined) SetEvent("joined as id %s%d", "", ((WelcomePacket*)buf)->yourId);
					g_stats.joined = true; g_stats.myId = ((WelcomePacket*)buf)->yourId;
				}
				else if (h->type == PKT_STATE && n >= (int)sizeof(StatePacket))
				{
					auto* sp = (StatePacket*)buf;
					if (sp->s.playerId == g_stats.myId) continue;
					g_seen[sp->s.playerId] = true;
					onState(sp->s);
				}
				else if (IsWorldBroadcast(h->type) && n >= (int)sizeof(WorldHeader))
				{
					if (((WorldHeader*)buf)->ownerId != g_stats.myId) onWorld((const uint8_t*)buf, n);
				}
				else if (IsDirected(h->type) && n >= (int)sizeof(DirectedHeader))
				{
					if (((DirectedHeader*)buf)->destId == g_stats.myId) onWorld((const uint8_t*)buf, n);
				}
				else if (h->type == PKT_BYE && n >= (int)sizeof(ByePacket))
				{
					uint8_t pid = ((ByePacket*)buf)->playerId;
					if (pid == kHostId) // host left: everyone goes
					{
						for (int i = 0; i < 256; i++) if (g_seen[i]) { g_seen[i] = false; onLeave((uint8_t)i); }
						g_stats.joined = false; SetEvent("host closed the session%s", "");
					}
					else if (g_seen[pid]) { g_seen[pid] = false; onLeave(pid); }
				}
				else if (h->type == PKT_FULL) { SetEvent("host is full or a different version%s"); if (g_cfg.joinCode) g_stats.failed = true; }
			}
		}

		// timeouts
		if (g_cfg.mode == NetMode::Host)
		{
			for (int i = 1; i < kMaxPlayers; i++)
			{
				if (g_peers[i].used && nowMs - g_peers[i].lastSeen > kTimeoutMs)
				{
					SetEvent("%s left (id %d)", g_peers[i].name, i);
					g_peers[i] = Peer{};
					onLeave((uint8_t)i);
					ByePacket bye{ MakeHeader(PKT_BYE), (uint8_t)i };
					for (int j = 1; j < kMaxPlayers; j++) if (g_peers[j].used) SendTo(&bye, sizeof(bye), g_peers[j].addr);
				}
			}
			g_stats.connectedPlayers = CountPeers();
		}
		else
		{
			if (g_stats.joined && nowMs - g_hostLastSeen > kTimeoutMs)
			{
				for (int i = 0; i < 256; i++) if (g_seen[i]) { g_seen[i] = false; onLeave((uint8_t)i); }
				g_stats.joined = false; SetEvent("lost connection to host%s");
			}
			int n = 0; for (int i = 0; i < 256; i++) if (g_seen[i]) n++;
			g_stats.connectedPlayers = n;
		}
	}

	// "still here" once a second while we have nothing to send (our player is dead / busted / loading): without it
	// the others drop us after 5 s and delete everything of ours, cars they ride in included
	void NetKeepAlive(double nowMs)
	{
		static double last = 0;
		if (g_sock == INVALID_SOCKET || nowMs - last < 1000.0) return;
		last = nowMs;
		PacketHeader ping = MakeHeader(PKT_PING);
		if (g_cfg.mode == NetMode::Host) { for (int i = 1; i < kMaxPlayers; i++) if (g_peers[i].used) SendTo(&ping, sizeof ping, g_peers[i].addr); }
		else if (g_cfg.mode == NetMode::Client && g_stats.joined) SendTo(&ping, sizeof ping, g_hostAddr);
	}

	void NetSendState(PlayerState s, double nowMs)
	{
		s.seq = ++g_seq;
		std::strncpy(s.name, g_cfg.name.c_str(), sizeof(s.name) - 1);
		s.name[sizeof(s.name) - 1] = 0;

		if (g_cfg.mode == NetMode::Echo)
		{
			std::uniform_int_distribution<int> pct(0, 99), jit(-g_cfg.echoJitterMs, g_cfg.echoJitterMs);
			g_stats.packetsOut++;
			if (pct(g_rng) < g_cfg.echoLossPct) return; // dropped
			double delay = g_cfg.echoDelayMs + (g_cfg.echoJitterMs > 0 ? jit(g_rng) : 0);
			g_echoQueue.push_back({ nowMs + (delay < 0 ? 0 : delay), s });
			return;
		}
		if (g_sock == INVALID_SOCKET || !g_stats.joined) return;

		StatePacket sp{ MakeHeader(PKT_STATE), s };
		sp.s.playerId = g_stats.myId;
		if (g_cfg.mode == NetMode::Host)
		{
			for (int i = 1; i < kMaxPlayers; i++) if (g_peers[i].used) SendTo(&sp, sizeof(sp), g_peers[i].addr);
		}
		else SendTo(&sp, sizeof(sp), g_hostAddr);
	}

	void NetSendWorld(void* packet, int len)
	{
		if (g_sock == INVALID_SOCKET || !g_stats.joined || len < (int)sizeof(WorldHeader)) return;
		if (g_cfg.mode != NetMode::Host && g_cfg.mode != NetMode::Client) return;
		auto* wh = (WorldHeader*)packet;
		wh->h = MakeHeader((PacketType)wh->h.type);
		wh->ownerId = g_stats.myId;
		if (g_cfg.mode == NetMode::Host)
		{
			for (int i = 1; i < kMaxPlayers; i++) if (g_peers[i].used) SendTo(packet, len, g_peers[i].addr);
		}
		else SendTo(packet, len, g_hostAddr);
	}

	bool NetIsMultiplayer() { return g_cfg.mode == NetMode::Host || g_cfg.mode == NetMode::Client; }

	void NetSendDirected(void* packet, int len, uint8_t type)
	{
		if (g_sock == INVALID_SOCKET || !g_stats.joined || len < (int)sizeof(DirectedHeader)) return;
		auto* dh = (DirectedHeader*)packet;
		dh->h = MakeHeader((PacketType)type);
		dh->fromId = g_stats.myId;
		if (dh->destId == g_stats.myId) return; // our own: caller handles it directly
		if (g_cfg.mode == NetMode::Host)
		{
			if (dh->destId < kMaxPlayers && g_peers[dh->destId].used) SendTo(packet, len, g_peers[dh->destId].addr);
		}
		else if (g_cfg.mode == NetMode::Client) SendTo(packet, len, g_hostAddr);
	}

	const NetStats& NetGetStats() { return g_stats; }
}
