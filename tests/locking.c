#include "../src/database/pdb.h"
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/wait.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"FAIL %s:%d %s (%s)\n",__FILE__,__LINE__,#x,e.msg); return 1; } } while (0)
int main(void) {
  char path[]="/tmp/pdb-lock-XXXXXX", wal[128]; int f=mkstemp(path); if (f<0) return 1; close(f); unlink(path);
  pdb_error e={0}; pdb_db *a=pdb_create(path,0,&e); CHECK(a);
  pdb_db *b=pdb_open(path,PDB_OPEN_READ,&e); CHECK(!b && e.code==PDB_ERR_BUSY);
  b=pdb_open(path,PDB_OPEN_READ|PDB_OPEN_WRITE,&e); CHECK(!b && e.code==PDB_ERR_BUSY);
  pid_t pid=fork(); CHECK(pid>=0);
  if (!pid) { pdb_error child={0}; pdb_db *d=pdb_open(path,PDB_OPEN_READ|PDB_OPEN_WRITE,&child); if(d) {pdb_close(d); _exit(1);} _exit(child.code==PDB_ERR_BUSY?0:1); }
  int status; CHECK(waitpid(pid,&status,0)==pid && WIFEXITED(status) && WEXITSTATUS(status)==0);
  pdb_close(a); b=pdb_open(path,PDB_OPEN_READ,&e); CHECK(b);
  a=pdb_open(path,PDB_OPEN_READ,&e); CHECK(!a && e.code==PDB_ERR_BUSY);
  pdb_close(b); unlink(path); snprintf(wal,sizeof(wal),"%s-wal",path); unlink(wal);
  puts("locking: concurrent handles and child process rejected; reopen succeeds"); return 0;
}
