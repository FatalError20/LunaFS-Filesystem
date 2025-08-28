python3 - <<'PY'
import struct, os, time

BLOCK=4096
TOTAL_BLOCKS=2048           # 8MB image
MAX_INODES=2048
DIRECT_PTRS=12
LUNAFS_MAGIC=0x4C554E41
LUNAFS_VERSION=2

# layout
inode_table_bytes = MAX_INODES * (2+2+2+4+4+4+4 + 4*DIRECT_PTRS)  # our struct size packed
# Actually compute using struct to be safe:
INODE_STRUCT=struct.Struct("<HHHIIII" + "I"*DIRECT_PTRS)
inode_table_bytes = MAX_INODES * INODE_STRUCT.size
inode_table_blocks = (inode_table_bytes + BLOCK-1)//BLOCK

# bitmap bytes for TOTAL_BLOCKS bits
bmp_bytes = (TOTAL_BLOCKS + 7)//8
bmp_blocks = (bmp_bytes + BLOCK-1)//BLOCK

inode_table_start = 1
free_bitmap_start = inode_table_start + inode_table_blocks
data_start = free_bitmap_start + bmp_blocks

sb_struct = struct.Struct("<IIIIIIIII")
sb = sb_struct.pack(LUNAFS_MAGIC, LUNAFS_VERSION, TOTAL_BLOCKS,
                    inode_table_start, inode_table_blocks,
                    free_bitmap_start, bmp_blocks,
                    data_start, MAX_INODES)

img = bytearray(TOTAL_BLOCKS*BLOCK)
img[:len(sb)] = sb

# inode table (zeroed)
# set root inode #0
def put_inode(n, data):
    off = (inode_table_start*BLOCK) + n*INODE_STRUCT.size
    img[off:off+INODE_STRUCT.size] = data

now = int(time.time())
root_mode = 0o040755  # dir
root = INODE_STRUCT.pack(root_mode, 0, 0, 0, now, now, now, *([0]*DIRECT_PTRS))
put_inode(0, root)

# bitmap (zero means free)
# reserve blocks before data_start as "used" (super+inode+bitmap)
for b in range(data_start):
    byte, bit = divmod(b,8)
    if byte < bmp_blocks*BLOCK:
        img[(free_bitmap_start*BLOCK)+byte] |= (1<<bit)

with open("lunafs.img","wb") as f:
    f.write(img)
print("Created lunafs.img (8MB), data starts at block", data_start)
PY
