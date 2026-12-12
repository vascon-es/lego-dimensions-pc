"""4.5.1: inflate dos blocos DFLT da TT em que TODO cabecalho de bloco deflate guarda o tipo 00 querendo dizer 10 (dinamico).

O nu2dat.unpack troca so o primeiro cabecalho de cada bloco DFLT (basta nos pacotes do PS4); nos do Wii U um bloco DFLT
tem varios blocos deflate e o zlib para no segundo. Este inflate (puro Python, so leitura) trata todos. Conferido: o
\\gui\\gui3\\localisation\\text.csv do PATCH do Wii U sai igual, byte a byte, ao do PS4.
uso: ttinflate.py PACOTE.DAT offset tamanho_guardado tamanho_real saida
"""
import struct
import sys

LEN_BASE = [3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258]
LEN_EXTRA = [0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0]
DIST_BASE = [1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073,
             4097, 6145, 8193, 12289, 16385, 24577]
DIST_EXTRA = [0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13]
CL_ORDER = [16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15]


class Bits:
    def __init__(self, data):
        self.data, self.pos, self.bit = data, 0, 0
        self.buf, self.cnt = 0, 0

    def need(self, n):
        while self.cnt < n:
            b = self.data[self.pos] if self.pos < len(self.data) else 0
            self.pos += 1
            self.buf |= b << self.cnt
            self.cnt += 8

    def get(self, n):
        if n == 0:
            return 0
        self.need(n)
        v = self.buf & ((1 << n) - 1)
        self.buf >>= n
        self.cnt -= n
        return v


def build(lengths):
    """Huffman canonico -> {(tamanho, codigo lido do bit menos significativo): simbolo}."""
    maxlen = max(lengths) if lengths else 0
    bl_count = [0] * (maxlen + 1)
    for l in lengths:
        if l:
            bl_count[l] += 1
    code, next_code = 0, [0] * (maxlen + 2)
    for b in range(1, maxlen + 1):
        code = (code + bl_count[b - 1]) << 1
        next_code[b] = code
    table = {}
    for sym, l in enumerate(lengths):
        if l:
            c = next_code[l]
            next_code[l] += 1
            rev = int(format(c, '0%db' % l)[::-1], 2)
            table[(l, rev)] = sym
    return table, maxlen


def decode(bits, huff):
    table, maxlen = huff
    code = 0
    for l in range(1, maxlen + 1):
        code |= bits.get(1) << (l - 1)
        s = table.get((l, code))
        if s is not None:
            return s
    raise ValueError('bad huffman code')


FIXED_LIT = build([8] * 144 + [9] * 112 + [7] * 24 + [8] * 8)
FIXED_DIST = build([5] * 30)


def inflate(data, size):
    bits, out = Bits(data), bytearray()
    while len(out) < size:
        final = bits.get(1)
        btype = bits.get(2)
        if btype == 0:
            btype = 2  # TT: 00 = dinamico
        if btype == 1:
            lit, dist = FIXED_LIT, FIXED_DIST
        elif btype == 2:
            hlit, hdist, hclen = bits.get(5) + 257, bits.get(5) + 1, bits.get(4) + 4
            cl = [0] * 19
            for i in range(hclen):
                cl[CL_ORDER[i]] = bits.get(3)
            clh = build(cl)
            lens = []
            while len(lens) < hlit + hdist:
                s = decode(bits, clh)
                if s < 16:
                    lens.append(s)
                elif s == 16:
                    lens += [lens[-1]] * (3 + bits.get(2))
                elif s == 17:
                    lens += [0] * (3 + bits.get(3))
                else:
                    lens += [0] * (11 + bits.get(7))
            lit, dist = build(lens[:hlit]), build(lens[hlit:])
        else:
            raise ValueError('block type 3')
        while True:
            s = decode(bits, lit)
            if s < 256:
                out.append(s)
            elif s == 256:
                break
            else:
                s -= 257
                length = LEN_BASE[s] + bits.get(LEN_EXTRA[s])
                d = decode(bits, dist)
                back = DIST_BASE[d] + bits.get(DIST_EXTRA[d])
                start = len(out) - back
                if start < 0:
                    raise ValueError('distance too far back')
                for i in range(length):
                    out.append(out[start + i])
        if final:
            break
    return bytes(out[:size])


def unpack(raw, size):
    out, pos = bytearray(), 0
    while pos < len(raw) and len(out) < size:
        magic = raw[pos:pos + 4]
        packed, real = struct.unpack_from('<II', raw, pos + 4)
        body = raw[pos + 12:pos + 12 + packed]
        if magic != b'DFLT':
            raise ValueError('unknown block %r' % magic)
        out += body if packed == real else inflate(body, real)
        pos += 12 + packed
    return bytes(out)


if __name__ == '__main__':
    src, offset, zsize, usize, dest = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4]), sys.argv[5]
    with open(src, 'rb') as f:
        f.seek(offset)
        raw = f.read(zsize)
    data = unpack(raw, usize)
    with open(dest, 'wb') as f:
        f.write(data)
    print('ok', len(data))
