#ifndef PDB_SQL_LEXER_H
#define PDB_SQL_LEXER_H
/* SQL lexer interface (used by sql_parser.c). */

#include "query.h"

typedef enum {
  T_EOF = 0,
  T_IDENT,
  T_INT,
  T_NUM,
  T_STRING,
  T_PARAM,      /* ? */
  T_COMMA,
  T_LP,
  T_RP,
  T_DOT,
  T_STAR,
  T_SEMI,
  T_PLUS,
  T_MINUS,
  T_SLASH,
  T_PERCENT,
  T_EQ,         /* =   */
  T_NE,         /* != <>  */
  T_LT,
  T_LE,
  T_GT,
  T_GE,
  T_ERROR
} TokKind;

typedef struct {
  TokKind kind;
  int line;
  int64_t ival;
  double nval;
  const char *text;   /* for T_IDENT: borrowed (text..text+len);
                       * for T_STRING: owned heap copy (NUL-terminated) */
  int len;
  int owns_text;
} Token;

typedef struct {
  const char *src;
  size_t pos;
  int line;
  Token cur;
  pdb_error *err;
  int failed;
} Lexer;

void pdb_lex_init(Lexer *lx, const char *sql, pdb_error *err);
void pdb_lex_next(Lexer *lx);      /* advance; fills lx->cur */
void pdb_token_free(Token *t);

#endif /* PDB_SQL_LEXER_H */
