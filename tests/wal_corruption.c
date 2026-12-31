#include "../src/database/pdb.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"FAIL line %d: %s (%s)\n",__LINE__,#x,e.msg); goto fail; } } while (0)
int main(void) {
 char path[]="/tmp/pdb-wal-corrupt-XXXXXX",wal[128]; int fd=mkstemp(path); if(fd<0)return 1; close(fd); unlink(path); snprintf(wal,sizeof(wal),"%s-wal",path);
 pdb_error e={0}; pdb_db *db=pdb_create(path,4096,&e); CHECK(db); CHECK(!pdb_exec(db,"CREATE TABLE t (id Int PRIMARY KEY);",&e)); pdb_close(db); db=NULL;
 pid_t pid=fork(); CHECK(pid>=0); if(!pid) { pdb_error ce={0}; pdb_db *d=pdb_open(path,PDB_OPEN_READ|PDB_OPEN_WRITE,&ce); if(!d||pdb_exec(d,"INSERT INTO t VALUES (1);",&ce))_exit(1); _exit(0); }
 int status; CHECK(waitpid(pid,&status,0)==pid && WIFEXITED(status) && !WEXITSTATUS(status));
 struct stat st,after; CHECK(!stat(wal,&st)); CHECK(st.st_size>32); fd=open(wal,O_RDWR); CHECK(fd>=0);
 unsigned char c; CHECK(pread(fd,&c,1,st.st_size-1)==1); c^=0x80; CHECK(pwrite(fd,&c,1,st.st_size-1)==1); close(fd);
 db=pdb_open(path,PDB_OPEN_READ|PDB_OPEN_WRITE,&e); CHECK(!db && e.code==PDB_ERR_CORRUPT); CHECK(!stat(wal,&after) && after.st_size==st.st_size);
 CHECK(truncate(wal,10)==0); db=pdb_open(path,PDB_OPEN_READ|PDB_OPEN_WRITE,&e);
 CHECK(!db && e.code==PDB_ERR_CORRUPT); CHECK(!stat(wal,&after) && after.st_size==10);
 unlink(path); unlink(wal); puts("WAL corruption: damaged frame and truncated header rejected; WAL preserved"); return 0;
fail: if(db)pdb_close(db); unlink(path); unlink(wal); return 1;
}
