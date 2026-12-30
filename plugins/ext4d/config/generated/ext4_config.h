// lwext4's settings (its own defaults: include/ext4_config.h).
#define CONFIG_DEBUG_PRINTF 0
#define CONFIG_DEBUG_ASSERT 0
#define CONFIG_BLOCK_DEV_ENABLE_STATS 0
#define CONFIG_HAVE_OWN_ERRNO 1
#define CONFIG_UNALIGNED_ACCESS 1
#define CONFIG_XATTR_ENABLE 0
#define CONFIG_BLOCK_DEV_CACHE_SIZE 16      // blocks of up to 4 KB, for each drive
#define CONFIG_EXT4_BLOCKDEVS_COUNT 4       // drives at once
#define CONFIG_EXT4_MOUNTPOINTS_COUNT 4
#define CONFIG_EXT4_MAX_BLOCKDEV_NAME 7
#define CONFIG_EXT4_MAX_MP_NAME 7
#define CONFIG_MAX_TRUNCATE_SIZE (64u << 20)  // what one transaction frees of a file
