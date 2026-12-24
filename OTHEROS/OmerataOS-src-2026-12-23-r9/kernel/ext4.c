#include "kstd.h"
#include "ext4.h"
#include "vfs.h"
#include "blk.h"
#include "ksec.h"

#define EXT4_MAGIC        0xEF53
#define INCOMPAT_FILETYPE 0x0002
#define INCOMPAT_EXTENTS  0x0040
#define INCOMPAT_64BIT    0x0080

#define U32(b, o) (*(uint32_t*)((uint8_t*)(b) + (o)))
#define U16(b, o) (*(uint16_t*)((uint8_t*)(b) + (o)))

typedef struct __attribute__((packed)) {
    uint16_t i_mode;
    uint16_t i_uid;
    uint32_t i_size_lo;
    uint32_t i_atime;
    uint32_t i_ctime;
    uint32_t i_mtime;
    uint32_t i_dtime;
    uint16_t i_gid;
    uint16_t i_links_count;
    uint32_t i_blocks_lo;
    uint32_t i_flags;
    uint32_t i_osd1;
    uint32_t i_block[15];
    uint32_t i_generation;
    uint32_t i_file_acl_lo;
    uint32_t i_size_high;
    uint32_t i_obso_faddr;
    uint8_t  i_osd2[12];
    uint16_t i_extra_isize;
} ext4_inode_t;

typedef struct __attribute__((packed)) {
    uint16_t eh_magic;
    uint16_t eh_entries;
    uint16_t eh_max;
    uint16_t eh_depth;
    uint32_t eh_generation;
} ext_hdr_t;

typedef struct __attribute__((packed)) {
    uint32_t ee_block;
    uint16_t ee_len;
    uint16_t ee_start_hi;
    uint32_t ee_start_lo;
} ext_ent_t;

typedef struct __attribute__((packed)) {
    uint32_t ei_block;
    uint32_t ei_leaf_lo;
    uint16_t ei_leaf_hi;
    uint16_t ei_unused;
} ext_idx_t;

#define EXT_MAGIC 0xF30A

/* ext4 area of the OmerataOS image: DATA_SECTORS (90048) 512-byte sectors. */
#define FS_AREA_MAX_BYTES (90048u * 512u)

static fs_info_t fi;
static uint8_t sb_img[1024];   /* cached superblock block (for write-back) */

const fs_info_t *fs_info(void) { return &fi; }

/* ------------------------------------------------------------- raw disk */
static int fs_read_bytes(uint32_t off, void *buf, uint32_t len)
{
    uint8_t *dst = (uint8_t*)buf;
    if (len > FS_AREA_MAX_BYTES || off > FS_AREA_MAX_BYTES - len) return -1;
    uint32_t lba = fi.part_lba + (off >> 9);
    uint32_t skip = off & 511;

    while (len) {
        uint8_t tmp[512];
        if (blk_read(lba, 1, tmp)) return -1;
        uint32_t n = 512 - skip;
        if (n > len) n = len;
        memcpy(dst, tmp + skip, n);
        dst += n;
        len -= n;
        skip = 0;
        lba++;
    }
    return 0;
}

static uint32_t block_off(uint32_t blk) { return blk * fi.block_size; }

/* ---------------------------------------------------------------- mount */
int fs_mount(uint32_t lba)
{
    uint8_t sb[1024];
    memset(&fi, 0, sizeof(fi));
    fi.part_lba = lba;

    if (fs_read_bytes(1024, sb, 1024)) return -1;
    if (U16(sb, 0x38) != EXT4_MAGIC) {
        klog("ext4: bad superblock magic %x at lba %u", U16(sb, 0x38), lba);
        return -1;
    }

    fi.blocks            = U32(sb, 0x04);
    fi.free_blocks       = U32(sb, 0x0C);
    fi.inodes            = U32(sb, 0x00);
    fi.free_inodes       = U32(sb, 0x10);
    fi.blocks_per_group  = U32(sb, 0x20);
    fi.inodes_per_group  = U32(sb, 0x28);
    fi.first_data_block  = U32(sb, 0x14);
    fi.inode_size        = U16(sb, 0x58);
    fi.features_incompat = U32(sb, 0x60);
    memcpy(fi.volume, sb + 0x78, 16);
    fi.volume[16] = 0;

    /* r7: never trust the superblock.  A forged log block size used to
       overflow read_block()'s 4096-byte stack buffer, a zero group count
       divided by zero, and a huge block count wrapped block_off(). */
    uint32_t log_bs = U32(sb, 0x18);
    if (log_bs > 2) {
        sec_event(SEC_EV_EXT4_BAD);
        klog("ext4: bad superblock: log_block_size=%u", log_bs);
        memset(&fi, 0, sizeof(fi));
        return -1;
    }
    fi.block_size = 1024u << log_bs;
    if (fi.blocks == 0 || fi.inodes == 0 || fi.blocks_per_group == 0 ||
        fi.inodes_per_group == 0 || fi.first_data_block >= fi.blocks ||
        (uint64_t)fi.blocks * fi.block_size > FS_AREA_MAX_BYTES ||
        fi.blocks_per_group > fi.block_size * 8u ||
        fi.inodes_per_group > fi.block_size * 8u) {
        sec_event(SEC_EV_EXT4_BAD);
        klog("ext4: bad superblock geometry bs=%u blocks=%u bpg=%u ipg=%u",
             fi.block_size, fi.blocks, fi.blocks_per_group, fi.inodes_per_group);
        memset(&fi, 0, sizeof(fi));
        return -1;
    }

    if (fi.inode_size < 128 || fi.inode_size > 256) fi.inode_size = 128;
    fi.desc_size = (fi.features_incompat & INCOMPAT_64BIT) ? U16(sb, 0xFE) : 32;
    if (fi.desc_size < 32 || fi.desc_size > 64) fi.desc_size = 32;
    fi.groups = (fi.blocks + fi.blocks_per_group - 1) / fi.blocks_per_group;
    fi.mounted = 1;
    memcpy(sb_img, sb, 1024);      /* keep the full block for write-back */

    klog("ext4: mounted '%s' bs=%u blocks=%u inodes=%u groups=%u isz=%u",
         fi.volume, fi.block_size, fi.blocks, fi.inodes, fi.groups, fi.inode_size);
    return 0;
}

/* --------------------------------------------------------------- inodes */
static int read_inode(uint32_t ino, ext4_inode_t *out)
{
    if (ino == 0 || ino > fi.inodes) return -1;

    uint32_t group = (ino - 1) / fi.inodes_per_group;
    uint32_t index = (ino - 1) % fi.inodes_per_group;

    uint8_t gd[32];
    uint32_t gd_off = block_off(fi.first_data_block + 1) + group * fi.desc_size;
    if (fs_read_bytes(gd_off, gd, 32)) return -1;

    uint32_t inode_table = U32(gd, 8);
    uint32_t off = block_off(inode_table) + index * fi.inode_size;
    uint8_t buf[256];
    if (fs_read_bytes(off, buf, 128)) return -1;
    memcpy(out, buf, 128);
    return 0;
}

static uint32_t inode_size_bytes(const ext4_inode_t *in)
{
    uint64_t size = (uint64_t)in->i_size_lo | ((uint64_t)in->i_size_high << 32);
    if (size > 0xFFFFFFFFull) size = 0xFFFFFFFFull;
    return (uint32_t)size;
}

/* ------------------------------------------------------- extent mapping */
static uint32_t extent_map(const ext4_inode_t *inode, uint32_t fblock)
{
    uint8_t local[4096];
    const uint8_t *node = (const uint8_t*)inode->i_block;
    const ext_hdr_t *h = (const ext_hdr_t*)node;

    if (h->eh_magic != EXT_MAGIC) return 0;

    /* r7: every on-disk count is attacker controlled.  The inline root can
       only hold (60-12)/12 = 4 entries and each block node (block_size-12)/12;
       an unclamped eh_entries read past the stack buffer.  Child block
       numbers are now checked against fi.blocks before block_off(). */
    uint32_t node_cap = 60;
    uint32_t depth = h->eh_depth;
    if (depth > 4) return 0;
    int guard = 0;
    while (depth > 0 && guard++ < 8) {
        const uint8_t *base = node + sizeof(ext_hdr_t);
        uint32_t maxe = (node_cap - (uint32_t)sizeof(ext_hdr_t)) / 12u;
        uint32_t nent = h->eh_entries;
        if (nent > maxe) { sec_event(SEC_EV_EXT4_BAD); nent = maxe; }
        int chosen = -1;
        for (uint32_t i = 0; i < nent; i++) {
            const ext_idx_t *ix = (const ext_idx_t*)(base + i * 12);
            if (ix->ei_block <= fblock) chosen = (int)i;
            else break;
        }
        if (chosen < 0) return 0;
        const ext_idx_t *ix = (const ext_idx_t*)(base + chosen * 12);
        uint32_t blk = ix->ei_leaf_lo | ((uint32_t)ix->ei_leaf_hi << 16);
        if (blk == 0 || blk >= fi.blocks) { sec_event(SEC_EV_EXT4_BAD); return 0; }
        if (fs_read_bytes(block_off(blk), local, fi.block_size)) return 0;
        node = local;
        node_cap = fi.block_size;
        h = (const ext_hdr_t*)local;
        if (h->eh_magic != EXT_MAGIC) return 0;
        depth = h->eh_depth;
        if (depth > 4) return 0;
    }

    const uint8_t *base = node + sizeof(ext_hdr_t);
    uint32_t maxe = (node_cap - (uint32_t)sizeof(ext_hdr_t)) / 12u;
    uint32_t nent = h->eh_entries;
    if (nent > maxe) { sec_event(SEC_EV_EXT4_BAD); nent = maxe; }
    for (uint32_t i = 0; i < nent; i++) {
        const ext_ent_t *e = (const ext_ent_t*)(base + i * 12);
        uint32_t len = e->ee_len;
        int uninit = 0;
        if (len > 32768) { len -= 32768; uninit = 1; }
        if (len == 0) continue;
        if (fblock >= e->ee_block && fblock < e->ee_block + len) {
            if (uninit) return 0;
            return (e->ee_start_lo | ((uint32_t)e->ee_start_hi << 16)) + (fblock - e->ee_block);
        }
    }
    return 0;
}

static int read_block(uint32_t blk, void *buf)
{
    return fs_read_bytes(block_off(blk), buf, fi.block_size);
}

/* --------------------------------------------------------- directories */
static int dir_lookup_in(uint32_t dir_ino, const char *name,
                         uint32_t *out_ino, uint8_t *out_type)
{
    ext4_inode_t in;
    if (read_inode(dir_ino, &in)) return -1;
    if ((in.i_mode & 0xF000) != 0x4000) return -1;

    uint8_t blk[4096];
    uint32_t size = inode_size_bytes(&in);
    uint32_t nblocks = (size + fi.block_size - 1) / fi.block_size;
    int filetype = (fi.features_incompat & INCOMPAT_FILETYPE) != 0;
    uint32_t nl = (uint32_t)strlen(name);

    for (uint32_t b = 0; b < nblocks; b++) {
        uint32_t fsb = extent_map(&in, b);
        if (!fsb) continue;
        if (read_block(fsb, blk)) return -1;

        uint32_t off = 0;
        while (off + 8 <= fi.block_size) {
            uint8_t *p = blk + off;
            uint32_t d_ino = U32(p, 0);
            uint16_t rec_len = U16(p, 4);
            if (rec_len < 8 || off + rec_len > fi.block_size) break;

            uint8_t name_len = filetype ? p[6] : (uint8_t)U16(p, 6);
            uint8_t ftype = filetype ? p[7] : 0;

            if (d_ino && name_len && nl == name_len && 8u + name_len <= rec_len) {
                if (strncmp((const char*)(p + 8), name, name_len) == 0) {
                    *out_ino = d_ino;
                    *out_type = ftype;
                    return 0;
                }
            }
            off += rec_len;
        }
    }
    return -1;
}

static int resolve_path(const char *path, uint32_t *out_ino)
{
    char buf[256];
    if (strlen(path) >= sizeof(buf)) return -1;
    strcpy(buf, path);

    uint32_t ino = 2;
    char *p = buf;
    while (*p == '/') p++;

    while (*p) {
        char comp[64];
        int n = 0;
        while (*p && *p != '/' && n < 63) comp[n++] = *p++;
        comp[n] = 0;
        while (*p == '/') p++;
        if (n == 0) continue;
        if (strcmp(comp, ".") == 0) continue;

        uint32_t next = 0;
        uint8_t type = 0;
        ext4_inode_t cur;
        if (read_inode(ino, &cur)) return -1;
        if ((cur.i_mode & 0xF000) != 0x4000) return -1;
        if (dir_lookup_in(ino, comp, &next, &type)) return -1;
        ino = next;
    }
    *out_ino = ino;
    return 0;
}

/* ---------------------------------------------------------- public API */
int fs_stat(const char *path, fs_node_t *node)
{
    uint32_t ino;
    int v = vfs_stat(path, node);
    if (v) return v > 0 ? 0 : -1;
    if (!fi.mounted) return -1;
    if (resolve_path(path, &ino)) return -1;

    ext4_inode_t in;
    if (read_inode(ino, &in)) return -1;

    memset(node, 0, sizeof(*node));
    node->inode = ino;
    node->size = inode_size_bytes(&in);
    node->links = in.i_links_count;
    node->mtime = in.i_mtime;
    node->mode = in.i_mode;
    node->uid = in.i_uid;
    node->gid = in.i_gid;
    uint16_t mode = in.i_mode & 0xF000;
    if (mode == 0x4000) node->type = FS_TYPE_DIR;
    else if (mode == 0x8000) node->type = FS_TYPE_FILE;
    else node->type = FS_TYPE_OTHER;
    return 0;
}

int fs_readfile(const char *path, void *buf, uint32_t max, uint32_t *out_size)
{
    uint32_t ino;
    uint32_t vn = 0;
    int v = vfs_read(path, buf, max, &vn);
    if (v) { if (out_size) *out_size = vn; return v > 0 ? 0 : -1; }
    if (!fi.mounted) return -1;
    if (resolve_path(path, &ino)) return -1;

    ext4_inode_t in;
    if (read_inode(ino, &in)) return -1;
    if ((in.i_mode & 0xF000) != 0x8000) return -2;

    uint32_t size = inode_size_bytes(&in);
    uint32_t done = 0;
    uint8_t blk[4096];

    while (done < size && done < max) {
        uint32_t fblock = done / fi.block_size;
        uint32_t fsb = extent_map(&in, fblock);
        if (!fsb) break;
        if (read_block(fsb, blk)) return -1;
        uint32_t chunk = fi.block_size;
        if (chunk > size - done) chunk = size - done;
        if (chunk > max - done) chunk = max - done;
        memcpy((uint8_t*)buf + done, blk, chunk);
        done += chunk;
    }
    if (out_size) *out_size = done;
    return 0;
}

int fs_listdir(const char *path, fs_dirent_t *ents, int max, int *count)
{
    uint32_t ino;
    int v = vfs_list(path, ents, max, count);
    if (v) return v > 0 ? 0 : -1;
    if (!fi.mounted) return -1;
    if (resolve_path(path, &ino)) return -1;

    ext4_inode_t in;
    if (read_inode(ino, &in)) return -1;
    if ((in.i_mode & 0xF000) != 0x4000) return -2;

    int n = 0;
    uint8_t blk[4096];
    int filetype = (fi.features_incompat & INCOMPAT_FILETYPE) != 0;
    uint32_t size = inode_size_bytes(&in);
    uint32_t nblocks = (size + fi.block_size - 1) / fi.block_size;

    for (uint32_t b = 0; b < nblocks; b++) {
        uint32_t fsb = extent_map(&in, b);
        if (!fsb) continue;
        if (read_block(fsb, blk)) return -1;

        uint32_t off = 0;
        while (off + 8 <= fi.block_size) {
            uint8_t *p = blk + off;
            uint32_t d_ino = U32(p, 0);
            uint16_t rec_len = U16(p, 4);
            if (rec_len < 8 || off + rec_len > fi.block_size) break;

            uint8_t name_len = filetype ? p[6] : (uint8_t)U16(p, 6);
            uint8_t ftype = filetype ? p[7] : 0;

            if (d_ino && name_len && 8u + name_len <= rec_len && n < max) {
                const char *nm = (const char*)(p + 8);
                int skip = (nm[0] == '.' && (name_len == 1 ||
                            (name_len == 2 && nm[1] == '.')));
                if (!skip) {
                    uint32_t copy = name_len < 31 ? name_len : 31;
                    memcpy(ents[n].name, nm, copy);
                    ents[n].name[copy] = 0;
                    ents[n].inode = d_ino;
                    ents[n].type = ftype ? (ftype == 2 ? FS_TYPE_DIR : FS_TYPE_FILE)
                                         : FS_TYPE_FILE;
                    ext4_inode_t child;
                    if (!read_inode(d_ino, &child))
                        ents[n].size = inode_size_bytes(&child);
                    else
                        ents[n].size = 0;
                    n++;
                }
            }
            off += rec_len;
        }
    }
    *count = n;
    return 0;
}

int fs_path_isdir(const char *path)
{
    fs_node_t n;
    if (fs_stat(path, &n)) return 0;
    return n.type == FS_TYPE_DIR;
}

/* ========================================================================
 *                            WRITE SUPPORT
 *  Allocation through the block/inode bitmaps, extent insertion inside the
 *  inode, directory entry insertion/removal, and superblock + group
 *  descriptor bookkeeping.  Enough to create, overwrite, mkdir and delete
 *  files on the mounted volume.
 * ===================================================================== */
static int fs_write_bytes(uint32_t off, const void *buf, uint32_t len)
{
    const uint8_t *src = (const uint8_t *)buf;
    uint32_t lba = fi.part_lba + (off >> 9);
    uint32_t skip = off & 511;

    while (len) {
        uint8_t tmp[512];
        uint32_t n = 512 - skip;
        if (n > len) n = len;
        if (skip || n < 512) {
            if (blk_read(lba, 1, tmp)) return -1;
        }
        memcpy(tmp + skip, src, n);
        if (blk_write(lba, 1, tmp)) return -1;
        src += n;
        len -= n;
        skip = 0;
        lba++;
    }
    return 0;
}

static int sb_load(void)
{
    return fs_read_bytes(1024, sb_img, 1024);
}

static int sb_load(void);

static int sb_store(void)
{
    U32(sb_img, 0x0C) = fi.free_blocks;
    U32(sb_img, 0x10) = fi.free_inodes;
    return fs_write_bytes(1024, sb_img, 1024);
}

static uint32_t gd_off(uint32_t group)
{
    return block_off(fi.first_data_block + 1) + group * fi.desc_size;
}

static int gd_read(uint32_t group, uint8_t *out)
{
    return fs_read_bytes(gd_off(group), out, fi.desc_size);
}

static int gd_write(uint32_t group, const uint8_t *in)
{
    return fs_write_bytes(gd_off(group), in, fi.desc_size);
}

static uint32_t inode_off(uint32_t ino)
{
    uint32_t group = (ino - 1) / fi.inodes_per_group;
    uint32_t index = (ino - 1) % fi.inodes_per_group;
    uint8_t gd[64];
    if (gd_read(group, gd)) return 0;
    uint32_t table = U32(gd, 8);
    return block_off(table) + index * fi.inode_size;
}

static int inode_read_full(uint32_t ino, uint8_t *raw)
{
    uint32_t off = inode_off(ino);
    if (!off) return -1;
    return fs_read_bytes(off, raw, fi.inode_size);
}

static int inode_store(uint32_t ino, const ext4_inode_t *in)
{
    uint32_t off = inode_off(ino);
    if (!off) return -1;
    uint8_t raw[256];
    if (fs_read_bytes(off, raw, fi.inode_size)) return -1;
    memcpy(raw, in, 128);
    return fs_write_bytes(off, raw, fi.inode_size);
}

/* ------------------------------------------------------------ bitmaps */
static uint32_t bitmap_block_of(uint32_t group, int inode_map)
{
    uint8_t gd[64];
    if (gd_read(group, gd)) return 0;
    return U32(gd, inode_map ? 4 : 0);
}

static uint32_t group_of_block(uint32_t blk)
{
    if (blk < fi.first_data_block) return 0;
    return (blk - fi.first_data_block) / fi.blocks_per_group;
}

static uint32_t bit_of_block(uint32_t blk, uint32_t group)
{
    return blk - fi.first_data_block - group * fi.blocks_per_group;
}

static uint32_t group_of_inode(uint32_t ino) { return (ino - 1) / fi.inodes_per_group; }
static uint32_t bit_of_inode(uint32_t ino) { return (ino - 1) % fi.inodes_per_group; }

static int bitmap_touch(uint32_t bitmap_blk, uint32_t bit, int set)
{
    uint8_t blk[4096];
    if (read_block(bitmap_blk, blk)) return -1;
    uint32_t byte = bit / 8, mask = 1u << (bit % 8);
    int was = (blk[byte] & mask) != 0;
    if (set) {
        if (was) return -1;
        blk[byte] |= (uint8_t)mask;
    } else {
        if (!was) return -1;
        blk[byte] &= (uint8_t)~mask;
    }
    return fs_write_bytes(block_off(bitmap_blk), blk, fi.block_size);
}

static int gd_counts_add(uint32_t group, int delta_blocks, int delta_inodes, int delta_dirs)
{
    uint8_t gd[64];
    if (gd_read(group, gd)) return -1;
    uint16_t fb = U16(gd, 0x0C), fi2 = U16(gd, 0x0E), ud = U16(gd, 0x10);
    fb = (uint16_t)(fb + delta_blocks);
    fi2 = (uint16_t)(fi2 + delta_inodes);
    ud = (uint16_t)(ud + delta_dirs);
    U16(gd, 0x0C) = fb;
    U16(gd, 0x0E) = fi2;
    U16(gd, 0x10) = ud;
    return gd_write(group, gd);
}

static uint32_t fs_alloc_block(void)
{
    uint8_t blk[4096];
    for (uint32_t g = 0; g < fi.groups; g++) {
        uint32_t bmp = bitmap_block_of(g, 0);
        if (!bmp) continue;
        if (read_block(bmp, blk)) continue;
        uint32_t first = fi.first_data_block + g * fi.blocks_per_group;
        for (uint32_t b = 0; b < fi.blocks_per_group; b++) {
            uint32_t abs = first + b;
            if (abs >= fi.blocks) break;
            uint32_t byte = b / 8, mask = 1u << (b % 8);
            if (blk[byte] & mask) continue;
            blk[byte] |= (uint8_t)mask;
            if (fs_write_bytes(block_off(bmp), blk, fi.block_size)) { klog("alloc_block: bitmap write failed at %u", abs); return 0; }
            gd_counts_add(g, -1, 0, 0);
            if (fi.free_blocks) fi.free_blocks--;
            sb_store();
            /* zero the fresh block so nothing leaks from the old image */
            uint8_t zero[4096];
            memset(zero, 0, sizeof(zero));
            fs_write_bytes(block_off(abs), zero, fi.block_size);
            return abs;
        }
    }
    return 0;
}

static int fs_free_block(uint32_t blk)
{
    uint32_t g = group_of_block(blk);
    uint32_t bmp = bitmap_block_of(g, 0);
    if (!bmp) return -1;
    if (bitmap_touch(bmp, bit_of_block(blk, g), 0)) return -1;
    gd_counts_add(g, +1, 0, 0);
    if (fi.free_blocks < fi.blocks) fi.free_blocks++;
    sb_store();
    return 0;
}

static uint32_t fs_alloc_inode(int is_dir)
{
    uint8_t blk[4096];
    for (uint32_t g = 0; g < fi.groups; g++) {
        uint32_t bmp = bitmap_block_of(g, 1);
        klog("alloc_inode: group=%u bmp=%u", g, bmp);
        if (!bmp) continue;
        if (read_block(bmp, blk)) { klog("alloc_inode: bitmap read failed"); continue; }
        for (uint32_t b = 0; b < fi.inodes_per_group; b++) {
            uint32_t ino = g * fi.inodes_per_group + b + 1;
            if (ino > fi.inodes) break;
            uint32_t byte = b / 8, mask = 1u << (b % 8);
            if (blk[byte] & mask) continue;
            blk[byte] |= (uint8_t)mask;
            if (fs_write_bytes(block_off(bmp), blk, fi.block_size)) { klog("alloc_inode: bitmap write failed ino=%u", ino); return 0; }
            gd_counts_add(g, 0, -1, is_dir ? +1 : 0);
            if (fi.free_inodes) fi.free_inodes--;
            sb_store();
            uint8_t zero[256];
            memset(zero, 0, sizeof(zero));
            fs_write_bytes(inode_off(ino), zero, fi.inode_size);
            return ino;
        }
    }
    return 0;
}

static int fs_free_inode(uint32_t ino, int was_dir)
{
    uint32_t g = group_of_inode(ino);
    uint32_t bmp = bitmap_block_of(g, 1);
    if (!bmp) return -1;
    if (bitmap_touch(bmp, bit_of_inode(ino), 0)) return -1;
    gd_counts_add(g, 0, +1, was_dir ? -1 : 0);
    if (fi.free_inodes < fi.inodes) fi.free_inodes++;
    sb_store();
    return 0;
}

/* ------------------------------------------------------------- extents */
static uint32_t ext_node_max(void)
{
    uint32_t n = (fi.block_size - sizeof(ext_hdr_t)) / sizeof(ext_ent_t);
    return n > 340 ? 340 : n;
}

/* Append one logical block to an inline extent node (the inode body or a
 * 4 KiB leaf).  Returns 0 on success, 1 when the node has no room, -1 on
 * malformed input.  Consecutive logical and physical blocks are merged. */
static int ext_node_add(uint8_t *node, uint32_t lblk, uint32_t pblk)
{
    ext_hdr_t *h = (ext_hdr_t *)node;
    if (h->eh_magic != EXT_MAGIC) {
        memset(node, 0, sizeof(ext_hdr_t));
        h->eh_magic = EXT_MAGIC;
        h->eh_max = 4;
        h->eh_depth = 0;
    }
    if (h->eh_depth != 0) return -1;

    uint16_t max = h->eh_max;
    uint32_t cap = ext_node_max();
    if (!max || max > cap) max = (uint16_t)cap;
    uint8_t *base = node + sizeof(ext_hdr_t);
    uint16_t n = h->eh_entries;
    if (n > max) return -1;

    if (n) {
        ext_ent_t *last = (ext_ent_t *)(base + (n - 1) * 12);
        uint32_t l = last->ee_len > 32768 ? last->ee_len - 32768 : last->ee_len;
        uint32_t s = last->ee_start_lo | ((uint32_t)last->ee_start_hi << 16);
        if (last->ee_block + l == lblk && s + l == pblk && l < 32767) {
            last->ee_len = (uint16_t)(l + 1);
            return 0;
        }
    }
    if (n >= max) return 1;
    ext_ent_t *e = (ext_ent_t *)(base + n * 12);
            e->ee_block = lblk;
    e->ee_len = 1;
    e->ee_start_hi = (uint16_t)(pblk >> 16);
    e->ee_start_lo = pblk & 0xFFFF;
    h->eh_entries = (uint16_t)(n + 1);
    return 0;
}

/* Count non-data extent-tree blocks (leaf/index) so i_blocks follows the
 * ext4 convention: data + metadata, all in 512-byte units. */
static uint32_t ext_tree_blocks_node(uint8_t *node)
{
    ext_hdr_t *h = (ext_hdr_t *)node;
    if (h->eh_magic != EXT_MAGIC || h->eh_depth == 0) return 0;
    uint32_t n = 0;
    uint8_t child[4096];
    uint8_t *base = node + sizeof(ext_hdr_t);
    for (uint32_t i = 0; i < h->eh_entries; i++) {
        ext_idx_t *ix = (ext_idx_t *)(base + i * 12);
        uint32_t blk = ix->ei_leaf_lo | ((uint32_t)ix->ei_leaf_hi << 16);
        if (!blk) continue;
        n++;
        if (read_block(blk, child)) continue;
        n += ext_tree_blocks_node(child);
    }
    return n;
}

static uint32_t ext_tree_blocks(const ext4_inode_t *in)
{
    uint8_t root[4096];
    memcpy(root, in->i_block, sizeof(in->i_block));
    return ext_tree_blocks_node(root);
}

/* Convert four inline extents into one leaf block and one index entry in
 * the inode.  This removes the old four-extent ceiling. */
static int ext_promote(ext4_inode_t *in)
{
    ext_hdr_t *h = (ext_hdr_t *)in->i_block;
    if (h->eh_magic != EXT_MAGIC || h->eh_depth != 0) return -1;
    uint16_t n = h->eh_entries;
    if (n > 4) return -1;

    uint32_t leaf = fs_alloc_block();
    if (!leaf) return -1;
    uint8_t lb[4096];
    memset(lb, 0, sizeof(lb));
    ext_hdr_t *lh = (ext_hdr_t *)lb;
    lh->eh_magic = EXT_MAGIC;
    lh->eh_max = (uint16_t)ext_node_max();
    lh->eh_entries = n;
    lh->eh_depth = 0;
    if (n) memcpy(lb + sizeof(ext_hdr_t), (uint8_t *)in->i_block + sizeof(ext_hdr_t), n * 12);
    if (fs_write_bytes(block_off(leaf), lb, fi.block_size)) { fs_free_block(leaf); return -1; }

    uint32_t first = 0;
    if (n) first = ((ext_ent_t *)(lb + sizeof(ext_hdr_t)))->ee_block;
    memset(in->i_block, 0, sizeof(in->i_block));
    h = (ext_hdr_t *)in->i_block;
    h->eh_magic = EXT_MAGIC;
    h->eh_max = 4;
    h->eh_entries = 1;
    h->eh_depth = 1;
    ext_idx_t *ix = (ext_idx_t *)((uint8_t *)in->i_block + sizeof(ext_hdr_t));
    ix->ei_block = first;
    ix->ei_leaf_lo = leaf & 0xFFFF;
    ix->ei_leaf_hi = (uint16_t)(leaf >> 16);
    return 0;
}

static int ext_append(ext4_inode_t *in, uint32_t lblk, uint32_t pblk)
{
    ext_hdr_t *h = (ext_hdr_t *)in->i_block;
    if (h->eh_magic != EXT_MAGIC) {
        memset(in->i_block, 0, sizeof(in->i_block));
        h = (ext_hdr_t *)in->i_block;
        h->eh_magic = EXT_MAGIC;
        h->eh_max = 4;
        h->eh_depth = 0;
    }

    if (h->eh_depth == 0) {
        int rc = ext_node_add(in->i_block, lblk, pblk);
        if (rc <= 0) return rc;
        if (ext_promote(in)) return -1;
    }

    h = (ext_hdr_t *)in->i_block;
    if (h->eh_depth != 1) return -1;
    uint16_t n = h->eh_entries;
    if (!n || n > 4) return -1;

    uint8_t lb[4096];
    uint8_t *base = (uint8_t *)in->i_block + sizeof(ext_hdr_t);
    ext_idx_t *last = (ext_idx_t *)(base + (n - 1) * 12);
    uint32_t leaf = last->ei_leaf_lo | ((uint32_t)last->ei_leaf_hi << 16);
    if (read_block(leaf, lb)) return -1;
    int rc = ext_node_add(lb, lblk, pblk);
    if (rc == 0) return fs_write_bytes(block_off(leaf), lb, fi.block_size);
    if (rc < 0) return -1;

    if (n >= 4) return -1;
    uint32_t nl = fs_alloc_block();
    if (!nl) return -1;
    memset(lb, 0, sizeof(lb));
    ext_hdr_t *lh = (ext_hdr_t *)lb;
    lh->eh_magic = EXT_MAGIC;
    lh->eh_max = (uint16_t)ext_node_max();
    lh->eh_depth = 0;
    if (ext_node_add(lb, lblk, pblk)) { fs_free_block(nl); return -1; }
    if (fs_write_bytes(block_off(nl), lb, fi.block_size)) { fs_free_block(nl); return -1; }

    ext_idx_t *ix = (ext_idx_t *)((uint8_t *)in->i_block + sizeof(ext_hdr_t) + n * 12);
    ix->ei_block = lblk;
    ix->ei_leaf_lo = nl & 0xFFFF;
    ix->ei_leaf_hi = (uint16_t)(nl >> 16);
    h->eh_entries = (uint16_t)(n + 1);
    return 0;
}

static void ext_free_tree(uint8_t *node)
{
    ext_hdr_t *h = (ext_hdr_t *)node;
    if (h->eh_magic != EXT_MAGIC) return;
    uint8_t *base = node + sizeof(ext_hdr_t);

    if (h->eh_depth > 0) {
        uint8_t child[4096];
        for (uint32_t i = 0; i < h->eh_entries; i++) {
            ext_idx_t *ix = (ext_idx_t *)(base + i * 12);
            uint32_t blk = ix->ei_leaf_lo | ((uint32_t)ix->ei_leaf_hi << 16);
            if (read_block(blk, child)) continue;
            ext_free_tree(child);
            fs_free_block(blk);
        }
        return;
    }
    for (uint32_t i = 0; i < h->eh_entries; i++) {
        ext_ent_t *e = (ext_ent_t *)(base + i * 12);
        uint32_t len = e->ee_len > 32768 ? e->ee_len - 32768 : e->ee_len;
        uint32_t start = e->ee_start_lo | ((uint32_t)e->ee_start_hi << 16);
        for (uint32_t k = 0; k < len; k++) fs_free_block(start + k);
    }
}

static int inode_truncate(ext4_inode_t *in)
{
    ext_free_tree((uint8_t *)in->i_block);
    memset(in->i_block, 0, sizeof(in->i_block));
    ext_hdr_t *h = (ext_hdr_t *)in->i_block;
    h->eh_magic = EXT_MAGIC;
    h->eh_max = 4;
    in->i_size_lo = 0;
    in->i_size_high = 0;
    in->i_blocks_lo = 0;
    return 0;
}

/* --------------------------------------------------------- directories */
static int dir_lookup_ex(uint32_t dir_ino, const char *name, uint32_t *out_ino,
                         uint8_t *out_type, uint32_t *out_blk, uint32_t *out_off)
{
    ext4_inode_t in;
    if (read_inode(dir_ino, &in)) return -1;
    if ((in.i_mode & 0xF000) != 0x4000) return -1;

    uint8_t blk[4096];
    uint32_t size = inode_size_bytes(&in);
    uint32_t nblocks = (size + fi.block_size - 1) / fi.block_size;
    int filetype = (fi.features_incompat & INCOMPAT_FILETYPE) != 0;
    uint32_t nl = (uint32_t)strlen(name);

    for (uint32_t b = 0; b < nblocks; b++) {
        uint32_t fsb = extent_map(&in, b);
        if (!fsb) continue;
        if (read_block(fsb, blk)) return -1;
        uint32_t off = 0;
        while (off + 8 <= fi.block_size) {
            uint8_t *p = blk + off;
            uint32_t d_ino = U32(p, 0);
            uint16_t rec_len = U16(p, 4);
            if (rec_len < 8 || off + rec_len > fi.block_size) break;
            uint8_t name_len = filetype ? p[6] : (uint8_t)U16(p, 6);
            uint8_t ftype = filetype ? p[7] : 0;
            if (d_ino && name_len && nl == name_len && 8u + name_len <= rec_len &&
                strncmp((const char *)(p + 8), name, name_len) == 0) {
                *out_ino = d_ino;
                if (out_type) *out_type = ftype;
                if (out_blk) *out_blk = fsb;
                if (out_off) *out_off = off;
                return 0;
            }
            off += rec_len;
        }
    }
    return -1;
}

static int dir_add(uint32_t dir_ino, const char *name, uint32_t child, uint8_t ftype)
{
    ext4_inode_t in;
    if (read_inode(dir_ino, &in)) return -1;
    if ((in.i_mode & 0xF000) != 0x4000) return -1;

    int filetype = (fi.features_incompat & INCOMPAT_FILETYPE) != 0;
    uint32_t nl = (uint32_t)strlen(name);
    uint32_t need = (8 + nl + 3) & ~3u;

    uint8_t blk[4096];
    uint32_t size = inode_size_bytes(&in);
    uint32_t nblocks = (size + fi.block_size - 1) / fi.block_size;

    for (uint32_t b = 0; b < nblocks; b++) {
        uint32_t fsb = extent_map(&in, b);
        if (!fsb) continue;
        if (read_block(fsb, blk)) continue;
        uint32_t off = 0;
        while (off + 8 <= fi.block_size) {
            uint8_t *p = blk + off;
            uint16_t rec_len = U16(p, 4);
            if (rec_len < 8 || off + rec_len > fi.block_size) break;
            uint8_t name_len = filetype ? p[6] : (uint8_t)U16(p, 6);
            uint32_t used = (8 + name_len + 3) & ~3u;
            if (used < 8) used = 8;
            if (!U32(p, 0)) used = 0;
            if (rec_len >= used + need) {
                if (U32(p, 0)) {
                    U16(p, 4) = (uint16_t)used;
                    off += used;
                }
                uint8_t *np = blk + off;
                memset(np, 0, need);
                U32(np, 0) = child;
                U16(np, 4) = (uint16_t)(rec_len - used);
                if (filetype) {
                    np[6] = (uint8_t)nl;
                    np[7] = ftype;
                } else {
                    U16(np, 6) = (uint16_t)nl;
                }
                memcpy(np + 8, name, nl);
                if (fs_write_bytes(block_off(fsb), blk, fi.block_size)) return -1;
                return 0;
            }
            off += rec_len;
        }
    }

    /* no space: append a fresh directory block */
    uint32_t nblk = fs_alloc_block();
    if (!nblk) return -1;
    uint8_t nb[4096];
    memset(nb, 0, sizeof(nb));
    U32(nb, 0) = child;
    U16(nb, 4) = (uint16_t)fi.block_size;
    if (filetype) { nb[6] = (uint8_t)nl; nb[7] = ftype; }
    else U16(nb, 6) = (uint16_t)nl;
    memcpy(nb + 8, name, nl);
    if (fs_write_bytes(block_off(nblk), nb, fi.block_size)) return -1;

    if (ext_append(&in, nblocks, nblk)) { fs_free_block(nblk); return -1; }
    in.i_size_lo = (nblocks + 1) * fi.block_size;
    in.i_blocks_lo = ((nblocks + 1) + ext_tree_blocks(&in)) * (fi.block_size / 512);
    return inode_store(dir_ino, &in);
}

static int dir_remove(uint32_t dir_ino, const char *name)
{
    uint8_t blk[4096];
    uint32_t dblk = 0, doff = 0;
    uint32_t child = 0;
    uint8_t ftype = 0;
    if (dir_lookup_ex(dir_ino, name, &child, &ftype, &dblk, &doff)) return -1;
    if (read_block(dblk, blk)) return -1;

    uint16_t rec = U16(blk + doff, 4);
    if (doff == 0) {
        /* first entry in a block: just clear the inode number, keep length */
        U32(blk + doff, 0) = 0;
    } else {
        /* merge this record into the previous one */
        uint32_t prev = 0, off = 0;
        while (off + 8 <= fi.block_size) {
            uint16_t rl = U16(blk + off, 4);
            if (rl < 8 || off + rl >= doff + rec) break;
            prev = off;
            off += rl;
            if (off == doff) break;
        }
        U16(blk + prev, 4) = (uint16_t)(U16(blk + prev, 4) + rec);
    }
    if (fs_write_bytes(block_off(dblk), blk, fi.block_size)) return -1;

    ext4_inode_t cin;
    if (read_inode(child, &cin)) return -1;
    int is_dir = (cin.i_mode & 0xF000) == 0x4000;
    if (cin.i_links_count) cin.i_links_count--;
    if (cin.i_links_count == 0) {
        inode_truncate(&cin);
        cin.i_links_count = 0;
        cin.i_mode = 0;
        cin.i_dtime = 0;
        inode_store(child, &cin);
        fs_free_inode(child, is_dir);
    } else {
        inode_store(child, &cin);
    }
    if (is_dir) {
        ext4_inode_t pin;
        if (!read_inode(dir_ino, &pin) && pin.i_links_count) {
            pin.i_links_count--;
            inode_store(dir_ino, &pin);
        }
    }
    return 0;
}

/* ------------------------------------------------------------ path util */
static int split_parent(const char *path, char *parent, char *name)
{
    char buf[256];
    if (strlen(path) >= sizeof(buf)) return -1;
    strcpy(buf, path);
    int n = (int)strlen(buf);
    while (n > 0 && buf[n - 1] == '/') buf[--n] = 0;
    int slash = -1;
    for (int i = 0; i < n; i++) if (buf[i] == '/') slash = i;
    if (slash < 0) {
        strcpy(parent, "/");
        strcpy(name, buf);
    } else {
        if (slash == 0) strcpy(parent, "/");
        else { buf[slash] = 0; strcpy(parent, buf); }
        /* r7: all callers pass name[64]; reject longer components here
           instead of overflowing their stack frames with strcpy. */
        if (strlen(buf + slash + 1) > 63) { sec_event(SEC_EV_EXT4_BAD); return -1; }
        strcpy(name, buf + slash + 1);
    }
    if (strlen(name) > 63) { sec_event(SEC_EV_EXT4_BAD); return -1; }
    return name[0] ? 0 : -1;
}

/* ---------------------------------------------------------- public write */
static int fs_root = 0;

void fs_set_root(int on) { fs_root = on; }

/* an existing file without the owner write bit refuses writes unless sudo
   has flipped the root flag; a missing target is always creatable */
static int write_perm_ok(const char *path)
{
    if (fs_root) return 1;
    uint32_t ino;
    if (resolve_path(path, &ino)) return 1;
    ext4_inode_t in;
    if (read_inode(ino, &in)) return 1;
    if ((in.i_mode & 0xF000) != 0x8000) return 1;
    return (in.i_mode & 0200) != 0;
}

int fs_writefile(const char *path, const void *data, uint32_t len)
{
    if (!fi.mounted) return -1;
    if (!write_perm_ok(path)) return -3;
    char parent[256], name[64];
    if (split_parent(path, parent, name)) return -1;
    if (strlen(name) > 63) return -1;

    uint32_t pino = 0, ino = 0, old_blk = 0, old_off = 0;
    (void)old_blk; (void)old_off;
    uint8_t ftype = 0;
    if (resolve_path(parent, &pino)) return -2;

    int created = 0;
    klog("fs_write: parent '%s' pino=%u name='%s'", parent, pino, name);
    if (dir_lookup_ex(pino, name, &ino, &ftype, &old_blk, &old_off) == 0) {
        ext4_inode_t in;
        if (read_inode(ino, &in)) return -1;
        if ((in.i_mode & 0xF000) != 0x8000) return -3;
        inode_truncate(&in);
        if (inode_store(ino, &in)) return -1;
    } else {
        ino = fs_alloc_inode(0);
        klog("fs_write: new inode=%u", ino);
        if (!ino) return -1;
        created = 1;
    }

    ext4_inode_t in;
    memset(&in, 0, sizeof(in));
    if (!created) {
        if (read_inode(ino, &in)) return -1;
    } else {
        in.i_mode = 0x81A4;             /* regular file, rw-rw-r-- */
        in.i_links_count = 1;
        in.i_flags = 0x80000;           /* EXT4_EXTENTS_FL */
        ext_hdr_t *h = (ext_hdr_t *)in.i_block;
        h->eh_magic = EXT_MAGIC;
        h->eh_max = 4;
    }

    uint8_t blk[4096];
    uint32_t nblocks = (len + fi.block_size - 1) / fi.block_size;
    for (uint32_t b = 0; b < nblocks; b++) {
        uint32_t pblk = fs_alloc_block();
        if (!pblk) { klog("fs_write: block alloc failed at %u", b); return -1; }
        uint32_t chunk = len - b * fi.block_size;
        if (chunk > fi.block_size) chunk = fi.block_size;
        memset(blk, 0, sizeof(blk));
        memcpy(blk, (const uint8_t *)data + b * fi.block_size, chunk);
        if (fs_write_bytes(block_off(pblk), blk, fi.block_size)) return -1;
        if (ext_append(&in, b, pblk)) return -1;
    }
    in.i_size_lo = len;
    in.i_size_high = 0;
    in.i_blocks_lo = (nblocks + ext_tree_blocks(&in)) * (fi.block_size / 512);
    if (inode_store(ino, &in)) return -1;

    if (created) {
        int drc = dir_add(pino, name, ino, 1);
        klog("fs_write: dir_add rc=%d size=%u", drc, in.i_size_lo);
        if (drc) return -1;
    }
    /* ext4 metadata and data are written eagerly; flush the controller cache
       so a power loss cannot leave a file whose directory entry is durable
       but whose data blocks are still in a write-back cache. */
    if (blk_flush() != 0) klog("fs_write: block cache flush failed");
    return 0;
}

int fs_mkdir(const char *path)
{
    if (!fi.mounted) return -1;
    char parent[256], name[64];
    if (split_parent(path, parent, name)) return -1;
    uint32_t pino = 0, ino = 0;
    if (resolve_path(parent, &pino)) return -2;
    if (dir_lookup_ex(pino, name, &ino, 0, 0, 0) == 0) return -3;

    ino = fs_alloc_inode(1);
    if (!ino) return -1;

    uint32_t dblk = fs_alloc_block();
    if (!dblk) { fs_free_inode(ino, 1); return -1; }

    uint8_t blk[4096];
    memset(blk, 0, sizeof(blk));
    int filetype = (fi.features_incompat & INCOMPAT_FILETYPE) != 0;
    /* "." */
    U32(blk, 0) = ino; U16(blk, 4) = 12;
    if (filetype) { blk[6] = 1; blk[7] = 2; } else U16(blk, 6) = 1;
    blk[8] = '.';
    /* ".." */
    U32(blk + 12, 0) = pino;
    U16(blk + 12, 4) = (uint16_t)(fi.block_size - 12);
    if (filetype) { blk[18] = 2; blk[19] = 2; } else U16(blk + 18, 6) = 2;
    blk[20] = '.'; blk[21] = '.';
    if (fs_write_bytes(block_off(dblk), blk, fi.block_size)) return -1;

    ext4_inode_t in;
    memset(&in, 0, sizeof(in));
    in.i_mode = 0x41ED;
    in.i_links_count = 2;
    in.i_flags = 0x80000;               /* EXT4_EXTENTS_FL */
    in.i_size_lo = fi.block_size;
    in.i_blocks_lo = fi.block_size / 512;
    ext_hdr_t *h = (ext_hdr_t *)in.i_block;
    h->eh_magic = EXT_MAGIC;
    h->eh_max = 4;
    if (ext_append(&in, 0, dblk)) return -1;
    if (inode_store(ino, &in)) return -1;

    if (dir_add(pino, name, ino, 2)) return -1;

    ext4_inode_t pin;
    if (!read_inode(pino, &pin)) {
        pin.i_links_count++;
        inode_store(pino, &pin);
    }
    return 0;
}

int fs_unlink(const char *path)
{
    if (!fi.mounted) return -1;
    char parent[256], name[64];
    if (split_parent(path, parent, name)) return -1;
    uint32_t pino = 0;
    if (resolve_path(parent, &pino)) return -2;
    return dir_remove(pino, name);
}

int fs_format_counts(void)
{
    if (!fi.mounted) return -1;
    if (sb_load()) return -1;
    fi.free_blocks = U32(sb_img, 0x0C);
    fi.free_inodes = U32(sb_img, 0x10);
    return 0;
}

/* write an inode back; used by chmod, which must not disturb the file body */
static int fs_write_inode(uint32_t ino, const ext4_inode_t *in)
{
    uint32_t group = (ino - 1) / fi.inodes_per_group;
    uint32_t index = (ino - 1) % fi.inodes_per_group;
    uint8_t gd[32];
    uint32_t gd_off = block_off(fi.first_data_block + 1) + group * fi.desc_size;
    if (fs_read_bytes(gd_off, gd, 32)) return -1;
    uint32_t inode_table = U32(gd, 8);
    uint32_t off = block_off(inode_table) + index * fi.inode_size;
    return fs_write_bytes(off, in, 128);
}

int fs_chmod(const char *path, uint16_t perm)
{
    if (!fi.mounted) return -1;
    uint32_t ino;
    if (resolve_path(path, &ino)) return -2;
    ext4_inode_t in;
    if (read_inode(ino, &in)) return -3;
    in.i_mode = (uint16_t)((in.i_mode & 0xF000) | (perm & 0x0FFF));
    if (fs_write_inode(ino, &in)) return -4;
    return 0;
}
