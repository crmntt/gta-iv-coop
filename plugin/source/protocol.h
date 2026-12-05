// Wire format shared by host and clients. Packed, little-endian (x86 only).
#pragma once
#include <cstdint>

namespace coop
{
	constexpr uint32_t kMagic = 0x43564947; // "GIVC"
	constexpr uint8_t kProtocolVersion = 15;
	constexpr int kMaxPlayers = 16;
	constexpr uint8_t kHostId = 0;
	constexpr uint8_t kEchoId = 99;

	enum PacketType : uint8_t
	{
		PKT_HELLO = 1,   // client -> host: name
		PKT_WELCOME = 2, // host -> client: assigned id
		PKT_STATE = 3,   // anyone -> host, host -> everyone: player state
		PKT_BYE = 4,     // leaving
		PKT_FULL = 5,    // host -> client: server full / version mismatch
		PKT_WORLD = 6,   // owner -> everyone: batch of world entity states (cars, peds)
		PKT_WORLD_REMOVE = 7, // owner -> everyone: these entities are gone / out of range
		PKT_HIT = 8,     // attacker's game -> victim's owner: apply this damage (host routes by destId)
		PKT_TAKE_REQ = 9,   // wants to own one of dest's cars (player started getting in)
		PKT_TAKE_DENY = 10, // owner says no (someone else got it / a player is inside)
		PKT_TAKE_OK = 11,   // owner says yes; requester adopts and broadcasts PKT_TAKEN
		PKT_TAKEN = 12,     // new owner -> everyone: WorldHeader + (oldNetId, newNetId) pairs
		PKT_BLIPS = 13,     // host -> everyone: WorldHeader + BlipEntry[count], the mission's map markers (full list)
		PKT_GATE = 14,      // host -> everyone: WorldHeader + GateInfo, a mission objective waits for players (count = waiting)
		PKT_CUTSCENE = 15,  // host -> everyone: WorldHeader + CutInfo, the host's cutscene (name, state, skip votes)
		PKT_CUT_CLIENT = 16,// client -> host (relayed to all, others ignore): WorldHeader + CutReply, loaded / skip vote
		PKT_STORY = 17,     // host -> everyone: WorldHeader + a story message (story.inl: mission text, dialogue, items, animations, scene camera)
		PKT_PUNCH = 18,     // host -> a client the lobby announced: header only, opens the host's NAT/firewall for that address
		PKT_PING = 19,      // header only: "still here" while this game is paused (save menu, pause menu), sent from a helper thread
		PKT_EVENT = 20,     // anyone -> everyone: WorldHeader + events (extras.inl: thrown grenades / rockets, explosions, dropped weapons, knocked-over objects)
		PKT_MARKERS = 21,   // host -> everyone: WorldHeader + MarkerEntry[count], the yellow ground markers the host's mission draws (objectives.inl)
	};

	enum CombatFlags : uint8_t
	{
		CF_AIM = 1 << 0,
		CF_SHOOT = 1 << 1,
		CF_MELEE = 1 << 2,
	};
	constexpr uint8_t kNoPlayer = 0xFF;

	// ---- world entities (step 2) ----
	enum EntityKind : uint8_t { EK_CAR = 1, EK_PED = 2 };
	enum EntityFlags : uint8_t
	{
		EF_DEAD = 1 << 0,
		EF_SIREN = 1 << 1,
		EF_IN_CAR = 1 << 2, // ped: vehNetId/seat valid
		EF_EXITING = 1 << 3, // ped: getting out of that car right now
		EF_RAGDOLL = 1 << 4, // ped: fallen over (physics), the copy goes ragdoll too
		EF_ON_FIRE = 1 << 5, // ped: burning
		EF_PHONE = 1 << 6,   // ped: on the mobile phone
	};
	constexpr int kCarDoors = 6;
	constexpr int kMaxWorldPacket = 1200; // stay under typical MTU

	enum StateFlags2 : uint8_t
	{
		SF2_RAGDOLL = 1 << 0, // our character is ragdolling (knocked over, thrown off a bike...)
		SF2_ON_FIRE = 1 << 1, // our character is burning
		SF2_PHONE = 1 << 2,   // our character has the phone out / at the ear
		SF2_COVER = 1 << 3,   // our character is in cover
		SF2_CLIMBING = 1 << 4, // our character is on a ladder / climbing (the copy must not fall)
	};

	enum StateFlags : uint8_t
	{
		SF_DRIVING = 1 << 0, // driver of a car; car fields are valid
		SF_DUCKING = 1 << 1,
		SF_IN_AIR = 1 << 2,
		SF_PASSENGER = 1 << 3, // passenger of player `passengerOf`, seat `seat`
		SF_ENTERING = 1 << 4,  // getting into car enterNetId / enterPlayer's car, seat enterSeat
		SF_EXITING = 1 << 5,   // getting out of the car we're in
		SF_ON_MISSION = 1 << 6, // host: a mission is running
		SF_CUTSCENE = 1 << 7,  // a cutscene is playing
	};

	// how a car looks beyond its position: lights, horn, engine, burst tyres, dents
	enum CarLookFlags : uint8_t { CL_ENGINE = 1, CL_LIGHTS = 2, CL_HIGHBEAM = 4, CL_HAZARD = 8, CL_INDICATOR = 16, CL_HORN = 32, CL_FIRE = 64 };
	constexpr int kDentPoints = 8; // front, back, left, right, 4 corners

#pragma pack(push, 1)
	struct CarLook
	{
		uint8_t flags;            // CarLookFlags
		uint8_t tyres;            // bit i: tyre i burst
		int16_t engine;           // engine health (smoke below ~300, fire below 0)
		uint8_t dent[kDentPoints];// how deep the body is pushed in at each point, cm
	};
	struct PacketHeader
	{
		uint32_t magic;
		uint8_t version;
		uint8_t type;
	};

	struct HelloPacket
	{
		PacketHeader h;
		char name[24];
		uint32_t session; // random per join attempt: hellos sent to several host addresses are one player
	};

	struct WelcomePacket
	{
		PacketHeader h;
		uint8_t yourId;
	};

	struct ByePacket
	{
		PacketHeader h;
		uint8_t playerId;
	};

	struct PlayerState
	{
		uint8_t playerId;
		uint32_t seq;
		uint32_t timeMs;    // sender's clock, used for interpolation
		uint8_t flags;      // StateFlags
		uint8_t jumpCount;  // increments on each jump (survives packet loss)
		float pos[3];
		float vel[3];
		float heading;
		uint16_t health;
		// car (valid when SF_DRIVING)
		uint32_t carModel;
		float carQuat[4];
		float carVel[3];
		uint8_t carColour[2];
		float carSteer, carGas, carBrake; // driver inputs, so wheels steer / brake lights match
		uint8_t carHandbrake;
		// combat (step 2b)
		uint32_t weapon;        // weapon in hand
		uint8_t combatFlags;    // CombatFlags
		float aim[3];           // world point the player aims/shoots at
		uint32_t meleeNetId;    // melee target: world entity netId (0 = none)
		uint8_t meleePlayer;    // ... or player id (kNoPlayer = none)
		uint8_t shotCount;      // increments per shot fired (survives packet loss)
		uint8_t passengerOf;    // SF_PASSENGER: whose car
		int8_t seat;            // SF_PASSENGER: passenger seat index
		uint32_t carNetId;      // world id of the car we're in (0 = none / not synced)
		uint32_t enterNetId;    // SF_ENTERING: world id of the car
		uint8_t enterPlayer;    // SF_ENTERING: or this player's car (kNoPlayer = use enterNetId)
		int8_t enterSeat;       // SF_ENTERING: -1 driver, 0.. passenger
		uint8_t meleeCount;     // punches/kicks thrown (event counter)
		// appearance.inl
		uint8_t flags2;         // StateFlags2
		uint8_t radio;          // radio station of the car we're in (0xFF = none / off)
		uint8_t radioSeq;       // bumped when this player changed the station
		uint32_t model;         // our character's model (host: Niko, clients: the multiplayer character)
		uint8_t var[11][2];     // its clothes: drawable/texture per component
		uint8_t carDoors[6];    // SF_DRIVING: how far each door is open (0..250), see kCarDoors
		CarLook carLook;        // SF_DRIVING
		char name[24];
	};

	struct StatePacket
	{
		PacketHeader h;
		PlayerState s;
	};

	// netId = (ownerId << 24) | serial. Only the owner sends updates for its entities.
	struct EntityState
	{
		uint32_t netId;
		uint8_t kind;      // EntityKind
		uint8_t flags;     // EntityFlags
		uint32_t model;    // model hash
		float pos[3];
		float vel[3];
		float quat[4];     // cars
		float heading;     // peds
		uint8_t colour[2]; // cars
		uint32_t vehNetId; // peds in a car
		int8_t seat;       // -1 driver, 0.. passenger
		uint8_t var[11][2];// peds: drawable/texture per component (clothes)
		uint16_t health;
		int8_t steer;      // cars: driver inputs scaled to +-127
		uint8_t gas, brake;// cars: 0..255
		uint8_t handbrake;
		uint32_t weapon;           // peds: weapon in hand
		uint8_t combatFlags;       // peds: CombatFlags
		uint8_t combatPlayer;      // peds: player they're fighting (kNoPlayer = none)
		uint8_t shotCount;         // peds: +1 per shot fired (copies fire when it changes)
		uint32_t combatNetId;      // peds: the NPC (world id) they're fighting, when it isn't a player
		uint8_t lock;              // cars: door lock status (locked cars get their window smashed)
		uint8_t brokenWindows;     // cars: bit i = window i smashed
		uint8_t doors[6];          // cars: how far each door is open, 0 shut .. 250 wide open (front L/R, rear L/R, bonnet, boot)
		CarLook look;              // cars
	};

	// Messages for one player (host routes them by destId). All start with this layout.
	struct DirectedHeader
	{
		PacketHeader h;
		uint8_t fromId; // filled in by the net layer / host
		uint8_t destId;
	};

	struct TakePacket
	{
		PacketHeader h;
		uint8_t fromId;
		uint8_t destId;
		uint32_t netId; // the car
	};

	// Damage report. Copies can't hurt real characters, so whoever sees a copy get hurt tells the owner.
	struct HitPacket
	{
		PacketHeader h;
		uint8_t fromId;        // filled in by the net layer / host
		uint8_t destId;        // owner of the victim
		uint8_t victimIsPlayer;// 1: the destination player himself, 0: one of his world entities
		uint32_t victimNetId;
		uint16_t amount;
		uint32_t weapon;
		uint8_t attackerPlayer;// player id whose character hit (kNoPlayer if an NPC did)
		uint32_t attackerNetId;// NPC attacker's netId (0 if a player did)
	};

	struct WorldHeader
	{
		PacketHeader h;
		uint8_t ownerId;   // filled in by the net layer (host overwrites it for clients)
		uint8_t count;
		uint32_t timeMs;   // owner's clock
	};
	struct BlipEntry
	{
		uint32_t netId;    // car/ped it follows (world id), 0 = fixed spot
		uint8_t kind;      // 0 spot, 1 car, 2 ped
		uint8_t colour;
		uint8_t display;
		uint8_t flags;     // BF_ROUTE: the GPS route leads to it
		uint16_t sprite;
		uint16_t pad2;
		float scale;
		float pos[3];
	};
	enum BlipFlags : uint8_t { BF_ROUTE = 1 };
	struct MarkerEntry
	{
		float pos[3];      // centre (for a "flat" one only x/y count - it sits on the ground)
		float size[3];     // the check's size per axis
		uint8_t flat;      // 2D check: drawn on the ground
		uint8_t pad[3];
	};
	constexpr int kMaxMarkers = 16;
	struct GateInfo
	{
		float pos[3];      // the objective
		float radius;      // everyone must be this close
		uint8_t missingCount;
		uint8_t missing[31]; // player ids still too far away
	};
	struct CutInfo
	{
		uint8_t state;     // 0 none, 1 loading, 2 playing
		uint8_t votes;     // players who want to skip
		uint8_t needed;    // players in the game (all must vote)
		uint8_t pad;
		uint32_t serial;   // changes with every new cutscene
		uint32_t cutMs;    // host's cutscene clock
		char name[24];
	};
	struct CutReply
	{
		uint32_t serial;   // which cutscene this is about
		uint8_t loaded;
		uint8_t vote;      // 1 = skip
		uint8_t pad[2];
	};
	constexpr int kMaxBlipsPerPacket = (kMaxWorldPacket - (int)sizeof(WorldHeader)) / (int)sizeof(BlipEntry);
	constexpr int kMaxEntitiesPerPacket = (kMaxWorldPacket - (int)sizeof(WorldHeader)) / (int)sizeof(EntityState);
	constexpr int kMaxRemovesPerPacket = (kMaxWorldPacket - (int)sizeof(WorldHeader)) / 4;
#pragma pack(pop)

	// ---- lobby (server/lobby.js): room codes you dial on the phone -> the host's address ----
	constexpr uint32_t kLobbyMagic = 0x4C564947; // "GIVL"
	constexpr uint8_t kLobbyVersion = 1;
	constexpr int kDefaultLobbyPort = 27950;
	constexpr int kLanDiscoveryPort = 27961; // LAN: joiners broadcast LB_LANQUERY here, hosts answer
	enum LobbyType : uint8_t
	{
		LB_REGISTER = 1,  // host -> lobby, every few seconds: LobbyRegister. Reply LB_ROOM
		LB_ROOM = 2,      // lobby -> host: LobbyRoom (the room code)
		LB_JOIN = 3,      // client -> lobby: LobbyJoin. Reply LB_HOSTADDR or LB_NOROOM
		LB_HOSTADDR = 4,  // lobby -> client: LobbyHostAddr
		LB_NOROOM = 5,    // lobby -> client: LobbyHeader + code: no such room
		LB_PEER = 6,      // lobby -> host: LobbyPeer, someone is joining from this address (punch toward it)
		LB_CLOSE = 7,     // host -> lobby: room closed
		LB_LANQUERY = 8,  // client -> LAN broadcast (port kLanDiscoveryPort): LobbyRoom, "who has this room?"
		LB_LANREPLY = 9,  // host -> that client, from the game port: LobbyRoom, "me"
	};
#pragma pack(push, 1)
	struct LobbyHeader { uint32_t magic; uint8_t version; uint8_t type; };
	struct LobbyRegister { LobbyHeader h; uint32_t token; uint32_t localIp; uint16_t localPort; uint8_t players, maxPlayers; uint8_t gameVersion; char name[24]; uint32_t wantCode; };
	struct LobbyRoom { LobbyHeader h; uint32_t code; };
	struct LobbyJoin { LobbyHeader h; uint32_t code; uint8_t gameVersion; };
	struct LobbyHostAddr { LobbyHeader h; uint32_t code; uint32_t publicIp; uint16_t publicPort; uint32_t localIp; uint16_t localPort; uint8_t players, maxPlayers; char name[24]; };
	struct LobbyPeer { LobbyHeader h; uint32_t ip; uint16_t port; };
#pragma pack(pop)
}
