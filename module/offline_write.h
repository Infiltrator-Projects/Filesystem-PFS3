/* SPDX-License-Identifier: GPL-3.0-or-later */
typedef struct {unsigned node,start,blocks,gap,move;uint64_t size;} Placement;
typedef struct {unsigned count,done;uintptr_t token;Placement files[FILE_MAX];} Schedule;
static uintptr_t plan_serial;
static int offline_mount(const IfsFsHostRuntimeV2 *h,void **handle,IfsFsVolumeInfoV2 *info)
{
    if(!h||!handle||!info||info->structure_bytes<sizeof(*info))return IFS_FS_INVALID;
    *handle=NULL;
    if(!ifs_fs_host_v2_valid(h))return IFS_FS_INVALID;
    int writing=!(h->capabilities&IFS_FS_HOST_READ_ONLY),busy=0;
    ifs_fs_ro_sessions_lock_v2(&sessions);
    for(unsigned i=0;i<IFS_FS_RO_MAX_SESSIONS_V2;i++)
        if(readers[i].cookie&&(writing||readers[i].offline))busy=1;
    ifs_fs_ro_sessions_unlock_v2(&sessions);
    if(busy)return IFS_FS_BUSY;
    if(!writing)return mount_volume_impl(h,handle,info);
    Medium *m=NULL;int rc=open_medium(h,1,&m);if(rc)return rc==IFS_FS_UNSUPPORTED?IFS_FS_ACCESS:rc;
    IfsFsHostRuntimeV2 ro={0};
    size_t n=h->structure_bytes<sizeof(ro)?h->structure_bytes:sizeof(ro);
    memcpy(&ro,h,n);ro.structure_bytes=(uint32_t)n;
    ro.capabilities=(ro.capabilities&~(IFS_FS_HOST_EXCLUSIVE|IFS_FS_HOST_DURABLE|
        IFS_FS_HOST_DISCARD))|IFS_FS_HOST_READ_ONLY;
    ro.write_at=NULL;ro.flush=NULL;ro.discard=NULL;
    void *token=NULL;
    rc=mount_volume_impl(&ro,&token,info);
    if(!rc){
        ifs_fs_ro_sessions_lock_v2(&sessions);
        for(unsigned i=0;i<IFS_FS_RO_MAX_SESSIONS_V2;i++)if(readers[i].cookie==(uintptr_t)token){
            PfsSession *s=readers+i;
            memcpy(&s->disk,h,n);s->disk.structure_bytes=(uint32_t)n;
            s->offline=1;s->dirty=m->interrupted;
            *handle=token;break;
        }
        ifs_fs_ro_sessions_unlock_v2(&sessions);
    }
    discard_memory(h,m);return rc;
}
/* Session pins exclude unmount and readers while a transaction is being
 * prepared or published. Host callbacks never run under the registry lock. */
static int pin(void *handle,unsigned writing,unsigned recover,PfsSession **out)
{
    if(!handle)return IFS_FS_INVALID;
    int rc=IFS_FS_INVALID;*out=NULL;
    ifs_fs_ro_sessions_lock_v2(&sessions);
    for(unsigned i=0;i<IFS_FS_RO_MAX_SESSIONS_V2;i++)if(readers[i].cookie==(uintptr_t)handle){
        PfsSession *s=readers+i;
        if(writing&&!s->offline)rc=IFS_FS_ACCESS;
        else if(s->active||s->updating||(s->dirty&&!recover))rc=IFS_FS_BUSY;
        else{s->updating=1;*out=s;rc=IFS_FS_OK;}
        break;
    }
    ifs_fs_ro_sessions_unlock_v2(&sessions);
    return rc;
}
static int unpin(PfsSession *s,Medium *m,int rc)
{
    const IfsFsHostRuntimeV2 *h=&s->disk;
    uint64_t bytes=m?(uint64_t)m->free*B:0;
    int valid=m&&!rc;
    discard_memory(h,m);
    ifs_fs_ro_sessions_lock_v2(&sessions);
    if(valid)sessions.slots[s-readers].info.free_bytes=bytes;
    s->updating=0;
    ifs_fs_ro_sessions_unlock_v2(&sessions);
    return rc;
}
static int submit(PfsSession *s,Medium *m,Medium *next)
{
    int rc=commit_pfs(next);
    if(!rc)memcpy(m,next,image_size(m));
    else s->dirty=1;
    discard_memory(m->host,next);return rc;
}
static int pfs_check(void *handle,uint32_t flags,uint64_t *errors)
{
    if(!errors||flags)return IFS_FS_INVALID;
    *errors=0;PfsSession *s;int rc=pin(handle,0,0,&s);if(rc)return rc;
    Medium *m=NULL;rc=open_medium(&s->disk,0,&m);
    if(rc==IFS_FS_CORRUPT)*errors=1;
    return unpin(s,m,rc);
}
static int pfs_recover(void *handle,uint32_t flags,uint64_t *count)
{
    if(!count||flags)return IFS_FS_INVALID;
    *count=0;PfsSession *s;int rc=pin(handle,1,1,&s);if(rc)return rc;
    Medium *m=NULL;rc=s->schedule?IFS_FS_BUSY:open_medium(&s->disk,2,&m);
    if(!rc){*count=m->interrupted;s->dirty=0;}
    return unpin(s,m,rc);
}
static int pfs_sync(void *handle)
{
    PfsSession *s;int rc=pin(handle,1,0,&s);if(rc)return rc;
    IfsFsHostRuntimeV2 *h=&s->disk;
    return unpin(s,NULL,h->flush(h->context)?IFS_FS_IO_ERROR:IFS_FS_OK);
}
typedef struct {unsigned parent,n;const char *name;int index;} Target;
static int find_path(Medium *m,const char *path,Target *t)
{
    if(!path||*path!='/')return IFS_FS_INVALID;
    const char *name=path+1;
    unsigned parent=TOP_DIR;
    for(unsigned depth=0;depth<=FILE_MAX;depth++){
        unsigned n=0;
        while(name[n]&&name[n]!='/'){
            if(n==107)return IFS_FS_UNSUPPORTED;
            n++;
        }
        int rc=valid_part(name,n);if(rc)return rc;
        int i=lookup_child(m,parent,name,n);
        if(!name[n]){
            *t=(Target){parent,n,name,i};
            return IFS_FS_OK;
        }
        if(i<0||!m->file[i].is_dir)return IFS_FS_NOT_FOUND;
        parent=m->file[i].node;
        name+=n+1;
    }
    return IFS_FS_INVALID;
}
/* Parent links have already been checked against the rooted directory
 * graph. The bound also prevents an accidental loop during a move. */
static int below(Medium *m,unsigned parent,unsigned ancestor)
{
    for(unsigned i=0;i<=FILE_MAX&&parent!=TOP_DIR;i++){
        if(parent==ancestor)return 1;
        parent=word32(folder(m,parent)+16);
    }
    return 0;
}
static int rebuild_leaf(Medium *,unsigned,const Span *,unsigned,uint64_t);
/* Leave room for the native zero terminator in every DB. Keep the
 * directory's head anode stable while appending to its last page. */
static int append_entry(Medium *m,unsigned parent,unsigned len,unsigned *pos)
{
    unsigned *end=&m->end[parent-TOP_DIR];
    if(*end%FMT_RESERVED+len>=FMT_RESERVED){
        if(m->pages==OVERFLOW)return IFS_FS_NO_SPACE;
        unsigned last=*end/FMT_RESERVED;
        m->previous[m->pages]=last?NODE_COUNT-last:parent;
        unsigned page=++m->pages;
        uint8_t *db=page_data(m,page);
        memset(db,0,FMT_RESERVED);
        fmt16(db,0x4442);fmt32(db+12,parent);
        *end=page*FMT_RESERVED+20;
    }
    *pos=*end;*end+=len;
    return IFS_FS_OK;
}
static int pfs_new(void *handle,const char *path,uint32_t type)
{
    if(type!=IFS_FS_ENTRY_FILE&&type!=IFS_FS_ENTRY_DIRECTORY)return IFS_FS_UNSUPPORTED;
    PfsSession *s;int rc=pin(handle,1,0,&s);if(rc)return rc;
    Medium *m=NULL;rc=s->schedule?IFS_FS_BUSY:open_medium(&s->disk,0,&m);
    if(rc)return unpin(s,m,rc);
    Target t;rc=find_path(m,path,&t);if(rc)return unpin(s,m,rc);
    if(t.index>=0)return unpin(s,m,IFS_FS_EXISTS);
    unsigned n=t.n,len=entry_length(n),pos;
    if(m->files>=FILE_MAX)return unpin(s,m,IFS_FS_NO_SPACE);
    unsigned node=FIRST_FILE;
    while(node<EXTRA&&object_index(m,node)>=0)node++;
    if(node>=EXTRA)return unpin(s,m,IFS_FS_NO_SPACE);
    Medium *next=duplicate(m);if(!next)return unpin(s,m,IFS_FS_NO_MEMORY);
    rc=append_entry(next,t.parent,len,&pos);
    if(rc){discard_memory(m->host,next);return unpin(s,m,rc);}
    unsigned is_dir=type==IFS_FS_ENTRY_DIRECTORY;
    next->file[next->files++]=(Regular){node,pos,m->runs_used,0,t.parent,is_dir,0};
    uint8_t *d=entry_at(next,t.parent,pos);
    const char *name=t.name;
    memset(d,0,len+1);d[0]=(uint8_t)len;d[1]=is_dir?2:0xfd;
    fmt32(d+2,node);d[17]=(uint8_t)n;memcpy(d+18,name,n);
    memcpy(d+10,m->root+12,6);
    if(m->host->realtime_ns){
        uint64_t seconds=m->host->realtime_ns(m->host->context)/1000000000ull;
        if(seconds>=252460800ull&&(seconds-252460800ull)/86400<=UINT16_MAX){
            seconds-=252460800ull;
            fmt16(d+10,(uint32_t)(seconds/86400));fmt16(d+12,(uint32_t)(seconds%86400)/60);
            fmt16(d+14,(uint32_t)(seconds%60)*50);
        }
    }
    if(is_dir){
        uint8_t *db=folder(next,node);
        memset(db,0,FMT_RESERVED);
        fmt16(db,0x4442);fmt32(db+12,node);
    }
    rc=rebuild_leaf(next,FILE_MAX,NULL,0,0);
    if(rc)discard_memory(m->host,next);
    else rc=submit(s,m,next);
    return unpin(s,m,rc);
}
/* File heads retain stable split-anode ids. Only continuation nodes
 * change when rebuilding the direct index, keeping every live head unique. */
static int rebuild_leaf(Medium *m,unsigned change,const Span *replacement,unsigned nr,uint64_t size)
{
    unsigned extra=EXTRA;
    memset(an(m,FIRST_FILE),0,12*RUN_MAX);
    for(unsigned i=0;i<m->files;i++){
        const Regular *f=m->file+i;
        const Span *spans=i==change?replacement:m->runs+f->first;
        unsigned count=i==change?nr:f->number,id=f->node;
        if(f->is_dir)continue; /* retarget() publishes the DB pointer */
        if(i==change)fmt32(entry_at(m,f->parent,f->pos)+6,(uint32_t)size);
        if(!count)fmt32(an(m,id)+4,UINT32_MAX);
        for(unsigned j=0;j<count;j++){
            if(id>=NODE_COUNT-m->pages)return IFS_FS_NO_SPACE;
            uint8_t *p=an(m,id);
            fmt32(p,spans[j].n);fmt32(p+4,spans[j].key);
            if(j+1<count){id=extra++;fmt32(p+8,id);}
        }
    }
    return IFS_FS_OK;
}
static int copy_ranges(Medium *m,Medium *next,unsigned file,uint64_t at,
                       const uint8_t *src,unsigned bytes,unsigned dest)
{
    Regular *f=m->file+file;uint64_t size=!bytes&&!dest?at:(f->size>at+bytes?f->size:at+bytes);
    if(size>UINT32_MAX)return IFS_FS_UNSUPPORTED;
    unsigned count=block_count(size),old=block_count(f->size);
    if(count>old&&(count-old>m->free||m->free-(count-old)<word32(m->root+72)))return IFS_FS_NO_SPACE;
    unsigned run=0,offset=0,search=m->base,nr=0;
    Span replacement[RUN_MAX];uint8_t buffer[B];
    for(unsigned i=0;i<count;i++){
        if(cancelled_update(m))return IFS_FS_BUSY;
        unsigned block=0;
        if(i<old){
            const Span *x=m->runs+f->first+run;
            block=x->key+offset;
            if(++offset==x->n){run++;offset=0;}
        }
        uint64_t a=(uint64_t)i*B,z=a+B;
        if(dest||!block||(a<at+bytes&&z>at)||(f->size>a&&f->size<z&&size>f->size)){
            if(block){
                int rc=read_block_at(m,block,buffer);if(rc)return rc;
                assign(next,block,1);
                if(z>f->size)memset(buffer+(f->size-a),0,(size_t)(z-f->size));
            }else memset(buffer,0,B);
            if(dest)block=dest+i;
            else{
                while(search<m->total&&!available(m,search))search++;
                if(search>=m->total)return IFS_FS_NO_SPACE;
                block=search++;
            }
            if(!contains_run(m,block,1)||!available(m,block))return IFS_FS_CORRUPT;
            if(bytes&&a<at+bytes&&z>at){
                uint64_t begin=a>at?a:at,end=z<at+bytes?z:at+bytes;
                memcpy(buffer+(begin-a),src+(begin-at),(size_t)(end-begin));
            }
            int rc=write_checked(m,block,buffer);if(rc)return rc;
            assign(next,block,0);
        }
        if(nr&&replacement[nr-1].key+replacement[nr-1].n==block)replacement[nr-1].n++;
        else{
            if(nr==RUN_MAX)return IFS_FS_NO_SPACE;
            replacement[nr++]=(Span){block,1};
        }
    }
    for(;run<f->number;run++,offset=0){
        Span x=m->runs[f->first+run];
        for(unsigned j=offset;j<x.n;j++)assign(next,x.key+j,1);
    }
    next->free=next->free+old-count;
    return rebuild_leaf(next,file,replacement,nr,size);
}
static int change_file(PfsSession *s,Medium *m,unsigned file,uint64_t at,
                       const void *src,unsigned bytes,unsigned dest)
{
    Medium *next=duplicate(m);if(!next)return IFS_FS_NO_MEMORY;
    int rc=copy_ranges(m,next,file,at,src,bytes,dest);
    if(rc){discard_memory(m->host,next);return rc;}
    return submit(s,m,next);
}
static int pfs_write_range(void *handle,const char *path,uint64_t at,const void *src,uint32_t n)
{
    if(!src&&n)return IFS_FS_INVALID;
    PfsSession *s;int rc=pin(handle,1,0,&s);if(rc)return rc;
    const IfsFsHostRuntimeV2 *h=&s->disk;
    if(at>h->volume_bytes||n>h->volume_bytes-at)return unpin(s,NULL,IFS_FS_INVALID);
    Medium *m=NULL;rc=s->schedule?IFS_FS_BUSY:open_medium(h,0,&m);
    if(rc)return unpin(s,m,rc);
    Target t;rc=find_path(m,path,&t);
    if(!rc){
        if(t.index<0)rc=IFS_FS_NOT_FOUND;
        else if(m->file[t.index].is_dir)rc=IFS_FS_INVALID;
        else if(n)rc=change_file(s,m,(unsigned)t.index,at,src,n,0);
    }
    return unpin(s,m,rc);
}

/* Repack each affected namespace without renumbering any surviving
 * object. Keep the old buffers intact until the new root is durable. */
static int pack_objects(Medium *m,Medium *next,unsigned change,const Target *to)
{
    memset(directory(next)+20,0,FMT_RESERVED-20);
    next->end[0]=20;next->pages=0;
    for(unsigned i=0;i<m->files;i++)if(m->file[i].is_dir){
        unsigned node=m->file[i].node;
        memset(folder(next,node)+20,0,FMT_RESERVED-20);
        next->end[node-TOP_DIR]=20;
    }
    next->files=0;
    for(unsigned i=0;i<m->files;i++){
        const Regular *f=m->file+i;
        if(i==change&&!to){
            for(unsigned r=0;r<f->number;r++){
                Span x=m->runs[f->first+r];
                for(unsigned j=0;j<x.n;j++)assign(next,x.key+j,1);
                next->free+=x.n;
            }
            continue;
        }
        const uint8_t *old=entry_at(m,f->parent,f->pos);
        unsigned parent=i==change?to->parent:f->parent;
        const char *name=i==change?to->name:(const char *)old+18;
        unsigned len=i==change?to->n:old[17],span=entry_length(len);
        unsigned pos;
        int rc=append_entry(next,parent,span,&pos);if(rc)return rc;
        Regular *out=next->file+next->files++;
        *out=*f;out->parent=parent;out->pos=pos;
        uint8_t *entry=entry_at(next,parent,pos);
        memcpy(entry,old,18);
        entry[0]=(uint8_t)span;entry[17]=(uint8_t)len;
        memcpy(entry+18,name,len);
    }
    return rebuild_leaf(next,FILE_MAX,NULL,0,0);
}
static int edit_file(void *handle,const char *path,const char *to,uint64_t size,unsigned op)
{
    PfsSession *s;int rc=pin(handle,1,0,&s);if(rc)return rc;
    Medium *m=NULL;rc=s->schedule?IFS_FS_BUSY:open_medium(&s->disk,0,&m);
    if(rc)return unpin(s,m,rc);
    Target src,dst;
    rc=find_path(m,path,&src);if(rc)return unpin(s,m,rc);
    if(src.index<0)return unpin(s,m,IFS_FS_NOT_FOUND);
    unsigned i=(unsigned)src.index;
    const Regular *f=m->file+i;
    if(op==IFS_FS_CORE_TRUNCATE){
        if(f->is_dir)return unpin(s,m,IFS_FS_INVALID);
        if(size>s->disk.volume_bytes)return unpin(s,m,IFS_FS_NO_SPACE);
        rc=size==f->size?IFS_FS_OK:change_file(s,m,i,size,NULL,0,0);
        return unpin(s,m,rc);
    }
    if(op==IFS_FS_CORE_RENAME){
        rc=find_path(m,to,&dst);if(rc)return unpin(s,m,rc);
        if(dst.index>=0&&dst.index!=src.index)return unpin(s,m,IFS_FS_EXISTS);
        if(f->is_dir&&below(m,dst.parent,f->node))return unpin(s,m,IFS_FS_INVALID);
    }else if(f->is_dir&&m->end[f->node-TOP_DIR]!=20)return unpin(s,m,IFS_FS_BUSY);
    Medium *next=duplicate(m);if(!next)return unpin(s,m,IFS_FS_NO_MEMORY);
    rc=pack_objects(m,next,i,op==IFS_FS_CORE_RENAME?&dst:NULL);
    if(rc)discard_memory(m->host,next);
    else rc=submit(s,m,next);
    return unpin(s,m,rc);
}

static int remove_regular(void *h,const char *p)
{return edit_file(h,p,NULL,0,IFS_FS_CORE_REMOVE);}
static int rename_regular(void *h,const char *p,const char *to)
{return edit_file(h,p,to,0,IFS_FS_CORE_RENAME);}
static int truncate_regular(void *h,const char *p,uint64_t bytes)
{return edit_file(h,p,NULL,bytes,IFS_FS_CORE_TRUNCATE);}
