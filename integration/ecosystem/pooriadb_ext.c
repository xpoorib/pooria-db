/* PooriaDB native extension for the POORIA ecosystem source-level API. */
#include "pooria.h"
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "pdb.h"
#include <pthread.h>

typedef struct DbHandle { VM *owner; int64_t id; pdb_db *db; struct DbHandle *next; } DbHandle;
static DbHandle *db_handles;
static int64_t db_next_id = 1;
static pthread_mutex_t db_handles_lock = PTHREAD_MUTEX_INITIALIZER;

/* Shutdown hook closes remaining handles for this VM. */
static void por_db_close_all(VM *vm) {
  pthread_mutex_lock(&db_handles_lock);
  DbHandle **p = &db_handles;
  while (*p) {
    if ((*p)->owner == vm) { DbHandle *h = *p; *p = h->next; pdb_close(h->db); free(h); }
    else p = &(*p)->next;
  }
  pthread_mutex_unlock(&db_handles_lock);
}
static pdb_db *por_db_get(VM *vm, Value v) {
  if (v.tag != VAL_INT) { por_throw_msg(vm, "database", "invalid database handle"); return NULL; }
  pthread_mutex_lock(&db_handles_lock);
  DbHandle *h = db_handles;
  while (h && (h->owner != vm || h->id != v.i)) h = h->next;
  pdb_db *db = h ? h->db : NULL;
  pthread_mutex_unlock(&db_handles_lock);
  if (!db) por_throw_msg(vm, "database", "closed or invalid database handle");
  return db;
}
static int por_db_string(VM *vm, Value v, const char **out) {
  if (!is_obj(v, OBJ_STR)) { por_throw_msg(vm, "database", "expected text"); return -1; }
  Str *s = (Str *)v.o;
  if (memchr(s->bytes, 0, (size_t)s->len)) { por_throw_msg(vm, "database", "embedded NUL in path or SQL"); return -1; }
  *out = s->bytes; return 0;
}
static Value n_pooriadb_open(VM *vm, Value *a, int n) {
  (void)n; const char *path; pdb_error e = {0};
  if (por_db_string(vm, a[0], &path)) return val_nil();
  pdb_db *db = pdb_open(path, PDB_OPEN_READ | PDB_OPEN_WRITE | PDB_OPEN_CREATE, &e);
  if (!db) { por_throw_msg(vm, "database", "%s", e.msg); return val_nil(); }
  /* Register a single shutdown hook per VM; the current API silently drops
     hooks when full, so check capacity before accepting a resource. */
  int hook = 0;
  for (int i=0; i<vm->n_shutdown_fns; i++)
    if (vm->shutdown_fns[i] == por_db_close_all) hook = 1;
  if (!hook) {
    if (vm->n_shutdown_fns >= (int)(sizeof(vm->shutdown_fns)/sizeof(vm->shutdown_fns[0]))) {
      pdb_close(db); por_throw_msg(vm, "database", "no VM shutdown hook capacity"); return val_nil();
    }
    por_on_shutdown(vm, por_db_close_all);
  }
  DbHandle *h = malloc(sizeof(*h));
  if (!h) { pdb_close(db); por_throw_msg(vm, "database", "out of memory"); return val_nil(); }
  pthread_mutex_lock(&db_handles_lock);
  if (db_next_id == INT64_MAX) { pthread_mutex_unlock(&db_handles_lock); free(h); pdb_close(db); por_throw_msg(vm, "database", "handle limit reached"); return val_nil(); }
  h->owner=vm; h->id=db_next_id++; h->db=db; h->next=db_handles; db_handles=h;
  pthread_mutex_unlock(&db_handles_lock); return val_int(h->id);
}
static Value n_pooriadb_close(VM *vm, Value *a, int n) {
  (void)n;
  if (a[0].tag != VAL_INT) { por_throw_msg(vm,"database","invalid database handle"); return val_nil(); }
  pthread_mutex_lock(&db_handles_lock); DbHandle **p=&db_handles;
  while (*p && ((*p)->owner != vm || (*p)->id != a[0].i)) p=&(*p)->next;
  if (!*p) { pthread_mutex_unlock(&db_handles_lock); por_throw_msg(vm,"database","closed or invalid database handle"); return val_nil(); }
  DbHandle *h=*p; *p=h->next; pthread_mutex_unlock(&db_handles_lock); pdb_close(h->db); free(h); return val_nil();
}
static int por_db_params(VM *vm, Value arg, pdb_value **values, int *count) {
  if (!is_obj(arg, OBJ_LIST)) { por_throw_msg(vm,"database","parameters must be a list"); return -1; }
  List *list=(List *)arg.o; *count=list->len; *values=calloc((size_t)(list->len ? list->len : 1), sizeof(**values));
  if (!*values) { por_throw_msg(vm,"database","out of memory"); return -1; }
  for (int i=0;i<list->len;i++) {
    Value v=list->items[i];
    switch(v.tag) {
      case VAL_NIL: (*values)[i]=pdb_nil(); break;
      case VAL_BOOL: (*values)[i]=pdb_bool(v.b); break;
      case VAL_INT: (*values)[i]=pdb_int(v.i); break;
      case VAL_NUM: (*values)[i]=pdb_num(v.n); break;
      case VAL_OBJ: if (is_obj(v,OBJ_STR)) { Str *s=(Str *)v.o; (*values)[i]=pdb_text_borrowed(s->bytes,s->len); break; } /* fall through */
      default: free(*values); *values=NULL; por_throw_msg(vm,"database","unsupported parameter type at index %d",i); return -1;
    }
  }
  return 0;
}
static Value n_pooriadb_query(VM *vm, Value *a, int n) {
  (void)n; pdb_db *db=por_db_get(vm,a[0]); const char *sql; pdb_value *params=NULL; int count=0;
  if (!db || por_db_string(vm,a[1],&sql) || por_db_params(vm,a[2],&params,&count)) return val_nil();
  pdb_result r={0}; pdb_error e={0}; int rc=pdb_query_params(db,sql,params,count,&r,&e); free(params);
  if (rc) { por_throw_msg(vm,"database","%s",e.msg); return val_nil(); }
  List *rows=list_new(vm,r.nrows); vm_push(vm,val_obj(rows));
  for (int i=0;i<r.nrows;i++) {
    List *row=list_new(vm,r.ncols); vm_push(vm,val_obj(row));
    for (int j=0;j<r.ncols;j++) {
      pdb_value *v=&r.cells[i*r.ncols+j]; Value out=val_nil();
      switch(v->type) {
        case PDB_T_NIL: break; case PDB_T_BOOL: out=val_bool(v->v.b); break;
        case PDB_T_INT: out=val_int(v->v.i); break; case PDB_T_NUM: out=val_num(v->v.n); break;
        case PDB_T_TEXT: out=val_obj(str_new(vm,v->v.t.data,v->v.t.len)); break;
      }
      list_push_value(vm,row,out);
    }
    list_push_value(vm,rows,val_obj(row)); vm_pop(vm);
  }
  pdb_result_free(&r); vm_pop(vm); return val_obj(rows);
}

int por_ext_pooriadb_register(int abi) {
  if (abi != POR_EXT_ABI) return -1;
  int rc = 0;
  rc |= por_register("pooriadb_open", n_pooriadb_open, 1);
  rc |= por_register("pooriadb_close", n_pooriadb_close, 1);
  rc |= por_register("pooriadb_query", n_pooriadb_query, 3);
  return rc;
}
