#include "../src/database/pdb.h"
#include <arpa/inet.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <unistd.h>
int main(void) {
  int fd=socket(AF_INET,SOCK_STREAM,0); if(fd<0) return 1;
  struct sockaddr_in a={0}; a.sin_family=AF_INET; a.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
  if(bind(fd,(struct sockaddr*)&a,sizeof(a)) || listen(fd,1)) return 1;
  socklen_t n=sizeof(a); if(getsockname(fd,(struct sockaddr*)&a,&n)) return 1;
  pdb_error e={0}; pdb_client *c=pdb_client_connect("127.0.0.1",ntohs(a.sin_port),&e);
  if(!c) { fprintf(stderr,"connect: %s\n",e.msg); return 1; }
  int peer=accept(fd,NULL,NULL); if(peer<0) return 1;
  if(pdb_client_auth(c,"test","secret",&e)==0 || e.code!=PDB_ERR_PERM) {
    fprintf(stderr,"authentication was not rejected\n"); return 1;
  }
  fd_set fds; FD_ZERO(&fds); FD_SET(peer,&fds); struct timeval timeout={0,200000};
  if(select(peer+1,&fds,NULL,NULL,&timeout)!=0) {
    fprintf(stderr,"unexpected bytes sent during authentication\n"); return 1;
  }
  pdb_client_close(c); close(peer); close(fd);
  puts("network: client authentication sends no credentials"); return 0;
}
