#include "lzx.h"
#include <stdio.h>
#include <stdlib.h>

#define WINDOW_SIZE (128 * 1024)
#define WINDOW_MASK (WINDOW_SIZE - 1)
#define FRAME_SIZE (32 * 1024)
#define MAX_GROWTH 6144
#define PRIMARY_LENGTHS 7
#define MIN_MATCH 2
#define SECONDARY_LENGTHS 249
#define ALIGNED_BITS 7
#define ALIGNED_SYMBOLS 8
#define MAIN_TABLE_BITS 10
#define SECONDARY_TABLE_BITS 8
#define PRETREE_SYMBOLS 20
#define PRETREE_TABLE_BITS 8
#define E8_FRAME_LIMIT 32768

enum { BLOCK_INVALID, BLOCK_VERBATIM, BLOCK_ALIGNED, BLOCK_UNCOMPRESSED };

const u8 lzx_extra_bits[51] = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13,
    13, 14, 14, 15, 15, 16, 16, 17, 17, 17, 17, 17, 17, 17, 17, 17, 17, 17, 17, 17, 17, 17,
};

const u32 lzx_position_base[51] = {
    0, 1, 2, 3, 4, 6, 8, 12, 16, 24, 32, 48, 64, 96, 128, 192, 256, 384, 512, 768, 1024, 1536,
    2048, 3072, 4096, 6144, 8192, 12288, 16384, 24576, 32768, 49152, 65536, 98304, 131072, 196608,
    262144, 393216, 524288, 655360, 786432, 917504, 1048576, 1179648, 1310720, 1441792, 1572864,
    1703936, 1835008, 1966080, 2097152,
};

int lzx_position_slots(void)
{
    int slots = 4;
    size_t start = 4;
    do start += (size_t)1 << lzx_extra_bits[slots++];
    while (start < WINDOW_SIZE);
    return slots;
}

typedef struct {
    u8 buffer[FRAME_SIZE + MAX_GROWTH + 8];
    size_t pos, end, size;
    u32 bits;
    int count;
    bool error;
} Reader;

static u32 shift_left(u32 v, u32 n) { return n >= 32 ? 0 : v << n; }
static u32 reader_word(const Reader *r) { return read16(r->buffer + r->pos); }

static void reader_start(Reader *r)
{
    if (r->pos + 4 > r->end) return;
    r->bits = read16(r->buffer + r->pos + 2) | reader_word(r) << 16;
    r->count = 16;
    r->pos += 4;
}

static void reader_skip(Reader *r, u32 n, size_t limit)
{
    r->bits = shift_left(r->bits, n);
    r->count -= (int)n;
    for (int i = 0; i < 2 && r->count <= 0; i++) {
        if (r->pos >= limit) {
            r->error = true;
            return;
        }
        r->bits |= reader_word(r) << -r->count;
        r->pos += 2;
        r->count += 16;
    }
}

static void consume(Reader *r, u32 n) { reader_skip(r, n, r->end); }
static void consume_unchecked(Reader *r, u32 n) { reader_skip(r, n, r->size - 1); }
static u32 peek(const Reader *r, u32 n) { return n ? r->bits >> (32 - n) : 0; }

static u32 take(Reader *r, u32 n)
{
    u32 v = peek(r, n);
    consume(r, n);
    return v;
}

static u32 take_unchecked(Reader *r, u32 n)
{
    u32 v = peek(r, n);
    consume_unchecked(r, n);
    return v;
}

typedef struct {
    u32 bits;
    i16 *table, *tree;
    size_t tree_size;
} Huffman;

static Huffman huffman_new(u32 bits, size_t tree_size)
{
    return (Huffman){ bits, calloc((size_t)1 << bits, 2), calloc(tree_size, 2), tree_size };
}

static void huffman_free(Huffman *h)
{
    free(h->table);
    free(h->tree);
}

static bool huffman_build(Huffman *h, const u8 *lengths, size_t symbols)
{
    u32 bits = h->bits, jut = 16 - bits;
    u32 count[17] = { 0 }, weight[17] = { 0 }, start[18] = { 0 };

    for (size_t i = 0; i < symbols; i++) count[lengths[i]]++;
    for (int i = 1; i <= 16; i++) start[i + 1] = start[i] + (count[i] << (16 - i));
    if (start[17] != 65536) {
        if (start[17]) return false;
        memset(h->table, 0, ((size_t)1 << bits) * 2);
        return true;
    }

    for (u32 i = 1; i <= bits; i++) {
        start[i] >>= jut;
        weight[i] = 1u << (bits - i);
    }
    for (u32 i = bits + 1; i <= 16; i++) weight[i] = 1u << (16 - i);

    size_t first_free = start[bits + 1] >> jut;
    size_t table_size = (size_t)1 << bits;
    for (size_t i = first_free; i < table_size; i++) h->table[i] = 0;

    size_t next_node = symbols;
    for (size_t symbol = 0; symbol < symbols; symbol++) {
        u32 length = lengths[symbol];
        if (!length) continue;
        u32 next_code = start[length] + weight[length];

        if (length <= bits) {
            if (next_code > table_size) return false;
            for (u32 i = start[length]; i < next_code; i++) h->table[i] = (i16)symbol;
            start[length] = next_code;
            continue;
        }

        u32 code = start[length];
        start[length] = next_code;
        i16 *slot = &h->table[code >> jut];
        code <<= bits;
        for (u32 i = 0; i < length - bits; i++) {
            if (*slot == 0) {
                if (next_node * 2 + 1 >= h->tree_size) return false;
                h->tree[next_node * 2] = h->tree[next_node * 2 + 1] = 0;
                *slot = (i16)-(i16)next_node++;
            }
            slot = &h->tree[(size_t)-*slot * 2 + (code >> 15 & 1)];
            code <<= 1;
        }
        *slot = (i16)symbol;
    }
    return true;
}

static size_t huffman_lookup(const Huffman *h, const Reader *r)
{
    i16 j = h->table[r->bits >> (32 - h->bits)];
    for (u32 mask = 1u << (31 - h->bits); j < 0 && mask; mask >>= 1)
        j = h->tree[(size_t)-j * 2 + !!(r->bits & mask)];
    return j < 0 ? 0 : (size_t)j;
}

typedef struct {
    u8 window[WINDOW_SIZE];
    size_t pos;
    int position_slots;
    u32 repeats[3];

    Huffman main_tree, secondary_tree;
    u8 main_lengths[256 + 50 * 8], main_previous[256 + 50 * 8];
    u8 secondary_lengths[SECONDARY_LENGTHS], secondary_previous[SECONDARY_LENGTHS];
    u8 aligned_table[1 << ALIGNED_BITS], aligned_lengths[ALIGNED_SYMBOLS];

    bool new_block, first_block;
    int block_type;
    size_t block_remaining, block_size;

    u32 file_size, instruction_pos, frames;
} Decoder;

static Decoder *decoder_new(void)
{
    Decoder *d = calloc(1, sizeof *d);
    d->position_slots = lzx_position_slots();
    d->repeats[0] = d->repeats[1] = d->repeats[2] = 1;
    d->main_tree = huffman_new(MAIN_TABLE_BITS, 700 * 4);
    d->secondary_tree = huffman_new(SECONDARY_TABLE_BITS, SECONDARY_LENGTHS * 4);
    d->new_block = d->first_block = true;
    return d;
}

static void decoder_free(Decoder *d)
{
    huffman_free(&d->main_tree);
    huffman_free(&d->secondary_tree);
    free(d);
}

static u8 delta(u8 previous, size_t symbol) { return (u8)(((int)previous - (int)symbol + 17) % 17); }

static size_t pre_symbol(const Huffman *pre, const u8 *lengths, Reader *r)
{
    size_t symbol = huffman_lookup(pre, r);
    consume(r, lengths[symbol]);
    return symbol;
}

static bool read_delta_tree(Reader *r, const u8 *previous, u8 *lengths, size_t count)
{
    u8 pre_lengths[PRETREE_SYMBOLS];
    for (int i = 0; i < PRETREE_SYMBOLS; i++) pre_lengths[i] = (u8)take(r, 4);
    if (r->error) return fail("lzx: end of data in pre-tree");

    Huffman pre = huffman_new(PRETREE_TABLE_BITS, 2 * (2 * 24 + 241));
    bool ok = huffman_build(&pre, pre_lengths, PRETREE_SYMBOLS);
    if (!ok) {
        huffman_free(&pre);
        return fail("lzx: invalid pre-tree");
    }

    for (size_t i = 0; i < count && !r->error;) {
        size_t symbol = pre_symbol(&pre, pre_lengths, r);
        size_t run;
        switch (symbol) {
        case 17:
            run = min_size(take(r, 4) + 4, count - i);
            memset(lengths + i, 0, run);
            i += run;
            break;
        case 18:
            run = min_size(take(r, 5) + 20, count - i);
            memset(lengths + i, 0, run);
            i += run;
            break;
        case 19: {
            run = min_size(take(r, 1) + 4, count - i);
            u8 value = delta(previous[i], pre_symbol(&pre, pre_lengths, r));
            memset(lengths + i, value, run);
            i += run;
            break;
        }
        default:
            lengths[i] = delta(previous[i], symbol);
            i++;
        }
    }

    huffman_free(&pre);
    return !r->error || fail("lzx: end of data in tree");
}

static bool read_aligned_tree(Decoder *d, Reader *r)
{
    for (int i = 0; i < ALIGNED_SYMBOLS; i++) d->aligned_lengths[i] = (u8)take(r, 3);
    if (r->error) return fail("lzx: end of data in aligned tree");

    u16 count[17] = { 0 }, weight[17] = { 0 }, start[18] = { 0 };
    for (int i = 0; i < ALIGNED_SYMBOLS; i++) count[d->aligned_lengths[i]]++;
    for (int i = 1; i <= 16; i++) start[i + 1] = (u16)(start[i] + (u16)(count[i] << (16 - i)));
    if (start[17]) return fail("lzx: invalid aligned tree");

    for (int i = 1; i <= 7; i++) {
        start[i] >>= 9;
        weight[i] = (u16)(1 << (7 - i));
    }
    for (int i = 8; i <= 16; i++) weight[i] = (u16)(1 << (16 - i));

    memset(d->aligned_table, 0, sizeof d->aligned_table);
    for (int symbol = 0; symbol < ALIGNED_SYMBOLS; symbol++) {
        int length = d->aligned_lengths[symbol];
        if (!length) continue;
        u16 next = (u16)(start[length] + weight[length]);
        if (next > 1 << 7) return fail("lzx: invalid aligned tree");
        memset(d->aligned_table + start[length], symbol, next - start[length]);
        start[length] = next;
    }
    return true;
}

static bool read_block_header(Decoder *d, Reader *r)
{
    if (d->first_block) {
        d->first_block = false;
        if (take(r, 1)) {
            u32 high = take(r, 16);
            d->file_size = high << 16 | take(r, 16);
        }
    }

    if (d->block_type == BLOCK_UNCOMPRESSED) {
        if (d->block_size & 1 && r->pos < r->end) r->pos++;
        d->block_type = BLOCK_INVALID;
        reader_start(r);
    }

    d->block_type = (int)take(r, 3);
    u32 a = take(r, 8), b = take(r, 8), c = take(r, 8);
    d->block_size = d->block_remaining = a << 16 | b << 8 | c;

    switch (d->block_type) {
    case BLOCK_ALIGNED:
        if (!read_aligned_tree(d, r)) return false;
        [[fallthrough]];
    case BLOCK_VERBATIM:
        memcpy(d->main_previous, d->main_lengths, sizeof d->main_lengths);
        memcpy(d->secondary_previous, d->secondary_lengths, sizeof d->secondary_lengths);
        if (!read_delta_tree(r, d->main_previous, d->main_lengths, 256)) return false;
        if (!read_delta_tree(r, d->main_previous + 256, d->main_lengths + 256, (size_t)d->position_slots * 8)) return false;
        if (!huffman_build(&d->main_tree, d->main_lengths, 256 + (size_t)d->position_slots * 8))
            return fail("lzx: invalid main tree");
        if (!read_delta_tree(r, d->secondary_previous, d->secondary_lengths, SECONDARY_LENGTHS)) return false;
        if (!huffman_build(&d->secondary_tree, d->secondary_lengths, SECONDARY_LENGTHS))
            return fail("lzx: invalid length tree");
        return true;
    case BLOCK_UNCOMPRESSED:
        r->pos -= 2;
        if (r->pos + 4 >= r->end) return fail("lzx: truncated uncompressed block");
        for (int i = 0; i < 3; i++, r->pos += 4) d->repeats[i] = read32(r->buffer + r->pos);
        return true;
    default:
        return fail("lzx: invalid block type %d", d->block_type);
    }
}

static void put(Decoder *d, u8 value)
{
    d->window[d->pos] = value;
    d->pos = (d->pos + 1) & WINDOW_MASK;
}

static bool decode_compressed(Decoder *d, Reader *r, size_t amount, bool aligned)
{
    for (size_t done = 0; done < amount;) {
        size_t symbol = huffman_lookup(&d->main_tree, r);
        if (r->pos >= r->end) return fail("lzx: frame overrun");
        consume_unchecked(r, d->main_lengths[symbol]);

        if (symbol < 256) {
            put(d, (u8)symbol);
            done++;
            continue;
        }

        symbol -= 256;
        size_t length = symbol & 7;
        if (length == PRIMARY_LENGTHS) {
            size_t extra = huffman_lookup(&d->secondary_tree, r);
            consume_unchecked(r, d->secondary_lengths[extra]);
            length += extra;
        }

        size_t slot = symbol >> 3;
        u32 offset;
        if (slot > 2) {
            u32 extra = lzx_extra_bits[slot];
            u32 base = lzx_position_base[slot] - 2;
            if (aligned && extra >= 3) {
                u32 high = take_unchecked(r, extra - 3);
                u8 low = d->aligned_table[r->bits >> (32 - ALIGNED_BITS)];
                consume_unchecked(r, d->aligned_lengths[low]);
                offset = base + (high << 3) + low;
            } else {
                offset = base + take_unchecked(r, extra);
            }
            d->repeats[2] = d->repeats[1];
            d->repeats[1] = d->repeats[0];
            d->repeats[0] = offset;
        } else {
            offset = d->repeats[slot];
            if (slot) {
                d->repeats[slot] = d->repeats[0];
                d->repeats[0] = offset;
            }
        }
        if (r->error) return fail("lzx: frame overrun");

        length += MIN_MATCH;
        size_t from = (d->pos - offset) & WINDOW_MASK;
        for (size_t i = 0; i < length; i++, from = (from + 1) & WINDOW_MASK) put(d, d->window[from]);
        done += length;
    }
    return true;
}

static bool decode_uncompressed(Decoder *d, Reader *r, size_t amount)
{
    if (r->pos + amount > r->end) return fail("lzx: uncompressed block overrun");
    for (size_t i = 0; i < amount; i++) put(d, r->buffer[r->pos + i]);
    r->pos += amount;
    return true;
}

static void translate_e8(Decoder *d, u8 *data, size_t size)
{
    if (size <= 6) {
        d->instruction_pos += (u32)size;
        return;
    }
    u8 saved[6];
    memcpy(saved, data + size - 6, 6);
    memset(data + size - 6, 0xE8, 6);

    u32 end = d->instruction_pos + (u32)size - 10;
    for (size_t i = 0;;) {
        while (data[i] != 0xE8) i++, d->instruction_pos++;
        i++;
        if (d->instruction_pos >= end) break;
        u32 target = read32(data + i);
        if (target < d->file_size)
            write32(data + i, target - d->instruction_pos);
        else if (-target <= d->instruction_pos)
            write32(data + i, target + d->file_size);
        i += 4;
        d->instruction_pos += 5;
    }
    d->instruction_pos = end + 10;
    memcpy(data + size - 6, saved, 6);
}

static bool decode_frame(Decoder *d, const u8 *data, size_t size, size_t output_size, Bytes *out)
{
    if (size > FRAME_SIZE + MAX_GROWTH || output_size > FRAME_SIZE) return fail("lzx: frame too large");

    static Reader r;
    memset(&r, 0, sizeof r);
    memcpy(r.buffer, data, size);
    r.end = size + 4;
    r.size = size + 8;
    if (d->block_type != BLOCK_UNCOMPRESSED) reader_start(&r);

    for (size_t remaining = output_size; remaining;) {
        if (d->new_block) {
            if (!read_block_header(d, &r)) return false;
            d->new_block = false;
        }
        while (d->block_remaining && remaining) {
            size_t amount = min_size(d->block_remaining, remaining);
            bool ok = d->block_type == BLOCK_UNCOMPRESSED ? decode_uncompressed(d, &r, amount)
                    : decode_compressed(d, &r, amount, d->block_type == BLOCK_ALIGNED);
            if (!ok) return false;
            d->block_remaining -= amount;
            remaining -= amount;
        }
        if (!d->block_remaining) d->new_block = true;
    }

    size_t start = out->size;
    size_t first = (d->pos + WINDOW_SIZE - output_size) & WINDOW_MASK;
    bytes_resize(out, start + output_size);
    for (size_t i = 0; i < output_size; i++) out->data[start + i] = d->window[(first + i) & WINDOW_MASK];
    if (d->file_size && d->frames < E8_FRAME_LIMIT) translate_e8(d, out->data + start, output_size);
    d->frames++;
    return true;
}

bool lzx_decompress(const u8 *data, size_t size, Bytes *out)
{
    *out = (Bytes){ 0 };
    Decoder *d = decoder_new();
    bool ok = true;

    for (size_t pos = 0; ok && pos < size;) {
        if (pos + 4 > size) {
            ok = fail("lzx: truncated frame header at %#zx", pos);
            break;
        }
        size_t packed = read16(data + pos), unpacked = read16(data + pos + 2);
        if (pos + 4 + packed > size) {
            ok = fail("lzx: truncated frame at %#zx", pos);
            break;
        }
        ok = decode_frame(d, data + pos + 4, packed, unpacked, out);
        pos += 4 + packed;
    }

    decoder_free(d);
    if (!ok) bytes_free(out);
    return ok;
}
