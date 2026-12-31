#include "../src/database/pdb.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#define CHECK(x) do{if(!(x)){fprintf(stderr,"line %d: %s (%s)\n",__LINE__,#x,e.msg);goto fail;}}while(0)
static int run(const char *p){pid_t x=fork();if(x<0)return -1;if(!x){execl("build/pdb","pdb","verify",p,"--read-only",(char*)NULL);_exit(127);}int s;return waitpid(x,&s,0)==x&&WIFEXITED(s)?WEXITSTATUS(s):-1;}
static unsigned char *readall(const char *p,size_t *n){FILE *f=fopen(p,"rb");if(!f)return NULL;if(fseek(f,0,SEEK_END)||(*n=(size_t)ftell(f),fseek(f,0,SEEK_SET))){fclose(f);return NULL;}unsigned char *b=malloc(*n?*n:1);if(!b||fread(b,1,*n,f)!=*n){free(b);fclose(f);return NULL;}fclose(f);return b;}
int main(void){char path[]="/tmp/pdb-rocheck-XXXXXX",wal[128];int fd=mkstemp(path);if(fd<0)return 1;close(fd);unlink(path);snprintf(wal,sizeof(wal),"%s-wal",path);pdb_error e={0};pdb_db *db=pdb_create(path,4096,&e);unsigned char *a=NULL,*b=NULL,*c=NULL,*d=NULL;CHECK(db);CHECK(!pdb_exec(db,"CREATE TABLE t (id Int PRIMARY KEY);",&e));pdb_close(db);db=NULL;pid_t pid=fork();CHECK(pid>=0);if(!pid){pdb_error ce={0};pdb_db *x=pdb_open(path,PDB_OPEN_READ|PDB_OPEN_WRITE,&ce);if(!x||pdb_exec(x,"INSERT INTO t VALUES (1);",&ce))_exit(1);_exit(0);}int st;CHECK(waitpid(pid,&st,0)==pid&&WIFEXITED(st)&&!WEXITSTATUS(st));size_t na,nb,nc,nd;a=readall(path,&na);b=readall(wal,&nb);CHECK(a&&b);CHECK(run(path)!=0);c=readall(path,&nc);d=readall(wal,&nd);CHECK(c&&d&&na==nc&&nb==nd&&!memcmp(a,c,na)&&!memcmp(b,d,nb));free(a);a=NULL;free(b);b=NULL;free(c);c=NULL;free(d);d=NULL;
 db=pdb_open(path,PDB_OPEN_READ|PDB_OPEN_WRITE,&e);CHECK(db);pdb_close(db);db=NULL;a=readall(path,&na);b=readall(wal,&nb);CHECK(a&&b);CHECK(run(path)==0);c=readall(path,&nc);d=readall(wal,&nd);CHECK(c&&d&&na==nc&&nb==nd&&!memcmp(a,c,na)&&!memcmp(b,d,nb));free(a);free(b);free(c);free(d);unlink(path);unlink(wal);puts("read-only verification: no file changes; pending WAL rejected");return 0;
fail:if(db)pdb_close(db);free(a);free(b);free(c);free(d);unlink(path);unlink(wal);return 1;}
