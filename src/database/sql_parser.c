/* sql_parser.c — recursive-descent SQL parser producing the AST in
 * query.h. Supports the PooriaDB SQL dialect (docs/sql-reference.md).
 */

#include "sql_lexer.h"
#include <ctype.h>

typedef struct {
  Lexer lx;
  pdb_error *err;
  pdb_vec nodes;      /* every allocated node (error cleanup)  */
  int failed;
  int param_count;
} Parser;

static Node *parse_expr(Parser *p);

/* ---- helpers ------------------------------------------------------------ */

static Node *node_new(Parser *p, NodeKind k, int line) {
  Node *n = (Node *)calloc(1, sizeof(Node));
  if (!n) { pdb_err_set(p->err, PDB_ERR_IO, "out of memory"); p->failed = 1;
            return NULL; }
  n->kind = k;
  n->line = line;
  n->tbl_idx = -1;
  n->col_idx = -1;
  if (pdb_vec_push(&p->nodes, n) != 0) {
    free(n);
    pdb_err_set(p->err, PDB_ERR_IO, "out of memory");
    p->failed = 1;
    return NULL;
  }
  return n;
}

static int fail_syn(Parser *p, const char *msg) {
  if (!p->failed) {
    pdb_err_set(p->err, PDB_ERR_SYNTAX, "line %d: %s", p->lx.cur.line, msg);
    p->failed = 1;
  }
  return -1;
}

static int tok_is(const Token *t, TokKind k) { return t->kind == k; }

/* Restore a saved lexer position. Only valid when the saved token does
 * not own heap text (identifiers/operators). */
static void lexer_restore(Lexer *lx, const Lexer *save) {
  pdb_token_free(&lx->cur);
  *lx = *save;
}

static int kw_is(const Token *t, const char *kw) {
  if (t->kind != T_IDENT) return 0;
  size_t n = strlen(kw);
  return (size_t)t->len == n && strncasecmp(t->text, kw, n) == 0;
}

static int accept_kw(Parser *p, const char *kw) {
  if (kw_is(&p->lx.cur, kw)) {
    pdb_lex_next(&p->lx);
    return 1;
  }
  return 0;
}

static int expect_kw(Parser *p, const char *kw) {
  if (accept_kw(p, kw)) return 0;
  char buf[128];
  snprintf(buf, sizeof(buf), "expected %s", kw);
  return fail_syn(p, buf);
}

static int expect_tok(Parser *p, TokKind k, const char *what) {
  if (tok_is(&p->lx.cur, k)) {
    pdb_lex_next(&p->lx);
    return 0;
  }
  char buf[128];
  snprintf(buf, sizeof(buf), "expected %s", what);
  return fail_syn(p, buf);
}

static char *tok_name(Parser *p) {
  if (p->lx.cur.kind != T_IDENT) {
    fail_syn(p, "expected identifier");
    return NULL;
  }
  char *s = pdb_strndup(p->lx.cur.text, (size_t)p->lx.cur.len);
  if (!s) { pdb_err_set(p->err, PDB_ERR_IO, "out of memory"); p->failed = 1;
            return NULL; }
  pdb_lex_next(&p->lx);
  return s;
}

static int push_kid(Node *n, Node *kid) {
  Node **nk = (Node **)realloc(n->kids, sizeof(Node *) * (size_t)(n->nkids + 1));
  if (!nk) return -1;
  n->kids = nk;
  n->kids[n->nkids++] = kid;
  return 0;
}

/* ---- expressions --------------------------------------------------------- */

static Node *parse_primary(Parser *p) {
  Token *t = &p->lx.cur;
  int line = t->line;
  switch (t->kind) {
    case T_INT: {
      Node *n = node_new(p, N_INT, line);
      if (!n) return NULL;
      n->ival = t->ival;
      pdb_lex_next(&p->lx);
      return n;
    }
    case T_NUM: {
      Node *n = node_new(p, N_NUM, line);
      if (!n) return NULL;
      n->nval = t->nval;
      pdb_lex_next(&p->lx);
      return n;
    }
    case T_STRING: {
      Node *n = node_new(p, N_TEXT, line);
      if (!n) return NULL;
      n->sval = pdb_strndup(t->text ? t->text : "", (size_t)t->len);
      if (!n->sval) { pdb_err_set(p->err, PDB_ERR_IO, "out of memory");
                      p->failed = 1; return NULL; }
      pdb_lex_next(&p->lx);
      return n;
    }
    case T_PARAM: {
      Node *n = node_new(p, N_PARAM, line);
      if (!n) return NULL;
      n->ival = p->param_count++;
      pdb_lex_next(&p->lx);
      return n;
    }
    case T_LP: {
      pdb_lex_next(&p->lx);
      Node *e = parse_expr(p);
      if (!e) return NULL;
      if (expect_tok(p, T_RP, "')'") != 0) return NULL;
      return e;
    }
    case T_IDENT: {
      if (kw_is(t, "true") || kw_is(t, "false")) {
        Node *n = node_new(p, N_BOOL, line);
        if (!n) return NULL;
        n->bval = kw_is(t, "true");
        pdb_lex_next(&p->lx);
        return n;
      }
      if (kw_is(t, "null")) {
        Node *n = node_new(p, N_NULL, line);
        if (!n) return NULL;
        pdb_lex_next(&p->lx);
        return n;
      }
      /* identifier, function call, qualified column, or t.* */
      char *name = tok_name(p);
      if (!name) return NULL;
      if (tok_is(&p->lx.cur, T_LP)) {
        /* function call */
        pdb_lex_next(&p->lx);
        char *up = pdb_strdup(name);
        free(name);
        if (!up) { pdb_err_set(p->err, PDB_ERR_IO, "out of memory");
                   p->failed = 1; return NULL; }
        for (char *c = up; *c; c++) *c = (char)toupper((unsigned char)*c);
        Node *n = node_new(p, N_FUNC, line);
        if (!n) { free(up); return NULL; }
        n->sval = up;
        if (strcmp(up, "COUNT") == 0 && tok_is(&p->lx.cur, T_STAR)) {
          n->bval = 1; /* COUNT(*) */
          pdb_lex_next(&p->lx);
        } else if (!tok_is(&p->lx.cur, T_RP)) {
          for (;;) {
            Node *a = parse_expr(p);
            if (!a) return NULL;
            if (push_kid(n, a) != 0) { fail_syn(p, "out of memory"); return NULL; }
            if (tok_is(&p->lx.cur, T_COMMA)) { pdb_lex_next(&p->lx); continue; }
            break;
          }
        }
        if (expect_tok(p, T_RP, "')'") != 0) return NULL;
        return n;
      }
      if (tok_is(&p->lx.cur, T_DOT)) {
        pdb_lex_next(&p->lx);
        if (tok_is(&p->lx.cur, T_STAR)) {
          pdb_lex_next(&p->lx);
          Node *n = node_new(p, N_STAR, line);
          if (!n) { free(name); return NULL; }
          n->sval = name; /* qualifier */
          return n;
        }
        char *col = tok_name(p);
        if (!col) { free(name); return NULL; }
        Node *n = node_new(p, N_COL, line);
        if (!n) { free(name); free(col); return NULL; }
        n->sval = col;
        n->sval2 = name; /* qualifier */
        return n;
      }
      Node *n = node_new(p, N_COL, line);
      if (!n) { free(name); return NULL; }
      n->sval = name;
      return n;
    }
    default:
      return fail_syn(p, "expected expression"), (Node *)NULL;
  }
}

static Node *parse_unary(Parser *p) {
  if (tok_is(&p->lx.cur, T_MINUS)) {
    int line = p->lx.cur.line;
    pdb_lex_next(&p->lx);
    Node *e = parse_unary(p);
    if (!e) return NULL;
    Node *n = node_new(p, N_UNARY, line);
    if (!n) return NULL;
    n->op = OP_NEG;
    if (push_kid(n, e) != 0) { fail_syn(p, "out of memory"); return NULL; }
    return n;
  }
  if (tok_is(&p->lx.cur, T_PLUS)) {
    pdb_lex_next(&p->lx);
    return parse_unary(p);
  }
  return parse_primary(p);
}

static Node *parse_mul(Parser *p) {
  Node *l = parse_unary(p);
  if (!l) return NULL;
  for (;;) {
    TokKind k = p->lx.cur.kind;
    int op = 0;
    if (k == T_STAR) op = OP_MUL;
    else if (k == T_SLASH) op = OP_DIV;
    else if (k == T_PERCENT) op = OP_MOD;
    else break;
    int line = p->lx.cur.line;
    pdb_lex_next(&p->lx);
    Node *r = parse_unary(p);
    if (!r) return NULL;
    Node *n = node_new(p, N_BINARY, line);
    if (!n) return NULL;
    n->op = op;
    if (push_kid(n, l) != 0 || push_kid(n, r) != 0) {
      fail_syn(p, "out of memory"); return NULL;
    }
    l = n;
  }
  return l;
}

static Node *parse_add(Parser *p) {
  Node *l = parse_mul(p);
  if (!l) return NULL;
  for (;;) {
    TokKind k = p->lx.cur.kind;
    int op = 0;
    if (k == T_PLUS) op = OP_ADD;
    else if (k == T_MINUS) op = OP_SUB;
    else break;
    int line = p->lx.cur.line;
    pdb_lex_next(&p->lx);
    Node *r = parse_mul(p);
    if (!r) return NULL;
    Node *n = node_new(p, N_BINARY, line);
    if (!n) return NULL;
    n->op = op;
    if (push_kid(n, l) != 0 || push_kid(n, r) != 0) {
      fail_syn(p, "out of memory"); return NULL;
    }
    l = n;
  }
  return l;
}

static int cmp_op(const Token *t, int *op) {
  switch (t->kind) {
    case T_EQ: *op = OP_EQ; return 1;
    case T_NE: *op = OP_NE; return 1;
    case T_LT: *op = OP_LT; return 1;
    case T_LE: *op = OP_LE; return 1;
    case T_GT: *op = OP_GT; return 1;
    case T_GE: *op = OP_GE; return 1;
    default: return 0;
  }
}

static Node *parse_pred(Parser *p) {
  Node *l = parse_add(p);
  if (!l) return NULL;
  for (;;) {
    int line = p->lx.cur.line;
    /* IS [NOT] NULL */
    if (kw_is(&p->lx.cur, "is")) {
      pdb_lex_next(&p->lx);
      int neg = accept_kw(p, "not");
      if (expect_kw(p, "null") != 0) return NULL;
      Node *n = node_new(p, N_ISNULL, line);
      if (!n) return NULL;
      n->bval = neg;
      if (push_kid(n, l) != 0) { fail_syn(p, "out of memory"); return NULL; }
      l = n;
      continue;
    }
    /* [NOT] LIKE / IN / BETWEEN */
    int neg = 0;
    if (kw_is(&p->lx.cur, "not")) {
      /* peek: NOT LIKE / NOT IN / NOT BETWEEN */
      Lexer save = p->lx;
      Token nt = p->lx.cur;
      pdb_lex_next(&p->lx);
      if (kw_is(&p->lx.cur, "like") || kw_is(&p->lx.cur, "in") ||
          kw_is(&p->lx.cur, "between")) {
        neg = 1;
      } else {
        lexer_restore(&p->lx, &save);
        (void)nt;
        break; /* NOT is handled at a higher precedence level */
      }
    }
    if (kw_is(&p->lx.cur, "like")) {
      pdb_lex_next(&p->lx);
      Node *pat = parse_add(p);
      if (!pat) return NULL;
      Node *n = node_new(p, N_LIKE, line);
      if (!n) return NULL;
      n->bval = neg;
      if (push_kid(n, l) != 0 || push_kid(n, pat) != 0) {
        fail_syn(p, "out of memory"); return NULL;
      }
      l = n;
      continue;
    }
    if (kw_is(&p->lx.cur, "in")) {
      pdb_lex_next(&p->lx);
      if (expect_tok(p, T_LP, "'('") != 0) return NULL;
      Node *n = node_new(p, N_IN, line);
      if (!n) return NULL;
      n->bval = neg;
      if (push_kid(n, l) != 0) { fail_syn(p, "out of memory"); return NULL; }
      if (!tok_is(&p->lx.cur, T_RP)) {
        for (;;) {
          Node *e = parse_expr(p);
          if (!e) return NULL;
          if (push_kid(n, e) != 0) { fail_syn(p, "out of memory"); return NULL; }
          if (tok_is(&p->lx.cur, T_COMMA)) { pdb_lex_next(&p->lx); continue; }
          break;
        }
      }
      if (expect_tok(p, T_RP, "')'") != 0) return NULL;
      l = n;
      continue;
    }
    if (kw_is(&p->lx.cur, "between")) {
      pdb_lex_next(&p->lx);
      Node *lo = parse_add(p);
      if (!lo) return NULL;
      if (expect_kw(p, "and") != 0) return NULL;
      Node *hi = parse_add(p);
      if (!hi) return NULL;
      Node *n = node_new(p, N_BETWEEN, line);
      if (!n) return NULL;
      n->bval = neg;
      if (push_kid(n, l) != 0 || push_kid(n, lo) != 0 ||
          push_kid(n, hi) != 0) {
        fail_syn(p, "out of memory"); return NULL;
      }
      l = n;
      continue;
    }
    if (neg) break; /* lone NOT: restore not needed (we consumed nothing) */

    int op;
    if (cmp_op(&p->lx.cur, &op)) {
      pdb_lex_next(&p->lx);
      Node *r = parse_add(p);
      if (!r) return NULL;
      Node *n = node_new(p, N_BINARY, line);
      if (!n) return NULL;
      n->op = op;
      if (push_kid(n, l) != 0 || push_kid(n, r) != 0) {
        fail_syn(p, "out of memory"); return NULL;
      }
      l = n;
      continue;
    }
    break;
  }
  return l;
}

static Node *parse_not(Parser *p) {
  if (kw_is(&p->lx.cur, "not")) {
    int line = p->lx.cur.line;
    pdb_lex_next(&p->lx);
    Node *e = parse_not(p);
    if (!e) return NULL;
    Node *n = node_new(p, N_UNARY, line);
    if (!n) return NULL;
    n->op = OP_NOT;
    if (push_kid(n, e) != 0) { fail_syn(p, "out of memory"); return NULL; }
    return n;
  }
  return parse_pred(p);
}

static Node *parse_and(Parser *p) {
  Node *l = parse_not(p);
  if (!l) return NULL;
  while (kw_is(&p->lx.cur, "and")) {
    int line = p->lx.cur.line;
    pdb_lex_next(&p->lx);
    Node *r = parse_not(p);
    if (!r) return NULL;
    Node *n = node_new(p, N_BINARY, line);
    if (!n) return NULL;
    n->op = OP_AND;
    if (push_kid(n, l) != 0 || push_kid(n, r) != 0) {
      fail_syn(p, "out of memory"); return NULL;
    }
    l = n;
  }
  return l;
}

static Node *parse_expr(Parser *p) {
  Node *l = parse_and(p);
  if (!l) return NULL;
  while (kw_is(&p->lx.cur, "or")) {
    int line = p->lx.cur.line;
    pdb_lex_next(&p->lx);
    Node *r = parse_and(p);
    if (!r) return NULL;
    Node *n = node_new(p, N_BINARY, line);
    if (!n) return NULL;
    n->op = OP_OR;
    if (push_kid(n, l) != 0 || push_kid(n, r) != 0) {
      fail_syn(p, "out of memory"); return NULL;
    }
    l = n;
  }
  return l;
}

/* ---- statement helpers ---------------------------------------------------- */

static int alias_follow_kw(const Token *t) {
  static const char *kws[] = {
    "from", "where", "group", "having", "order", "limit", "offset",
    "join", "inner", "left", "on", "set", "values", "asc", "desc",
    "and", "or", "end", NULL
  };
  if (t->kind != T_IDENT) return 1; /* not an identifier at all */
  for (int i = 0; kws[i]; i++)
    if (kw_is(t, kws[i])) return 1;
  return 0;
}

/* parse "AS name" or a bare trailing alias (returns malloc'd or NULL) */
static char *parse_alias(Parser *p) {
  if (accept_kw(p, "as")) return tok_name(p);
  if (p->lx.cur.kind == T_IDENT && !alias_follow_kw(&p->lx.cur))
    return tok_name(p);
  return NULL;
}

static int parse_ident_list(Parser *p, char ***out, int *n) {
  *out = NULL;
  *n = 0;
  for (;;) {
    char *name = tok_name(p);
    if (!name) return -1;
    char **na = (char **)realloc(*out, sizeof(char *) * (size_t)(*n + 1));
    if (!na) { free(name); fail_syn(p, "out of memory"); return -1; }
    *out = na;
    (*out)[(*n)++] = name;
    if (tok_is(&p->lx.cur, T_COMMA)) { pdb_lex_next(&p->lx); continue; }
    break;
  }
  return 0;
}

/* ---- SELECT --------------------------------------------------------------- */

static int select_list_follow(const Token *t) {
  return alias_follow_kw(t);
}

static int parse_select(Parser *p, Node *n) {
  /* current token: SELECT */
  pdb_lex_next(&p->lx);
  n->distinct = accept_kw(p, "distinct");

  /* projection list */
  for (;;) {
    if (tok_is(&p->lx.cur, T_STAR)) {
      Node *star = node_new(p, N_STAR, p->lx.cur.line);
      if (!star) return -1;
      pdb_lex_next(&p->lx);
      Node **ne = (Node **)realloc(n->exprs, sizeof(Node *) *
                                   (size_t)(n->nexprs + 1));
      if (!ne) return fail_syn(p, "out of memory");
      n->exprs = ne;
      n->exprs[n->nexprs++] = star;
    } else {
      Node *e = parse_expr(p);
      if (!e) return -1;
      if (p->lx.cur.kind == T_IDENT && !select_list_follow(&p->lx.cur)) {
        char *al = tok_name(p);
        if (!al) return -1;
        e->alias = al;
      }
      Node **ne = (Node **)realloc(n->exprs, sizeof(Node *) *
                                   (size_t)(n->nexprs + 1));
      if (!ne) return fail_syn(p, "out of memory");
      n->exprs = ne;
      n->exprs[n->nexprs++] = e;
    }
    if (tok_is(&p->lx.cur, T_COMMA)) { pdb_lex_next(&p->lx); continue; }
    break;
  }

  if (accept_kw(p, "from")) {
    /* FROM items + JOINs */
    for (;;) {
      SrcRef s;
      memset(&s, 0, sizeof(s));
      s.table = tok_name(p);
      if (!s.table) return -1;
      s.alias = parse_alias(p);
      if (p->failed) return -1;
      SrcRef *ns = (SrcRef *)realloc(n->srcs, sizeof(SrcRef) *
                                      (size_t)(n->nsrcs + 1));
      if (!ns) return fail_syn(p, "out of memory");
      n->srcs = ns;
      n->srcs[n->nsrcs++] = s;
      if (tok_is(&p->lx.cur, T_COMMA)) { pdb_lex_next(&p->lx); continue; }
      break;
    }
    /* joins */
    for (;;) {
      int left = 0;
      if (kw_is(&p->lx.cur, "inner")) {
        pdb_lex_next(&p->lx);
      } else if (kw_is(&p->lx.cur, "left")) {
        pdb_lex_next(&p->lx);
        accept_kw(p, "outer");
        left = 1;
      } else if (!kw_is(&p->lx.cur, "join")) {
        break;
      }
      if (expect_kw(p, "join") != 0) return -1;
      SrcRef s;
      memset(&s, 0, sizeof(s));
      s.is_join = 1;
      s.left = left;
      s.table = tok_name(p);
      if (!s.table) return -1;
      s.alias = parse_alias(p);
      if (p->failed) return -1;
      if (expect_kw(p, "on") != 0) return -1;
      s.on = parse_expr(p);
      if (!s.on) return -1;
      SrcRef *ns = (SrcRef *)realloc(n->srcs, sizeof(SrcRef) *
                                      (size_t)(n->nsrcs + 1));
      if (!ns) return fail_syn(p, "out of memory");
      n->srcs = ns;
      n->srcs[n->nsrcs++] = s;
    }
  }

  if (accept_kw(p, "where")) {
    n->where = parse_expr(p);
    if (!n->where) return -1;
  }
  if (accept_kw(p, "group")) {
    if (expect_kw(p, "by") != 0) return -1;
    for (;;) {
      Node *e = parse_expr(p);
      if (!e) return -1;
      Node **ng = (Node **)realloc(n->groups, sizeof(Node *) *
                                   (size_t)(n->ngroups + 1));
      if (!ng) return fail_syn(p, "out of memory");
      n->groups = ng;
      n->groups[n->ngroups++] = e;
      if (tok_is(&p->lx.cur, T_COMMA)) { pdb_lex_next(&p->lx); continue; }
      break;
    }
  }
  if (accept_kw(p, "having")) {
    n->having = parse_expr(p);
    if (!n->having) return -1;
  }
  if (accept_kw(p, "order")) {
    if (expect_kw(p, "by") != 0) return -1;
    for (;;) {
      Node *e = parse_expr(p);
      if (!e) return -1;
      int desc = 0;
      if (accept_kw(p, "desc")) desc = 1;
      else accept_kw(p, "asc");
      /* order keys are stored in rows[] (SELECT never uses rows
       * for anything else) */
      Node **no = (Node **)realloc(n->rows, sizeof(Node *) *
                                   (size_t)(n->nrows + 1));
      if (!no) return fail_syn(p, "out of memory");
      n->rows = no;
      n->rows[n->nrows++] = e;
      int *nd = (int *)realloc(n->order_desc, sizeof(int) *
                               (size_t)(n->nrows));
      if (!nd) return fail_syn(p, "out of memory");
      n->order_desc = nd;
      n->order_desc[n->nrows - 1] = desc;
      if (tok_is(&p->lx.cur, T_COMMA)) { pdb_lex_next(&p->lx); continue; }
      break;
    }
  }
  if (accept_kw(p, "limit")) {
    n->limit = parse_expr(p);
    if (!n->limit) return -1;
    if (accept_kw(p, "offset")) {
      n->offset = parse_expr(p);
      if (!n->offset) return -1;
    } else if (tok_is(&p->lx.cur, T_COMMA)) {
      pdb_lex_next(&p->lx);
      n->offset = parse_expr(p);
      if (!n->offset) return -1;
    }
  } else if (accept_kw(p, "offset")) {
    n->offset = parse_expr(p);
    if (!n->offset) return -1;
  }
  return 0;
}

/* ---- INSERT ---------------------------------------------------------------- */

static int parse_insert(Parser *p, Node *n) {
  /* current: INSERT */
  pdb_lex_next(&p->lx);
  if (expect_kw(p, "into") != 0) return -1;
  n->sval = tok_name(p); /* table */
  if (!n->sval) return -1;
  if (tok_is(&p->lx.cur, T_LP)) {
    pdb_lex_next(&p->lx);
    if (parse_ident_list(p, &n->names, &n->nnames) != 0) return -1;
    if (expect_tok(p, T_RP, "')'") != 0) return -1;
  }
  if (expect_kw(p, "values") != 0) return -1;
  for (;;) {
    if (expect_tok(p, T_LP, "'('") != 0) return -1;
    int cnt = 0;
    if (!tok_is(&p->lx.cur, T_RP)) {
      for (;;) {
        Node *e = parse_expr(p);
        if (!e) return -1;
        Node **ne = (Node **)realloc(n->exprs, sizeof(Node *) *
                                     (size_t)(n->nexprs + 1));
        if (!ne) return fail_syn(p, "out of memory");
        n->exprs = ne;
        n->exprs[n->nexprs++] = e;
        cnt++;
        if (tok_is(&p->lx.cur, T_COMMA)) { pdb_lex_next(&p->lx); continue; }
        break;
      }
    }
    if (expect_tok(p, T_RP, "')'") != 0) return -1;
    if (n->nrows == 0) n->ncols_per_row = cnt;
    else if (n->ncols_per_row != cnt)
      return fail_syn(p, "VALUES rows have different column counts");
    n->nrows++;
    if (tok_is(&p->lx.cur, T_COMMA)) { pdb_lex_next(&p->lx); continue; }
    break;
  }
  return 0;
}

/* ---- UPDATE / DELETE -------------------------------------------------------- */

static int parse_update(Parser *p, Node *n) {
  pdb_lex_next(&p->lx);
  n->sval = tok_name(p);
  if (!n->sval) return -1;
  if (expect_kw(p, "set") != 0) return -1;
  for (;;) {
    SetItem it;
    memset(&it, 0, sizeof(it));
    it.col = tok_name(p);
    if (!it.col) return -1;
    /* optional qualifier: t.col */
    if (tok_is(&p->lx.cur, T_DOT)) {
      pdb_lex_next(&p->lx);
      char *c2 = tok_name(p);
      if (!c2) { free(it.col); return -1; }
      free(it.col);
      it.col = c2;
    }
    if (expect_tok(p, T_EQ, "'='") != 0) { free(it.col); return -1; }
    it.val = parse_expr(p);
    if (!it.val) { free(it.col); return -1; }
    SetItem *ns = (SetItem *)realloc(n->sets, sizeof(SetItem) *
                                      (size_t)(n->nsets + 1));
    if (!ns) return fail_syn(p, "out of memory");
    n->sets = ns;
    n->sets[n->nsets++] = it;
    if (tok_is(&p->lx.cur, T_COMMA)) { pdb_lex_next(&p->lx); continue; }
    break;
  }
  if (accept_kw(p, "where")) {
    n->where = parse_expr(p);
    if (!n->where) return -1;
  }
  return 0;
}

static int parse_delete(Parser *p, Node *n) {
  pdb_lex_next(&p->lx); /* DELETE */
  if (expect_kw(p, "from") != 0) return -1;
  n->sval = tok_name(p);
  if (!n->sval) return -1;
  if (accept_kw(p, "where")) {
    n->where = parse_expr(p);
    if (!n->where) return -1;
  }
  return 0;
}

/* ---- DDL -------------------------------------------------------------------- */

static uint8_t type_from_kw(const char *s) {
  if (!strcasecmp(s, "int") || !strcasecmp(s, "integer")) return PDB_T_INT;
  if (!strcasecmp(s, "num") || !strcasecmp(s, "float") ||
      !strcasecmp(s, "real") || !strcasecmp(s, "double")) return PDB_T_NUM;
  if (!strcasecmp(s, "text") || !strcasecmp(s, "string") ||
      !strcasecmp(s, "varchar")) return PDB_T_TEXT;
  if (!strcasecmp(s, "bool") || !strcasecmp(s, "boolean")) return PDB_T_BOOL;
  if (!strcasecmp(s, "nil")) return PDB_T_NIL;
  return 0xFF;
}

static int parse_col_list_parens(Parser *p, ColList *cl) {
  memset(cl, 0, sizeof(*cl));
  if (expect_tok(p, T_LP, "'('") != 0) return -1;
  if (parse_ident_list(p, &cl->cols, &cl->n) != 0) {
    for (int i = 0; i < cl->n; i++) free(cl->cols[i]);
    free(cl->cols);
    cl->cols = NULL;
    cl->n = 0;
    return -1;
  }
  if (expect_tok(p, T_RP, "')'") != 0) {
    for (int i = 0; i < cl->n; i++) free(cl->cols[i]);
    free(cl->cols);
    cl->cols = NULL;
    cl->n = 0;
    return -1;
  }
  return 0;
}

static int parse_create_table(Parser *p, Node *n) {
  pdb_lex_next(&p->lx); /* CREATE */
  if (expect_kw(p, "table") != 0) return -1;
  if (kw_is(&p->lx.cur, "if")) {
    pdb_lex_next(&p->lx);
    if (expect_kw(p, "not") != 0 || expect_kw(p, "exists") != 0) return -1;
    n->flags |= 1;
  }
  n->sval = tok_name(p);
  if (!n->sval) return -1;
  if (expect_tok(p, T_LP, "'('") != 0) return -1;

  int pk_inline_seen = 0;
  for (;;) {
    /* table-level constraints */
    if (kw_is(&p->lx.cur, "primary")) {
      pdb_lex_next(&p->lx);
      if (expect_kw(p, "key") != 0) return -1;
      ColList cl;
      if (parse_col_list_parens(p, &cl) != 0) return -1;
      n->pk = (ColList *)calloc(1, sizeof(ColList));
      if (!n->pk) return fail_syn(p, "out of memory");
      *n->pk = cl;
      goto next_elem;
    }
    if (kw_is(&p->lx.cur, "unique")) {
      pdb_lex_next(&p->lx);
      ColList cl;
      if (parse_col_list_parens(p, &cl) != 0) return -1;
      ColList *nu = (ColList *)realloc(n->uniques, sizeof(ColList) *
                                       (size_t)(n->nuniques + 1));
      if (!nu) return fail_syn(p, "out of memory");
      n->uniques = nu;
      n->uniques[n->nuniques++] = cl;
      goto next_elem;
    }
    if (kw_is(&p->lx.cur, "foreign")) {
      pdb_lex_next(&p->lx);
      if (expect_kw(p, "key") != 0) return -1;
      ColList child;
      if (parse_col_list_parens(p, &child) != 0) return -1;
      if (child.n != 1) {
        for (int i = 0; i < child.n; i++) free(child.cols[i]);
        free(child.cols);
        return fail_syn(p, "single-column FOREIGN KEY only");
      }
      if (expect_kw(p, "references") != 0) {
        for (int i = 0; i < child.n; i++) free(child.cols[i]);
        free(child.cols);
        return -1;
      }
      char *rt = tok_name(p);
      if (!rt) {
        for (int i = 0; i < child.n; i++) free(child.cols[i]);
        free(child.cols);
        return -1;
      }
      ColList refs;
      if (parse_col_list_parens(p, &refs) != 0) {
        free(rt);
        for (int i = 0; i < child.n; i++) free(child.cols[i]);
        free(child.cols);
        return -1;
      }
      if (refs.n != 1) {
        free(rt);
        for (int i = 0; i < child.n; i++) free(child.cols[i]);
        free(child.cols);
        for (int i = 0; i < refs.n; i++) free(refs.cols[i]);
        free(refs.cols);
        return fail_syn(p, "single-column REFERENCES only");
      }
      FkDef *nf = (FkDef *)realloc(n->fks, sizeof(FkDef) * (size_t)(n->nfks + 1));
      if (!nf) return fail_syn(p, "out of memory");
      n->fks = nf;
      n->fks[n->nfks].child_col = child.cols[0];
      n->fks[n->nfks].ref_table = rt;
      n->fks[n->nfks].ref_col = refs.cols[0];
      n->nfks++;
      free(child.cols);
      free(refs.cols);
      goto next_elem;
    }

    /* column definition */
    ColDef cd;
    memset(&cd, 0, sizeof(cd));
    cd.pk_ord = -1;
    cd.name = tok_name(p);
    if (!cd.name) return -1;
    if (p->lx.cur.kind != T_IDENT) {
      free(cd.name);
      return fail_syn(p, "expected column type");
    }
    char tname[32];
    size_t tn = (size_t)p->lx.cur.len < 31 ? (size_t)p->lx.cur.len : 31;
    memcpy(tname, p->lx.cur.text, tn);
    tname[tn] = 0;
    pdb_lex_next(&p->lx);
    cd.type = type_from_kw(tname);
    if (cd.type == 0xFF) {
      free(cd.name);
      char buf[96];
      snprintf(buf, sizeof(buf), "unknown column type '%s'", tname);
      return fail_syn(p, buf);
    }

    /* column constraints */
    for (;;) {
      if (kw_is(&p->lx.cur, "not")) {
        pdb_lex_next(&p->lx);
        if (expect_kw(p, "null") != 0) { free(cd.name); return -1; }
        cd.flags |= PDB_F_NOTNULL;
        continue;
      }
      if (kw_is(&p->lx.cur, "null")) {
        pdb_lex_next(&p->lx); /* explicit NULL: default */
        continue;
      }
      if (kw_is(&p->lx.cur, "primary")) {
        pdb_lex_next(&p->lx);
        if (expect_kw(p, "key") != 0) { free(cd.name); return -1; }
        cd.flags |= PDB_F_PK;
        if (!n->pk) {
          n->pk = (ColList *)calloc(1, sizeof(ColList));
          if (!n->pk) { free(cd.name); return fail_syn(p, "out of memory"); }
        }
        /* record the column in the PK list in encounter order */
        {
          ColList *cl = n->pk;
          char **nc = (char **)realloc(cl->cols, sizeof(char *) *
                                       (size_t)(cl->n + 1));
          if (!nc) { free(cd.name); return fail_syn(p, "out of memory"); }
          cl->cols = nc;
          cl->cols[cl->n++] = pdb_strdup(cd.name);
          cd.pk_ord = cl->n - 1;
        }
        pk_inline_seen = 1;
        continue;
      }
      if (kw_is(&p->lx.cur, "unique")) {
        pdb_lex_next(&p->lx);
        cd.flags |= PDB_F_UNIQUE;
        continue;
      }
      if (kw_is(&p->lx.cur, "default")) {
        pdb_lex_next(&p->lx);
        cd.default_val = parse_primary(p); /* literal only */
        if (!cd.default_val) { free(cd.name); return -1; }
        if (cd.default_val->kind != N_INT && cd.default_val->kind != N_NUM &&
            cd.default_val->kind != N_TEXT && cd.default_val->kind != N_BOOL &&
            cd.default_val->kind != N_NULL) {
          free(cd.name);
          return fail_syn(p, "DEFAULT requires a literal value");
        }
        cd.has_default = 1;
        continue;
      }
      if (kw_is(&p->lx.cur, "references")) {
        pdb_lex_next(&p->lx);
        cd.ref_table = tok_name(p);
        if (!cd.ref_table) { free(cd.name); return -1; }
        if (expect_tok(p, T_LP, "'('") != 0) { free(cd.name); return -1; }
        cd.ref_col = tok_name(p);
        if (!cd.ref_col) { free(cd.name); return -1; }
        if (expect_tok(p, T_RP, "')'") != 0) { free(cd.name); return -1; }
        continue;
      }
      break;
    }
    ColDef *ncd = (ColDef *)realloc(n->cols, sizeof(ColDef) *
                                    (size_t)(n->ncols + 1));
    if (!ncd) { free(cd.name); return fail_syn(p, "out of memory"); }
    n->cols = ncd;
    n->cols[n->ncols++] = cd;

  next_elem:
    if (tok_is(&p->lx.cur, T_COMMA)) { pdb_lex_next(&p->lx); continue; }
    break;
  }
  if (expect_tok(p, T_RP, "')'") != 0) return -1;
  (void)pk_inline_seen;
  return 0;
}

static int parse_drop_table(Parser *p, Node *n) {
  pdb_lex_next(&p->lx); /* DROP */
  if (expect_kw(p, "table") != 0) return -1;
  if (kw_is(&p->lx.cur, "if")) {
    pdb_lex_next(&p->lx);
    if (expect_kw(p, "exists") != 0) return -1;
    n->flags |= 1;
  }
  n->sval = tok_name(p);
  if (!n->sval) return -1;
  return 0;
}

static int parse_create_index(Parser *p, Node *n) {
  pdb_lex_next(&p->lx); /* CREATE */
  if (accept_kw(p, "unique")) n->flags |= 2;
  if (expect_kw(p, "index") != 0) return -1;
  n->sval = tok_name(p); /* index name */
  if (!n->sval) return -1;
  if (expect_kw(p, "on") != 0) return -1;
  n->sval2 = tok_name(p); /* table */
  if (!n->sval2) return -1;
  ColList cl;
  if (parse_col_list_parens(p, &cl) != 0) return -1;
  n->names = cl.cols;
  n->nnames = cl.n;
  return 0;
}

static int parse_drop_index(Parser *p, Node *n) {
  pdb_lex_next(&p->lx); /* DROP */
  if (expect_kw(p, "index") != 0) return -1;
  if (kw_is(&p->lx.cur, "if")) {
    pdb_lex_next(&p->lx);
    if (expect_kw(p, "exists") != 0) return -1;
    n->flags |= 1;
  }
  n->sval = tok_name(p);
  if (!n->sval) return -1;
  return 0;
}

/* ---- top-level -------------------------------------------------------------- */

static int parse_statement(Parser *p, Node **out) {
  Token *t = &p->lx.cur;
  if (t->kind != T_IDENT)
    return fail_syn(p, "expected statement");
  NodeKind k;
  if (kw_is(t, "select")) k = S_SELECT;
  else if (kw_is(t, "insert")) k = S_INSERT;
  else if (kw_is(t, "update")) k = S_UPDATE;
  else if (kw_is(t, "delete")) k = S_DELETE;
  else if (kw_is(t, "begin")) k = S_BEGIN;
  else if (kw_is(t, "commit")) k = S_COMMIT;
  else if (kw_is(t, "rollback")) k = S_ROLLBACK;
  else if (kw_is(t, "vacuum")) k = S_VACUUM;
  else if (kw_is(t, "create")) {
    /* CREATE DATABASE / CREATE TABLE / CREATE [UNIQUE] INDEX */
    Lexer save = p->lx;
    pdb_lex_next(&p->lx);
    if (kw_is(&p->lx.cur, "database")) k = S_CREATE_DB;
    else if (kw_is(&p->lx.cur, "table")) k = S_CREATE_TABLE;
    else if (kw_is(&p->lx.cur, "unique") || kw_is(&p->lx.cur, "index"))
      k = S_CREATE_INDEX;
    else {
      lexer_restore(&p->lx, &save);
      return fail_syn(p, "expected DATABASE, TABLE or INDEX after CREATE");
    }
    lexer_restore(&p->lx, &save);
  } else if (kw_is(t, "drop")) {
    Lexer save = p->lx;
    pdb_lex_next(&p->lx);
    if (kw_is(&p->lx.cur, "table")) k = S_DROP_TABLE;
    else if (kw_is(&p->lx.cur, "index")) k = S_DROP_INDEX;
    else {
      lexer_restore(&p->lx, &save);
      return fail_syn(p, "expected TABLE or INDEX after DROP");
    }
    lexer_restore(&p->lx, &save);
  } else {
    return fail_syn(p, "unknown statement");
  }

  Node *n = node_new(p, k, t->line);
  if (!n) return -1;

  switch (k) {
    case S_SELECT:
      if (parse_select(p, n) != 0) return -1;
      break;
    case S_INSERT:
      if (parse_insert(p, n) != 0) return -1;
      break;
    case S_UPDATE:
      if (parse_update(p, n) != 0) return -1;
      break;
    case S_DELETE:
      if (parse_delete(p, n) != 0) return -1;
      break;
    case S_CREATE_TABLE:
      if (parse_create_table(p, n) != 0) return -1;
      break;
    case S_DROP_TABLE:
      if (parse_drop_table(p, n) != 0) return -1;
      break;
    case S_CREATE_INDEX:
      if (parse_create_index(p, n) != 0) return -1;
      break;
    case S_DROP_INDEX:
      if (parse_drop_index(p, n) != 0) return -1;
      break;
    case S_BEGIN:
      pdb_lex_next(&p->lx);
      accept_kw(p, "transaction");
      accept_kw(p, "work");
      break;
    case S_COMMIT:
      pdb_lex_next(&p->lx);
      accept_kw(p, "transaction");
      accept_kw(p, "work");
      break;
    case S_ROLLBACK:
      pdb_lex_next(&p->lx);
      accept_kw(p, "transaction");
      accept_kw(p, "work");
      break;
    case S_VACUUM:
      pdb_lex_next(&p->lx);
      break;
    case S_CREATE_DB: {
      pdb_lex_next(&p->lx); /* CREATE */
      pdb_lex_next(&p->lx); /* DATABASE */
      n->sval = tok_name(p);
      if (!n->sval) return -1;
      break;
    }
    default:
      return fail_syn(p, "internal: unhandled statement");
  }
  *out = n;
  return 0;
}

int pdb_sql_parse(const char *sql, Node ***stmts, int *count,
                  pdb_error *err) {
  Parser p;
  memset(&p, 0, sizeof(p));
  p.err = err;
  pdb_vec_init(&p.nodes);
  pdb_lex_init(&p.lx, sql, err);

  Node **list = NULL;
  int n = 0;
  int rc = 0;
  for (;;) {
    while (tok_is(&p.lx.cur, T_SEMI)) pdb_lex_next(&p.lx);
    if (tok_is(&p.lx.cur, T_EOF)) break;
    Node *st = NULL;
    if (parse_statement(&p, &st) != 0) { rc = -1; break; }
    Node **nl = (Node **)realloc(list, sizeof(Node *) * (size_t)(n + 1));
    if (!nl) { pdb_err_set(err, PDB_ERR_IO, "out of memory"); rc = -1; break; }
    list = nl;
    list[n++] = st;
    if (p.failed) { rc = -1; break; }
  }
  if (rc == 0 && n == 0) {
    pdb_err_set(err, PDB_ERR_SYNTAX, "empty statement");
    rc = -1;
  }

  if (rc != 0) {
    /* free everything allocated during parsing */
    for (int i = 0; i < p.nodes.len; i++) {
      Node *nd = (Node *)p.nodes.items[i];
      free(nd->sval);
      free(nd->sval2);
      free(nd->alias);
      free(nd->kids);
      free(nd->srcs);
      free(nd->sets);
      free(nd->cols);
      free(nd->names);
      free(nd->exprs);
      free(nd->rows);
      free(nd->groups);
      free(nd->order_desc);
      if (nd->pk) {
        for (int j = 0; j < nd->pk->n; j++) free(nd->pk->cols[j]);
        free(nd->pk->cols);
        free(nd->pk);
      }
      if (nd->uniques) {
        for (int j = 0; j < nd->nuniques; j++) {
          for (int k = 0; k < nd->uniques[j].n; k++)
            free(nd->uniques[j].cols[k]);
          free(nd->uniques[j].cols);
        }
        free(nd->uniques);
      }
      if (nd->fks) {
        for (int j = 0; j < nd->nfks; j++) {
          free(nd->fks[j].child_col);
          free(nd->fks[j].ref_table);
          free(nd->fks[j].ref_col);
        }
        free(nd->fks);
      }
      free(nd);
    }
    free(list);
    pdb_vec_free(&p.nodes);
    *stmts = NULL;
    *count = 0;
    return -1;
  }

  pdb_vec_free(&p.nodes); /* containers only; nodes live in `list` */
  *stmts = list;
  *count = n;
  return 0;
}

static void node_free_tree(Node *n) {
  if (!n) return;
  for (int i = 0; i < n->nkids; i++) node_free_tree(n->kids[i]);
  /* statement child expressions */
  if (n->exprs)
    for (int i = 0; i < n->nexprs; i++) node_free_tree(n->exprs[i]);
  if (n->rows)
    for (int i = 0; i < n->nrows; i++) node_free_tree(n->rows[i]);
  if (n->groups)
    for (int i = 0; i < n->ngroups; i++) node_free_tree(n->groups[i]);
  for (int i = 0; i < n->nsrcs; i++) {
    node_free_tree(n->srcs[i].on);
    free(n->srcs[i].table);
    free(n->srcs[i].alias);
  }
  for (int i = 0; i < n->nsets; i++) node_free_tree(n->sets[i].val);
  for (int i = 0; i < n->ncols; i++)
    node_free_tree(n->cols[i].default_val);
  node_free_tree(n->where);
  node_free_tree(n->having);
  node_free_tree(n->limit);
  node_free_tree(n->offset);

  free(n->sval);
  free(n->sval2);
  free(n->alias);
  free(n->kids);
  free(n->srcs);
  if (n->sets) {
    for (int i = 0; i < n->nsets; i++) free(n->sets[i].col);
    free(n->sets);
  }
  if (n->cols) {
    for (int i = 0; i < n->ncols; i++) {
      free(n->cols[i].name);
      free(n->cols[i].ref_table);
      free(n->cols[i].ref_col);
    }
    free(n->cols);
  }
  if (n->names) {
    for (int i = 0; i < n->nnames; i++) free(n->names[i]);
    free(n->names);
  }
  free(n->exprs);
  free(n->rows);
  free(n->groups);
  free(n->order_desc);
  if (n->pk) {
    for (int j = 0; j < n->pk->n; j++) free(n->pk->cols[j]);
    free(n->pk->cols);
    free(n->pk);
  }
  if (n->uniques) {
    for (int j = 0; j < n->nuniques; j++) {
      for (int k = 0; k < n->uniques[j].n; k++)
        free(n->uniques[j].cols[k]);
      free(n->uniques[j].cols);
    }
    free(n->uniques);
  }
  if (n->fks) {
    for (int j = 0; j < n->nfks; j++) {
      free(n->fks[j].child_col);
      free(n->fks[j].ref_table);
      free(n->fks[j].ref_col);
    }
    free(n->fks);
  }
  free(n);
}

void pdb_node_free_tree(Node *n) { node_free_tree(n); }

void pdb_ast_free(Node **stmts, int count) {
  if (!stmts) return;
  for (int i = 0; i < count; i++) node_free_tree(stmts[i]);
  free(stmts);
}

int pdb_stmt_kind(const Node *s) {
  switch (s->kind) {
    case S_SELECT: return PDB_ST_SELECT;
    case S_INSERT: case S_UPDATE: case S_DELETE: return PDB_ST_MODIFY;
    case S_CREATE_TABLE: case S_DROP_TABLE: case S_CREATE_INDEX:
    case S_DROP_INDEX: case S_VACUUM: case S_CREATE_DB: return PDB_ST_DDL;
    case S_BEGIN: case S_COMMIT: case S_ROLLBACK: return PDB_ST_TX;
    default: return PDB_ST_OTHER;
  }
}

Node *pdb_node_new(NodeKind k) {
  Node *n = (Node *)calloc(1, sizeof(Node));
  if (n) n->kind = k;
  return n;
}
