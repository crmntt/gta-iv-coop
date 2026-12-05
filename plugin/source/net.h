// UDP transport: host relays states between clients; echo mode is a fake lossy network for solo testing.
// No game code in here, so it compiles separately from the SDK.
#pragma once
#include "protocol.h"
#include <functional>
#include <string>

namespace coop
{
	enum class NetMode { Off, Host, Client, Echo };

	struct NetConfig
	{
		NetMode mode = NetMode::Off;
		std::string hostAddr = "127.0.0.1";
		int port = 27960;
		std::string name = "Niko";
		int echoDelayMs = 120;
		int echoJitterMs = 40;
		int echoLossPct = 5;
		// step 6: room codes. Host: registers with the lobby (if lobbyHost is set) and gets a code.
		// Client: joinCode != 0 asks the lobby for that room's address instead of using hostAddr.
		std::string lobbyHost;
		int lobbyPort = kDefaultLobbyPort;
		uint32_t joinCode = 0;
	};

	struct NetStats
	{
		int connectedPlayers = 0; // others we hear from
		bool joined = false;      // client: got WELCOME
		uint8_t myId = 0;
		unsigned packetsIn = 0, packetsOut = 0;
		std::string lastEvent;
		uint32_t roomCode = 0; // host: our code from the lobby (0 = none yet / no lobby)
		bool failed = false;   // client: gave up (no such room, lobby silent, host full)
	};

	using StateHandler = std::function<void(const PlayerState&)>;
	using LeaveHandler = std::function<void(uint8_t playerId)>;
	// world packets (PKT_WORLD / PKT_WORLD_REMOVE), starting with WorldHeader; ownerId is trustworthy
	using WorldHandler = std::function<void(const uint8_t* data, int len)>;

	bool NetStart(const NetConfig& cfg);
	void NetStop();
	// Call once per frame: receives packets, handles joins/timeouts, delivers states.
	void NetPoll(double nowMs, const StateHandler& onState, const LeaveHandler& onLeave, const WorldHandler& onWorld);
	// Send our own state (playerId is filled in by the net layer).
	void NetSendState(PlayerState s, double nowMs);
	void NetKeepAlive(double nowMs); // while our player is dead / busted: only "still here"
	// Send a world packet (WorldHeader + payload). ownerId is filled in. No-op in echo/off mode.
	void NetSendWorld(void* packet, int len);
	bool NetIsMultiplayer(); // host or client (not echo/off)
	// Send a message to one player (starts with DirectedHeader; host relays). fromId is filled in.
	// Received ones are delivered via the WorldHandler.
	void NetSendDirected(void* packet, int len, uint8_t type);
	inline void NetSendHit(HitPacket hp) { NetSendDirected(&hp, sizeof(hp), PKT_HIT); }
	const NetStats& NetGetStats();
	double NowMs();
}
