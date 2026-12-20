/* sl7500c chainloader init (rescue-1m): text menu, kexec_load, builtin rescue shell.
   Formal <1MiB first-stage build: Sharp loader only loads ~1MiB, so no BusyBox. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <dirent.h>
#include <time.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <signal.h>
#include <termios.h>
#include <linux/input.h>
#include <linux/reboot.h>

#ifndef VARIANT
#define VARIANT "unknown"
#endif
static FILE *tty;
/* chain15: earliest visual marker, constructor runs before main but
   after libc startup; raw open/write only. Magenta bar rows 0-15 =
   libc+constructor reached; stage1 bar is rows 16-31. If screen stays
   on old kexecboot UI with no magenta bar, init never started or libc
   startup died. devtmpfs is automounted (DEVTMPFS_MOUNT). */
__attribute__((constructor)) static void early_marker(void){
    int fd=open("/dev/fb0",O_WRONLY); if(fd<0)return;
    unsigned short row[640]; for(int i=0;i<640;i++)row[i]=0xF81F;
    for(int y=0;y<16;y++) if(write(fd,row,1280)<0)break;
    close(fd);
}
static void say(const char *s){ if(tty){fprintf(tty,"%s\r\n",s);fflush(tty);} fprintf(stderr,"%s\n",s); }
static void led(const char *name,int v){
    char p[128]; snprintf(p,sizeof p,"/sys/class/leds/%s/brightness",name);
    FILE *f=fopen(p,"w"); if(f){fprintf(f,"%d",v);fclose(f);}
}
static void stage(int n,const char *msg){
    char b[256]; snprintf(b,sizeof b,"stage %d: %s",n,msg); say(b);
    led("corgi:green:mail",n&1); led("corgi:amber:charge",(n>>1)&1);
    /* No direct fb0 colour bar: fbcon does not know about it, so the
       bar stayed painted over shell/dmesg text (green bar in photo)
       and looked like a hang. LED + tty text are enough. */
}

/* BusyBox reboot/poweroff/halt (without -f) do not call reboot()
   themselves: they signal PID 1 (SIGTERM=reboot, SIGUSR2=poweroff,
   SIGUSR1=halt, see busybox init/halt.c signals[]). This init had no
   handlers and PID 1 ignores default-action signals, so the commands
   silently did nothing in the rescue shell. Handler only records the
   request; check_power() runs it from the menu/wait loops. Kernel side
   is corgi_restart/corgi_poweroff: SCOOP green LED on=reboot/off=halt
   for the bootloader, then PXA watchdog hard reset. */
static volatile sig_atomic_t power_req=0;
static void power_handler(int sig){ power_req=sig; }
static void do_power(int sig);
static void check_power(void){
    if(!power_req)return;
    int sig=power_req; power_req=0;
    do_power(sig);
}
struct entry{char label[96],kernel[160],initrd[160],append[512],base[32];int dflt,rescue,nand;};
static struct entry E[32]; static int NE,timeout_s=5;
static void parse_cfg(void){
    FILE *f=fopen("/mnt/boot/boot.cfg","r"); if(!f)return;
    char line[640]; struct entry *c=NULL;
    while(fgets(line,sizeof line,f)){
        line[strcspn(line,"\r\n")]=0;
        if(!strncmp(line,"TIMEOUT=",8)) timeout_s=atoi(line+8);
        else if(!strncmp(line,"LABEL=",6)&&NE<32){c=&E[NE++];memset(c,0,sizeof *c);snprintf(c->label,96,"%s",line+6);}
        else if(c&&!strncmp(line,"KERNEL=",7))snprintf(c->kernel,160,"%s",line+7);
        else if(c&&!strncmp(line,"INITRD=",7))snprintf(c->initrd,160,"%s",line+7);
        else if(c&&!strncmp(line,"APPEND=",7))snprintf(c->append,512,"%s",line+7);
        else if(c&&!strcmp(line,"DEFAULT"))c->dflt=1;
    } fclose(f);
}
static const char *cur_base="/mnt";
static void *readfile(const char *path,size_t *len){
    char p[256]; snprintf(p,sizeof p,"%s%s",cur_base,path[0]=='/'?path:"");
    if(path[0]!='/')snprintf(p,sizeof p,"%s/boot/%s",cur_base,path);
    int fd=open(p,O_RDONLY); if(fd<0)return NULL;
    struct stat st; if(fstat(fd,&st)<0||st.st_size<=0){close(fd);return NULL;}
    /* chain14: read() fully into malloc buffer, not mmap. mmap source
       pages faulted in during kexec_load copy_from_user are a suspect
       for silent tail corruption (initramfs unpack stopped at wav,
       dropbearmulti damaged) via chain11a; old kexecboot read()s. */
    void *buf=malloc(st.st_size); if(!buf){close(fd);return NULL;}
    size_t got=0;
    while(got<(size_t)st.st_size){
        ssize_t r=read(fd,(char*)buf+got,st.st_size-got);
        if(r<0){if(errno==EINTR)continue;free(buf);close(fd);return NULL;}
        if(r==0)break;
        got+=r;
    }
    close(fd);
    if(got!=(size_t)st.st_size){free(buf);errno=EIO;return NULL;}
    *len=st.st_size; return buf;
}
static long memavail_kb(void){
    FILE *f=fopen("/proc/meminfo","r"); if(!f)return -1;
    char line[128]; long v=-1;
    while(fgets(line,sizeof line,f)) if(sscanf(line,"MemAvailable: %ld",&v)==1)break;
    fclose(f); return v;
}
static unsigned long ram_end(void){
    FILE *f=fopen("/proc/iomem","r"); unsigned long end=0xa4000000UL;
    if(!f)return end;
    char line[160]; unsigned long a,b;
    while(fgets(line,sizeof line,f)){
        if(strstr(line,"System RAM")&&sscanf(line,"%lx-%lx",&a,&b)==2&&b+1>end)end=b+1;
    }
    fclose(f); return end;
}
static unsigned long kernel_reserved_end(void){
    FILE *f=fopen("/proc/iomem","r"); unsigned long end=0xa0008000UL;
    if(!f)return end;
    char line[160]; unsigned long a,b;
    while(fgets(line,sizeof line,f)){
        if((strstr(line,"Kernel code")||strstr(line,"Kernel data"))&&sscanf(line," %lx-%lx",&a,&b)==2&&b+1>end)end=b+1;
    }
    fclose(f); return end;
}
static void drop_caches(void){
    int fd=open("/proc/sys/vm/drop_caches",O_WRONLY);
    if(fd>=0){if(write(fd,"3\n",2)<0){} close(fd);}
}
struct kexec_segment{void *buf;size_t bufsz;void *mem;size_t memsz;};
#define PAGE 4096
static size_t pg(size_t n){return (n+PAGE-1)&~(PAGE-1);}


/* Restore tty1 to sane cooked mode and clear screen+scrollback.
   A shell session leaves termios/cursor/scroll state behind; without
   this the menu repaint can be invisible or garbled after exit. */
static void tty_reset_clear(void){
    int fd=open("/dev/tty1",O_RDWR);
    if(fd<0)return;
    struct termios t;
    if(tcgetattr(fd,&t)==0){
        t.c_iflag|=BRKINT|ICRNL|IXON;
        t.c_oflag|=OPOST|ONLCR;
        t.c_lflag|=ECHO|ICANON|ISIG|IEXTEN;
        t.c_lflag&=~(ECHONL|NOFLSH);
        tcsetattr(fd,TCSANOW,&t);
    }
    tcflush(fd,TCIOFLUSH);
    tcsetpgrp(fd,getpgrp());
    const char *clr="\033[0m\033[?25h\033[r\033[2J\033[3J\033[H";
    if(write(fd,clr,strlen(clr))<0){}
    close(fd);
    if(tty){clearerr(tty);fflush(tty);}
}
/* Bounded evdev drain: an unbounded while(read==sizeof) can spin
   forever on a flooding/repeating input device and the menu is
   never repainted (exit looks stuck, only stage bar visible). */
static void drain_evdev(int *fds,int nf){
    for(int i=0;i<nf;i++){
        struct input_event ev;
        for(int n=0;n<256;n++){
            ssize_t r=read(fds[i],&ev,sizeof ev);
            if(r!=(ssize_t)sizeof ev)break;
        }
    }
}
/* ---- Builtin rescue shell (no BusyBox: the Sharp first-stage loader
   only loads ~1MiB, BusyBox alone cost ~150KB compressed).
   Runs in-process as PID 1 on /dev/tty1, cooked mode (kernel line
   editing/echo), Fn=AltGr keymap loaded via KDSKBENT from
   /etc/corgi.bmap (same binary format BusyBox loadkmap used).
   exit/EOF returns to the menu; the menu loop then drains evdev,
   resets tty, disables countdown and repaints (see main).
   reboot/poweroff act immediately via do_power(). ---- */
#include <ctype.h>
#include <sys/utsname.h>
#include <sys/statvfs.h>

static void do_power(int sig){
    const char *what=sig==SIGTERM?"Rebooting":sig==SIGUSR2?"Powering off":"Halting";
    int fd=open("/dev/tty1",O_RDWR);
    if(fd>=0){char b[64];int n=snprintf(b,sizeof b,"\r\n%s...\r\n",what);
        if(n>0&&write(fd,b,n)<0){} close(fd);}
    chdir("/"); sync(); umount("/mnt"); umount("/nand2");
    reboot(sig==SIGTERM?LINUX_REBOOT_CMD_RESTART:
           sig==SIGUSR2?LINUX_REBOOT_CMD_POWER_OFF:LINUX_REBOOT_CMD_HALT);
    char b[160];snprintf(b,sizeof b,"%s FAILED errno=%d %s",what,errno,strerror(errno));say(b);
}
static int keymap_loaded;
static void load_keymap(const char *path){
    if(keymap_loaded&&!path)return;
    int fd=open(path?path:"/etc/corgi.bmap",O_RDONLY);
    if(fd<0){if(path)printf("loadkmap: %s: %s\n",path,strerror(errno));return;}
    char magic[7]; unsigned char flags[256];
    if(read(fd,magic,7)!=7||memcmp(magic,"bkeymap",7)||read(fd,flags,256)!=256){
        printf("loadkmap: bad keymap file\n");close(fd);return;}
    int t=open("/dev/tty1",O_RDWR);
    if(t<0){close(fd);return;}
    for(int i=0;i<256;i++){
        if(flags[i]!=1)continue;
        unsigned short ibuff[128];
        if(read(fd,ibuff,sizeof ibuff)!=(ssize_t)sizeof ibuff)break;
        for(int j=0;j<128;j++){
            struct{unsigned char kb_table,kb_index;unsigned short kb_value;}ke;
            ke.kb_table=i;ke.kb_index=j;ke.kb_value=ibuff[j];
            ioctl(t,0x4B47/*KDSKBENT*/,&ke); /* ignore K_ALLOCATED errors */
        }
    }
    close(t);close(fd);keymap_loaded=1;
}
static int glob_match(const char *pat,const char *str){
    while(*pat){
        if(*pat=='*'){
            while(*pat=='*')pat++;
            if(!*pat)return 1;
            for(const char *t=str;;t++){
                if(glob_match(pat,t))return 1;
                if(!*t)return 0;
            }
        }
        if(*pat=='?'){if(!*str)return 0;}
        else if(*pat!=*str)return 0;
        pat++;str++;
    }
    return *str==0;
}
static void sh_err(const char *cmd,const char *arg){
    printf("%s: %s%s%s\n",cmd,arg?arg:"",arg?": ":"",strerror(errno));
}
static int cmp_str(const void *a,const void *b){
    return strcmp(*(char*const*)a,*(char*const*)b);
}
static void mode_str(mode_t m,char *s){
    s[0]=S_ISDIR(m)?'d':S_ISLNK(m)?'l':S_ISCHR(m)?'c':S_ISBLK(m)?'b':S_ISFIFO(m)?'p':'-';
    const char *r="rwxrwxrwx";
    for(int i=0;i<9;i++)s[1+i]=(m&(0400>>i))?r[i]:'-';
    s[10]=0;
}
static int ls_one(const char *path,int lng){
    struct stat st;
    if(lstat(path,&st)<0){sh_err("ls",path);return 1;}
    if(lng){char ms[11];mode_str(st.st_mode,ms);
        printf("%s %10lld %s%s\n",ms,(long long)st.st_size,path,S_ISDIR(st.st_mode)?"/":"");}
    else printf("%s%s\n",path,S_ISDIR(st.st_mode)?"/":"");
    return 0;
}
static int cmd_ls(int argc,char **argv){
    int lng=0,all=0,rc=0,first=1;
    char *args[64];int na=0;
    for(int i=1;i<argc;i++){
        if(argv[i][0]=='-'&&argv[i][1]){
            for(char *p=argv[i]+1;*p;p++){if(*p=='l')lng=1;else if(*p=='a')all=1;}
        }else if(na<64)args[na++]=argv[i];
    }
    if(!na)args[na++]=".";
    for(int a=0;a<na;a++){
        struct stat st;
        if(stat(args[a],&st)<0){sh_err("ls",args[a]);rc=1;continue;}
        if(!S_ISDIR(st.st_mode)){rc|=ls_one(args[a],lng);continue;}
        if(na>1)printf("%s%s:\n",first?"":"\n",args[a]);
        first=0;
        DIR *d=opendir(args[a]); if(!d){sh_err("ls",args[a]);rc=1;continue;}
        char **names=NULL;int n=0,cap=0;struct dirent *de;
        while((de=readdir(d))){
            if(!all&&de->d_name[0]=='.')continue;
            if(n==cap){cap=cap?cap*2:64;names=realloc(names,cap*sizeof(char*));}
            names[n++]=strdup(de->d_name);
        }
        closedir(d);
        qsort(names,n,sizeof(char*),cmp_str);
        for(int i=0;i<n;i++){
            char p[512];snprintf(p,sizeof p,"%s/%s",args[a],names[i]);
            struct stat s2;int isdir=stat(p,&s2)==0&&S_ISDIR(s2.st_mode);
            if(lng)rc|=ls_one(p,1);
            else printf("%s%s\n",names[i],isdir?"/":"");
            free(names[i]);
        }
        free(names);
    }
    return rc;
}
static int cat_file(const char *path){
    int fd=!strcmp(path,"-")?0:open(path,O_RDONLY);
    if(fd<0){sh_err("cat",path);return 1;}
    char buf[8192];ssize_t r;
    while((r=read(fd,buf,sizeof buf))>0)
        if(write(1,buf,r)<0)break;
    if(fd>0)close(fd);
    return r<0?1:0;
}
static int copy_file(const char *src,const char *dst){
    int in=open(src,O_RDONLY); if(in<0){sh_err("cp",src);return 1;}
    struct stat st;fstat(in,&st);
    int out=open(dst,O_WRONLY|O_CREAT|O_TRUNC,st.st_mode&0777);
    if(out<0){sh_err("cp",dst);close(in);return 1;}
    char buf[16384];ssize_t r;int rc=0;
    while((r=read(in,buf,sizeof buf))>0){
        ssize_t off=0;
        while(off<r){ssize_t w=write(out,buf+off,r-off);if(w<0){rc=1;break;}off+=w;}
        if(rc)break;
    }
    if(r<0)rc=1;
    close(in);close(out);
    if(rc)sh_err("cp",dst);
    return rc;
}
static int copy_any(const char *src,const char *dst,int rec);
static int copy_dir(const char *src,const char *dst){
    struct stat st;stat(src,&st);
    mkdir(dst,st.st_mode&0777);
    DIR *d=opendir(src); if(!d){sh_err("cp",src);return 1;}
    int rc=0;struct dirent *de;
    while((de=readdir(d))){
        if(!strcmp(de->d_name,".")||!strcmp(de->d_name,".."))continue;
        char s[512],t[512];
        snprintf(s,sizeof s,"%s/%s",src,de->d_name);
        snprintf(t,sizeof t,"%s/%s",dst,de->d_name);
        rc|=copy_any(s,t,1);
    }
    closedir(d);return rc;
}
static int copy_any(const char *src,const char *dst,int rec){
    struct stat st;
    if(lstat(src,&st)<0){sh_err("cp",src);return 1;}
    if(S_ISLNK(st.st_mode)){
        char tgt[512];ssize_t n=readlink(src,tgt,sizeof tgt-1);
        if(n<0)return 1;tgt[n]=0;unlink(dst);
        if(symlink(tgt,dst)<0){sh_err("cp",dst);return 1;}
        return 0;
    }
    if(S_ISDIR(st.st_mode)){
        if(!rec){printf("cp: %s is a directory (use -r)\n",src);return 1;}
        return copy_dir(src,dst);
    }
    return copy_file(src,dst);
}
static int dst_join(char *out,size_t sz,const char *dst,const char *src){
    struct stat st;
    if(stat(dst,&st)==0&&S_ISDIR(st.st_mode)){
        const char *base=strrchr(src,'/');base=base?base+1:src;
        snprintf(out,sz,"%s/%s",dst,base);
    }else snprintf(out,sz,"%s",dst);
    return 0;
}
static int cmd_cp_mv(int argc,char **argv,int mv){
    int rec=0;char *args[64];int na=0;
    for(int i=1;i<argc;i++){
        if(argv[i][0]=='-'&&argv[i][1]&&!mv){
            for(char *p=argv[i]+1;*p;p++)if(*p=='r'||*p=='R'||*p=='a')rec=1;
        }else if(na<64)args[na++]=argv[i];
    }
    if(na<2){printf("usage: %s %sSRC... DST\n",mv?"mv":"cp",mv?"":"[-r] ");return 1;}
    int rc=0;
    for(int i=0;i<na-1;i++){
        char dst[512];dst_join(dst,sizeof dst,args[na-1],args[i]);
        if(mv){
            if(rename(args[i],dst)==0)continue;
            if(copy_any(args[i],dst,1)==0){
                /* remove source (file or empty dir tree best effort) */
                if(unlink(args[i])<0&&rmdir(args[i])<0){sh_err("mv",args[i]);rc=1;}
            }else rc=1;
        }else rc|=copy_any(args[i],dst,rec);
    }
    return rc;
}
static int rm_any(const char *path,int rec,int force){
    struct stat st;
    if(lstat(path,&st)<0){if(!force)sh_err("rm",path);return force?0:1;}
    if(S_ISDIR(st.st_mode)){
        if(!rec){printf("rm: %s is a directory (use -r)\n",path);return 1;}
        DIR *d=opendir(path);int rc=0;
        if(d){struct dirent *de;
            while((de=readdir(d))){
                if(!strcmp(de->d_name,".")||!strcmp(de->d_name,".."))continue;
                char p[512];snprintf(p,sizeof p,"%s/%s",path,de->d_name);
                rc|=rm_any(p,rec,force);
            }
            closedir(d);
        }
        if(rmdir(path)<0){sh_err("rm",path);rc=1;}
        return rc;
    }
    if(unlink(path)<0){sh_err("rm",path);return 1;}
    return 0;
}
static int cmd_dmesg(int argc,char **argv){
    int clear=0,lines=-1;
    for(int i=1;i<argc;i++){
        if(!strcmp(argv[i],"-c"))clear=1;
        else if(!strcmp(argv[i],"-n")&&i+1<argc)lines=atoi(argv[++i]);
        else if(!strncmp(argv[i],"-n",2))lines=atoi(argv[i]+2);
    }
    long sz=syscall(__NR_syslog,10/*SIZE_BUFFER*/,NULL,0);
    if(sz<=0)sz=131072;
    char *buf=malloc(sz+1);if(!buf)return 1;
    long n=syscall(__NR_syslog,clear?4/*READ_CLEAR*/:3/*READ_ALL*/,buf,sz);
    if(n<0){sh_err("dmesg",NULL);free(buf);return 1;}
    buf[n]=0;
    char *p=buf;
    if(lines>=0){
        int total=0;for(long i=0;i<n;i++)if(buf[i]=='\n')total++;
        int skip=total-lines;
        while(skip>0&&*p){if(*p++=='\n')skip--;}
    }
    fwrite(p,1,strlen(p),stdout);
    if(n&&buf[n-1]!='\n')putchar('\n');
    free(buf);return 0;
}
static int cmd_mount(int argc,char **argv){
    if(argc<2){
        return cat_file("/proc/mounts");
    }
    /* shortcuts */
    if(argc==2&&!strcmp(argv[1],"sd")){
        mkdir("/mnt",0755);
        if(mount("/dev/mmcblk0","/mnt","vfat",0,NULL)==0||
           mount("/dev/mmcblk0p1","/mnt","vfat",0,NULL)==0){
            printf("SD mounted on /mnt\n");return 0;}
        sh_err("mount","sd");return 1;
    }
    if(argc==2&&!strcmp(argv[1],"nand")){
        mkdir("/nand2",0755);
        if(mount("/dev/mtdblock2","/nand2","jffs2",MS_RDONLY,NULL)==0){
            printf("NAND mtd2 root mounted ro on /nand2\n");return 0;}
        sh_err("mount","nand");return 1;
    }
    const char *type=NULL,*opts=NULL;char *args[8];int na=0;
    unsigned long flags=0;
    for(int i=1;i<argc;i++){
        if(!strcmp(argv[i],"-t")&&i+1<argc)type=argv[++i];
        else if(!strncmp(argv[i],"-t",2))type=argv[i]+2;
        else if(!strcmp(argv[i],"-o")&&i+1<argc)opts=argv[++i];
        else if(!strncmp(argv[i],"-o",2))opts=argv[i]+2;
        else if(!strcmp(argv[i],"-r"))flags|=MS_RDONLY;
        else if(!strcmp(argv[i],"-w"))flags&=~MS_RDONLY;
        else if(na<8)args[na++]=argv[i];
    }
    if(na<2){printf("usage: mount [-t TYPE] [-o ro|rw|remount] SRC DST | mount sd|nand\n");return 1;}
    char data[256]=""; 
    if(opts){
        char tmp[256];snprintf(tmp,sizeof tmp,"%s",opts);
        for(char *tok=strtok(tmp,",");tok;tok=strtok(NULL,",")){
            if(!strcmp(tok,"ro"))flags|=MS_RDONLY;
            else if(!strcmp(tok,"rw"))flags&=~MS_RDONLY;
            else if(!strcmp(tok,"remount"))flags|=MS_REMOUNT;
            else if(!strcmp(tok,"bind"))flags|=MS_BIND;
            else if(!strcmp(tok,"sync"))flags|=MS_SYNCHRONOUS;
            else if(!strcmp(tok,"noatime"))flags|=MS_NOATIME;
            else if(!strcmp(tok,"nosuid"))flags|=MS_NOSUID;
            else if(!strcmp(tok,"nodev"))flags|=MS_NODEV;
            else if(!strcmp(tok,"noexec"))flags|=MS_NOEXEC;
            else{strncat(data,tok,sizeof data-strlen(data)-2);
                 strncat(data,",",sizeof data-strlen(data)-1);}
        }
        if(data[0])data[strlen(data)-1]=0;
    }
    mkdir(args[1],0755);
    const char *guess[4];int ng=0;
    if(type)guess[ng++]=type;
    else if(strstr(args[0],"mtdblock"))guess[ng++]="jffs2";
    else if(strstr(args[0],"mmcblk"))guess[ng++]="vfat";
    else{guess[ng++]="vfat";guess[ng++]="jffs2";guess[ng++]="ext2";guess[ng++]="tmpfs";}
    for(int i=0;i<ng;i++){
        if(mount(args[0],args[1],guess[i],flags,data[0]?data:NULL)==0){
            printf("%s on %s type %s\n",args[0],args[1],guess[i]);return 0;}
    }
    sh_err("mount",args[0]);return 1;
}
static int cmd_umount(int argc,char **argv){
    int lazy=0;const char *target=NULL;
    for(int i=1;i<argc;i++){
        if(!strcmp(argv[i],"-l")||!strcmp(argv[i],"-f"))lazy=1;
        else target=argv[i];
    }
    if(!target){printf("usage: umount [-l] DST|sd|nand\n");return 1;}
    if(!strcmp(target,"sd"))target="/mnt";
    if(!strcmp(target,"nand"))target="/nand2";
    if(umount2(target,lazy?MNT_DETACH:0)<0){sh_err("umount",target);return 1;}
    return 0;
}
/* SHA-256 (public-domain style, compact) for verifying SD/NAND files */
typedef struct{unsigned h[8];unsigned long long len;unsigned char buf[64];int n;}sha256_ctx;
static const unsigned sha_k[64]={
0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
#define ROR(x,n) (((x)>>(n))|((x)<<(32-(n))))
static void sha_block(sha256_ctx *c,const unsigned char *p){
    unsigned w[64];
    for(int i=0;i<16;i++)w[i]=(p[i*4]<<24)|(p[i*4+1]<<16)|(p[i*4+2]<<8)|p[i*4+3];
    for(int i=16;i<64;i++){
        unsigned s0=ROR(w[i-15],7)^ROR(w[i-15],18)^(w[i-15]>>3);
        unsigned s1=ROR(w[i-2],17)^ROR(w[i-2],19)^(w[i-2]>>10);
        w[i]=w[i-16]+s0+w[i-7]+s1;
    }
    unsigned a=c->h[0],b=c->h[1],d=c->h[3],e=c->h[4],f=c->h[5],g=c->h[6],h=c->h[7],cc=c->h[2];
    for(int i=0;i<64;i++){
        unsigned S1=ROR(e,6)^ROR(e,11)^ROR(e,25);
        unsigned ch=(e&f)^(~e&g);
        unsigned t1=h+S1+ch+sha_k[i]+w[i];
        unsigned S0=ROR(a,2)^ROR(a,13)^ROR(a,22);
        unsigned mj=(a&b)^(a&cc)^(b&cc);
        unsigned t2=S0+mj;
        h=g;g=f;f=e;e=d+t1;d=cc;cc=b;b=a;a=t1+t2;
    }
    c->h[0]+=a;c->h[1]+=b;c->h[2]+=cc;c->h[3]+=d;c->h[4]+=e;c->h[5]+=f;c->h[6]+=g;c->h[7]+=h;
}
static int cmd_sha256(int argc,char **argv){
    if(argc<2){printf("usage: sha256sum FILE...\n");return 1;}
    int rc=0;
    for(int a=1;a<argc;a++){
        int fd=open(argv[a],O_RDONLY);
        if(fd<0){sh_err("sha256sum",argv[a]);rc=1;continue;}
        sha256_ctx c;memcpy(c.h,(unsigned[]){0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
            0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19},32);c.len=0;c.n=0;
        unsigned char buf[8192];ssize_t r;
        while((r=read(fd,buf,sizeof buf))>0){
            c.len+=r;int off=0;
            if(c.n){int take=64-c.n;if(take>r)take=r;
                memcpy(c.buf+c.n,buf,take);c.n+=take;off+=take;
                if(c.n==64){sha_block(&c,c.buf);c.n=0;}}
            while(off+64<=r){sha_block(&c,buf+off);off+=64;}
            if(off<r){memcpy(c.buf,buf+off,r-off);c.n=r-off;}
        }
        close(fd);
        unsigned long long bits=c.len*8;
        unsigned char pad[72];int pn=0;
        pad[pn++]=0x80;
        while((c.n+pn)%64!=56)pad[pn++]=0;
        for(int i=7;i>=0;i--)pad[pn++]=(bits>>(i*8))&0xff;
        /* feed padding through block machinery manually */
        int off=0;
        if(c.n){int take=64-c.n;memcpy(c.buf+c.n,pad,take);sha_block(&c,c.buf);off+=take;c.n=0;}
        while(off<pn){sha_block(&c,pad+off);off+=64;}
        for(int i=0;i<8;i++)printf("%08x",c.h[i]);
        printf("  %s\n",argv[a]);
    }
    return rc;
}
static int cmd_dd(int argc,char **argv){
    const char *in=NULL,*out=NULL;long bs=512,count=-1,skip=0,seek=0;
    for(int i=1;i<argc;i++){
        if(!strncmp(argv[i],"if=",3))in=argv[i]+3;
        else if(!strncmp(argv[i],"of=",3))out=argv[i]+3;
        else if(!strncmp(argv[i],"bs=",3))bs=strtol(argv[i]+3,NULL,0);
        else if(!strncmp(argv[i],"count=",6))count=strtol(argv[i]+6,NULL,0);
        else if(!strncmp(argv[i],"skip=",5))skip=strtol(argv[i]+5,NULL,0);
        else if(!strncmp(argv[i],"seek=",5))seek=strtol(argv[i]+5,NULL,0);
        else{printf("dd: unknown operand %s\n",argv[i]);return 1;}
    }
    if(bs<=0||bs>1048576){printf("dd: bad bs\n");return 1;}
    int ifd=in?open(in,O_RDONLY):0;
    if(ifd<0){sh_err("dd",in);return 1;}
    int ofd=out?open(out,O_WRONLY|O_CREAT|O_TRUNC,0644):1;
    if(ofd<0){sh_err("dd",out);if(in)close(ifd);return 1;}
    char *buf=malloc(bs);long long total=0;int rc=0;
    for(long i=0;i<skip;i++){if(read(ifd,buf,bs)<=0)break;}
    if(seek)lseek(ofd,seek*bs,SEEK_SET);
    for(long blk=0;count<0||blk<count;blk++){
        ssize_t r=read(ifd,buf,bs);
        if(r<0){if(errno==EINTR){blk--;continue;}sh_err("dd","read");rc=1;break;}
        if(r==0)break;
        ssize_t off=0;
        while(off<r){ssize_t w=write(ofd,buf+off,r-off);
            if(w<0){if(errno==EINTR)continue;sh_err("dd","write");rc=1;break;}off+=w;}
        total+=r;
        if(rc||r<bs)break;
    }
    fprintf(stderr,"%lld bytes copied\n",total);
    free(buf);if(in)close(ifd);if(out)close(ofd);
    return rc;
}
static int cmd_grep(int argc,char **argv){
    int icase=0,inv=0,num=0;const char *pat=NULL;char *files[32];int nf=0;
    for(int i=1;i<argc;i++){
        if(!pat&&argv[i][0]=='-'&&argv[i][1]){
            for(char *p=argv[i]+1;*p;p++){
                if(*p=='i')icase=1;else if(*p=='v')inv=1;else if(*p=='n')num=1;}
        }else if(!pat)pat=argv[i];
        else if(nf<32)files[nf++]=argv[i];
    }
    if(!pat){printf("usage: grep [-ivn] PATTERN FILE...\n");return 1;}
    if(!nf)files[nf++]="-";
    int rc=1;
    for(int a=0;a<nf;a++){
        FILE *f=!strcmp(files[a],"-")?stdin:fopen(files[a],"r");
        if(!f){sh_err("grep",files[a]);continue;}
        char line[1024];long ln=0;
        while(fgets(line,sizeof line,f)){
            ln++;
            int m=icase?strcasestr(line,pat)!=NULL:strstr(line,pat)!=NULL;
            if(m!=inv){rc=0;
                if(nf>1)printf("%s:",files[a]);
                if(num)printf("%ld:",ln);
                fputs(line,stdout);
                if(!strchr(line,'\n'))putchar('\n');
            }
        }
        if(f!=stdin)fclose(f);
    }
    return rc;
}
static int cmd_head_tail(int argc,char **argv,int tail){
    long lines=10;char *files[32];int nf=0;
    for(int i=1;i<argc;i++){
        if(!strcmp(argv[i],"-n")&&i+1<argc)lines=atol(argv[++i]);
        else if(!strncmp(argv[i],"-n",2))lines=atol(argv[i]+2);
        else if(argv[i][0]=='-'&&isdigit((unsigned char)argv[i][1]))lines=atol(argv[i]+1);
        else if(nf<32)files[nf++]=argv[i];
    }
    if(!nf)files[nf++]="-";
    int rc=0;
    for(int a=0;a<nf;a++){
        FILE *f=!strcmp(files[a],"-")?stdin:fopen(files[a],"r");
        if(!f){sh_err(tail?"tail":"head",files[a]);rc=1;continue;}
        if(!tail){
            char line[1024];long n=0;
            while(n<lines&&fgets(line,sizeof line,f)){fputs(line,stdout);n++;}
        }else{
            char **ring=calloc(lines>0?lines:1,sizeof(char*));long idx=0;
            char line[1024];
            if(lines>0)while(fgets(line,sizeof line,f)){
                free(ring[idx%lines]);ring[idx%lines]=strdup(line);idx++;
            }
            long start=idx>lines?idx-lines:0;
            for(long i=start;i<idx;i++)fputs(ring[i%lines],stdout);
            for(long i=0;i<lines;i++)free(ring[i]);
            free(ring);
        }
        if(f!=stdin)fclose(f);
    }
    return rc;
}
static void sh_help(void){
    printf(
"Builtin rescue shell (no BusyBox). exit = back to menu.\n"
"  help exit cd [DIR] pwd ls [-la] [PATH...] cat FILE...\n"
"  echo [-n] TEXT...  clear  sync  sleep N  date  uname [-a]\n"
"  cp [-r] SRC... DST  mv SRC... DST  rm [-rf] PATH...\n"
"  mkdir [-p] DIR...  rmdir DIR...  touch FILE...  ln -s TGT LINK\n"
"  chmod OCTAL PATH...  head/tail [-n N] FILE...  grep [-ivn] PAT FILE...\n"
"  mount                  list mounts\n"
"  mount sd               SD (vfat) on /mnt\n"
"  mount nand             NAND mtd2 root (jffs2 ro) on /nand2\n"
"  mount [-t TYPE] [-o ro|rw|remount] SRC DST\n"
"  umount DST|sd|nand     dmesg [-c] [-n N]   mtdinfo\n"
"  dd if=SRC of=DST bs=N count=N skip=N seek=N\n"
"  sha256sum FILE...      hexdump FILE  df  free  loadkmap [FILE]\n"
"  reboot  poweroff  halt   (immediate)\n"
"Quotes, ; separators, * ? globs and > >> redirection work.\n"
"No pipes, variables or scripts. NAND is never auto-mounted;\n"
"chainloader mounts it ro only. Writing NAND from here is on you.\n");
}
static int sh_dispatch(int argc,char **argv);
static int sh_run_line(char *line){
    /* split on ';' outside quotes, then tokenize each command */
    int rc=0;
    char *p=line;
    while(*p){
        char *start=p;int sq=0,dq=0;
        while(*p){
            if(*p=='\''&&!dq)sq=!sq;
            else if(*p=='"'&&!sq)dq=!dq;
            else if(*p==';'&&!sq&&!dq)break;
            p++;
        }
        char save=*p;*p=0;
        /* tokenize start */
        char *argv[96];int argc=0;
        char *s=start;
        static char tokbuf[4096];
        int toff=0;
        while(*s&&argc<95){
            while(*s==' '||*s=='\t')s++;
            if(!*s)break;
            if(toff>3800)break;
            char *tok=tokbuf+toff;
            if(*s=='>'){
                int append=s[1]=='>';
                s+=append?2:1;
                strcpy(tok,append?">>":">");toff+=append?3:2;
                argv[argc++]=tok;continue;
            }
            while(*s&&*s!=' '&&*s!='\t'&&*s!='>'){
                if(*s=='\''||*s=='"'){
                    char q=*s++;
                    while(*s&&*s!=q)tokbuf[toff++]=*s++;
                    if(*s)s++;
                }else if(*s=='\\'&&s[1]){s++;tokbuf[toff++]=*s++;}
                else tokbuf[toff++]=*s++;
                if(toff>4000)break;
            }
            tokbuf[toff++]=0;
            if(tok[0])argv[argc++]=tok;
        }
        argv[argc]=NULL;
        if(argc){
            /* glob expansion (only args with * or ?, not after >) */
            char *xargv[256];int xargc=0;
            for(int i=0;i<argc&&xargc<250;i++){
                if(i>0&&(!strcmp(argv[i-1],">")||!strcmp(argv[i-1],">>"))){
                    xargv[xargc++]=argv[i];continue;}
                if(!strchr(argv[i],'*')&&!strchr(argv[i],'?')){
                    xargv[xargc++]=argv[i];continue;}
                char dir[512],pat[256];
                const char *slash=strrchr(argv[i],'/');
                if(slash){snprintf(dir,sizeof dir,"%.*s",(int)(slash-argv[i])?:1,argv[i]);
                          snprintf(pat,sizeof pat,"%s",slash+1);}
                else{snprintf(dir,sizeof dir,".");snprintf(pat,sizeof pat,"%s",argv[i]);}
                DIR *d=opendir(dir);int matched=0;
                static char globbuf[8192];static int goff;
                if(d){struct dirent *de;char *names[128];int nn=0;
                    while((de=readdir(d))&&nn<128){
                        if(de->d_name[0]=='.'&&pat[0]!='.')continue;
                        if(glob_match(pat,de->d_name)){
                            if(goff>7800)break;
                            char *dst=globbuf+goff;
                            if(slash)goff+=snprintf(dst,8192-goff,"%.*s/%s",
                                (int)(slash-argv[i]),argv[i],de->d_name)+1;
                            else goff+=snprintf(dst,8192-goff,"%s",de->d_name)+1;
                            names[nn++]=dst;
                        }
                    }
                    closedir(d);
                    qsort(names,nn,sizeof(char*),cmp_str);
                    for(int j=0;j<nn&&xargc<250;j++){xargv[xargc++]=names[j];matched=1;}
                }
                if(!matched)xargv[xargc++]=argv[i];
            }
            xargv[xargc]=NULL;
            rc=sh_dispatch(xargc,xargv);
            if(rc==-2)return -2; /* exit */
        }
        if(!save)break;
        p++;
    }
    return rc;
}
static int sh_dispatch(int argc,char **argv){
    /* redirection > / >> */
    const char *redir=NULL;int append=0;
    char *args[256];int na=0;
    for(int i=0;i<argc;i++){
        if(!strcmp(argv[i],">")||!strcmp(argv[i],">>")){
            append=argv[i][1]=='>';
            if(i+1<argc)redir=argv[++i];
        }else if(na<255)args[na++]=argv[i];
    }
    args[na]=NULL;argc=na;argv=args;
    if(!argc)return 0;
    int saved=-1,rfd=-1;
    if(redir){
        fflush(stdout);
        rfd=open(redir,O_WRONLY|O_CREAT|(append?O_APPEND:O_TRUNC),0644);
        if(rfd<0){sh_err("shell",redir);return 1;}
        saved=dup(1);dup2(rfd,1);close(rfd);
    }
    const char *c=argv[0];int rc=0;
    if(!strcmp(c,"exit")||!strcmp(c,"quit"))rc=-2;
    else if(!strcmp(c,"help"))sh_help();
    else if(!strcmp(c,"cd")){
        const char *d=argc>1?argv[1]:"/";
        if(chdir(d)<0){sh_err("cd",d);rc=1;}
    }
    else if(!strcmp(c,"pwd")){char b[512];printf("%s\n",getcwd(b,sizeof b)?b:"?");}
    else if(!strcmp(c,"ls")||!strcmp(c,"dir"))rc=cmd_ls(argc,argv);
    else if(!strcmp(c,"cat")){
        if(argc<2)rc=cat_file("-");
        for(int i=1;i<argc;i++)rc|=cat_file(argv[i]);
    }
    else if(!strcmp(c,"echo")){
        int i=1,nl=1;
        if(argc>1&&!strcmp(argv[1],"-n")){nl=0;i++;}
        for(;i<argc;i++)printf("%s%s",argv[i],i+1<argc?" ":"");
        if(nl)putchar('\n');
    }
    else if(!strcmp(c,"cp"))rc=cmd_cp_mv(argc,argv,0);
    else if(!strcmp(c,"mv"))rc=cmd_cp_mv(argc,argv,1);
    else if(!strcmp(c,"rm")){
        int rec=0,force=0;rc=0;
        for(int i=1;i<argc;i++){
            if(argv[i][0]=='-'&&argv[i][1]){
                for(char *p=argv[i]+1;*p;p++){
                    if(*p=='r'||*p=='R')rec=1;else if(*p=='f')force=1;}
            }else{
                if(!strcmp(argv[i],"/")){printf("rm: refusing /\n");rc=1;continue;}
                rc|=rm_any(argv[i],rec,force);
            }
        }
    }
    else if(!strcmp(c,"mkdir")){
        int parents=0;rc=0;
        for(int i=1;i<argc;i++){
            if(!strcmp(argv[i],"-p")){parents=1;continue;}
            if(parents){
                char tmp[512];snprintf(tmp,sizeof tmp,"%s",argv[i]);
                for(char *p=tmp+1;*p;p++)if(*p=='/'){*p=0;mkdir(tmp,0755);*p='/';}
            }
            if(mkdir(argv[i],0755)<0&&errno!=EEXIST){sh_err("mkdir",argv[i]);rc=1;}
        }
    }
    else if(!strcmp(c,"rmdir")){
        for(int i=1;i<argc;i++)if(rmdir(argv[i])<0){sh_err("rmdir",argv[i]);rc=1;}
    }
    else if(!strcmp(c,"touch")){
        for(int i=1;i<argc;i++){
            int fd=open(argv[i],O_WRONLY|O_CREAT,0644);
            if(fd<0){sh_err("touch",argv[i]);rc=1;}
            else{close(fd);utimensat(AT_FDCWD,argv[i],NULL,0);}
        }
    }
    else if(!strcmp(c,"ln")){
        int sym=0;char *a[4];int n=0;
        for(int i=1;i<argc;i++){
            if(!strcmp(argv[i],"-s"))sym=1;
            else if(n<4)a[n++]=argv[i];
        }
        if(n<2){printf("usage: ln [-s] TARGET LINK\n");rc=1;}
        else if((sym?symlink(a[0],a[1]):link(a[0],a[1]))<0){sh_err("ln",a[1]);rc=1;}
    }
    else if(!strcmp(c,"chmod")){
        if(argc<3){printf("usage: chmod OCTAL PATH...\n");rc=1;}
        else{mode_t m=strtol(argv[1],NULL,8);
            for(int i=2;i<argc;i++)if(chmod(argv[i],m)<0){sh_err("chmod",argv[i]);rc=1;}}
    }
    else if(!strcmp(c,"mount"))rc=cmd_mount(argc,argv);
    else if(!strcmp(c,"umount"))rc=cmd_umount(argc,argv);
    else if(!strcmp(c,"dmesg"))rc=cmd_dmesg(argc,argv);
    else if(!strcmp(c,"mtdinfo")){rc=cat_file("/proc/mtd");cat_file("/proc/partitions");}
    else if(!strcmp(c,"dd"))rc=cmd_dd(argc,argv);
    else if(!strcmp(c,"sha256sum"))rc=cmd_sha256(argc,argv);
    else if(!strcmp(c,"grep"))rc=cmd_grep(argc,argv);
    else if(!strcmp(c,"head"))rc=cmd_head_tail(argc,argv,0);
    else if(!strcmp(c,"tail"))rc=cmd_head_tail(argc,argv,1);
    else if(!strcmp(c,"hexdump")||!strcmp(c,"od")){
        if(argc<2){printf("usage: hexdump FILE\n");rc=1;}
        else{
            int fd=open(argv[1],O_RDONLY);
            if(fd<0){sh_err("hexdump",argv[1]);rc=1;}
            else{unsigned char b[16];ssize_t r;long off=0;
                while((r=read(fd,b,16))>0){
                    printf("%08lx  ",off);
                    for(int i=0;i<16;i++){
                        if(i<r)printf("%02x ",b[i]);else printf("   ");
                        if(i==7)putchar(' ');
                    }
                    printf(" |");
                    for(int i=0;i<r;i++)putchar(isprint(b[i])?b[i]:'.');
                    printf("|\n");off+=r;
                    if(off>=65536){printf("... (truncated at 64KiB)\n");break;}
                }
                close(fd);
            }
        }
    }
    else if(!strcmp(c,"df")){
        const char *paths[3]={argc>1?argv[1]:"/",argc>2?argv[2]:"/mnt",argc>3?argv[3]:"/nand2"};
        int np=argc>1?argc-1:3;
        printf("%-16s %10s %10s %10s\n","Filesystem","1K-blocks","Used","Available");
        for(int i=0;i<np;i++){
            struct statvfs v;
            if(statvfs(paths[i],&v)<0)continue;
            long long total=(long long)v.f_blocks*v.f_frsize/1024;
            long long avail=(long long)v.f_bavail*v.f_frsize/1024;
            long long used=total-(long long)v.f_bfree*v.f_frsize/1024;
            printf("%-16s %10lld %10lld %10lld\n",paths[i],total,used,avail);
        }
    }
    else if(!strcmp(c,"free")){
        FILE *f=fopen("/proc/meminfo","r");
        if(f){char line[128];
            while(fgets(line,sizeof line,f))
                if(!strncmp(line,"MemTotal:",9)||!strncmp(line,"MemFree:",8)||
                   !strncmp(line,"MemAvailable:",13))fputs(line,stdout);
            fclose(f);}
    }
    else if(!strcmp(c,"uname")){
        struct utsname u;uname(&u);
        if(argc>1&&!strcmp(argv[1],"-a"))
            printf("%s %s %s %s %s\n",u.sysname,u.nodename,u.release,u.version,u.machine);
        else printf("%s\n",u.sysname);
    }
    else if(!strcmp(c,"date")){
        struct timespec ts;clock_gettime(CLOCK_REALTIME,&ts);
        long days=ts.tv_sec/86400,rem=ts.tv_sec%86400;
        if(rem<0){rem+=86400;days--;}
        /* civil-from-days (Howard Hinnant algorithm) */
        long z=days+719468,era=(z>=0?z:z-146096)/146097;
        unsigned doe=z-era*146097;
        unsigned yoe=(doe-doe/1460+doe/36524-doe/146096)/365;
        long y=(long)yoe+era*400;
        unsigned doy=doe-(365*yoe+yoe/4-yoe/100);
        unsigned mp=(5*doy+2)/153;
        unsigned d=doy-(153*mp+2)/5+1;
        unsigned m=mp<10?mp+3:mp-9;
        if(m<=2)y++;
        printf("%04ld-%02u-%02u %02ld:%02ld:%02ld UTC (no RTC, NTP not run)\n",
            y,m,d,rem/3600,(rem/60)%60,rem%60);
    }
    else if(!strcmp(c,"clear"))printf("\033[H\033[2J\033[3J");
    else if(!strcmp(c,"sync"))sync();
    else if(!strcmp(c,"sleep")){if(argc>1)sleep(atoi(argv[1]));}
    else if(!strcmp(c,"loadkmap"))load_keymap(argc>1?argv[1]:NULL);
    else if(!strcmp(c,"true"))rc=0;
    else if(!strcmp(c,"false"))rc=1;
    else if(!strcmp(c,"reboot")){fflush(stdout);do_power(SIGTERM);rc=1;}
    else if(!strcmp(c,"poweroff")){fflush(stdout);do_power(SIGUSR2);rc=1;}
    else if(!strcmp(c,"halt")){fflush(stdout);do_power(SIGUSR1);rc=1;}
    else{printf("%s: unknown command (try help)\n",c);rc=127;}
    fflush(stdout);
    if(saved>=0){dup2(saved,1);close(saved);}
    return rc;
}
static volatile sig_atomic_t sh_intr;
static void sh_sigint(int sig){(void)sig;sh_intr=1;}
static int rescue_shell(void){
    stage(5,"rescue shell (builtin)");
    load_keymap(NULL);
    int tfd=open(getenv("RESCUE_TTY")?getenv("RESCUE_TTY"):"/dev/tty1",O_RDWR);
    if(tfd<0)return -1;
    struct termios t;
    if(tcgetattr(tfd,&t)==0){
        t.c_iflag|=BRKINT|ICRNL|IXON;
        t.c_oflag|=OPOST|ONLCR;
        t.c_lflag|=ECHO|ICANON|ISIG|IEXTEN;
        t.c_lflag&=~(ECHONL|NOFLSH);
        tcsetattr(tfd,TCSANOW,&t);
    }
    tcsetpgrp(tfd,getpgrp());
    /* stdio onto tty1 for the shell session */
    int saved_in=dup(0),saved_out=dup(1),saved_err=dup(2);
    dup2(tfd,0);dup2(tfd,1);dup2(tfd,2);
    if(tfd>2)close(tfd);
    struct sigaction sa,old_int,old_tstp,old_quit;
    memset(&sa,0,sizeof sa);sa.sa_handler=sh_sigint;sigemptyset(&sa.sa_mask);sa.sa_flags=0;
    sigaction(SIGINT,&sa,&old_int);
    sa.sa_handler=SIG_IGN;
    sigaction(SIGTSTP,&sa,&old_tstp);
    sigaction(SIGQUIT,&sa,&old_quit);
    chdir("/");
    printf("\033[H\033[2JRescue shell (builtin, no BusyBox). 'help' lists commands, 'exit' returns to menu.\n"
           "NAND not auto-mounted: 'mount nand' = mtd2 root jffs2 ro on /nand2; 'mount sd' = /mnt.\n");
    char line[1024];
    for(;;){
        char cwd[256];
        printf("rescue:%s# ",getcwd(cwd,sizeof cwd)?cwd:"?");
        fflush(stdout);
        sh_intr=0;
        if(!fgets(line,sizeof line,stdin)){
            if(sh_intr||errno==EINTR){clearerr(stdin);printf("\n");continue;}
            printf("\n");break; /* EOF: back to menu */
        }
        line[strcspn(line,"\r\n")]=0;
        if(sh_run_line(line)==-2)break;
        if(power_req)check_power();
    }
    fflush(stdout);
    sigaction(SIGINT,&old_int,NULL);
    sigaction(SIGTSTP,&old_tstp,NULL);
    sigaction(SIGQUIT,&old_quit,NULL);
    dup2(saved_in,0);dup2(saved_out,1);dup2(saved_err,2);
    close(saved_in);close(saved_out);close(saved_err);
    chdir("/");
    check_power();
    tty_reset_clear();
    stage(4,"rescue shell exited, back to menu");
    return -1;
}

/* Immediate feedback on selection: direct tty1 write + clear, before
   drop_caches/readfile (SD load takes ~12s, menu otherwise looks hung). */
static void loading(const char *label){
    int fd=open("/dev/tty1",O_RDWR);
    if(fd>=0){
        char b[224];
        int n=snprintf(b,sizeof b,"\x1b[0m\x1b[?25h\x1b[r\x1b[2J\x1b[3J\x1b[HLoading %s...\r\n",label);
        if(n>0 && write(fd,b,n)<0){}
        close(fd);
    }
    fprintf(stderr,"Loading %s...\n",label);
}
static int boot_entry(struct entry *e){
    loading(e->label);
    if(e->rescue)return rescue_shell();
    char b[384]; snprintf(b,sizeof b,"booting %s kernel=%s initrd=%s variant=%s",e->label,e->kernel,e->initrd,VARIANT);
    stage(8,b);
    drop_caches();
    cur_base=e->base[0]?e->base:"/mnt";

    if(e->nand){
        mkdir("/nand2",0755);
        /* Resolve root partition by name from /proc/mtd instead of
           assuming mtd2 (numbering depends on Boot PROM/master). */
        char dev[32]="/dev/mtdblock2"; FILE *mf=fopen("/proc/mtd","r");
        if(mf){char ln[160];while(fgets(ln,sizeof ln,mf)){int idx;char nm[64];
            if(sscanf(ln,"mtd%d:",&idx)==1&&strstr(ln,"root"))
                snprintf(dev,sizeof dev,"/dev/mtdblock%d",idx);}fclose(mf);}
        struct timespec ts0,ts1; clock_gettime(CLOCK_MONOTONIC,&ts0);
        int mrc=mount(dev,"/nand2","jffs2",MS_RDONLY,NULL);
        if(mrc!=0){drop_caches();usleep(200000);mrc=mount(dev,"/nand2","jffs2",MS_RDONLY,NULL);}
        clock_gettime(CLOCK_MONOTONIC,&ts1);
        snprintf(b,sizeof b,"NAND %s root jffs2 ro mount rc=%d %ldms errno=%d %s MemAvailable=%ldkB",dev,mrc,
            (long)((ts1.tv_sec-ts0.tv_sec)*1000+(ts1.tv_nsec-ts0.tv_nsec)/1000000),errno,strerror(errno),memavail_kb());
        stage(8,b);
        if(mrc!=0)return -1;
        struct stat st;
        snprintf(b,sizeof b,"NAND /boot/zImage %s /boot/initramfs.cpio.gz %s",
          stat("/nand2/boot/zImage",&st)==0?"ok":"MISSING",
          stat("/nand2/boot/initramfs.cpio.gz",&st)==0?"ok":"absent");
        stage(8,b);
        if(access("/nand2/boot/initramfs.cpio.gz",F_OK)!=0)e->initrd[0]=0;
    }
    size_t klen=0,ilen=0; void *k=readfile(e->kernel,&klen);
    if(!k){snprintf(b,sizeof b,"kernel read FAILED errno=%d %s",errno,strerror(errno));stage(9,b);return -1;}
    void *ird=NULL; if(e->initrd[0]){ird=readfile(e->initrd,&ilen); if(!ird){snprintf(b,sizeof b,"initrd read FAILED errno=%d %s",errno,strerror(errno));stage(9,b);free(k);return -1;}}
    unsigned int magic=0; if(klen>0x28)memcpy(&magic,(char*)k+0x24,4);
    /* Segment layout: every segment mem/memsz MUST be page aligned
       (kexec sanity_check_segment_list returns EADDRNOTAVAIL otherwise;
       the old ATAGS segment at 0xa0000100 was the chain9a errno=99).
       Kernel destination avoids the running kernel reserved region
       (Kernel code/data from /proc/iomem): load zImage at RAM+16MB+32K,
       its decompressor self-relocates to zreladdr 0xa0008000 after the
       old kernel is dead. ATAGS must sit where the running kernel's
       machine_kexec_prepare() computes kernel_r2:
       r2 = start - KEXEC_ARM_ZIMAGE_OFFSET(0x8000)
                  + KEXEC_ARM_ATAGS_OFFSET(0x1000) = kdest-0x7000.
       chain10 put ATAGS at kdest-0x8000+0x100, so r2 pointed 0xf00
       bytes past them into zeros: new kernel saw no ATAG_CORE, fell
       back to defaults, no INITRD2/CMDLINE -> root fs panic.
       Initrd near top of RAM, 1MB margin. */
    unsigned long rend=ram_end();
    unsigned long kres=kernel_reserved_end();
    /* chain14: exact old-kexecboot layout kernel@0xa0008000
       initrd@0xa2000000. chain11a placed initrd at RAM top
       (0xa3308000, iend 0xa3f00000) and unpack lost the tail
       (wav + later cpio entries missing, dropbearmulti damaged);
       same initramfs via old kexecboot is complete. Top-of-RAM
       placement is a suspect (reserved/FB/decompressor workspace),
       so match the proven layout. kexec dest may overlap the
       running kernel: relocate runs from control page, source
       pages are allocated outside all segment dest ranges. */
    unsigned long kdest=0xa0008000UL;
    unsigned long adest=kdest-0x7000UL; /* == kernel_r2, 0xa0001000 */
    unsigned long idest=0xa2000000UL;
    if(ird&&idest+pg(ilen)>rend-0x100000UL){
        idest=(rend-0x100000UL-pg(ilen))&~(unsigned long)(PAGE-1);
    }
    snprintf(b,sizeof b,"layout kdest=%08lx kend=%08lx adest=%08lx atags=%08lx idest=%08lx iend=%08lx kres_end=%08lx ram_end=%08lx",
        kdest,kdest+pg(klen),adest,adest,idest,ird?idest+pg(ilen):idest,kres,rend);
    stage(8,b);
    snprintf(b,sizeof b,"klen=%zu ilen=%zu magic=%08x MemAvailable=%ldkB",
        klen,ilen,magic,memavail_kb());
    stage(8,b);
    if(ird&&(((unsigned char*)ird)[0]!=0x1f||((unsigned char*)ird)[1]!=0x8b))stage(9,"initrd not gzip");
    if(magic!=0x016f2818){stage(9,"bad zImage magic");free(k);free(ird);return -1;}
    if(kdest+pg(klen)>idest&&ird){stage(9,"segment layout overlap kernel/initrd");free(k);free(ird);return -1;}
    /* ATAGS inside a page-aligned segment, at +0x100 */
    static unsigned int atagpage[1024]; memset(atagpage,0,sizeof atagpage);
    unsigned int *atags=atagpage; int i=0;
    atags[i++]=5; atags[i++]=0x54410001; atags[i++]=0; atags[i++]=4096; atags[i++]=0; /* CORE flags/pagesize/rootdev */
    atags[i++]=4; atags[i++]=0x54410002; atags[i++]=rend-0xa0000000UL; atags[i++]=0xa0000000; /* MEM */
    if(ird){atags[i++]=4;atags[i++]=0x54420005;atags[i++]=(unsigned)idest;atags[i++]=ilen;} /* INITRD2 */
    /* Complete cmdline like old kexecboot did: APPEND verbatim plus
       root/rootwait if absent. (mtdparts intentionally not synthesized:
       NAND partitions are defined in corgi.c board file; inventing a
       mtdparts string risks redefining them.) Log final cmdline so
       DHCP/wifi issues can be correlated with what kernel received. */
    static char cmdbuf[768];
    snprintf(cmdbuf,sizeof cmdbuf,"%s",e->append[0]?e->append:"console=tty1 rdinit=/init");
    if(!strstr(cmdbuf,"root=")) strncat(cmdbuf," root=/dev/mmcblk0p1",sizeof cmdbuf-strlen(cmdbuf)-1);
    if(!strstr(cmdbuf,"rootwait")) strncat(cmdbuf," rootwait",sizeof cmdbuf-strlen(cmdbuf)-1);
    {char cb[832];snprintf(cb,sizeof cb,"cmdline=%s",cmdbuf);stage(8,cb);}
    const char *cmd=cmdbuf;
    int cw=(strlen(cmd)+4)/4; atags[i++]=2+cw; atags[i++]=0x54410009;
    memset(&atags[i],0,cw*4); memcpy(&atags[i],cmd,strlen(cmd)); i+=cw;
    atags[i++]=0; atags[i++]=0;
    struct kexec_segment seg[3]; int ns=0;
    seg[ns++]=(struct kexec_segment){k,klen,(void*)kdest,pg(klen)};
    seg[ns++]=(struct kexec_segment){atagpage,PAGE,(void*)adest,PAGE};
    if(ird)seg[ns++]=(struct kexec_segment){ird,ilen,(void*)idest,pg(ilen)};
    /* keep SD mounted through kexec_load */
    if(e->nand){umount("/nand2");drop_caches();
        snprintf(b,sizeof b,"NAND unmounted, caches dropped MemAvailable=%ldkB",memavail_kb());stage(8,b);}
    long r=syscall(__NR_kexec_load,(void*)kdest,ns,seg,0 /*KEXEC_ARCH_DEFAULT*/);
    if(r<0){snprintf(b,sizeof b,"kexec_load failed errno=%d %s MemAvailable=%ldkB",errno,strerror(errno),memavail_kb());stage(9,b);free(k);free(ird);return -1;}
    stage(10,"kexec_load ok, rebooting into kernel");
    sync(); umount("/mnt"); if(e->nand)umount("/nand2");
    reboot(LINUX_REBOOT_CMD_KEXEC);
    snprintf(b,sizeof b,"reboot KEXEC returned errno=%d %s",errno,strerror(errno)); say(b); free(k); free(ird);
    return -1;
}

/* NAND fixed configuration, no scan: sharpslpart gives mtd1=smf,
   mtd2=root, mtd3=home on this machine, and the single supported
   layout is kernel /boot/zImage + optional /boot/initramfs.cpio.gz
   on the JFFS2 root partition. The menu entry is added
   unconditionally; nothing is parsed or mounted at startup (the old
   /proc/mtd parse + JFFS2 probe mount made the menu slow). Selecting
   the entry mounts /dev/mtdblock2 read-only in boot_entry. SD
   entries remain as rescue. Chainloader never writes NAND. */
static int nand_entry(void){
    if(NE>=32)return 0;
    /* NAND is first+default; SD DEFAULT is cleared (no fallback:
       reading NAND just to fall back wastes time, failure returns
       to menu and waits for user input, countdown disabled). */
    for(int i=0;i<NE;i++)E[i].dflt=0;
    memmove(&E[1],&E[0],NE*sizeof E[0]); NE++;
    struct entry *e=&E[0]; memset(e,0,sizeof *e);
    snprintf(e->label,96,"Linux NAND (mtd2 root)");
    snprintf(e->kernel,160,"/boot/zImage");
    snprintf(e->initrd,160,"/boot/initramfs.cpio.gz");
    snprintf(e->append,512,"console=tty1 rdinit=/init quiet loglevel=3 root=/dev/mtdblock2 rootfstype=jffs2 ro rootwait");
    snprintf(e->base,32,"/nand2");
    e->nand=1; e->dflt=1;
    stage(2,"NAND fixed entry first/default mtd2 root (no scan, no fallback)");
    return 1;
}
#ifndef SHELL_TEST
int main(void){
    /* sigaction WITHOUT SA_RESTART: signal() semantics may restart
       waitpid() after the handler, so power_req was only noticed
       after the rescue shell exited (reboot/poweroff delayed). */
    struct sigaction sa; memset(&sa,0,sizeof sa);
    sa.sa_handler=power_handler; sigemptyset(&sa.sa_mask); sa.sa_flags=0;
    sigaction(SIGTERM,&sa,NULL);
    sigaction(SIGUSR1,&sa,NULL);
    sigaction(SIGUSR2,&sa,NULL);
    mount("devtmpfs","/dev","devtmpfs",0,NULL);
    mount("proc","/proc","proc",0,NULL);
    mount("sysfs","/sys","sysfs",0,NULL);
    tty=fopen("/dev/tty1","w");
    {char vb[256];snprintf(vb,sizeof vb,"init started variant=%s",VARIANT);stage(1,vb);}
    /* SD detection overlaps the countdown: do NOT block startup
       waiting for the card (that was a fixed ~5s with no SD).
       Menu shows NAND+Rescue immediately and the countdown runs;
       the menu loop retries SD mount every tick (100ms) and inserts
       SD entries when the card appears. Default timeout applies
       until boot.cfg is parsed (see hotplug block). */
    int mounted=0;
    {char vb[256];snprintf(vb,sizeof vb,"SD async detection, countdown first variant=%s",VARIANT);stage(2,vb);}
    int nand=nand_entry();
    (void)nand;
    if(NE<32){struct entry *e=&E[NE++];memset(e,0,sizeof *e);
        snprintf(e->label,96,"Rescue shell");e->rescue=1;}
    if(NE==1)timeout_s=0; /* only rescue: do not auto-enter shell */
    char b[256]; snprintf(b,sizeof b,"entries=%d timeout=%d fb0=%s",NE,timeout_s,access("/dev/fb0",F_OK)==0?"yes":"no");
    stage(3,b);
    int sel=0; for(int i=0;i<NE;i++)if(E[i].dflt)sel=i;
    /* open evdev keyboards */
    int fds[16],nf=0; DIR *d=opendir("/dev/input");
    if(d){struct dirent *de;while((de=readdir(d))&&nf<16){if(strncmp(de->d_name,"event",5))continue;
        char p[64];snprintf(p,sizeof p,"/dev/input/%s",de->d_name);
        int fd=open(p,O_RDONLY|O_NONBLOCK); if(fd>=0)fds[nf++]=fd;}closedir(d);}
    snprintf(b,sizeof b,"input devices=%d sel=%d",nf,sel); stage(4,b);
    int remain=timeout_s*10; int countdown=timeout_s>0; int sd_mounted=mounted; int scan_tick=0;
    int drawn_sel=-1,drawn_sec=-1,force_full=1;
    for(;;){
        check_power();
        /* SD hotplug: if card was absent at startup (or inserted
           later), retry mount+parse about once a second and refresh
           menu. SD entries are inserted before Rescue shell. */
        if(!sd_mounted&&++scan_tick>=1){scan_tick=0;
            if(access("/dev/mmcblk0",F_OK)==0&&
               (mount("/dev/mmcblk0","/mnt","vfat",0,NULL)==0||
                mount("/dev/mmcblk0p1","/mnt","vfat",0,NULL)==0)){
                sd_mounted=1; int before=NE;
                /* move rescue entry aside if present at end */
                struct entry rescue; int have_rescue=0;
                if(NE>0&&E[NE-1].rescue){rescue=E[NE-1];NE--;have_rescue=1;}
                parse_cfg();
                for(int i=0;i<NE;i++)if(i!=0)E[i].dflt=0;
                if(have_rescue&&NE<32)E[NE++]=rescue;
                if(NE>before){force_full=1;drawn_sel=-1;
                    /* SD appearing must NOT cancel the running NAND
                       countdown (that was the old hotplug behaviour
                       and would defeat overlapping detection when a
                       card is present at power-on). boot.cfg TIMEOUT
                       may only shorten the remaining countdown;
                       TIMEOUT=0 disables it. If the user already
                       stopped the countdown with a key, it stays off. */
                    if(countdown){
                        if(timeout_s<=0)countdown=0;
                        else if(remain>timeout_s*10)remain=timeout_s*10;
                    }
                    stage(3,"SD detected: entries added, countdown continues");}
            }}
        /* Redraw only on selection/countdown change (no flicker);
           force_full after any boot_entry/rescue return does a
           clear-screen full repaint so the menu is always visible. */
        if(force_full||sel!=drawn_sel||(countdown?remain/10:-1)!=drawn_sec){
            int fd=open("/dev/tty1",O_RDWR);
            if(fd>=0){
                char buf[4096]; int o=0;
                if(force_full)o+=snprintf(buf+o,sizeof buf-o,"\033[0m\033[?25h\033[r\033[2J\033[3J\033[H");
                else o+=snprintf(buf+o,sizeof buf-o,"\033[H");
                if(countdown)o+=snprintf(buf+o,sizeof buf-o,"Chainloader (Up/Down+OK, %ds, any key stops)\033[K\r\n",remain/10);
                else o+=snprintf(buf+o,sizeof buf-o,"Chainloader (Up/Down+OK, R=rescue)\033[K\r\n");
                for(int i=0;i<NE;i++)o+=snprintf(buf+o,sizeof buf-o,"%s %s%s\033[K\r\n",i==sel?">":" ",E[i].label,E[i].dflt?" (default)":"");
                o+=snprintf(buf+o,sizeof buf-o,"\033[J");
                if(write(fd,buf,o)<0){}
                close(fd);
            }
            drawn_sel=sel; drawn_sec=countdown?remain/10:-1; force_full=0;
        }
        usleep(100000);
        int booted=0;
        for(int i=0;i<nf&&!booted;i++){struct input_event ev; int budget=64;
            while(budget-->0&&read(fds[i],&ev,sizeof ev)==sizeof ev){
                if(ev.type!=EV_KEY||ev.value!=1)continue;
                countdown=0; /* any key cancels auto-boot */
                if(ev.code==KEY_DOWN||ev.code==KEY_F8)sel=(sel+1)%NE;
                else if(ev.code==KEY_UP||ev.code==KEY_F7)sel=(sel+NE-1)%NE;
                else if(ev.code==KEY_ENTER||ev.code==KEY_KPENTER||ev.code==KEY_F11){boot_entry(&E[sel]);booted=1;break;}
                else if(ev.code==KEY_R){for(int j=0;j<NE;j++)if(E[j].rescue){sel=j;boot_entry(&E[sel]);booted=1;break;}break;}
                else if(ev.code>=KEY_1&&ev.code<KEY_1+NE){sel=ev.code-KEY_1;boot_entry(&E[sel]);booted=1;break;}
            }}
        if(!booted&&countdown&&--remain<=0){boot_entry(&E[sel]);booted=1;}
        if(booted){
            /* Keystrokes typed in rescue shell (e.g. exit+Enter) queue
               up in evdev while init is not reading; drain them so the
               buffered KEY_R/KEY_ENTER cannot re-enter rescue or boot
               an entry. Countdown stays disabled after any return.
               Paint the menu FIRST (full clear) so it is visible even
               if input is flooding, then bounded-drain, then repaint. */
            countdown=0;remain=0;force_full=1;drawn_sel=-1;drawn_sec=-1;
            tty_reset_clear();
            /* immediate full repaint next loop turn; drain now bounded */
            drain_evdev(fds,nf);
            usleep(150000);
            drain_evdev(fds,nf);
        }
    }
}

#endif
#ifdef SHELL_TEST
int main(void){return rescue_shell();}
#endif
