/* SPDX-License-Identifier: GPL-3.0-or-later
 * Common V2 PFS1/PFS2 reader and offline PFS1/PFS2 writer.
 * PFS1 and PFS2 are on-media variants, never ABI generations.
 * On-disk metadata and file reads share the native hosted and firmware core.
 * Only validated, exclusive direct-index PFS1/PFS2 images accept writes.
 */
#include "filesystem_partition_provider_v2.h"
#include <infiltratr/filesystem_module_v2.h>
#include <infiltratr/filesystem_format_choices_v2.h>
#include <infiltratr/filesystem_ro_sessions_v2.h>
#include "pfs3_core.h"
#include "pfs3_reader_v2.h"
#include <string.h>
#include <stdint.h>
#include <stdatomic.h>
#include <limits.h>
#include <stddef.h>

static int examine(const IfsFsHostRuntimeV2 *host,uint32_t *variant,
                   IfsFsVolumeInfoV2 *info)
{
    unsigned char raw[512];
    IfsPfs3RootRecord root;
    IfsPfs3Format kind;
    uint32_t count, sector_bytes;
    if(!variant)return IFS_FS_INVALID;
    *variant=0u;
    if(!ifs_fs_host_v2_valid(host))return IFS_FS_INVALID;
    int rc=ifs_pfs3_v2_read_root(host,raw,&root,&sector_bytes,&count);
    if (rc) return rc;
    kind=ifs_pfs3_classify_disk_type(root.disk_type);
    /* The optional PFS root extension is real on-media metadata. Reject
     * damaged extension blocks and outstanding deferred operations before
     * declaring the volume safe for a read-only V2 session. */
    uint32_t filename_bytes=IFS_PFS3_DEFAULT_FILENAME_SIZE;
    if (root.options & IFS_PFS3_MODE_EXTENSION) {
        unsigned char extension_bytes[IFS_PFS3_EXTENSION_MIN_BYTES];
        IfsPfs3ExtensionRecord ext;
        if (root.extension >= count ||
            (uint64_t)root.extension > UINT64_MAX / sector_bytes)
            return IFS_FS_CORRUPT;
        const uint64_t offset=(uint64_t)root.extension*
                              sector_bytes;
        int rc=ifs_fs_host_read_bytes_v2(host,offset,extension_bytes,
                                         (uint32_t)sizeof(extension_bytes));
        if (rc!=IFS_FS_OK) return rc;
        const uint32_t sectors_per_reserved=
            root.reserved_block_size/sector_bytes;
        const uint32_t reserved=
            (root.last_reserved-root.first_reserved+1u)/sectors_per_reserved;
        uint16_t max_name=0u;
        if (ifs_pfs3_decode_extension(extension_bytes,sizeof(extension_bytes),
                                      &ext)!=0 ||
            ifs_pfs3_validate_extension(&ext,reserved,&max_name)!=0)
            return IFS_FS_CORRUPT;
        if (ext.postponed_operation!=IFS_PFS3_POSTPONED_NONE)
            return IFS_FS_UNSUPPORTED;
        filename_bytes=max_name;
    }
    *variant=(uint32_t)kind;
    if(info) {
        info->structure_bytes=sizeof(*info);
        info->variant=*variant;
        info->max_name_bytes=(root.options & IFS_PFS3_MODE_LONGFN)?
            filename_bytes:IFS_PFS3_DEFAULT_FILENAME_SIZE;
        info->block_bytes=sector_bytes;
        info->total_bytes=(uint64_t)count*sector_bytes;
        info->free_bytes=(uint64_t)root.blocks_free*
                         sector_bytes;
    }
    return IFS_FS_OK;
}
static int probe(const IfsFsHostRuntimeV2 *host,uint32_t *variant)
{
    return examine(host,variant,NULL);
}
/* Common V2 does not allow a process-wide one-volume singleton. Track
 * independent bounded read-only metadata sessions with no reused handles.
 * This does not advertise any unimplemented directory/file operation. */
static IfsFsReadOnlySessionsV2 sessions = IFS_FS_RO_SESSIONS_INIT_V2;
/* Associate the opaque Common V2 cookie with a size-versioned host snapshot.
 * The existing Common registry owns lifecycle and rejects stale cookies. */
typedef struct {
    uintptr_t cookie;
    unsigned active,offline,dirty,updating;
    void *schedule;
    IfsFsHostRuntimeV2 host,disk;
} PfsSession;
static PfsSession readers[IFS_FS_RO_MAX_SESSIONS_V2];

static PfsSession *acquire(void *volume)
{
    uintptr_t token=(uintptr_t)volume;
    PfsSession *result=NULL;
    if (!token) return NULL;
    ifs_fs_ro_sessions_lock_v2(&sessions);
    for (unsigned i=0;i<IFS_FS_RO_MAX_SESSIONS_V2;++i) {
        if (readers[i].cookie==token &&
            sessions.slots[i].cookie==token &&
            !readers[i].updating && !readers[i].dirty && readers[i].active!=UINT_MAX) {
            ++readers[i].active;
            result=&readers[i];
            break;
        }
    }
    ifs_fs_ro_sessions_unlock_v2(&sessions);
    return result;
}
static int finish(PfsSession *s,int rc)
{
    ifs_fs_ro_sessions_lock_v2(&sessions);
    --s->active;
    ifs_fs_ro_sessions_unlock_v2(&sessions);
    return rc;
}
static int mount_volume_impl(const IfsFsHostRuntimeV2 *host,void **volume,
                        IfsFsVolumeInfoV2 *info)
{
    IfsFsVolumeInfoV2 measured={0};
    uint32_t variant=0u;
    int rc;
    if (!volume || !info || info->structure_bytes<sizeof(*info))
        return IFS_FS_INVALID;
    *volume=NULL;
    if (!ifs_fs_host_v2_valid(host)) return IFS_FS_INVALID;
    if (!(host->capabilities & IFS_FS_HOST_READ_ONLY)) return IFS_FS_ACCESS;
    rc=examine(host,&variant,&measured);
    if (rc!=IFS_FS_OK) return rc;
    rc=ifs_pfs3_v2_reader_validate(host);
    if (rc!=IFS_FS_OK) return rc;
    void *token=NULL;
    rc=ifs_fs_ro_session_open_v2(&sessions,&measured,&token,info);
    if (rc!=IFS_FS_OK)return rc;
    ifs_fs_ro_sessions_lock_v2(&sessions);
    for (uint32_t i=0u;i<IFS_FS_RO_MAX_SESSIONS_V2;++i) {
        if (sessions.slots[i].cookie==(uintptr_t)token) {
            size_t bytes=host->structure_bytes<sizeof(readers[i].host)?
                         host->structure_bytes:sizeof(readers[i].host);
            memset(&readers[i].host,0,sizeof(readers[i].host));
            memcpy(&readers[i].host,host,bytes);
            readers[i].host.structure_bytes=(uint32_t)bytes;
            readers[i].disk=readers[i].host;
            readers[i].cookie=(uintptr_t)token;
            *volume=token;
            break;
        }
    }
    ifs_fs_ro_sessions_unlock_v2(&sessions);
    if (!*volume) {
        /* Never publish success without the corresponding native reader. */
        (void)ifs_fs_ro_session_close_v2(&sessions,token);
        return IFS_FS_INVALID;
    }
    return IFS_FS_OK;
}
static int unmount_volume(void *volume)
{
    if (!volume) return IFS_FS_INVALID;
    int rc=IFS_FS_INVALID;
    ifs_fs_ro_sessions_lock_v2(&sessions);
    for (unsigned i=0;i<IFS_FS_RO_MAX_SESSIONS_V2;++i) {
        if (readers[i].cookie!=(uintptr_t)volume ||
            sessions.slots[i].cookie!=(uintptr_t)volume) continue;
        if (readers[i].active||readers[i].updating||readers[i].schedule) rc=IFS_FS_BUSY;
        else {
            sessions.slots[i]=(IfsFsReadOnlySessionSlotV2){0};
            readers[i]=(PfsSession){0};
            rc=IFS_FS_OK;
        }
        break;
    }
    ifs_fs_ro_sessions_unlock_v2(&sessions);
    return rc;
}
static int query_volume(void *volume,IfsFsVolumeInfoV2 *info)
{
    return ifs_fs_ro_session_query_v2(&sessions,volume,info);
}
static int stat_path(void *volume,const char *path,IfsFsEntryV2 *entry)
{
    PfsSession *session=acquire(volume);
    return session?finish(session,ifs_pfs3_v2_reader_stat(&session->host,path,entry)):IFS_FS_INVALID;
}
static int list_path(void *volume,const char *path,uint32_t index,
                     IfsFsEntryV2 *entry)
{
    PfsSession *session=acquire(volume);
    return session?finish(session,ifs_pfs3_v2_reader_list(&session->host,path,index,entry)):IFS_FS_INVALID;
}
static int read_file(void *volume,const char *path,uint64_t offset,
                     void *out,uint32_t length)
{
    PfsSession *session=acquire(volume);
    return session?finish(session,ifs_pfs3_v2_reader_read(&session->host,path,offset,out,length)):IFS_FS_INVALID;
}
/* Direct-index PFS1/PFS2 layout as used by PFS3aio 19.2. Reference:
 * original/pfs3aio/format.c and the retained AmiPart format description.
 * The initial profile supports direct indexes, 512-byte filesystem sectors
 * and 1024-byte reserved blocks. Creation uses a single clean initial
 * generation; no old copy-on-write generations are needed on new media.
 * All writes use the exclusive Common V2 lease, never an OS filesystem. */
enum { FMT_SECTOR=512u,FMT_RESERVED=1024u,FMT_BITS=8096u,
       FMT_POINTERS=253u,FMT_MAX_INDEX=5u };
static atomic_flag format_gate=ATOMIC_FLAG_INIT;
static void fmt16(uint8_t *p,uint32_t x)
{p[0]=(uint8_t)(x>>8);p[1]=(uint8_t)x;}
static void fmt32(uint8_t *p,uint32_t x)
{fmt16(p,x>>16);fmt16(p+2,x);}
static void fmt_header(uint8_t *p,uint32_t id,uint32_t seq)
{
    memset(p,0,FMT_RESERVED);
    fmt16(p,id);fmt32(p+4,1u);fmt32(p+8,seq);
}
static int fmt_write(const IfsFsHostRuntimeV2 *h,uint32_t sector,
                     const void *p,uint32_t bytes)
{
    if(h->cancelled && h->cancelled(h->context))return IFS_FS_BUSY;
    return ifs_fs_host_write_bytes_v2(h,(uint64_t)sector*FMT_SECTOR,p,bytes);
}
static void fmt_set(uint8_t *p,uint32_t bit)
{p[bit/8u]|=(uint8_t)(0x80u>>(bit%8u));}
static uint32_t fmt_reserved_count(uint32_t sectors)
{
    /* Historical graduated reserved-area sizing, rounded to 32 slots. */
    static const uint32_t span[]={20480u,51200u,512000u,1048567u,10000000u};
    static const uint32_t divisor[]={20u,30u,40u,50u,70u};
    uint32_t remaining=sectors/2u,result=10u;
    for(unsigned i=0;i<5u;++i) {
        const uint32_t used=remaining<span[i]?remaining:span[i];
        result+=used/divisor[i];remaining-=used;
    }
    return (result+remaining/80u+31u)&~31u;
}
static int format_impl(const IfsFsHostRuntimeV2 *h,uint32_t variant,const char *label)
{
    const uint32_t total=(uint32_t)(h->volume_bytes/FMT_SECTOR);
    const uint32_t reserved=fmt_reserved_count(total);
    const uint32_t cluster=(524u+reserved/8u+FMT_RESERVED-1u)/FMT_RESERVED;
    const uint32_t first_data=2u+reserved*2u;
    if(first_data+64u>=total || cluster*2u>IFS_PFS3_MAX_ROOT_CLUSTER)
        return IFS_FS_UNSUPPORTED;
    const uint32_t free_data=total-first_data;
    const uint32_t maps=(free_data+FMT_BITS-1u)/FMT_BITS;
    const uint32_t indices=(maps+FMT_POINTERS-1u)/FMT_POINTERS;
    const uint32_t used=cluster+1u+indices+maps+3u+2u;
    if(!indices || indices>FMT_MAX_INDEX || used>=reserved)
        return IFS_FS_UNSUPPORTED;
    const uint32_t rootbytes=cluster*FMT_RESERVED;
    uint8_t *root=h->allocate(h->context,rootbytes);
    if(!root)return IFS_FS_NO_MEMORY;
    memset(root,0,rootbytes);
    uint8_t block[FMT_RESERVED]={0},index[FMT_RESERVED];
    uint32_t day=0u,minute=0u,tick=0u;
    if(h->realtime_ns) {
        uint64_t sec=h->realtime_ns(h->context)/1000000000ull;
        if(sec>=252460800ull && (sec-252460800ull)/86400ull<=UINT16_MAX) {
            sec-=252460800ull;
            day=(uint32_t)(sec/86400ull);
            minute=(uint32_t)(sec%86400ull/60ull);
            tick=(uint32_t)(sec%60ull)*50u;
        }
    }
    int rc=IFS_FS_OK;
    /* Probe recognizes the root without requiring a boot signature.
     * Remove candidate root signatures at every supported sector size
     * before writing any metadata, so interrupted formatting fails closed. */
    for(uint32_t i=0;i<=16u;i+=2u) {
        rc=fmt_write(h,i,block,sizeof(block));if(rc!=IFS_FS_OK)goto done;
    }
    if(h->flush(h->context)!=0){rc=IFS_FS_IO_ERROR;goto done;}
    uint32_t next=2u+cluster*2u;
    const uint32_t extension=next;next+=2u;
    uint32_t mapseq=0u;
    for(uint32_t group=0;group<indices;++group) {
        const uint32_t mi=next;next+=2u;
        fmt32(root+96u+group*4u,mi);
        fmt_header(index,0x4d49u,group);
        for(uint32_t i=0;i<FMT_POINTERS && mapseq<maps;++i,++mapseq) {
            const uint32_t bm=next;next+=2u;
            fmt32(index+12u+4u*i,bm);
            fmt_header(block,0x424du,mapseq);
            /* PFS uses MSB-first free bits relative to first data sector.
             * Bits beyond the physical volume remain unavailable. */
            for(uint32_t bit=0;bit<FMT_BITS;++bit)
                if((uint64_t)mapseq*FMT_BITS+bit<free_data)
                    fmt_set(block+12u,bit);
            rc=fmt_write(h,bm,block,sizeof(block));if(rc!=IFS_FS_OK)goto done;
        }
        rc=fmt_write(h,mi,index,sizeof(index));if(rc!=IFS_FS_OK)goto done;
    }
    const uint32_t ib=next,ab=next+2u,db=next+4u;
    const uint32_t dd0=next+6u,dd1=next+8u;next+=10u;
    if(next!=2u+used*2u){rc=IFS_FS_CORRUPT;goto done;}
    fmt_header(block,0x4942u,0u);fmt32(block+12,ab);
    rc=fmt_write(h,ib,block,sizeof(block));if(rc!=IFS_FS_OK)goto done;
    fmt_header(block,0x4142u,0u);
    for(uint32_t i=0;i<5u;++i)fmt32(block+20u+i*12u,UINT32_MAX);
    fmt32(block+76,1u);fmt32(block+80,db);
    rc=fmt_write(h,ab,block,sizeof(block));if(rc!=IFS_FS_OK)goto done;
    fmt_header(block,0x4442u,0u);fmt32(block+12,5u);
    rc=fmt_write(h,db,block,sizeof(block));if(rc!=IFS_FS_OK)goto done;
    for(uint32_t i=0;i<2u;++i) {
        fmt_header(block,0x4444u,i);fmt32(block+22,5u);
        fmt16(block+26,day);fmt16(block+28,minute);fmt16(block+30,tick);
        rc=fmt_write(h,i?dd1:dd0,block,sizeof(block));if(rc!=IFS_FS_OK)goto done;
    }
    memset(block,0,sizeof(block));fmt16(block,0x4558u);
    fmt32(block+8,1u);fmt32(block+12,0x00130002u);
    fmt16(block+16,day);fmt16(block+18,minute);fmt16(block+20,tick);
    fmt16(block+22,day);fmt16(block+24,minute);fmt16(block+26,tick);
    fmt32(block+44,used-1u);fmt16(block+54,2u);fmt16(block+56,107u);
    fmt32(block+144,dd0);fmt32(block+148,dd1);
    rc=fmt_write(h,extension,block,sizeof(block));if(rc!=IFS_FS_OK)goto done;
    const int large=variant==IFS_PFS3_FORMAT_PFS2;
    fmt32(root,large?IFS_PFS3_DISK_PFS2:IFS_PFS3_DISK_PFS1);
    fmt32(root+4,IFS_PFS3_MODE_HARDDISK|IFS_PFS3_MODE_SPLITTED_ANODES|
                 IFS_PFS3_MODE_DIR_EXTENSION|IFS_PFS3_MODE_SIZEFIELD|
                 IFS_PFS3_MODE_EXTENSION|IFS_PFS3_MODE_DATESTAMP|
                 IFS_PFS3_MODE_EXTROVING|IFS_PFS3_MODE_LONGFN|
                 IFS_PFS3_MODE_DELDIR|IFS_PFS3_MODE_SUPERDELDIR|
                 (large?IFS_PFS3_MODE_LARGEFILE:0u));
    fmt32(root+8,1u);fmt16(root+12,day);fmt16(root+14,minute);
    fmt16(root+16,tick);fmt16(root+18,0xf0u);
    root[20]=(uint8_t)strlen(label);memcpy(root+21,label,root[20]);
    fmt32(root+52,first_data-1u);fmt32(root+56,2u);
    fmt32(root+60,reserved-used);fmt16(root+64,FMT_RESERVED);
    fmt16(root+66,cluster*2u);fmt32(root+68,free_data);
    fmt32(root+72,free_data/20u);fmt32(root+84,total);
    fmt32(root+88,extension);fmt32(root+116,ib);
    fmt16(root+512,0x424du);
    for(uint32_t i=used;i<reserved;++i)fmt_set(root+524,i);
    /* The primary root signature is the commit point: flush every
     * supporting record, including the reserved bitmap and boot block. */
    rc=fmt_write(h,3u,root+512,rootbytes-512u);if(rc!=IFS_FS_OK)goto done;
    /* PFS3aio MakeBootBlock writes PFS1 even for a PFS2 large-file root. */
    memset(block,0,sizeof(block));fmt32(block,IFS_PFS3_DISK_PFS1);
    rc=fmt_write(h,0u,block,sizeof(block));if(rc!=IFS_FS_OK)goto done;
    if(h->flush(h->context)!=0){rc=IFS_FS_IO_ERROR;goto done;}
    rc=fmt_write(h,2u,root,512u);if(rc!=IFS_FS_OK)goto done;
    if(h->flush(h->context)!=0) {
        memset(block,0,sizeof(block));
        (void)ifs_fs_host_write_bytes_v2(h,1024u,block,512u);
        (void)h->flush(h->context);rc=IFS_FS_IO_ERROR;goto done;
    }
    /* Exercise the same production reader used for subsequent mounts. */
    IfsFsHostRuntimeV2 ro={0};
    const size_t n=h->structure_bytes<sizeof(ro)?h->structure_bytes:sizeof(ro);
    memcpy(&ro,h,n);ro.structure_bytes=(uint32_t)n;
    /* Preserve the optional read-side services and their capability bits.
     * A copied CLOCK/CANCEL/LOG/LOCKS callback without its bit violates
     * the Common host contract. Drop only write-side services. */
    ro.capabilities=(h->capabilities & ~(IFS_FS_HOST_EXCLUSIVE |
        IFS_FS_HOST_DURABLE | IFS_FS_HOST_DISCARD)) | IFS_FS_HOST_READ_ONLY;
    ro.write_at=NULL;ro.flush=NULL;ro.discard=NULL;
    rc=ifs_pfs3_v2_reader_validate(&ro);
done:
    h->release(h->context,root);return rc;
}
static int format_volume(const IfsFsHostRuntimeV2 *h,uint32_t variant,
                          const char *label,uint32_t flags)
{
    if(!ifs_fs_host_v2_valid(h))return IFS_FS_INVALID;
    if((h->capabilities&IFS_FS_HOST_READ_ONLY) ||
       !(h->capabilities&IFS_FS_HOST_EXCLUSIVE) ||
       !(h->capabilities&IFS_FS_HOST_DURABLE))return IFS_FS_ACCESS;
    if((variant!=IFS_PFS3_FORMAT_PFS1 && variant!=IFS_PFS3_FORMAT_PFS2) || flags ||
       h->logical_sector_bytes>4096u || h->volume_bytes%4096u ||
       h->volume_bytes<16ull*1024u*1024u ||
       h->volume_bytes>2ull*1024u*1024u*1024u)return IFS_FS_UNSUPPORTED;
    if(!label || !*label)label="Untitled";
    const size_t n=strlen(label);
    if(n>31u)return IFS_FS_INVALID;
    for(size_t i=0;i<n;++i)
        if((unsigned char)label[i]<32u || (unsigned char)label[i]>126u ||
           label[i]==':' || label[i]=='/')return IFS_FS_INVALID;
    if(atomic_flag_test_and_set_explicit(&format_gate,memory_order_acquire))
        return IFS_FS_BUSY;
    int rc=IFS_FS_OK;
    ifs_fs_ro_sessions_lock_v2(&sessions);
    for(uint32_t i=0;i<IFS_FS_RO_MAX_SESSIONS_V2;++i)
        if(sessions.slots[i].cookie){rc=IFS_FS_BUSY;break;}
    ifs_fs_ro_sessions_unlock_v2(&sessions);
    if(rc==IFS_FS_OK)rc=format_impl(h,variant,label);
    atomic_flag_clear_explicit(&format_gate,memory_order_release);
    return rc;
}
#include "offline_metadata.h"
#include "offline_graph.h"
#include "offline_transaction.h"
#include "offline_write.h"
#include "offline_schedule.h"
static int mount_volume(const IfsFsHostRuntimeV2 *h,void **volume,IfsFsVolumeInfoV2 *info)
{
    if(atomic_flag_test_and_set_explicit(&format_gate,memory_order_acquire)) {
        if(volume)*volume=NULL;
        return IFS_FS_BUSY;
    }
    int rc=offline_mount(h,volume,info);
    atomic_flag_clear_explicit(&format_gate,memory_order_release);
    return rc;
}

static int map_path(void *volume,const char *path,uint64_t first,
                    IfsFsExtentV2 *out,uint32_t capacity,uint32_t *written)
{
    if(!written)return IFS_FS_INVALID;
    *written=0u;
    PfsSession *session=acquire(volume);
    return session?finish(session,ifs_pfs3_v2_reader_map(&session->host,path,
                         first,out,capacity,written)):IFS_FS_INVALID;
}
static uint32_t space_state(const void *data,uint64_t unit)
{
    const Medium *m=data;
    return available(m,m->base+(unsigned)unit)?IFS_FS_SPACE_FREE:IFS_FS_SPACE_ALLOCATED;
}
static int allocation_map(void *volume,uint64_t first,IfsFsAllocationRangeV2 *out,
                          uint32_t capacity,uint32_t *written)
{
    if(!written)return IFS_FS_INVALID;
    *written=0;
    PfsSession *s=acquire(volume);
    if(!s)return IFS_FS_INVALID;
    Medium *m=NULL;int rc=open_medium(&s->disk,0,&m);
    if(!rc)rc=ifs_fs_block_map_page_v2(&s->disk,(uint64_t)m->base*B,m->total-m->base,
        B,m,space_state,first,out,capacity,written);
    discard_memory(&s->disk,m);return finish(s,rc);
}
static const IfsFsAllocationOpsV2 allocation_ops={
    .header={IFS_FS_GROUP_ABI_V2,sizeof(allocation_ops),IFS_FS_GROUP_ALLOCATION,0u,
             IFS_FS_ALLOCATION_MAP},
    .map=allocation_map
};
static const IfsFsDefragOpsV2 defrag_ops={
    .header={IFS_FS_GROUP_ABI_V2,sizeof(defrag_ops),IFS_FS_GROUP_DEFRAG,0u,
             IFS_FS_DEFRAG_ALL},
    .plan=pfs_plan,.execute=pfs_execute,.verify=pfs_verify,.release_plan=pfs_release,
    .recover=pfs_recover,
    .map=map_path
};
#include "filesystem_identity_v2.h"

static int identify_format_v2(const IfsFsHostRuntimeV2 *h)
{
    static const uint64_t offsets[] = { 1024u, 2048u, 4096u, 8192u };
    uint8_t b[4];
    for (unsigned i = 0; i < sizeof offsets / sizeof offsets[0]; ++i) {
        int rc = ifs_id_read(h, offsets[i], b, sizeof b);
        if (rc == IFS_FS_NOT_FOUND) continue;
        if (rc) return rc;
        if (ifs_id_be32(b) == 0x50465301u || ifs_id_be32(b) == 0x50465302u) return IFS_FS_OK;
    }
    return IFS_FS_NOT_FOUND;
}

static const IfsFsIdentityCoreV2 core={
    {
        .header={IFS_FS_GROUP_ABI_V2,sizeof(IfsFsIdentityCoreV2),
                 IFS_FS_GROUP_CORE,0u,IFS_FS_CORE_ALL
        },
        .remove=remove_regular,.rename=rename_regular,.truncate=truncate_regular,
        .create=pfs_new,.write=pfs_write_range,
        .probe=probe,.mount=mount_volume,.unmount=unmount_volume,
        .stat=stat_path,.directory_entry=list_path,.read=read_file
    },
    IFS_FS_IDENTITY_TAG_V2, identify_format_v2
};
/* Read the native root record through the same bounded validation used
 * for the namespace. Amiga disk names use single-byte Latin-1 characters;
 * convert to UTF-8 only after proving the complete output fits. */
static int volume_label(void *volume,char *out,uint32_t capacity,uint32_t *bytes)
{
    if(!bytes)return IFS_FS_INVALID;
    *bytes=0u;
    if(!out || !capacity)return IFS_FS_INVALID;
    PfsSession *session=acquire(volume);
    if(!session)return IFS_FS_INVALID;
    uint8_t raw[512];
    IfsPfs3RootRecord root;
    uint32_t sector,count;
    int rc=ifs_pfs3_v2_read_root(&session->host,raw,&root,&sector,&count);
    if(rc!=IFS_FS_OK)return finish(session,rc);
    uint32_t n=raw[20],required=0u;
    if(n>IFS_PFS3_MAX_DISK_NAME)return finish(session,IFS_FS_CORRUPT);
    for(uint32_t i=0;i<n;++i) {
        uint8_t c=raw[21u+i];
        if(c<32u || c==127u)return finish(session,IFS_FS_CORRUPT);
        required+=c<128u?1u:2u;
    }
    if(required>=capacity)return finish(session,IFS_FS_NO_SPACE);
    uint32_t used=0u;
    for(uint32_t i=0;i<n;++i) {
        uint8_t c=raw[21u+i];
        if(c<128u)out[used++]=(char)c;
        else {
            out[used++]=(char)(0xc0u|(c>>6));
            out[used++]=(char)(0x80u|(c&0x3fu));
        }
    }
    out[used]=0;*bytes=used;
    return finish(session,IFS_FS_OK);
}
/* Describe the canonical hosted format. Formatting still checks
 * the actual host layout, sector size, alignment and write lease. */
static int default_format_profile(IfsFsFormatProfileV2 *p)
{
    if(!p || p->structure_bytes<sizeof(*p))return IFS_FS_INVALID;
    *p=(IfsFsFormatProfileV2){
        .structure_bytes=sizeof(*p),.flags=IFS_FS_FORMAT_ACCEPTS_LABEL,
        .format_variant=IFS_PFS3_FORMAT_PFS1,.probe_variant=IFS_PFS3_FORMAT_PFS1,
        .exact_block_bytes=0u,.layout=IFS_FS_LAYOUT_MULTI_EXTENT,
        .minimum_bytes=UINT64_C(16384)*1024u,
        .recommended_bytes=UINT64_C(64)*1024u*1024u,
        .maximum_bytes=UINT64_C(2048)*1024u*1024u
    };
    return IFS_FS_OK;
}
static int format_choice(uint32_t index,IfsFsFormatChoiceV2 *out)
{
    static const char names[][80]={
        "PFS1 (direct index)",
        "PFS2 (direct index, large-file mode)"
    };
    static const uint32_t variants[]={1u,2u};
    if(!out || out->structure_bytes<sizeof(*out))return IFS_FS_INVALID;
    if(index>=sizeof(variants)/sizeof(variants[0]))return IFS_FS_END;
    *out=(IfsFsFormatChoiceV2){.structure_bytes=sizeof(*out),
                               .profile={.structure_bytes=sizeof(out->profile)}};
    int rc=default_format_profile(&out->profile);
    if(rc)return rc;
    out->profile.format_variant=variants[index];
    out->profile.probe_variant=variants[index];
    out->alternate_probe_variant=variants[index];
    memcpy(out->name,names[index],sizeof(out->name));
    return IFS_FS_OK;
}
static const IfsFsFormatChoicesOpsV2 format_profile_group={
    .base={
        .header={IFS_FS_GROUP_ABI_V2,sizeof(IfsFsFormatChoicesOpsV2),
                 IFS_FS_GROUP_FORMAT_PROFILE,0u,IFS_FS_FORMAT_PROFILE_DEFAULT},
        .get_default=default_format_profile
    },
    .get_choice=format_choice
};

static const IfsFsVolumeOpsV2 volume_ops={
    .header={IFS_FS_GROUP_ABI_V2,sizeof(IfsFsVolumeOpsV2),
             IFS_FS_GROUP_VOLUME,0u,IFS_FS_VOLUME_QUERY|IFS_FS_VOLUME_LABEL_GET
             |IFS_FS_VOLUME_FORMAT|IFS_FS_VOLUME_CHECK|IFS_FS_VOLUME_SYNC
    },
    .query=query_volume,.label=volume_label
    ,.format=format_volume,.check=pfs_check,.sync=pfs_sync
};
static const IfsFsGroupHeaderV2 *query(
    uint32_t id,uint32_t minimum,uint32_t maximum)
{
    if(minimum>IFS_FS_GROUP_ABI_V2 || maximum<IFS_FS_GROUP_ABI_V2)
        return NULL;
    if(id==IFS_FS_GROUP_CORE)return &core.base.header;
    if (id == IFS_FS_GROUP_FORMAT_PROFILE) return &format_profile_group.base.header;
    if(id==IFS_FS_GROUP_VOLUME)return &volume_ops.header;
    if(id==IFS_FS_GROUP_DEFRAG)return &defrag_ops.header;
    if(id==IFS_FS_GROUP_ALLOCATION)return &allocation_ops.header;
    return NULL;
}
__attribute__((used,retain,section(".ifsmeta")))
static const char identity[]="IFS-MODULE:pfs3:common2";
static const IfsPartitionModuleV2 api = {
    {
    .abi_version=IFS_FS_COMMON_ABI_V2,
    .structure_bytes=sizeof(IfsPartitionModuleV2),
    .format_id="pfs3",
    .runtime_profiles=(IFS_FS_PROFILE_HOSTED | IFS_FS_PROFILE_FREESTANDING | IFS_FS_PROFILE_FIRMWARE),
    .group_mask=IFS_FS_GROUP_BIT(IFS_FS_GROUP_CORE)|
                IFS_FS_GROUP_BIT(IFS_FS_GROUP_VOLUME)
        | IFS_FS_GROUP_BIT(IFS_FS_GROUP_FORMAT_PROFILE)

                |IFS_FS_GROUP_BIT(IFS_FS_GROUP_DEFRAG)|IFS_FS_GROUP_BIT(IFS_FS_GROUP_ALLOCATION)
                ,
    .query_group=query
},
    IFS_PARTITION_PROVIDER_V2
};
__attribute__((visibility("default")))
const IfsFsModuleApiV2 *infiltrator_filesystem_api_v2(void) {return &api.base;}
