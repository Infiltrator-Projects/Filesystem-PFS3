/* SPDX-License-Identifier: GPL-3.0-or-later */
static int read_block_at(Medium *m,unsigned b,void *p)
{return ifs_fs_host_read_bytes_v2(m->host,(uint64_t)b*B,p,B);}
static int write_verified(Medium *m,unsigned b,const void *p,unsigned n)
{
    const IfsFsHostRuntimeV2 *h=m->host;uint8_t check[4096];
    int rc=fmt_write(h,b,p,n);if(rc)return rc;
    for(unsigned off=0;off<n;){
        unsigned part=n-off>sizeof(check)?sizeof(check):n-off;
        rc=ifs_fs_host_read_bytes_v2(h,(uint64_t)b*B+off,check,part);if(rc)return rc;
        if(memcmp(check,(const uint8_t *)p+off,part))return IFS_FS_IO_ERROR;
        off+=part;
    }
    return IFS_FS_OK;
}
static int write_checked(Medium *m,unsigned sector_no,const void *data)
{return write_verified(m,sector_no,data,B);}
static int barrier(Medium *m)
{return m->host->flush(m->host->context)?IFS_FS_IO_ERROR:IFS_FS_OK;}
static int publish_mask(Medium *m,int both)
{
    reserved_map(m,m->root+524,both);
    /* Only the two sets of live slots can change. Both fit entirely
     * inside the first 512 bytes of the reserved bitmap block. */
    int rc=write_checked(m,3,m->root+B);return rc?rc:barrier(m);
}
static int open_medium(const IfsFsHostRuntimeV2 *h,int mode,Medium **out)
{
    *out=NULL;
    if(h->volume_bytes%4096||h->logical_sector_bytes>4096||
       h->volume_bytes<(16ull<<20)||h->volume_bytes>(2ull<<30))return IFS_FS_UNSUPPORTED;
    unsigned total=(unsigned)(h->volume_bytes/B),reserved=fmt_reserved_count(total);
    unsigned cluster=(524+reserved/8+FMT_RESERVED-1)/FMT_RESERVED,base=2+2*reserved;
    unsigned maps=(total-base+FMT_BITS-1)/FMT_BITS,indices=(maps+FMT_POINTERS-1)/FMT_POINTERS;
    unsigned width=maps+indices+6;
    if(cluster*FMT_RESERVED>ROOT_MAX||indices>FMT_MAX_INDEX||base>=total||
       cluster+2*(width+FILE_MAX+OVERFLOW)>reserved||cluster+2*(width+FILE_MAX+OVERFLOW)>(B-12)*8)return IFS_FS_UNSUPPORTED;
    Medium *m=h->allocate(h->context,sizeof(*m)+(width+FILE_MAX+OVERFLOW)*FMT_RESERVED);
    if(!m)return IFS_FS_NO_MEMORY;
    memset(m,0,sizeof(*m));m->host=h;m->total=total;m->reserved=reserved;
    m->base=base;m->cluster=cluster;m->maps=maps;m->indices=indices;m->width=width;
    int rc=read_generation(m);
    if(!rc&&m->interrupted){
        if(!mode)rc=IFS_FS_BUSY;
        else if(mode==2){
            if(h->capabilities&IFS_FS_HOST_READ_ONLY)rc=IFS_FS_ACCESS;
            else rc=publish_mask(m,0);
        }
    }
    if(rc)discard_memory(h,m);else *out=m;
    return rc;
}
static size_t image_size(const Medium *m){return sizeof(*m)+(m->width+FILE_MAX+OVERFLOW)*FMT_RESERVED;}
static Medium *duplicate(const Medium *m)
{
    Medium *n=m->host->allocate(m->host->context,image_size(m));
    if(n)memcpy(n,m,image_size(m));
    return n;
}
static void retarget(Medium *m)
{
    unsigned ib=ib_slot(m);uint8_t *r=m->root;
    m->bank^=1;m->stamp++;
    m->folders=0;
    fmt32(an(m,TOP_DIR)+8,0);
    for(unsigned i=0;i<m->files;i++)if(m->file[i].is_dir){
        const Regular *f=m->file+i;
        uint8_t *db=folder(m,f->node);
        fmt32(db+4,m->stamp);fmt32(db+16,f->parent);
        fmt32(an(m,f->node),1);
        fmt32(an(m,f->node)+4,child_sector(m,f->node));
        fmt32(an(m,f->node)+8,0);
        m->folders++;
    }
    /* A move may have changed the parent of the entire chain. Rebind
     * every continuation to the new bank before publishing any link. */
    for(unsigned p=1;p<=m->pages;p++){
        uint8_t *db=page_data(m,p),*ptr=an(m,NODE_COUNT-p);
        unsigned owner=word32(db+12);
        fmt32(db+4,m->stamp);fmt32(db+16,word32(folder(m,owner)+16));
        fmt32(ptr,1);fmt32(ptr+4,page_sector(m,p));fmt32(ptr+8,0);
    }
    for(unsigned p=1;p<=m->pages;p++)
        fmt32(an(m,m->previous[p-1])+8,NODE_COUNT-p);
    fmt32(r+60,m->reserved-m->cluster-m->width-m->folders-m->pages);
    fmt32(r+8,m->stamp);fmt32(r+68,m->free);
    fmt32(r+88,sector(m,0));fmt32(r+116,sector(m,ib));
    fmt32(m->meta+8,m->stamp);fmt32(m->meta+44,m->cluster+(1+m->bank)*m->width-1);
    for(unsigned i=0;i<2;i++)fmt32(m->meta+144+4*i,sector(m,ib+3+i));
    for(unsigned i=1;i<m->width;i++)fmt32(record(m,i)+4,m->stamp);
    for(unsigned i=0;i<m->indices;i++)fmt32(r+96+4*i,sector(m,mi_slot(i)));
    for(unsigned i=0;i<m->maps;i++)
        fmt32(record(m,mi_slot(i/FMT_POINTERS))+12+4*(i%FMT_POINTERS),sector(m,bm_slot(i)));
    fmt32(record(m,ib)+12,sector(m,ib+1));fmt32(an(m,5)+4,sector(m,ib+2));
}
/* Preserve the complete current tree through the durable root switch.
 * Staged and retired metadata are both covered by the union reservation.
 * Recovery always validates the published graph, never guesses by age. */
static int commit_pfs(Medium *m)
{
    if(m->stamp==UINT32_MAX)return IFS_FS_UNSUPPORTED;
    retarget(m);
    int rc=verify_graph(m,0);if(rc)return rc;
    for(unsigned i=0;i<m->files;i++)if(m->file[i].is_dir){
        unsigned node=m->file[i].node;
        rc=write_verified(m,child_sector(m,node),folder(m,node),FMT_RESERVED);
        if(rc)return rc;
    }
    for(unsigned p=1;p<=m->pages;p++){
        rc=write_verified(m,page_sector(m,p),page_data(m,p),FMT_RESERVED);
        if(rc)return rc;
    }
    rc=write_verified(m,sector(m,0),m->meta,m->width*FMT_RESERVED);if(rc)return rc;
    rc=barrier(m);if(rc)return rc;
    rc=publish_mask(m,1);if(rc)return rc;
    rc=write_checked(m,2,m->root);if(rc)return rc;
    rc=barrier(m);if(rc)return rc;
    return publish_mask(m,0);
}
