#include "lzx.h"
#include <stdlib.h>

#define WINDOW_SIZE (128 * 1024)
#define FRAME_SIZE (32 * 1024)
#define MIN_MATCH 2
#define MAX_MATCH 257
#define PRIMARY_LENGTHS 7
#define SECONDARY_LENGTHS 249
#define MAX_DISTANCE (WINDOW_SIZE - 3)
#define PRETREE_SYMBOLS 20
#define MAX_CHAIN 1024
#define HASH_BITS 16
#define MAIN_SYMBOLS_MAX (256 + 50 * 8)

typedef struct {
    Bytes out;
    u32 accumulator;
    int count;
} Writer;

static void emit(Writer *w, u32 value, int bits)
{
    for (int i = bits - 1; i >= 0; i--) {
        w->accumulator = w->accumulator << 1 | (value >> i & 1);
        if (++w->count < 16) continue;
        u8 word[2] = { (u8)w->accumulator, (u8)(w->accumulator >> 8) };
        bytes_append(&w->out, word, 2);
        w->accumulator = 0;
        w->count = 0;
    }
}

static void flush(Writer *w)
{
    if (w->count) emit(w, 0, 16 - w->count);
}

static void huffman_depths(const u32 *freq, int n, u8 *lengths)
{
    u64 weight[2 * MAIN_SYMBOLS_MAX];
    int parent[2 * MAIN_SYMBOLS_MAX];
    bool live[2 * MAIN_SYMBOLS_MAX] = { false };
    int alive = 0;

    for (int i = 0; i < n; i++) {
        weight[i] = freq[i];
        parent[i] = -1;
        live[i] = freq[i] > 0;
        alive += live[i];
    }

    for (int next = n; alive > 1; next++, alive--) {
        int pick[2] = { -1, -1 };
        for (int k = 0; k < 2; k++) {
            for (int i = 0; i < next; i++) {
                if (!live[i] || i == pick[0]) continue;
                if (pick[k] < 0 || weight[i] < weight[pick[k]]) pick[k] = i;
            }
        }
        live[pick[0]] = live[pick[1]] = false;
        parent[pick[0]] = parent[pick[1]] = next;
        weight[next] = weight[pick[0]] + weight[pick[1]];
        parent[next] = -1;
        live[next] = true;
    }

    for (int i = 0; i < n; i++) {
        int depth = 0;
        if (freq[i])
            for (int p = i; parent[p] >= 0; p = parent[p]) depth++;
        lengths[i] = (u8)(depth < 255 ? depth : 255);
    }
}

static void huffman_lengths(const u32 *source, int n, int limit, u8 *lengths)
{
    u32 freq[MAIN_SYMBOLS_MAX];
    int used = 0;
    for (int i = 0; i < n; i++) {
        freq[i] = source[i];
        used += freq[i] > 0;
    }
    if (used == 0) {
        memset(lengths, 0, (size_t)n);
        return;
    }
    if (used == 1) freq[freq[0] == 0 ? 0 : 1] = 1;

    for (;;) {
        huffman_depths(freq, n, lengths);
        bool fits = true;
        for (int i = 0; i < n; i++) fits &= lengths[i] <= limit;
        if (fits) return;
        for (int i = 0; i < n; i++)
            if (freq[i]) freq[i] = freq[i] >> 1 ? freq[i] >> 1 : 1;
    }
}

static void huffman_codes(const u8 *lengths, int n, u32 *codes)
{
    u32 count[18] = { 0 }, next[18] = { 0 }, code = 0;
    for (int i = 0; i < n; i++) count[lengths[i]]++;
    count[0] = 0;
    for (int bits = 1; bits <= 17; bits++) next[bits] = code = (code + count[bits - 1]) << 1;
    for (int i = 0; i < n; i++) codes[i] = lengths[i] ? next[lengths[i]]++ : 0;
}

static void write_tree(Writer *w, const u8 *lengths, const u8 *previous, int n)
{
    struct { u8 symbol, bits; u32 extra; } items[MAIN_SYMBOLS_MAX];
    int count = 0;

    for (int i = 0; i < n;) {
        if (lengths[i] == 0) {
            int run = 0;
            while (i + run < n && lengths[i + run] == 0 && run < 51) run++;
            if (run >= 20) {
                items[count++] = (typeof(items[0])){ 18, 5, (u32)(run - 20) };
                i += run;
                continue;
            }
            if (run >= 4) {
                items[count++] = (typeof(items[0])){ 17, 4, (u32)(run - 4) };
                i += run;
                continue;
            }
        }
        items[count++] = (typeof(items[0])){ (u8)((previous[i] - lengths[i] + 17) % 17), 0, 0 };
        i++;
    }

    u32 freq[PRETREE_SYMBOLS] = { 0 }, codes[PRETREE_SYMBOLS];
    u8 pre_lengths[PRETREE_SYMBOLS];
    for (int i = 0; i < count; i++) freq[items[i].symbol]++;
    huffman_lengths(freq, PRETREE_SYMBOLS, 15, pre_lengths);
    huffman_codes(pre_lengths, PRETREE_SYMBOLS, codes);

    for (int i = 0; i < PRETREE_SYMBOLS; i++) emit(w, pre_lengths[i], 4);
    for (int i = 0; i < count; i++) {
        emit(w, codes[items[i].symbol], pre_lengths[items[i].symbol]);
        if (items[i].bits) emit(w, items[i].extra, items[i].bits);
    }
}

typedef struct {
    const u8 *data;
    size_t size, inserted;
    int32_t *head, *previous;
} Matcher;

typedef struct { size_t length, distance; } Match;

static size_t hash3(const Matcher *m, size_t p)
{
    u32 v = (u32)m->data[p] << 16 | (u32)m->data[p + 1] << 8 | m->data[p + 2];
    return (v * 2654435761u) >> (32 - HASH_BITS);
}

static void insert_until(Matcher *m, size_t end)
{
    for (; m->inserted < end; m->inserted++) {
        size_t p = m->inserted;
        if (p + 3 > m->size) continue;
        size_t h = hash3(m, p);
        m->previous[p] = m->head[h];
        m->head[h] = (int32_t)p;
    }
}

static size_t common_length(const Matcher *m, size_t a, size_t b, size_t max)
{
    size_t n = 0;
    while (n < max && m->data[a + n] == m->data[b + n]) n++;
    return n;
}

static bool is_repeat(const u32 repeats[3], size_t distance)
{
    return repeats[0] == distance || repeats[1] == distance || repeats[2] == distance;
}

static Match longest_match(Matcher *m, size_t p, size_t max, const u32 repeats[3])
{
    Match best = { 0, 0 };
    for (int i = 0; i < 3; i++) {
        size_t r = repeats[i];
        if (!r || r > p) continue;
        size_t length = common_length(m, p - r, p, max);
        if (length > best.length) best = (Match){ length, r };
    }
    if (max < 3 || p + 3 > m->size)
        return best.length >= MIN_MATCH ? best : (Match){ 0, 0 };

    insert_until(m, p);
    int32_t candidate = m->head[hash3(m, p)];
    for (int chain = 0; candidate >= 0 && chain < MAX_CHAIN; chain++) {
        size_t c = (size_t)candidate, distance = p - c;
        if (distance > MAX_DISTANCE) break;
        size_t probe = min_size(best.length, max - 1);
        if (m->data[c + probe] == m->data[p + probe]) {
            size_t length = common_length(m, c, p, max);
            if (length > best.length && length >= 3 && !(length == 3 && distance > 16384)) {
                best = (Match){ length, distance };
                if (length == max) break;
            }
        }
        candidate = m->previous[c];
    }

    bool usable = best.length >= MIN_MATCH && (best.length >= 3 || is_repeat(repeats, best.distance));
    return usable ? best : (Match){ 0, 0 };
}

typedef struct {
    u32 length;
    u16 slot;
    u8 literal;
    u32 extra;
} Token;

static Token match_token(Match match, u32 repeats[3])
{
    u32 d = (u32)match.distance;
    Token t = { (u32)match.length, 0, 0, 0 };
    if (d == repeats[0]) return t.slot = 0, t;
    if (d == repeats[1]) {
        repeats[1] = repeats[0], repeats[0] = d;
        return t.slot = 1, t;
    }
    if (d == repeats[2]) {
        repeats[2] = repeats[0], repeats[0] = d;
        return t.slot = 2, t;
    }
    repeats[2] = repeats[1];
    repeats[1] = repeats[0];
    repeats[0] = d;

    u32 formatted = d + 2;
    int slot = 50;
    while (lzx_position_base[slot] > formatted) slot--;
    t.slot = (u16)slot;
    t.extra = formatted - lzx_position_base[slot];
    return t;
}

static size_t length_header(const Token *t)
{
    return min_size(t->length - MIN_MATCH, PRIMARY_LENGTHS);
}

Bytes lzx_compress(const u8 *data, size_t size)
{
    int slots = lzx_position_slots();
    int main_symbols = 256 + slots * 8;

    Matcher m = { data, size, 0, malloc(sizeof(int32_t) << HASH_BITS), malloc(sizeof(int32_t) * (size ? size : 1)) };
    memset(m.head, 0xFF, sizeof(int32_t) << HASH_BITS);
    memset(m.previous, 0xFF, sizeof(int32_t) * (size ? size : 1));

    u32 repeats[3] = { 1, 1, 1 };
    u8 main_previous[MAIN_SYMBOLS_MAX] = { 0 }, secondary_previous[SECONDARY_LENGTHS] = { 0 };
    Token *tokens = malloc(sizeof(Token) * FRAME_SIZE);
    Bytes out = { 0 };

    for (size_t frame_start = 0; frame_start < size;) {
        size_t frame_end = min_size(frame_start + FRAME_SIZE, size);
        size_t count = 0;

        for (size_t p = frame_start; p < frame_end;) {
            Match match = longest_match(&m, p, min_size(frame_end - p, MAX_MATCH), repeats);
            if (match.length < MIN_MATCH) {
                tokens[count++] = (Token){ 0, 0xFFFF, data[p++], 0 };
                continue;
            }
            if (match.length < 32 && p + 1 < frame_end) {
                Match next = longest_match(&m, p + 1, min_size(frame_end - p - 1, MAX_MATCH), repeats);
                if (next.length > match.length + 1) {
                    tokens[count++] = (Token){ 0, 0xFFFF, data[p++], 0 };
                    continue;
                }
            }
            tokens[count++] = match_token(match, repeats);
            p += match.length;
        }

        u32 main_freq[MAIN_SYMBOLS_MAX] = { 0 }, secondary_freq[SECONDARY_LENGTHS] = { 0 };
        for (size_t i = 0; i < count; i++) {
            const Token *t = &tokens[i];
            if (t->slot == 0xFFFF) {
                main_freq[t->literal]++;
                continue;
            }
            size_t header = length_header(t);
            main_freq[256 + t->slot * 8 + header]++;
            if (header == PRIMARY_LENGTHS) secondary_freq[t->length - MIN_MATCH - PRIMARY_LENGTHS]++;
        }

        u8 main_lengths[MAIN_SYMBOLS_MAX], secondary_lengths[SECONDARY_LENGTHS];
        u32 main_codes[MAIN_SYMBOLS_MAX], secondary_codes[SECONDARY_LENGTHS];
        huffman_lengths(main_freq, main_symbols, 16, main_lengths);
        huffman_lengths(secondary_freq, SECONDARY_LENGTHS, 16, secondary_lengths);
        huffman_codes(main_lengths, main_symbols, main_codes);
        huffman_codes(secondary_lengths, SECONDARY_LENGTHS, secondary_codes);

        Writer w = { 0 };
        u32 block_size = (u32)(frame_end - frame_start);
        if (frame_start == 0) emit(&w, 0, 1);
        emit(&w, 1, 3);
        emit(&w, block_size >> 16 & 0xFF, 8);
        emit(&w, block_size >> 8 & 0xFF, 8);
        emit(&w, block_size & 0xFF, 8);
        write_tree(&w, main_lengths, main_previous, 256);
        write_tree(&w, main_lengths + 256, main_previous + 256, main_symbols - 256);
        write_tree(&w, secondary_lengths, secondary_previous, SECONDARY_LENGTHS);

        for (size_t i = 0; i < count; i++) {
            const Token *t = &tokens[i];
            if (t->slot == 0xFFFF) {
                emit(&w, main_codes[t->literal], main_lengths[t->literal]);
                continue;
            }
            size_t header = length_header(t);
            size_t symbol = 256 + t->slot * 8 + header;
            emit(&w, main_codes[symbol], main_lengths[symbol]);
            if (header == PRIMARY_LENGTHS) {
                size_t extra = t->length - MIN_MATCH - PRIMARY_LENGTHS;
                emit(&w, secondary_codes[extra], secondary_lengths[extra]);
            }
            if (t->slot > 3) emit(&w, t->extra, lzx_extra_bits[t->slot]);
        }
        flush(&w);

        u8 header[4];
        write16(header, (u16)w.out.size);
        write16(header + 2, (u16)block_size);
        bytes_append(&out, header, 4);
        bytes_append(&out, w.out.data, w.out.size);
        bytes_free(&w.out);

        memcpy(main_previous, main_lengths, (size_t)main_symbols);
        memcpy(secondary_previous, secondary_lengths, SECONDARY_LENGTHS);
        frame_start = frame_end;
    }

    free(tokens);
    free(m.head);
    free(m.previous);
    return out;
}
