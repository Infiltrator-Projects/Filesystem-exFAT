/* SPDX-License-Identifier: GPL-3.0-or-later
 * Native exFAT whole-stream relocation with allocation-bitmap and entry-set
 * redo. The source remains allocated until its complete replacement payload
 * has been written, flushed and read back. NoFatChain makes a new run
 * directly interoperable; stale FAT values in free/NoFatChain allocations
 * are not authoritative. No external process or legacy provider is used.
 *
 * Directory trees are walked from their native stream entry sets.  Unknown
 * extensions, overlarge redo sets and unavailable contiguous destinations
 * are rejected during read-only planning.
 */
#ifndef IFS_EXFAT_RELOCATION_H
#define IFS_EXFAT_RELOCATION_H
#define ER_ROOT_MAX (16u*1024u*1024u)
#define ER_BITMAP_MAX (32u*1024u*1024u)
#define ER_UNIT_MAX (1024u*1024u)
typedef struct {
    uint64_t offset,size,hash;
    uint32_t directory,entries,count,target,reserve;
    uint32_t *chain;
} ErFile;
typedef struct {
    uint32_t size,sector_count;
    uint8_t *data;
    uint32_t *sectors;
} ErDirectory;
typedef struct {
    EjGeom g;
    uint32_t bitmap_base,bitmap_bytes,bitmap_size;
    uint8_t *bitmap;
    ErDirectory *directories;
    uint32_t directory_count,directory_capacity;
    ErFile *files;
    uint32_t file_count,capacity,policy;
    int executed;
} ErPlan;
static ErPlan *er_active;
static uintptr_t er_generation,er_token;
static int er_has_plan(void){return er_active!=NULL;}
static void er_destroy(ErPlan *p)
{
    const IfsFsHostRuntimeV2 *h=&s.host;
    if(!p)return;
    if(p->files){
        for(uint32_t i=0u;i<p->file_count;++i)
            if(p->files[i].chain)h->release(h->context,p->files[i].chain);
        h->release(h->context,p->files);
    }
    if(p->directories){
        for(uint32_t i=0u;i<p->directory_count;++i){
            if(p->directories[i].data)h->release(h->context,p->directories[i].data);
            if(p->directories[i].sectors)h->release(h->context,p->directories[i].sectors);
        }
        h->release(h->context,p->directories);
    }
    if(p->bitmap)h->release(h->context,p->bitmap);
    h->release(h->context,p);
}
static void er_discard(void)
{er_destroy(er_active);er_active=NULL;er_token=0u;}
static int er_cancel(const IfsFsHostRuntimeV2 *h)
{return h->cancelled && h->cancelled(h->context);}
static int er_bit(const uint8_t *b,uint32_t cluster)
{uint32_t k=cluster-2u;return (b[k/8u]&(1u<<(k%8u)))!=0u;}
static void er_set(uint8_t *b,uint32_t cluster,int on)
{
    uint32_t k=cluster-2u;uint8_t mask=(uint8_t)(1u<<(k%8u));
    if(on)b[k/8u]|=mask;else b[k/8u]&=(uint8_t)~mask;
}
static uint64_t er_hash(uint64_t hash,const uint8_t *b,uint32_t n)
{for(uint32_t i=0u;i<n;++i)hash=(hash^b[i])*UINT64_C(1099511628211);return hash;}
#define ER_HASH_INITIAL UINT64_C(14695981039346656037)
static uint16_t er_checksum(const uint8_t *entry,uint32_t n)
{
    uint16_t sum=0u;
    for(uint32_t i=0u;i<n;++i)
        if(i!=2u && i!=3u)sum=(uint16_t)(((sum>>1)|(sum<<15))+entry[i]);
    return sum;
}
static int er_grow_directories(ErPlan *p)
{
    const IfsFsHostRuntimeV2 *h=&s.host;
    uint32_t capacity=p->directory_capacity?p->directory_capacity*2u:
        (p->g.clusters<16u?p->g.clusters:16u);
    if(capacity<p->directory_capacity || capacity>p->g.clusters)
        capacity=p->g.clusters;
    if(capacity==p->directory_capacity)return IFS_FS_UNSUPPORTED;
    ErDirectory *next=h->allocate(h->context,(size_t)capacity*sizeof(*next));
    if(!next)return IFS_FS_NO_MEMORY;
    memset(next,0,(size_t)capacity*sizeof(*next));
    if(p->directories){
        memcpy(next,p->directories,(size_t)p->directory_count*sizeof(*next));
        h->release(h->context,p->directories);
    }
    p->directories=next;p->directory_capacity=capacity;return IFS_FS_OK;
}
static int er_load_directory(ErPlan *p,uint32_t first,uint64_t bytes,
                             int contiguous,uint32_t *index)
{
    const IfsFsHostRuntimeV2 *h=&s.host;const EjGeom *g=&p->g;
    uint32_t count=0u,c=first;
    if(bytes){
        uint64_t blocks=bytes/g->unit+(bytes%g->unit!=0u);
        if(blocks>g->clusters || blocks*g->unit>ER_ROOT_MAX)return IFS_FS_UNSUPPORTED;
        count=(uint32_t)blocks;
    } else {
        for(;;){
            if(er_cancel(h))return IFS_FS_BUSY;
            if(c<2u || c>=g->clusters+2u || count>=g->clusters)return IFS_FS_CORRUPT;
            if(++count>ER_ROOT_MAX/g->unit)return IFS_FS_UNSUPPORTED;
            int rc=ej_next(h,g,c,&c);if(rc!=IFS_FS_OK)return rc;
            if(c>=0x7ffffff8u)break;
        }
    }
    if(!count)return IFS_FS_CORRUPT;
    if(p->directory_count==p->directory_capacity){
        int rc=er_grow_directories(p);if(rc!=IFS_FS_OK)return rc;
    }
    ErDirectory *d=&p->directories[p->directory_count];
    uint32_t allocated=count*g->unit;
    d->size=bytes?(uint32_t)bytes:allocated;d->sector_count=count*g->spc;
    d->data=h->allocate(h->context,allocated);
    d->sectors=h->allocate(h->context,(size_t)d->sector_count*sizeof(*d->sectors));
    if(!d->data || !d->sectors)return IFS_FS_NO_MEMORY;
    c=first;
    for(uint32_t i=0u;i<count;++i){
        if(c<2u || c>=g->clusters+2u)return IFS_FS_CORRUPT;
        uint64_t start=ej_cluster_sector(g,c);
        for(uint32_t j=0u;j<g->spc;++j)d->sectors[i*g->spc+j]=(uint32_t)(start+j);
        int rc=ifs_fs_host_read_bytes_v2(h,start*g->sector,
                    d->data+(size_t)i*g->unit,g->unit);
        if(rc!=IFS_FS_OK)return rc;
        if(i+1u<count){
            if(contiguous)++c;
            else {rc=ej_next(h,g,c,&c);if(rc!=IFS_FS_OK)return rc;}
        }
    }
    *index=p->directory_count++;return IFS_FS_OK;
}
static int er_file_chain(ErPlan *p,ErFile *f,const uint8_t *stream,uint8_t *data)
{
    const IfsFsHostRuntimeV2 *h=&s.host;const EjGeom *g=&p->g;
    uint64_t length=exfat_le64(stream+24),valid=exfat_le64(stream+8);
    uint64_t blocks=length/g->unit+(length%g->unit!=0u);
    uint32_t cluster=exfat_le32(stream+20);
    if(valid>length || blocks>g->clusters || !(stream[1]&1u) || (stream[1]&~3u))
        return IFS_FS_CORRUPT;
    f->size=length;f->count=(uint32_t)blocks;
    if(!blocks)return cluster?IFS_FS_CORRUPT:IFS_FS_OK;
    if(blocks>SIZE_MAX/sizeof(*f->chain))return IFS_FS_UNSUPPORTED;
    f->chain=h->allocate(h->context,(size_t)blocks*sizeof(*f->chain));
    if(!f->chain)return IFS_FS_NO_MEMORY;
    f->hash=ER_HASH_INITIAL;
    for(uint32_t i=0u;i<f->count;++i){
        if(er_cancel(h))return IFS_FS_BUSY;
        if(cluster<2u || cluster>=g->clusters+2u || !er_bit(p->bitmap,cluster))
            return IFS_FS_CORRUPT;
        f->chain[i]=cluster;
        int rc=ifs_fs_host_read_bytes_v2(h,ej_cluster_sector(g,cluster)*g->sector,data,g->unit);
        if(rc!=IFS_FS_OK)return rc;
        f->hash=er_hash(f->hash,data,g->unit);
        if(stream[1]&2u){++cluster;continue;}
        rc=ej_next(h,g,cluster,&cluster);if(rc!=IFS_FS_OK)return rc;
        if((i+1u==f->count && cluster<0x7ffffff8u) ||
           (i+1u<f->count && (cluster<2u || cluster>=g->clusters+2u)))
            return IFS_FS_CORRUPT;
    }
    return IFS_FS_OK;
}
static int er_unique(uint32_t *items,uint32_t *n,uint32_t value)
{
    for(uint32_t i=0u;i<*n;++i)if(items[i]==value)return 1;
    if(*n==EJ_MAX_PATCH)return 0;
    items[(*n)++]=value;return 1;
}
/* Conservative redo bound: count every bitmap sector that may change and
 * every directory sector occupied by this complete entry set. */
static int er_fits(const ErPlan *p,const ErFile *f)
{
    const EjGeom *g=&p->g;
    const ErDirectory *d=&p->directories[f->directory];
    uint32_t items[EJ_MAX_PATCH],n=0u;
    for(uint32_t i=0u;i<f->count;++i){
        uint32_t a=p->bitmap_base+(f->chain[i]-2u)/8u/g->sector;
        uint32_t b=p->bitmap_base+(f->target+i-2u)/8u/g->sector;
        if(!er_unique(items,&n,a)||!er_unique(items,&n,b))return 0;
    }
    for(uint64_t k=f->offset/g->sector;k<=(f->offset+f->entries*32u-1u)/g->sector;++k)
        if(!er_unique(items,&n,d->sectors[k]))return 0;
    return EJ_RECORD+n*8u<=g->sector;
}
static int er_grow_files(ErPlan *p)
{
    const IfsFsHostRuntimeV2 *h=&s.host;
    uint32_t capacity=p->capacity?p->capacity*2u:
        (p->g.clusters<64u?p->g.clusters:64u);
    if(capacity<p->capacity || capacity>p->g.clusters)capacity=p->g.clusters;
    if(capacity==p->capacity)return IFS_FS_UNSUPPORTED;
    ErFile *next=h->allocate(h->context,(size_t)capacity*sizeof(*next));
    if(!next)return IFS_FS_NO_MEMORY;
    memset(next,0,(size_t)capacity*sizeof(*next));
    if(p->files){
        memcpy(next,p->files,(size_t)p->file_count*sizeof(*next));
        h->release(h->context,p->files);
    }
    p->files=next;p->capacity=capacity;return IFS_FS_OK;
}
static int er_scan_directory(ErPlan *p,uint32_t directory,uint8_t *scratch,unsigned depth)
{
    const IfsFsHostRuntimeV2 *h=&s.host;
    if(depth>64u || directory>=p->directory_count)return IFS_FS_UNSUPPORTED;
    for(uint32_t at=0u;;){
        ErDirectory *d=&p->directories[directory];
        if(at>=d->size)break;
        if(er_cancel(h))return IFS_FS_BUSY;
        uint8_t *entry=d->data+at;
        if(!entry[0])break;
        if(!(entry[0]&0x80u) || entry[0]==0x81u || entry[0]==0x82u ||
           entry[0]==0x83u || entry[0]==0xa0u){at+=32u;continue;}
        if(entry[0]!=0x85u)return IFS_FS_UNSUPPORTED;
        uint32_t n=(uint32_t)entry[1]+1u;
        if(n<3u || n>19u || n*32u>d->size-at || entry[32]!=0xc0u ||
           er_checksum(entry,n*32u)!=((uint16_t)entry[2]|((uint16_t)entry[3]<<8)))
            return IFS_FS_CORRUPT;
        const uint32_t names=entry[35];
        if(!names || n!=2u+(names+14u)/15u)return IFS_FS_CORRUPT;
        for(uint32_t i=2u;i<n;++i)if(entry[i*32u]!=0xc1u)return IFS_FS_UNSUPPORTED;
        uint8_t *stream=entry+32;
        if(entry[4]&0x10u){
            uint64_t bytes=exfat_le64(stream+24),valid=exfat_le64(stream+8);
            uint32_t first=exfat_le32(stream+20);
            if(valid>bytes || !bytes || !(stream[1]&1u) || (stream[1]&~3u))
                return IFS_FS_CORRUPT;
            uint32_t child=0u;
            int rc=er_load_directory(p,first,bytes,(stream[1]&2u)!=0u,&child);
            if(rc!=IFS_FS_OK)return rc;
            rc=er_scan_directory(p,child,scratch,depth+1u);if(rc!=IFS_FS_OK)return rc;
        } else {
            if(p->file_count==p->capacity){
                int rc=er_grow_files(p);if(rc!=IFS_FS_OK)return rc;
            }
            ErFile *f=&p->files[p->file_count++];
            f->directory=directory;f->offset=at;f->entries=n;
            int rc=er_file_chain(p,f,stream,scratch);if(rc!=IFS_FS_OK)return rc;
            f->reserve=p->policy?(f->count+9u)/10u:0u;
        }
        at+=n*32u;
    }
    return IFS_FS_OK;
}
static int er_scan(ErPlan *p,uint8_t *scratch)
{
    const IfsFsHostRuntimeV2 *h=&s.host;const EjGeom *g=&p->g;
    int rc=er_scan_directory(p,0u,scratch,0u);if(rc!=IFS_FS_OK)return rc;
    /* Simulate exact future allocation order. A destination must be
     * unallocated before the associated file's commit. Source clusters
     * become available only after that move; growth gaps remain excluded. */
    uint8_t *sim=h->allocate(h->context,p->bitmap_size);
    if(!sim)return IFS_FS_NO_MEMORY;
    memcpy(sim,p->bitmap,p->bitmap_size);
    rc=IFS_FS_OK;
    for(uint32_t i=0u;i<p->file_count;++i){
        ErFile *f=&p->files[i];if(!f->count)continue;
        uint32_t need=f->count+f->reserve;
        if(need>g->clusters){rc=IFS_FS_NO_SPACE;break;}
        int keep=f->chain[0]<=g->clusters+2u-need;
        for(uint32_t j=1u;j<f->count && keep;++j)
            if(f->chain[j]!=f->chain[0]+j)keep=0;
        for(uint32_t j=0u;j<f->reserve && keep;++j)
            if(er_bit(sim,f->chain[0]+f->count+j))keep=0;
        if(keep)f->target=f->chain[0];
        else {
            uint32_t run=0u;
            for(uint32_t k=2u;k<g->clusters+2u;++k){
                if(er_cancel(h)){rc=IFS_FS_BUSY;goto done;}
                run=er_bit(sim,k)?0u:run+1u;
                if(run==need){f->target=k+1u-need;break;}
            }
            if(!f->target){rc=IFS_FS_NO_SPACE;break;}
            if(s.journal_present && !er_fits(p,f)){rc=IFS_FS_UNSUPPORTED;break;}
            for(uint32_t j=0u;j<f->count;++j)er_set(sim,f->chain[j],0);
        }
        for(uint32_t j=0u;j<need;++j)er_set(sim,f->target+j,1);
    }
done:
    h->release(h->context,sim);return rc;
}
static int er_plan(void *v,const char *path,uint32_t policy,void **out)
{
    if(!out)return IFS_FS_INVALID;
    *out=NULL;
    if(!live(v)||!path)return IFS_FS_INVALID;
    if(strcmp(path,"/") || (policy!=0u && policy!=10u))
        return IFS_FS_UNSUPPORTED;
    if(er_active || er_generation==UINTPTR_MAX)return IFS_FS_BUSY;
    const IfsFsHostRuntimeV2 *h=&s.host;
    uint32_t sector=0u,cluster=0u;
    int rc=geometry(h,&sector,&cluster);if(rc!=IFS_FS_OK)return rc;
    EjGeom g;rc=ej_native_geometry(h,sector,&g);if(rc!=IFS_FS_OK)return rc;
    if(g.unit>ER_UNIT_MAX || sector!=h->logical_sector_bytes ||
       (s.journal_present && sector!=h->physical_sector_bytes))
        return IFS_FS_UNSUPPORTED;
    if(s.journal_present){
        uint8_t header[4096];rc=ej_select(h,&g,header);if(rc!=IFS_FS_OK)return rc;
        if(exfat_le32(header+12))return IFS_FS_CORRUPT;
    } else {
        int dirty=0;rc=ej_is_dirty(h,&g,&dirty);if(rc!=IFS_FS_OK)return rc;
        if(dirty && !s.session_dirty)return IFS_FS_CORRUPT;
    }
    uint64_t errors=0u;rc=ifs_exfat_engine_check(h,&errors);
    if(rc!=IFS_FS_OK || errors)return rc!=IFS_FS_OK?rc:IFS_FS_CORRUPT;
    ErPlan *p=h->allocate(h->context,sizeof(*p));
    if(!p)return IFS_FS_NO_MEMORY;
    memset(p,0,sizeof(*p));p->g=g;p->policy=policy;
    uint8_t *data=NULL;
    rc=ej_bitmap(h,&g,&p->bitmap_base,&p->bitmap_bytes);if(rc!=IFS_FS_OK)goto done;
    if(!p->bitmap_bytes || p->bitmap_bytes>ER_BITMAP_MAX){rc=IFS_FS_UNSUPPORTED;goto done;}
    p->bitmap_size=(p->bitmap_bytes+sector-1u)/sector*sector;
    p->bitmap=h->allocate(h->context,p->bitmap_size);data=h->allocate(h->context,g.unit);
    if(!p->bitmap || !data){rc=IFS_FS_NO_MEMORY;goto done;}
    rc=ifs_fs_host_read_bytes_v2(h,(uint64_t)p->bitmap_base*sector,p->bitmap,p->bitmap_size);
    if(rc!=IFS_FS_OK)goto done;
    uint32_t root=0u;rc=er_load_directory(p,g.root,0u,0,&root);
    if(rc!=IFS_FS_OK)goto done;
    if(root){rc=IFS_FS_CORRUPT;goto done;}
    rc=er_scan(p,data);if(rc!=IFS_FS_OK)goto done;
    er_active=p;er_token=++er_generation;*out=(void *)er_token;p=NULL;
done:
    if(data)h->release(h->context,data);
    er_destroy(p);return rc;
}
static ErPlan *er_lookup(void *v,void *plan)
{return live(v) && plan && (uintptr_t)plan==er_token?er_active:NULL;}
static int er_unchanged(const ErPlan *p)
{
    const IfsFsHostRuntimeV2 *h=&s.host;const EjGeom *g=&p->g;
    uint8_t raw[4096];
    for(uint32_t n=0u;n<p->bitmap_size/g->sector;++n){
        int rc=ej_read(h,g,p->bitmap_base+n,raw);if(rc!=IFS_FS_OK)return rc;
        if(memcmp(raw,p->bitmap+(size_t)n*g->sector,g->sector))return IFS_FS_CORRUPT;
    }
    for(uint32_t i=0u;i<p->directory_count;++i){
        const ErDirectory *d=&p->directories[i];
        for(uint32_t n=0u;n<d->sector_count;++n){
            int rc=ej_read(h,g,d->sectors[n],raw);if(rc!=IFS_FS_OK)return rc;
            if(memcmp(raw,d->data+(size_t)n*g->sector,g->sector))return IFS_FS_CORRUPT;
        }
    }
    return IFS_FS_OK;
}
static int er_move(ErPlan *p,ErFile *f,uint8_t *data,uint32_t io_clusters,
                   uint8_t *after,uint64_t *moved)
{
    const IfsFsHostRuntimeV2 *h=&s.host;const EjGeom *g=&p->g;
    ErDirectory *d=&p->directories[f->directory];
    int unchanged=1;
    for(uint32_t j=0u;j<f->count;++j)
        if(f->chain[j]!=f->target+j){unchanged=0;break;}
    if(unchanged)return IFS_FS_OK;
    uint64_t hash=ER_HASH_INITIAL;
    /* Gather fragmented sources into large sequential destination writes.
     * The original stream remains allocated until its replacement is durable. */
    for(uint32_t j=0u;j<f->count;){
        if(er_cancel(h))return IFS_FS_BUSY;
        uint32_t n=f->count-j;if(n>io_clusters)n=io_clusters;
        for(uint32_t k=0u;k<n;){
            uint32_t src=f->chain[j+k],run=1u;
            while(k+run<n && f->chain[j+k+run]==src+run)++run;
            for(uint32_t x=0u;x<run;++x)
                if(er_bit(p->bitmap,f->target+j+k+x) || !er_bit(p->bitmap,src+x))
                    return IFS_FS_CORRUPT;
            int rc=ifs_fs_host_read_bytes_v2(h,ej_cluster_sector(g,src)*g->sector,
                                             data+(size_t)k*g->unit,run*g->unit);
            if(rc!=IFS_FS_OK)return rc;
            k+=run;
        }
        hash=er_hash(hash,data,n*g->unit);
        int rc=ifs_fs_host_write_bytes_v2(h,ej_cluster_sector(g,f->target+j)*g->sector,
                                          data,n*g->unit);
        if(rc!=IFS_FS_OK)return rc;
        j+=n;
    }
    if(hash!=f->hash)return IFS_FS_CORRUPT;
    int rc=ej_flush(h);if(rc!=IFS_FS_OK)return rc;
    hash=ER_HASH_INITIAL;
    for(uint32_t j=0u;j<f->count;){
        if(er_cancel(h))return IFS_FS_BUSY;
        uint32_t n=f->count-j;if(n>io_clusters)n=io_clusters;
        rc=ifs_fs_host_read_bytes_v2(h,ej_cluster_sector(g,f->target+j)*g->sector,
                                     data,n*g->unit);
        if(rc!=IFS_FS_OK)return rc;
        hash=er_hash(hash,data,n*g->unit);j+=n;
    }
    if(hash!=f->hash)return IFS_FS_IO_ERROR;
    memcpy(after,p->bitmap,p->bitmap_size);
    for(uint32_t j=0u;j<f->count;++j)er_set(after,f->target+j,1);
    uint8_t *entry=d->data+f->offset;
    entry[33]|=2u;ej_put32(entry+52,f->target);
    uint16_t sum=er_checksum(entry,f->entries*32u);
    entry[2]=(uint8_t)sum;entry[3]=(uint8_t)(sum>>8);
    if(s.journal_present){
        /* Legacy volumes retain their existing bounded redo format. */
        EjPatch patches[EJ_MAX_PATCH];uint32_t n=0u;
        for(uint32_t j=0u;j<f->count;++j)er_set(after,f->chain[j],0);
        for(uint32_t j=0u;j<p->bitmap_size/g->sector;++j){
            size_t at=(size_t)j*g->sector;
            if(!memcmp(p->bitmap+at,after+at,g->sector))continue;
            if(n==EJ_MAX_PATCH)return IFS_FS_UNSUPPORTED;
            patches[n++]=(EjPatch){p->bitmap_base+j,after+at};
        }
        for(uint64_t j=f->offset/g->sector;j<=(f->offset+f->entries*32u-1u)/g->sector;++j){
            if(n==EJ_MAX_PATCH)return IFS_FS_UNSUPPORTED;
            patches[n++]=(EjPatch){d->sectors[j],d->data+j*g->sector};
        }
        rc=ej_commit(h,g,patches,n);if(rc!=IFS_FS_OK)return rc;
    } else {
        /* Native bitmap updates are not constrained by legacy redo slots.
         * Reserve replacement, publish the stream entry, retire the source. */
        for(uint32_t j=0u;j<p->bitmap_size/g->sector;++j){
            size_t at=(size_t)j*g->sector;
            if(!memcmp(p->bitmap+at,after+at,g->sector))continue;
            rc=ej_write(h,g,p->bitmap_base+j,after+at);if(rc!=IFS_FS_OK)return rc;
        }
        rc=ej_flush(h);if(rc!=IFS_FS_OK)return rc;
        for(uint64_t j=f->offset/g->sector;j<=(f->offset+f->entries*32u-1u)/g->sector;++j){
            rc=ej_write(h,g,d->sectors[j],d->data+j*g->sector);
            if(rc!=IFS_FS_OK)return rc;
        }
        rc=ej_flush(h);if(rc!=IFS_FS_OK)return rc;
        for(uint32_t j=0u;j<f->count;++j)er_set(after,f->chain[j],0);
        for(uint32_t j=0u;j<p->bitmap_size/g->sector;++j){
            size_t at=(size_t)j*g->sector;
            if(!memcmp(p->bitmap+at,after+at,g->sector))continue;
            rc=ej_write(h,g,p->bitmap_base+j,after+at);if(rc!=IFS_FS_OK)return rc;
        }
        rc=ej_flush(h);if(rc!=IFS_FS_OK)return rc;
    }
    memcpy(p->bitmap,after,p->bitmap_size);
    *moved+=f->size;return IFS_FS_OK;
}
static int er_execute(void *v,void *plan,uint64_t *moved)
{
    if(!moved)return IFS_FS_INVALID;
    *moved=0u;ErPlan *p=er_lookup(v,plan);if(!p)return IFS_FS_INVALID;
    const IfsFsHostRuntimeV2 *h=&s.host;const EjGeom *g=&p->g;
    /* The standard native path uses logical-sector host I/O; only the
     * legacy redo headers require independent physical sectors. */
    if(!ej_mutable(h) || h->logical_sector_bytes!=g->sector ||
       (s.journal_present && !ej_writable(h,g)))return IFS_FS_ACCESS;
    if(p->executed)return IFS_FS_BUSY;
    int rc=er_unchanged(p);if(rc!=IFS_FS_OK)return rc;
    uint32_t io_clusters=1u;
    for(uint32_t i=0u;i<p->file_count;++i)
        if(p->files[i].count>io_clusters)io_clusters=p->files[i].count;
    const uint32_t budget=64u*1024u*1024u/g->unit;
    if(io_clusters>budget)io_clusters=budget;
    uint8_t *data=NULL,*after=h->allocate(h->context,p->bitmap_size);
    while(io_clusters && !(data=h->allocate(h->context,(size_t)io_clusters*g->unit)))
        io_clusters=io_clusters==1u?0u:(io_clusters+1u)/2u;
    if(!data || !after){rc=IFS_FS_NO_MEMORY;goto done;}
    /* Raw on-disk transactions must never race a stale native cache. */
    if(ifs_exfat_engine_unmount()){rc=IFS_FS_IO_ERROR;goto done;}
    s.engine_attached=0;p->executed=-1;
    if(!s.journal_present && !s.session_dirty){rc=ej_volume_dirty(h,g,1);if(rc!=IFS_FS_OK)goto fault;}
    for(uint32_t i=0u;i<p->file_count;++i){
        if(!p->files[i].count)continue;
        rc=er_move(p,&p->files[i],data,io_clusters,after,moved);
        if(rc!=IFS_FS_OK)goto fault;
    }
    {
        IfsFatfsIo io=native(h,g->sector);
        if(ifs_exfat_engine_mount(&io)){rc=IFS_FS_IO_ERROR;goto fault;}
        s.engine_attached=1;
    }
    if(!s.journal_present){
        uint64_t errors=0u;rc=ifs_exfat_engine_check(h,&errors);
        if(rc!=IFS_FS_OK || errors){if(rc==IFS_FS_OK)rc=IFS_FS_CORRUPT;goto fault;}
        rc=ej_volume_dirty(h,g,0);if(rc!=IFS_FS_OK)goto fault;
        s.session_dirty=0;
    }
    p->executed=1;rc=IFS_FS_OK;goto done;
fault:
    /* A committed redo record may survive an ambiguous I/O failure. No
     * further namespace access on this handle; cold writable mount replays. */
    s.fault=1;
done:
    if(data)h->release(h->context,data);
    if(after)h->release(h->context,after);
    return rc;
}
static int er_verify(void *v,void *plan)
{
    ErPlan *p=er_lookup(v,plan);if(!p || p->executed!=1)return IFS_FS_INVALID;
    const IfsFsHostRuntimeV2 *h=&s.host;const EjGeom *g=&p->g;
    int rc=er_unchanged(p);if(rc!=IFS_FS_OK)return rc;
    uint64_t errors=0u;rc=ifs_exfat_engine_check(h,&errors);
    if(rc!=IFS_FS_OK || errors)return rc!=IFS_FS_OK?rc:IFS_FS_CORRUPT;
    uint8_t *data=h->allocate(h->context,g->unit);
    if(!data)return IFS_FS_NO_MEMORY;
    for(uint32_t i=0u;i<p->file_count;++i){
        ErFile *f=&p->files[i];if(!f->count)continue;
        uint64_t hash=ER_HASH_INITIAL;
        for(uint32_t j=0u;j<f->count;++j){
            if(er_cancel(h)){rc=IFS_FS_BUSY;goto done;}
            if(!er_bit(p->bitmap,f->target+j)){rc=IFS_FS_CORRUPT;goto done;}
            rc=ifs_fs_host_read_bytes_v2(h,ej_cluster_sector(g,f->target+j)*g->sector,data,g->unit);
            if(rc!=IFS_FS_OK)goto done;
            hash=er_hash(hash,data,g->unit);
        }
        if(hash!=f->hash){rc=IFS_FS_CORRUPT;goto done;}
        for(uint32_t j=0u;j<f->reserve;++j)
            if(er_bit(p->bitmap,f->target+f->count+j)){rc=IFS_FS_CORRUPT;goto done;}
    }
    rc=IFS_FS_OK;
done:
    h->release(h->context,data);return rc;
}
typedef struct {
    const IfsFsHostRuntimeV2 *h;
    const EjGeom *g;
    uint8_t *map;
    uint32_t map_bytes;
    uint64_t directories;
} ErRepair;
typedef struct {
    ErRepair *repair;
    uint8_t *cluster;
    uint32_t current,slot,slots;
    uint64_t remaining;
    int contiguous,loaded,ended;
} ErIterator;
static int er_repair_directory(ErRepair *r,uint32_t first,uint64_t bytes,
                               int contiguous,unsigned depth);
static int er_repair_mark(ErRepair *r,uint32_t cluster)
{
    if(cluster<2u || cluster>=r->g->clusters+2u)return IFS_FS_CORRUPT;
    uint32_t bit=cluster-2u;
    if(bit/8u>=r->map_bytes || (r->map[bit/8u]&(1u<<(bit%8u))))
        return IFS_FS_CORRUPT;
    r->map[bit/8u]|=(uint8_t)(1u<<(bit%8u));return IFS_FS_OK;
}
static int er_repair_stream(ErRepair *r,uint32_t first,uint64_t bytes,int contiguous)
{
    const EjGeom *g=r->g;
    uint64_t count=bytes/g->unit+(bytes%g->unit!=0u);
    if(!count)return first?IFS_FS_CORRUPT:IFS_FS_OK;
    if(count>g->clusters)return IFS_FS_CORRUPT;
    uint32_t cluster=first;
    for(uint64_t i=0u;i<count;++i){
        int rc=er_repair_mark(r,cluster);if(rc!=IFS_FS_OK)return rc;
        if(i+1u==count)break;
        if(contiguous){++cluster;continue;}
        rc=ej_next(r->h,g,cluster,&cluster);if(rc!=IFS_FS_OK)return rc;
        if(cluster>=0x7ffffff8u)return IFS_FS_CORRUPT;
    }
    if(!contiguous){
        uint32_t next=0u;int rc=ej_next(r->h,g,cluster,&next);
        if(rc!=IFS_FS_OK)return rc;
        if(next<0x7ffffff8u)return IFS_FS_CORRUPT;
    }
    return IFS_FS_OK;
}
static int er_iterator_load(ErIterator *it)
{
    const EjGeom *g=it->repair->g;
    if(it->loaded){
        if(it->remaining==0u){it->ended=1;return IFS_FS_OK;}
        if(it->contiguous)++it->current;
        else {
            uint32_t next=0u;
            int rc=ej_next(it->repair->h,g,it->current,&next);
            if(rc!=IFS_FS_OK)return rc;
            if(next>=0x7ffffff8u){
                if(it->remaining==UINT64_MAX){it->ended=1;return IFS_FS_OK;}
                return IFS_FS_CORRUPT;
            }
            it->current=next;
        }
    }
    int rc=er_repair_mark(it->repair,it->current);if(rc!=IFS_FS_OK)return rc;
    rc=ifs_fs_host_read_bytes_v2(it->repair->h,
        ej_cluster_sector(g,it->current)*g->sector,it->cluster,g->unit);
    if(rc!=IFS_FS_OK)return rc;
    it->slot=0u;it->loaded=1;return IFS_FS_OK;
}
/* Return 1 for an entry, 0 at a clean end, or a Common V2 error negated. */
static int er_iterator_next(ErIterator *it,uint8_t out[32])
{
    if(it->ended)return 0;
    if(!it->loaded || it->slot==it->slots){
        int rc=er_iterator_load(it);if(rc!=IFS_FS_OK)return -rc;
        if(it->ended)return 0;
    }
    if(it->remaining!=UINT64_MAX && it->remaining<32u){
        it->ended=1;return it->remaining? -IFS_FS_CORRUPT:0;
    }
    memcpy(out,it->cluster+(size_t)it->slot*32u,32u);++it->slot;
    if(it->remaining!=UINT64_MAX)it->remaining-=32u;
    if(!out[0])it->ended=1;
    return out[0]?1:0;
}
static int er_repair_directory(ErRepair *r,uint32_t first,uint64_t bytes,
                               int contiguous,unsigned depth)
{
    if(depth>64u || ++r->directories>r->g->clusters)return IFS_FS_UNSUPPORTED;
    uint8_t *buffer=r->h->allocate(r->h->context,r->g->unit);
    if(!buffer)return IFS_FS_NO_MEMORY;
    ErIterator it={r,buffer,first,0u,r->g->unit/32u,
                   bytes?bytes:UINT64_MAX,contiguous,0,0};
    uint8_t set[19u*32u];int rc=IFS_FS_OK;
    for(;;){
        int got=er_iterator_next(&it,set);
        if(got<0){rc=-got;break;}if(!got)break;
        if(!(set[0]&0x80u))continue;
        if(set[0]==0x81u || set[0]==0x82u){
            if(depth){rc=IFS_FS_CORRUPT;break;}
            uint32_t cluster=exfat_le32(set+20);uint64_t length=exfat_le64(set+24);
            rc=er_repair_stream(r,cluster,length,1);if(rc!=IFS_FS_OK)break;
            continue;
        }
        if(set[0]==0x83u || set[0]==0xa0u)continue;
        if(set[0]!=0x85u){rc=IFS_FS_UNSUPPORTED;break;}
        uint32_t count=(uint32_t)set[1]+1u;
        if(count<3u || count>19u){rc=IFS_FS_CORRUPT;break;}
        for(uint32_t n=1u;n<count;++n){
            got=er_iterator_next(&it,set+n*32u);
            if(got<0){rc=-got;break;}if(!got){rc=IFS_FS_CORRUPT;break;}
        }
        if(rc!=IFS_FS_OK)break;
        if(set[32]!=0xc0u || er_checksum(set,count*32u)!=
           ((uint16_t)set[2]|((uint16_t)set[3]<<8))){rc=IFS_FS_CORRUPT;break;}
        uint8_t *stream=set+32u;
        uint64_t length=exfat_le64(stream+24),valid=exfat_le64(stream+8);
        uint32_t cluster=exfat_le32(stream+20);
        if(valid>length || !(stream[1]&1u) || (stream[1]&~3u)){
            rc=IFS_FS_CORRUPT;break;
        }
        int nofat=(stream[1]&2u)!=0u;
        if(set[4]&0x10u)
            rc=length?er_repair_directory(r,cluster,length,nofat,depth+1u):IFS_FS_OK;
        else rc=er_repair_stream(r,cluster,length,nofat);
        if(rc!=IFS_FS_OK)break;
    }
    r->h->release(r->h->context,buffer);return rc;
}
static int er_rebuild_bitmap(const IfsFsHostRuntimeV2 *h,const EjGeom *g,
                             uint64_t *changed)
{
    uint32_t base=0u,bytes=0u;int rc=ej_bitmap(h,g,&base,&bytes);
    if(rc!=IFS_FS_OK)return rc;
    if(!bytes || bytes>ER_BITMAP_MAX)return IFS_FS_UNSUPPORTED;
    uint32_t size=(bytes+g->sector-1u)/g->sector*g->sector;
    uint8_t *old=h->allocate(h->context,size),*map=h->allocate(h->context,size);
    if(!old || !map){rc=IFS_FS_NO_MEMORY;goto done;}
    rc=ifs_fs_host_read_bytes_v2(h,(uint64_t)base*g->sector,old,size);
    if(rc!=IFS_FS_OK)goto done;
    memset(map,0,size);if(size>bytes)memcpy(map+bytes,old+bytes,size-bytes);
    ErRepair repair={h,g,map,bytes,0u};
    rc=er_repair_directory(&repair,g->root,0u,0,0u);if(rc!=IFS_FS_OK)goto done;
    *changed=0u;
    for(uint32_t i=0u;i<bytes;++i){
        uint8_t delta=(uint8_t)(old[i]^map[i]);
        for(;delta;delta&=(uint8_t)(delta-1u))++*changed;
    }
    if(!*changed){rc=IFS_FS_OK;goto done;}
    for(uint32_t n=0u;n<size/g->sector;++n){
        size_t at=(size_t)n*g->sector;
        if(!memcmp(old+at,map+at,g->sector))continue;
        rc=ej_write(h,g,base+n,map+at);if(rc!=IFS_FS_OK)goto done;
    }
    rc=ej_flush(h);
done:
    if(old)h->release(h->context,old);
    if(map)h->release(h->context,map);
    return rc;
}
static int er_recover(void *v,uint32_t flags,uint64_t *repaired)
{
    if(!repaired)return IFS_FS_INVALID;
    *repaired=0u;
    if(!live(v) || flags)return IFS_FS_INVALID;
    if(!s.writable)return IFS_FS_ACCESS;
    if(er_active)return IFS_FS_BUSY;
    if(s.session_dirty)return mutation_checkpoint();
    uint32_t sector=0u,cluster=0u;int rc=geometry(&s.host,&sector,&cluster);
    if(rc!=IFS_FS_OK)return rc;
    EjGeom g;rc=ej_native_geometry(&s.host,sector,&g);if(rc!=IFS_FS_OK)return rc;
    int dirty=0;rc=ej_is_dirty(&s.host,&g,&dirty);if(rc!=IFS_FS_OK)return rc;
    if(!dirty){*repaired=s.recovered;s.recovered=0u;return IFS_FS_OK;}
    if(ifs_exfat_engine_unmount())return IFS_FS_IO_ERROR;
    s.engine_attached=0;
    rc=er_rebuild_bitmap(&s.host,&g,repaired);if(rc!=IFS_FS_OK)goto fault;
    {
        IfsFatfsIo io=native(&s.host,g.sector);
        if(ifs_exfat_engine_mount(&io)){rc=IFS_FS_IO_ERROR;goto fault;}
        s.engine_attached=1;
    }
    {
        uint64_t errors=0u;rc=ifs_exfat_engine_check(&s.host,&errors);
        if(rc!=IFS_FS_OK || errors){if(rc==IFS_FS_OK)rc=IFS_FS_CORRUPT;goto fault;}
    }
    rc=ej_volume_dirty(&s.host,&g,0);if(rc!=IFS_FS_OK)goto fault;
    if(!*repaired)*repaired=1u;
    s.recovered=0u;return IFS_FS_OK;
fault:
    s.fault=1;return rc;
}
static int er_guard_plan(void *v,const char *path,uint32_t policy,void **out)
{
    if(out)*out=NULL;
    if(!v2_enter_operation())return IFS_FS_BUSY;
    return v2_leave_operation(er_plan(v,path,policy,out));
}
static int er_guard_execute(void *v,void *p,uint64_t *moved)
{
    if(moved)*moved=0u;
    if(!v2_enter_operation())return IFS_FS_BUSY;
    return v2_leave_operation(er_execute(v,p,moved));
}
static int er_guard_verify(void *v,void *p)
{
    if(!v2_enter_operation())return IFS_FS_BUSY;
    return v2_leave_operation(er_verify(v,p));
}
static int er_guard_recover(void *v,uint32_t flags,uint64_t *repaired)
{
    if(repaired)*repaired=0u;
    if(!v2_enter_operation())return IFS_FS_BUSY;
    return v2_leave_operation(er_recover(v,flags,repaired));
}
static void er_guard_release(void *v,void *p)
{
    if(!v2_enter_operation())return;
    if(s.mounted && v && (uintptr_t)v==s.handle && p && (uintptr_t)p==er_token)er_discard();
    (void)v2_leave_operation(IFS_FS_OK);
}
#endif
