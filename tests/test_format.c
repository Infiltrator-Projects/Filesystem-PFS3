/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include <infiltratr/filesystem_module_v2.h>
#include <infiltratr/filesystem_format_choices_v2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <dlfcn.h>
#include <sys/random.h>
#include <time.h>
typedef struct {int fd;uint32_t sector;uint64_t bytes;unsigned writes,fail_flush;} Media;
static int rd(void *ctx,uint64_t at,void *p,uint32_t n)
{
    Media *m=ctx;
    if(at%m->sector || n%m->sector || n>m->sector || at>m->bytes || n>m->bytes-at)return -1;
    return pread(m->fd,p,n,(off_t)at)==(ssize_t)n?0:-1;
}
static int wr(void *ctx,uint64_t at,const void *p,uint32_t n)
{
    Media *m=ctx;
    if(at%m->sector || n%m->sector || n>m->sector || at>m->bytes || n>m->bytes-at)return -1;
    ++m->writes;
    return pwrite(m->fd,p,n,(off_t)at)==(ssize_t)n?0:-1;
}
static int flush(void *ctx){
    Media *m=ctx;
    if(fsync(m->fd))return -1;
    return m->fail_flush&&!--m->fail_flush?-1:0;
}
static void *allocate(void *ctx,size_t n){(void)ctx;return malloc(n);}
static void release(void *ctx,void *p){(void)ctx;free(p);}
static int entropy(void *ctx,void *p,uint32_t n)
{(void)ctx;return getrandom(p,n,0)==(ssize_t)n?0:-1;}
static uint32_t word(const unsigned char *p)
{return ((uint32_t)p[0]<<24)|((uint32_t)p[1]<<16)|((uint32_t)p[2]<<8)|p[3];}
static uint64_t clock_ns(clockid_t id)
{
    struct timespec ts;
    if(clock_gettime(id,&ts)!=0)return 0u;
    return (uint64_t)ts.tv_sec*1000000000ull+(uint64_t)ts.tv_nsec;
}
static uint64_t real_ns(void *ctx){(void)ctx;return clock_ns(CLOCK_REALTIME);}
static uint64_t mono_ns(void *ctx){(void)ctx;return clock_ns(CLOCK_MONOTONIC);}
static int cancelled(void *ctx){(void)ctx;return 0;}
#define CHECK(x) do {if(!(x)){fprintf(stderr,"PFS3 format line %d: %s\n",__LINE__,#x);goto done;}}while(0)
int main(int argc,char **argv)
{
    if(argc!=5)return 2;
    void *lib=dlopen(argv[1],RTLD_NOW|RTLD_LOCAL);
    if(!lib){fprintf(stderr,"%s\n",dlerror());return 2;}
    IfsFsModuleApiEntryV2 get=NULL;
    void *symbol=dlsym(lib,IFS_FS_COMMON_EXPORT_V2);
    if(!symbol || sizeof(get)!=sizeof(symbol))return 2;
    memcpy(&get,&symbol,sizeof(get));
    const IfsFsModuleApiV2 *api=get();
    if(!ifs_fs_api_v2_valid(api,"pfs3"))return 2;
    const IfsFsFormatChoicesOpsV2 *choices=ifs_fs_format_choices_v2(api);
    if(!choices)return 1;
    const uint32_t variants[]={1u,2u};
    IfsFsFormatChoiceV2 choice={.structure_bytes=sizeof choice};
    for(uint32_t i=0;i<2u;++i) {
        if(choices->get_choice(i,&choice)!=IFS_FS_OK ||
           !ifs_fs_format_choice_v2_valid(&choice) ||
           choice.profile.format_variant!=variants[i] ||
           choice.profile.probe_variant!=variants[i] ||
           choice.alternate_probe_variant!=variants[i])return 1;
    }
    if(choices->get_choice(2u,&choice)!=IFS_FS_END)return 1;
    const IfsFsCoreOpsV2 *core=(const void*)ifs_fs_group_v2(api,IFS_FS_GROUP_CORE);
    const IfsFsVolumeOpsV2 *vol=(const void*)ifs_fs_group_v2(api,IFS_FS_GROUP_VOLUME);
    if(!core || !vol || !vol->format)return 2;
    Media m={.sector=(uint32_t)strtoul(argv[4],NULL,10),.bytes=128ull*1024u*1024u};
    uint32_t variant=(uint32_t)strtoul(argv[3],NULL,10);
    m.fd=open(argv[2],O_CREAT|O_EXCL|O_NOFOLLOW|O_RDWR,0600);
    if(m.fd<0)return 2;
    int result=1;
    CHECK(ftruncate(m.fd,(off_t)m.bytes)==0);
    IfsFsHostRuntimeV2 h={
        .abi_version=IFS_FS_HOST_ABI_V2,.structure_bytes=sizeof(h),
        .capabilities=IFS_FS_HOST_EXCLUSIVE|IFS_FS_HOST_DURABLE|
                      IFS_FS_HOST_CLOCK|IFS_FS_HOST_CANCEL,
        .volume_bytes=m.bytes,.logical_sector_bytes=m.sector,
        .physical_sector_bytes=m.sector,.maximum_transfer_bytes=m.sector,
        .context=&m,.read_at=rd,.write_at=wr,.flush=flush,
        .allocate=allocate,.release=release,.random_bytes=entropy,
        .monotonic_ns=mono_ns,.realtime_ns=real_ns,.cancelled=cancelled
    },ro=h;
    ro.capabilities=IFS_FS_HOST_READ_ONLY|IFS_FS_HOST_CLOCK|IFS_FS_HOST_CANCEL;
    ro.write_at=NULL;ro.flush=NULL;
    CHECK(ifs_fs_host_v2_valid(&h) && ifs_fs_host_v2_valid(&ro));
    CHECK(vol->format(&ro,variant,"NativePFS",0u)==IFS_FS_ACCESS);
    CHECK(vol->format(&h,3u,"NativePFS",0u)==IFS_FS_UNSUPPORTED);
    CHECK(vol->format(&h,variant,"Invalid:Name",0u)==IFS_FS_INVALID);
    CHECK(!m.writes);
    CHECK(vol->format(&h,variant,"NativePFS",0u)==IFS_FS_OK);
    uint32_t detected=0;void *mount=NULL;
    IfsFsVolumeInfoV2 info={.structure_bytes=sizeof(info)};
    char name[128];
    IfsFsEntryV2 entry={.structure_bytes=sizeof(entry),.name=name,.name_capacity=sizeof(name)};
    CHECK(core->probe(&ro,&detected)==IFS_FS_OK && detected==variant);
    CHECK(core->mount(&ro,&mount,&info)==IFS_FS_OK && mount);
    CHECK(info.variant==variant && info.total_bytes==m.bytes &&
          info.free_bytes>0u && info.free_bytes<m.bytes);
    char label[64];
    uint32_t label_bytes=UINT32_MAX;
    CHECK(vol->label && !vol->set_label &&
          vol->label(mount,label,sizeof(label),&label_bytes)==IFS_FS_OK &&
          label_bytes==9u && !strcmp(label,"NativePFS"));
    CHECK(core->stat(mount,"/",&entry)==IFS_FS_OK && entry.type==IFS_FS_ENTRY_DIRECTORY);
    CHECK(core->directory_entry(mount,"/",0u,&entry)==IFS_FS_END);
    CHECK(vol->format(&h,variant,"NativePFS",0u)==IFS_FS_BUSY);
    CHECK(core->unmount(mount)==IFS_FS_OK);
    CHECK(core->mount(&h,&mount,&info)==IFS_FS_OK && mount);
    uint64_t errors=UINT64_MAX;
    CHECK(vol->check(mount,0,&errors)==IFS_FS_OK && !errors);
    CHECK(core->unmount(mount)==IFS_FS_OK);
    unsigned char root[512],boot[512];
    CHECK(pread(m.fd,root,sizeof(root),1024)==(ssize_t)sizeof(root));
    CHECK(pread(m.fd,boot,sizeof(boot),0)==(ssize_t)sizeof(boot));
    CHECK(word(boot)==0x50465301u && word(root)==(0x50465300u|variant));
    CHECK(word(root+4)==(variant==2u?0xf7fu:0x77fu));
    /* Independently count the reserved and general allocation bitmaps
     * using on-disk geometry, not the provider's cached free summary. */
    uint32_t reserved=(word(root+52)-word(root+56)+1u)/2u;
    uint32_t free_data=word(root+68),first_data=word(root+52)+1u;
    CHECK(first_data+free_data==m.bytes/512u);
    unsigned char *bitmap=malloc((reserved+7u)/8u);
    CHECK(bitmap);
    CHECK(pread(m.fd,bitmap,(reserved+7u)/8u,1548)==(ssize_t)((reserved+7u)/8u));
    uint32_t free_reserved=0;
    for(uint32_t i=0;i<reserved;++i)free_reserved+=(bitmap[i/8u]>>(7u-i%8u))&1u;
    free(bitmap);
    CHECK(free_reserved==word(root+60));
    uint32_t counted=0u;
    for(uint32_t group=0u;group<5u;++group) {
        uint32_t ptr=word(root+96u+4u*group);
        if(!ptr)break;
        unsigned char index[1024],map[1024];
        CHECK(pread(m.fd,index,sizeof(index),(off_t)ptr*512)==(ssize_t)sizeof(index));
        CHECK(index[0]=='M' && index[1]=='I');
        for(uint32_t j=0;j<253u;++j) {
            uint32_t bm=word(index+12u+4u*j);
            if(!bm)break;
            CHECK(pread(m.fd,map,sizeof(map),(off_t)bm*512)==(ssize_t)sizeof(map));
            CHECK(map[0]=='B' && map[1]=='M');
            for(uint32_t bit=0;bit<8096u;++bit)
                counted+=(map[12u+bit/8u]>>(7u-bit%8u))&1u;
        }
    }
    CHECK(counted==free_data && info.free_bytes==(uint64_t)counted*512u);
    const IfsFsDefragOpsV2 *d=(const void*)ifs_fs_group_v2(api,IFS_FS_GROUP_DEFRAG);
    CHECK(d&&d->recover&&d->verify&&d->execute&&d->plan&&d->release_plan);
    CHECK(core->mount(&h,&mount,&info)==IFS_FS_OK);
    void *peer=NULL;
    CHECK(core->mount(&ro,&peer,&info)==IFS_FS_BUSY&&!peer);
    CHECK(vol->format(&h,variant,"Busy",0)==IFS_FS_BUSY);
    CHECK(core->create(mount,"/PROOF",IFS_FS_ENTRY_FILE)==IFS_FS_OK);
    CHECK(core->create(mount,"/proof",IFS_FS_ENTRY_FILE)==IFS_FS_EXISTS);
    unsigned before=m.writes;
    CHECK(core->create(mount,"/other/name",IFS_FS_ENTRY_FILE)==IFS_FS_NOT_FOUND);
    CHECK(core->create(mount,"/PROOF/name",IFS_FS_ENTRY_FILE)==IFS_FS_NOT_FOUND);
    CHECK(m.writes==before);
    unsigned char payload[1025]={0},actual[1025];
    for(unsigned i=0;i<sizeof(payload);i++)payload[i]=(unsigned char)(i*19+3);
    CHECK(core->write(mount,"/proof",0,payload,512)==IFS_FS_OK);
    CHECK(core->create(mount,"/BLOCKER",IFS_FS_ENTRY_FILE)==IFS_FS_OK);
    CHECK(core->write(mount,"/BLOCKER",0,payload,512)==IFS_FS_OK);
    CHECK(core->write(mount,"/PROOF",512,payload+512,513)==IFS_FS_OK);
    CHECK(core->unmount(mount)==IFS_FS_OK);
    /* A failed barrier must never permit a mixture of old and new bytes.
     * Close the session so that recovery cannot use a saved plan. */
    for(unsigned trial=1;trial<=4;trial++){
        CHECK(core->mount(&h,&mount,&info)==IFS_FS_OK);
        m.fail_flush=trial;
        unsigned char replacement[3]={51,(unsigned char)trial,77};
        CHECK(core->write(mount,"/PROOF",511,replacement,3)==IFS_FS_IO_ERROR);
        CHECK(!m.fail_flush&&core->unmount(mount)==IFS_FS_OK);
        if(trial>=3)memcpy(payload+511,replacement,3);
        CHECK(core->mount(&h,&mount,&info)==IFS_FS_OK);
        uint64_t fixed=UINT64_MAX;
        CHECK(d->recover(mount,0,&fixed)==IFS_FS_OK&&fixed==(trial==2||trial==3));
        CHECK(d->recover(mount,0,&fixed)==IFS_FS_OK&&!fixed);
        CHECK(core->read(mount,"/PROOF",0,actual,sizeof(actual))==IFS_FS_OK);
        CHECK(!memcmp(actual,payload,sizeof(actual)));
        CHECK(vol->check(mount,0,&errors)==IFS_FS_OK&&!errors);
        CHECK(core->unmount(mount)==IFS_FS_OK);
    }
    CHECK(core->mount(&h,&mount,&info)==IFS_FS_OK);
    void *plan=NULL;uint64_t moved=0;
    CHECK(d->plan(mount,"/",10,&plan)==IFS_FS_OK&&plan);
    CHECK(core->unmount(mount)==IFS_FS_BUSY);
    CHECK(core->create(mount,"/busy",IFS_FS_ENTRY_FILE)==IFS_FS_BUSY);
    CHECK(d->execute(mount,plan,&moved)==IFS_FS_OK&&moved>=sizeof(payload));
    CHECK(d->verify(mount,plan)==IFS_FS_OK);d->release_plan(mount,plan);
    CHECK(core->write(mount,"/PROOF",0,"P",1)==IFS_FS_OK);payload[0]='P';
    CHECK(vol->sync(mount)==IFS_FS_OK&&core->unmount(mount)==IFS_FS_OK);
    CHECK(core->mount(&ro,&mount,&info)==IFS_FS_OK);
    CHECK(core->write(mount,"/PROOF",0,payload,1)==IFS_FS_ACCESS);
    CHECK(core->read(mount,"/PROOF",0,actual,sizeof(actual))==IFS_FS_OK);
    CHECK(!memcmp(actual,payload,sizeof(actual)));
    CHECK(core->unmount(mount)==IFS_FS_OK);
    /* Two directories and a file under the same name in different
     * namespaces. Exercise both sides of the durable root switch. */
    CHECK(core->mount(&h,&mount,&info)==IFS_FS_OK);
    CHECK(core->create(mount,"/STAGE",IFS_FS_ENTRY_DIRECTORY)==IFS_FS_OK);
    CHECK(core->create(mount,"/stage/bin",IFS_FS_ENTRY_DIRECTORY)==IFS_FS_OK);
    CHECK(core->create(mount,"/BOOT",IFS_FS_ENTRY_DIRECTORY)==IFS_FS_OK);
    CHECK(core->create(mount,"/STAGE/BIN/PROOF",IFS_FS_ENTRY_FILE)==IFS_FS_OK);
    CHECK(core->write(mount,"/STAGE/bin/proof",0,payload,512)==IFS_FS_OK);
    CHECK(core->create(mount,"/BOOT/tmp",IFS_FS_ENTRY_FILE)==IFS_FS_OK);
    CHECK(core->write(mount,"/BOOT/tmp",0,payload,512)==IFS_FS_OK);
    CHECK(core->write(mount,"/STAGE/bin/proof",512,payload+512,513)==IFS_FS_OK);
    before=m.writes;
    CHECK(core->create(mount,"/stage/BIN/proof",IFS_FS_ENTRY_DIRECTORY)==IFS_FS_EXISTS);
    CHECK(core->rename(mount,"/STAGE","/stage/bin/child")==IFS_FS_INVALID);
    CHECK(core->rename(mount,"/STAGE/bin","/boot/TMP")==IFS_FS_EXISTS);
    CHECK(core->remove(mount,"/STAGE/bin")==IFS_FS_BUSY);
    CHECK(core->truncate(mount,"/STAGE",3)==IFS_FS_INVALID);
    CHECK(core->write(mount,"/boot",0,payload,1)==IFS_FS_INVALID);
    CHECK(core->create(mount,"/BOOT/../x",IFS_FS_ENTRY_FILE)==IFS_FS_INVALID);
    CHECK(m.writes==before);
    CHECK(d->plan(mount,"/stage",10,&plan)==IFS_FS_OK);
    CHECK(d->execute(mount,plan,&moved)==IFS_FS_OK&&moved==sizeof(payload));
    CHECK(d->verify(mount,plan)==IFS_FS_OK);d->release_plan(mount,plan);
    for(unsigned trial=2;trial<=3;trial++){
        m.fail_flush=trial;
        CHECK(core->rename(mount,"/stage/BIN","/BOOT/TOOLS")==IFS_FS_IO_ERROR);
        CHECK(!m.fail_flush&&core->unmount(mount)==IFS_FS_OK);
        CHECK(core->mount(&h,&mount,&info)==IFS_FS_OK);
        uint64_t fixed=0;
        CHECK(d->recover(mount,0,&fixed)==IFS_FS_OK&&fixed==1);
        CHECK(d->recover(mount,0,&fixed)==IFS_FS_OK&&!fixed);
        const char *old="/STAGE/bin/PROOF",*newpath="/BOOT/TOOLS/PROOF";
        CHECK(core->stat(mount,trial==2?newpath:old,&entry)==IFS_FS_NOT_FOUND);
        CHECK(core->read(mount,trial==2?old:newpath,0,actual,sizeof(actual))==IFS_FS_OK);
        CHECK(!memcmp(payload,actual,sizeof(payload)));
        CHECK(vol->check(mount,0,&errors)==IFS_FS_OK&&!errors);
    }
    CHECK(core->remove(mount,"/stage")==IFS_FS_OK);
    CHECK(core->remove(mount,"/boot/tmp")==IFS_FS_OK);
    CHECK(core->create(mount,"/BOOT/TEMP",IFS_FS_ENTRY_DIRECTORY)==IFS_FS_OK);
    CHECK(core->rename(mount,"/BOOT/TOOLS/proof","/boot/temp/data")==IFS_FS_OK);
    CHECK(core->truncate(mount,"/boot/temp/data",512)==IFS_FS_OK);
    CHECK(core->write(mount,"/boot/temp/data",512,payload+512,513)==IFS_FS_OK);
    CHECK(core->rename(mount,"/boot/temp/data","/boot/tools/NESTED")==IFS_FS_OK);
    CHECK(core->remove(mount,"/boot/temp")==IFS_FS_OK);
    CHECK(core->unmount(mount)==IFS_FS_OK);
    CHECK(core->mount(&ro,&mount,&info)==IFS_FS_OK);
    CHECK(core->directory_entry(mount,"/boot",0,&entry)==IFS_FS_OK&&
          entry.type==IFS_FS_ENTRY_DIRECTORY&&!strcmp(entry.name,"TOOLS"));
    CHECK(core->directory_entry(mount,"/boot",1,&entry)==IFS_FS_END);
    CHECK(core->read(mount,"/boot/tools/nested",0,actual,sizeof(actual))==IFS_FS_OK);
    CHECK(!memcmp(payload,actual,sizeof(payload)));
    CHECK(core->unmount(mount)==IFS_FS_OK);
    /* Verify the native reserved count, anode references and parent
     * directly. An incorrect parent must refuse writes before recovery. */
    CHECK(pread(m.fd,root,512,1024)==512);
    CHECK(word(root+60)==free_reserved-2);
    unsigned char ib[1024],ab[1024],db[1024];
    CHECK(pread(m.fd,ib,1024,(off_t)word(root+116)*512)==1024);
    CHECK(pread(m.fd,ab,1024,(off_t)word(ib+12)*512)==1024);
    off_t child=(off_t)word(ab+16+12*9+4)*512;
    CHECK(pread(m.fd,db,1024,child)==1024);
    CHECK(word(db)==0x44420000&&word(db+12)==9&&word(db+16)==10);
    unsigned char invalid_parent[4]={0,0,0,9};
    CHECK(pwrite(m.fd,invalid_parent,4,child+16)==4);
    before=m.writes;
    CHECK(core->mount(&h,&mount,&info)==IFS_FS_CORRUPT&&!mount&&m.writes==before);
    CHECK(pwrite(m.fd,db+16,4,child+16)==4&&fsync(m.fd)==0);
    CHECK(core->mount(&h,&mount,&info)==IFS_FS_OK);
    CHECK(vol->check(mount,0,&errors)==IFS_FS_OK&&!errors);
    CHECK(core->unmount(mount)==IFS_FS_OK);
    printf("PFS%u sector=%u nested directories, cross-parent moves, allocation and recovery PASS\n",variant,m.sector);
    /* Each 107-byte name occupies a 128-byte native directory entry.
     * Add two DBs at the root and one in the nested directory. */
    {
        char paths[27][120],moved_path[120];
        CHECK(!core->mount(&h,&mount,&info));
        for(unsigned i=0;i<27;i++){
            unsigned prefix=i<18?1u:12u;
            memcpy(paths[i],i<18?"/":"/BOOT/TOOLS/",prefix);
            char *p=paths[i]+prefix;
            memset(p,'x',107);p[107]=0;
            p[0]=(char)('A'+i/26);p[1]=(char)('A'+i%26);
            CHECK(!core->create(mount,paths[i],IFS_FS_ENTRY_FILE));
        }
        before=m.writes;
        CHECK(core->create(mount,"/FULL",IFS_FS_ENTRY_FILE)==IFS_FS_NO_SPACE);
        CHECK(core->create(mount,paths[26],IFS_FS_ENTRY_FILE)==IFS_FS_EXISTS&&m.writes==before);
        CHECK(!core->write(mount,paths[17],0,payload,sizeof payload));
        CHECK(!core->write(mount,paths[26],0,payload,sizeof payload));
        CHECK(!vol->check(mount,0,&errors)&&!errors);
        CHECK(!core->unmount(mount));
        CHECK(!core->mount(&ro,&mount,&info));
        CHECK(!core->directory_entry(mount,"/",20,&entry)&&!strcmp(entry.name,paths[17]+1));
        CHECK(core->directory_entry(mount,"/",21,&entry)==IFS_FS_END);
        CHECK(!core->directory_entry(mount,"/boot/tools",9,&entry)&&!strcmp(entry.name,paths[26]+12));
        CHECK(!core->read(mount,paths[17],0,actual,sizeof actual)&&!memcmp(payload,actual,sizeof actual));
        CHECK(!core->unmount(mount));
        CHECK(pread(m.fd,root,512,1024)==512&&word(root+60)==free_reserved-5);
        CHECK(pread(m.fd,ib,1024,(off_t)word(root+116)*512)==1024);
        off_t abase=(off_t)word(ib+12)*512;
        CHECK(pread(m.fd,ab,1024,abase)==1024);
        unsigned id=word(ab+16+12*5+8);
        CHECK(id>=80&&id<84&&word(ab+16+12*id)==1);
        CHECK(pread(m.fd,db,1024,(off_t)word(ab+16+12*id+4)*512)==1024);
        CHECK(word(db)==0x44420000&&word(db+12)==5&&!word(db+16));
        /* A loop must fail before any copy or attempted repair. */
        off_t link_at=abase+16+12*id+8;
        CHECK(pwrite(m.fd,ab+16+12*5+8,4,link_at)==4);
        before=m.writes;
        CHECK(core->mount(&h,&mount,&info)==IFS_FS_CORRUPT&&!mount&&m.writes==before);
        CHECK(pwrite(m.fd,ab+16+12*id+8,4,link_at)==4);
        CHECK(!core->mount(&h,&mount,&info));
        memcpy(moved_path,"/Export/",8);memcpy(moved_path+8,paths[26]+12,108);
        for(unsigned trial=2;trial<=3;trial++){
            m.fail_flush=trial;
            CHECK(core->rename(mount,"/Boot/Tools","/Export")==IFS_FS_IO_ERROR);
            CHECK(!m.fail_flush&&!core->unmount(mount));
            CHECK(!core->mount(&h,&mount,&info));
            uint64_t fixed=0;
            CHECK(!d->recover(mount,0,&fixed)&&fixed==1);
            CHECK(!d->recover(mount,0,&fixed)&&!fixed);
            CHECK(!core->read(mount,trial==2?paths[26]:moved_path,0,actual,sizeof actual));
            CHECK(!memcmp(payload,actual,sizeof actual));
            CHECK(core->stat(mount,trial==2?moved_path:paths[26],&entry)==IFS_FS_NOT_FOUND);
        }
        CHECK(!d->plan(mount,"/Export",10,&plan));
        CHECK(!d->execute(mount,plan,&moved)&&!d->verify(mount,plan));
        d->release_plan(mount,plan);
        CHECK(!core->rename(mount,"/Export","/Boot/TOOLS"));
        CHECK(!core->read(mount,paths[26],0,actual,sizeof actual)&&!memcmp(payload,actual,sizeof actual));
        for(unsigned i=0;i<27;i++)CHECK(!core->remove(mount,paths[i]));
        CHECK(!vol->check(mount,0,&errors)&&!errors);
        CHECK(!core->unmount(mount));
        CHECK(pread(m.fd,root,512,1024)==512&&word(root+60)==free_reserved-2);
        CHECK(!core->mount(&ro,&mount,&info));
        CHECK(!core->read(mount,"/BOOT/TOOLS/NESTED",0,actual,sizeof actual));
        CHECK(!memcmp(payload,actual,sizeof actual)&&!core->unmount(mount));
        printf("PFS%u sector=%u chained directories, cycle detection, replay and reclamation PASS\n",variant,m.sector);
    }
    /* Deliberately free one owned sector. Refuse a writable mount and
     * prove that rejecting broken ownership does not issue a repair. */
    CHECK(pread(m.fd,root,sizeof(root),1024)==(ssize_t)sizeof(root));
    unsigned char idx[1024],bits[1024];
    CHECK(pread(m.fd,idx,1024,(off_t)word(root+96)*512)==1024);
    off_t bm=(off_t)word(idx+12)*512;
    CHECK(pread(m.fd,bits,1024,bm)==1024);
    unsigned bit=12;
    while(bit<1024&&bits[bit]==255)bit++;
    CHECK(bit<1024);
    unsigned char bad=255;
    CHECK(pwrite(m.fd,&bad,1,bm+bit)==1);
    unsigned writes=m.writes;
    CHECK(core->mount(&h,&mount,&info)==IFS_FS_CORRUPT&&!mount&&m.writes==writes);
    CHECK(pwrite(m.fd,bits+bit,1,bm+bit)==1&&fsync(m.fd)==0);
    printf("PFS%u allocation census, failed barriers, relocation, recovery and file bytes PASS\n",variant);
    result=0;
done:
    close(m.fd);dlclose(lib);
    if(result)unlink(argv[2]);
    return result;
}
