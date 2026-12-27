"""dw8_voice.dll: Ogg Vorbis and MS ADPCM in, 48 kHz ATRAC9 out."""
import ctypes as C, os, struct, numpy as np
L = C.CDLL(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'dw8_voice.dll')); L.voice_init()
LEAD = 256   # samples a decoder gives before the sound starts


def ogg(kovs):
    """A KOVS file (Ogg Vorbis, first 256 bytes masked) -> samples [n, channels], rate"""
    n = struct.unpack_from('<I', kovs, 4)[0]; b = bytearray(kovs[32:32 + n])
    if kovs[:4] != b'KOVS' or len(b) != n: raise ValueError('not a complete KOVS sound')
    for i in range(min(256, n)): b[i] ^= i
    ch, rate, p = C.c_int(), C.c_int(), C.POINTER(C.c_int16)(); m = L.ogg_decode(bytes(b), n, C.byref(ch), C.byref(rate), C.byref(p))
    if m <= 0: raise ValueError('Ogg decoder: %d' % m)
    a = np.ctypeslib.as_array(p, (m * ch.value,)).copy().reshape(m, ch.value); L.voice_free(p); return a, rate.value


def adpcm(data, block, samples):
    o = np.zeros((len(data) // block + 1) * block * 2, np.int16); m = L.adpcm_decode(data, len(data), block, o.ctypes.data_as(C.c_void_p))
    if m < samples: raise ValueError('ADPCM: %d of %d samples' % (m, samples))
    return o[:samples]


def to48(x, rate):
    x = np.ascontiguousarray(x, np.int16)
    if rate == 48000: return x.astype(np.float32)
    n = int(len(x) * 48000 / rate) + 2; o = np.zeros(n, np.float32); m = L.resample48(x.ctypes.data_as(C.c_void_p), len(x), C.c_double(rate), o.ctypes.data_as(C.c_void_p), n); return o[:m]


def encode(x, config, bands=14):
    x = np.ascontiguousarray(x, np.float32); r = len(x) + 16384; o = C.create_string_buffer(r); n = L.at9_encode(x.ctypes.data_as(C.c_void_p), len(x), C.c_uint32(config), bands, o, r)
    if n <= 0: raise ValueError('ATRAC9 encoder: %d' % n)
    return o.raw[:n]


def decode(b, config):
    o = np.zeros(len(b) * 12 + 4096, np.int16); n = L.at9_decode(b, len(b), C.c_uint32(config), o.ctypes.data_as(C.c_void_p), len(o))
    if n < 0: raise ValueError('ATRAC9 decoder: %d' % n)
    return o[:n]


# config -> bytes per superframe, samples per superframe
SHAPE = {0xfe7004e0: (40, 256), 0xfe7006e0: (56, 256), 0xfe7005f0: (192, 1024), 0xfe7007f0: (256, 1024)}


def riff(x, config=0xfe7007f0):
    """a streamed line, as in the PS4 archives"""
    b = encode(x, config); size, frame = SHAPE[config]
    fmt = struct.pack('<HHIIHHHHI', 0xfffe, 1, 48000, size * 48000 // frame, size, 0, 34, frame, 4) + bytes.fromhex('d242e147ba368d4d88fc61654f8c836c') + struct.pack('<I', 1) + struct.pack('>I', config) + b'\0' * 4
    return b'RIFF' + struct.pack('<I', 4 + 8 + len(fmt) + 20 + 8 + len(b)) + b'WAVEfmt ' + struct.pack('<I', len(fmt)) + fmt + b'fact' + struct.pack('<4I', 12, len(x), LEAD, LEAD) + b'data' + struct.pack('<I', len(b)) + b


def wave(x, config):
    """a wave inside a bank"""
    b = encode(x, config); size, frame = SHAPE[config]
    return struct.pack('<I', 32) + struct.pack('>I', config) + struct.pack('<HHIHHIII', LEAD, len(x) % 256, 0, frame, size, 0, 0, 0) + b
