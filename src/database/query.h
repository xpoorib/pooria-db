#ifndef PDB_QUERY_H
#define PDB_QUERY_H
/* SQL AST shared by the lexer, parser and executor. */

#include "internal.h"

typedef struct Node Node;

typedef enum {
  /* expressions */
  N_INT = 1,
  N_NUM,
  N_TEXT,
  N_BOOL,
  N_NULL,
  N_PARAM,          /* ? placeholder; ival = position (0-based)     */
  N_STAR,           /* *  or  t.*  (sval = table alias or NULL)     */
  N_COL,            /* [table.]column  (resolved: tbl_idx, col_idx) */
  N_UNARY,          /* op: OP_NEG | OP_NOT                          */
  N_BINARY,         /* op: arithmetic / comparison / AND / OR       */
  N_ISNULL,         /* expr IS [NOT] NULL   bval = negated          */
  N_LIKE,           /* expr [NOT] LIKE pat  bval = negated          */
  N_IN,             /* expr [NOT] IN (list) bval = negated          */
  N_BETWEEN,        /* expr [NOT] BETWEEN a AND b  bval = negated   */
  N_FUNC,           /* scalar or aggregate; sval = name (upper)     */
  N_AGGR,           /* rewritten aggregate reference; ival = slot   */
  /* statements */
  S_SELECT,
  S_INSERT,
  S_UPDATE,
  S_DELETE,
  S_CREATE_TABLE,
  S_DROP_TABLE,
  S_CREATE_INDEX,
  S_DROP_INDEX,
  S_BEGIN,
  S_COMMIT,
  S_ROLLBACK,
  S_VACUUM,
  S_CREATE_DB
} NodeKind;

/* binary / unary operator codes */
enum {
  OP_ADD = 1, OP_SUB, OP_MUL, OP_DIV, OP_MOD,
  OP_EQ, OP_NE, OP_LT, OP_LE, OP_GT, OP_GE,
  OP_AND, OP_OR, OP_NEG, OP_NOT
};

typedef struct {
  char *table;        /* source table name            */
  char *alias;        /* AS alias (may be NULL)       */
  Node *on;           /* join condition (NULL for FROM items) */
  int left;           /* LEFT JOIN?                    */
  int is_join;        /* 0 = plain FROM item, 1 = join */
} SrcRef;

typedef struct {
  char *col;          /* SET target / returned column  */
  Node *val;          /* expression                    */
} SetItem;

typedef struct {
  char *name;         /* column name                   */
  uint8_t type;       /* pdb_type                      */
  uint8_t flags;      /* PDB_F_*                       */
  int pk_ord;         /* -1 or ordinal in PK           */
  int has_default;
  Node *default_val;  /* literal expression            */
  /* inline REFERENCES */
  char *ref_table;
  char *ref_col;
} ColDef;

typedef struct {
  char **cols;
  int n;
} ColList;

typedef struct {
  char *child_col;
  char *ref_table;
  char *ref_col;
} FkDef;

struct Node {
  NodeKind kind;
  int line;
  /* expression payload */
  int op;                    /* operator code                */
  int64_t ival;              /* N_INT / N_PARAM index        */
  double nval;
  char *sval;                /* text / name                  */
  char *sval2;               /* secondary name (t.* qualifier,
                              *   function arg name, alias)  */
  int bval;                  /* booleans (negation flags…)   */
  uint8_t type_hint;         /* literal / declared type      */
  int tbl_idx, col_idx;      /* resolved N_COL position      */
  char *alias;               /* projection / source alias    */
  Node **kids;
  int nkids;

  /* statement payload */
  int flags;                 /* IF EXISTS / IF NOT EXISTS / UNIQUE /
                              * DISTINCT / is_not             */
  SrcRef *srcs; int nsrcs;   /* FROM + JOIN sources           */
  SetItem *sets; int nsets;  /* UPDATE SET list               */
  ColDef *cols; int ncols;   /* CREATE TABLE columns          */
  ColList *pk; ColList *uniques; int nuniques;
  FkDef *fks; int nfks;
  char **names; int nnames;  /* INSERT column list / GROUP BY /
                              * ORDER BY names / index cols   */
  Node **exprs; int nexprs;  /* projections / VALUES / SET exprs */
  Node **rows;               /* INSERT: flat values, nrows = nvals per row */
  int nrows, ncols_per_row;
  Node *where, *having, *limit, *offset;
  Node **groups; int ngroups;
  int *order_desc;           /* ORDER BY directions            */
  int distinct;
};

/* Parse `sql` into a malloc'd array of statements. Returns 0 on success.
 * On failure returns -1 and err is set (message includes line info). */
int pdb_sql_parse(const char *sql, Node ***stmts, int *count,
                  pdb_error *err);
void pdb_ast_free(Node **stmts, int count);

/* statement classification (PDB_ST_*) */
int pdb_stmt_kind(const Node *s);

/* allocate a bare AST node (executor-side rewrites) */
Node *pdb_node_new(NodeKind k);
/* free one node and its expression subtree (not statement containers) */
void pdb_node_free_tree(Node *n);

/* ---- runtime evaluation (query.c) --------------------------------------- */

typedef struct {
  pdb_table *t;         /* bound table (NULL for synthetic sources)  */
  pdb_value *row;       /* current row (t->ncols values) or NULL     */
  char *alias;          /* source alias / table name (borrowed)      */
} PdbBinding;

typedef struct {
  pdb_db *db;
  PdbBinding *binds;
  int nbinds;
  const pdb_value *params;   /* SQL ? values (may be NULL)           */
  int nparams;
  pdb_value *aggvals;        /* computed aggregate results            */
  int naggvals;
} PdbEvalCtx;

/* Evaluate `e` into *out (owned text on success). 0 / -1. */
int pdb_eval(PdbEvalCtx *ctx, Node *e, pdb_value *out, pdb_error *err);

/* Total order across value types; *ok = 0 when incomparable. */
int pdb_value_cmp(const pdb_value *a, const pdb_value *b, int *ok);

/* SQL LIKE with % and _ wildcards (byte-oriented). */
int pdb_like_match(const char *pat, int plen, const char *s, int slen);

/* Does the expression contain any column reference? */
int pdb_expr_has_col(const Node *e);
/* Is this an aggregate function node? (name in agg set) */
int pdb_is_agg_func(const Node *e);

#endif /* PDB_QUERY_H */
