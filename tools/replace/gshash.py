"""The GS upload hash of gs_core.c (bytes_hash): uploads are known by it (upload_replace.c's table)."""
import struct
K = [0x9E3779B1, 0x85EBCA77, 0xC2B2AE3D, 0x27D4EB2F, 0x165667B1, 0xD3A2646D, 0xFD7046C5, 0xB55A4F09]
M32, M64 = 0xFFFFFFFF, 0xFFFFFFFFFFFFFFFF
def gshash(b):
    l = [(0x811C9DC5 + j * 0x01000193) & M32 for j in range(8)]
    n = len(b)
    nb = n // 32
    for i in range(nb):
        w = struct.unpack_from('<8I', b, i * 32)
        for j in range(8):
            l[j] = ((l[j] ^ w[j]) * K[j]) & M32
    h = 0x9E3779B97F4A7C15
    for j in range(8):
        h = ((h ^ l[j]) * 0xC2B2AE3D27D4EB4F) & M64
    for c in b[nb * 32:]:
        h = ((h ^ c) * 1099511628211) & M64
    h ^= n
    return h ^ (h >> 29)
