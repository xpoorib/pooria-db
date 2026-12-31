/* Standalone target for mutational fuzzing of open, WAL recovery and verify. */
#include "../src/database/pdb.h"
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
int main(int argc,char **argv){
 if(argc!=3)return 2;
 if(!strcmp(argv[1],"seed")){
  pdb_error e={0};pdb_db *d=pdb_create(argv[2],1024,&e);if(!d)return 3;
  if(pdb_exec(d,"CREATE TABLE t (id Int PRIMARY KEY, v Text); INSERT INTO t VALUES (1, 'before');",&e))return 4;
  pdb_close(d);pid_t p=fork();if(p<0)return 5;
  if(!p){pdb_error ce={0};pdb_db *x=pdb_open(argv[2],PDB_OPEN_READ|PDB_OPEN_WRITE,&ce);if(!x||pdb_exec(x,"INSERT INTO t VALUES (2, 'committed');",&ce))_exit(6);_exit(0);}
  int s;if(waitpid(p,&s,0)!=p||!WIFEXITED(s)||WEXITSTATUS(s))return 7;return 0;
 }
 if(strcmp(argv[1],"run"))return 2;
 pdb_error e={0};pdb_db *d=pdb_open(argv[2],PDB_OPEN_READ|PDB_OPEN_WRITE,&e);
 if(d){pdb_result r={0};if(!pdb_query(d,"SELECT * FROM t;",&r,&e))pdb_result_free(&r);(void)pdb_verify(d,&e);pdb_close(d);}return 0;
}
