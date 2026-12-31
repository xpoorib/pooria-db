#include "../src/database/pdb.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#define CHECK(x) do { if(!(x)){fprintf(stderr,"FAIL %s:%d %s (%s)\n",__FILE__,__LINE__,#x,e.msg); return 1;} } while(0)
int main(void) {
  char path[]="/tmp/pdb-corrupt-XXXXXX", wal[128]; int fd=mkstemp(path); if(fd<0)return 1; close(fd); unlink(path);
  snprintf(wal,sizeof(wal),"%s-wal",path); pdb_error e={0};
  pdb_db *db=pdb_create(path,4096,&e); CHECK(db); pdb_close(db); unlink(wal);
  fd=open(path,O_RDWR); CHECK(fd>=0); unsigned char byte; CHECK(pread(fd,&byte,1,40)==1); byte^=1; CHECK(pwrite(fd,&byte,1,40)==1); close(fd);
  db=pdb_open(path,PDB_OPEN_READ|PDB_OPEN_WRITE,&e); CHECK(!db && e.code==PDB_ERR_CORRUPT);
  fd=open(path,O_RDWR); CHECK(fd>=0); CHECK(ftruncate(fd,10)==0); close(fd);
  db=pdb_open(path,PDB_OPEN_READ|PDB_OPEN_WRITE,&e); CHECK(!db && e.code==PDB_ERR_CORRUPT);
  unlink(path); unlink(wal); puts("corruption: bad header checksum and truncation rejected"); return 0;
}
