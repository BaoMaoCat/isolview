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
enum op {CLOCK,STAT,STATFS,ACCESS,READ,LINK,ATTR,DIR,MAP,PREAD,PWRITE,SYNC,CREATE,MK,REN,APPEND,SETX,GETX,NEG,NEGOPEN,BIG,MAPSEQ,OPEN,SEQ,RANDOM4,MIX};
static int run(int op,const char*p,int size){
 struct stat st;struct statfs sf;int h,r;unsigned char *m;
 switch(op){
 case OPEN:h=open(p,O_RDONLY);return h<0?-1:finish(h,0);
 case SEQ:for(int j=0;j<256;j++){r=pread(fd,buf,4096,j*4096);if(r!=4096)return r;}return 1048576;
 case RANDOM4:{static unsigned idx=19;idx=idx*1664525u+1013904223u;return pread(fd,buf,4096,(idx>>24)*4096);}
 case MIX:if(stat(p,&st)<0)return -1;
 h=open(p,O_RDONLY);if(h<0)return -1;
 r=finish(h,read(h,buf,4096));if(r!=4096)return r;
 h=open(W "/tmpfile",O_CREAT|O_EXCL|O_WRONLY,0600);if(h<0)return -1;
 r=finish(h,write(h,data,4096));CHECK(rename(W "/tmpfile",W "/saved"));CHECK(unlink(W "/saved"));return r;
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
 fd=open(F,O_RDWR|O_CREAT|O_EXCL,0600);CHECK(fd);
 if(write(fd,data,sizeof(data))!=sizeof(data)){perror("seed");return 6;}
 CHECK(fsync(fd));
 char path[128];
 CHECK(mkdir(W "/many",0700));
 for(int j=0;j<64;j++){snprintf(path,sizeof(path),W "/many/k%03d",j);int q=open(path,O_CREAT|O_EXCL|O_WRONLY,0600);CHECK(q);CHECK(close(q));}
 int64_t until=now()+250000000;
 while(now()<until){for(int j=0;j<500;j++)sink=sink*13+7;}
 bench("timer",CLOCK,"",0,3000);
 bench("system_stat",STAT,"/system/framework/am.jar",0,2000);
 bench("system_access",ACCESS,"/system/framework/am.jar",0,2000);
 bench("system_read4K",READ,"/system/framework/am.jar",4096,2000);
 bench("system_read64K",READ,"/system/etc/NOTICE.xml.gz",65536,1000);
 bench("system_attr",ATTR,"/system/framework/am.jar",0,1500);
 bench("system_dir",DIR,"/system",32768,1000);
 bench("sys_dir",DIR,"/sys/devices/system/cpu",32768,1000);
 bench("proc_stat",STAT,"/proc/version",0,1500);
 bench("proc_read",READ,"/proc/version",4096,1000);
 bench("proc_live",READ,"/proc/uptime",4096,1000);
 bench("deep_stat",STAT,"/sys/devices/system/cpu/cpu0/cpuidle/state0/usage",0,1500);
 bench("deep_read",READ,"/sys/devices/system/cpu/cpu0/cpuidle/state0/usage",4096,1000);
 bench("sys_link",LINK,"/sys/class/power_supply/battery",0,1500);
 bench("data_statfs",STATFS,"/data",0,1000);
 bench("storage_stat",STAT,"/storage",0,1500);
 bench("data_stat",STAT,F,0,2000);
 bench("data_read4K",READ,F,4096,1500);
 bench("data_dir64",DIR,W "/many",32768,1000);
 bench("data_open",OPEN,F,0,2000);
 bench("data_random4K",RANDOM4,F,4096,3000);
 bench("data_seq1M",SEQ,F,0,100);
 bench("data_pread4K",PREAD,F,4096,3000);
 bench("data_pread1M",PREAD,F,1048576,120);
 bench("data_mmap4K",MAP,F,4096,1000);
 bench("data_mmap1M",MAPSEQ,F,1048576,120);
 bench("miss_stat",NEG,M,0,2000);
 bench("miss_open",NEGOPEN,M,0,2000);
 bench("data_pwrite4K",PWRITE,F,4096,1500);
 bench("data_pwrite1M",PWRITE,F,1048576,100);
 bench("data_sync4K",SYNC,F,4096,100);
 bench("data_create4K",CREATE,W "/create",4096,1000);
 bench("data_mkdir",MK,W "/dir",0,500);
 bench("data_rename2",REN,F,0,500);
 bench("data_setx",SETX,F,0,500);
 bench("data_getx",GETX,F,0,1000);
 bench("data_mix",MIX,F,4096,500);
 for(int j=0;j<64;j++){snprintf(path,sizeof(path),W "/many/k%03d",j);CHECK(unlink(path));}CHECK(rmdir(W "/many"));
 bench("data_create1M",BIG,W "/one",1048576,60);
 CHECK(close(fd));fd=open(F,O_WRONLY|O_APPEND);CHECK(fd);
 bench("data_append",APPEND,F,4096,1000);CHECK(close(fd));
 fd=open(F,O_RDONLY);CHECK(fd);
 if(read(fd,buf,sizeof(buf))!=sizeof(buf)||memcmp(buf,data,sizeof(data))){fprintf(stderr,"readback mismatch\n");return 7;}
 CHECK(close(fd));CHECK(unlink(F));return 0;
}
