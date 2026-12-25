#include "bios.h"
#include "crypto.h"
#include "lzx.h"
#include <stdio.h>

#define BLDR_SIZE 0x6000
#define MCPX_SIZE 0x200
#define BOOT_SIGNATURE 0x7854794A
#define KEY_SIZE 16
#define BOOT_PARAMS_SIZE 36

#define ROM_DIGEST_SIZE 0x100
#define PRELDR_BLOCK_SIZE 0x2A00
#define PRELDR_PARAMS_SIZE 0x80
#define PRELDR_SIZE (PRELDR_BLOCK_SIZE - ROM_DIGEST_SIZE - PRELDR_PARAMS_SIZE)
#define PRELDR_NONCE_SIZE 0x10
#define PRELDR_OFFSET (BLDR_SIZE - PRELDR_BLOCK_SIZE)
#define ROM_DIGEST_OFFSET (BLDR_SIZE - ROM_DIGEST_SIZE - PRELDR_PARAMS_SIZE)
#define BLDR_BASE 0x00090000

typedef struct {
    const char *name;
    bool revision1;
    size_t key_offset;
    u8 sha1[20];
} McpxRom;

static const McpxRom known_roms[] = {
    { "MCPX 1.0",  false, 0x1A5, { 0x5d, 0x27, 0x06, 0x75, 0xb5, 0x4e, 0xb8, 0x07, 0x1b, 0x48, 0x0e, 0x42, 0xd2, 0x2a, 0x30, 0x15, 0xac, 0x21, 0x1c, 0xef } },
    { "MCPX 1.1",  true,  0x19C, { 0x6c, 0x87, 0x5f, 0x17, 0xf7, 0x73, 0xaa, 0xec, 0x51, 0xeb, 0x43, 0x40, 0x68, 0xbb, 0x6c, 0x65, 0x7c, 0x43, 0x43, 0xc0 } },
    { "MOUSE 1.0", false, 0x19C, { 0xb9, 0xe8, 0x8e, 0x37, 0x50, 0x40, 0xbf, 0xaf, 0x90, 0x28, 0x15, 0xbe, 0x99, 0x16, 0x8c, 0x8b, 0x05, 0x14, 0x71, 0x37 } },
    { "MOUSE 1.1", true,  0x19C, { 0x15, 0x13, 0xab, 0xcb, 0x6b, 0x97, 0x9f, 0x79, 0x53, 0x6f, 0xcf, 0x0e, 0xd9, 0x67, 0xf3, 0x77, 0x55, 0xe0, 0x7f, 0x9b } },
};

typedef struct {
    Bytes bios, mcpx;
    const McpxRom *rom;
    size_t bldr_offset;
    u8 bldr[BLDR_SIZE];
    bool has_preldr;
} Image;

static const u8 *secret_boot_key(const Image *image) { return image->mcpx.data + image->rom->key_offset; }

static void print_hex(const char *label, const u8 *data, size_t size)
{
    printf("%s", label);
    for (size_t i = 0; i < size; i++) printf("%02x", data[i]);
    printf("\n");
}

static void preldr_rc4(u8 *bldr, const u8 *key, size_t key_size)
{
    static u8 skipped[PRELDR_BLOCK_SIZE - PRELDR_PARAMS_SIZE];
    Rc4 rc4;
    rc4_init(&rc4, key, key_size);
    rc4_apply(&rc4, bldr, PRELDR_OFFSET);
    rc4_apply(&rc4, skipped, sizeof skipped);
    rc4_apply(&rc4, bldr + BLDR_SIZE - PRELDR_PARAMS_SIZE, PRELDR_PARAMS_SIZE);
}

static void decrypt_bldr(Image *image)
{
    u8 *bldr = image->bldr;
    const u8 *sbkey = secret_boot_key(image);
    memcpy(bldr, image->bios.data + image->bldr_offset, BLDR_SIZE);

    image->has_preldr = bldr[PRELDR_OFFSET] == 0xE9;
    if (!image->has_preldr) {
        Rc4 rc4;
        rc4_init(&rc4, sbkey, KEY_SIZE);
        rc4_apply(&rc4, bldr, BLDR_SIZE);
        return;
    }
    if (!image->rom->revision1) {
        preldr_rc4(bldr, sbkey, KEY_SIZE);
        return;
    }

    u8 message[48], key[20];
    memcpy(message, sbkey, KEY_SIZE);
    memcpy(message + 16, bldr + BLDR_SIZE - PRELDR_NONCE_SIZE, PRELDR_NONCE_SIZE);
    for (int i = 0; i < KEY_SIZE; i++) message[32 + i] = sbkey[i] ^ 0x5C;
    sha1(message, sizeof message, key);
    preldr_rc4(bldr, key, sizeof key);

    u32 entry_offset = read32(bldr + PRELDR_OFFSET - 8);
    if (entry_offset > BLDR_SIZE) return;

    memset(bldr, 0, 16);
    write32(bldr, BLDR_BASE + entry_offset);
    size_t params = BLDR_SIZE - BOOT_PARAMS_SIZE;
    memmove(bldr + params, bldr + params - PRELDR_NONCE_SIZE, BOOT_PARAMS_SIZE);
    memset(bldr + params - PRELDR_NONCE_SIZE, 0, PRELDR_NONCE_SIZE);
}

static bool kernel_key(const u8 *bldr, u8 key[KEY_SIZE])
{
    size_t entry_offset = read32(bldr) & 0xFFFF;
    if (entry_offset < 8) return false;
    size_t keys_offset = read32(bldr + entry_offset - 8) & 0xFFFF;
    if (keys_offset + KEY_SIZE > BLDR_SIZE) return false;
    memcpy(key, bldr + keys_offset + 32, KEY_SIZE);
    return true;
}

static bool load(Image *image, const char *bios_path, const char *mcpx_path)
{
    if (!file_read(bios_path, &image->bios)) return fail("read %s", bios_path);
    if (!file_read(mcpx_path, &image->mcpx)) return fail("read %s", mcpx_path);
    if (image->mcpx.size < MCPX_SIZE) return fail("MCPX dump too small");

    u8 digest[20];
    sha1(image->mcpx.data, MCPX_SIZE, digest);
    for (size_t i = 0; i < sizeof known_roms / sizeof *known_roms; i++)
        if (!memcmp(digest, known_roms[i].sha1, 20)) image->rom = &known_roms[i];
    if (!image->rom) {
        print_hex("unknown MCPX rom, sha1 ", digest, 20);
        return false;
    }

    size_t size = image->bios.size;
    if (size != 0x40000 && size != 0x80000 && size != 0x100000)
        return fail("invalid BIOS size %#zx (expected 256K/512K/1M)", size);
    image->bldr_offset = size - BLDR_SIZE - MCPX_SIZE;
    decrypt_bldr(image);
    return true;
}

static void release(Image *image)
{
    bytes_free(&image->bios);
    bytes_free(&image->mcpx);
}

static bool all_bytes(const u8 *data, size_t size, u8 value)
{
    for (size_t i = 0; i < size; i++)
        if (data[i] != value) return false;
    return true;
}

bool bios_unpack(const char *bios_path, const char *mcpx_path, const char *out_dir)
{
    static Image image;
    if (!load(&image, bios_path, mcpx_path)) return false;
    printf("MCPX: %s, sbkey at %#zx\n", image.rom->name, image.rom->key_offset);
    printf("BIOS: %#zx bytes, 2BL at %#zx\n", image.bios.size, image.bldr_offset);

    u8 *bldr = image.bldr;
    const u8 *params = bldr + BLDR_SIZE - BOOT_PARAMS_SIZE;
    u32 data_size = read32(params), init_size = read32(params + 4), signature = read32(params + 8), packed_size = read32(params + 12);
    if (signature != BOOT_SIGNATURE)
        return fail("bad boot signature %#x (expected %#x): wrong sbkey or not encrypted?", signature, BOOT_SIGNATURE);
    printf("boot signature OK\n");
    printf("compressed_kernel=%u uncompressed_data=%u init_tbl=%u\n", packed_size, data_size, init_size);

    if (data_size + packed_size > image.bldr_offset) return fail("kernel sizes exceed BIOS");
    size_t data_offset = image.bldr_offset - data_size;
    size_t kernel_offset = data_offset - packed_size;
    printf("kernel data at %#zx, compressed kernel at %#zx\n", data_offset, kernel_offset);

    u8 key[KEY_SIZE];
    bool has_key = kernel_key(bldr, key);
    Bytes packed = bytes_copy(image.bios.data + kernel_offset, packed_size);
    if (!has_key) {
        printf("no BLDR_KEYS found, skipping kernel decryption\n");
    } else if (all_bytes(key, KEY_SIZE, 0) || all_bytes(key, KEY_SIZE, 0xFF)) {
        printf("kernel key is all-%s, skipping kernel decryption\n", key[0] ? "FF" : "00");
    } else {
        print_hex("kernel key: ", key, KEY_SIZE);
        Rc4 rc4;
        rc4_init(&rc4, key, KEY_SIZE);
        rc4_apply(&rc4, packed.data, packed.size);
    }

    Bytes kernel;
    if (!lzx_decompress(packed.data, packed.size, &kernel)) return false;
    printf("decompressed kernel: %zu bytes\n", kernel.size);

    bool ok = make_dir(out_dir)
           && file_write(path_join(out_dir, "krnl.bin"), packed.data, packed.size)
           && file_write(path_join(out_dir, "krnl.img"), kernel.data, kernel.size);

    memset(bldr + ROM_DIGEST_OFFSET, 0, ROM_DIGEST_SIZE);
    if (image.has_preldr) {
        ok = ok && file_write(path_join(out_dir, "preldr.bin"), bldr + PRELDR_OFFSET, PRELDR_SIZE);
        memset(bldr + PRELDR_OFFSET, 0, PRELDR_SIZE);
        memset(bldr + PRELDR_OFFSET + PRELDR_SIZE + ROM_DIGEST_SIZE, 0, PRELDR_PARAMS_SIZE - BOOT_PARAMS_SIZE);
    }
    ok = ok && file_write(path_join(out_dir, "bldr.bin"), bldr, BLDR_SIZE);

    if (init_size && init_size <= image.bldr_offset)
        ok = ok && file_write(path_join(out_dir, "inittbl.bin"), image.bios.data, init_size);
    if (data_size)
        ok = ok && file_write(path_join(out_dir, "krnl_data.bin"), image.bios.data + data_offset, data_size);
    if (has_key)
        ok = ok && file_write(path_join(out_dir, "krnl_key.bin"), key, KEY_SIZE);
    ok = ok && file_write(path_join(out_dir, "sb_key.bin"), secret_boot_key(&image), KEY_SIZE);

    if (kernel.size >= 2) {
        if (kernel.data[0] == 'M' && kernel.data[1] == 'Z') printf("kernel image starts with MZ\n");
        else printf("kernel image magic: %02x %02x (not MZ, check the decoder)\n", kernel.data[0], kernel.data[1]);
    }
    if (ok) printf("wrote outputs to %s\n", out_dir);

    bytes_free(&packed);
    bytes_free(&kernel);
    release(&image);
    return ok;
}

bool bios_keys(const char *bios_path, const char *mcpx_path)
{
    static Image image;
    if (!load(&image, bios_path, mcpx_path)) return false;

    print_hex("sbkey:   ", secret_boot_key(&image), KEY_SIZE);
    u8 key[KEY_SIZE];
    if (kernel_key(image.bldr, key)) print_hex("krnlkey: ", key, KEY_SIZE);
    else printf("krnlkey: <not found>\n");

    release(&image);
    return true;
}

bool lzx_extract(const char *path, size_t offset, size_t size, const char *out_path)
{
    Bytes file, image;
    if (!file_read(path, &file)) return fail("read %s", path);
    if (offset + size > file.size) return fail("region out of bounds");
    if (!lzx_decompress(file.data + offset, size, &image)) return false;
    bool ok = file_write(out_path, image.data, image.size);
    if (ok) printf("decompressed %zu -> %zu bytes into %s\n", size, image.size, out_path);
    bytes_free(&file);
    bytes_free(&image);
    return ok;
}
