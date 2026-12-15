/* query.c — SQL expression evaluation: arithmetic, three-valued logic,
 * comparisons, LIKE / IN / BETWEEN, scalar functions. Aggregate calls
 * appear as N_AGGR slots filled in by the executor.
 */

#include "query.h"

#include <ctype.h>
#include <float.h>
#include <math.h>

/* ---- comparisons ---------------------------------------------------------- */

int pdb_value_cmp(const pdb_value *a, const pdb_value *b, int *ok) {
  *ok = 1;
  if (a->type == PDB_T_NIL || b->type == PDB_T_NIL) { *ok = 0; return 0; }
  int an = a->type == PDB_T_INT || a->type == PDB_T_NUM;
  int bn = b->type == PDB_T_INT || b->type == PDB_T_NUM;
  if (an && bn) {
    if (a->type == PDB_T_INT && b->type == PDB_T_INT)
      return a->v.i < b->v.i ? -1 : (a->v.i > b->v.i ? 1 : 0);
    double x = a->type == PDB_T_INT ? (double)a->v.i : a->v.n;
    double y = b->type == PDB_T_INT ? (double)b->v.i : b->v.n;
    return x < y ? -1 : (x > y ? 1 : 0);
  }
  if (a->type == b->type) {
    switch (a->type) {
      case PDB_T_BOOL:
        return (a->v.b ? 1 : 0) < (b->v.b ? 1 : 0) ? -1 :
               ((a->v.b ? 1 : 0) > (b->v.b ? 1 : 0) ? 1 : 0);
      case PDB_T_TEXT: {
        int m = a->v.t.len < b->v.t.len ? a->v.t.len : b->v.t.len;
        int c = m > 0 ? memcmp(a->v.t.data, b->v.t.data, (size_t)m) : 0;
        if (c) return c < 0 ? -1 : 1;
        return a->v.t.len == b->v.t.len ? 0 :
               (a->v.t.len < b->v.t.len ? -1 : 1);
      }
      default: break;
    }
  }
  *ok = 0;
  return 0;
}

/* ---- LIKE ------------------------------------------------------------------ */

int pdb_like_match(const char *pat, int plen, const char *s, int slen) {
  int pi = 0, si = 0, star_p = -1, star_s = 0;
  while (si < slen) {
    if (pi < plen && (pat[pi] == '_' ||
        (unsigned char)pat[pi] == (unsigned char)s[si])) {
      pi++;
      si++;
    } else if (pi < plen && pat[pi] == '%') {
      star_p = pi++;
      star_s = si;
    } else if (star_p >= 0) {
      pi = star_p + 1;
      si = ++star_s;
    } else {
      return 0;
    }
  }
  while (pi < plen && pat[pi] == '%') pi++;
  return pi == plen;
}

/* ---- helpers ---------------------------------------------------------------- */

int pdb_expr_has_col(const Node *e) {
  if (!e) return 0;
  if (e->kind == N_COL || e->kind == N_STAR) return 1;
  for (int i = 0; i < e->nkids; i++)
    if (pdb_expr_has_col(e->kids[i])) return 1;
  return 0;
}

static const char *AGG_NAMES[] = {
  "COUNT", "SUM", "AVG", "MIN", "MAX", NULL
};

int pdb_is_agg_func(const Node *e) {
  if (!e || e->kind != N_FUNC || !e->sval) return 0;
  for (int i = 0; AGG_NAMES[i]; i++)
    if (strcmp(e->sval, AGG_NAMES[i]) == 0) return 1;
  return 0;
}

static int type_err(pdb_error *err, const char *msg) {
  pdb_fail(NULL, err, PDB_ERR_TYPE, "%s", msg);
  return -1;
}

static int is_num(const pdb_value *v) {
  return v->type == PDB_T_INT || v->type == PDB_T_NUM;
}
static double as_num(const pdb_value *v) {
  return v->type == PDB_T_INT ? (double)v->v.i : v->v.n;
}

static int utf8_step(const unsigned char *s, int avail) {
  if (avail <= 0) return 1;
  unsigned char c = s[0];
  int len;
  if ((c & 0x80) == 0) len = 1;
  else if ((c & 0xE0) == 0xC0) len = 2;
  else if ((c & 0xF0) == 0xE0) len = 3;
  else if ((c & 0xF8) == 0xF0) len = 4;
  else len = 1;
  if (len > avail) len = avail;
  return len;
}

static int cp_len(const char *s, int n) {
  int c = 0;
  for (int i = 0; i < n;) {
    i += utf8_step((const unsigned char *)s + i, n - i);
    c++;
  }
  return c;
}

/* ---- arithmetic / comparison ---------------------------------------------- */

static int eval_arith(Node *e, const pdb_value *a, const pdb_value *b,
                      pdb_value *out, pdb_error *err) {
  if (a->type == PDB_T_NIL || b->type == PDB_T_NIL) {
    *out = pdb_nil();
    return 0;
  }
  if (e->op == OP_ADD && a->type == PDB_T_TEXT && b->type == PDB_T_TEXT) {
    int n = a->v.t.len + b->v.t.len;
    char *buf = (char *)malloc((size_t)n + 1);
    if (!buf) return type_err(err, "out of memory");
    memcpy(buf, a->v.t.data, (size_t)a->v.t.len);
    memcpy(buf + a->v.t.len, b->v.t.data, (size_t)b->v.t.len);
    buf[n] = 0;
    out->type = PDB_T_TEXT;
    out->owned = 1;
    out->v.t.data = buf;
    out->v.t.len = n;
    return 0;
  }
  if (!is_num(a) || !is_num(b)) {
    char msg[128];
    snprintf(msg, sizeof(msg), "arithmetic on %s and %s",
             pdb_type_name(a->type), pdb_type_name(b->type));
    return type_err(err, msg);
  }
  if (a->type == PDB_T_INT && b->type == PDB_T_INT) {
    int64_t x = a->v.i, y = b->v.i, r;
    switch (e->op) {
      case OP_ADD:
        if (__builtin_add_overflow(x, y, &r))
          return type_err(err, "integer overflow");
        *out = pdb_int(r);
        return 0;
      case OP_SUB:
        if (__builtin_sub_overflow(x, y, &r))
          return type_err(err, "integer overflow");
        *out = pdb_int(r);
        return 0;
      case OP_MUL:
        if (__builtin_mul_overflow(x, y, &r))
          return type_err(err, "integer overflow");
        *out = pdb_int(r);
        return 0;
      case OP_DIV:
        if (y == 0) return type_err(err, "division by zero");
        *out = pdb_int(x / y);
        return 0;
      case OP_MOD:
        if (y == 0) return type_err(err, "division by zero");
        *out = pdb_int(x % y);
        return 0;
    }
  }
  double x = as_num(a), y = as_num(b), r;
  switch (e->op) {
    case OP_ADD: r = x + y; break;
    case OP_SUB: r = x - y; break;
    case OP_MUL: r = x * y; break;
    case OP_DIV:
      if (y == 0.0) return type_err(err, "division by zero");
      r = x / y;
      break;
    case OP_MOD:
      if (y == 0.0) return type_err(err, "division by zero");
      r = fmod(x, y);
      break;
    default:
      return type_err(err, "bad operator");
  }
  *out = pdb_num(r);
  return 0;
}

static int eval_cmp(Node *e, const pdb_value *a, const pdb_value *b,
                    pdb_value *out, pdb_error *err) {
  if (a->type == PDB_T_NIL || b->type == PDB_T_NIL) {
    *out = pdb_nil(); /* three-valued logic */
    return 0;
  }
  int ok = 0;
  int c = pdb_value_cmp(a, b, &ok);
  if (!ok) {
    /* equality between incompatible types is FALSE; ordering is an error */
    if (e->op == OP_EQ || e->op == OP_NE) {
      *out = pdb_bool(e->op == OP_NE);
      return 0;
    }
    char msg[128];
    snprintf(msg, sizeof(msg), "cannot order %s and %s",
             pdb_type_name(a->type), pdb_type_name(b->type));
    return type_err(err, msg);
  }
  switch (e->op) {
    case OP_EQ: *out = pdb_bool(c == 0); break;
    case OP_NE: *out = pdb_bool(c != 0); break;
    case OP_LT: *out = pdb_bool(c < 0); break;
    case OP_LE: *out = pdb_bool(c <= 0); break;
    case OP_GT: *out = pdb_bool(c > 0); break;
    case OP_GE: *out = pdb_bool(c >= 0); break;
    default: return type_err(err, "bad comparison");
  }
  return 0;
}

static int eval_and_or(int is_and, const pdb_value *a, const pdb_value *b,
                       pdb_value *out, pdb_error *err) {
  int an = a->type == PDB_T_NIL, bn = b->type == PDB_T_NIL;
  if (!an && a->type != PDB_T_BOOL) return type_err(err, "AND/OR need Bool");
  if (!bn && b->type != PDB_T_BOOL) return type_err(err, "AND/OR need Bool");
  if (is_and) {
    if ((!an && !a->v.b) || (!bn && !b->v.b)) { *out = pdb_bool(0); return 0; }
    if (an || bn) { *out = pdb_nil(); return 0; }
    *out = pdb_bool(1);
  } else {
    if ((!an && a->v.b) || (!bn && b->v.b)) { *out = pdb_bool(1); return 0; }
    if (an || bn) { *out = pdb_nil(); return 0; }
    *out = pdb_bool(0);
  }
  return 0;
}

/* ---- scalar functions ------------------------------------------------------- */

static int eval_func(Node *e, PdbEvalCtx *ctx, pdb_value *args,
                     int nargs, pdb_value *out, pdb_error *err) {
  const char *fn = e->sval;
  if (strcmp(fn, "UPPER") == 0 || strcmp(fn, "LOWER") == 0) {
    if (nargs != 1 || args[0].type != PDB_T_TEXT)
      return type_err(err, "UPPER/LOWER need one Text argument");
    int n = args[0].v.t.len;
    char *b = (char *)malloc((size_t)n + 1);
    if (!b) return type_err(err, "out of memory");
    for (int i = 0; i < n; i++) {
      unsigned char c = (unsigned char)args[0].v.t.data[i];
      b[i] = (char)(fn[0] == 'U' ? toupper(c) : tolower(c));
    }
    b[n] = 0;
    out->type = PDB_T_TEXT;
    out->owned = 1;
    out->v.t.data = b;
    out->v.t.len = n;
    return 0;
  }
  if (strcmp(fn, "LENGTH") == 0) {
    if (nargs != 1) return type_err(err, "LENGTH needs one argument");
    if (args[0].type == PDB_T_NIL) { *out = pdb_nil(); return 0; }
    if (args[0].type != PDB_T_TEXT)
      return type_err(err, "LENGTH needs a Text argument");
    *out = pdb_int(cp_len(args[0].v.t.data, args[0].v.t.len));
    return 0;
  }
  if (strcmp(fn, "ABS") == 0) {
    if (nargs != 1) return type_err(err, "ABS needs one argument");
    if (args[0].type == PDB_T_NIL) { *out = pdb_nil(); return 0; }
    if (args[0].type == PDB_T_INT) {
      if (args[0].v.i == INT64_MIN)
        return type_err(err, "integer overflow in ABS");
      *out = pdb_int(args[0].v.i < 0 ? -args[0].v.i : args[0].v.i);
      return 0;
    }
    if (args[0].type == PDB_T_NUM) {
      *out = pdb_num(fabs(args[0].v.n));
      return 0;
    }
    return type_err(err, "ABS needs a number");
  }
  if (strcmp(fn, "COALESCE") == 0) {
    for (int i = 0; i < nargs; i++)
      if (args[i].type != PDB_T_NIL) {
        *out = pdb_value_clone(&args[i]);
        return 0;
      }
    *out = pdb_nil();
    return 0;
  }
  if (strcmp(fn, "SUBSTR") == 0) {
    if (nargs != 2 && nargs != 3)
      return type_err(err, "SUBSTR(text, from [, length])");
    if (args[0].type == PDB_T_NIL || args[1].type == PDB_T_NIL ||
        (nargs == 3 && args[2].type == PDB_T_NIL)) {
      *out = pdb_nil();
      return 0;
    }
    if (args[0].type != PDB_T_TEXT || args[1].type != PDB_T_INT)
      return type_err(err, "SUBSTR needs (Text, Int[, Int])");
    if (nargs == 3 && args[2].type != PDB_T_INT)
      return type_err(err, "SUBSTR length must be Int");
    const char *s = args[0].v.t.data;
    int slen = args[0].v.t.len;
    int64_t start = args[1].v.i;
    if (start < 1) start = 1;
    int64_t len = (nargs == 3) ? args[2].v.i : (int64_t)slen + 1;
    if (len < 0) len = 0;
    int byte = 0, cp = 0, bstart = -1, bend = slen;
    while (byte <= slen) {
      if (cp == start - 1) bstart = byte;
      if (bstart >= 0 && cp == start - 1 + len) { bend = byte; break; }
      if (byte >= slen) break;
      int step = utf8_step((const unsigned char *)s + byte, slen - byte);
      byte += step;
      cp++;
    }
    if (bstart < 0 || bstart >= bend) { *out = pdb_text_len("", 0); return 0; }
    *out = pdb_text_len(s + bstart, bend - bstart);
    return 0;
  }
  (void)ctx;
  char msg[96];
  snprintf(msg, sizeof(msg), "unknown function '%s'", fn);
  return type_err(err, msg);
}

/* ---- main evaluator ---------------------------------------------------------- */

static int eval_node(PdbEvalCtx *ctx, Node *e, pdb_value *out,
                     pdb_error *err);

static int eval_binary(PdbEvalCtx *ctx, Node *e, pdb_value *out,
                       pdb_error *err) {
  pdb_value a = pdb_nil();
  if (eval_node(ctx, e->kids[0], &a, err) != 0) return -1;

  if (e->op == OP_AND || e->op == OP_OR) {
    int a_nil = a.type == PDB_T_NIL;
    int a_true = a.type == PDB_T_BOOL && a.v.b;
    int a_false = a.type == PDB_T_BOOL && !a.v.b;
    if (e->op == OP_AND && a_false) { *out = pdb_bool(0); pdb_value_free(&a); return 0; }
    if (e->op == OP_OR && a_true)   { *out = pdb_bool(1); pdb_value_free(&a); return 0; }
    if (a.type != PDB_T_BOOL && !a_nil) {
      pdb_value_free(&a);
      return type_err(err, "AND/OR need Bool operands");
    }
    /* need b when a is true/false-compatible with the other outcome:
     * AND: a true -> b decides; a nil -> Kleene needs b
     * OR : a false -> b decides; a nil -> Kleene needs b */
    pdb_value b = pdb_nil();
    if (eval_node(ctx, e->kids[1], &b, err) != 0) {
      pdb_value_free(&a);
      return -1;
    }
    int r = eval_and_or(e->op == OP_AND, &a, &b, out, err);
    pdb_value_free(&a);
    pdb_value_free(&b);
    return r;
  }

  pdb_value b = pdb_nil();
  if (eval_node(ctx, e->kids[1], &b, err) != 0) {
    pdb_value_free(&a);
    return -1;
  }
  int r;
  switch (e->op) {
    case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_MOD:
      r = eval_arith(e, &a, &b, out, err);
      break;
    case OP_EQ: case OP_NE: case OP_LT: case OP_LE: case OP_GT: case OP_GE:
      r = eval_cmp(e, &a, &b, out, err);
      break;
    default:
      r = type_err(err, "bad binary operator");
  }
  pdb_value_free(&a);
  pdb_value_free(&b);
  return r;
}

static int eval_node(PdbEvalCtx *ctx, Node *e, pdb_value *out,
                     pdb_error *err) {
  switch (e->kind) {
    case N_INT: *out = pdb_int(e->ival); return 0;
    case N_NUM: *out = pdb_num(e->nval); return 0;
    case N_TEXT: *out = pdb_text(e->sval ? e->sval : ""); return 0;
    case N_BOOL: *out = pdb_bool(e->bval); return 0;
    case N_NULL: *out = pdb_nil(); return 0;
    case N_PARAM:
      if (!ctx->params || e->ival >= ctx->nparams)
        return pdb_fail(NULL, err, PDB_ERR_ARG,
                        "missing parameter #%lld",
                        (long long)e->ival + 1);
      *out = pdb_value_clone(&ctx->params[e->ival]);
      return 0;
    case N_AGGR:
      if (!ctx->aggvals || e->ival >= ctx->naggvals)
        return pdb_fail(NULL, err, PDB_ERR_TYPE,
                        "aggregate used outside its result context");
      *out = pdb_value_clone(&ctx->aggvals[e->ival]);
      return 0;
    case N_COL: {
      if (e->tbl_idx < 0 || e->tbl_idx >= ctx->nbinds)
        return pdb_fail(NULL, err, PDB_ERR_TYPE, "unbound column '%s'",
                        e->sval ? e->sval : "?");
      pdb_value *row = ctx->binds[e->tbl_idx].row;
      if (!row)
        return pdb_fail(NULL, err, PDB_ERR_TYPE, "no current row for '%s'",
                        e->sval ? e->sval : "?");
      *out = pdb_value_clone(&row[e->col_idx]);
      return 0;
    }
    case N_UNARY: {
      pdb_value v = pdb_nil();
      if (eval_node(ctx, e->kids[0], &v, err) != 0) return -1;
      if (e->op == OP_NEG) {
        if (v.type == PDB_T_NIL) { *out = pdb_nil(); return 0; }
        if (v.type == PDB_T_INT) {
          if (v.v.i == INT64_MIN) {
            pdb_value_free(&v);
            return type_err(err, "integer overflow");
          }
          *out = pdb_int(-v.v.i);
          pdb_value_free(&v);
          return 0;
        }
        if (v.type == PDB_T_NUM) {
          *out = pdb_num(-v.v.n);
          pdb_value_free(&v);
          return 0;
        }
        pdb_value_free(&v);
        return type_err(err, "unary minus needs a number");
      }
      if (e->op == OP_NOT) {
        if (v.type == PDB_T_NIL) { *out = pdb_nil(); pdb_value_free(&v); return 0; }
        if (v.type != PDB_T_BOOL) {
          pdb_value_free(&v);
          return type_err(err, "NOT needs a Bool");
        }
        *out = pdb_bool(!v.v.b);
        pdb_value_free(&v);
        return 0;
      }
      pdb_value_free(&v);
      return type_err(err, "bad unary operator");
    }
    case N_BINARY:
      return eval_binary(ctx, e, out, err);
    case N_ISNULL: {
      pdb_value v = pdb_nil();
      if (eval_node(ctx, e->kids[0], &v, err) != 0) return -1;
      int isnull = v.type == PDB_T_NIL;
      pdb_value_free(&v);
      *out = pdb_bool(e->bval ? !isnull : isnull);
      return 0;
    }
    case N_LIKE: {
      pdb_value v = pdb_nil(), pat = pdb_nil();
      if (eval_node(ctx, e->kids[0], &v, err) != 0) return -1;
      if (eval_node(ctx, e->kids[1], &pat, err) != 0) {
        pdb_value_free(&v);
        return -1;
      }
      if (v.type == PDB_T_NIL || pat.type == PDB_T_NIL) {
        *out = pdb_nil();
      } else if (v.type != PDB_T_TEXT || pat.type != PDB_T_TEXT) {
        pdb_value_free(&v);
        pdb_value_free(&pat);
        return type_err(err, "LIKE needs Text operands");
      } else {
        int m = pdb_like_match(pat.v.t.data, pat.v.t.len, v.v.t.data,
                               v.v.t.len);
        *out = pdb_bool(e->bval ? !m : m);
      }
      pdb_value_free(&v);
      pdb_value_free(&pat);
      return 0;
    }
    case N_IN: {
      pdb_value v = pdb_nil();
      if (eval_node(ctx, e->kids[0], &v, err) != 0) return -1;
      if (v.type == PDB_T_NIL) { *out = pdb_nil(); return 0; }
      int found = 0, hasnull = 0;
      for (int i = 1; i < e->nkids && !found; i++) {
        pdb_value x = pdb_nil();
        if (eval_node(ctx, e->kids[i], &x, err) != 0) {
          pdb_value_free(&v);
          return -1;
        }
        if (x.type == PDB_T_NIL) hasnull = 1;
        else if (pdb_value_equal(&v, &x)) found = 1;
        pdb_value_free(&x);
      }
      pdb_value_free(&v);
      if (found) *out = pdb_bool(!e->bval);
      else if (hasnull) *out = pdb_nil();
      else *out = pdb_bool(e->bval);
      return 0;
    }
    case N_BETWEEN: {
      pdb_value v = pdb_nil(), lo = pdb_nil(), hi = pdb_nil();
      if (eval_node(ctx, e->kids[0], &v, err) != 0) return -1;
      if (eval_node(ctx, e->kids[1], &lo, err) != 0) {
        pdb_value_free(&v);
        return -1;
      }
      if (eval_node(ctx, e->kids[2], &hi, err) != 0) {
        pdb_value_free(&v);
        pdb_value_free(&lo);
        return -1;
      }
      if (v.type == PDB_T_NIL || lo.type == PDB_T_NIL ||
          hi.type == PDB_T_NIL) {
        *out = pdb_nil();
      } else {
        int ok1 = 0, ok2 = 0;
        int c1 = pdb_value_cmp(&v, &lo, &ok1);
        int c2 = pdb_value_cmp(&v, &hi, &ok2);
        if (!ok1 || !ok2) {
          pdb_value_free(&v);
          pdb_value_free(&lo);
          pdb_value_free(&hi);
          return type_err(err, "BETWEEN needs comparable operands");
        }
        int in = c1 >= 0 && c2 <= 0;
        *out = pdb_bool(e->bval ? !in : in);
      }
      pdb_value_free(&v);
      pdb_value_free(&lo);
      pdb_value_free(&hi);
      return 0;
    }
    case N_FUNC: {
      if (pdb_is_agg_func(e))
        return pdb_fail(NULL, err, PDB_ERR_TYPE,
                        "aggregate '%s' not allowed here", e->sval);
      pdb_value args[8];
      int nargs = e->nkids > 8 ? 8 : e->nkids;
      for (int i = 0; i < nargs; i++) {
        args[i] = pdb_nil();
        if (eval_node(ctx, e->kids[i], &args[i], err) != 0) {
          for (int j = 0; j < i; j++) pdb_value_free(&args[j]);
          return -1;
        }
      }
      int r = eval_func(e, ctx, args, nargs, out, err);
      for (int i = 0; i < nargs; i++) pdb_value_free(&args[i]);
      return r;
    }
    case N_STAR:
      return pdb_fail(NULL, err, PDB_ERR_TYPE,
                      "'*' not allowed in this expression");
    default:
      return pdb_fail(NULL, err, PDB_ERR_TYPE, "cannot evaluate node");
  }
}

int pdb_eval(PdbEvalCtx *ctx, Node *e, pdb_value *out, pdb_error *err) {
  return eval_node(ctx, e, out, err);
}
