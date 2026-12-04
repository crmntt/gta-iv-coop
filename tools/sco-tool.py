# Research tool: reads GTA IV's compiled game scripts (.sco in script.img), so we can see what a script does
# (which natives it calls, its text labels, the code around a call) before hooking it.
#
#   python tools/sco-tool.py extract <game>/common/data/cdimages/script.img <out dir>
#   python tools/sco-tool.py summary <file.sco>                 natives (with counts) and strings it uses
#   python tools/sco-tool.py around <file.sco> <NATIVE or string> [before=40] [after=30]
#
# The archive and the scripts are AES-encrypted with the key inside GTAIV.exe; the tool finds it there by its
# SHA-1 (set GTAIV_EXE if the game isn't in the default Steam folder) and caches it in tools/.ivkey (not committed).
# Needs the "cryptography" Python package. The bytecode table matches 1.0.8.0 (every native call in the phone
# scripts resolves to a known name, so the instruction sizes are right).
import hashlib, os, re, struct, sys, collections

HERE = os.path.dirname(os.path.abspath(__file__))
KEY_CACHE = os.path.join(HERE, '.ivkey')
DEFAULT_EXE = r'F:\SteamLibrary\steamapps\common\Grand Theft Auto IV\GTAIV\GTAIV.exe'
KEY_SHA1 = bytes.fromhex('DEA375EF1E6EF2223A1221C2C575C47BF17EFA5E')


def key():
    if os.path.exists(KEY_CACHE):
        return open(KEY_CACHE, 'rb').read()
    d = open(os.environ.get('GTAIV_EXE', DEFAULT_EXE), 'rb').read()
    for step in (4, 1):
        for i in range(0, len(d) - 32, step):
            if hashlib.sha1(d[i:i + 32]).digest() == KEY_SHA1:
                open(KEY_CACHE, 'wb').write(d[i:i + 32])
                return d[i:i + 32]
    sys.exit('AES key not found in GTAIV.exe')


def decrypt(b):
    from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
    k = key(); n = len(b) // 16 * 16; x = b[:n]
    for _ in range(16):  # GTA IV runs AES-256 ECB over the data 16 times
        c = Cipher(algorithms.AES(k), modes.ECB()).decryptor(); x = c.update(x) + c.finalize()
    return x + b[n:]


def extract(img, out):
    f = open(img, 'rb'); h = f.read(20)
    enc = struct.unpack('<I', h[:4])[0] != 0xA94E2A52
    if enc: h = decrypt(h[:16]) + h[16:]
    magic, ver, n, tsz, esz, _ = struct.unpack('<IIIIHH', h)
    t = f.read(tsz)
    if enc: t = decrypt(t)
    names = t[n * 16:].split(b'\0')
    os.makedirs(out, exist_ok=True)
    for i in range(n):
        size, rtype, off, used, pad = struct.unpack('<IIIHH', t[i * 16:i * 16 + 16])
        f.seek(off * 2048)
        open(os.path.join(out, names[i].decode()), 'wb').write(f.read(used * 2048 - (pad & 0x7FF)))
    print(n, 'files written to', out)


NATIVES = {}
def load_native_names():
    inc = os.path.join(HERE, '..', 'plugin', 'source', 'natives_all.inc')
    for l in open(inc):
        m = re.match(r'\{ 0x([0-9A-F]+), "(\w+)"', l)
        if m: NATIVES[int(m.group(1), 16)] = m.group(2)

# operand sizes by opcode (opcodes >= 80 push the small number opcode - 96)
SIZES = {34: 4, 35: 4, 36: 4, 40: 2, 41: 4, 42: 4, 46: 4, 47: 3, 48: 2, 69: 1, 70: 1, 71: 1, 72: 1, 75: 1, 76: 1, 77: 1, 78: 1}
NAMES = {1: 'ADD', 2: 'SUB', 3: 'MUL', 6: 'NOT', 8: 'EQ', 9: 'NE', 10: 'GT', 11: 'GE', 12: 'LT', 13: 'LE', 31: 'AND', 32: 'OR',
         34: 'JMP', 35: 'JF', 36: 'JT', 40: 'PUSHS', 41: 'PUSHI', 42: 'PUSHF', 43: 'DUP', 44: 'POP', 46: 'CALL', 47: 'FN', 48: 'RET',
         49: 'GET', 50: 'SET', 62: 'VAR', 63: 'LOCAL', 64: 'GLOBAL', 65: 'AREF'}


def load_sco(p):
    d = open(p, 'rb').read()
    magic, cs, lc, gc, fl, sig = struct.unpack('<6I', d[:24])
    return decrypt(d[24:24 + cs])


def disasm(code):
    i = 0; out = []
    while i < len(code):
        op = code[i]; a = i; i += 1
        if op == 45:  # native call: params, returns, hash
            h = struct.unpack('<I', code[i + 2:i + 6])[0]
            out.append((a, 'NATIVE', NATIVES.get(h, '#%08X' % h), code[i], code[i + 1])); i += 6; continue
        if op == 66:  # switch
            n = code[i]; i += 1
            out.append((a, 'SWITCH', [struct.unpack('<II', code[i + k * 8:i + k * 8 + 8]) for k in range(n)])); i += 8 * n; continue
        if op == 67:  # string
            n = code[i]; out.append((a, 'STR', code[i + 1:i + 1 + n].rstrip(b'\0').decode('latin1'))); i += 1 + n; continue
        n = SIZES.get(op, 0); arg = code[i:i + n]; i += n
        if op >= 80: out.append((a, 'PUSH', op - 96)); continue
        v = None
        if n == 4: v = struct.unpack('<f' if op == 42 else '<i', arg)[0]
        elif op == 40: v = struct.unpack('<h', arg)[0]
        elif n: v = tuple(arg)
        out.append((a, NAMES.get(op, 'op%d' % op), v))
    return out


if __name__ == '__main__':
    if len(sys.argv) < 3: sys.exit(__doc__ or 'see the top of this file')
    cmd = sys.argv[1]
    if cmd == 'extract': extract(sys.argv[2], sys.argv[3]); sys.exit()
    load_native_names()
    ins = disasm(load_sco(sys.argv[2]))
    if cmd == 'summary':
        c = collections.Counter(x[2] for x in ins if x[1] == 'NATIVE')
        print('NATIVES:', ' '.join('%s:%d' % kv for kv in sorted(c.items())))
        print('STRINGS:', sorted(set(x[2] for x in ins if x[1] == 'STR')))
    elif cmd == 'around':
        want = sys.argv[3]; before = int(sys.argv[4]) if len(sys.argv) > 4 else 40; after = int(sys.argv[5]) if len(sys.argv) > 5 else 30
        for k, x in enumerate(ins):
            if x[1] in ('NATIVE', 'STR') and x[2] == want:
                print('-----')
                for y in ins[max(0, k - before):k + after]: print('%05X' % y[0], *y[1:])
