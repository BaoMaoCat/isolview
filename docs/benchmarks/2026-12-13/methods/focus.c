#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>
#define BASE "/data/local/tmp/ivbm_01a26d08"
#define W BASE "/work"
#define F W "/data"
#define M W "/miss"
#define CHECK(x) do{if((x)<0){perror(#x);exit(2);}}while(0)
static char buf[1048576],data[1048576];
static int fd=-1;
static volatile unsigned sink;
static int64_t t[5000];
static int64_t now(void){struct timespec v;clock_gettime(CLOCK_MONOTONIC,&v);return v.tv_sec*1000000000LL+v.tv_nsec;}
static int cmp(const void*a,const void*b){int64_t x=*(const int64_t*)a,y=*(const int64_t*)b;return (x>y)-(x<y);}
static int finish(int h,int r){int e=errno;if(close(h)<0 && r>=0)return -1;errno=e;return r;}
enum op {CLOCK,STAT,STATFS,ACCESS,READ,LINK,ATTR,DIR,MAP,PREAD,PWRITE,SYNC,CREATE,MK,REN,APPEND,SETX,GETX,NEG,NEGOPEN,BIG,MAPSEQ};
static int run(int op,const char*p,int size){
 struct stat st;struct statfs sf;int h,r;unsigned char *m;
 switch(op){
 case CLOCK:return 0;
 case STAT:return stat(p,&st);
 case STATFS:return statfs(p,&sf);
 case ACCESS:return access(p,R_OK);
 case READ:case DIR:
 h=open(p,O_RDONLY|O_NONBLOCK|(op==DIR?O_DIRECTORY:0));if(h<0)return -1;
 r=op==DIR?syscall(SYS_getdents64,h,buf,size):read(h,buf,size);
 return finish(h,r);
 case LINK:return readlink(p,buf,4096);
 case ATTR:return getxattr(p,"security.selinux",buf,512);
 case MAP:case MAPSEQ:
 m=mmap(NULL,size,PROT_READ,MAP_PRIVATE,fd,0);if(m==MAP_FAILED)return -1;
 for(int j=0;j<size;j+=4096)sink+=m[j];
 if(munmap(m,size)<0)return -1;
 return size;
 case PREAD:return pread(fd,buf,size,0);
 case PWRITE:return pwrite(fd,data,size,0);
 case SYNC:r=pwrite(fd,data,size,0);if(r!=size)return r;return fsync(fd)<0?-1:r;
 case CREATE:case BIG:
 h=open(p,O_WRONLY|O_CREAT|O_EXCL,0600);if(h<0)return -1;
 r=finish(h,write(h,data,size));CHECK(unlink(p));return r;
 case MK:if(mkdir(p,0700)<0)return -1;return rmdir(p);
 case REN:if(rename(p,W "/b")<0)return -1;return rename(W "/b",p);
 case APPEND:return write(fd,data,size);
 case SETX:return setxattr(p,"user.ivbench","abc",3,0);
 case GETX:return getxattr(p,"user.ivbench",buf,64);
 case NEG:return stat(p,&st);
 case NEGOPEN:h=open(p,O_RDONLY);return h<0?-1:finish(h,0);
 }return -1;
}
static void bench(const char*tag,int op,const char*p,int size,int n){
 int warm=n>500?50:5, err=0, bad=0, lo=2147483647,hi=-1;int64_t sum=0;
 for(int i=-warm;i<n;i++){
 int64_t a=now(); int v=run(op,p,size);int64_t b=now();int e=v<0?errno:0;
 if(i<0)continue;
 if(e){bad++;if(!err)err=e;else if(err!=e)err=-1;}
 if(v<lo)lo=v;if(v>hi)hi=v;
 t[i]=b-a;sum+=t[i];}
 qsort(t,n,sizeof(*t),cmp);
 printf("%s,%d,%d,%d,%d,%d,%lld,%lld,%lld,%lld\n",tag,n,bad,err,lo,hi,(long long)t[n/2],(long long)t[n*95/100],(long long)t[n*99/100],(long long)(sum/n));
}
int main(int argc,char**argv){
 if(argc!=3)return 1;
 int view=atoi(argv[1]);struct stat st;
 if(view){int ns=open("/proc/15772/ns/mnt",O_RDONLY);CHECK(ns);CHECK(fstat(ns,&st));if(st.st_ino!=4026536970UL)return 3;CHECK(setns(ns,CLONE_NEWNS));close(ns);}
 cpu_set_t mask;CPU_ZERO(&mask);CPU_SET(4,&mask);CHECK(sched_setaffinity(0,sizeof(mask),&mask));
 int visible=stat(BASE "/probe",&st)==0;
 if(visible==view || (!visible && errno!=ENOENT)){fprintf(stderr,"unexpected host marker visibility=%d errno=%d view=%d\n",visible,errno,view);return 4;}
 if(view && !strcmp(argv[2],"init")){CHECK(mkdir(BASE,0700));}
 if(!strcmp(argv[2],"init")){
 CHECK(mkdir(W,0700));int h=open(view?W "/isolated":W "/host",O_CREAT|O_EXCL|O_WRONLY,0600);CHECK(h);CHECK(close(h));}
 if(stat(view?W "/host":W "/isolated",&st)==0 || errno!=ENOENT){fprintf(stderr,"cross marker visible\n");return 5;}
 CHECK(stat(view?W "/isolated":W "/host",&st));
 fprintf(stderr,"view=%d CPU=%d own_marker=1 other_marker=0\n",view,sched_getcpu());
 if(!strcmp(argv[2],"init")||!strcmp(argv[2],"verify"))return 0;
 if(!strcmp(argv[2],"clean")){CHECK(unlink(view?W "/isolated":W "/host"));CHECK(rmdir(W));if(view)CHECK(rmdir(BASE));return 0;}
 for(size_t i=0;i<sizeof(data);i++)data[i]=(i*31+i/251)%251;
 memset(buf,42,sizeof(buf));
 char path[256];int64_t until=now()+250000000;
 while(now()<until){for(int j=0;j<500;j++)sink=sink*13+7;}
 for(int i=0;i<10;i++){
 for(int j=0;j<3;j++){
 int mode=(i+j)%3;
 for(int k=0;k<300;k++){
 snprintf(path,sizeof(path),W "/f%d_%04d",mode,mode==0?0:mode==1?k%32:i*300+k);
 int64_t a=now();int result=run(CREATE,path,4096);int64_t b=now();
 if(result!=4096){perror("create cycle");return 9;}t[k]=b-a;}
 qsort(t,300,sizeof(*t),cmp);
 printf("%d,%d,%d,%lld,%lld,%lld\n",view,i+1,mode,(long long)t[150],(long long)t[285],(long long)t[297]);
 }
 }
 bench("fresh_again",CREATE,W "/newname",4096,300);
 bench("reuse_again",CREATE,W "/f0_0000",4096,300);
 return 0;
}
