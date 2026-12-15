/* sql_lexer.c — SQL tokenizer.
 *
 * Tokens: identifiers (case preserved), numbers, 'string literals'
 * (with '' escapes), ? parameters, punctuation and operators.
 * Comments: `--` to end of line. Keywords are recognized by the parser
 * via case-insensitive comparison against the token text.
 */

#include "sql_lexer.h"

#include <ctype.h>

void pdb_token_free(Token *t) {
  if (t->owns_text && t->text) free((void *)t->text);
  t->text = NULL;
  t->owns_text = 0;
}

static void tok_err(Lexer *lx, const char *msg) {
  if (!lx->failed) {
    pdb_err_set(lx->err, PDB_ERR_SYNTAX, "line %d: %s", lx->line, msg);
    lx->failed = 1;
  }
  lx->cur.kind = T_ERROR;
  lx->cur.line = lx->line;
}

void pdb_lex_init(Lexer *lx, const char *sql, pdb_error *err) {
  lx->src = sql ? sql : "";
  lx->pos = 0;
  lx->line = 1;
  lx->err = err;
  lx->failed = 0;
  memset(&lx->cur, 0, sizeof(lx->cur));
  pdb_lex_next(lx);
}

static int is_ident_start(char c) {
  return isalpha((unsigned char)c) || c == '_';
}
static int is_ident_cont(char c) {
  return isalnum((unsigned char)c) || c == '_';
}

void pdb_lex_next(Lexer *lx) {
  pdb_token_free(&lx->cur);
  memset(&lx->cur, 0, sizeof(lx->cur));
  lx->cur.line = lx->line;

  const char *s = lx->src;
  /* skip whitespace and comments */
  for (;;) {
    char c = s[lx->pos];
    if (c == '\n') { lx->line++; lx->pos++; continue; }
    if (c == ' ' || c == '\t' || c == '\r') { lx->pos++; continue; }
    if (c == '-' && s[lx->pos + 1] == '-') {
      while (s[lx->pos] && s[lx->pos] != '\n') lx->pos++;
      continue;
    }
    break;
  }

  char c = s[lx->pos];
  if (c == 0) { lx->cur.kind = T_EOF; return; }

  if (is_ident_start(c)) {
    size_t start = lx->pos;
    while (is_ident_cont(s[lx->pos])) lx->pos++;
    lx->cur.kind = T_IDENT;
    lx->cur.text = s + start;
    lx->cur.len = (int)(lx->pos - start);
    return;
  }

  if (isdigit((unsigned char)c) ||
      (c == '.' && isdigit((unsigned char)s[lx->pos + 1]))) {
    size_t start = lx->pos;
    int is_float = 0;
    if (c == '0' && (s[lx->pos + 1] == 'x' || s[lx->pos + 1] == 'X')) {
      lx->pos += 2;
      while (isxdigit((unsigned char)s[lx->pos])) lx->pos++;
      char buf[64];
      size_t n = lx->pos - start;
      if (n >= sizeof(buf)) { tok_err(lx, "hex literal too long"); return; }
      memcpy(buf, s + start, n);
      buf[n] = 0;
      lx->cur.kind = T_INT;
      lx->cur.ival = (int64_t)strtoll(buf, NULL, 16);
      return;
    }
    while (isdigit((unsigned char)s[lx->pos])) lx->pos++;
    if (s[lx->pos] == '.' && isdigit((unsigned char)s[lx->pos + 1])) {
      is_float = 1;
      lx->pos++;
      while (isdigit((unsigned char)s[lx->pos])) lx->pos++;
    }
    if (s[lx->pos] == 'e' || s[lx->pos] == 'E') {
      size_t save = lx->pos;
      lx->pos++;
      if (s[lx->pos] == '+' || s[lx->pos] == '-') lx->pos++;
      if (isdigit((unsigned char)s[lx->pos])) {
        is_float = 1;
        while (isdigit((unsigned char)s[lx->pos])) lx->pos++;
      } else {
        lx->pos = save;
      }
    }
    char buf[128];
    size_t n = lx->pos - start;
    if (n >= sizeof(buf)) { tok_err(lx, "number literal too long"); return; }
    memcpy(buf, s + start, n);
    buf[n] = 0;
    if (is_float) {
      lx->cur.kind = T_NUM;
      lx->cur.nval = strtod(buf, NULL);
    } else {
      lx->cur.kind = T_INT;
      lx->cur.ival = (int64_t)strtoll(buf, NULL, 10);
    }
    return;
  }

  if (c == '\'') {
    lx->pos++;
    size_t cap = 32, n = 0;
    char *out = (char *)malloc(cap);
    if (!out) { tok_err(lx, "out of memory"); return; }
    for (;;) {
      char ch = s[lx->pos];
      if (ch == 0) {
        free(out);
        tok_err(lx, "unterminated string literal");
        return;
      }
      if (ch == '\n') lx->line++;
      if (ch == '\'') {
        if (s[lx->pos + 1] == '\'') {
          /* escaped quote */
          if (n + 1 >= cap) {
            cap *= 2;
            char *no = (char *)realloc(out, cap);
            if (!no) { free(out); tok_err(lx, "out of memory"); return; }
            out = no;
          }
          out[n++] = '\'';
          lx->pos += 2;
          continue;
        }
        lx->pos++;
        break;
      }
      if (n + 1 >= cap) {
        cap *= 2;
        char *no = (char *)realloc(out, cap);
        if (!no) { free(out); tok_err(lx, "out of memory"); return; }
        out = no;
      }
      out[n++] = ch;
      lx->pos++;
    }
    out[n] = 0;
    lx->cur.kind = T_STRING;
    lx->cur.text = out;
    lx->cur.len = (int)n;
    lx->cur.owns_text = 1;
    return;
  }

  /* operators / punctuation */
  lx->pos++;
  switch (c) {
    case ',': lx->cur.kind = T_COMMA; return;
    case '(': lx->cur.kind = T_LP; return;
    case ')': lx->cur.kind = T_RP; return;
    case '.': lx->cur.kind = T_DOT; return;
    case '*': lx->cur.kind = T_STAR; return;
    case ';': lx->cur.kind = T_SEMI; return;
    case '+': lx->cur.kind = T_PLUS; return;
    case '-': lx->cur.kind = T_MINUS; return;
    case '/': lx->cur.kind = T_SLASH; return;
    case '%': lx->cur.kind = T_PERCENT; return;
    case '?': lx->cur.kind = T_PARAM; return;
    case '=': lx->cur.kind = T_EQ; return;
    case '!':
      if (s[lx->pos] == '=') { lx->pos++; lx->cur.kind = T_NE; return; }
      tok_err(lx, "unexpected '!'");
      return;
    case '<':
      if (s[lx->pos] == '=') { lx->pos++; lx->cur.kind = T_LE; return; }
      if (s[lx->pos] == '>') { lx->pos++; lx->cur.kind = T_NE; return; }
      lx->cur.kind = T_LT;
      return;
    case '>':
      if (s[lx->pos] == '=') { lx->pos++; lx->cur.kind = T_GE; return; }
      lx->cur.kind = T_GT;
      return;
    default:
      lx->pos--;
      tok_err(lx, "unexpected character");
      return;
  }
}
