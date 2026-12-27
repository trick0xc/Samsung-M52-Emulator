// Code to time the 32-bit translator with, compiled by the NDK (see build.sh). Every kernel is a function of one argument, the
// number of rounds, that returns a checksum; the table at the start of the image lists them.
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;

#define BYTES 8192
static u8 source[BYTES];
static u8 target[BYTES];
static u32 words[1024];

void* memset(void* to, int value, u32 count) { u8* p = to; while (count--) *p++ = (u8)value; return to; }
void* memcpy(void* to, const void* from, u32 count) { u8* p = to; const u8* q = from; while (count--) *p++ = *q++; return to; }

static u32 seed = 12345;
static u32 next(void) { seed = seed * 1664525u + 1013904223u; return seed; }

static void fill(void)
{
    for (u32 i = 0; i < BYTES; ++i) source[i] = (u8)(next() >> 24) & 0x1F;
    for (u32 i = 0; i < 1024; ++i) words[i] = next();
}

// A hash table and strings: loads of bytes, multiplications, short loops.
static u32 hashing(u32 rounds)
{
    u32 sum = 0;
    fill();
    while (rounds--)
        for (u32 at = 0; at < BYTES; at += 32)
        {
            u32 hash = 0x811C9DC5u;
            for (u32 i = 0; i < 32; ++i) hash = (hash ^ source[at + i]) * 16777619u;
            words[hash & 1023u] += hash;
            sum ^= words[(hash >> 10) & 1023u];
        }
    return sum;
}

static void sift(u32* v, u32 root, u32 count)
{
    for (;;)
    {
        u32 child = root * 2 + 1;
        if (child >= count) return;
        if (child + 1 < count && v[child] < v[child + 1]) ++child;
        if (v[root] >= v[child]) return;
        const u32 t = v[root]; v[root] = v[child]; v[child] = t;
        root = child;
    }
}

// Heap sort: comparisons nobody can predict.
static u32 sorting(u32 rounds)
{
    u32 sum = 0;
    while (rounds--)
    {
        fill();
        for (u32 i = 512; i-- > 0;) sift(words, i, 1024);
        for (u32 n = 1024; n-- > 1;) { const u32 t = words[0]; words[0] = words[n]; words[n] = t; sift(words, 0, n); }
        sum += words[10] ^ words[1000];
    }
    return sum;
}

__attribute__((noinline)) static u32 fibonacci(u32 n) { return n < 2 ? n : fibonacci(n - 1) + fibonacci(n - 2); }

// Calls and returns: push, pop {pc}, bl.
static u32 calling(u32 rounds)
{
    u32 sum = 0;
    while (rounds--) sum += fibonacci(22);
    return sum;
}

typedef struct Node { struct Node* next; struct Node* down; u32 key; u16 kind; u8 flags; } Node;
static Node nodes[512];

static u32 one(Node* n) { return n->key + n->flags; }
static u32 two(Node* n) { return n->key ^ n->kind; }
static u32 three(Node* n) { n->flags++; return n->kind; }
static u32 (*volatile const table[4])(Node*) = {one, two, three, one};

// Objects: pointers to follow, fields of every size, calls through a table, a switch.
static u32 objects(u32 rounds)
{
    u32 sum = 0;
    for (u32 i = 0; i < 512; ++i) { nodes[i].next = &nodes[(i * 167 + 13) & 511]; nodes[i].down = &nodes[(i * 59 + 7) & 511]; nodes[i].key = next(); nodes[i].kind = (u16)(next() >> 20); nodes[i].flags = 0; }
    while (rounds--)
    {
        Node* n = &nodes[rounds & 511];
        for (u32 i = 0; i < 256; ++i)
        {
            sum += table[n->kind & 3](n);
            switch (n->key & 7) { case 0: sum += 3; break; case 1: sum ^= n->key; break; case 2: n->key++; break; case 3: sum = (sum << 3) | (sum >> 29); break; case 4: sum -= n->flags; break; case 5: sum *= 5; break; case 6: n = n->down; break; default: break; }
            n = n->next;
        }
    }
    return sum;
}

static u32 rotate(u32 v, u32 n) { return (v << n) | (v >> (32 - n)); }

// SHA-1 blocks: arithmetic without branches.
static u32 digest(u32 rounds)
{
    u32 h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    fill();
    while (rounds--)
    {
        u32 w[80];
        const u8* p = source + (rounds & 63) * 64;
        for (u32 i = 0; i < 16; ++i) w[i] = __builtin_bswap32(*(const u32*)(p + i * 4));
        for (u32 i = 16; i < 80; ++i) w[i] = rotate(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        u32 a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (u32 i = 0; i < 80; ++i)
        {
            const u32 f = i < 20 ? ((b & c) | (~b & d)) + 0x5A827999 : i < 40 ? (b ^ c ^ d) + 0x6ED9EBA1 : i < 60 ? ((b & c) | (b & d) | (c & d)) + 0x8F1BBCDC : (b ^ c ^ d) + 0xCA62C1D6;
            const u32 t = rotate(a, 5) + f + e + w[i];
            e = d; d = c; c = rotate(b, 30); b = a; a = t;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }
    return h[0] ^ h[1] ^ h[2] ^ h[3] ^ h[4];
}

// Copying: load and store multiple when compiled for them.
static u32 copying(u32 rounds)
{
    u32 sum = 0;
    fill();
    while (rounds--)
    {
        const u32* from = (const u32*)source; u32* to = (u32*)target;
        for (u32 i = 0; i < BYTES / 16; ++i) { const u32 a = from[0], b = from[1], c = from[2], d = from[3]; to[0] = a; to[1] = b; to[2] = c; to[3] = d; from += 4; to += 4; }
        sum += target[rounds & (BYTES - 1)];
    }
    return sum;
}

// A biquad filter in floating point, as audio code has: the VFP.
static u32 filtering(u32 rounds)
{
    float x1 = 0, x2 = 0, y1 = 0, y2 = 0, last = 0;
    fill();
    while (rounds--)
        for (u32 i = 0; i < 1024; ++i)
        {
            const float x = (float)source[i] * 0.03125f;
            const float y = 0.2f * x + 0.4f * x1 + 0.2f * x2 + 0.3f * y1 - 0.1f * y2;
            x2 = x1; x1 = x; y2 = y1; y1 = y; last = y;
        }
    return (u32)(last * 1000.0f);
}

// Fixed-point mixing with saturation, as codecs have.
static u32 mixing(u32 rounds)
{
    u32 sum = 0;
    fill();
    short* out = (short*)target; const short* in = (const short*)words;
    while (rounds--)
    {
        for (u32 i = 0; i < 2048; ++i)
        {
            int v = (in[i] * 23170 + in[2047 - i] * 11585) >> 14;
            v = v > 32767 ? 32767 : v < -32768 ? -32768 : v;
            out[i] = (short)v;
        }
        sum += (u32)out[rounds & 2047];
    }
    return sum;
}

typedef u32 (*Kernel)(u32);
__attribute__((section(".entry"), used)) const struct { Kernel run; u32 rounds; char name[24]; } kernels[] = {
    {hashing, 200, "hash"}, {sorting, 40, "ordenacao"}, {calling, 100, "chamadas"}, {objects, 1500, "objetos"}, {digest, 1000, "sha1"}, {copying, 700, "copia"},
    {mixing, 120, "mistura-int"}, {filtering, 60, "filtro-vfp"}, {0, 0, ""}};
