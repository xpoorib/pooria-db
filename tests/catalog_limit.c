/* Construct a large catalog internally to exercise catalog page accounting. */
#include "../src/database/internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#define CHECK(x) do{if(!(x)){fprintf(stderr,"line %d: %s (%s)\n",__LINE__,#x,e.msg);goto fail;}}while(0)
int main(void){char path[]="/tmp/pdb-catalog-XXXXXX",wal[128];int fd=mkstemp(path);if(fd<0)return 1;close(fd);unlink(path);snprintf(wal,sizeof(wal),"%s-wal",path);pdb_error e={0};pdb_db *db=pdb_create(path,1024,&e);CHECK(db);CHECK(!pdb_begin(db,&e));
 db->cat.tables=calloc(5,sizeof(*db->cat.tables));CHECK(db->cat.tables);db->cat.cap_tables=5;
 for(int i=0;i<5;i++){pdb_table *t=calloc(1,sizeof(*t));CHECK(t);t->name=malloc(65501);CHECK(t->name);memset(t->name,'a'+i,65500);t->name[65500]=0;db->cat.tables[db->cat.ntables++]=t;}
 db->cat_dirty=1;CHECK(!pdb_commit(db,&e));CHECK(!pdb_in_transaction(db));CHECK(!pdb_verify(db,&e));pdb_close(db);db=NULL;db=pdb_open(path,PDB_OPEN_READ|PDB_OPEN_WRITE,&e);CHECK(db);CHECK(!pdb_verify(db,&e));pdb_close(db);unlink(path);unlink(wal);puts("catalog: over 256 catalog pages committed without memory corruption");return 0;
fail:if(db)pdb_close(db);unlink(path);unlink(wal);return 1;}
