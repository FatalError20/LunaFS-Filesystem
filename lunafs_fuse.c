// LunaFS v2 - single-file educational FUSE3 filesystem
// Features: image-backed superblock/inodes/bitmap, directories, files, metadata,
// read/write/create/unlink/mkdir/rmdir/rename/truncate/chmod/chown/utimens,
// UNIX permission checks with --permignore to bypass.
// Build:  gcc -Wall -O2 lunafs_fuse.c -o lunafs_fuse `pkg-config fuse3 --cflags --libs`
// Usage:  ./lunafs_fuse --image=lunafs.img [--permignore] MOUNTPOINT -f -o allow_other
//
// Image layout (all BLOCK_SIZE aligned):
// [ superblock | inode table | free block bitmap | data blocks ]
//
// NOTE: This is for learning/testing; not crash-safe or journaling.

#define FUSE_USE_VERSION 35

#include <fuse3/fuse.h>
#include <fuse3/fuse_opt.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <grp.h>

// ---------- FS constants ----------
#define LUNAFS_MAGIC      0x4C554E41u /* 'LUNA' */
#define LUNAFS_VERSION    2
#define BLOCK_SIZE        4096
#define MAX_INODES        2048
#define DIRECT_PTRS       12
#define ROOT_INODE        0
#define NAME_MAX_LUNA     240  // leave room in dirent

// ---------- On-disk structures (kept simple) ----------
#pragma pack(push, 1)
struct lunafs_superblock {
    uint32_t magic;
    uint32_t version;
    uint32_t total_blocks;            // in BLOCK_SIZE units
    uint32_t inode_table_start;       // block index
    uint32_t inode_table_blocks;      // blocks
    uint32_t free_block_bitmap_start; // block index
    uint32_t free_block_bitmap_blocks;// blocks
    uint32_t data_block_start;        // first data block
    uint32_t total_inodes;            // MAX_INODES
};

struct lunafs_inode {
    uint16_t mode; // file type + perms
    uint16_t uid;
    uint16_t gid;
    uint32_t size;
    uint32_t atime, mtime, ctime;
    uint32_t blocks[DIRECT_PTRS]; // direct only
};

struct lunafs_dir_entry {
    uint32_t inode_num;               // 0 = free
    char     name[NAME_MAX_LUNA];     // null-terminated
};
#pragma pack(pop)

// ---------- Globals ----------
static int img_fd = -1;
static struct lunafs_superblock sb;
static struct lunafs_inode inodes[MAX_INODES];
static uint8_t *free_block_bitmap = NULL;
static bool g_permignore = false;

// CLI options
struct options {
    const char *image_path;
    int permignore;
};
#define OPTION(t, p) { t, offsetof(struct options, p), 1 }
static const struct fuse_opt opt_spec[] = {
    OPTION("--image=%s", image_path),
    OPTION("--permignore", permignore),
    FUSE_OPT_END
};

// ---------- Low-level I/O ----------
static int read_block(uint32_t blocknum, void *buf) {
    off_t off = (off_t)blocknum * BLOCK_SIZE;
    ssize_t r = pread(img_fd, buf, BLOCK_SIZE, off);
    if (r != BLOCK_SIZE) return -EIO;
    return 0;
}
static int write_block(uint32_t blocknum, const void *buf) {
    off_t off = (off_t)blocknum * BLOCK_SIZE;
    ssize_t w = pwrite(img_fd, buf, BLOCK_SIZE, off);
    if (w != BLOCK_SIZE) return -EIO;
    return 0;
}
static int read_bytes(off_t off, void *buf, size_t sz) {
    ssize_t r = pread(img_fd, buf, sz, off);
    return (r == (ssize_t)sz) ? 0 : -EIO;
}
static int write_bytes(off_t off, const void *buf, size_t sz) {
    ssize_t w = pwrite(img_fd, buf, sz, off);
    return (w == (ssize_t)sz) ? 0 : -EIO;
}

// ---------- Inode table ----------
static int flush_inode(uint32_t inum) {
    if (inum >= sb.total_inodes) return -EINVAL;
    off_t offset = (off_t)sb.inode_table_start * BLOCK_SIZE + inum * sizeof(struct lunafs_inode);
    return write_bytes(offset, &inodes[inum], sizeof(struct lunafs_inode));
}
static int flush_inode_table(void) {
    off_t offset = (off_t)sb.inode_table_start * BLOCK_SIZE;
    size_t sz = sb.total_inodes * sizeof(struct lunafs_inode);
    return write_bytes(offset, inodes, sz);
}

// ---------- Bitmap helpers ----------
static inline bool bmp_get(uint32_t b) {
    return (free_block_bitmap[b >> 3] >> (b & 7)) & 1;
}
static inline void bmp_set(uint32_t b, bool val) {
    if (val) free_block_bitmap[b >> 3] |=  (1u << (b & 7));
    else     free_block_bitmap[b >> 3] &= ~(1u << (b & 7));
}
static int flush_bitmap_block(uint32_t any_block_index) {
    // Compute which bitmap block contains this bit
    uint32_t bit_index = any_block_index;
    uint32_t byte_index = bit_index >> 3;
    uint32_t bmp_block_rel = byte_index / BLOCK_SIZE;
    uint32_t bmp_block_abs = sb.free_block_bitmap_start + bmp_block_rel;
    // pointer to start of that bitmap block in memory buffer
    const uint8_t *src = free_block_bitmap + bmp_block_rel * BLOCK_SIZE;
    return write_block(bmp_block_abs, src);
}
static int alloc_block(void) {
    for (uint32_t b = sb.data_block_start; b < sb.total_blocks; b++) {
        if (!bmp_get(b)) {
            bmp_set(b, true);
            int rc = flush_bitmap_block(b);
            if (rc) return rc;
            // zero the new block
            uint8_t zero[BLOCK_SIZE]; memset(zero, 0, sizeof(zero));
            if (write_block(b, zero)) return -EIO;
            return (int)b;
        }
    }
    return -ENOSPC;
}
static int free_block(uint32_t b) {
    if (b < sb.data_block_start || b >= sb.total_blocks) return -EINVAL;
    if (!bmp_get(b)) return 0;
    bmp_set(b, false);
    return flush_bitmap_block(b);
}

// ---------- Utils ----------
static void now_to_times(uint32_t *t) {
    *t = (uint32_t)time(NULL);
}
static void inode_touch_atime(struct lunafs_inode *ino) { now_to_times(&ino->atime); }
static void inode_touch_mtime(struct lunafs_inode *ino) { now_to_times(&ino->mtime); }
static void inode_touch_ctime(struct lunafs_inode *ino) { now_to_times(&ino->ctime); }

// ---------- Permission checks ----------
static int check_access(const struct lunafs_inode *ino, int acc_mask, uid_t uid, gid_t gid) {
    if (g_permignore) return 0; // bypass all checks

    mode_t m = ino->mode;
    mode_t need = 0;
    if (acc_mask & R_OK) need |= S_IROTH;
    if (acc_mask & W_OK) need |= S_IWOTH;
    if (acc_mask & X_OK) need |= S_IXOTH;

    mode_t have;
    if (uid == (uid_t)ino->uid) {
        have = (m & 0700) >> 6;
    } else if (gid == (gid_t)ino->gid) {
        have = (m & 0070) >> 3;
    } else {
        have = (m & 0007);
    }

    mode_t want = 0;
    if (acc_mask & R_OK) want |= 0x4;
    if (acc_mask & W_OK) want |= 0x2;
    if (acc_mask & X_OK) want |= 0x1;

    return ((have & want) == want) ? 0 : -EACCES;
}

// ---------- Directory helpers ----------
static int read_dir_block(uint32_t block, struct lunafs_dir_entry *ents, size_t ents_per_block) {
    return read_block(block, ents);
}
static int write_dir_block(uint32_t block, const struct lunafs_dir_entry *ents, size_t ents_per_block) {
    return write_block(block, ents);
}

static int dir_add_entry(uint32_t dir_inum, const char *name, uint32_t child) {
    if (strlen(name) >= NAME_MAX_LUNA) return -ENAMETOOLONG;
    struct lunafs_inode *d = &inodes[dir_inum];
    if (!(d->mode & S_IFDIR)) return -ENOTDIR;

    size_t ents_per_block = BLOCK_SIZE / sizeof(struct lunafs_dir_entry);
    struct lunafs_dir_entry *ents = malloc(BLOCK_SIZE);
    if (!ents) return -ENOMEM;

    for (int i = 0; i < DIRECT_PTRS; i++) {
        if (d->blocks[i] == 0) {
            // allocate a new block for dir
            int nb = alloc_block();
            if (nb < 0) { free(ents); return nb; }
            d->blocks[i] = (uint32_t)nb;
            memset(ents, 0, BLOCK_SIZE);
            // place at first free slot
            ents[0].inode_num = child;
            strncpy(ents[0].name, name, NAME_MAX_LUNA-1);
            if (write_dir_block(d->blocks[i], ents, ents_per_block)) { free(ents); return -EIO; }
            d->size += sizeof(struct lunafs_dir_entry);
            inode_touch_mtime(d); inode_touch_ctime(d);
            int rc = flush_inode(dir_inum);
            free(ents);
            return rc;
        } else {
            if (read_dir_block(d->blocks[i], ents, ents_per_block)) { free(ents); return -EIO; }
            for (size_t j = 0; j < ents_per_block; j++) {
                if (ents[j].inode_num != 0 && strncmp(ents[j].name, name, NAME_MAX_LUNA) == 0) {
                    free(ents);
                    return -EEXIST;
                }
            }
            for (size_t j = 0; j < ents_per_block; j++) {
                if (ents[j].inode_num == 0) {
                    ents[j].inode_num = child;
                    strncpy(ents[j].name, name, NAME_MAX_LUNA-1);
                    if (write_dir_block(d->blocks[i], ents, ents_per_block)) { free(ents); return -EIO; }
                    d->size += sizeof(struct lunafs_dir_entry);
                    inode_touch_mtime(d); inode_touch_ctime(d);
                    int rc = flush_inode(dir_inum);
                    free(ents);
                    return rc;
                }
            }
        }
    }
    free(ents);
    return -ENOSPC;
}

static int dir_remove_entry(uint32_t dir_inum, const char *name, uint32_t *removed_inum) {
    struct lunafs_inode *d = &inodes[dir_inum];
    if (!(d->mode & S_IFDIR)) return -ENOTDIR;
    size_t ents_per_block = BLOCK_SIZE / sizeof(struct lunafs_dir_entry);
    struct lunafs_dir_entry *ents = malloc(BLOCK_SIZE);
    if (!ents) return -ENOMEM;

    for (int i = 0; i < DIRECT_PTRS; i++) {
        if (d->blocks[i] == 0) break;
        if (read_dir_block(d->blocks[i], ents, ents_per_block)) { free(ents); return -EIO; }
        for (size_t j = 0; j < ents_per_block; j++) {
            if (ents[j].inode_num != 0 && strncmp(ents[j].name, name, NAME_MAX_LUNA) == 0) {
                if (removed_inum) *removed_inum = ents[j].inode_num;
                ents[j].inode_num = 0;
                ents[j].name[0] = '\0';
                if (write_dir_block(d->blocks[i], ents, ents_per_block)) { free(ents); return -EIO; }
                d->size -= sizeof(struct lunafs_dir_entry);
                inode_touch_mtime(d); inode_touch_ctime(d);
                int rc = flush_inode(dir_inum);
                free(ents);
                return rc;
            }
        }
    }
    free(ents);
    return -ENOENT;
}

static int dir_is_empty(uint32_t dir_inum) {
    struct lunafs_inode *d = &inodes[dir_inum];
    if (!(d->mode & S_IFDIR)) return -ENOTDIR;
    size_t ents_per_block = BLOCK_SIZE / sizeof(struct lunafs_dir_entry);
    struct lunafs_dir_entry *ents = malloc(BLOCK_SIZE);
    if (!ents) return -ENOMEM;

    for (int i = 0; i < DIRECT_PTRS; i++) {
        if (d->blocks[i] == 0) break;
        if (read_dir_block(d->blocks[i], ents, ents_per_block)) { free(ents); return -EIO; }
        for (size_t j = 0; j < ents_per_block; j++) {
            if (ents[j].inode_num != 0) {
                // we do not store "."/".." explicitly; any entry means not empty
                free(ents);
                return 0; // not empty
            }
        }
    }
    free(ents);
    return 1; // empty
}

// ---------- Path lookup ----------
static int lookup_child(uint32_t dir_inum, const char *name, uint32_t *out_inum) {
    struct lunafs_inode *d = &inodes[dir_inum];
    if (!(d->mode & S_IFDIR)) return -ENOTDIR;

    size_t ents_per_block = BLOCK_SIZE / sizeof(struct lunafs_dir_entry);
    struct lunafs_dir_entry *ents = malloc(BLOCK_SIZE);
    if (!ents) return -ENOMEM;

    for (int i = 0; i < DIRECT_PTRS; i++) {
        if (d->blocks[i] == 0) break;
        if (read_dir_block(d->blocks[i], ents, ents_per_block)) { free(ents); return -EIO; }
        for (size_t j = 0; j < ents_per_block; j++) {
            if (ents[j].inode_num != 0 && strncmp(ents[j].name, name, NAME_MAX_LUNA) == 0) {
                *out_inum = ents[j].inode_num;
                free(ents);
                return 0;
            }
        }
    }
    free(ents);
    return -ENOENT;
}

static int lookup_path(const char *path, uint32_t *out_inum) {
    if (!path || path[0] != '/') return -EINVAL;
    if (strcmp(path, "/") == 0) { *out_inum = ROOT_INODE; return 0; }

    char tmp[PATH_MAX];
    strncpy(tmp, path, sizeof(tmp)-1); tmp[sizeof(tmp)-1] = '\0';

    uint32_t cur = ROOT_INODE;
    char *save = NULL;
    char *tok = strtok_r(tmp, "/", &save);
    while (tok) {
        int rc = lookup_child(cur, tok, &cur);
        if (rc) return rc;
        tok = strtok_r(NULL, "/", &save);
    }
    *out_inum = cur;
    return 0;
}

// ---------- Block I/O for files ----------
static int read_from_inode(struct lunafs_inode *ino, char *buf, size_t size, off_t offset) {
    if (offset >= (off_t)ino->size) return 0;
    if (offset + size > ino->size) size = ino->size - offset;

    size_t bytes = 0;
    while (bytes < size) {
        size_t blk_index = (offset + bytes) / BLOCK_SIZE;
        size_t blk_off   = (offset + bytes) % BLOCK_SIZE;
        if (blk_index >= DIRECT_PTRS) break;
        uint32_t blk = ino->blocks[blk_index];
        if (blk == 0) break;

        uint8_t blockbuf[BLOCK_SIZE];
        if (read_block(blk, blockbuf)) return -EIO;

        size_t to_copy = BLOCK_SIZE - blk_off;
        if (to_copy > size - bytes) to_copy = size - bytes;
        memcpy(buf + bytes, blockbuf + blk_off, to_copy);
        bytes += to_copy;
    }
    inode_touch_atime(ino);
    return (int)bytes;
}

static int write_to_inode(uint32_t inum, struct lunafs_inode *ino, const char *buf, size_t size, off_t offset) {
    size_t bytes = 0;
    while (bytes < size) {
        size_t pos = offset + bytes;
        size_t blk_index = pos / BLOCK_SIZE;
        size_t blk_off   = pos % BLOCK_SIZE;
        if (blk_index >= DIRECT_PTRS) break;

        if (ino->blocks[blk_index] == 0) {
            int nb = alloc_block();
            if (nb < 0) return nb;
            ino->blocks[blk_index] = (uint32_t)nb;
        }

        uint8_t blockbuf[BLOCK_SIZE];
        if (read_block(ino->blocks[blk_index], blockbuf)) return -EIO;

        size_t to_copy = BLOCK_SIZE - blk_off;
        if (to_copy > size - bytes) to_copy = size - bytes;
        memcpy(blockbuf + blk_off, buf + bytes, to_copy);
        if (write_block(ino->blocks[blk_index], blockbuf)) return -EIO;

        bytes += to_copy;
    }

    if ((uint64_t)offset + bytes > ino->size) ino->size = (uint32_t)(offset + bytes);
    inode_touch_mtime(ino); inode_touch_ctime(ino);
    return flush_inode(inum) ?: (int)bytes;
}

static void free_inode_blocks(struct lunafs_inode *ino) {
    for (int i = 0; i < DIRECT_PTRS; i++) {
        if (ino->blocks[i]) { free_block(ino->blocks[i]); ino->blocks[i] = 0; }
    }
}

// ---------- FUSE ops ----------
static int fs_getattr(const char *path, struct stat *st, struct fuse_file_info *fi) {
    (void)fi;
    memset(st, 0, sizeof(*st));
    uint32_t inum;
    int rc = lookup_path(path, &inum);
    if (rc) return rc;

    struct lunafs_inode *ino = &inodes[inum];
    st->st_mode  = ino->mode;
    st->st_uid   = ino->uid;
    st->st_gid   = ino->gid;
    st->st_nlink = (ino->mode & S_IFDIR) ? 2 : 1;
    st->st_size  = ino->size;
    st->st_atime = ino->atime;
    st->st_mtime = ino->mtime;
    st->st_ctime = ino->ctime;
    st->st_blksize = BLOCK_SIZE;
    return 0;
}

static int fs_readdir(const char *path, void *buf, fuse_fill_dir_t filler,
                      off_t off, struct fuse_file_info *fi, enum fuse_readdir_flags flags) {
    (void)off; (void)fi; (void)flags;
    uint32_t inum;
    int rc = lookup_path(path, &inum);
    if (rc) return rc;

    struct lunafs_inode *ino = &inodes[inum];
    if (!(ino->mode & S_IFDIR)) return -ENOTDIR;

    filler(buf, ".",  NULL, 0, 0);
    filler(buf, "..", NULL, 0, 0);

    size_t ents_per_block = BLOCK_SIZE / sizeof(struct lunafs_dir_entry);
    struct lunafs_dir_entry *ents = malloc(BLOCK_SIZE);
    if (!ents) return -ENOMEM;

    for (int i = 0; i < DIRECT_PTRS; i++) {
        if (ino->blocks[i] == 0) break;
        if (read_dir_block(ino->blocks[i], ents, ents_per_block)) { free(ents); return -EIO; }
        for (size_t j = 0; j < ents_per_block; j++) {
            if (ents[j].inode_num == 0) continue;
            filler(buf, ents[j].name, NULL, 0, 0);
        }
    }
    free(ents);
    inode_touch_atime(ino);
    flush_inode(inum);
    return 0;
}

static int fs_open(const char *path, struct fuse_file_info *fi) {
    uint32_t inum;
    int rc = lookup_path(path, &inum);
    if (rc) return rc;

    struct lunafs_inode *ino = &inodes[inum];
    if (!(ino->mode & S_IFREG)) return -EISDIR;

    int need = 0;
    switch (fi->flags & O_ACCMODE) {
        case O_RDONLY: need = R_OK; break;
        case O_WRONLY: need = W_OK; break;
        case O_RDWR:   need = R_OK | W_OK; break;
    }
    rc = check_access(ino, need, fuse_get_context()->uid, fuse_get_context()->gid);
    return rc;
}

static int fs_read(const char *path, char *buf, size_t size, off_t offset, struct fuse_file_info *fi) {
    (void)fi;
    uint32_t inum;
    int rc = lookup_path(path, &inum);
    if (rc) return rc;

    struct lunafs_inode *ino = &inodes[inum];
    if (!(ino->mode & S_IFREG)) return -EISDIR;

    rc = check_access(ino, R_OK, fuse_get_context()->uid, fuse_get_context()->gid);
    if (rc) return rc;

    int n = read_from_inode(ino, buf, size, offset);
    if (n < 0) return n;
    flush_inode(inum);
    return n;
}

static int fs_write(const char *path, const char *buf, size_t size, off_t offset, struct fuse_file_info *fi) {
    (void)fi;
    uint32_t inum;
    int rc = lookup_path(path, &inum);
    if (rc) return rc;

    struct lunafs_inode *ino = &inodes[inum];
    if (!(ino->mode & S_IFREG)) return -EISDIR;

    rc = check_access(ino, W_OK, fuse_get_context()->uid, fuse_get_context()->gid);
    if (rc) return rc;

    return write_to_inode(inum, ino, buf, size, offset);
}

static int fs_create(const char *path, mode_t mode, struct fuse_file_info *fi) {
    (void)fi;
    // split parent/name
    char parent[PATH_MAX], base[NAME_MAX_LUNA];
    const char *slash = strrchr(path, '/');
    if (!slash) return -EINVAL;
    size_t dlen = slash - path;
    if (dlen == 0) dlen = 1;
    strncpy(parent, path, dlen); parent[dlen] = '\0';
    strncpy(base, slash + 1, sizeof(base)-1); base[sizeof(base)-1] = '\0';
    if (base[0] == '\0') return -EINVAL;

    uint32_t dir_inum;
    int rc = lookup_path(parent, &dir_inum);
    if (rc) return rc;

    struct lunafs_inode *dir = &inodes[dir_inum];
    if (!(dir->mode & S_IFDIR)) return -ENOTDIR;

    // perm: need write+exec on dir
    rc = check_access(dir, W_OK|X_OK, fuse_get_context()->uid, fuse_get_context()->gid);
    if (rc) return rc;

    // find free inode
    int new_inum = -1;
    for (uint32_t i = 1; i < sb.total_inodes; i++) {
        if (inodes[i].mode == 0) { new_inum = (int)i; break; }
    }
    if (new_inum < 0) return -ENOSPC;

    struct lunafs_inode *ni = &inodes[new_inum];
    memset(ni, 0, sizeof(*ni));
    ni->mode = S_IFREG | (mode & 0777);
    ni->uid  = g_permignore ? fuse_get_context()->uid : (uint16_t)fuse_get_context()->uid;
    ni->gid  = g_permignore ? fuse_get_context()->gid : (uint16_t)fuse_get_context()->gid;
    ni->size = 0;
    now_to_times(&ni->atime); ni->mtime = ni->ctime = ni->atime;

    rc = flush_inode(new_inum);
    if (rc) return rc;

    rc = dir_add_entry(dir_inum, base, (uint32_t)new_inum);
    return rc;
}

static int fs_unlink(const char *path) {
    // parent/name
    char parent[PATH_MAX], base[NAME_MAX_LUNA];
    const char *slash = strrchr(path, '/');
    if (!slash) return -EINVAL;
    size_t dlen = slash - path;
    if (dlen == 0) dlen = 1;
    strncpy(parent, path, dlen); parent[dlen] = '\0';
    strncpy(base, slash + 1, sizeof(base)-1); base[sizeof(base)-1] = '\0';

    uint32_t dir_inum;
    int rc = lookup_path(parent, &dir_inum);
    if (rc) return rc;

    struct lunafs_inode *dir = &inodes[dir_inum];
    if (!(dir->mode & S_IFDIR)) return -ENOTDIR;
    rc = check_access(dir, W_OK|X_OK, fuse_get_context()->uid, fuse_get_context()->gid);
    if (rc) return rc;

    uint32_t victim;
    rc = dir_remove_entry(dir_inum, base, &victim);
    if (rc) return rc;

    struct lunafs_inode *fi = &inodes[victim];
    if (!(fi->mode & S_IFREG)) return -EISDIR;

    free_inode_blocks(fi);
    memset(fi, 0, sizeof(*fi));
    return flush_inode(victim);
}

static int fs_mkdir(const char *path, mode_t mode) {
    // parent/name
    char parent[PATH_MAX], base[NAME_MAX_LUNA];
    const char *slash = strrchr(path, '/');
    if (!slash) return -EINVAL;
    size_t dlen = slash - path;
    if (dlen == 0) dlen = 1;
    strncpy(parent, path, dlen); parent[dlen] = '\0';
    strncpy(base, slash + 1, sizeof(base)-1); base[sizeof(base)-1] = '\0';

    uint32_t dir_inum;
    int rc = lookup_path(parent, &dir_inum);
    if (rc) return rc;

    struct lunafs_inode *dir = &inodes[dir_inum];
    if (!(dir->mode & S_IFDIR)) return -ENOTDIR;
    rc = check_access(dir, W_OK|X_OK, fuse_get_context()->uid, fuse_get_context()->gid);
    if (rc) return rc;

    int new_inum = -1;
    for (uint32_t i = 1; i < sb.total_inodes; i++) {
        if (inodes[i].mode == 0) { new_inum = (int)i; break; }
    }
    if (new_inum < 0) return -ENOSPC;

    struct lunafs_inode *ni = &inodes[new_inum];
    memset(ni, 0, sizeof(*ni));
    ni->mode = S_IFDIR | (mode & 0777);
    ni->uid  = (uint16_t)fuse_get_context()->uid;
    ni->gid  = (uint16_t)fuse_get_context()->gid;
    ni->size = 0;
    now_to_times(&ni->atime); ni->mtime = ni->ctime = ni->atime;

    rc = flush_inode(new_inum);
    if (rc) return rc;

    return dir_add_entry(dir_inum, base, (uint32_t)new_inum);
}

static int fs_rmdir(const char *path) {
    uint32_t inum;
    int rc = lookup_path(path, &inum);
    if (rc) return rc;

    struct lunafs_inode *di = &inodes[inum];
    if (!(di->mode & S_IFDIR)) return -ENOTDIR;

    // parent/name
    char parent[PATH_MAX], base[NAME_MAX_LUNA];
    const char *slash = strrchr(path, '/');
    if (!slash) return -EINVAL;
    size_t dlen = slash - path;
    if (dlen == 0) dlen = 1;
    strncpy(parent, path, dlen); parent[dlen] = '\0';
    strncpy(base, slash + 1, sizeof(base)-1); base[sizeof(base)-1] = '\0';

    uint32_t p_inum;
    rc = lookup_path(parent, &p_inum);
    if (rc) return rc;

    struct lunafs_inode *pd = &inodes[p_inum];
    rc = check_access(pd, W_OK|X_OK, fuse_get_context()->uid, fuse_get_context()->gid);
    if (rc) return rc;

    int empty = dir_is_empty(inum);
    if (empty < 0) return empty;
    if (!empty) return -ENOTEMPTY;

    // remove entry from parent
    uint32_t removed;
    rc = dir_remove_entry(p_inum, base, &removed);
    if (rc) return rc;

    // free dir blocks (if any) and clear inode
    free_inode_blocks(di);
    memset(di, 0, sizeof(*di));
    return flush_inode(inum);
}

static int fs_rename(const char *from, const char *to, unsigned int flags) {
    (void)flags;
    // from: locate parent and entry
    char fparent[PATH_MAX], fname[NAME_MAX_LUNA];
    const char *fs = strrchr(from, '/');
    if (!fs) return -EINVAL;
    size_t flen = fs - from; if (flen == 0) flen = 1;
    strncpy(fparent, from, flen); fparent[flen] = '\0';
    strncpy(fname, fs + 1, sizeof(fname)-1); fname[sizeof(fname)-1] = '\0';

    // to: parent/newname
    char tparent[PATH_MAX], tname[NAME_MAX_LUNA];
    const char *ts = strrchr(to, '/');
    if (!ts) return -EINVAL;
    size_t tlen = ts - to; if (tlen == 0) tlen = 1;
    strncpy(tparent, to, tlen); tparent[tlen] = '\0';
    strncpy(tname, ts + 1, sizeof(tname)-1); tname[sizeof(tname)-1] = '\0';

    uint32_t fdir_inum, tdir_inum;
    int rc = lookup_path(fparent, &fdir_inum); if (rc) return rc;
    rc = lookup_path(tparent, &tdir_inum); if (rc) return rc;

    struct lunafs_inode *fd = &inodes[fdir_inum];
    struct lunafs_inode *td = &inodes[tdir_inum];
    if (!(fd->mode & S_IFDIR) || !(td->mode & S_IFDIR)) return -ENOTDIR;

    rc = check_access(fd, W_OK|X_OK, fuse_get_context()->uid, fuse_get_context()->gid); if (rc) return rc;
    rc = check_access(td, W_OK|X_OK, fuse_get_context()->uid, fuse_get_context()->gid); if (rc) return rc;

    // find victim in source
    uint32_t victim_inum;
    rc = dir_remove_entry(fdir_inum, fname, &victim_inum);
    if (rc) return rc;

    // add to dest
    rc = dir_add_entry(tdir_inum, tname, victim_inum);
    if (rc) {
        // rollback best-effort: re-add to source
        dir_add_entry(fdir_inum, fname, victim_inum);
        return rc;
    }
    return 0;
}

static int fs_truncate(const char *path, off_t size, struct fuse_file_info *fi) {
    (void)fi;
    if (size < 0 || size > INT32_MAX) return -EINVAL;
    uint32_t inum;
    int rc = lookup_path(path, &inum);
    if (rc) return rc;

    struct lunafs_inode *ino = &inodes[inum];
    if (!(ino->mode & S_IFREG)) return -EISDIR;

    rc = check_access(ino, W_OK, fuse_get_context()->uid, fuse_get_context()->gid);
    if (rc) return rc;

    // shrink
    uint32_t need_blocks = (size + BLOCK_SIZE - 1) / BLOCK_SIZE;
    for (uint32_t i = need_blocks; i < DIRECT_PTRS; i++) {
        if (ino->blocks[i]) { free_block(ino->blocks[i]); ino->blocks[i] = 0; }
    }
    // grow: allocate blocks, zero tail as needed
    for (uint32_t i = 0; i < need_blocks; i++) {
        if (!ino->blocks[i]) {
            int nb = alloc_block();
            if (nb < 0) return nb;
            ino->blocks[i] = (uint32_t)nb;
        }
    }
    ino->size = (uint32_t)size;
    inode_touch_mtime(ino); inode_touch_ctime(ino);
    return flush_inode(inum);
}

static int fs_chmod(const char *path, mode_t mode, struct fuse_file_info *fi) {
    (void)fi;
    uint32_t inum;
    int rc = lookup_path(path, &inum);
    if (rc) return rc;
    struct lunafs_inode *ino = &inodes[inum];
    if (!g_permignore) {
        // Only owner can chmod (simple rule)
        if (fuse_get_context()->uid != ino->uid) return -EPERM;
    }
    ino->mode = (ino->mode & S_IFMT) | (mode & 0777);
    inode_touch_ctime(ino);
    return flush_inode(inum);
}

static int fs_chown(const char *path, uid_t uid, gid_t gid, struct fuse_file_info *fi) {
    (void)fi;
    uint32_t inum; int rc = lookup_path(path, &inum); if (rc) return rc;
    struct lunafs_inode *ino = &inodes[inum];
    if (!g_permignore) {
        // root (uid 0) or same owner
        if (fuse_get_context()->uid != 0 && fuse_get_context()->uid != ino->uid) return -EPERM;
    }
    if (uid != (uid_t)-1) ino->uid = (uint16_t)uid;
    if (gid != (gid_t)-1) ino->gid = (uint16_t)gid;
    inode_touch_ctime(ino);
    return flush_inode(inum);
}

static int fs_utimens(const char *path, const struct timespec tv[2], struct fuse_file_info *fi) {
    (void)fi;
    uint32_t inum; int rc = lookup_path(path, &inum); if (rc) return rc;
    struct lunafs_inode *ino = &inodes[inum];
    ino->atime = (uint32_t)tv[0].tv_sec;
    ino->mtime = (uint32_t)tv[1].tv_sec;
    inode_touch_ctime(ino);
    return flush_inode(inum);
}

// ---------- Operations table ----------
static struct fuse_operations ops = {
    .getattr  = fs_getattr,
    .readdir  = fs_readdir,
    .open     = fs_open,
    .read     = fs_read,
    .write    = fs_write,
    .create   = fs_create,
    .unlink   = fs_unlink,
    .mkdir    = fs_mkdir,
    .rmdir    = fs_rmdir,
    .rename   = fs_rename,
    .truncate = fs_truncate,
    .chmod    = fs_chmod,
    .chown    = fs_chown,
    .utimens  = fs_utimens,
};

// ---------- Init / main ----------
static int load_inode_table(void) {
    off_t off = (off_t)sb.inode_table_start * BLOCK_SIZE;
    size_t sz = sb.total_inodes * sizeof(struct lunafs_inode);
    return read_bytes(off, inodes, sz);
}
static int load_bitmap(void) {
    size_t bmp_bytes = sb.free_block_bitmap_blocks * BLOCK_SIZE;
    free_block_bitmap = malloc(bmp_bytes);
    if (!free_block_bitmap) return -ENOMEM;
    off_t off = (off_t)sb.free_block_bitmap_start * BLOCK_SIZE;
    return read_bytes(off, free_block_bitmap, bmp_bytes);
}
static int load_super(void) {
    if (read_bytes(0, &sb, sizeof(sb))) return -EIO;
    if (sb.magic != LUNAFS_MAGIC || sb.version != LUNAFS_VERSION) return -EINVAL;
    if (sb.total_inodes > MAX_INODES) return -EINVAL;
    return 0;
}

int main(int argc, char *argv[]) {
    struct options opts = {0};
    struct fuse_args args = FUSE_ARGS_INIT(argc, argv);
    fuse_opt_parse(&args, &opts, opt_spec, NULL);
    g_permignore = opts.permignore != 0;

    // Require image path (via --image)
    if (!opts.image_path) {
        fprintf(stderr, "Usage: %s --image=<lunafs.img> [--permignore] <mountpoint> [FUSE opts]\n", argv[0]);
        return 2;
    }

    img_fd = open(opts.image_path, O_RDWR);
    if (img_fd < 0) { perror("open(image)"); return 1; }

    if (load_super()) { fprintf(stderr, "Invalid or unreadable superblock\n"); return 1; }
    if (load_inode_table()) { fprintf(stderr, "Failed to read inode table\n"); return 1; }
    if (load_bitmap()) { fprintf(stderr, "Failed to read free block bitmap\n"); return 1; }

    // Some FUSE fs honor -o default_permissions; we implement our own checks.
    // You may still pass: -o allow_other,auto_unmount
    int ret = fuse_main(args.argc, args.argv, &ops, NULL);

    free(free_block_bitmap);
    close(img_fd);
    fuse_opt_free_args(&args);
    return ret;
}
