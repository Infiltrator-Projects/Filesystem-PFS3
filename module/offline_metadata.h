/* SPDX-License-Identifier: GPL-3.0-or-later
 * Offline PFS1/PFS2 direct-index metadata. Accept only the closed geometry
 * produced by format_impl. Never infer free sectors from missing owners. */
#include <infiltratr/filesystem_block_map_v2.h>
enum { B=512, FILE_MAX=32, RUN_MAX=78, ROOT_MAX=8192, FIRST_FILE=6, EXTRA=38 };
typedef struct {unsigned key,n;} Span;
typedef struct {unsigned node,pos,first,number;uint64_t size;} Regular;
typedef struct {
    const IfsFsHostRuntimeV2 *host;
    unsigned total,reserved,cluster,base,maps,indices,width,bank,stamp,free;
    unsigned interrupted,end,files,runs_used;
    Span runs[RUN_MAX];
    Regular file[FILE_MAX];
    uint8_t root[ROOT_MAX];
    uint8_t meta[];
} Medium;
static uint32_t word32(const uint8_t *p)
{return (uint32_t)p[0]<<24|(uint32_t)p[1]<<16|(uint32_t)p[2]<<8|p[3];}
static uint32_t word16(const uint8_t *p){return (uint32_t)p[0]<<8|p[1];}
static int zeros(const uint8_t *a,unsigned n)
{while(n--)if(*a++)return 0;return 1;}
static void discard_memory(const IfsFsHostRuntimeV2 *h,void *p)
{if(p)h->release(h->context,p);}
static int cancelled_update(const Medium *m)
{return m->host->cancelled&&m->host->cancelled(m->host->context);}
static unsigned block_count(uint64_t size){return (unsigned)((size+B-1)/B);}
static unsigned sector(const Medium *m,unsigned slot)
{return 2+2*(m->cluster+m->bank*m->width+slot);}
static unsigned mi_slot(unsigned i){return 1+(1+FMT_POINTERS)*i;}
static unsigned bm_slot(unsigned i){return 2+i+i/FMT_POINTERS;}
static unsigned ib_slot(const Medium *m){return 1+m->indices+m->maps;}
static uint8_t *record(Medium *m,unsigned slot){return m->meta+slot*FMT_RESERVED;}
static uint8_t *an(Medium *m,unsigned node){return record(m,ib_slot(m)+1)+16+12*node;}
static uint8_t *directory(Medium *m){return record(m,ib_slot(m)+2);}
static int contains_run(const Medium *m,unsigned at,unsigned n)
{return at>=m->base&&at<=m->total&&n<=m->total-at;}
static unsigned available(const Medium *m,unsigned b)
{
    unsigned n=b-m->base,bit=n%FMT_BITS;
    return (m->meta[bm_slot(n/FMT_BITS)*FMT_RESERVED+12+bit/8]>>(7-bit%8))&1;
}
static int all_free(const Medium *m,unsigned start,unsigned count)
{
    if(!contains_run(m,start,count))return 0;
    for(unsigned i=0;i<count;i++)if(!available(m,start+i))return 0;
    return 1;
}
static void assign(Medium *m,unsigned b,int free_space)
{
    unsigned n=b-m->base,bit=n%FMT_BITS;
    uint8_t *p=record(m,bm_slot(n/FMT_BITS))+12+bit/8,mask=(uint8_t)(128u>>(bit%8));
    if(free_space)*p|=mask;else *p&=(uint8_t)~mask;
}
static unsigned fold(unsigned a){return a>='a'&&a<='z'?a-32:a;}
static int lookup_regular(Medium *m,const char *name)
{
    size_t n=strlen(name);
    for(unsigned i=0;i<m->files;i++){
        const uint8_t *d=directory(m)+m->file[i].pos;
        if(n!=d[17])continue;
        unsigned j=0;
        while(j<n&&fold(d[18+j])==fold((uint8_t)name[j]))j++;
        if(j==n)return (int)i;
    }
    return -1;
}
static unsigned entry_length(unsigned n){return (22+n)&~1u;}
static int census(Medium *m)
{
    uint8_t used[84]={0};uint8_t *db=directory(m);
    unsigned pos=20,owned=0;
    m->files=m->runs_used=0;
    while(pos<FMT_RESERVED&&db[pos]){
        IfsPfs3DirEntryView e;
        uint8_t *d=db+pos;
        if(ifs_pfs3_decode_directory_entry(d,FMT_RESERVED-pos,1,&e)!=IFS_PFS3_DIRENTRY_OK)
            return IFS_FS_CORRUPT;
        if(m->files>=FILE_MAX||e.type!=-3||e.comment_length||e.extra_flags||e.protection||
           e.record_bytes!=entry_length(e.name_length)||!e.name_length||
           e.anode!=m->files+FIRST_FILE)return IFS_FS_UNSUPPORTED;
        for(unsigned j=0;j<e.name_length;j++)
            if(d[18+j]<32||d[18+j]>126||d[18+j]==':'||d[18+j]=='/')return IFS_FS_UNSUPPORTED;
        if(lookup_regular(m,(const char *)d+18)>=0)return IFS_FS_CORRUPT;
        Regular *f=m->file+m->files++;
        *f=(Regular){e.anode,pos,m->runs_used,0,e.file_size_low};
        unsigned left=block_count(f->size),id=e.anode;
        do {
            if(id>=84||used[id]||(id!=f->node&&id<EXTRA))return IFS_FS_CORRUPT;
            used[id]=1;
            uint8_t *p=an(m,id);
            Span x={word32(p+4),word32(p)};
            id=word32(p+8);
            if(!left&&!f->size&&!x.n&&x.key==UINT32_MAX&&!id)break;
            if(!x.n||x.n>left||!contains_run(m,x.key,x.n)||m->runs_used>=RUN_MAX)
                return IFS_FS_CORRUPT;
            for(unsigned i=0;i<m->runs_used;i++){
                Span y=m->runs[i];
                if(x.key<y.key+y.n&&y.key<x.key+x.n)return IFS_FS_CORRUPT;
            }
            m->runs[m->runs_used++]=x;f->number++;left-=x.n;owned+=x.n;
        }while(id);
        if(left)return IFS_FS_CORRUPT;
        pos+=e.record_bytes;
    }
    if(pos==FMT_RESERVED||!zeros(db+pos,FMT_RESERVED-pos))return IFS_FS_CORRUPT;
    m->end=pos;
    for(unsigned i=FIRST_FILE;i<84;i++)if(!used[i]&&!zeros(an(m,i),12))return IFS_FS_CORRUPT;
    return m->free==m->total-m->base-owned?IFS_FS_OK:IFS_FS_CORRUPT;
}
/* Rebuild the expected free map from the complete anode census, a bitmap
 * at a time, including every unused bit in the final partial map. */
static int reconcile(Medium *m)
{
    for(unsigned i=0;i<m->maps;i++){
        uint8_t expected[FMT_BITS/8]={0};
        unsigned lo=m->base+i*FMT_BITS,hi=lo+FMT_BITS;
        if(hi>m->total)hi=m->total;
        memset(expected,255,(hi-lo)/8);
        for(unsigned b=(hi-lo)&~7u;b<hi-lo;b++)fmt_set(expected,b);
        for(unsigned j=0;j<m->runs_used;j++){
            Span x=m->runs[j];
            if(x.key+x.n<=lo||x.key>=hi)continue;
            unsigned a=(x.key<lo?lo:x.key)-lo,z=(x.key+x.n>hi?hi:x.key+x.n)-lo;
            while(a<z&&a%8){expected[a/8]&=(uint8_t)~(128u>>(a%8));a++;}
            if(z-a>=8){memset(expected+a/8,0,(z-a)/8);a+=((z-a)/8)*8;}
            while(a<z){expected[a/8]&=(uint8_t)~(128u>>(a%8));a++;}
        }
        if(memcmp(expected,record(m,bm_slot(i))+12,sizeof(expected)))return IFS_FS_CORRUPT;
    }
    return IFS_FS_OK;
}
