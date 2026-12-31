/* serializer.c — row records and order-preserving index keys. */

#include "internal.h"

/* ---- values ------------------------------------------------------------ */

pdb_value pdb_nil(void) {
  pdb_value v; memset(&v, 0, sizeof(v)); v.type = PDB_T_NIL; return v;
}
pdb_value pdb_bool(int b) {
  pdb_value v = pdb_nil(); v.type = PDB_T_BOOL; v.v.b = b ? 1 : 0; return v;
}
pdb_value pdb_int(int64_t i) {
  pdb_value v = pdb_nil(); v.type = PDB_T_INT; v.v.i = i; return v;
}
pdb_value pdb_num(double d) {
  pdb_value v = pdb_nil(); v.type = PDB_T_NUM; v.v.n = d; return v;
}
pdb_value pdb_text_len(const char *s, int len) {
  pdb_value v = pdb_nil();
  v.type = PDB_T_TEXT;
  v.v.t.data = (char *)malloc((size_t)len + 1);
  if (v.v.t.data) {
    memcpy(v.v.t.data, s, (size_t)len);
    v.v.t.data[len] = 0;
    v.v.t.len = len;
    v.owned = 1;
  } else {
    v.v.t.len = 0;
  }
  return v;
}
pdb_value pdb_text(const char *s) {
  return pdb_text_len(s, s ? (int)strlen(s) : 0);
}
pdb_value pdb_text_borrowed(const char *s, int len) {
  pdb_value v; memset(&v, 0, sizeof(v));
  v.type = PDB_T_TEXT;
  v.v.t.data = (char *)s;   /* not owned */
  v.v.t.len = len;
  return v;
}

void pdb_value_free(pdb_value *v) {
  if (v && v->type == PDB_T_TEXT && v->owned && v->v.t.data)
    free(v->v.t.data);
  if (v) memset(v, 0, sizeof(*v));
}

pdb_value pdb_value_clone(const pdb_value *v) {
  if (v->type == PDB_T_TEXT && v->v.t.data)
    return pdb_text_len(v->v.t.data, v->v.t.len);
  return *v;
}

int pdb_value_equal(const pdb_value *a, const pdb_value *b) {
  if (a->type != b->type) {
    /* Int/Num compare numerically */
    if ((a->type == PDB_T_INT || a->type == PDB_T_NUM) &&
        (b->type == PDB_T_INT || b->type == PDB_T_NUM)) {
      double x = a->type == PDB_T_INT ? (double)a->v.i : a->v.n;
      double y = b->type == PDB_T_INT ? (double)b->v.i : b->v.n;
      return x == y;
    }
    return 0;
  }
  switch (a->type) {
    case PDB_T_NIL: return 1;
    case PDB_T_BOOL: return !!a->v.b == !!b->v.b;
    case PDB_T_INT: return a->v.i == b->v.i;
    case PDB_T_NUM: return a->v.n == b->v.n;
    case PDB_T_TEXT:
      return a->v.t.len == b->v.t.len &&
             memcmp(a->v.t.data, b->v.t.data, (size_t)a->v.t.len) == 0;
  }
  return 0;
}

void pdb_values_free(pdb_value *vals, int n) {
  if (!vals) return;
  for (int i = 0; i < n; i++) pdb_value_free(&vals[i]);
  free(vals);
}

/* ---- rows ---------------------------------------------------------------
 * [u16 ncols][tags: ncols bytes][values in order]
 */

static int put_value(pdb_buf *b, const pdb_value *v) {
  switch (v->type) {
    case PDB_T_NIL: return 0;
    case PDB_T_BOOL: return pdb_buf_putc(b, (uint8_t)(v->v.b ? 1 : 0));
    case PDB_T_INT: return pdb_buf_put64(b, (uint64_t)v->v.i);
    case PDB_T_NUM: {
      uint64_t bits;
      memcpy(&bits, &v->v.n, 8);
      return pdb_buf_put64(b, bits);
    }
    case PDB_T_TEXT: {
      if (v->v.t.len < 0 || v->v.t.data == NULL) return -1;
      if (pdb_buf_put32(b, (uint32_t)v->v.t.len) != 0) return -1;
      if (v->v.t.len &&
          pdb_buf_append(b, v->v.t.data, (size_t)v->v.t.len) != 0) return -1;
      return 0;
    }
  }
  return -1;
}

int pdb_row_encode(const pdb_value *vals, const uint8_t *types, int ncols,
                   pdb_buf *out) {
  if (ncols < 0 || ncols > 4095) return -1;
  if (pdb_buf_put16(out, (uint16_t)ncols) != 0) return -1;
  for (int i = 0; i < ncols; i++) {
    uint8_t t = types ? types[i] : vals[i].type;
    if (pdb_buf_putc(out, t) != 0) return -1;
  }
  for (int i = 0; i < ncols; i++) {
    pdb_value tmp = vals[i];
    tmp.type = types ? types[i] : vals[i].type;
    if (tmp.type == PDB_T_NIL) continue;
    if (put_value(out, &tmp) != 0) return -1;
  }
  return 0;
}

int pdb_row_decode(const uint8_t *data, int len, int ncols_expect,
                   pdb_value **out_vals, pdb_error *err) {
  if (len < 2) return pdb_fail(NULL, err, PDB_ERR_CORRUPT, "row too short");
  int ncols = pdb_rd16(data);
  if (ncols != ncols_expect)
    return pdb_fail(NULL, err, PDB_ERR_CORRUPT,
                    "row has %d columns, table expects %d",
                    ncols, ncols_expect);
  if (ncols > 4095) return pdb_fail(NULL, err, PDB_ERR_CORRUPT, "bad column count");
  if (len < 2 + ncols)
    return pdb_fail(NULL, err, PDB_ERR_CORRUPT, "row header truncated");
  const uint8_t *tags = data + 2;
  const uint8_t *p = data + 2 + ncols;
  const uint8_t *end = data + len;
  pdb_value *vals = (pdb_value *)calloc((size_t)(ncols ? ncols : 1),
                                        sizeof(pdb_value));
  if (!vals) return pdb_fail(NULL, err, PDB_ERR_IO, "out of memory");
  for (int i = 0; i < ncols; i++) {
    uint8_t t = tags[i];
    vals[i].type = t;
    switch (t) {
      case PDB_T_NIL: break;
      case PDB_T_BOOL:
        if (p + 1 > end) goto corrupt;
        vals[i].v.b = *p++ ? 1 : 0;
        break;
      case PDB_T_INT:
        if (p + 8 > end) goto corrupt;
        vals[i].v.i = (int64_t)pdb_rd64(p); p += 8;
        break;
      case PDB_T_NUM: {
        if (p + 8 > end) goto corrupt;
        uint64_t bits = pdb_rd64(p); p += 8;
        memcpy(&vals[i].v.n, &bits, 8);
        break;
      }
      case PDB_T_TEXT: {
        if (p + 4 > end) goto corrupt;
        uint32_t tl = pdb_rd32(p); p += 4;
        if (p + tl > end) goto corrupt;
        vals[i].v.t.data = pdb_strndup((const char *)p, tl);
        if (!vals[i].v.t.data) goto oom;
        vals[i].v.t.len = (int)tl;
        vals[i].owned = 1;
        p += tl;
        break;
      }
      default: goto corrupt;
    }
  }
  *out_vals = vals;
  return 0;
oom:
  pdb_values_free(vals, ncols);
  return pdb_fail(NULL, err, PDB_ERR_IO, "out of memory");
corrupt:
  pdb_values_free(vals, ncols);
  return pdb_fail(NULL, err, PDB_ERR_CORRUPT, "malformed row record");
}

/* ---- order-preserving index keys ---------------------------------------- */

int pdb_key_encode(const pdb_value *vals, const uint8_t *types, int ncols,
                   pdb_buf *out, int *any_null) {
  int nul = 0;
  for (int i = 0; i < ncols; i++) {
    uint8_t t = types ? types[i] : vals[i].type;
    if (t == PDB_T_NIL || vals[i].type == PDB_T_NIL) { nul = 1; continue; }
    switch (t) {
      case PDB_T_BOOL:
        if (pdb_buf_putc(out, 1) != 0) return -1;
        if (pdb_buf_putc(out, (uint8_t)(vals[i].v.b ? 1 : 0)) != 0) return -1;
        break;
      case PDB_T_INT: {
        if (pdb_buf_putc(out, 2) != 0) return -1;
        uint64_t u = (uint64_t)vals[i].v.i ^ 0x8000000000000000ULL;
        if (pdb_buf_put64(out, u) != 0) return -1;
        break;
      }
      case PDB_T_NUM: {
        if (pdb_buf_putc(out, 3) != 0) return -1;
        uint64_t bits;
        double d = vals[i].v.n;
        memcpy(&bits, &d, 8);
        uint64_t ord = (bits & 0x8000000000000000ULL) ? ~bits
                                                       : bits ^ 0x8000000000000000ULL;
        if (pdb_buf_put64(out, ord) != 0) return -1;
        break;
      }
      case PDB_T_TEXT: {
        if (pdb_buf_putc(out, 4) != 0) return -1;
        if (pdb_buf_put32(out, (uint32_t)vals[i].v.t.len) != 0) return -1;
        if (vals[i].v.t.len &&
            pdb_buf_append(out, vals[i].v.t.data,
                           (size_t)vals[i].v.t.len) != 0) return -1;
        break;
      }
      default: return -1;
    }
  }
  if (any_null) *any_null = nul;
  return 0;
}

static int cmp_ordered_bytes(const uint8_t *a, int alen,
                             const uint8_t *b, int blen) {
  int m = alen < blen ? alen : blen;
  int c = m > 0 ? memcmp(a, b, (size_t)m) : 0;
  if (c) return c;
  return alen == blen ? 0 : (alen < blen ? -1 : 1);
}

int pdb_key_cmp(const uint8_t *ka, int kalen, const uint8_t *kb, int kblen,
                const uint8_t *types, int ncols) {
  int pa = 0, pb = 0;
  for (int i = 0; i < ncols; i++) {
    if (pa >= kalen || pb >= kblen)
      return pa == kalen && pb == kblen ? 0 : (pa >= kalen ? -1 : 1);
    uint8_t ta = ka[pa], tb = kb[pb];
    if (ta != tb) return ta < tb ? -1 : 1; /* schema-consistent: rare */
    pa++; pb++;
    int c = 0;
    switch (ta) {
      case 1: /* bool */
        if (pa >= kalen || pb >= kblen) return 0;
        c = (ka[pa] & 1) - (kb[pb] & 1);
        pa++; pb++;
        break;
      case 2: /* int (order-preserving) */
        if (pa + 8 > kalen || pb + 8 > kblen) return 0;
        c = memcmp(ka + pa, kb + pb, 8);
        pa += 8; pb += 8;
        break;
      case 3: /* num (order-preserving) */
        if (pa + 8 > kalen || pb + 8 > kblen) return 0;
        c = memcmp(ka + pa, kb + pb, 8);
        pa += 8; pb += 8;
        break;
      case 4: { /* text */
        if (pa + 4 > kalen || pb + 4 > kblen) return 0;
        uint32_t la = pdb_rd32(ka + pa), lb = pdb_rd32(kb + pb);
        pa += 4; pb += 4;
        if (la > (uint32_t)(kalen - pa) || lb > (uint32_t)(kblen - pb)) return 0;
        c = cmp_ordered_bytes(ka + pa, (int)la, kb + pb, (int)lb);
        pa += (int)la; pb += (int)lb;
        break;
      }
      default:
        return 0;
    }
    if (c) return c < 0 ? -1 : 1;
  }
  return 0;
}

int pdb_rowid_key(uint64_t rowid, uint8_t out[8]) {
  pdb_wr64(out, rowid);
  return 0;
}

uint64_t pdb_rowid_decode(const uint8_t in[8]) { return pdb_rd64(in); }

/* ---- single typed value TLV (catalog defaults) -------------------------- */

int pdb_val_encode_tlv(const pdb_value *v, pdb_buf *out) {
  if (pdb_buf_putc(out, v->type) != 0) return -1;
  if (v->type == PDB_T_NIL) return 0;
  pdb_value tmp = *v;
  tmp.type = v->type;
  return put_value(out, &tmp);
}

int pdb_val_decode_tlv(const uint8_t **pp, const uint8_t *end,
                       pdb_value *out, pdb_error *err) {
  const uint8_t *p = *pp;
  if (p >= end) return pdb_fail(NULL, err, PDB_ERR_CORRUPT, "truncated value");
  uint8_t t = *p++;
  out->type = t;
  out->owned = 0;
  out->v.i = 0;
  switch (t) {
    case PDB_T_NIL: break;
    case PDB_T_BOOL:
      if (p >= end) goto bad;
      out->v.b = *p++ ? 1 : 0;
      break;
    case PDB_T_INT:
      if (p + 8 > end) goto bad;
      out->v.i = (int64_t)pdb_rd64(p); p += 8;
      break;
    case PDB_T_NUM: {
      if (p + 8 > end) goto bad;
      uint64_t bits = pdb_rd64(p); p += 8;
      memcpy(&out->v.n, &bits, 8);
      break;
    }
    case PDB_T_TEXT: {
      if (p + 4 > end) goto bad;
      uint32_t l = pdb_rd32(p); p += 4;
      if (p + l > end) goto bad;
      out->v.t.data = pdb_strndup((const char *)p, l);
      if (!out->v.t.data)
        return pdb_fail(NULL, err, PDB_ERR_IO, "out of memory");
      out->v.t.len = (int)l;
      out->owned = 1;
      p += l;
      break;
    }
    default: goto bad;
  }
  *pp = p;
  return 0;
bad:
  return pdb_fail(NULL, err, PDB_ERR_CORRUPT, "malformed value");
}
