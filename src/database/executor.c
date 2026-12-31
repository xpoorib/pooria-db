/* executor.c — SQL statement execution against the real storage APIs:
 * SELECT (index range / nested-loop + index joins / GROUP BY + aggregates /
 * HAVING / ORDER BY / DISTINCT / LIMIT), INSERT, UPDATE, DELETE, DDL.
 */

#include "query.h"
#include "internal.h"

#include <ctype.h>
#include <math.h>

/* ---- small helpers ---------------------------------------------------------- */

static int col_of(const pdb_table *t, const char *name) {
  for (int i = 0; i < t->ncols; i++)
    if (strcasecmp(t->cols[i].name, name) == 0) return i;
  return -1;
}

static int oom(pdb_error *err) {
  pdb_err_set(err, PDB_ERR_IO, "out of memory");
  return -1;
}

/* ---- bindings --------------------------------------------------------------- */

typedef struct {
  PdbBinding *binds;
  int n;
} Bindings;

static void bindings_free(Bindings *b) {
  if (!b->binds) return;
  for (int i = 0; i < b->n; i++) free(b->binds[i].alias);
  free(b->binds);
  b->binds = NULL;
  b->n = 0;
}

static int bindings_add(Bindings *b, pdb_db *db, const char *table,
                        const char *alias, pdb_error *err) {
  pdb_table *t = pdb_schema_table(db, table);
  if (!t)
    return pdb_fail(db, err, PDB_ERR_NOTFOUND, "no such table: %s", table);
  PdbBinding *n = (PdbBinding *)realloc(b->binds,
                                        sizeof(PdbBinding) * (size_t)(b->n + 1));
  if (!n) return oom(err);
  b->binds = n;
  PdbBinding *w = &b->binds[b->n];
  memset(w, 0, sizeof(*w));
  w->t = t;
  w->alias = pdb_strdup(alias && alias[0] ? alias : table);
  if (!w->alias) return oom(err);
  for (int i = 0; i < b->n; i++) {
    if (strcasecmp(b->binds[i].alias, w->alias) == 0) {
      char dup[128];
      snprintf(dup, sizeof(dup), "%s", w->alias);
      free(w->alias);
      return pdb_fail(db, err, PDB_ERR_ARG, "duplicate alias: %s", dup);
    }
  }
  b->n++;
  return 0;
}

/* resolve N_COL nodes against bindings */
static int resolve_cols_in(PdbEvalCtx *ev, Node *e, pdb_error *err) {
  if (!e) return 0;
  if (e->kind == N_STAR)
    return pdb_fail(NULL, err, PDB_ERR_ARG, "'*' not allowed here");
  if (e->kind == N_COL) {
    const char *q = e->sval2;
    const char *name = e->sval;
    int found = -1, foundcol = -1;
    for (int i = 0; i < ev->nbinds; i++) {
      if (q && strcasecmp(ev->binds[i].alias, q) != 0) continue;
      int c = col_of(ev->binds[i].t, name);
      if (c >= 0) {
        if (found >= 0 && !q)
          return pdb_fail(NULL, err, PDB_ERR_ARG,
                          "ambiguous column '%s'", name);
        found = i;
        foundcol = c;
      }
    }
    if (found < 0) {
      if (q)
        return pdb_fail(NULL, err, PDB_ERR_NOTFOUND,
                        "no such column '%s.%s'", q, name);
      return pdb_fail(NULL, err, PDB_ERR_NOTFOUND, "no such column: %s", name);
    }
    e->tbl_idx = found;
    e->col_idx = foundcol;
    return 0;
  }
  for (int i = 0; i < e->nkids; i++)
    if (resolve_cols_in(ev, e->kids[i], err) != 0) return -1;
  return 0;
}

static int resolve_cols(PdbEvalCtx *ev, Node **list, int n, pdb_error *err) {
  for (int i = 0; i < n; i++)
    if (resolve_cols_in(ev, list[i], err) != 0) return -1;
  return 0;
}

static int reject_aggs(Node *e, pdb_error *err) {
  if (!e) return 0;
  if (pdb_is_agg_func(e))
    return pdb_fail(NULL, err, PDB_ERR_TYPE,
                    "aggregate '%s' not allowed here", e->sval);
  for (int i = 0; i < e->nkids; i++)
    if (reject_aggs(e->kids[i], err) != 0) return -1;
  return 0;
}

static int reject_cols(Node *e, pdb_error *err) {
  if (!e) return 0;
  if (e->kind == N_COL || e->kind == N_STAR)
    return pdb_fail(NULL, err, PDB_ERR_ARG,
                    "column reference not allowed here");
  for (int i = 0; i < e->nkids; i++)
    if (reject_cols(e->kids[i], err) != 0) return -1;
  return 0;
}

static int max_param(const Node *e, int cur) {
  if (!e) return cur;
  if (e->kind == N_PARAM && e->ival > cur) cur = (int)e->ival;
  for (int i = 0; i < e->nkids; i++) cur = max_param(e->kids[i], cur);
  return cur;
}

int pdb_expr_refs_at_least(const Node *e, int min) {
  if (!e) return 0;
  if (e->kind == N_COL && e->tbl_idx >= min) return 1;
  for (int i = 0; i < e->nkids; i++)
    if (pdb_expr_refs_at_least(e->kids[i], min)) return 1;
  return 0;
}

/* ---- aggregates -------------------------------------------------------------- */

typedef struct {
  Node *orig;        /* original N_FUNC node (keeps args alive)   */
  int fn;            /* 1 count, 2 sum, 3 avg, 4 min, 5 max        */
  int count_star;
  Node *arg;
} AggDef;

typedef struct {
  int64_t n;
  int64_t isum;
  double dsum;
  int has_double;
  int has_val;
  pdb_value best;
} GroupAgg;

static int agg_fn(const char *name) {
  if (strcmp(name, "COUNT") == 0) return 1;
  if (strcmp(name, "SUM") == 0) return 2;
  if (strcmp(name, "AVG") == 0) return 3;
  if (strcmp(name, "MIN") == 0) return 4;
  if (strcmp(name, "MAX") == 0) return 5;
  return 0;
}

static int collect_aggs(Node **slot, AggDef **defs, int *ndefs, int *cap,
                        pdb_error *err) {
  Node *e = *slot;
  if (!e) return 0;
  if (pdb_is_agg_func(e)) {
    int fn = agg_fn(e->sval);
    if (*ndefs >= *cap) {
      int nc = *cap ? *cap * 2 : 8;
      AggDef *nd = (AggDef *)realloc(*defs, sizeof(AggDef) * (size_t)nc);
      if (!nd) return oom(err);
      *defs = nd;
      *cap = nc;
    }
    AggDef *d = &(*defs)[*ndefs];
    d->orig = e;
    d->fn = fn;
    d->count_star = e->nkids == 0;
    d->arg = e->nkids > 0 ? e->kids[0] : NULL;
    Node *repl = pdb_node_new(N_AGGR);
    if (!repl) return oom(err);
    repl->ival = *ndefs;
    (*ndefs)++;
    *slot = repl;
    return 0;
  }
  for (int i = 0; i < e->nkids; i++)
    if (collect_aggs(&e->kids[i], defs, ndefs, cap, err) != 0) return -1;
  return 0;
}

static int collect_aggs_list(Node **list, int n, AggDef **defs, int *ndefs,
                             int *cap, pdb_error *err) {
  for (int i = 0; i < n; i++)
    if (collect_aggs(&list[i], defs, ndefs, cap, err) != 0) return -1;
  return 0;
}

/* ---- groups ------------------------------------------------------------------ */

typedef struct {
  unsigned char *key;
  int keylen;
  GroupAgg *aggs;
  pdb_value **rows;     /* one cloned row per binding */
  int nrows;
} Group;

static int group_key(PdbEvalCtx *ev, Node **exprs, int n, unsigned char **out,
                     int *outlen, pdb_error *err) {
  pdb_buf b;
  pdb_buf_init(&b);
  for (int i = 0; i < n; i++) {
    pdb_value v = pdb_nil();
    if (pdb_eval(ev, exprs[i], &v, err) != 0) { pdb_buf_free(&b); return -1; }
    uint8_t lenb[4];
    /* encode value first to learn length */
    pdb_buf tmp;
    pdb_buf_init(&tmp);
    int rc = pdb_val_encode_tlv(&v, &tmp);
    pdb_value_free(&v);
    if (rc != 0) { pdb_buf_free(&tmp); pdb_buf_free(&b); return oom(err); }
    lenb[0] = (uint8_t)(tmp.len >> 24);
    lenb[1] = (uint8_t)(tmp.len >> 16);
    lenb[2] = (uint8_t)(tmp.len >> 8);
    lenb[3] = (uint8_t)tmp.len;
    if (pdb_buf_append(&b, lenb, 4) != 0 ||
        pdb_buf_append(&b, tmp.data, tmp.len) != 0) {
      pdb_buf_free(&tmp);
      pdb_buf_free(&b);
      return oom(err);
    }
    pdb_buf_free(&tmp);
  }
  *out = b.data ? b.data : (unsigned char *)malloc(1);
  *outlen = (int)b.len;
  if (!*out) { return oom(err); }
  return 0;
}

static int group_find(Group *groups, int ngroups, const unsigned char *key,
                      int keylen) {
  for (int i = 0; i < ngroups; i++)
    if (groups[i].keylen == keylen &&
        memcmp(groups[i].key, key, (size_t)keylen) == 0)
      return i;
  return -1;
}

static void free_cloned_row(pdb_value *r, int nc) {
  if (!r) return;
  for (int i = 0; i < nc; i++) pdb_value_free(&r[i]);
  free(r);
}

static int clone_row_into(PdbBinding *bd, pdb_value **out) {
  int nc = bd->t->ncols;
  pdb_value *r = (pdb_value *)malloc(sizeof(pdb_value) * (size_t)nc);
  if (!r) return -1;
  for (int i = 0; i < nc; i++) r[i] = pdb_value_clone(&bd->row[i]);
  *out = r;
  return 0;
}

static int agg_update(PdbEvalCtx *ev, GroupAgg *st, const AggDef *d,
                      pdb_error *err) {
  if (d->fn == 1) { /* COUNT */
    if (d->count_star) { st->n++; return 0; }
    pdb_value v = pdb_nil();
    if (pdb_eval(ev, d->arg, &v, err) != 0) return -1;
    if (v.type != PDB_T_NIL) st->n++;
    pdb_value_free(&v);
    return 0;
  }
  pdb_value v = pdb_nil();
  if (pdb_eval(ev, d->arg, &v, err) != 0) return -1;
  if (v.type == PDB_T_NIL) { pdb_value_free(&v); return 0; }
  if (d->fn == 2 || d->fn == 3) { /* SUM / AVG */
    if (v.type == PDB_T_INT && !st->has_double) {
      if (__builtin_add_overflow(st->isum, v.v.i, &st->isum)) {
        st->has_double = 1;
        st->dsum = (double)st->isum + (double)v.v.i;
      }
    } else if (v.type == PDB_T_INT && st->has_double) {
      st->dsum += (double)v.v.i;
    } else if (v.type == PDB_T_NUM) {
      if (!st->has_double) {
        st->dsum = (double)st->isum;
        st->has_double = 1;
      }
      st->dsum += v.v.n;
    } else {
      pdb_value_free(&v);
      return pdb_fail(NULL, err, PDB_ERR_TYPE, "SUM/AVG need numbers");
    }
    st->n++;
    st->has_val = 1;
    pdb_value_free(&v);
    return 0;
  }
  /* MIN / MAX */
  if (!st->has_val) {
    st->best = v;
    st->has_val = 1;
    return 0;
  }
  int ok = 0;
  int c = pdb_value_cmp(&st->best, &v, &ok);
  if (!ok) {
    pdb_value_free(&v);
    return pdb_fail(NULL, err, PDB_ERR_TYPE, "MIN/MAX: incomparable values");
  }
  int better = (d->fn == 4) ? (c > 0) : (c < 0);
  if (better) {
    pdb_value_free(&st->best);
    st->best = v;
  } else {
    pdb_value_free(&v);
  }
  return 0;
}

static void agg_result(const GroupAgg *st, const AggDef *d, pdb_value *out) {
  switch (d->fn) {
    case 1: *out = pdb_int(st->n); break;
    case 2:
      if (!st->has_val) *out = pdb_nil();
      else if (st->has_double) *out = pdb_num(st->dsum);
      else *out = pdb_int(st->isum);
      break;
    case 3:
      if (!st->has_val || st->n == 0) *out = pdb_nil();
      else if (st->has_double) *out = pdb_num(st->dsum / (double)st->n);
      else *out = pdb_num((double)st->isum / (double)st->n);
      break;
    case 4: case 5:
      if (!st->has_val) *out = pdb_nil();
      else *out = pdb_value_clone(&st->best);
      break;
    default: *out = pdb_nil();
  }
}

/* ---- output rows -------------------------------------------------------------- */

typedef struct {
  pdb_value *cols;
  int ncols;
  pdb_value *sortk;
  int nsortk;
} OutRow;

static void outrow_free(OutRow *o) {
  for (int i = 0; i < o->ncols; i++) pdb_value_free(&o->cols[i]);
  free(o->cols);
  for (int i = 0; i < o->nsortk; i++) pdb_value_free(&o->sortk[i]);
  free(o->sortk);
  o->cols = NULL;
  o->sortk = NULL;
  o->ncols = o->nsortk = 0;
}

static int outrow_push_val(pdb_value **arr, int *n, pdb_value *v) {
  pdb_value *na = (pdb_value *)realloc(*arr, sizeof(pdb_value) * (size_t)(*n + 1));
  if (!na) { pdb_value_free(v); return -1; }
  *arr = na;
  (*arr)[(*n)++] = *v;
  return 0;
}

typedef struct {
  OutRow *rows;
  int n, cap;
} RowVec;

static int rowvec_push(RowVec *rv, OutRow *o, pdb_error *err) {
  if (rv->n >= rv->cap) {
    int nc = rv->cap ? rv->cap * 2 : 16;
    OutRow *nr = (OutRow *)realloc(rv->rows, sizeof(OutRow) * (size_t)nc);
    if (!nr) { outrow_free(o); return oom(err); }
    rv->rows = nr;
    rv->cap = nc;
  }
  rv->rows[rv->n++] = *o;
  return 0;
}

static void merge_sort(int *idx, int n, OutRow *rows, int nkeys,
                       const int *desc) {
  if (n <= 1) return;
  int m = n / 2;
  merge_sort(idx, m, rows, nkeys, desc);
  merge_sort(idx + m, n - m, rows, nkeys, desc);
  int *tmp = (int *)malloc(sizeof(int) * (size_t)n);
  if (!tmp) return;
  int i = 0, j = m, k = 0;
  while (i < m && j < n) {
    OutRow *a = &rows[idx[i]];
    OutRow *b = &rows[idx[j]];
    int c = 0;
    for (int t = 0; t < nkeys && c == 0; t++) {
      int ok = 1;
      c = pdb_value_cmp(&a->sortk[t], &b->sortk[t], &ok);
      if (!ok) c = 0;
      if (desc && desc[t]) c = -c;
    }
    if (c <= 0) tmp[k++] = idx[i++];
    else tmp[k++] = idx[j++];
  }
  while (i < m) tmp[k++] = idx[i++];
  while (j < n) tmp[k++] = idx[j++];
  memcpy(idx, tmp, sizeof(int) * (size_t)n);
  free(tmp);
}

/* ---- boolean conditions -------------------------------------------------------- */

static int eval_bool(PdbEvalCtx *ev, Node *e, int *out, pdb_error *err) {
  pdb_value v = pdb_nil();
  if (pdb_eval(ev, e, &v, err) != 0) return -1;
  if (v.type == PDB_T_NIL) { *out = 0; return 0; }
  if (v.type != PDB_T_BOOL) {
    pdb_value_free(&v);
    return pdb_fail(NULL, err, PDB_ERR_TYPE, "condition is not Bool");
  }
  *out = v.v.b;
  pdb_value_free(&v);
  return 0;
}

/* ---- star expansion ------------------------------------------------------------ */

static int expand_stars(PdbEvalCtx *ev, Node ***listp, int *np, pdb_error *err) {
  Node **list = *listp;
  int n = *np;
  int any = 0;
  for (int i = 0; i < n; i++)
    if (list[i]->kind == N_STAR) any = 1;
  if (!any) return 0;
  int cap = n + 8;
  Node **out = (Node **)malloc(sizeof(Node *) * (size_t)cap);
  if (!out) return oom(err);
  int m = 0;
  for (int i = 0; i < n; i++) {
    if (list[i]->kind != N_STAR) {
      if (m >= cap) {
        cap *= 2;
        Node **no = (Node **)realloc(out, sizeof(Node *) * (size_t)cap);
        if (!no) { free(out); return oom(err); }
        out = no;
      }
      out[m++] = list[i];
      continue;
    }
    const char *q = list[i]->sval; /* N_STAR qualifier */
    for (int b = 0; b < ev->nbinds; b++) {
      if (q && strcasecmp(ev->binds[b].alias, q) != 0) continue;
      for (int c = 0; c < ev->binds[b].t->ncols; c++) {
        if (m >= cap) {
          cap *= 2;
          Node **no = (Node **)realloc(out, sizeof(Node *) * (size_t)cap);
          if (!no) { free(out); return oom(err); }
          out = no;
        }
        Node *cnode = pdb_node_new(N_COL);
        if (!cnode) { free(out); return oom(err); }
        cnode->sval = pdb_strdup(ev->binds[b].t->cols[c].name);
        cnode->tbl_idx = b;
        cnode->col_idx = c;
        out[m++] = cnode;
      }
    }
    pdb_node_free_tree(list[i]);
  }
  *listp = out;
  *np = m;
  return 1; /* caller frees old container */
}

/* ---- grouped column validation ---------------------------------------------- */

static int check_group_cols(Node **list, int n, Node **glist, int ng,
                            pdb_error *err) {
  if (ng == 0) {
    for (int i = 0; i < n; i++) {
      if (pdb_expr_has_col(list[i]))
        return pdb_fail(NULL, err, PDB_ERR_TYPE,
                        "column must appear in GROUP BY when aggregating");
    }
    return 0;
  }
  for (int i = 0; i < n; i++) {
    Node *stack[64];
    int sp = 0;
    stack[sp++] = list[i];
    while (sp > 0) {
      Node *e = stack[--sp];
      if (e->kind == N_COL) {
        int found = 0;
        for (int g = 0; g < ng && !found; g++) {
          Node *gs[64];
          int gp = 0;
          gs[gp++] = glist[g];
          while (gp > 0) {
            Node *x = gs[--gp];
            if (x->kind == N_COL &&
                x->tbl_idx == e->tbl_idx && x->col_idx == e->col_idx)
              found = 1;
            for (int k = 0; k < x->nkids && gp < 64; k++) gs[gp++] = x->kids[k];
          }
        }
        if (!found)
          return pdb_fail(NULL, err, PDB_ERR_TYPE,
                          "column '%s' must appear in GROUP BY",
                          e->sval ? e->sval : "?");
      }
      for (int k = 0; k < e->nkids && sp < 64; k++) stack[sp++] = e->kids[k];
    }
  }
  return 0;
}

/* ---- index range planning (binding 0) ---------------------------------------- */

typedef struct {
  pdb_index *ix;
  int col;
  int has_lo, has_hi;
  int lo_incl, hi_incl;
  pdb_value lo, hi;
} IdxRange;

static int term_bounds(Node *e, int bind_idx, IdxRange *r, PdbEvalCtx *plan,
                       pdb_error *err) {
  if (!e || e->kind != N_BINARY) return 0;
  int op = e->op;
  if (op != OP_EQ && op != OP_LT && op != OP_LE && op != OP_GT && op != OP_GE)
    return 0;
  Node *a = e->kids[0], *b = e->kids[1];
  Node *colside = NULL, *valside = NULL;
  if (a->kind == N_COL && a->tbl_idx == bind_idx && !pdb_expr_has_col(b)) {
    colside = a;
    valside = b;
  } else if (b->kind == N_COL && b->tbl_idx == bind_idx &&
             !pdb_expr_has_col(a)) {
    colside = b;
    valside = a;
    switch (op) {
      case OP_LT: op = OP_GT; break;
      case OP_LE: op = OP_GE; break;
      case OP_GT: op = OP_LT; break;
      case OP_GE: op = OP_LE; break;
    }
  } else {
    return 0;
  }
  int col = colside->col_idx;
  if (r->col >= 0 && r->col != col) return 0; /* one bound column only */
  r->col = col;
  pdb_value v = pdb_nil();
  if (pdb_eval(plan, valside, &v, err) != 0) return -1;
  if (v.type == PDB_T_NIL) { pdb_value_free(&v); return 0; }
  switch (op) {
    case OP_EQ:
      if (r->has_lo || r->has_hi) { pdb_value_free(&v); return 0; }
      r->lo = v;
      r->lo_incl = 1;
      r->hi = pdb_value_clone(&v);
      r->hi_incl = 1;
      r->has_lo = r->has_hi = 1;
      return 0;
    case OP_GT: case OP_GE:
      if (!r->has_lo) {
        r->lo = v;
        r->lo_incl = (op == OP_GE);
        r->has_lo = 1;
      } else {
        int ok = 0;
        int c = pdb_value_cmp(&v, &r->lo, &ok);
        if (ok && (c > 0 || (c == 0 && op == OP_GE && !r->lo_incl))) {
          pdb_value_free(&r->lo);
          r->lo = v;
          r->lo_incl = (op == OP_GE);
        } else {
          pdb_value_free(&v);
        }
      }
      return 0;
    case OP_LT: case OP_LE:
      if (!r->has_hi) {
        r->hi = v;
        r->hi_incl = (op == OP_LE);
        r->has_hi = 1;
      } else {
        int ok = 0;
        int c = pdb_value_cmp(&v, &r->hi, &ok);
        if (ok && (c < 0 || (c == 0 && op == OP_LE && !r->hi_incl))) {
          pdb_value_free(&r->hi);
          r->hi = v;
          r->hi_incl = (op == OP_LE);
        } else {
          pdb_value_free(&v);
        }
      }
      return 0;
  }
  return 0;
}

static int walk_sarg(Node *e, int bind_idx, IdxRange *r, PdbEvalCtx *plan,
                     pdb_error *err) {
  if (!e) return 0;
  if (e->kind == N_BINARY && e->op == OP_AND) {
    if (walk_sarg(e->kids[0], bind_idx, r, plan, err) != 0) return -1;
    return walk_sarg(e->kids[1], bind_idx, r, plan, err);
  }
  return term_bounds(e, bind_idx, r, plan, err);
}

static void idxrange_free(IdxRange *r) {
  pdb_value_free(&r->lo);
  pdb_value_free(&r->hi);
  r->has_lo = r->has_hi = 0;
}

static int table_indexes(pdb_db *db, pdb_table *t, pdb_index **ixs) {
  return pdb_schema_table_indexes(db, t->name, ixs, 64);
}

static int plan_range(pdb_db *db, pdb_table *t, Node *where, int bind_idx,
                      PdbEvalCtx *plan, IdxRange *out, pdb_error *err) {
  memset(out, 0, sizeof(*out));
  out->ix = NULL;
  out->col = -1;
  if (!where) return 0;
  pdb_index *ixs[64];
  int nix = table_indexes(db, t, ixs);
  if (nix <= 0) return 0;
  if (walk_sarg(where, bind_idx, out, plan, err) != 0) {
    idxrange_free(out);
    return -1;
  }
  if (!out->has_lo && !out->has_hi) {
    idxrange_free(out);
    return 0;
  }
  pdb_index *ix = NULL;
  for (int i = 0; i < nix; i++) {
    if (ixs[i]->ncols > 0 && ixs[i]->cols[0] == out->col) { ix = ixs[i]; break; }
  }
  if (!ix) {
    idxrange_free(out);
    return 0;
  }
  out->ix = ix;
  return 0;
}

/* ---- SELECT driver ------------------------------------------------------------ */

typedef struct {
  pdb_db *db;
  Node *stmt;
  PdbEvalCtx *ev;
  Bindings *b;
  int is_agg;
  IdxRange *range;        /* level-0 range plan (may be NULL) */
  RowVec *rv;
  Group **groups;
  int *ngroups;
  AggDef *aggs;
  int naggs;
} SelCtx;

static int drive(SelCtx *sc, int j, pdb_error *err);

typedef struct {
  SelCtx *sc;
  int j;
  int matched;
  pdb_error *err;
} ScanCtx;

static int scan_cb(uint64_t rowid, pdb_value *vals, void *ctx) {
  ScanCtx *s = (ScanCtx *)ctx;
  (void)rowid;
  s->sc->ev->binds[s->j].row = vals;
  Node *on = s->j > 0 ? s->sc->stmt->srcs[s->j].on : NULL;
  int pass = 1;
  if (on && eval_bool(s->sc->ev, on, &pass, s->err) != 0) return -1;
  if (pass) {
    s->matched = 1;
    if (drive(s->sc, s->j + 1, s->err) != 0) return -1;
  }
  return 0;
}

static int sink_row(SelCtx *sc, pdb_error *err) {
  PdbEvalCtx *ev = sc->ev;
  Node *st = sc->stmt;
  if (sc->is_agg) {
    unsigned char *key = NULL;
    int keylen = 0;
    if (group_key(ev, st->groups, st->ngroups, &key, &keylen, err) != 0)
      return -1;
    int gi = group_find(*sc->groups, *sc->ngroups, key, keylen);
    if (gi < 0) {
      Group *na = (Group *)realloc(*sc->groups,
                                   sizeof(Group) * (size_t)(*sc->ngroups + 1));
      if (!na) { free(key); return oom(err); }
      *sc->groups = na;
      gi = *sc->ngroups;
      Group *g = &(*sc->groups)[gi];
      memset(g, 0, sizeof(*g));
      g->key = key;
      g->keylen = keylen;
      if (sc->naggs) {
        g->aggs = (GroupAgg *)calloc((size_t)sc->naggs, sizeof(GroupAgg));
        if (!g->aggs) return oom(err);
      }
      g->rows = (pdb_value **)calloc((size_t)sc->b->n, sizeof(pdb_value *));
      if (!g->rows) return oom(err);
      g->nrows = sc->b->n;
      for (int i = 0; i < sc->b->n; i++) {
        if (clone_row_into(&sc->b->binds[i], &g->rows[i]) != 0)
          return oom(err);
      }
      (*sc->ngroups)++;
    } else {
      free(key);
    }
    Group *g = &(*sc->groups)[gi];
    for (int a = 0; a < sc->naggs; a++)
      if (agg_update(ev, &g->aggs[a], &sc->aggs[a], err) != 0) return -1;
    return 0;
  }
  /* collect mode */
  OutRow o;
  memset(&o, 0, sizeof(o));
  for (int i = 0; i < st->nexprs; i++) {
    pdb_value v = pdb_nil();
    if (pdb_eval(ev, st->exprs[i], &v, err) != 0) { outrow_free(&o); return -1; }
    if (outrow_push_val(&o.cols, &o.ncols, &v) != 0) return oom(err);
  }
  for (int i = 0; i < st->nrows; i++) {
    pdb_value v = pdb_nil();
    if (pdb_eval(ev, st->rows[i], &v, err) != 0) { outrow_free(&o); return -1; }
    if (outrow_push_val(&o.sortk, &o.nsortk, &v) != 0) return oom(err);
  }
  return rowvec_push(sc->rv, &o, err);
}

/* equality term in ON binding one side to `j` with outer-only other side */
static Node *join_eq_rhs(Node *cond, int j, int *col_out) {
  if (!cond) return NULL;
  if (cond->kind == N_BINARY && cond->op == OP_AND) {
    Node *r = join_eq_rhs(cond->kids[0], j, col_out);
    if (r) return r;
    return join_eq_rhs(cond->kids[1], j, col_out);
  }
  if (cond->kind != N_BINARY || cond->op != OP_EQ) return NULL;
  Node *a = cond->kids[0], *b = cond->kids[1];
  if (a->kind == N_COL && a->tbl_idx == j && !pdb_expr_refs_at_least(b, j)) {
    *col_out = a->col_idx;
    return b;
  }
  if (b->kind == N_COL && b->tbl_idx == j && !pdb_expr_refs_at_least(a, j)) {
    *col_out = b->col_idx;
    return a;
  }
  return NULL;
}

/* prefix scan of index ix for entries whose leading column equals `v` */
static int idx_eq_scan(pdb_db *db, pdb_table *t, pdb_index *ix,
                       const pdb_value *v, int64_t **out_ids, int *out_n,
                       pdb_error *err) {
  pdb_buf start;
  pdb_buf_init(&start);
  if (pdb_key_encode(v, NULL, 1, &start, NULL) != 0 ||
      pdb_buf_put64(&start, 0) != 0) {
    pdb_buf_free(&start);
    return oom(err);
  }
  int L = (int)start.len - 8;
  uint8_t types[16];
  pdb_index_keyctx(t, ix, types);
  pdb_idx_kctx kc = { types, ix->ncols };
  pdb_cursor cur;
  if (pdb_bt_cursor_open(db, ix->root, start.data, (int)start.len,
                         pdb_index_cmp, &kc, &cur) != 0) {
    pdb_buf_free(&start);
    if (err) *err = db->last;
    return -1;
  }
  int cap = 8, n = 0;
  int64_t *ids = (int64_t *)malloc(sizeof(int64_t) * (size_t)cap);
  if (!ids) {
    pdb_buf_free(&start);
    return oom(err);
  }
  const uint8_t *k, *pay;
  int klen, plen;
  uint32_t ovf;
  int rc;
  while ((rc = pdb_bt_cursor_next(&cur, &k, &klen, &pay, &plen, &ovf)) == 1) {
    if (klen < L || memcmp(k, start.data, (size_t)L) != 0) break;
    if (plen >= 9 && pay[0] == 0) {
      if (n >= cap) {
        cap *= 2;
        int64_t *ni = (int64_t *)realloc(ids, sizeof(int64_t) * (size_t)cap);
        if (!ni) { rc = -1; break; }
        ids = ni;
      }
      ids[n++] = (int64_t)pdb_rd64(pay + 1);
    }
  }
  int err_hit = (rc < 0);
  pdb_buf_free(&start);
  if (err_hit) {
    free(ids);
    if (err) *err = db->last;
    return -1;
  }
  *out_ids = ids;
  *out_n = n;
  return 0;
}

static int drive(SelCtx *sc, int j, pdb_error *err) {
  if (j >= sc->b->n) {
    if (sc->stmt->where) {
      int pass = 0;
      if (eval_bool(sc->ev, sc->stmt->where, &pass, err) != 0) return -1;
      if (!pass) return 0;
    }
    return sink_row(sc, err);
  }
  PdbBinding *bd = &sc->b->binds[j];
  SrcRef *src = &sc->stmt->srcs[j];
  Node *on = j > 0 ? src->on : NULL;
  int left = j > 0 && src->left;
  int matched = 0;

  /* level 0 with a range plan */
  if (j == 0 && sc->range && sc->range->ix) {
    IdxRange *rg = sc->range;
    pdb_index *ix = rg->ix;
    uint8_t types[16];
    pdb_index_keyctx(bd->t, ix, types);
    pdb_idx_kctx kc = { types, ix->ncols };
    pdb_buf start;
    pdb_buf_init(&start);
    unsigned char *hibytes = NULL;
    int Lhi = 0;
    if (rg->has_lo) {
      if (pdb_key_encode(&rg->lo, NULL, 1, &start, NULL) != 0 ||
          pdb_buf_put64(&start, 0) != 0) {
        pdb_buf_free(&start);
        return oom(err);
      }
    }
    if (rg->has_hi) {
      pdb_buf hb;
      pdb_buf_init(&hb);
      if (pdb_key_encode(&rg->hi, NULL, 1, &hb, NULL) != 0) {
        pdb_buf_free(&hb);
        pdb_buf_free(&start);
        return oom(err);
      }
      Lhi = (int)hb.len;
      hibytes = (unsigned char *)malloc((size_t)(Lhi ? Lhi : 1));
      if (hibytes) memcpy(hibytes, hb.data, (size_t)Lhi);
      pdb_buf_free(&hb);
      if (!hibytes) { pdb_buf_free(&start); return oom(err); }
    }
    pdb_cursor cur;
    int orc = pdb_bt_cursor_open(sc->db, ix->root,
                                 start.data ? start.data : NULL,
                                 (int)start.len, pdb_index_cmp, &kc, &cur);
    pdb_buf_free(&start);
    if (orc != 0) { free(hibytes); if (err) *err = sc->db->last; return -1; }
    const uint8_t *k, *pay;
    int klen, plen;
    uint32_t ovf;
    int rc;
    while ((rc = pdb_bt_cursor_next(&cur, &k, &klen, &pay, &plen, &ovf)) == 1) {
      if (hibytes) {
        if (klen >= Lhi && memcmp(k, hibytes, (size_t)Lhi) > 0) break;
      }
      if (plen < 9 || pay[0] != 0) continue; /* dead index cell */
      uint64_t rid = pdb_rd64(pay + 1);
      pdb_value *row = NULL;
      int frc = pdb_row_fetch(sc->db, bd->t, rid, &row, err);
      if (frc == 0) continue;
      if (frc < 0) { free(hibytes); return -1; }
      bd->row = row;
      matched = 1;
      int drc = drive(sc, j + 1, err);
      pdb_values_free(row, bd->t->ncols);
      if (drc != 0) { free(hibytes); return -1; }
    }
    free(hibytes);
    if (rc < 0) { if (err) *err = sc->db->last; return -1; }
    if (!matched && left) {
      pdb_value *nrow = (pdb_value *)malloc(sizeof(pdb_value) *
                                            (size_t)bd->t->ncols);
      if (!nrow) return oom(err);
      for (int i = 0; i < bd->t->ncols; i++) nrow[i] = pdb_nil();
      bd->row = nrow;
      int drc = drive(sc, j + 1, err);
      pdb_values_free(nrow, bd->t->ncols);
      return drc;
    }
    return 0;
  }

  /* index-assisted join */
  int jcol = -1;
  Node *rhs = on ? join_eq_rhs(on, j, &jcol) : NULL;
  pdb_index *jix = NULL;
  if (rhs) {
    pdb_index *ixs[64];
    int nix = table_indexes(sc->db, bd->t, ixs);
    for (int i = 0; i < nix && !jix; i++) {
      if (ixs[i]->ncols > 0 && ixs[i]->cols[0] == jcol) jix = ixs[i];
    }
  }
  if (jix) {
    pdb_value keyv = pdb_nil();
    if (pdb_eval(sc->ev, rhs, &keyv, err) != 0) return -1;
    if (keyv.type == PDB_T_NIL) {
      pdb_value_free(&keyv);
      matched = 0;
    } else {
      int64_t *ids = NULL;
      int nids = 0;
      if (idx_eq_scan(sc->db, bd->t, jix, &keyv, &ids, &nids, err) != 0) {
        pdb_value_free(&keyv);
        return -1;
      }
      pdb_value_free(&keyv);
      for (int i = 0; i < nids; i++) {
        pdb_value *row = NULL;
        int frc = pdb_row_fetch(sc->db, bd->t, (uint64_t)ids[i], &row, err);
        if (frc == 0) continue;
        if (frc < 0) { free(ids); return -1; }
        bd->row = row;
        int pass = 1;
        if (on && eval_bool(sc->ev, on, &pass, err) != 0) {
          pdb_values_free(row, bd->t->ncols);
          free(ids);
          return -1;
        }
        if (pass) {
          matched = 1;
          int drc = drive(sc, j + 1, err);
          pdb_values_free(row, bd->t->ncols);
          if (drc != 0) { free(ids); return -1; }
        } else {
          pdb_values_free(row, bd->t->ncols);
        }
      }
      free(ids);
    }
    if (!matched && left) {
      pdb_value *nrow = (pdb_value *)malloc(sizeof(pdb_value) *
                                            (size_t)bd->t->ncols);
      if (!nrow) return oom(err);
      for (int i = 0; i < bd->t->ncols; i++) nrow[i] = pdb_nil();
      bd->row = nrow;
      int drc = drive(sc, j + 1, err);
      pdb_values_free(nrow, bd->t->ncols);
      return drc;
    }
    return 0;
  }

  /* full scan of this level */
  ScanCtx s;
  s.sc = sc;
  s.j = j;
  s.matched = 0;
  s.err = err;
  int rc = pdb_table_scan(sc->db, bd->t, scan_cb, &s, err);
  if (rc < 0) return -1;
  matched = s.matched;
  if (!matched && left) {
    pdb_value *nrow = (pdb_value *)malloc(sizeof(pdb_value) *
                                          (size_t)bd->t->ncols);
    if (!nrow) return oom(err);
    for (int i = 0; i < bd->t->ncols; i++) nrow[i] = pdb_nil();
    bd->row = nrow;
    int drc = drive(sc, j + 1, err);
    pdb_values_free(nrow, bd->t->ncols);
    return drc;
  }
  return 0;
}

/* ---- SELECT ------------------------------------------------------------------- */

static char *col_name_of(const Node *e) {
  if (e->alias && e->alias[0]) return pdb_strdup(e->alias);
  if (e->kind == N_COL && e->sval) return pdb_strdup(e->sval);
  if (e->kind == N_FUNC && e->sval) {
    char *b = pdb_strdup(e->sval);
    if (b) for (char *p = b; *p; p++) *p = (char)tolower((unsigned char)*p);
    return b;
  }
  return pdb_strdup("");
}

static int exec_select(pdb_db *db, Node *s, const pdb_value *params,
                       int nparams, pdb_result *out, pdb_error *err) {
  Bindings b;
  memset(&b, 0, sizeof(b));
  PdbEvalCtx ev;
  memset(&ev, 0, sizeof(ev));
  ev.db = db;
  ev.params = params;
  ev.nparams = nparams;

  int rc = -1;
  AggDef *aggs = NULL;
  int naggs = 0, aggcap = 0;
  pdb_vec origs;
  memset(&origs, 0, sizeof(origs));
  RowVec rv;
  memset(&rv, 0, sizeof(rv));
  Group *groups = NULL;
  int ngroups_live = 0;
  int *order_idx = NULL;
  pdb_value *aggvals = NULL;
  IdxRange range;
  memset(&range, 0, sizeof(range));

  /* 1. bindings */
  for (int i = 0; i < s->nsrcs; i++) {
    if (bindings_add(&b, db, s->srcs[i].table, s->srcs[i].alias, err) != 0)
      goto done;
  }
  ev.binds = b.binds;
  ev.nbinds = b.n;

  /* 2. expand '*' */
  {
    Node **old = s->exprs;
    int x = expand_stars(&ev, &s->exprs, &s->nexprs, err);
    if (x < 0) goto done;
    if (x == 1) free(old);
  }

  /* 3. resolve columns */
  if (resolve_cols(&ev, s->exprs, s->nexprs, err) != 0) goto done;
  if (s->where && resolve_cols_in(&ev, s->where, err) != 0) goto done;
  if (resolve_cols(&ev, s->groups, s->ngroups, err) != 0) goto done;
  if (s->having && resolve_cols_in(&ev, s->having, err) != 0) goto done;
  if (resolve_cols(&ev, s->rows, s->nrows, err) != 0) goto done;
  if (s->limit && resolve_cols_in(&ev, s->limit, err) != 0) goto done;
  if (s->offset && resolve_cols_in(&ev, s->offset, err) != 0) goto done;
  for (int i = 1; i < s->nsrcs; i++)
    if (s->srcs[i].on && resolve_cols_in(&ev, s->srcs[i].on, err) != 0)
      goto done;

  /* 4. placement rules */
  if (s->where && reject_aggs(s->where, err) != 0) goto done;
  for (int i = 0; i < s->ngroups; i++)
    if (reject_aggs(s->groups[i], err) != 0) goto done;
  if (s->limit && (reject_aggs(s->limit, err) != 0 ||
                   reject_cols(s->limit, err) != 0)) goto done;
  if (s->offset && (reject_aggs(s->offset, err) != 0 ||
                    reject_cols(s->offset, err) != 0)) goto done;

  /* 5. collect aggregates (projection / having / order) */
  if (collect_aggs_list(s->exprs, s->nexprs, &aggs, &naggs, &aggcap, err) != 0)
    goto done;
  if (s->having && collect_aggs(&s->having, &aggs, &naggs, &aggcap, err) != 0)
    goto done;
  if (collect_aggs_list(s->rows, s->nrows, &aggs, &naggs, &aggcap, err) != 0)
    goto done;
  for (int i = 0; i < naggs; i++) {
    if (pdb_vec_push(&origs, aggs[i].orig) != 0) {
      oom(err);
      goto done;
    }
  }

  int is_agg = naggs > 0 || s->ngroups > 0;

  /* 6. grouped column validation */
  if (is_agg) {
    if (check_group_cols(s->exprs, s->nexprs, s->groups, s->ngroups, err) != 0)
      goto done;
    if (s->having &&
        check_group_cols(&s->having, 1, s->groups, s->ngroups, err) != 0)
      goto done;
    if (check_group_cols(s->rows, s->nrows, s->groups, s->ngroups, err) != 0)
      goto done;
  }

  /* 7. limit / offset */
  int64_t limit_v = -1, offset_v = 0;
  if (s->limit) {
    pdb_value v = pdb_nil();
    if (pdb_eval(&ev, s->limit, &v, err) != 0) goto done;
    if (v.type != PDB_T_INT || v.v.i < 0) {
      pdb_value_free(&v);
      pdb_fail(NULL, err, PDB_ERR_TYPE, "LIMIT must be a non-negative Int");
      goto done;
    }
    limit_v = v.v.i;
    pdb_value_free(&v);
  }
  if (s->offset) {
    pdb_value v = pdb_nil();
    if (pdb_eval(&ev, s->offset, &v, err) != 0) goto done;
    if (v.type != PDB_T_INT || v.v.i < 0) {
      pdb_value_free(&v);
      pdb_fail(NULL, err, PDB_ERR_TYPE, "OFFSET must be a non-negative Int");
      goto done;
    }
    offset_v = v.v.i;
    pdb_value_free(&v);
  }

  /* 8. parameter counts */
  {
    int mp = -1;
    for (int i = 0; i < s->nexprs; i++) mp = max_param(s->exprs[i], mp);
    if (s->where) mp = max_param(s->where, mp);
    if (s->having) mp = max_param(s->having, mp);
    for (int i = 0; i < s->ngroups; i++) mp = max_param(s->groups[i], mp);
    for (int i = 0; i < s->nrows; i++) mp = max_param(s->rows[i], mp);
    if (s->limit) mp = max_param(s->limit, mp);
    if (s->offset) mp = max_param(s->offset, mp);
    for (int i = 1; i < s->nsrcs; i++)
      if (s->srcs[i].on) mp = max_param(s->srcs[i].on, mp);
    if (mp >= 0 && nparams != mp + 1) {
      pdb_fail(db, err, PDB_ERR_ARG, "expected %d parameter(s), got %d",
               mp + 1, nparams);
      goto done;
    }
    if (mp < 0 && nparams > 0) {
      pdb_fail(db, err, PDB_ERR_ARG, "statement takes no parameters");
      goto done;
    }
  }

  /* 9. level-0 index range plan */
  if (b.n > 0 && s->where) {
    if (plan_range(db, b.binds[0].t, s->where, 0, &ev, &range, err) != 0)
      goto done;
  }

  /* 10. drive */
  SelCtx sc;
  memset(&sc, 0, sizeof(sc));
  sc.db = db;
  sc.stmt = s;
  sc.ev = &ev;
  sc.b = &b;
  sc.is_agg = is_agg;
  sc.range = b.n > 0 ? &range : NULL;
  sc.rv = &rv;
  sc.groups = &groups;
  sc.ngroups = &ngroups_live;
  sc.aggs = aggs;
  sc.naggs = naggs;

  if (drive(&sc, 0, err) != 0) goto done;

  /* 11. aggregate emission */
  if (is_agg) {
    if (ngroups_live == 0) {
      Group *na = (Group *)realloc(groups, sizeof(Group));
      if (!na) { oom(err); goto done; }
      groups = na;
      Group *g = &groups[0];
      memset(g, 0, sizeof(*g));
      g->key = (unsigned char *)malloc(1);
      g->keylen = 0;
      if (naggs) {
        g->aggs = (GroupAgg *)calloc((size_t)naggs, sizeof(GroupAgg));
        if (!g->aggs) { oom(err); goto done; }
      }
      g->rows = (pdb_value **)calloc((size_t)(b.n ? b.n : 1),
                                     sizeof(pdb_value *));
      g->nrows = b.n;
      ngroups_live = 1;
    }
    aggvals = (pdb_value *)malloc(sizeof(pdb_value) *
                                  (size_t)(naggs ? naggs : 1));
    if (!aggvals) { oom(err); goto done; }

    for (int gi = 0; gi < ngroups_live; gi++) {
      Group *g = &groups[gi];
      for (int a = 0; a < naggs; a++)
        agg_result(&g->aggs[a], &aggs[a], &aggvals[a]);
      ev.aggvals = aggvals;
      ev.naggvals = naggs;
      for (int i = 0; i < b.n; i++) ev.binds[i].row = g->rows[i];

      int pass = 1;
      if (s->having && eval_bool(&ev, s->having, &pass, err) != 0) goto done;
      if (pass) {
        OutRow o;
        memset(&o, 0, sizeof(o));
        int ok = 1;
        for (int i = 0; i < s->nexprs && ok; i++) {
          pdb_value v = pdb_nil();
          if (pdb_eval(&ev, s->exprs[i], &v, err) != 0) { ok = 0; break; }
          if (outrow_push_val(&o.cols, &o.ncols, &v) != 0) { oom(err); ok = 0; }
        }
        for (int i = 0; i < s->nrows && ok; i++) {
          pdb_value v = pdb_nil();
          if (pdb_eval(&ev, s->rows[i], &v, err) != 0) { ok = 0; break; }
          if (outrow_push_val(&o.sortk, &o.nsortk, &v) != 0) { oom(err); ok = 0; }
        }
        if (!ok) { outrow_free(&o); goto done; }
        if (rowvec_push(&rv, &o, err) != 0) goto done;
      }
      for (int a = 0; a < naggs; a++) pdb_value_free(&aggvals[a]);
    }
    ev.aggvals = NULL;
    ev.naggvals = 0;
    for (int i = 0; i < b.n; i++) ev.binds[i].row = NULL;
  }

  /* 12. sort */
  int nout = rv.n;
  order_idx = (int *)malloc(sizeof(int) * (size_t)(nout ? nout : 1));
  if (!order_idx) { oom(err); goto done; }
  for (int i = 0; i < nout; i++) order_idx[i] = i;
  if (s->nrows > 0 && nout > 1)
    merge_sort(order_idx, nout, rv.rows, s->nrows, s->order_desc);

  /* 13. distinct */
  if (s->distinct && nout > 0) {
    int *keep = (int *)malloc(sizeof(int) * (size_t)nout);
    unsigned char **sigs = (unsigned char **)malloc(sizeof(unsigned char *) *
                                                    (size_t)nout);
    int *sigl = (int *)malloc(sizeof(int) * (size_t)nout);
    if (!keep || !sigs || !sigl) {
      free(keep); free(sigs); free(sigl);
      oom(err);
      goto done;
    }
    int nk = 0;
    for (int i = 0; i < nout; i++) {
      OutRow *o = &rv.rows[order_idx[i]];
      pdb_buf eb;
      pdb_buf_init(&eb);
      int bad = 0;
      for (int c = 0; c < o->ncols && !bad; c++)
        if (pdb_val_encode_tlv(&o->cols[c], &eb) != 0) bad = 1;
      if (bad) {
        pdb_buf_free(&eb);
        for (int t = 0; t < nk; t++) free(sigs[t]);
        free(keep); free(sigs); free(sigl);
        oom(err);
        goto done;
      }
      int dup = 0;
      for (int t = 0; t < nk && !dup; t++)
        if (sigl[t] == (int)eb.len && memcmp(sigs[t], eb.data, eb.len) == 0)
          dup = 1;
      if (!dup) {
        sigs[nk] = (unsigned char *)malloc(eb.len ? eb.len : 1);
        if (sigs[nk]) memcpy(sigs[nk], eb.data, eb.len);
        sigl[nk] = (int)eb.len;
        keep[nk++] = order_idx[i];
      }
      pdb_buf_free(&eb);
    }
    for (int t = 0; t < nk; t++) free(sigs[t]);
    free(sigs);
    free(sigl);
    memcpy(order_idx, keep, sizeof(int) * (size_t)nk);
    free(keep);
    nout = nk;
  }

  /* 14. offset / limit */
  int start = 0;
  if (offset_v > 0) start = offset_v > nout ? nout : (int)offset_v;
  int end = nout;
  if (limit_v >= 0 && start + limit_v < end) end = start + (int)limit_v;

  /* 15. result */
  out->ncols = s->nexprs;
  out->colnames = (char **)calloc((size_t)(s->nexprs ? s->nexprs : 1),
                                  sizeof(char *));
  if (!out->colnames) { oom(err); goto done; }
  for (int i = 0; i < s->nexprs; i++) {
    out->colnames[i] = col_name_of(s->exprs[i]);
    if (!out->colnames[i]) { oom(err); goto done; }
  }
  int total = end - start;
  out->nrows = total;
  out->cells = (pdb_value *)calloc((size_t)(total && s->nexprs
                                            ? total * s->nexprs : 1),
                                   sizeof(pdb_value));
  if (!out->cells) { oom(err); goto done; }
  for (int r = 0; r < total; r++) {
    OutRow *o = &rv.rows[order_idx[start + r]];
    for (int c = 0; c < s->nexprs; c++)
      out->cells[r * s->nexprs + c] = pdb_value_clone(&o->cols[c]);
  }
  rc = 0;

done:
  idxrange_free(&range);
  if (aggvals) free(aggvals);
  if (order_idx) free(order_idx);
  for (int i = 0; i < rv.n; i++) outrow_free(&rv.rows[i]);
  free(rv.rows);
  for (int i = 0; i < ngroups_live; i++) {
    Group *g = &groups[i];
    free(g->key);
    if (g->aggs) {
      for (int a = 0; a < naggs; a++) pdb_value_free(&g->aggs[a].best);
      free(g->aggs);
    }
    if (g->rows) {
      for (int i2 = 0; i2 < g->nrows; i2++) {
        int nc = b.binds && i2 < b.n ? b.binds[i2].t->ncols : 0;
        free_cloned_row(g->rows[i2], nc);
      }
      free(g->rows);
    }
  }
  free(groups);
  for (int i = 0; i < origs.len; i++)
    pdb_node_free_tree((Node *)origs.items[i]);
  pdb_vec_free(&origs);
  free(aggs);
  bindings_free(&b);
  return rc;
}

/* ---- INSERT ------------------------------------------------------------------- */

static int exec_insert(pdb_db *db, Node *s, const pdb_value *params,
                       int nparams, pdb_result *out, pdb_error *err) {
  pdb_table *t = pdb_schema_table(db, s->sval);
  if (!t)
    return pdb_fail(db, err, PDB_ERR_NOTFOUND, "no such table: %s", s->sval);

  int given = s->nnames;          /* columns listed (0 = all, in order) */
  int per_row = s->ncols_per_row;
  if (given == 0) {
    if (per_row != t->ncols)
      return pdb_fail(db, err, PDB_ERR_ARG, "expected %d values, got %d",
                      t->ncols, per_row);
  } else if (per_row != given) {
    return pdb_fail(db, err, PDB_ERR_ARG, "column/value count mismatch");
  }

  /* resolve / validate column list */
  int *cidx = NULL;
  const char **colnames = NULL;
  int ncolnames = given ? given : t->ncols;
  colnames = (const char **)malloc(sizeof(char *) * (size_t)ncolnames);
  cidx = (int *)malloc(sizeof(int) * (size_t)(ncolnames ? ncolnames : 1));
  if (!colnames || !cidx) { free(colnames); free(cidx); return oom(err); }
  for (int j = 0; j < ncolnames; j++) {
    const char *nm = given ? s->names[j] : t->cols[j].name;
    int ci = col_of(t, nm);
    if (ci < 0) {
      free(colnames); free(cidx);
      return pdb_fail(db, err, PDB_ERR_NOTFOUND, "no such column: %s", nm);
    }
    for (int k = 0; k < j; k++) {
      if (cidx[k] == ci) {
        free(colnames); free(cidx);
        return pdb_fail(db, err, PDB_ERR_ARG, "duplicate column: %s", nm);
      }
    }
    cidx[j] = ci;
    colnames[j] = t->cols[ci].name;
  }

  /* no column references in VALUES */
  for (int r = 0; r < s->nrows; r++)
    for (int j = 0; j < per_row; j++) {
      if (pdb_expr_has_col(s->exprs[r * per_row + j])) {
        free(colnames); free(cidx);
        return pdb_fail(db, err, PDB_ERR_ARG,
                        "column reference not allowed in VALUES");
      }
    }

  /* parameter count */
  {
    int mp = -1;
    for (int i = 0; i < s->nrows * per_row; i++)
      mp = max_param(s->exprs[i], mp);
    if (mp >= 0 && nparams != mp + 1) {
      free(colnames); free(cidx);
      return pdb_fail(db, err, PDB_ERR_ARG, "expected %d parameter(s), got %d",
                      mp + 1, nparams);
    }
    if (mp < 0 && nparams > 0) {
      free(colnames); free(cidx);
      return pdb_fail(db, err, PDB_ERR_ARG, "statement takes no parameters");
    }
  }

  PdbEvalCtx ev;
  memset(&ev, 0, sizeof(ev));
  ev.db = db;
  ev.params = params;
  ev.nparams = nparams;

  pdb_value *vals = (pdb_value *)malloc(sizeof(pdb_value) *
                                        (size_t)(ncolnames ? ncolnames : 1));
  if (!vals) { free(colnames); free(cidx); return oom(err); }

  int inserted = 0;
  for (int r = 0; r < s->nrows; r++) {
    for (int j = 0; j < ncolnames; j++) vals[j] = pdb_nil();
    int ok = 1;
    for (int j = 0; j < per_row && ok; j++) {
      pdb_value v = pdb_nil();
      if (pdb_eval(&ev, s->exprs[r * per_row + j], &v, err) != 0) { ok = 0; break; }
      vals[j] = v; /* ownership moves into pdb_insert_row's coerce? no —
                      pdb_insert_row coerces into its own row; we free below */
    }
    if (!ok) {
      for (int j = 0; j < ncolnames; j++) pdb_value_free(&vals[j]);
      free(vals); free(colnames); free(cidx);
      return -1;
    }
    int64_t rowid = 0;
    int rc2 = pdb_insert_row(db, t->name, colnames, vals, ncolnames,
                             &rowid, err);
    for (int j = 0; j < ncolnames; j++) pdb_value_free(&vals[j]);
    if (rc2 != 0) {
      free(vals); free(colnames); free(cidx);
      return -1;
    }
    inserted++;
  }
  free(vals);
  free(colnames);
  free(cidx);

  out->ncols = 1;
  out->nrows = 1;
  out->colnames = (char **)calloc(1, sizeof(char *));
  out->cells = (pdb_value *)malloc(sizeof(pdb_value));
  if (!out->colnames || !out->cells) { oom(err); return -1; }
  out->colnames[0] = pdb_strdup("changes");
  out->cells[0] = pdb_int(inserted);
  return 0;
}

/* ---- UPDATE ------------------------------------------------------------------- */

typedef struct {
  PdbEvalCtx *ev;
  Node *where;
  uint64_t *ids;
  int n, cap;
  pdb_error *err;
} UpdScan;

static int upd_collect_cb(uint64_t rowid, pdb_value *vals, void *ctx) {
  UpdScan *u = (UpdScan *)ctx;
  u->ev->binds[0].row = vals;
  if (u->where) {
    int pass = 0;
    if (eval_bool(u->ev, u->where, &pass, u->err) != 0) return -1;
    if (!pass) return 0;
  }
  if (u->n >= u->cap) {
    int nc = u->cap ? u->cap * 2 : 32;
    uint64_t *ni = (uint64_t *)realloc(u->ids, sizeof(uint64_t) * (size_t)nc);
    if (!ni) { pdb_err_set(u->err, PDB_ERR_IO, "out of memory"); return -1; }
    u->ids = ni;
    u->cap = nc;
  }
  u->ids[u->n++] = rowid;
  return 0;
}

static int exec_update(pdb_db *db, Node *s, const pdb_value *params,
                       int nparams, pdb_result *out, pdb_error *err) {
  pdb_table *t = pdb_schema_table(db, s->sval);
  if (!t)
    return pdb_fail(db, err, PDB_ERR_NOTFOUND, "no such table: %s", s->sval);

  Bindings b;
  memset(&b, 0, sizeof(b));
  if (bindings_add(&b, db, s->sval, NULL, err) != 0) return -1;
  PdbEvalCtx ev;
  memset(&ev, 0, sizeof(ev));
  ev.db = db;
  ev.binds = b.binds;
  ev.nbinds = b.n;
  ev.params = params;
  ev.nparams = nparams;

  int *set_idx = (int *)malloc(sizeof(int) * (size_t)(s->nsets ? s->nsets : 1));
  if (!set_idx) { bindings_free(&b); return oom(err); }
  for (int j = 0; j < s->nsets; j++) {
    set_idx[j] = col_of(t, s->sets[j].col);
    if (set_idx[j] < 0) {
      free(set_idx); bindings_free(&b);
      return pdb_fail(db, err, PDB_ERR_NOTFOUND, "no such column: %s",
                      s->sets[j].col);
    }
    for (int k = 0; k < j; k++) {
      if (set_idx[k] == set_idx[j]) {
        free(set_idx); bindings_free(&b);
        return pdb_fail(db, err, PDB_ERR_ARG, "duplicate SET target: %s",
                        s->sets[j].col);
      }
    }
  }
  if (s->where && resolve_cols_in(&ev, s->where, err) != 0) {
    free(set_idx); bindings_free(&b); return -1;
  }
  for (int i = 0; i < s->nsets; i++)
    if (resolve_cols_in(&ev, s->sets[i].val, err) != 0) {
      free(set_idx); bindings_free(&b); return -1;
    }
  {
    int mp = -1;
    if (s->where) mp = max_param(s->where, mp);
    for (int i = 0; i < s->nsets; i++) mp = max_param(s->sets[i].val, mp);
    if (mp >= 0 && nparams != mp + 1) {
      free(set_idx); bindings_free(&b);
      return pdb_fail(db, err, PDB_ERR_ARG, "expected %d parameter(s), got %d",
                      mp + 1, nparams);
    }
    if (mp < 0 && nparams > 0) {
      free(set_idx); bindings_free(&b);
      return pdb_fail(db, err, PDB_ERR_ARG, "statement takes no parameters");
    }
  }

  /* phase 1: collect matching rowids (cursor must not be disturbed by
   * payload growth, so updates happen in a second pass) */
  UpdScan u;
  u.ev = &ev;
  u.where = s->where;
  u.ids = NULL;
  u.n = 0;
  u.cap = 0;
  u.err = err;
  int rc = pdb_table_scan(db, t, upd_collect_cb, &u, err);
  if (rc < 0) { free(u.ids); free(set_idx); bindings_free(&b); return -1; }

  /* phase 2: apply SETs */
  int changed = 0;
  pdb_value *newrow = (pdb_value *)malloc(sizeof(pdb_value) *
                                          (size_t)t->ncols);
  if (!newrow) {
    free(u.ids); free(set_idx); bindings_free(&b);
    return oom(err);
  }
  for (int i = 0; i < u.n; i++) {
    pdb_value *oldrow = NULL;
    int frc = pdb_row_fetch(db, t, u.ids[i], &oldrow, err);
    if (frc == 0) continue;
    if (frc < 0) { rc = -1; break; }
    ev.binds[0].row = oldrow;
    for (int c = 0; c < t->ncols; c++) newrow[c] = pdb_value_clone(&oldrow[c]);
    int ok = 1;
    for (int j = 0; j < s->nsets && ok; j++) {
      pdb_value v = pdb_nil();
      if (pdb_eval(&ev, s->sets[j].val, &v, err) != 0) {
        pdb_value_free(&v);
        ok = 0;
        break;
      }
      int ci = set_idx[j];
      pdb_value_free(&newrow[ci]);
      if (pdb_coerce(&v, t->cols[ci].type, &newrow[ci], err) != 0) {
        pdb_value_free(&v);
        ok = 0;
        break;
      }
      pdb_value_free(&v);
    }
    if (ok) {
      int urc = pdb_row_update(db, t, u.ids[i], newrow, err);
      if (urc != 0) ok = 0;
      else changed++;
    }
    for (int c = 0; c < t->ncols; c++) pdb_value_free(&newrow[c]);
    pdb_values_free(oldrow, t->ncols);
    if (!ok) { rc = -1; break; }
  }
  free(newrow);
  free(u.ids);
  free(set_idx);
  bindings_free(&b);
  if (rc != 0) return -1;

  out->ncols = 1;
  out->nrows = 1;
  out->colnames = (char **)calloc(1, sizeof(char *));
  out->cells = (pdb_value *)malloc(sizeof(pdb_value));
  if (!out->colnames || !out->cells) { oom(err); return -1; }
  out->colnames[0] = pdb_strdup("changes");
  out->cells[0] = pdb_int(changed);
  return 0;
}

/* ---- DELETE ------------------------------------------------------------------- */

static int exec_delete(pdb_db *db, Node *s, const pdb_value *params,
                       int nparams, pdb_result *out, pdb_error *err) {
  pdb_table *t = pdb_schema_table(db, s->sval);
  if (!t)
    return pdb_fail(db, err, PDB_ERR_NOTFOUND, "no such table: %s", s->sval);

  Bindings b;
  memset(&b, 0, sizeof(b));
  if (bindings_add(&b, db, s->sval, NULL, err) != 0) return -1;
  PdbEvalCtx ev;
  memset(&ev, 0, sizeof(ev));
  ev.db = db;
  ev.binds = b.binds;
  ev.nbinds = b.n;
  ev.params = params;
  ev.nparams = nparams;

  if (s->where && resolve_cols_in(&ev, s->where, err) != 0) {
    bindings_free(&b);
    return -1;
  }
  {
    int mp = s->where ? max_param(s->where, -1) : -1;
    if (mp >= 0 && nparams != mp + 1) {
      bindings_free(&b);
      return pdb_fail(db, err, PDB_ERR_ARG, "expected %d parameter(s), got %d",
                      mp + 1, nparams);
    }
    if (mp < 0 && nparams > 0) {
      bindings_free(&b);
      return pdb_fail(db, err, PDB_ERR_ARG, "statement takes no parameters");
    }
  }

  /* two-phase: collect rowids, then tombstone (never mutate while the
   * scan cursor is positioned in the primary tree) */
  UpdScan u;
  u.ev = &ev;
  u.where = s->where;
  u.ids = NULL;
  u.n = 0;
  u.cap = 0;
  u.err = err;
  int rc = pdb_table_scan(db, t, upd_collect_cb, &u, err);
  if (rc < 0) { free(u.ids); bindings_free(&b); return -1; }
  int deleted = 0;
  for (int i = 0; i < u.n; i++) {
    if (pdb_row_delete(db, t, u.ids[i], err) != 0) {
      free(u.ids);
      bindings_free(&b);
      return -1;
    }
    deleted++;
  }
  free(u.ids);
  bindings_free(&b);

  out->ncols = 1;
  out->nrows = 1;
  out->colnames = (char **)calloc(1, sizeof(char *));
  out->cells = (pdb_value *)malloc(sizeof(pdb_value));
  if (!out->colnames || !out->cells) { oom(err); return -1; }
  out->colnames[0] = pdb_strdup("changes");
  out->cells[0] = pdb_int(deleted);
  return 0;
}

/* ---- DDL --------------------------------------------------------------------- */

static int ddl_literal_value(Node *e, pdb_value *out, pdb_error *err) {
  if (!e) { *out = pdb_nil(); return 0; }
  switch (e->kind) {
    case N_INT: *out = pdb_int(e->ival); return 0;
    case N_NUM: *out = pdb_num(e->nval); return 0;
    case N_TEXT: *out = pdb_text(e->sval ? e->sval : ""); return 0;
    case N_BOOL: *out = pdb_bool(e->bval); return 0;
    case N_NULL: *out = pdb_nil(); return 0;
    case N_UNARY:
      if (e->op == OP_NEG && e->kids[0]->kind == N_INT) {
        *out = pdb_int(-e->kids[0]->ival);
        return 0;
      }
      if (e->op == OP_NEG && e->kids[0]->kind == N_NUM) {
        *out = pdb_num(-e->kids[0]->nval);
        return 0;
      }
      break;
    default: break;
  }
  return pdb_fail(NULL, err, PDB_ERR_ARG, "unsupported DEFAULT expression");
}

static void ddl_free_table(pdb_table *t) {
  if (!t) return;
  if (t->cols) {
    for (int i = 0; i < t->ncols; i++) {
      free(t->cols[i].name);
      pdb_value_free(&t->cols[i].def);
    }
    free(t->cols);
  }
  if (t->fks) {
    for (int i = 0; i < t->nfks; i++) free(t->fks[i].ref_table);
    free(t->fks);
  }
  free(t->name);
  free(t);
}

static void ddl_free_index(pdb_index *ix) {
  if (!ix) return;
  free(ix->name);
  free(ix->table);
  free(ix->cols);
  free(ix);
}

static int exec_create_table(pdb_db *db, Node *s, pdb_error *err) {
  if (s->flags & 1) { /* IF NOT EXISTS */
    if (pdb_schema_table(db, s->sval)) return 0;
  }
  if (pdb_schema_table(db, s->sval))
    return pdb_fail(db, err, PDB_ERR_EXISTS, "table '%s' already exists",
                    s->sval);
  if (s->ncols == 0)
    return pdb_fail(db, err, PDB_ERR_ARG, "table needs at least one column");

  pdb_table *t = (pdb_table *)calloc(1, sizeof(pdb_table));
  if (!t) return oom(err);
  t->name = pdb_strdup(s->sval);
  t->ncols = s->ncols;
  t->cols = (pdb_col *)calloc((size_t)s->ncols, sizeof(pdb_col));
  t->pk_alias = -1;
  if (!t->name || !t->cols) { ddl_free_table(t); return oom(err); }

  int npk = s->pk ? s->pk->n : 0;
  t->pk_count = npk;

  for (int i = 0; i < s->ncols; i++) {
    ColDef *cd = &s->cols[i];
    t->cols[i].name = pdb_strdup(cd->name);
    t->cols[i].type = cd->type;
    t->cols[i].flags = cd->flags;
    t->cols[i].pk_ord = 0xff;
    t->cols[i].has_default = 0;
    t->cols[i].def = pdb_nil();
    if (!t->cols[i].name) { ddl_free_table(t); return oom(err); }
    if (cd->type == 0xFF) {
      ddl_free_table(t);
      return pdb_fail(db, err, PDB_ERR_TYPE, "column '%s': unknown type",
                      cd->name);
    }
    /* PK membership from the (complete) PK list */
    for (int p = 0; p < npk; p++) {
      if (strcasecmp(s->pk->cols[p], cd->name) == 0) {
        t->cols[i].pk_ord = (uint8_t)p;
        t->cols[i].flags |= PDB_F_PK;
      }
    }
    if (cd->has_default) {
      if (ddl_literal_value(cd->default_val, &t->cols[i].def, err) != 0) {
        ddl_free_table(t);
        return -1;
      }
      t->cols[i].has_default = 1;
    }
  }
  /* validate PK columns exist */
  for (int p = 0; p < npk; p++) {
    if (col_of(t, s->pk->cols[p]) < 0) {
      ddl_free_table(t);
      return pdb_fail(db, err, PDB_ERR_NOTFOUND, "PK column '%s' missing",
                      s->pk->cols[p]);
    }
  }
  /* rowid alias: single Int PK */
  if (npk == 1) {
    for (int i = 0; i < t->ncols; i++) {
      if ((t->cols[i].flags & PDB_F_PK) && t->cols[i].type == PDB_T_INT)
        t->pk_alias = i;
    }
  }

  /* foreign keys */
  if (s->nfks) {
    t->fks = (pdb_fk *)calloc((size_t)s->nfks, sizeof(pdb_fk));
    if (!t->fks) { ddl_free_table(t); return oom(err); }
    t->nfks = s->nfks;
    for (int f = 0; f < s->nfks; f++) {
      int cc = col_of(t, s->fks[f].child_col);
      if (cc < 0) {
        ddl_free_table(t);
        return pdb_fail(db, err, PDB_ERR_NOTFOUND, "FK column '%s' missing",
                        s->fks[f].child_col);
      }
      pdb_table *pt = pdb_schema_table(db, s->fks[f].ref_table);
      if (!pt) {
        ddl_free_table(t);
        return pdb_fail(db, err, PDB_ERR_NOTFOUND,
                        "referenced table '%s' missing", s->fks[f].ref_table);
      }
      int rc_ = col_of(pt, s->fks[f].ref_col);
      if (rc_ < 0) {
        ddl_free_table(t);
        return pdb_fail(db, err, PDB_ERR_NOTFOUND,
                        "referenced column '%s.%s' missing",
                        s->fks[f].ref_table, s->fks[f].ref_col);
      }
      t->fks[f].child_col = cc;
      t->fks[f].ref_table = pdb_strdup(s->fks[f].ref_table);
      t->fks[f].ref_col = rc_;
      if (!t->fks[f].ref_table) { ddl_free_table(t); return oom(err); }
    }
  }

  if (pdb_schema_create_table(db, t, err) != 0) {
    ddl_free_table(t);
    return -1;
  }

  /* hidden unique indexes: composite / non-Int PK, UNIQUE columns,
   * table-level UNIQUE lists */
  int need_pk_ix = npk > 1;
  if (npk == 1 && t->pk_alias < 0) need_pk_ix = 1; /* single non-Int PK */
  if (need_pk_ix) {
    char iname[256];
    snprintf(iname, sizeof(iname), "uq:%s:pk", t->name);
    pdb_index *ix = (pdb_index *)calloc(1, sizeof(pdb_index));
    if (!ix) return oom(err);
    ix->name = pdb_strdup(iname);
    ix->table = pdb_strdup(t->name);
    ix->ncols = npk;
    ix->cols = (int *)malloc(sizeof(int) * (size_t)(npk ? npk : 1));
    ix->unique = 1;
    ix->hidden = 1;
    if (!ix->name || !ix->table || !ix->cols) { ddl_free_index(ix); return oom(err); }
    for (int p = 0; p < npk; p++) ix->cols[p] = col_of(t, s->pk->cols[p]);
    if (pdb_schema_create_index(db, ix, err) != 0) { ddl_free_index(ix); return -1; }
  }
  for (int i = 0; i < t->ncols; i++) {
    if (!(t->cols[i].flags & PDB_F_UNIQUE)) continue;
    char iname[256];
    snprintf(iname, sizeof(iname), "uq:%s:%s", t->name, t->cols[i].name);
    if (pdb_schema_index(db, iname)) continue;
    pdb_index *ix = (pdb_index *)calloc(1, sizeof(pdb_index));
    if (!ix) return oom(err);
    ix->name = pdb_strdup(iname);
    ix->table = pdb_strdup(t->name);
    ix->ncols = 1;
    ix->cols = (int *)malloc(sizeof(int));
    ix->unique = 1;
    ix->hidden = 1;
    if (!ix->name || !ix->table || !ix->cols) { ddl_free_index(ix); return oom(err); }
    ix->cols[0] = i;
    if (pdb_schema_create_index(db, ix, err) != 0) { ddl_free_index(ix); return -1; }
  }
  for (int u = 0; u < s->nuniques; u++) {
    ColList *cl = &s->uniques[u];
    char iname[256];
    char acc[200];
    acc[0] = 0;
    for (int k = 0; k < cl->n; k++) {
      if (k) strncat(acc, ",", sizeof(acc) - strlen(acc) - 1);
      strncat(acc, cl->cols[k], sizeof(acc) - strlen(acc) - 1);
    }
    snprintf(iname, sizeof(iname), "uq:%s:%s", t->name, acc);
    if (pdb_schema_index(db, iname)) continue;
    pdb_index *ix = (pdb_index *)calloc(1, sizeof(pdb_index));
    if (!ix) return oom(err);
    ix->name = pdb_strdup(iname);
    ix->table = pdb_strdup(t->name);
    ix->ncols = cl->n;
    ix->cols = (int *)malloc(sizeof(int) * (size_t)(cl->n ? cl->n : 1));
    ix->unique = 1;
    ix->hidden = 1;
    if (!ix->name || !ix->table || !ix->cols) { ddl_free_index(ix); return oom(err); }
    int bad = 0;
    for (int k = 0; k < cl->n; k++) {
      ix->cols[k] = col_of(t, cl->cols[k]);
      if (ix->cols[k] < 0) bad = 1;
    }
    if (bad) {
      ddl_free_index(ix);
      return pdb_fail(db, err, PDB_ERR_NOTFOUND, "UNIQUE column missing");
    }
    if (pdb_schema_create_index(db, ix, err) != 0) { ddl_free_index(ix); return -1; }
  }
  return 0;
}

typedef struct {
  pdb_db *db;
  pdb_table *t;
  pdb_index *ix;
  pdb_error *err;
} BfCtx;

static int backfill_cb(uint64_t rowid, pdb_value *vals, void *ctx) {
  BfCtx *b = (BfCtx *)ctx;
  if (pdb_idx_insert(b->db, b->t, b->ix, vals, rowid, b->err) != 0)
    return -1;
  return 0;
}

static int exec_create_index(pdb_db *db, Node *s, pdb_error *err) {
  if (pdb_schema_index(db, s->sval))
    return pdb_fail(db, err, PDB_ERR_EXISTS, "index '%s' already exists",
                    s->sval);
  pdb_table *t = pdb_schema_table(db, s->sval2);
  if (!t)
    return pdb_fail(db, err, PDB_ERR_NOTFOUND, "no such table: %s", s->sval2);
  if (s->nnames == 0)
    return pdb_fail(db, err, PDB_ERR_ARG, "index needs at least one column");

  pdb_index *ix = (pdb_index *)calloc(1, sizeof(pdb_index));
  if (!ix) return oom(err);
  ix->name = pdb_strdup(s->sval);
  ix->table = pdb_strdup(s->sval2);
  ix->ncols = s->nnames;
  ix->cols = (int *)malloc(sizeof(int) * (size_t)s->nnames);
  ix->unique = (s->flags & 2) ? 1 : 0;
  ix->hidden = 0;
  if (!ix->name || !ix->table || !ix->cols) { ddl_free_index(ix); return oom(err); }
  for (int k = 0; k < s->nnames; k++) {
    ix->cols[k] = col_of(t, s->names[k]);
    if (ix->cols[k] < 0) {
      ddl_free_index(ix);
      return pdb_fail(db, err, PDB_ERR_NOTFOUND, "no such column: %s",
                      s->names[k]);
    }
  }
  if (pdb_schema_create_index(db, ix, err) != 0) {
    ddl_free_index(ix);
    return -1;
  }
  /* backfill from existing rows */
  BfCtx b;
  b.db = db;
  b.t = t;
  b.ix = ix;
  b.err = err;
  if (pdb_table_scan(db, t, backfill_cb, &b, err) != 0) return -1;
  return 0;
}

static int create_db_file(pdb_db *db, const char *name, pdb_error *err) {
  char path[900];
  const char *slash = strrchr(db->path, '/');
  const char *suffix = strchr(name, '.') ? "" : ".pdb";
  if (slash)
    snprintf(path, sizeof(path), "%.*s/%s%s", (int)(slash - db->path),
             db->path, name, suffix);
  else
    snprintf(path, sizeof(path), "%s%s", name, suffix);
  pdb_db *ndb = pdb_create(path, 0, err);
  if (!ndb) return -1;
  pdb_close(ndb);
  return 0;
}

static int exec_ddl(pdb_db *db, Node *s, pdb_result *out, pdb_error *err) {
  const char *status = "?";
  switch (s->kind) {
    case S_CREATE_TABLE:
      if (exec_create_table(db, s, err) != 0) return -1;
      status = "created";
      break;
    case S_CREATE_INDEX:
      if (exec_create_index(db, s, err) != 0) return -1;
      status = "created";
      break;
    case S_CREATE_DB:
      if (create_db_file(db, s->sval, err) != 0) return -1;
      status = "created";
      break;
    case S_DROP_TABLE:
      if (pdb_schema_drop_table(db, s->sval, s->flags & 1, err) != 0)
        return -1;
      status = "dropped";
      break;
    case S_DROP_INDEX:
      if (pdb_schema_drop_index(db, s->sval, s->flags & 1, err) != 0)
        return -1;
      status = "dropped";
      break;
    case S_VACUUM:
      if (pdb_vacuum(db, err) != 0) return -1;
      status = "vacuumed";
      break;
    default:
      return pdb_fail(db, err, PDB_ERR_ARG, "unsupported DDL");
  }
  out->ncols = 1;
  out->nrows = 1;
  out->colnames = (char **)calloc(1, sizeof(char *));
  out->cells = (pdb_value *)malloc(sizeof(pdb_value));
  if (!out->colnames || !out->cells) { oom(err); return -1; }
  out->colnames[0] = pdb_strdup("status");
  out->cells[0] = pdb_text(status);
  return 0;
}

/* ---- dispatch + entry points --------------------------------------------------- */

static int exec_one(pdb_db *db, Node *s, const pdb_value *params, int nparams,
                   pdb_result *out, pdb_error *err) {
  int kind = pdb_stmt_kind(s);
  out->stmt_kind = kind;

  int started = 0;
  int vacuum_own_tx = (s->kind == S_VACUUM);
  if ((kind == PDB_ST_MODIFY ||
       (kind == PDB_ST_DDL && !vacuum_own_tx)) && !db->in_tx) {
    if (pdb_tx_begin(db, 1, err) != 0) return -1;
    started = 1;
  }

  int rc = -1;
  switch (kind) {
    case PDB_ST_SELECT:
      rc = exec_select(db, s, params, nparams, out, err);
      break;
    case PDB_ST_MODIFY:
      if (s->kind == S_INSERT)
        rc = exec_insert(db, s, params, nparams, out, err);
      else if (s->kind == S_UPDATE)
        rc = exec_update(db, s, params, nparams, out, err);
      else if (s->kind == S_DELETE)
        rc = exec_delete(db, s, params, nparams, out, err);
      else
        pdb_fail(db, err, PDB_ERR_ARG, "unsupported modify statement");
      break;
    case PDB_ST_DDL:
      rc = exec_ddl(db, s, out, err);
      break;
    case PDB_ST_TX:
      switch (s->kind) {
        case S_BEGIN: rc = pdb_begin(db, err); break;
        case S_COMMIT: rc = pdb_commit(db, err); break;
        case S_ROLLBACK: rc = pdb_rollback(db, err); break;
        default:
          pdb_fail(db, err, PDB_ERR_ARG, "bad transaction statement");
          rc = -1;
      }
      if (rc == 0) {
        out->ncols = 0;
        out->nrows = 0;
      }
      break;
    default:
      pdb_fail(db, err, PDB_ERR_ARG, "unsupported statement");
      rc = -1;
  }

  if (started) {
    if (rc == 0) {
      if (pdb_tx_commit(db, err) != 0) return -1;
    } else {
      pdb_rollback(db, NULL);
    }
  }
  return rc;
}

/* a failed statement aborts an explicit transaction (documented) */
static void abort_explicit_tx(pdb_db *db) {
  if (db->in_tx && !db->implicit_tx) pdb_rollback(db, NULL);
}

int pdb_sql_run(pdb_db *db, const char *sql, const pdb_value *params,
                int nparams, pdb_result *out, pdb_error *err) {
  pdb_error_clear(err);
  if (!db || !sql || !out || !err) return -1;
  memset(out, 0, sizeof(*out));
  if (db->wal_failed) return pdb_fail(db, err, PDB_ERR_IO, "database requires close and recovery after failed commit");
  if (pdb_verify_gate(db, err) != 0) return -1;

  Node **stmts = NULL;
  int count = 0;
  pdb_error perr;
  pdb_error_clear(&perr);
  if (pdb_sql_parse(sql, &stmts, &count, &perr) != 0) {
    *err = perr;
    return -1;
  }
  if (count != 1) {
    pdb_ast_free(stmts, count);
    pdb_fail(db, err, PDB_ERR_SYNTAX,
             count == 0 ? "empty statement" : "exactly one statement at a time");
    return -1;
  }

  int rc = exec_one(db, stmts[0], params, nparams, out, err);
  if (rc != 0) abort_explicit_tx(db);
  pdb_ast_free(stmts, count);
  if (rc != 0) pdb_result_free(out);
  return rc;
}

int pdb_query(pdb_db *db, const char *sql, pdb_result *out, pdb_error *err) {
  return pdb_sql_run(db, sql, NULL, 0, out, err);
}

int pdb_query_params(pdb_db *db, const char *sql, const pdb_value *params,
                     int nparams, pdb_result *out, pdb_error *err) {
  return pdb_sql_run(db, sql, params, nparams, out, err);
}

int pdb_exec_params(pdb_db *db, const char *sql, const pdb_value *params,
                    int nparams, pdb_error *err) {
  pdb_error_clear(err);
  if (!db || !sql || !err) return -1;
  if (db->wal_failed) return pdb_fail(db, err, PDB_ERR_IO, "database requires close and recovery after failed commit");
  if (pdb_verify_gate(db, err) != 0) return -1;
  Node **stmts = NULL;
  int count = 0;
  pdb_error perr;
  pdb_error_clear(&perr);
  if (pdb_sql_parse(sql, &stmts, &count, &perr) != 0) {
    *err = perr;
    return -1;
  }
  int rc = 0;
  for (int i = 0; i < count; i++) {
    pdb_result tmp;
    memset(&tmp, 0, sizeof(tmp));
    rc = exec_one(db, stmts[i], params, nparams, &tmp, err);
    pdb_result_free(&tmp);
    if (rc != 0) { abort_explicit_tx(db); break; }
  }
  pdb_ast_free(stmts, count);
  return rc;
}

int pdb_exec(pdb_db *db, const char *sql, pdb_error *err) {
  return pdb_exec_params(db, sql, NULL, 0, err);
}
