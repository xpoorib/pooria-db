/* util.c — checksums, hashing, endian helpers, dynamic buffers. */

#include "internal.h"

#include <stdarg.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>

/* ---- CRC32 (IEEE 802.3, reflected) ------------------------------------ */

static uint32_t crc_table[256];
static int crc_ready = 0;

static void crc_init(void) {
  for (uint32_t i = 0; i < 256; i++) {
    uint32_t c = i;
    for (int k = 0; k < 8; k++)
      c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
    crc_table[i] = c;
  }
  crc_ready = 1;
}

uint32_t pdb_crc32(uint32_t crc, const void *data, size_t len) {
  if (!crc_ready) crc_init();
  const uint8_t *p = (const uint8_t *)data;
  crc ^= 0xFFFFFFFFu;
  for (size_t i = 0; i < len; i++)
    crc = crc_table[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
  return crc ^ 0xFFFFFFFFu;
}

/* ---- SHA-256 ----------------------------------------------------------- */

static const uint32_t K256[64] = {
  0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,
  0x923f82a4,0xab1c5ed5,0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,
  0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,0xe49b69c1,0xefbe4786,
  0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
  0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,
  0x06ca6351,0x14292967,0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,
  0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,0xa2bfe8a1,0xa81a664b,
  0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
  0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,
  0x5b9cca4f,0x682e6ff3,0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,
  0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
};

#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha256_block(uint32_t h[8], const uint8_t blk[64]) {
  uint32_t w[64];
  for (int i = 0; i < 16; i++)
    w[i] = ((uint32_t)blk[i*4] << 24) | ((uint32_t)blk[i*4+1] << 16) |
           ((uint32_t)blk[i*4+2] << 8) | (uint32_t)blk[i*4+3];
  for (int i = 16; i < 64; i++) {
    uint32_t s0 = ROR(w[i-15], 7) ^ ROR(w[i-15], 18) ^ (w[i-15] >> 3);
    uint32_t s1 = ROR(w[i-2], 17) ^ ROR(w[i-2], 19) ^ (w[i-2] >> 10);
    w[i] = w[i-16] + s0 + w[i-7] + s1;
  }
  uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
  uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
  for (int i = 0; i < 64; i++) {
    uint32_t S1 = ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25);
    uint32_t ch = (e & f) ^ (~e & g);
    uint32_t t1 = hh + S1 + ch + K256[i] + w[i];
    uint32_t S0 = ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22);
    uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
    uint32_t t2 = S0 + maj;
    hh = g; g = f; f = e; e = d + t1;
    d = c; c = b; b = a; a = t1 + t2;
  }
  h[0] += a; h[1] += b; h[2] += c; h[3] += d;
  h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}

void pdb_sha256(const void *data, size_t len, unsigned char out[32]) {
  uint32_t h[8] = {
    0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
    0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19
  };
  const uint8_t *p = (const uint8_t *)data;
  uint64_t bits = (uint64_t)len * 8;
  uint8_t blk[64];

  while (len >= 64) {
    sha256_block(h, p);
    p += 64; len -= 64;
  }
  memset(blk, 0, 64);
  memcpy(blk, p, len);
  blk[len] = 0x80;
  if (len >= 56) {
    sha256_block(h, blk);
    memset(blk, 0, 64);
  }
  blk[56] = (uint8_t)(bits >> 56); blk[57] = (uint8_t)(bits >> 48);
  blk[58] = (uint8_t)(bits >> 40); blk[59] = (uint8_t)(bits >> 32);
  blk[60] = (uint8_t)(bits >> 24); blk[61] = (uint8_t)(bits >> 16);
  blk[62] = (uint8_t)(bits >> 8);  blk[63] = (uint8_t)bits;
  sha256_block(h, blk);

  for (int i = 0; i < 8; i++) {
    out[i*4]   = (unsigned char)(h[i] >> 24);
    out[i*4+1] = (unsigned char)(h[i] >> 16);
    out[i*4+2] = (unsigned char)(h[i] >> 8);
    out[i*4+3] = (unsigned char)(h[i]);
  }
}

int pdb_random_bytes(unsigned char *out, size_t n) {
  int fd = open("/dev/urandom", O_RDONLY);
  if (fd < 0) {
    /* fallback: time-based mix (not for cryptography, just salts) */
    unsigned long long t = (unsigned long long)time(NULL) ^
                           (unsigned long long)(uintptr_t)out;
    for (size_t i = 0; i < n; i++) {
      t = t * 6364136223846793005ULL + 1442695040888963407ULL;
      out[i] = (unsigned char)(t >> 33);
    }
    return 0;
  }
  size_t got = 0;
  while (got < n) {
    ssize_t r = read(fd, out + got, n - got);
    if (r <= 0) { close(fd); return -1; }
    got += (size_t)r;
  }
  close(fd);
  return 0;
}

/* ---- endian helpers ---------------------------------------------------- */

uint16_t pdb_rd16(const uint8_t *p) {
  return (uint16_t)((p[0] << 8) | p[1]);
}
uint32_t pdb_rd32(const uint8_t *p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
         ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
uint64_t pdb_rd64(const uint8_t *p) {
  return ((uint64_t)pdb_rd32(p) << 32) | pdb_rd32(p + 4);
}
void pdb_wr16(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v;
}
void pdb_wr32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
  p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
}
void pdb_wr64(uint8_t *p, uint64_t v) {
  pdb_wr32(p, (uint32_t)(v >> 32)); pdb_wr32(p + 4, (uint32_t)v);
}

/* ---- buffers ------------------------------------------------------------ */

void pdb_buf_init(pdb_buf *b) { b->data = NULL; b->len = 0; b->cap = 0; }
void pdb_buf_free(pdb_buf *b) { free(b->data); pdb_buf_init(b); }
void pdb_buf_reset(pdb_buf *b) { b->len = 0; }

int pdb_buf_reserve(pdb_buf *b, size_t extra) {
  if (b->len + extra <= b->cap) return 0;
  size_t ncap = b->cap ? b->cap * 2 : 64;
  while (ncap < b->len + extra) ncap *= 2;
  uint8_t *nd = (uint8_t *)realloc(b->data, ncap);
  if (!nd) return -1;
  b->data = nd; b->cap = ncap;
  return 0;
}

int pdb_buf_append(pdb_buf *b, const void *p, size_t n) {
  if (pdb_buf_reserve(b, n) != 0) return -1;
  memcpy(b->data + b->len, p, n);
  b->len += n;
  return 0;
}

int pdb_buf_putc(pdb_buf *b, uint8_t c) { return pdb_buf_append(b, &c, 1); }

int pdb_buf_put16(pdb_buf *b, uint16_t v) {
  uint8_t t[2]; pdb_wr16(t, v); return pdb_buf_append(b, t, 2);
}
int pdb_buf_put32(pdb_buf *b, uint32_t v) {
  uint8_t t[4]; pdb_wr32(t, v); return pdb_buf_append(b, t, 4);
}
int pdb_buf_put64(pdb_buf *b, uint64_t v) {
  uint8_t t[8]; pdb_wr64(t, v); return pdb_buf_append(b, t, 8);
}

/* ---- vectors / strings -------------------------------------------------- */

int pdb_vec_init(pdb_vec *v) {
  v->items = NULL; v->len = 0; v->cap = 0; return 0;
}
void pdb_vec_free(pdb_vec *v) { free(v->items); pdb_vec_init(v); }
int pdb_vec_push(pdb_vec *v, void *p) {
  if (v->len == v->cap) {
    int ncap = v->cap ? v->cap * 2 : 8;
    void **ni = (void **)realloc(v->items, (size_t)ncap * sizeof(void *));
    if (!ni) return -1;
    v->items = ni; v->cap = ncap;
  }
  v->items[v->len++] = p;
  return 0;
}

char *pdb_strdup(const char *s) {
  if (!s) return NULL;
  size_t n = strlen(s) + 1;
  char *d = (char *)malloc(n);
  if (d) memcpy(d, s, n);
  return d;
}

char *pdb_strndup(const char *s, size_t n) {
  char *d = (char *)malloc(n + 1);
  if (!d) return NULL;
  memcpy(d, s, n);
  d[n] = 0;
  return d;
}
