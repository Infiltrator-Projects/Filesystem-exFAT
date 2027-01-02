/* SPDX-License-Identifier: GPL-3.0-or-later
 * Canonical Common V2 over the source-owned exFAT FatFs engine.
 */
#include "filesystem_partition_provider_v2.h"
#include "exfat_api.h"
#include <infiltratr/filesystem_module_v2.h>
#include <string.h>
#include <stdatomic.h>

/* The native engine has one active image and shared scratch/IO state.
 * Enforce exclusion inside the V2 provider, not merely in its callers.
 * A reentrant host callback must receive BUSY rather than deadlocking
 * or replacing the device while a transfer is in progress. */
static atomic_flag v2_operation_gate=ATOMIC_FLAG_INIT;
static int v2_enter_operation(void)
{
    return !atomic_flag_test_and_set_explicit(&v2_operation_gate,memory_order_acquire);
}
static int v2_leave_operation(int rc)
{
    atomic_flag_clear_explicit(&v2_operation_gate,memory_order_release);
    return rc;
}

static int native_read_failure;
static struct {
    IfsFsHostRuntimeV2 host;
    uintptr_t generation, handle;
    int mounted, writable;
    uint32_t cluster_bytes;
    int journal_present,engine_attached,fault,session_dirty;
    uint64_t recovered;
} s;
static int host_ok(const IfsFsHostRuntimeV2 *h) {
    return ifs_fs_host_v2_valid(h) && h->volume_bytes>=512u;
}
static int live(void *v){return s.mounted && !s.fault && s.handle && (uintptr_t)v==s.handle;}
#if !defined(IFS_EXFAT_FIRMWARE_BUILD)
static int er_has_plan(void);
static void er_discard(void);
#endif
/* Native FatFs sectors may be smaller than a host's logical blocks.
 * Every read, write and short transfer must obey Common V2 alignment,
 * maximum transfer and exclusive read-modify-write guarantees. */
static int raw_read(void *p,uint64_t at,void *b,uint32_t n) {
    const IfsFsHostRuntimeV2 *h=p;
    const int result=ifs_fs_host_read_bytes_v2(h,at,b,n);
    if(result!=IFS_FS_OK) {
        if(native_read_failure==IFS_FS_OK)native_read_failure=result;
        return -1;
    }
    return 0;
}
static int raw_write(void *p,uint64_t at,const void *b,uint32_t n){
    const IfsFsHostRuntimeV2 *h=p;
    if((h->capabilities&IFS_FS_HOST_READ_ONLY)||
       !(h->capabilities&IFS_FS_HOST_EXCLUSIVE)||
       !(h->capabilities&IFS_FS_HOST_DURABLE)||
       !h->write_at||!h->flush)return -1;
    int rc=ifs_fs_host_write_bytes_v2(h,at,b,n);
    if(rc!=IFS_FS_OK && s.mounted)s.fault=1;
    return rc==IFS_FS_OK?0:-1;
}
static int raw_flush(void *p){
    const IfsFsHostRuntimeV2 *h=p;
    if((h->capabilities&IFS_FS_HOST_READ_ONLY)||!(h->capabilities&IFS_FS_HOST_EXCLUSIVE))return 0;
    int rc=h->flush?h->flush(h->context):-1;
    if(rc && s.mounted)s.fault=1;
    return rc;
}
/* The FatFs timestamp hook supplies the exFAT civil-time fields. Common V2 provides Unix
 * epoch nanoseconds; encode UTC consistently in every runtime profile.
 * Clamp to the shared FAT/exFAT representable years and floor to its two-second tick.
 * Older hosts without a clock retain the documented 1980 fallback. */
static uint32_t fat_time(void *context)
{
    const IfsFsHostRuntimeV2 *host=context;
    const uint32_t epoch=(1u<<21)|(1u<<16);
    if (!host || !(host->capabilities&IFS_FS_HOST_CLOCK) || !host->realtime_ns)
        return epoch;
    const uint64_t seconds=host->realtime_ns(host->context)/UINT64_C(1000000000);
    if (seconds<UINT64_C(315532800)) return epoch;
    if (seconds>=UINT64_C(4354819200))
        return (127u<<25)|(12u<<21)|(31u<<16)|(23u<<11)|(59u<<5)|29u;
    uint32_t days=(uint32_t)(seconds/86400u);
    uint32_t year=1970u, month=1u, day_seconds=(uint32_t)(seconds%86400u);
    for (;;) {
        const uint32_t leap=(year%4u==0u && (year%100u!=0u || year%400u==0u));
        const uint32_t length=365u+leap;
        if (days<length) break;
        days-=length; ++year;
    }
    static const uint8_t month_days[]={31,28,31,30,31,30,31,31,30,31,30,31};
    for (;;) {
        const uint32_t leap=(year%4u==0u && (year%100u!=0u || year%400u==0u));
        const uint32_t length=month_days[month-1u]+(month==2u?leap:0u);
        if (days<length) break;
        days-=length; ++month;
    }
    return ((year-1980u)<<25)|(month<<21)|((days+1u)<<16)|
           ((day_seconds/3600u)<<11)|(((day_seconds/60u)%60u)<<5)|
           ((day_seconds%60u)/2u);
}
/* exFAT checksum of the 11 Main Boot Region sectors, per on-disk format.
 * VolumeFlags (106-107) and PercentInUse (112) are intentionally excluded
 * by the standard; everything else, including boot code, is authenticated
 * by the 32-bit rotate/add checksum. Never skip this check for BOOT.
 * This is a corruption check, not a cryptographic trust signature.
 */
static int boot_region_checksum(const IfsFsHostRuntimeV2 *host,uint32_t sector,uint32_t base)
{
    uint8_t buf[4096];
    uint32_t sum=0;
    if (sector<512u || sector>sizeof(buf) ||
        host->volume_bytes<(uint64_t)sector*24u)
        return IFS_FS_CORRUPT;
    for(uint32_t block=0;block<11u;++block) {
        int status=ifs_fs_host_read_bytes_v2(
            host,(uint64_t)(base+block)*sector,buf,sector);
        if(status!=IFS_FS_OK)return status;
        for(uint32_t i=0;i<sector;++i) {
            if(block==0u&&(i==106u||i==107u||i==112u))
                continue;
            sum=(sum>>1)|(sum<<31);
            sum+=(uint32_t)buf[i];
        }
    }
    int status=ifs_fs_host_read_bytes_v2(host,(uint64_t)(base+11u)*sector,buf,sector);
    if(status!=IFS_FS_OK)return status;
    for(uint32_t i=0;i<sector;i+=4u) {
        const uint32_t recorded=(uint32_t)buf[i] |
            ((uint32_t)buf[i+1u]<<8) |
            ((uint32_t)buf[i+2u]<<16) |
            ((uint32_t)buf[i+3u]<<24);
        if(recorded!=sum)return IFS_FS_CORRUPT;
    }
    return IFS_FS_OK;
}
/* Bound the native FAT and data-cluster structures using the actual boot
 * sector geometry. An internally consistent checksum alone is insufficient:
 * a corrupt-but-rechecksummed FAT offset must never reach FatFs or BOOT.
 */
static uint32_t exfat_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1]<<8) |
           ((uint32_t)p[2]<<16) | ((uint32_t)p[3]<<24);
}
static uint64_t exfat_le64(const uint8_t *p)
{
    return (uint64_t)exfat_le32(p) |
        ((uint64_t)exfat_le32(p+4)<<32);
}
static int exfat_layout(const uint8_t b[512],
                        const IfsFsHostRuntimeV2 *h,uint32_t sector)
{
    const uint64_t volume=exfat_le64(b+72);
    const uint64_t fat_offset=exfat_le32(b+80);
    const uint64_t fat_sectors=exfat_le32(b+84);
    const uint64_t heap_start=exfat_le32(b+88);
    const uint64_t clusters=exfat_le32(b+92);
    const uint64_t root=exfat_le32(b+96);
    const uint64_t sector_per_cluster=UINT64_C(1)<<b[109];
    const uint32_t rev=(uint32_t)b[104]|((uint32_t)b[105]<<8);
    if(rev!=0x0100u || b[110]!=1u)
        return IFS_FS_UNSUPPORTED; /* TexFAT or unrecognised revision */
    if(!volume || volume>h->volume_bytes/sector ||
       fat_offset<24u || !fat_sectors || !clusters ||
       clusters>0xfffffff5u || root<2u || root>clusters+1u ||
       fat_offset+fat_sectors>heap_start ||
       fat_sectors*(uint64_t)sector<(clusters+2u)*4u ||
       heap_start+clusters*sector_per_cluster>volume ||
       (sector_per_cluster*(uint64_t)sector)>UINT64_C(33554432) ||
       (b[112]>100u&&b[112]!=0xffu))
        return IFS_FS_CORRUPT;
    return IFS_FS_OK;
}
static int geometry(const IfsFsHostRuntimeV2 *h,uint32_t *sector,uint32_t *cluster){
    uint8_t b[512];if(!host_ok(h))return IFS_FS_INVALID;
    int status=ifs_fs_host_read_bytes_v2(h,0u,b,sizeof(b));
    if(status!=IFS_FS_OK)return status;
    if(memcmp(b+3,"EXFAT   ",8))return IFS_FS_NOT_FOUND;
    if(b[108]<9u||b[108]>12u||b[109]>25u||
       ((uint64_t)1u<<(b[108]+b[109]))>UINT32_MAX||
       b[510]!=0x55u||b[511]!=0xAAu)
        return IFS_FS_CORRUPT;
    *sector=1u<<b[108];*cluster=*sector*(1u<<b[109]);
    /* The disk BPB sector size is authoritative for FatFs. A 512-byte
     * exFAT image can be hosted by a 4K BlockIo device when all requests
     * are translated by the Common V2 byte-range bridge above. */
    status=boot_region_checksum(h,*sector,0u);
    if(status!=IFS_FS_OK)return status;
    return exfat_layout(b,h,*sector);
}
#include "exfat_journal.h"
#if !defined(IFS_EXFAT_FIRMWARE_BUILD)
/* A normal mounted writer owns one dirty interval, not one per
 * write. FatFs commits its file and namespace updates before returning.
 * Keep the standard recovery marker asserted until explicit sync or
 * clean unmount; never clear an inherited dirty marker by inference. */
static EjGeom mutation_geometry;
static int mutation_begin(EjGeom *g)
{
    if(s.session_dirty){*g=mutation_geometry;return IFS_FS_OK;}
    uint32_t sector=0u,cluster=0u;
    int rc=geometry(&s.host,&sector,&cluster);if(rc!=IFS_FS_OK)return rc;
    rc=ej_native_geometry(&s.host,sector,g);if(rc!=IFS_FS_OK)return rc;
    int dirty=0;rc=ej_is_dirty(&s.host,g,&dirty);if(rc!=IFS_FS_OK)return rc;
    if(dirty)return IFS_FS_CORRUPT;
    rc=ej_volume_dirty(&s.host,g,1);
    if(rc!=IFS_FS_OK){s.fault=1;return rc;}
    mutation_geometry=*g;s.session_dirty=1;return IFS_FS_OK;
}
static int mutation_end(const EjGeom *g,int rc)
{
    (void)g;
    if(native_read_failure!=IFS_FS_OK)rc=native_read_failure;
    if(s.fault || rc==IFS_FS_IO_ERROR){s.fault=1;return IFS_FS_IO_ERROR;}
    /* File close and native namespace updates already synchronise their
     * data and metadata. The outer layer must not repeat that barrier. */
    return rc;
}
static int mutation_checkpoint(void)
{
    if(!s.session_dirty)return IFS_FS_OK;
    if(s.fault)return IFS_FS_IO_ERROR;
    uint64_t errors=0u;
    int rc=ifs_exfat_engine_check(&s.host,&errors);
    if(rc!=IFS_FS_OK || errors)return rc!=IFS_FS_OK?rc:IFS_FS_CORRUPT;
    rc=ej_flush(&s.host);
    if(rc==IFS_FS_OK)rc=ej_volume_dirty(&s.host,&mutation_geometry,0);
    if(rc==IFS_FS_OK)s.session_dirty=0;
    else s.fault=1;
    return rc;
}
#endif
static IfsFatfsIo native(const IfsFsHostRuntimeV2 *h,uint32_t sector){
    IfsFatfsIo io={0};io.user=(void *)h;io.partition_bytes=h->volume_bytes;
    io.sector_bytes=sector;io.read_at=raw_read;io.write_at=raw_write;
    io.flush=raw_flush;io.fat_timestamp=fat_time;return io;
}
static int probe(const IfsFsHostRuntimeV2 *h,uint32_t *variant){
    uint32_t sector,cluster;int r;
    if(!variant)return IFS_FS_INVALID;
    *variant=0u;
    if(!host_ok(h))return IFS_FS_INVALID;
    if(s.mounted)return IFS_FS_BUSY;
    r=geometry(h,&sector,&cluster);if(r)return r;
    int present=0;uint64_t pending=0u;
    r=ej_mount(h,sector,1,&present,&pending);if(r)return r;
    if(pending){*variant=64u;return IFS_FS_OK;}
    IfsFatfsIo io=native(h,sector);
    native_read_failure=IFS_FS_OK;
    r=ifs_exfat_engine_mount(&io);
    if(r)return native_read_failure!=IFS_FS_OK?
        native_read_failure:IFS_FS_CORRUPT;
    r=ifs_exfat_engine_unmount();if(r)return IFS_FS_IO_ERROR;
    *variant=64u;return IFS_FS_OK;
}
static int guarded_probe(const IfsFsHostRuntimeV2 *h,uint32_t *variant)
{
    if (variant) *variant=0u;
    if (!v2_enter_operation()) return IFS_FS_BUSY;
    return v2_leave_operation(probe(h,variant));
}

static int mount(const IfsFsHostRuntimeV2 *h,void **v,IfsFsVolumeInfoV2 *info){
    uint32_t sector,cluster;uint64_t total=0,free_bytes=0;int r;
    if(!host_ok(h)||!v||!info||info->structure_bytes<sizeof(*info))
        return IFS_FS_INVALID;
    *v=NULL;
#if defined(IFS_EXFAT_FIRMWARE_BUILD)
    /* Never negotiate writable media from a firmware read-only module. */
    if (!(h->capabilities & IFS_FS_HOST_READ_ONLY))
        return IFS_FS_ACCESS;
#endif
    if(s.mounted||s.generation==UINTPTR_MAX)return IFS_FS_BUSY;
    r=geometry(h,&sector,&cluster);if(r)return r;
    r=ej_mount(h,sector,0,&s.journal_present,&s.recovered);if(r)return r;
    /* Keep only the caller-supplied V2 prefix; older hosts do not have the
     * optional entropy field. Clamp the saved size to our own storage. */
    size_t host_bytes=h->structure_bytes<sizeof(s.host)?h->structure_bytes:sizeof(s.host);
    memset(&s.host,0,sizeof(s.host));
    memcpy(&s.host,h,host_bytes);
    s.host.structure_bytes=(uint32_t)host_bytes;
    IfsFatfsIo io=native(&s.host,sector);
    native_read_failure=IFS_FS_OK;
    if(ifs_exfat_engine_mount(&io))return native_read_failure!=IFS_FS_OK?
        native_read_failure:IFS_FS_CORRUPT;
    if(ifs_exfat_engine_space(&total,&free_bytes)) {
        (void)ifs_exfat_engine_unmount();return IFS_FS_IO_ERROR;
    }
#if defined(IFS_EXFAT_FIRMWARE_BUILD)
    s.writable=0;
#else
    s.writable=!(h->capabilities&IFS_FS_HOST_READ_ONLY) &&
        (h->capabilities&IFS_FS_HOST_EXCLUSIVE) && (h->capabilities&IFS_FS_HOST_DURABLE) && h->write_at && h->flush;
#endif
    s.engine_attached=1;s.fault=0;s.session_dirty=0;
    s.mounted=1;s.cluster_bytes=cluster;s.handle=++s.generation;
    info->variant=64u;info->max_name_bytes=765u;info->block_bytes=cluster;
    info->total_bytes=total;info->free_bytes=free_bytes;*v=(void *)s.handle;
    return IFS_FS_OK;
}
static int guarded_mount(const IfsFsHostRuntimeV2 *h,void **v,IfsFsVolumeInfoV2 *info)
{
    if (v) *v=NULL;
    if (!v2_enter_operation()) return IFS_FS_BUSY;
    return v2_leave_operation(mount(h,v,info));
}

static int unmount(void *v){
    if(!s.mounted || !v || (uintptr_t)v!=s.handle)return IFS_FS_INVALID;
    int status=IFS_FS_OK;
#if !defined(IFS_EXFAT_FIRMWARE_BUILD)
    er_discard();
    if(s.engine_attached && s.session_dirty && !s.fault)status=mutation_checkpoint();
#endif
    if(s.engine_attached && ifs_exfat_engine_unmount())return IFS_FS_IO_ERROR;
    s.engine_attached=0;s.fault=0;
    s.mounted=0;s.writable=0;s.handle=0;s.cluster_bytes=0u;
    s.journal_present=0;s.recovered=0u;s.session_dirty=0;return status;
}
static int guarded_unmount(void *v)
{
    if (!v2_enter_operation()) return IFS_FS_BUSY;
    return v2_leave_operation(unmount(v));
}

static int path(const char *src,char dst[4096]){
    unsigned n=0;if(!src||src[0]!='/')return IFS_FS_INVALID;
    dst[0]='0';dst[1]=':';
    while(n<4093u&&src[n]){
        unsigned char c=(unsigned char)src[n];
        if(c<32u||c==127u||c==':'||c=='\\')return IFS_FS_INVALID;
        if(c=='/'&&n&&src[n-1]=='/')return IFS_FS_INVALID;
        if(c=='.'&&(n==1u||src[n-1]=='/')&&
           (src[n+1]=='/'||!src[n+1]||
           (src[n+1]=='.'&&(src[n+2]=='/'||!src[n+2]))))
            return IFS_FS_INVALID;
        dst[n+2u]=src[n];++n;
    }
    if(src[n])return IFS_FS_INVALID;
    dst[n+2u]=0;return IFS_FS_OK;
}
static int entry(IfsFsEntryV2 *out,const IfsExfatEntry64 *e,int root){
    const char *name=root?"/":e->name;uint32_t n=0;
    if(!out||out->structure_bytes<sizeof(*out)||!out->name||
       !out->name_capacity)return IFS_FS_INVALID;
    while(n<768u&&name[n])++n;
    if(n==768u||n>=out->name_capacity)return IFS_FS_NO_SPACE;
    memcpy(out->name,name,n+1u);
    out->name_bytes=n;out->attributes=root?0u:e->attributes;
    out->size_bytes=root?0u:e->size_bytes;
    out->type=root||(e->attributes&0x10u)?
        IFS_FS_ENTRY_DIRECTORY:IFS_FS_ENTRY_FILE;
    return IFS_FS_OK;
}
static int stat_path(void *v,const char *name,IfsFsEntryV2 *out){
    char p[4096];IfsExfatEntry64 e={0};
    if(!live(v)||!out)return IFS_FS_INVALID;
    int r=path(name,p);if(r)return r;
    if(p[2]=='/'&&!p[3])return entry(out,&e,1);
    native_read_failure=IFS_FS_OK;
    r=ifs_exfat_engine_stat64(p,&e);
    if(r!=IFS_FS_OK && native_read_failure!=IFS_FS_OK)return native_read_failure;
    return r==IFS_FS_OK ? entry(out,&e,0) : r;
}
static int guarded_stat_path(void *v,const char *name,IfsFsEntryV2 *out)
{
    if (!v2_enter_operation()) return IFS_FS_BUSY;
    return v2_leave_operation(stat_path(v,name,out));
}

static int nth(void *v,const char *name,uint32_t index,IfsFsEntryV2 *out){
    char p[4096];IfsFatfsEntry small={0};IfsExfatEntry64 e={0};
    if(!live(v)||!out)return IFS_FS_INVALID;
    int r=path(name,p);if(r)return r;
    native_read_failure=IFS_FS_OK;
    r=ifs_exfat_engine_directory_entry(p,index,&small);
    if(native_read_failure!=IFS_FS_OK)return native_read_failure;
    if(r)return r==1?IFS_FS_END:IFS_FS_IO_ERROR;
    size_t n=strlen(p),m=strlen(small.name);
    if(!m||n+m+2u>=sizeof(p))return IFS_FS_INVALID;
    if(p[n-1]!='/')p[n++]='/';
    memcpy(p+n,small.name,m+1u);
    native_read_failure=IFS_FS_OK;
    r=ifs_exfat_engine_stat64(p,&e);
    if(r!=IFS_FS_OK && native_read_failure!=IFS_FS_OK)return native_read_failure;
    return r==IFS_FS_OK ? entry(out,&e,0) : r;
}
static int guarded_nth(void *v,const char *name,uint32_t index,IfsFsEntryV2 *out)
{
    if (!v2_enter_operation()) return IFS_FS_BUSY;
    return v2_leave_operation(nth(v,name,index,out));
}

static int read_file(void *v,const char *name,uint64_t at,void *out,uint32_t n){
    char p[4096];if(!live(v)||(!out&&n))return IFS_FS_INVALID;
    int r=path(name,p);if(r)return r;
    native_read_failure=IFS_FS_OK;
    r=ifs_exfat_engine_read64(p,at,out,n);
    return r!=IFS_FS_OK && native_read_failure!=IFS_FS_OK?native_read_failure:r;
}
static int guarded_read_file(void *v,const char *name,uint64_t at,void *out,uint32_t n)
{
    if (!v2_enter_operation()) return IFS_FS_BUSY;
    return v2_leave_operation(read_file(v,name,at,out,n));
}

/* Firmware exposes a strictly read-only V2 namespace. Hosted builds retain
 * their independently qualified native write/format functionality. */
#if !defined(IFS_EXFAT_FIRMWARE_BUILD)
static int write_file(void *v,const char *name,uint64_t at,const void *data,uint32_t n){
    char p[4096];if(!live(v)||(!data&&n))return IFS_FS_INVALID;
    if(!s.writable)return IFS_FS_ACCESS;
    if(er_has_plan())return IFS_FS_BUSY;
    int r=path(name,p);if(r)return r;
    EjGeom g;r=mutation_begin(&g);if(r!=IFS_FS_OK)return r;
    native_read_failure=IFS_FS_OK;r=ifs_exfat_engine_write64(p,at,data,n);
    return mutation_end(&g,r);
}
static int guarded_write_file(void *v,const char *name,uint64_t at,const void *data,uint32_t n)
{
    if (!v2_enter_operation()) return IFS_FS_BUSY;
    return v2_leave_operation(write_file(v,name,at,data,n));
}

static int create(void *v,const char *name,uint32_t type){
    char p[4096];if(!live(v))return IFS_FS_INVALID;
    if(!s.writable)return IFS_FS_ACCESS;
    if(er_has_plan())return IFS_FS_BUSY;
    int r=path(name,p);if(r)return r;
    if(!p[3])return IFS_FS_INVALID;
    EjGeom g;r=mutation_begin(&g);if(r!=IFS_FS_OK)return r;
    native_read_failure=IFS_FS_OK;
    if(type==IFS_FS_ENTRY_FILE)r=ifs_exfat_engine_create(p);
    else if(type==IFS_FS_ENTRY_DIRECTORY)r=ifs_exfat_engine_mkdir(p);
    else r=IFS_FS_UNSUPPORTED;
    return mutation_end(&g,r);
}
static int guarded_create(void *v,const char *name,uint32_t type)
{
    if (!v2_enter_operation()) return IFS_FS_BUSY;
    return v2_leave_operation(create(v,name,type));
}

static int remove_path(void *v,const char *name){
    char p[4096];if(!live(v))return IFS_FS_INVALID;
    if(!s.writable)return IFS_FS_ACCESS;
    if(er_has_plan())return IFS_FS_BUSY;
    int r=path(name,p);if(r)return r;
    if(!p[3])return IFS_FS_INVALID;
    EjGeom g;r=mutation_begin(&g);if(r!=IFS_FS_OK)return r;
    native_read_failure=IFS_FS_OK;r=ifs_exfat_engine_remove(p);
    return mutation_end(&g,r);
}
static int guarded_remove_path(void *v,const char *name)
{
    if (!v2_enter_operation()) return IFS_FS_BUSY;
    return v2_leave_operation(remove_path(v,name));
}

static int rename_path(void *v,const char *a,const char *b){
    char x[4096],y[4096];if(!live(v))return IFS_FS_INVALID;
    if(!s.writable)return IFS_FS_ACCESS;
    if(er_has_plan())return IFS_FS_BUSY;
    int r=path(a,x);if(r)return r;
    r=path(b,y);if(r)return r;
    if(!x[3]||!y[3])return IFS_FS_INVALID;
    EjGeom g;r=mutation_begin(&g);if(r!=IFS_FS_OK)return r;
    native_read_failure=IFS_FS_OK;r=ifs_exfat_engine_rename(x,y);
    return mutation_end(&g,r);
}
static int guarded_rename_path(void *v,const char *a,const char *b)
{
    if (!v2_enter_operation()) return IFS_FS_BUSY;
    return v2_leave_operation(rename_path(v,a,b));
}

static int truncate_path(void *v,const char *name,uint64_t size){
    char p[4096];if(!live(v))return IFS_FS_INVALID;
    if(!s.writable)return IFS_FS_ACCESS;
    if(er_has_plan())return IFS_FS_BUSY;
    int r=path(name,p);if(r)return r;
    EjGeom g;r=mutation_begin(&g);if(r!=IFS_FS_OK)return r;
    native_read_failure=IFS_FS_OK;r=ifs_exfat_engine_truncate64(p,size);
    return mutation_end(&g,r);
}
static int guarded_truncate_path(void *v,const char *name,uint64_t size)
{
    if (!v2_enter_operation()) return IFS_FS_BUSY;
    return v2_leave_operation(truncate_path(v,name,size));
}

static int format(const IfsFsHostRuntimeV2 *h,uint32_t variant,
                  const char *label,uint32_t flags) {
    if (!h || !ifs_fs_host_v2_valid(h))return IFS_FS_INVALID;
    if ((h->capabilities & IFS_FS_HOST_READ_ONLY) ||
        !(h->capabilities & IFS_FS_HOST_EXCLUSIVE) ||
        !(h->capabilities & IFS_FS_HOST_DURABLE) || !h->flush)
        return IFS_FS_ACCESS;
    if (s.mounted) return IFS_FS_BUSY;
    if (flags) return IFS_FS_UNSUPPORTED;
    if (variant != 64u)
        return IFS_FS_UNSUPPORTED;
    if (h->logical_sector_bytes < 512u || h->logical_sector_bytes > 4096u)
        return IFS_FS_INVALID;
    IfsFatfsIo io=native(h,h->logical_sector_bytes);
    if(ifs_exfat_engine_format(&io,0u))return IFS_FS_IO_ERROR;
    if(label && *label){
        if(ifs_exfat_engine_mount(&io))return IFS_FS_IO_ERROR;
        int rc=ifs_exfat_engine_set_label(label);
        if(ifs_exfat_engine_unmount() || rc!=IFS_FS_OK)
            return rc!=IFS_FS_OK?rc:IFS_FS_IO_ERROR;
    }
    return h->flush(h->context)?IFS_FS_IO_ERROR:IFS_FS_OK;
}
static int guarded_format(const IfsFsHostRuntimeV2 *h,uint32_t variant,
                  const char *label,uint32_t flags)
{
    if (!v2_enter_operation()) return IFS_FS_BUSY;
    return v2_leave_operation(format(h,variant,label,flags));
}

#endif /* !IFS_EXFAT_FIRMWARE_BUILD */
/* V2 volume operations share the same canonical source-owned FatFs state.
 * Return the mounted engine's authoritative allocation information.
 * This module knows its mounted cluster size and never reparses on-disk FAT. */
static int v2_query(void *v, IfsFsVolumeInfoV2 *info) {
    uint64_t total=0, free_bytes=0;
    if(!live(v)||!info||info->structure_bytes<sizeof(*info))
        return IFS_FS_INVALID;
    if(ifs_exfat_engine_space(&total,&free_bytes)!=0)
        return IFS_FS_IO_ERROR;
    info->variant=64u;
    info->block_bytes=s.cluster_bytes;
    info->max_name_bytes=765u;
    info->total_bytes=total;
    info->free_bytes=free_bytes;
    return IFS_FS_OK;
}
static int guarded_v2_query(void *v, IfsFsVolumeInfoV2 *info)
{
    if (!v2_enter_operation()) return IFS_FS_BUSY;
    return v2_leave_operation(v2_query(v,info));
}

#if !defined(IFS_EXFAT_FIRMWARE_BUILD)
static int v2_sync(void *v) {
    if(!live(v))return IFS_FS_INVALID;
    if(s.session_dirty)return mutation_checkpoint();
    if(!s.host.flush)return IFS_FS_OK;
    return s.host.flush(s.host.context) ? IFS_FS_IO_ERROR : IFS_FS_OK;
}
static int guarded_v2_sync(void *v)
{
    if (!v2_enter_operation()) return IFS_FS_BUSY;
    return v2_leave_operation(v2_sync(v));
}

#endif /* !IFS_EXFAT_FIRMWARE_BUILD */
static int v2_label(void *v,char *out,uint32_t capacity,uint32_t *bytes)
{
    if(!bytes)return IFS_FS_INVALID;
    *bytes=0u;
    if(!v2_enter_operation())return IFS_FS_BUSY;
    if(!live(v))return v2_leave_operation(IFS_FS_INVALID);
    native_read_failure=IFS_FS_OK;
    int rc=ifs_exfat_engine_label(out,capacity,bytes);
    if(rc!=IFS_FS_OK && native_read_failure!=IFS_FS_OK)rc=native_read_failure;
    return v2_leave_operation(rc);
}
#if !defined(IFS_EXFAT_FIRMWARE_BUILD)
static int v2_set_label(void *v,const char *label)
{
    if(!v2_enter_operation())return IFS_FS_BUSY;
    if(!live(v)||!label)return v2_leave_operation(IFS_FS_INVALID);
    if(!s.writable)return v2_leave_operation(IFS_FS_ACCESS);
    if(er_has_plan())return v2_leave_operation(IFS_FS_BUSY);
    EjGeom g;int rc=mutation_begin(&g);
    if(rc==IFS_FS_OK){
        native_read_failure=IFS_FS_OK;rc=ifs_exfat_engine_set_label(label);
        rc=mutation_end(&g,rc);
    }
    return v2_leave_operation(rc);
}
#endif
#if !defined(IFS_EXFAT_FIRMWARE_BUILD)
static int v2_map_file(void *v,const char *name,uint64_t first,
                      IfsFsExtentV2 *out,uint32_t capacity,uint32_t *written)
{
    if(!written)return IFS_FS_INVALID;
    *written=0u;
    if(!v2_enter_operation())return IFS_FS_BUSY;
    if(!live(v) || !out || !capacity)return v2_leave_operation(IFS_FS_INVALID);
    char p[4096];
    int rc=path(name,p);
    if(rc)return v2_leave_operation(rc);
    native_read_failure=IFS_FS_OK;
    rc=ifs_exfat_engine_map(p,first,out,capacity,written);
    if(native_read_failure!=IFS_FS_OK) {
        *written=0u;
        rc=native_read_failure;
    }
    return v2_leave_operation(rc);
}
/* The backup boot region is a native exFAT redundancy structure. A
 * checksum-valid but different backup is ambiguous: report it, never
 * overwrite it by guessing which version is authoritative. Mutable
 * VolumeFlags and PercentInUse are explicitly excluded from comparison. */
static int backup_boot_state(uint32_t sector,int *repairable)
{
    *repairable=0;
    int rc=boot_region_checksum(&s.host,sector,12u);
    if(rc==IFS_FS_CORRUPT){*repairable=1;return rc;}
    if(rc!=IFS_FS_OK)return rc;
    uint8_t main[4096],backup[4096];
    for(uint32_t block=0u;block<11u;++block) {
        if(s.host.cancelled && s.host.cancelled(s.host.context))return IFS_FS_BUSY;
        rc=ifs_fs_host_read_bytes_v2(&s.host,(uint64_t)block*sector,main,sector);
        if(rc!=IFS_FS_OK)return rc;
        rc=ifs_fs_host_read_bytes_v2(&s.host,(uint64_t)(block+12u)*sector,backup,sector);
        if(rc!=IFS_FS_OK)return rc;
        for(uint32_t i=0u;i<sector;++i) {
            if(!block && (i==106u || i==107u || i==112u))continue;
            if(main[i]!=backup[i])return IFS_FS_CORRUPT;
        }
    }
    return IFS_FS_OK;
}
static int v2_repair(void *v,uint32_t flags,uint64_t *repairs)
{
    if(!repairs)return IFS_FS_INVALID;
    *repairs=0u;
    if(!v2_enter_operation())return IFS_FS_BUSY;
    if(!live(v))return v2_leave_operation(IFS_FS_INVALID);
    if(flags)return v2_leave_operation(IFS_FS_UNSUPPORTED);
    if(!s.writable)return v2_leave_operation(IFS_FS_ACCESS);
    if(er_has_plan())return v2_leave_operation(IFS_FS_BUSY);
    uint32_t sector,cluster;
    int rc=geometry(&s.host,&sector,&cluster);
    if(rc!=IFS_FS_OK)return v2_leave_operation(rc);
    if(cluster!=s.cluster_bytes ||
       s.host.logical_sector_bytes!=sector || s.host.physical_sector_bytes!=sector)
        return v2_leave_operation(IFS_FS_UNSUPPORTED);
    int repairable=0;
    rc=backup_boot_state(sector,&repairable);
    if(rc==IFS_FS_OK)return v2_leave_operation(IFS_FS_OK);
    if(rc!=IFS_FS_CORRUPT || !repairable)return v2_leave_operation(rc);
    /* Check the entire supported namespace and allocation ownership before
     * changing redundant boot metadata. Never repair ambiguous allocation. */
    uint64_t errors=0u;
    native_read_failure=IFS_FS_OK;
    rc=ifs_exfat_engine_check(&s.host,&errors);
    if(native_read_failure!=IFS_FS_OK)return v2_leave_operation(native_read_failure);
    if(rc!=IFS_FS_OK || errors)return v2_leave_operation(rc!=IFS_FS_OK?rc:IFS_FS_CORRUPT);
    uint8_t region[12u*4096u];
    for(uint32_t i=0u;i<12u;++i) {
        if(s.host.cancelled && s.host.cancelled(s.host.context))
            return v2_leave_operation(IFS_FS_BUSY);
        rc=ifs_fs_host_read_bytes_v2(&s.host,(uint64_t)i*sector,region+(size_t)i*sector,sector);
        if(rc!=IFS_FS_OK)return v2_leave_operation(rc);
    }
    /* Main boot remains untouched. Checkpoint the backup data first and
     * publish its checksum sector last; interruption leaves a repairable
     * backup, rather than a damaged main boot region. */
    for(uint32_t i=0u;i<12u;++i) {
        if(s.host.cancelled && s.host.cancelled(s.host.context)) {
            if(i)s.fault=1;
            return v2_leave_operation(i?IFS_FS_IO_ERROR:IFS_FS_BUSY);
        }
        rc=ifs_fs_host_write_bytes_v2(&s.host,(uint64_t)(i+12u)*sector,
                                      region+(size_t)i*sector,sector);
        if(rc!=IFS_FS_OK || ((i==10u || i==11u) && s.host.flush(s.host.context))) {
            s.fault=1;
            return v2_leave_operation(IFS_FS_IO_ERROR);
        }
    }
    rc=backup_boot_state(sector,&repairable);
    if(rc==IFS_FS_OK)*repairs=1u;
    else s.fault=1;
    return v2_leave_operation(rc);
}
static int v2_check(void *v,uint32_t flags,uint64_t *errors)
{
    if(!errors)return IFS_FS_INVALID;
    *errors=0u;
    if(!v2_enter_operation())return IFS_FS_BUSY;
    if(!live(v) || flags)return v2_leave_operation(IFS_FS_INVALID);
    native_read_failure=IFS_FS_OK;
    int rc=ifs_exfat_engine_check(&s.host,errors);
    if(native_read_failure!=IFS_FS_OK){*errors=0u;rc=native_read_failure;}
    if(rc==IFS_FS_OK) {
        uint32_t sector,cluster;
        rc=geometry(&s.host,&sector,&cluster);
        if(rc==IFS_FS_OK) {
            int repairable=0;
            rc=backup_boot_state(sector,&repairable);
        }
        if(rc==IFS_FS_CORRUPT){++*errors;rc=IFS_FS_OK;}
        else if(rc!=IFS_FS_OK)*errors=0u;
    }
    return v2_leave_operation(rc);
}
#include "exfat_relocation.h"
/* Walk a verified native bitmap, including bytes outside the data heap. */
static int bitmap_page(uint64_t first,uint64_t limit,uint64_t base,uint64_t end,
                       uint32_t unit,const uint8_t *bitmap,
                       IfsFsAllocationRangeV2 *ranges,uint32_t capacity,uint32_t *written)
{
    uint64_t at=first;
    if(at==limit)return IFS_FS_END;
    while(at<limit && *written<capacity){
        uint64_t next;uint32_t state;
        if(at<base){next=base;state=IFS_FS_SPACE_RESERVED;}
        else if(at>=end){next=limit;state=IFS_FS_SPACE_RESERVED;}
        else {
            uint32_t b=(uint32_t)((at-base)/unit);
            int used=er_bit(bitmap,b+2u);
            state=used?IFS_FS_SPACE_ALLOCATED:IFS_FS_SPACE_FREE;
            ++b;
            while((uint64_t)b*unit<end-base && (er_bit(bitmap,b+2u))==used)++b;
            next=base+(uint64_t)b*unit;
        }
        ranges[(*written)++]=(IfsFsAllocationRangeV2){at,next-at,state,0u};
        at=next;
    }
    return IFS_FS_OK;
}
static int allocation_map(void *v,uint64_t first,IfsFsAllocationRangeV2 *ranges,
                          uint32_t capacity,uint32_t *written)
{
    if(!written)return IFS_FS_INVALID;
    *written=0u;
    if(!v2_enter_operation())return IFS_FS_BUSY;
    const IfsFsHostRuntimeV2 *h=&s.host;
    if(!live(v)||!ranges||!capacity||first>h->volume_bytes)
        return v2_leave_operation(IFS_FS_INVALID);
    uint32_t sector=0u,cluster=0u,base_sector=0u,bytes=0u;
    EjGeom g;uint8_t *bitmap=NULL;
    int rc=geometry(h,&sector,&cluster);if(rc!=IFS_FS_OK)goto done;
    rc=ej_native_geometry(h,sector,&g);if(rc!=IFS_FS_OK)goto done;
    if(s.journal_present){
        uint8_t header[4096];rc=ej_select(h,&g,header);if(rc!=IFS_FS_OK)goto done;
        if(exfat_le32(header+12)){rc=IFS_FS_CORRUPT;goto done;}
    } else {
        int dirty=0;rc=ej_is_dirty(h,&g,&dirty);if(rc!=IFS_FS_OK)goto done;
        if(dirty && !s.session_dirty){rc=IFS_FS_CORRUPT;goto done;}
    }
    uint64_t errors=0u;
    rc=ifs_exfat_engine_check(h,&errors);
    if(rc!=IFS_FS_OK || errors){if(rc==IFS_FS_OK)rc=IFS_FS_CORRUPT;goto done;}
    rc=ej_bitmap(h,&g,&base_sector,&bytes);if(rc!=IFS_FS_OK)goto done;
    if(bytes<((uint64_t)g.clusters+7u)/8u || bytes>ER_BITMAP_MAX){rc=IFS_FS_CORRUPT;goto done;}
    uint64_t base=(uint64_t)g.heap*sector,end=base+(uint64_t)g.clusters*g.unit;
    if(end>h->volume_bytes || end>g.total*sector){rc=IFS_FS_CORRUPT;goto done;}
    bitmap=h->allocate(h->context,bytes);
    if(!bitmap){rc=IFS_FS_NO_MEMORY;goto done;}
    rc=ifs_fs_host_read_bytes_v2(h,(uint64_t)base_sector*sector,bitmap,bytes);
    if(rc==IFS_FS_OK)rc=bitmap_page(first,h->volume_bytes,base,end,g.unit,bitmap,ranges,capacity,written);
done:
    if(bitmap)h->release(h->context,bitmap);
    if(rc!=IFS_FS_OK)*written=0u;
    return v2_leave_operation(rc);
}
static const IfsFsAllocationOpsV2 allocation_group={
    .header={IFS_FS_GROUP_ABI_V2,sizeof(IfsFsAllocationOpsV2),
             IFS_FS_GROUP_ALLOCATION,0u,IFS_FS_ALLOCATION_ALL},
    .map=allocation_map
};

static const IfsFsDefragOpsV2 group_defrag={
    .header={IFS_FS_GROUP_ABI_V2,sizeof(IfsFsDefragOpsV2),
             IFS_FS_GROUP_DEFRAG,0u,IFS_FS_DEFRAG_MAP|IFS_FS_DEFRAG_PLAN|
             IFS_FS_DEFRAG_EXECUTE|IFS_FS_DEFRAG_VERIFY|IFS_FS_DEFRAG_RECOVER},
    .map=v2_map_file,.plan=er_guard_plan,.execute=er_guard_execute,
    .verify=er_guard_verify,.recover=er_guard_recover,.release_plan=er_guard_release
};
#endif
static const IfsFsVolumeOpsV2 group_volume={
    .header={IFS_FS_GROUP_ABI_V2,sizeof(IfsFsVolumeOpsV2),
             IFS_FS_GROUP_VOLUME,0u,
#if defined(IFS_EXFAT_FIRMWARE_BUILD)
             IFS_FS_VOLUME_QUERY|IFS_FS_VOLUME_LABEL_GET},
    .query=guarded_v2_query,.label=v2_label
#else
             IFS_FS_VOLUME_QUERY|IFS_FS_VOLUME_SYNC|IFS_FS_VOLUME_FORMAT|
             IFS_FS_VOLUME_LABEL_GET|IFS_FS_VOLUME_LABEL_SET|IFS_FS_VOLUME_CHECK|IFS_FS_VOLUME_REPAIR},
    .query=guarded_v2_query, .sync=guarded_v2_sync, .format=guarded_format,
    .label=v2_label,.set_label=v2_set_label,.check=v2_check,.repair=v2_repair
#endif
};
/* Native CORE and VOLUME callbacks use the same mounted exFAT FatFs state. */
#include "filesystem_identity_v2.h"

static int identify_format_v2(const IfsFsHostRuntimeV2 *h)
{
    uint8_t b[8];
    int rc = ifs_id_read(h, 3u, b, sizeof b);
    if (rc) return rc;
    return ifs_id_bytes(b, "EXFAT   ", 8) ? IFS_FS_OK : IFS_FS_NOT_FOUND;
}

static const IfsFsIdentityCoreV2 group_core={
    {
        .header={IFS_FS_GROUP_ABI_V2,sizeof(IfsFsIdentityCoreV2),
                 IFS_FS_GROUP_CORE,0u,
#if defined(IFS_EXFAT_FIRMWARE_BUILD)
                 IFS_FS_CORE_PROBE|IFS_FS_CORE_MOUNT|IFS_FS_CORE_STAT|
                 IFS_FS_CORE_LIST|IFS_FS_CORE_READ},
        .probe=guarded_probe, .mount=guarded_mount, .unmount=guarded_unmount,
        .stat=guarded_stat_path, .directory_entry=guarded_nth, .read=guarded_read_file
#else
                 IFS_FS_CORE_ALL},
        .probe=guarded_probe, .mount=guarded_mount, .unmount=guarded_unmount,
        .stat=guarded_stat_path, .directory_entry=guarded_nth,
        .read=guarded_read_file, .write=guarded_write_file, .create=guarded_create,
        .remove=guarded_remove_path, .rename=guarded_rename_path, .truncate=guarded_truncate_path
#endif
    },
    IFS_FS_IDENTITY_TAG_V2, identify_format_v2
};
#if !defined(IFS_EXFAT_FIRMWARE_BUILD)
/* The hosted formatter owns the default media geometry and check policy. */
static int default_format_profile(IfsFsFormatProfileV2 *p)
{
    if(!p || p->structure_bytes<sizeof(*p))return IFS_FS_INVALID;
    *p=(IfsFsFormatProfileV2){
        .structure_bytes=sizeof(*p), .flags=IFS_FS_FORMAT_REQUIRE_CHECK,
        .format_variant=64u, .probe_variant=64u,
        .layout=IFS_FS_LAYOUT_MULTI_EXTENT,
        /* 128 MiB is the existing real-media qualification floor;
         * 2 GiB is a recommended corpus size, not an on-disk limit.
         * No upper limit is declared until the native geometry is tested. */
        .minimum_bytes=128ull*1024u*1024u,
        .recommended_bytes=2048ull*1024u*1024u,
        .maximum_bytes=0u
    };
    return IFS_FS_OK;
}
static const IfsFsFormatProfileOpsV2 format_profile_ops={
    .header={IFS_FS_GROUP_ABI_V2,sizeof(IfsFsFormatProfileOpsV2),
             IFS_FS_GROUP_FORMAT_PROFILE,0u,IFS_FS_FORMAT_PROFILE_DEFAULT},
    .get_default=default_format_profile
};
#endif
static const IfsFsGroupHeaderV2 *query_v2(
    uint32_t id,uint32_t min,uint32_t max){
    if (min>IFS_FS_GROUP_ABI_V2 || max<IFS_FS_GROUP_ABI_V2) return NULL;
    if (id==IFS_FS_GROUP_CORE) return &group_core.base.header;
    if (id==IFS_FS_GROUP_VOLUME) return &group_volume.header;
#if !defined(IFS_EXFAT_FIRMWARE_BUILD)
    if (id==IFS_FS_GROUP_DEFRAG) return &group_defrag.header;
    if (id==IFS_FS_GROUP_ALLOCATION) return &allocation_group.header;
    if (id==IFS_FS_GROUP_FORMAT_PROFILE) return &format_profile_ops.header;
#endif
    return NULL;
}
__attribute__((used,retain,section(".ifsmeta")))
static const char common_v2_identity[]="IFS-MODULE:exfat:common2";
static const IfsPartitionModuleV2 descriptor_v2 = {
    {
    .abi_version=IFS_FS_COMMON_ABI_V2,
    .structure_bytes=sizeof(IfsPartitionModuleV2),
    .format_id="exfat",
    #if defined(IFS_EXFAT_FIRMWARE_BUILD)
    .runtime_profiles=IFS_FS_PROFILE_FREESTANDING|IFS_FS_PROFILE_FIRMWARE,
#else
    .runtime_profiles=(IFS_FS_PROFILE_HOSTED | IFS_FS_PROFILE_FREESTANDING | IFS_FS_PROFILE_FIRMWARE),
#endif
    .group_mask=IFS_FS_GROUP_BIT(IFS_FS_GROUP_CORE)|
                IFS_FS_GROUP_BIT(IFS_FS_GROUP_VOLUME)
#if !defined(IFS_EXFAT_FIRMWARE_BUILD)
                |IFS_FS_GROUP_BIT(IFS_FS_GROUP_DEFRAG)|IFS_FS_GROUP_BIT(IFS_FS_GROUP_ALLOCATION)
                |IFS_FS_GROUP_BIT(IFS_FS_GROUP_FORMAT_PROFILE)
#endif
                ,
    .query_group=query_v2
},
    IFS_PARTITION_PROVIDER_V2
};
__attribute__((visibility("default")))
const IfsFsModuleApiV2 *infiltrator_filesystem_api_v2(void){
    return &descriptor_v2.base;
}
