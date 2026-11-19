#include <lk/block.h>
#include <lk/endian.h>
#include <lk/memory.h>

static lk_u32 crc(lk_u32 value, const unsigned char *p, lk_u32 size)
{
    while (size--) {
        value ^= *p++;
        for (unsigned bit=0; bit<8; ++bit) value = (value>>1) ^ (0xedb88320U & (0U-(value&1)));
    }
    return value;
}
static int name_matches(const unsigned char *entry,const char *name,unsigned length)
{
    /* Like ios-sweet, stop at the UTF-16 terminator, not its unused padding. */
    for(unsigned j=0;j<length;++j){
        unsigned a=(unsigned char)name[j];
        unsigned b=entry[56+2*j] | (unsigned)entry[57+2*j]<<8;
        /* MTK stock labels are commonly upper-case while Android's by-name
         * aliases are lower-case. Fold ASCII without touching non-ASCII. */
        if(a>='a'&&a<='z')a-=32;
        if(b>='a'&&b<='z')b-=32;
        if(a!=b)return 0;
    }
    if(length==36)return 1;
    /* GPT labels are space-padded inside the fixed 36-character UTF-16
     * field. Accept either a NUL or one space as the terminator; a following
     * non-space character still rejects the match. */
    unsigned next=entry[56+2*length] | (unsigned)entry[57+2*length]<<8;
    return !next || next==' ';
}
static int find_table(const struct lk_block *d,const char *name,unsigned name_len,
                      unsigned char *scratch,lk_u64 location,struct lk_gpt_partition *out,
                      struct lk_gpt_check *check)
{
    unsigned char *header=scratch,*block=header+d->size;
    check->header=location;check->stage="read-header";
    int error=d->read(d->context,location,1,header);if(error)return error;
    check->signature=lk_read_le64(header);check->stage="signature";
    if(check->signature!=0x5452415020494645ULL)return LK_BLOCK_NOT_FOUND;
    check->revision=lk_read_le32(header+8);check->header_size=lk_read_le32(header+12);
    check->reserved=lk_read_le32(header+20);check->current=lk_read_le64(header+24);
    check->alternate=lk_read_le64(header+32);check->first=lk_read_le64(header+40);
    check->last=lk_read_le64(header+48);check->table=lk_read_le64(header+72);
    check->entries=lk_read_le32(header+80);check->entry_size=lk_read_le32(header+84);
    check->stage="header-fields";
    if(check->revision!=0x10000 || check->header_size<92 || check->header_size>d->size || check->reserved)
        return LK_BLOCK_INVALID;
    check->stage="header-crc";check->crc_expected=lk_read_le32(header+16);
    memset(header+16,0,4);check->crc_actual=~crc(~0U,header,check->header_size);
    if(check->crc_actual!=check->crc_expected)return LK_BLOCK_INVALID;
    lk_u64 first=check->first,last=check->last,table=check->table;
    lk_u32 count=check->entries,size=check->entry_size,table_crc=lk_read_le32(header+88);
    check->stage="geometry";
    /* As in Linux block/partitions/efi.c, a stale alternate_lba alone does
     * not invalidate a CRC-valid primary table after capacity changes. */
    if(check->current!=location || first<2 || last<first || last>=d->count ||
       (location>=first && location<=last) || !count || count>4096 ||
       size<128 || size>1024 || (size&(size-1)) || table<2)
        return LK_BLOCK_INVALID;
    lk_u64 table_bytes=(lk_u64)count*size,blocks=(table_bytes+d->size-1)/d->size;
    check->stage="table-bounds";
    if(table>=d->count || blocks>d->count-table ||
       !(table+blocks<=first || table>last) ||
       (location>=table && location-table<blocks))return LK_BLOCK_INVALID;
    if(size>d->size)return LK_BLOCK_UNSUPPORTED;
    lk_u32 sum=~0U,found=0;int invalid=0;
    struct lk_gpt_partition candidate={0};
    for(lk_u64 b=0;b<blocks;++b){
        check->stage="read-table";
        error=d->read(d->context,table+b,1,block);if(error)return error;
        lk_u32 n=table_bytes-b*d->size<d->size ? (lk_u32)(table_bytes-b*d->size):d->size;
        sum=crc(sum,block,n);
        for(lk_u32 at=0;at<n;at+=size){
            const unsigned char *entry=block+at;
            unsigned used=0;for(unsigned j=0;j<16;++j)used|=entry[j];
            if(!used || !name_matches(entry,name,name_len))continue;
            lk_u64 begin=lk_read_le64(entry+32),end=lk_read_le64(entry+40);
            check->entry_index=(lk_u32)((b*d->size+at)/size);
            check->entry_first=begin;check->entry_last=end;
            /* Only expose the requested partition. Unrelated vendor entries
             * cannot invalidate it, but its own usable-range bounds must hold. */
            if(begin<first || end<begin || end>last)invalid=1;
            ++found;candidate.first=begin;candidate.count=end-begin+1;
            memcpy(candidate.guid,entry+16,16);
        }
    }
    check->stage="table-crc";check->crc_expected=table_crc;check->crc_actual=~sum;
    if(check->crc_actual!=check->crc_expected)return LK_BLOCK_INVALID;
    check->table_valid=1;
    if(invalid){check->stage="partition-bounds";return LK_BLOCK_INVALID;}
    if(found>1){check->stage="duplicate-name";return LK_BLOCK_INVALID;}
    if(!found){check->stage="partition-name";return LK_BLOCK_NOT_FOUND;}
    *out=candidate;check->stage="ready";return 0;
}
int lk_gpt_find_report(const struct lk_block *d,const char *name,void *scratch,lk_u32 bytes,
                       struct lk_gpt_partition *out,struct lk_gpt_report *report)
{
    struct lk_gpt_report local={0};if(!report)report=&local;
    memset(report,0,sizeof(*report));report->primary.stage="arguments";
    report->primary.error=LK_BLOCK_INVALID;
    if(!out)return LK_BLOCK_INVALID;
    memset(out,0,sizeof(*out));
    if(!d || !d->read || d->size<512 || d->size>4096 || (d->size&(d->size-1)) ||
       bytes<d->size*2 || !scratch || !name || !name[0] || d->count<4)return LK_BLOCK_INVALID;
    unsigned length=0;
    while(name[length]){if(length==36 || (unsigned char)name[length]>127)return LK_BLOCK_INVALID;++length;}
    int error=find_table(d,name,length,scratch,1,out,&report->primary);
    report->primary.error=error;
    /* A complete valid primary table is authoritative even when the requested
     * partition is absent/invalid. Never resurrect a stale backup partition. */
    if(!error || report->primary.table_valid || error==LK_BLOCK_IO || error==LK_BLOCK_TIMEOUT ||
       error==LK_BLOCK_BUSY)return error;
    /* The canonical backup location is known independently of untrusted
     * primary-header fields, including when the primary CRC is corrupt. */
    error=find_table(d,name,length,scratch,d->count-1,out,&report->backup);
    report->backup.error=error;
    if(!error){report->used_backup=1;return 0;}
    if(report->backup.table_valid || error==LK_BLOCK_IO || error==LK_BLOCK_TIMEOUT ||
       error==LK_BLOCK_BUSY)return error;
    /* Missing backup must not hide the useful primary CRC/geometry failure. */
    return report->primary.error==LK_BLOCK_NOT_FOUND ? error:report->primary.error;
}
int lk_gpt_find(const struct lk_block *d,const char *name,void *scratch,lk_u32 bytes,
                struct lk_gpt_partition *out)
{return lk_gpt_find_report(d,name,scratch,bytes,out,0);}
/* Bounded index lookup used only when a stock MTK label is not the Android
 * by-name string. The entry still passes the same GPT CRC and range checks. */
static int find_table_index(const struct lk_block *d,unsigned index,
                            unsigned char *scratch,lk_u64 location,
                            struct lk_gpt_partition *out,
                            struct lk_gpt_check *check)
{
    unsigned char *header=scratch,*block=header+d->size;
    check->header=location;check->stage="read-header";
    int error=d->read(d->context,location,1,header);if(error)return error;
    check->signature=lk_read_le64(header);check->stage="signature";
    if(check->signature!=0x5452415020494645ULL)return LK_BLOCK_NOT_FOUND;
    check->revision=lk_read_le32(header+8);check->header_size=lk_read_le32(header+12);
    check->reserved=lk_read_le32(header+20);check->current=lk_read_le64(header+24);
    check->alternate=lk_read_le64(header+32);check->first=lk_read_le64(header+40);
    check->last=lk_read_le64(header+48);check->table=lk_read_le64(header+72);
    check->entries=lk_read_le32(header+80);check->entry_size=lk_read_le32(header+84);
    check->stage="header-fields";
    if(check->revision!=0x10000 || check->header_size<92 || check->header_size>d->size || check->reserved)
        return LK_BLOCK_INVALID;
    check->stage="header-crc";check->crc_expected=lk_read_le32(header+16);
    memset(header+16,0,4);check->crc_actual=~crc(~0U,header,check->header_size);
    if(check->crc_actual!=check->crc_expected)return LK_BLOCK_INVALID;
    lk_u64 first=check->first,last=check->last,table=check->table;
    lk_u32 count=check->entries,size=check->entry_size,table_crc=lk_read_le32(header+88);
    check->stage="geometry";
    if(check->current!=location || first<2 || last<first || last>=d->count ||
       (location>=first && location<=last) || !count || count>4096 ||
       size<128 || size>1024 || (size&(size-1)) || table<2)
        return LK_BLOCK_INVALID;
    if(index>=count)return LK_BLOCK_NOT_FOUND;
    lk_u64 table_bytes=(lk_u64)count*size,blocks=(table_bytes+d->size-1)/d->size;
    check->stage="table-bounds";
    if(table>=d->count || blocks>d->count-table ||
       !(table+blocks<=first || table>last) ||
       (location>=table && location-table<blocks))return LK_BLOCK_INVALID;
    if(size>d->size)return LK_BLOCK_UNSUPPORTED;
    lk_u32 sum=~0U;int found=0;struct lk_gpt_partition candidate={0};
    for(lk_u64 b=0;b<blocks;++b){
        check->stage="read-table";
        error=d->read(d->context,table+b,1,block);if(error)return error;
        lk_u32 n=table_bytes-b*d->size<d->size ? (lk_u32)(table_bytes-b*d->size):d->size;
        sum=crc(sum,block,n);
        for(lk_u32 at=0;at<n;at+=size){
            const unsigned char *entry=block+at;
            unsigned entry_index=(unsigned)((b*d->size+at)/size);
            if(entry_index!=index)continue;
            unsigned used=0;for(unsigned j=0;j<16;++j)used|=entry[j];
            if(!used){check->stage="partition-unused";return LK_BLOCK_NOT_FOUND;}
            lk_u64 begin=lk_read_le64(entry+32),end=lk_read_le64(entry+40);
            check->entry_index=entry_index;check->entry_first=begin;check->entry_last=end;
            if(begin<first || end<begin || end>last){check->stage="partition-bounds";return LK_BLOCK_INVALID;}
            candidate.first=begin;candidate.count=end-begin+1;
            memcpy(candidate.guid,entry+16,16);found=1;
        }
    }
    check->stage="table-crc";check->crc_expected=table_crc;check->crc_actual=~sum;
    if(check->crc_actual!=check->crc_expected)return LK_BLOCK_INVALID;
    check->table_valid=1;
    if(!found){check->stage="partition-index";return LK_BLOCK_NOT_FOUND;}
    *out=candidate;check->stage="ready";return 0;
}
int lk_gpt_find_index(const struct lk_block *d,unsigned index,void *scratch,
                      lk_u32 bytes,struct lk_gpt_partition *out)
{
    if(!out)return LK_BLOCK_INVALID;
    memset(out,0,sizeof(*out));
    if(!d || !d->read || d->size<512 || d->size>4096 || (d->size&(d->size-1)) ||
       bytes<d->size*2 || !scratch || d->count<4)return LK_BLOCK_INVALID;
    struct lk_gpt_check primary={0},backup={0};
    int error=find_table_index(d,index,scratch,1,out,&primary);
    if(!error || primary.table_valid || error==LK_BLOCK_IO || error==LK_BLOCK_TIMEOUT ||
       error==LK_BLOCK_BUSY)return error;
    error=find_table_index(d,index,scratch,d->count-1,out,&backup);
    return error;
}
