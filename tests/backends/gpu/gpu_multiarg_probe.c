#include "cfabric.h"
#include "cf_gpu_probe.h"
#include <stdio.h>
#include <stdlib.h>
/* Probe: poly_mac(2,3,4,5) should return 52. */
int main(int c,char**v){FILE*f=fopen(v[1],"rb");fseek(f,0,SEEK_END);long n=ftell(f);fseek(f,0,SEEK_SET);char*s=malloc(n+1);fread(s,1,n,f);s[n]=0;fclose(f);uint64_t a[256]={0};a[0]=2;a[1]=3;a[2]=4;a[3]=5;int rc=gpu_probe_launch(s,a,256,NULL,0,1,1);printf("%d %llu %s\n",rc,(unsigned long long)a[255],cf_last_error());return 0;}
