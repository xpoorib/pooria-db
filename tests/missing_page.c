#include "../src/database/internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/stat.h>
#define CHECK(x) do {if(!(x)){fprintf(stderr,"line %d: %s (%s)\n",__LINE__,#x,e.msg);goto fail;}}while(0)
int main(void){char path[]="/tmp/pdb-missing-XXXXXX",wal[128];int fd=mkstemp(path);if(fd<0)return 1;close(fd);unlink(path);snprintf(wal,sizeof(wal),"%s-wal",path);pdb_error e={0};pdb_db *db=pdb_create(path,1024,&e);CHECK(db);CHECK(!pdb_exec(db,"CREATE TABLE t (id Int PRIMARY KEY); INSERT INTO t VALUES (1);",&e));pdb_close(db);db=NULL;struct stat st;CHECK(!stat(path,&st)&&st.st_size>=2048);CHECK(!truncate(path,st.st_size-1024));db=pdb_open(path,PDB_OPEN_READ|PDB_OPEN_WRITE,&e);CHECK(!db&&e.code==PDB_ERR_CORRUPT);unlink(path);unlink(wal);puts("corruption: missing full page rejected");return 0;
fail:if(db)pdb_close(db);unlink(path);unlink(wal);return 1;}
