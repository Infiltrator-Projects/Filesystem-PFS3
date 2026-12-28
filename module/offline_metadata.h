/* SPDX-License-Identifier: GPL-3.0-or-later
 * Offline PFS1/PFS2 direct-index metadata. Accept only the closed geometry
 * produced by format_impl. Never infer free sectors from missing owners. */
#include <infiltratr/filesystem_block_map_v2.h>
enum { B=512, FILE_MAX=32, RUN_MAX=78, ROOT_MAX=8192, TOP_DIR=5, FIRST_FILE=6, EXTRA=38,
       NODE_COUNT=84, OVERFLOW=4 };
typedef struct {unsigned key,n;} Span;
typedef struct {unsigned node,pos,first,number,parent,is_dir;uint64_t size;} Regular;
typedef struct {
    const IfsFsHostRuntimeV2 *host;
    unsigned total,reserved,cluster,base,maps,indices,width,bank,stamp,free;
    unsigned interrupted,files,runs_used,folders,pages;
    unsigned previous[OVERFLOW];
    unsigned end[FILE_MAX+1];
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
/* Child directories use normal reserved DB blocks outside the two
 * fixed metadata banks. The anode is stable across moves and removals. */
static unsigned child_sector(const Medium *m,unsigned node)
{return 2+2*(m->cluster+2*m->width+m->bank*FILE_MAX+node-FIRST_FILE);}
static uint8_t *folder(Medium *m,unsigned node)
{return node==TOP_DIR?directory(m):record(m,m->width+node-FIRST_FILE);}
/* Positions are internal offsets. Page zero is the directory head.
 * Pages 1..4 are reserved DBs shared across all directories. Their
 * continuation anodes grow downwards from the end of the direct index. */
static unsigned page_sector(const Medium *m,unsigned page)
{return 2+2*(m->cluster+2*(m->width+FILE_MAX)+m->bank*OVERFLOW+page-1);}
static uint8_t *page_data(Medium *m,unsigned page)
{return record(m,m->width+FILE_MAX+page-1);}
static uint8_t *entry_at(Medium *m,unsigned parent,unsigned pos)
{
    unsigned page=pos/FMT_RESERVED;
    return (page?page_data(m,page):folder(m,parent))+pos%FMT_RESERVED;
}
static int object_index(const Medium *m,unsigned node)
{
    for(unsigned i=0;i<m->files;i++)if(m->file[i].node==node)return (int)i;
    return -1;
}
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
static int lookup_child(Medium *m,unsigned parent,const char *name,unsigned n)
{
    for(unsigned i=0;i<m->files;i++){
        const Regular *f=m->file+i;
        if(f->parent!=parent)continue;
        const uint8_t *d=entry_at(m,parent,f->pos);
        if(n!=d[17])continue;
        unsigned j=0;
        while(j<n&&fold(d[18+j])==fold((uint8_t)name[j]))j++;
        if(j==n)return (int)i;
    }
    return -1;
}
static unsigned entry_length(unsigned n){return (22+n)&~1u;}
static int valid_part(const char *name,unsigned n)
{
    if(!n||(n==1&&name[0]=='.')||(n==2&&name[0]=='.'&&name[1]=='.'))
        return IFS_FS_INVALID;
    if(n>107)return IFS_FS_UNSUPPORTED;
    for(unsigned i=0;i<n;i++){
        unsigned c=(uint8_t)name[i];
        if(c<32||c>126||c==':'||c=='/')return IFS_FS_UNSUPPORTED;
    }
    return IFS_FS_OK;
}
/* Enumerate reachable objects breadth first. No recursion, no implied
 * ownership from slot position and no trust in on-disk block pointers. */
static int census(Medium *m,int load_children)
{
    uint8_t used[NODE_COUNT]={0};
    unsigned queue[FILE_MAX+1]={TOP_DIR},count=1,owned=0;
    m->files=m->runs_used=m->folders=m->pages=0;
    memset(m->previous,0,sizeof(m->previous));
    for(unsigned q=0;q<count;q++){
        unsigned parent=queue[q],current=parent,page=0;
        for(;;){
            unsigned pos=20;
            uint8_t *db=page?page_data(m,page):folder(m,parent);
            while(pos<FMT_RESERVED&&db[pos]){
                IfsPfs3DirEntryView e;
                uint8_t *d=db+pos;
                if(ifs_pfs3_decode_directory_entry(d,FMT_RESERVED-pos,1,&e)!=IFS_PFS3_DIRENTRY_OK)
                    return IFS_FS_CORRUPT;
                if(m->files>=FILE_MAX||(e.type!=-3&&e.type!=2)||e.comment_length||
                   e.extra_flags||e.protection||e.record_bytes!=entry_length(e.name_length)||
                   valid_part((const char *)d+18,e.name_length))return IFS_FS_UNSUPPORTED;
                if(e.anode<FIRST_FILE||e.anode>=EXTRA||used[e.anode]||
                   lookup_child(m,parent,(const char *)d+18,e.name_length)>=0)
                    return IFS_FS_CORRUPT;
                Regular *f=m->file+m->files++;
                *f=(Regular){e.anode,page*FMT_RESERVED+pos,m->runs_used,0,parent,e.type==2,e.file_size_low};
                pos+=e.record_bytes;
                if(f->is_dir){
                    uint8_t *ptr=an(m,f->node),*child=folder(m,f->node);
                    unsigned loc=child_sector(m,f->node);
                    if(f->size||word32(ptr)!=1||word32(ptr+4)!=loc)
                        return IFS_FS_CORRUPT;
                    if(load_children){
                        int rc=ifs_fs_host_read_bytes_v2(m->host,(uint64_t)loc*B,child,FMT_RESERVED);
                        if(rc)return rc;
                    }
                    if(word32(child)!=0x44420000u||word32(child+4)!=m->stamp||
                       word32(child+8)||word32(child+12)!=f->node||word32(child+16)!=parent)
                        return IFS_FS_CORRUPT;
                    used[f->node]=1;
                    queue[count++]=f->node;
                    m->folders++;
                    continue;
                }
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
            }
            if(pos==FMT_RESERVED||!zeros(db+pos,FMT_RESERVED-pos))return IFS_FS_CORRUPT;
            m->end[parent-TOP_DIR]=page*FMT_RESERVED+pos;
            unsigned next=word32(an(m,current)+8);
            if(!next)break;
            if(next>=NODE_COUNT||next<NODE_COUNT-OVERFLOW||used[next]||
               m->pages>=OVERFLOW||pos==20)return IFS_FS_CORRUPT;
            used[next]=1;page=NODE_COUNT-next;
            m->previous[page-1]=current;current=next;m->pages++;
            uint8_t *ptr=an(m,current),*more=page_data(m,page);
            unsigned loc=page_sector(m,page);
            if(word32(ptr)!=1||word32(ptr+4)!=loc)return IFS_FS_CORRUPT;
            if(load_children){
                int rc=ifs_fs_host_read_bytes_v2(m->host,(uint64_t)loc*B,more,FMT_RESERVED);
                if(rc)return rc;
            }
            if(word32(more)!=0x44420000u||word32(more+4)!=m->stamp||word32(more+8)||
               word32(more+12)!=parent||word32(more+16)!=word32(folder(m,parent)+16)||
               !more[20])return IFS_FS_CORRUPT;
        }
    }
    /* Allocated continuation IDs form a dense suffix of the anode block.
     * Do not infer ownership from a regular file using the same ID range. */
    for(unsigned page=1;page<=m->pages;page++)
        if(!m->previous[page-1])return IFS_FS_CORRUPT;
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
