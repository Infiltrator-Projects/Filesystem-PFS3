/* SPDX-License-Identifier: GPL-3.0-or-later
 * A complete PFS generation consists of the native extension, map indexes,
 * bitmaps, index, anodes, directory and two empty deletion directories.
 * Locations are computed, not trusted from media. */
static void reserved_map(Medium *m,uint8_t *p,int both)
{
    memset(p,0,m->reserved/8);
    unsigned start=m->cluster+2*m->width;
    /* 1 protects both current generations. Modes 2 and 3 are legacy
     * interrupted generations with core-only and child-only banks. */
    unsigned limit=start+2*FILE_MAX+(both==1?2*OVERFLOW:0);
    for(unsigned i=m->cluster;i<m->reserved;i++){
        if(i<start){
            if(!both&&((i-m->cluster)/m->width)!=m->bank)fmt_set(p,i);
        }else if(!both||both==2||i>=limit)fmt_set(p,i);
    }
    /* During publication reserve both sets of child work slots. The
     * committed map holds only the actual DB blocks of the live tree. */
    if(!both)for(unsigned i=1;i<=m->pages;i++){
        unsigned slot=(page_sector(m,i)-2)/2;
        p[slot/8]&=(uint8_t)~(128u>>(slot%8));
    }
    if(!both)for(unsigned i=0;i<m->files;i++)if(m->file[i].is_dir){
        unsigned slot=(child_sector(m,m->file[i].node)-2)/2;
        p[slot/8]&=(uint8_t)~(128u>>(slot%8));
    }
}
static int header_ok(const uint8_t *p,unsigned id,unsigned sequence,const Medium *m)
{return word16(p)==id&&!word16(p+2)&&word32(p+4)==m->stamp&&word32(p+8)==sequence;}
static int verify_graph(Medium *m,int load_children)
{
    uint8_t *r=m->root,*e=m->meta;
    const unsigned ib=ib_slot(m);
    if(word32(r+88)!=sector(m,0)||word32(r+116)!=sector(m,ib)||
       !zeros(r+120,392)||!zeros(r+96+4*m->indices,20-4*m->indices))return IFS_FS_UNSUPPORTED;
    if(word16(e)!=0x4558||!zeros(e+2,6)||word32(e+8)!=m->stamp||
       word32(e+12)!=0x00130002||!zeros(e+28,16)||word32(e+44)>=m->reserved||
       !zeros(e+48,6)||word16(e+54)!=2||word16(e+56)!=107||
       !zeros(e+58,86)||!zeros(e+152,FMT_RESERVED-152))return IFS_FS_UNSUPPORTED;
    for(unsigned i=0;i<m->indices;i++){
        unsigned slot=mi_slot(i);uint8_t *mi=record(m,slot);
        if(word32(r+96+4*i)!=sector(m,slot)||!header_ok(mi,0x4d49,i,m))return IFS_FS_CORRUPT;
        for(unsigned j=0;j<FMT_POINTERS;j++){
            unsigned n=i*FMT_POINTERS+j;
            unsigned key=word32(mi+12+4*j);
            if(n>=m->maps){if(key)return IFS_FS_CORRUPT;continue;}
            if(key!=sector(m,bm_slot(n))||!header_ok(record(m,bm_slot(n)),0x424d,n,m))
                return IFS_FS_CORRUPT;
        }
    }
    uint8_t *index=record(m,ib),*ab=record(m,ib+1),*db=directory(m);
    if(!header_ok(index,0x4942,0,m)||word32(index+12)!=sector(m,ib+1)||
       !zeros(index+16,FMT_RESERVED-16)||!header_ok(ab,0x4142,0,m)||word32(ab+12)||
       !header_ok(db,0x4442,0,m)||word32(db+12)!=5||word32(db+16)||
       word32(an(m,5))!=1||word32(an(m,5)+4)!=sector(m,ib+2))
        return IFS_FS_CORRUPT;
    for(unsigned i=0;i<5;i++){
        uint8_t *p=an(m,i);
        if(word32(p)||word32(p+4)!=UINT32_MAX||word32(p+8))return IFS_FS_CORRUPT;
    }
    for(unsigned j=0;j<2;j++){
        uint8_t *d=record(m,ib+3+j);
        if(word32(e+144+4*j)!=sector(m,ib+3+j)||!header_ok(d,0x4444,j,m)||
           !zeros(d+12,10)||word32(d+22)!=5||!zeros(d+32,FMT_RESERVED-32))
            return IFS_FS_UNSUPPORTED;
    }
    int rc=census(m,load_children);if(rc)return rc;
    if(word32(r+60)!=m->reserved-m->cluster-m->width-m->folders-m->pages)return IFS_FS_CORRUPT;
    return reconcile(m);
}
static int read_generation(Medium *m)
{
    const IfsFsHostRuntimeV2 *h=m->host;
    uint8_t *r=m->root,boot[B];
    unsigned rootbytes=m->cluster*FMT_RESERVED;
    int rc=ifs_fs_host_read_bytes_v2(h,0,boot,B);if(rc)return rc;
    rc=ifs_fs_host_read_bytes_v2(h,2*B,r,rootbytes);if(rc)return rc;
    /* Reject mixed identifiers and modes before entering a write transaction. */
    uint32_t kind=word32(r),options=word32(r+4);
    if(word32(boot)!=IFS_PFS3_DISK_PFS1||
       !((kind==IFS_PFS3_DISK_PFS1&&options==0x77fu)||
         (kind==IFS_PFS3_DISK_PFS2&&options==(0x77fu|IFS_PFS3_MODE_LARGEFILE)))||
       !word32(r+8)||word16(r+18)!=0xf0||!r[20]||r[20]>31||
       word32(r+52)!=m->base-1||word32(r+56)!=2||
       word16(r+64)!=FMT_RESERVED||
       word16(r+66)!=2*m->cluster||word32(r+72)!=(m->total-m->base)/20||
       word32(r+76)||word32(r+80)||word32(r+84)!=m->total||word32(r+92)||
       word16(r+512)!=0x424d||!zeros(r+514,10)||
       !zeros(r+524+m->reserved/8,rootbytes-524-m->reserved/8))return IFS_FS_UNSUPPORTED;
    m->free=word32(r+68);m->stamp=word32(r+8);
    m->bank=(word32(r+88)!=2+2*m->cluster);
    if(word32(r+88)!=sector(m,0)||m->free>m->total-m->base)return IFS_FS_CORRUPT;
    rc=ifs_fs_host_read_bytes_v2(h,(uint64_t)sector(m,0)*B,m->meta,m->width*FMT_RESERVED);
    if(rc)return rc;
    rc=verify_graph(m,1);if(rc)return rc;
    uint8_t expected[ROOT_MAX];
    reserved_map(m,expected,0);
    m->interrupted=memcmp(r+524,expected,m->reserved/8)!=0;
    if(m->interrupted){
        reserved_map(m,expected,1);
        if(memcmp(r+524,expected,m->reserved/8)){
            if(m->pages)return IFS_FS_CORRUPT;
            reserved_map(m,expected,3);
            if(memcmp(r+524,expected,m->reserved/8)){
                if(m->folders)return IFS_FS_CORRUPT;
                reserved_map(m,expected,2);
                if(memcmp(r+524,expected,m->reserved/8))return IFS_FS_CORRUPT;
            }
        }
    }
    return IFS_FS_OK;
}
