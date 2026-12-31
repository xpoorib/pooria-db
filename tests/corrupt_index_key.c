#include "../src/database/internal.h"
#include <stdio.h>
int main(void){uint8_t a[]={4,0x7f,0xff,0xff,0xff};uint8_t b[]={4,0,0,0,0};uint8_t type=PDB_T_TEXT;(void)pdb_key_cmp(a,sizeof(a),b,sizeof(b),&type,1);puts("corruption: oversized index key length compared without integer overflow");return 0;}
