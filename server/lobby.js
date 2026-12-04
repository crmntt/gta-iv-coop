// GTA IV Story Co-op lobby: turns the room code a player dials on the in-game phone into the host's address.
// UDP only, no game traffic goes through here. Run: bun server/lobby.js   (LOBBY_PORT, default 27950)
//
// Host  -> LB_REGISTER every ~4 s (token keeps its code), gets LB_ROOM {code}.
// Client-> LB_JOIN {code}, gets LB_HOSTADDR {public + LAN address of the host}; the host gets LB_PEER {client address}
//          and sends a few packets toward the client, which opens its NAT/firewall for the client's hello.
// Wire format: plugin/source/protocol.h (LobbyHeader etc., packed, little-endian; IPs and ports in network order).

const PORT = Number(process.env.LOBBY_PORT || 27950);
const MAGIC = 0x4c564947; // "GIVL"
const VERSION = 1;
const T = { REGISTER: 1, ROOM: 2, JOIN: 3, HOSTADDR: 4, NOROOM: 5, PEER: 6, CLOSE: 7 };
const ROOM_TIMEOUT_MS = 30_000;   // host stopped registering -> room gone
const TOKEN_KEEP_MS = 10 * 60_000; // a host coming back within 10 min gets its old code

const rooms = new Map();  // code -> { token, ip, port, localIp: Uint8Array(4), localPort: Uint8Array(2), players, max, version, name, seen }
const tokens = new Map(); // token -> { code, seen }

const log = (...a) => console.log(new Date().toISOString().slice(11, 19), ...a);

function ipBytes(addr) {
  const m = /(\d+)\.(\d+)\.(\d+)\.(\d+)$/.exec(addr); // also handles "::ffff:1.2.3.4"
  return m ? Uint8Array.from(m.slice(1, 5).map(Number)) : new Uint8Array(4);
}

function header(type, size) {
  const b = new Uint8Array(size);
  const v = new DataView(b.buffer);
  v.setUint32(0, MAGIC, true); b[4] = VERSION; b[5] = type;
  return [b, v];
}

function newCode() {
  for (;;) {
    const c = 100000 + Math.floor(Math.random() * 900000);
    if (!rooms.has(c) && ![...tokens.values()].some((t) => t.code === c)) return c;
  }
}

function name24(bytes) {
  const end = bytes.indexOf(0);
  return new TextDecoder().decode(bytes.subarray(0, end < 0 ? 24 : end));
}

const sock = await Bun.udpSocket({
  port: PORT,
  socket: {
    data(s, buf, port, addr) {
      if (buf.length < 6) return;
      const v = new DataView(buf.buffer, buf.byteOffset, buf.length);
      if (v.getUint32(0, true) !== MAGIC || buf[4] !== VERSION) return;
      const type = buf[5];
      const now = Date.now();

      if ((type === T.REGISTER || type === T.CLOSE) && buf.length >= 6 + 4 + 4 + 2 + 3 + 24) {
        const token = v.getUint32(6, true);
        if (type === T.CLOSE) {
          const t = tokens.get(token);
          if (t && rooms.get(t.code)?.token === token) { rooms.delete(t.code); log(`room ${t.code} closed by its host`); }
          return;
        }
        let t = tokens.get(token);
        if (!t || (rooms.has(t.code) && rooms.get(t.code).token !== token)) {
          // the host made its own code (so it also works on a LAN); use it unless someone else has it
          const want = buf.length >= 47 ? v.getUint32(43, true) : 0;
          const free = want >= 100000 && want <= 999999 && !rooms.has(want) && ![...tokens.values()].some((x) => x.code === want);
          t = { code: free ? want : newCode() }; tokens.set(token, t);
        }
        t.seen = now;
        const isNew = !rooms.has(t.code);
        rooms.set(t.code, {
          token, ip: addr, port,
          localIp: buf.slice(10, 14), localPort: buf.slice(14, 16),
          players: buf[16], max: buf[17], version: buf[18], name: name24(buf.subarray(19, 43)), seen: now,
        });
        if (isNew) log(`room ${t.code} opened by ${rooms.get(t.code).name} at ${addr}:${port}`);
        const [b, ov] = header(T.ROOM, 10);
        ov.setUint32(6, t.code, true);
        s.send(b, port, addr);
        return;
      }

      if (type === T.JOIN && buf.length >= 11) {
        const code = v.getUint32(6, true);
        const r = rooms.get(code);
        if (!r) {
          const [b, ov] = header(T.NOROOM, 10);
          ov.setUint32(6, code, true);
          s.send(b, port, addr);
          log(`join ${code} from ${addr}:${port}: no such room`);
          return;
        }
        // LobbyHostAddr: h(6) code(4) publicIp(4) publicPort(2) localIp(4) localPort(2) players max name[24]
        const [b, ov] = header(T.HOSTADDR, 6 + 4 + 4 + 2 + 4 + 2 + 2 + 24);
        ov.setUint32(6, code, true);
        b.set(ipBytes(r.ip), 10); ov.setUint16(14, r.port, false);
        b.set(r.localIp, 16); b.set(r.localPort, 20);
        b[22] = r.players; b[23] = r.max;
        b.set(new TextEncoder().encode(r.name).subarray(0, 23), 24);
        s.send(b, port, addr);
        // tell the host so it punches toward the joiner
        const [p, pv] = header(T.PEER, 6 + 4 + 2);
        p.set(ipBytes(addr), 6); pv.setUint16(10, port, false);
        s.send(p, r.port, r.ip);
        log(`join ${code} from ${addr}:${port} -> ${r.name} at ${r.ip}:${r.port}`);
      }
    },
  },
});

setInterval(() => {
  const now = Date.now();
  for (const [code, r] of rooms) if (now - r.seen > ROOM_TIMEOUT_MS) { rooms.delete(code); log(`room ${code} timed out`); }
  for (const [tok, t] of tokens) if (now - t.seen > TOKEN_KEEP_MS) tokens.delete(tok);
}, 5000);

log(`lobby listening on UDP ${sock.port}`);
