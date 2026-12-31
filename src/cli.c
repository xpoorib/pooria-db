/* cli.c — the `pdb` command-line tool: create / open / query / tables /
 * inspect / verify / backup / version / shell / serve / user admin.
 */

#include "pdb.h"
#include "internal.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- output helpers ------------------------------------------------------- */

static void print_error(const pdb_error *e) {
  fprintf(stderr, "error: %s\n", e->msg[0] ? e->msg : pdb_strerror(e->code));
}

static void print_result(const pdb_result *r) {
  if (r->ncols == 0) {
    if (r->nrows == 0) printf("ok\n");
    return;
  }
  /* widths */
  int *w = (int *)calloc((size_t)r->ncols, sizeof(int));
  if (!w) return;
  for (int c = 0; c < r->ncols; c++) {
    w[c] = (int)strlen(r->colnames[c] ? r->colnames[c] : "");
  }
  int ncells = r->nrows * r->ncols;
  char **cells = (char **)calloc((size_t)(ncells > 0 ? ncells : 1),
                                 sizeof(char *));
  if (!cells) { free(w); return; }
  for (int i = 0; i < r->nrows * r->ncols; i++) {
    const pdb_value *v = &r->cells[i];
    char buf[256];
    switch (v->type) {
      case PDB_T_NIL: snprintf(buf, sizeof(buf), "NULL"); break;
      case PDB_T_BOOL: snprintf(buf, sizeof(buf), "%s", v->v.b ? "true" : "false"); break;
      case PDB_T_INT: snprintf(buf, sizeof(buf), "%lld", (long long)v->v.i); break;
      case PDB_T_NUM: snprintf(buf, sizeof(buf), "%g", v->v.n); break;
      case PDB_T_TEXT:
        snprintf(buf, sizeof(buf), "%.*s",
                 v->v.t.len > 200 ? 200 : v->v.t.len,
                 v->v.t.data ? v->v.t.data : "");
        break;
      default: snprintf(buf, sizeof(buf), "?");
    }
    cells[i] = pdb_strdup(buf);
    int c = i % r->ncols;
    int len = (int)strlen(cells[i]);
    if (len > w[c]) w[c] = len;
  }
  /* header */
  for (int c = 0; c < r->ncols; c++) {
    printf("%-*s%s", w[c], r->colnames[c] ? r->colnames[c] : "",
           c + 1 < r->ncols ? "  " : "\n");
  }
  for (int c = 0; c < r->ncols; c++)
    printf("%-*s%s", w[c], "", c + 1 < r->ncols ? "  " : "\n");
  for (int rr = 0; rr < r->nrows; rr++) {
    for (int c = 0; c < r->ncols; c++) {
      printf("%-*s%s", w[c], cells[rr * r->ncols + c],
             c + 1 < r->ncols ? "  " : "\n");
    }
  }
  printf("(%d row%s)\n", r->nrows, r->nrows == 1 ? "" : "s");
  for (int i = 0; i < r->nrows * r->ncols; i++) free(cells[i]);
  free(cells);
  free(w);
}

static int run_sql(pdb_db *db, const char *sql) {
  pdb_error err;
  pdb_err_clear(&err);
  pdb_result r;
  int rc = pdb_query(db, sql, &r, &err);
  if (rc != 0) {
    print_error(&err);
    return 1;
  }
  print_result(&r);
  pdb_result_free(&r);
  return 0;
}

static pdb_db *open_db(const char *path, int write, pdb_error *err) {
  int flags = PDB_OPEN_READ | (write ? PDB_OPEN_WRITE : 0);
  return pdb_open(path, flags, err);
}

/* ---- commands ----------------------------------------------------------------- */

static int cmd_create(int argc, char **argv) {
  if (argc < 3) {
    fprintf(stderr, "usage: pdb create <file> [page_size]\n");
    return 2;
  }
  unsigned ps = argc > 3 ? (unsigned)atoi(argv[3]) : 0;
  pdb_error err;
  pdb_err_clear(&err);
  pdb_db *db = pdb_create(argv[2], ps, &err);
  if (!db) { print_error(&err); return 1; }
  printf("created %s\n", argv[2]);
  pdb_close(db);
  return 0;
}

static int cmd_query(int argc, char **argv) {
  if (argc < 4) {
    fprintf(stderr, "usage: pdb query <file> <sql>\n");
    return 2;
  }
  pdb_error err;
  pdb_err_clear(&err);
  pdb_db *db = open_db(argv[2], 0, &err);
  if (!db) { print_error(&err); return 1; }
  int rc = run_sql(db, argv[3]);
  pdb_close(db);
  return rc;
}

static int cmd_exec(int argc, char **argv) {
  if (argc < 4) {
    fprintf(stderr, "usage: pdb exec <file> <sql>\n");
    return 2;
  }
  pdb_error err;
  pdb_err_clear(&err);
  pdb_db *db = open_db(argv[2], 1, &err);
  if (!db) { print_error(&err); return 1; }
  int rc = run_sql(db, argv[3]);
  pdb_close(db);
  return rc;
}

static int cmd_tables(int argc, char **argv) {
  if (argc < 3) {
    fprintf(stderr, "usage: pdb tables <file>\n");
    return 2;
  }
  pdb_error err;
  pdb_err_clear(&err);
  pdb_db *db = open_db(argv[2], 0, &err);
  if (!db) { print_error(&err); return 1; }
  char **names = NULL;
  int n = 0;
  if (pdb_table_names(db, &names, &n, &err) != 0) {
    print_error(&err);
    pdb_close(db);
    return 1;
  }
  for (int i = 0; i < n; i++) printf("%s\n", names[i]);
  if (n == 0) printf("(no tables)\n");
  pdb_free_names(names, n);
  pdb_close(db);
  return 0;
}

static int cmd_inspect(int argc, char **argv) {
  if (argc < 3) {
    fprintf(stderr, "usage: pdb inspect <file> [table]\n");
    return 2;
  }
  pdb_error err;
  pdb_err_clear(&err);
  pdb_db *db = open_db(argv[2], 0, &err);
  if (!db) { print_error(&err); return 1; }

  if (argc >= 4) {
    /* schema of one table */
    pdb_result r;
    if (pdb_columns(db, argv[3], &r, &err) != 0) {
      print_error(&err);
      pdb_close(db);
      return 1;
    }
    print_result(&r);
    pdb_result_free(&r);
    char sql[512];
    snprintf(sql, sizeof(sql), "SELECT COUNT(*) AS rows FROM %s;", argv[3]);
    run_sql(db, sql);
    pdb_close(db);
    return 0;
  }

  /* file overview */
  printf("file:    %s\n", argv[2]);
  printf("version: %s (format %d)\n", pdb_version(), PDB_FORMAT_VERSION);
  char **names = NULL;
  int n = 0;
  if (pdb_table_names(db, &names, &n, &err) == 0) {
    printf("tables:  %d\n", n);
    for (int i = 0; i < n; i++) {
      printf("  - %s\n", names[i]);
      pdb_result r;
      if (pdb_columns(db, names[i], &r, &err) == 0) {
        for (int rr = 0; rr < r.nrows; rr++) {
          printf("      ");
          for (int k = 0; k < r.ncols; k++) {
            const pdb_value *v = &r.cells[rr * r.ncols + k];
            if (v->type == PDB_T_TEXT)
              printf("%s ", v->v.t.data ? v->v.t.data : "");
            else if (v->type == PDB_T_INT)
              printf("%lld ", (long long)v->v.i);
            else if (v->type == PDB_T_NIL) printf("- ");
            else if (v->type == PDB_T_BOOL) printf("%s ", v->v.b ? "y" : "n");
          }
          printf("\n");
        }
        pdb_result_free(&r);
      }
    }
    pdb_free_names(names, n);
  }
  printf("users:   %d\n", pdb_catalog_count_users(db));
  pdb_close(db);
  return 0;
}

static int cmd_verify(int argc, char **argv) {
  if (argc < 3 || argc > 4 || (argc == 4 && strcmp(argv[3], "--read-only") != 0)) {
    fprintf(stderr, "usage: pdb verify <file> [--read-only]\n");
    return 2;
  }
  pdb_error err;
  pdb_err_clear(&err);
  pdb_db *db = open_db(argv[2], argc != 4, &err);
  if (!db) { print_error(&err); return 1; }
  if (pdb_verify(db, &err) != 0) {
    print_error(&err);
    pdb_close(db);
    return 1;
  }
  printf("OK: %s passed implemented integrity checks\n", argv[2]);
  pdb_close(db);
  return 0;
}

static int cmd_backup(int argc, char **argv) {
  if (argc < 4) {
    fprintf(stderr, "usage: pdb backup <src> <dst>\n");
    return 2;
  }
  pdb_error err;
  pdb_err_clear(&err);
  if (pdb_backup(argv[2], argv[3], &err) != 0) {
    print_error(&err);
    return 1;
  }
  printf("backed up %s -> %s\n", argv[2], argv[3]);
  return 0;
}

static int cmd_shell(int argc, char **argv, const char *file, int write) {
  (void)argc;
  (void)argv;
  pdb_error err;
  pdb_err_clear(&err);
  pdb_db *db = open_db(file, write, &err);
  if (!db) { print_error(&err); return 1; }
  printf("PooriaDB %s — %s (%s). Statements end with ';'. .help for help.\n",
         pdb_version(), file, write ? "read-write" : "read-only");
  char line[4096];
  char sql[65536];
  sql[0] = 0;
  for (;;) {
    printf(sql[0] ? "   ...> " : "pdb> ");
    fflush(stdout);
    if (!fgets(line, sizeof(line), stdin)) break;
    /* trim */
    char *p = line;
    while (*p && isspace((unsigned char)*p)) p++;
    if (!*p) continue;
    if (strncmp(p, ".quit", 5) == 0 || strncmp(p, ".exit", 5) == 0) break;
    if (strncmp(p, ".help", 5) == 0) {
      printf("  .tables        list tables\n"
             "  .schema <t>    describe table\n"
             "  .verify        run integrity checks\n"
             "  .dump <sql>    run a query\n"
             "  .quit          exit\n"
             "  or type SQL ending with ';'\n");
      continue;
    }
    if (strncmp(p, ".tables", 7) == 0) {
      char **names = NULL;
      int n = 0;
      if (pdb_table_names(db, &names, &n, &err) == 0) {
        for (int i = 0; i < n; i++) printf("%s\n", names[i]);
        pdb_free_names(names, n);
      } else print_error(&err);
      continue;
    }
    if (strncmp(p, ".schema", 7) == 0) {
      char t[256];
      if (sscanf(p + 7, "%255s", t) == 1) {
        pdb_result r;
        if (pdb_columns(db, t, &r, &err) == 0) {
          print_result(&r);
          pdb_result_free(&r);
        } else print_error(&err);
      } else fprintf(stderr, "usage: .schema <table>\n");
      continue;
    }
    if (strncmp(p, ".verify", 7) == 0) {
      if (pdb_verify(db, &err) == 0) printf("OK\n");
      else print_error(&err);
      continue;
    }
    if (strncmp(p, ".dump ", 6) == 0) {
      run_sql(db, p + 6);
      continue;
    }
    /* accumulate SQL until ';' */
    if (strlen(sql) + strlen(line) >= sizeof(sql) - 1) {
      fprintf(stderr, "statement too long\n");
      sql[0] = 0;
      continue;
    }
    strcat(sql, line);
    /* complete? (naive: ';' at end of any line) */
    char *semi = strrchr(sql, ';');
    if (semi && (semi[1] == 0 || isspace((unsigned char)semi[1]))) {
      run_sql(db, sql);
      sql[0] = 0;
    }
  }
  pdb_close(db);
  printf("\n");
  return 0;
}

static int cmd_serve(int argc, char **argv) {
  const char *file = NULL, *host = "127.0.0.1";
  int port = 7321;
  for (int i = 2; i < argc; i++) {
    if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) port = atoi(argv[++i]);
    else if (strcmp(argv[i], "--host") == 0 && i + 1 < argc) host = argv[++i];
    else if (argv[i][0] != '-') file = argv[i];
  }
  if (!file) {
    fprintf(stderr, "usage: pdb serve <file> [--host H] [--port N]\n");
    return 2;
  }
  pdb_error err;
  pdb_err_clear(&err);
  pdb_db *db = open_db(file, 1, &err);
  if (!db) { print_error(&err); return 1; }
  pdb_server *srv = pdb_server_create(db, host, port, &err);
  if (!srv) { print_error(&err); pdb_close(db); return 1; }
  printf("PooriaDB %s serving %s on %s:%d — Ctrl-C to stop\n",
         pdb_version(), file, host, port);
  int rc = pdb_server_run(srv, &err);
  if (rc != 0) print_error(&err);
  pdb_server_destroy(srv);
  pdb_close(db);
  return rc == 0 ? 0 : 1;
}

static int cmd_user(int argc, char **argv) {
  /* pdb user add|remove <file> <name> [pass role] */
  if (argc < 4 || (strcmp(argv[2], "list") != 0 && argc < 5)) {
    fprintf(stderr,
            "usage: pdb user add <file> <name> <pass> <read|write|admin>\n"
            "       pdb user remove <file> <name>\n"
            "       pdb user list <file>\n");
    return 2;
  }
  const char *op = argv[2], *file = argv[3], *name = argc > 4 ? argv[4] : NULL;
  pdb_error err;
  pdb_err_clear(&err);
  pdb_db *db = open_db(file, 1, &err);
  if (!db) { print_error(&err); return 1; }
  int rc = 0;
  if (strcmp(op, "add") == 0) {
    if (argc < 7) {
      fprintf(stderr, "usage: pdb user add <file> <name> <pass> <role>\n");
      rc = 2;
    } else {
      int role = 0;
      if (strcmp(argv[6], "read") == 0) role = PDB_ROLE_READ;
      else if (strcmp(argv[6], "write") == 0) role = PDB_ROLE_WRITE;
      else if (strcmp(argv[6], "admin") == 0) role = PDB_ROLE_ADMIN;
      if (pdb_user_add(db, name, argv[5], role, &err) != 0) {
        print_error(&err);
        rc = 1;
      } else {
        printf("user '%s' added (%s)\n", name, argv[6]);
      }
    }
  } else if (strcmp(op, "remove") == 0) {
    if (pdb_user_remove(db, name, &err) != 0) {
      print_error(&err);
      rc = 1;
    } else {
      printf("user '%s' removed\n", name);
    }
  } else if (strcmp(op, "list") == 0) {
    int n = pdb_catalog_count_users(db);
    pdb_result r;
    if (pdb_user_list(db, &r, &err) != 0) {
      print_error(&err);
      rc = 1;
    } else {
      print_result(&r);
      pdb_result_free(&r);
    }
    (void)n;
  } else {
    fprintf(stderr, "unknown user command '%s'\n", op);
    rc = 2;
  }
  pdb_close(db);
  return rc;
}

static int cmd_open(int argc, char **argv) {
  if (argc < 3) {
    fprintf(stderr, "usage: pdb open <file> [sql...]\n");
    return 2;
  }
  if (argc == 3) return cmd_shell(argc, argv, argv[2], 1);
  /* join remaining args as SQL */
  size_t total = 0;
  for (int i = 3; i < argc; i++) total += strlen(argv[i]) + 1;
  char *sql = (char *)malloc(total + 1);
  if (!sql) return 1;
  sql[0] = 0;
  for (int i = 3; i < argc; i++) {
    strcat(sql, argv[i]);
    if (i + 1 < argc) strcat(sql, " ");
  }
  pdb_error err;
  pdb_err_clear(&err);
  pdb_db *db = open_db(argv[2], 1, &err);
  if (!db) { print_error(&err); free(sql); return 1; }
  int rc = run_sql(db, sql);
  free(sql);
  pdb_close(db);
  return rc;
}

int main(int argc, char **argv) {
  if (argc < 2) {
    fprintf(stderr,
      "PooriaDB %s — native database engine\n"
      "usage: pdb <command> [args]\n\n"
      "  create <file> [page_size]        create a new database\n"
      "  open <file> [sql...]             open (shell when no sql)\n"
      "  shell <file>                     interactive shell\n"
      "  query <file> <sql>               run a read-only statement\n"
      "  exec <file> <sql>                run a writable statement\n"
      "  tables <file>                    list tables\n"
      "  inspect <file> [table]           file overview / table schema\n"
      "  verify <file>                    integrity checks\n"
      "  backup <src> <dst>               consistent snapshot copy\n"
      "  serve <file> [--host H] [--port N]  start TCP server\n"
      "  user add|remove|list ...         manage users (auth)\n"
      "  version                          print version\n",
      pdb_version());
    return 2;
  }
  if (strcmp(argv[1], "version") == 0 || strcmp(argv[1], "--version") == 0) {
    printf("pdb %s\n", pdb_version());
    return 0;
  }
  if (strcmp(argv[1], "create") == 0) return cmd_create(argc, argv);
  if (strcmp(argv[1], "open") == 0) return cmd_open(argc, argv);
  if (strcmp(argv[1], "shell") == 0) {
    if (argc < 3) { fprintf(stderr, "usage: pdb shell <file>\n"); return 2; }
    return cmd_shell(argc, argv, argv[2], 1);
  }
  if (strcmp(argv[1], "query") == 0) return cmd_query(argc, argv);
  if (strcmp(argv[1], "exec") == 0) return cmd_exec(argc, argv);
  if (strcmp(argv[1], "tables") == 0) return cmd_tables(argc, argv);
  if (strcmp(argv[1], "inspect") == 0) return cmd_inspect(argc, argv);
  if (strcmp(argv[1], "verify") == 0) return cmd_verify(argc, argv);
  if (strcmp(argv[1], "backup") == 0) return cmd_backup(argc, argv);
  if (strcmp(argv[1], "serve") == 0) return cmd_serve(argc, argv);
  if (strcmp(argv[1], "user") == 0) return cmd_user(argc, argv);
  fprintf(stderr, "unknown command '%s' (try --help via no args)\n", argv[1]);
  return 2;
}
