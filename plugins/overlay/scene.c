// scene.c: walks a dash .xap scene (VRML-like) for its meshes.
//
// Transforms nest (translation, rotation, scale, scaleOrientation, center,
// children; "visible false" hides a subtree). A Shape names its material
// (material [DEF m] MaxMaterial { name "..." } or material USE m) and its
// mesh (geometry [DEF g] Mesh { url "x.xm" } or geometry USE g). A Spinner
// turns its children (scene_draw); every other block (Wavers, script bodies)
// is walked for nodes inside it with the transform it is in.
//
// scene_open() parses the text once into a list of steps (push a node's
// matrix, turn a Spinner, a Shape, pop), which scene_draw() replays: a
// frame costs one matrix product per node, not a parse of the whole text.
#include "render.h"

#define MAX_TOKENS 65536
#define MAX_DEFS 512
#define TEXT 64

typedef struct Token { const char *s; u32 n; } Token;

enum { OP_PUSH, OP_SPIN, OP_POP, OP_SHAPE };
typedef struct Op { u32 kind, a, b; } Op;  // PUSH: a = matrix; SPIN: a = spinner; SHAPE: a, b = material, mesh (in pool)
typedef struct Spin { float axis[3]; u32 name; } Spin;  // name in pool
#define MAX_DEPTH 48

typedef struct Walk {
    Token *t;  // while compiling
    u32 count;
    u32 def_name[MAX_DEFS], def_value[MAX_DEFS];  // token numbers
    u32 defs;
    u32 depth;
    bool full;  // a list ran out of room while compiling
    Op *ops;
    u32 op_count, op_max;
    Mat *mats;
    u32 mat_count, mat_max;
    Spin *spins;
    u32 spin_count, spin_max;
    char *pool;
    u32 pool_used, pool_max;
} Walk;

static void op(Walk *w, u32 kind, u32 a, u32 b)
{
    if (w->op_count == w->op_max) {
        w->full = true;
        return;
    }
    w->ops[w->op_count++] = (Op){ kind, a, b };
}

static u32 text(Walk *w, const char *s)
{
    u32 n = 0;
    while (s[n]) n++;
    if (w->pool_used + n + 1 > w->pool_max) {
        w->full = true;
        return 0;  // "" (the pool starts with one)
    }
    u32 at = w->pool_used;
    for (u32 i = 0; i <= n; i++) w->pool[at + i] = s[i];
    w->pool_used += n + 1;
    return at;
}

static bool is_space(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }
static bool is_punct(char c) { return c == '{' || c == '}' || c == '[' || c == ']'; }

// t NULL: only counts them.
static u32 tokenize(const char *s, Token *t, u32 max)
{
    u32 n = 0;
    while (*s && n < max) {
        if (is_space(*s)) { s++; continue; }
        if (s[0] == '/' && s[1] == '*') {
            for (s += 2; *s && !(s[0] == '*' && s[1] == '/'); s++) ;
            if (*s) s += 2;
            continue;
        }
        if (s[0] == '/' && s[1] == '/') {
            while (*s && *s != '\n') s++;
            continue;
        }
        const char *start = s;
        if (*s == '"') {
            for (s++; *s && *s != '"'; s++) ;
            if (*s) s++;
        } else if (is_punct(*s)) {
            s++;
        } else {
            while (*s && !is_space(*s) && !is_punct(*s) && *s != '"') s++;
        }
        if (t) t[n].s = start, t[n].n = (u32)(s - start);
        n++;
    }
    return n;
}

static bool is(const Token *t, const char *word)
{
    u32 i = 0;
    for (; i < t->n && word[i]; i++)
        if (t->s[i] != word[i]) return false;
    return i == t->n && !word[i];
}

static bool same(const Token *a, const Token *b)
{
    if (a->n != b->n) return false;
    for (u32 i = 0; i < a->n; i++)
        if (a->s[i] != b->s[i]) return false;
    return true;
}

// Index just past the block opening at i ({ or [).
static u32 skip(const Walk *w, u32 i)
{
    int depth = 0;
    for (; i < w->count; i++) {
        char c = w->t[i].s[0];
        if (w->t[i].n == 1 && (c == '{' || c == '[')) depth++;
        else if (w->t[i].n == 1 && (c == '}' || c == ']') && --depth == 0) return i + 1;
    }
    return i;
}

static float number(const Token *t)
{
    float v = 0, scale = 1;
    u32 i = 0;
    bool negative = false;
    if (i < t->n && (t->s[i] == '-' || t->s[i] == '+')) negative = t->s[i++] == '-';
    for (; i < t->n && t->s[i] >= '0' && t->s[i] <= '9'; i++) v = v * 10 + (t->s[i] - '0');
    if (i < t->n && t->s[i] == '.')
        for (i++; i < t->n && t->s[i] >= '0' && t->s[i] <= '9'; i++) scale /= 10, v += (t->s[i] - '0') * scale;
    if (i < t->n && (t->s[i] == 'e' || t->s[i] == 'E')) {
        int e = 0;
        bool en = false;
        if (++i < t->n && (t->s[i] == '-' || t->s[i] == '+')) en = t->s[i++] == '-';
        for (; i < t->n && t->s[i] >= '0' && t->s[i] <= '9'; i++) e = e * 10 + (t->s[i] - '0');
        while (e--) v = en ? v / 10 : v * 10;
    }
    return negative ? -v : v;
}

// A quoted token's text into out.
static void unquote(const Token *t, char *out)
{
    u32 n = 0;
    for (u32 i = 1; i + 1 < t->n && n + 1 < TEXT; i++) out[n++] = t->s[i];
    out[n] = 0;
}

static bool quoted(const Walk *w, u32 i) { return i < w->count && w->t[i].s[0] == '"'; }

static const Token *def_value(const Walk *w, const Token *name)
{
    for (u32 d = 0; d < w->defs; d++)
        if (same(&w->t[w->def_name[d]], name)) return &w->t[w->def_value[d]];
    return NULL;
}

static void walk(Walk *w, u32 i, u32 end);

static bool ends_xm(const Token *t)  // "....xm"
{
    return t->n > 5 && t->s[t->n - 4] == '.' && t->s[t->n - 3] == 'x' && t->s[t->n - 2] == 'm';
}

static u32 shape(Walk *w, u32 i)
{
    u32 end = skip(w, i);
    const Token *material = NULL, *mesh = NULL;
    for (u32 k = i; k + 1 < end; k++) {
        const Token *t = &w->t[k];
        if (!material && is(t, "name") && quoted(w, k + 1)) material = &w->t[k + 1];
        if (!material && is(t, "material") && is(&w->t[k + 1], "USE") && k + 2 < end) material = def_value(w, &w->t[k + 2]);
        if (is(t, "url") && quoted(w, k + 1) && ends_xm(&w->t[k + 1])) mesh = &w->t[k + 1];  // not a texture's url
        if (!mesh && is(t, "geometry") && is(&w->t[k + 1], "USE") && k + 2 < end) mesh = def_value(w, &w->t[k + 2]);
    }
    if (mesh) {
        char mesh_name[TEXT], material_name[TEXT] = "";
        unquote(mesh, mesh_name);
        if (material) unquote(material, material_name);
        u32 n = 0;
        while (mesh_name[n]) n++;
        if (n > 3 && mesh_name[n - 3] == '.' && mesh_name[n - 2] == 'x' && mesh_name[n - 1] == 'm')
            op(w, OP_SHAPE, text(w, material_name), text(w, mesh_name));
    }
    return end;
}

static u32 transform(Walk *w, u32 i)
{
    u32 end = skip(w, i);
    float translation[3] = { 0 }, scale[3] = { 1, 1, 1 }, center[3] = { 0 }, rotation[4] = { 0, 0, 1, 0 },
          orientation[4] = { 0, 0, 1, 0 };
    u32 kids[16][2], nkids = 0;
    bool visible = true;
    for (u32 j = i + 1; j + 1 < end;) {
        const Token *t = &w->t[j];
        float *v3 = is(t, "translation") ? translation : is(t, "scale") ? scale : is(t, "center") ? center : NULL;
        float *v4 = is(t, "rotation") ? rotation : is(t, "scaleOrientation") ? orientation : NULL;
        if (v3 && j + 3 < end) {
            for (int k = 0; k < 3; k++) v3[k] = number(&w->t[j + 1 + k]);
            j += 4;
        } else if (v4 && j + 4 < end) {
            for (int k = 0; k < 4; k++) v4[k] = number(&w->t[j + 1 + k]);
            j += 5;
        } else if (is(t, "visible")) {
            visible = !is(&w->t[j + 1], "false");
            j += 2;
        } else if (is(t, "children") && is(&w->t[j + 1], "[")) {
            u32 after = skip(w, j + 1);
            if (nkids < 16) kids[nkids][0] = j + 2, kids[nkids][1] = after - 1, nkids++;
            j = after;
        } else if (t->n == 1 && (t->s[0] == '{' || t->s[0] == '[')) {
            j = skip(w, j);
        } else {
            j++;
        }
    }
    if (!visible) return end;
    // T * C * R * SR * S * SR^-1 * C^-1
    Mat l = mat_translation(translation[0], translation[1], translation[2]);
    Mat x = mat_translation(center[0], center[1], center[2]);
    l = mat_mul(&l, &x);
    x = mat_rotation(rotation[0], rotation[1], rotation[2], rotation[3]);
    l = mat_mul(&l, &x);
    x = mat_rotation(orientation[0], orientation[1], orientation[2], orientation[3]);
    l = mat_mul(&l, &x);
    x = mat_scale(scale[0], scale[1], scale[2]);
    l = mat_mul(&l, &x);
    x = mat_rotation(orientation[0], orientation[1], orientation[2], -orientation[3]);
    l = mat_mul(&l, &x);
    x = mat_translation(-center[0], -center[1], -center[2]);
    l = mat_mul(&l, &x);
    if (w->depth + 1 >= MAX_DEPTH || w->mat_count == w->mat_max) {
        w->full = true;
        return end;
    }
    w->mats[w->mat_count] = l;
    op(w, OP_PUSH, w->mat_count++, 0);
    w->depth++;
    for (u32 k = 0; k < nkids; k++) walk(w, kids[k][0], kids[k][1]);
    w->depth--;
    op(w, OP_POP, 0, 0);
    return end;
}

// A Spinner turns its children about its axis by the angle spin() gives for
// its DEF name (the dash sets each one's rpm from script; 0 without spin()).
static u32 spinner(Walk *w, u32 i)
{
    u32 end = skip(w, i);
    char name[TEXT] = "";
    if (i >= 3 && is(&w->t[i - 3], "DEF")) {
        const Token *t = &w->t[i - 2];
        u32 n = 0;
        for (; n < t->n && n + 1 < TEXT; n++) name[n] = t->s[n];
        name[n] = 0;
    }
    float axis[3] = { 0, 0, 1 };
    for (u32 j = i + 1; j + 3 < end; j++)
        if (is(&w->t[j], "axis")) {
            for (int k = 0; k < 3; k++) axis[k] = number(&w->t[j + 1 + k]);
            break;
        }
    if (w->depth + 1 >= MAX_DEPTH || w->spin_count == w->spin_max) {
        w->full = true;
        return end;
    }
    Spin *sp = &w->spins[w->spin_count];
    for (int k = 0; k < 3; k++) sp->axis[k] = axis[k];
    sp->name = text(w, name);
    op(w, OP_SPIN, w->spin_count++, 0);
    w->depth++;
    walk(w, i + 1, end - 1);  // its children, and any nodes in its fields
    w->depth--;
    op(w, OP_POP, 0, 0);
    return end;
}

static void walk(Walk *w, u32 i, u32 end)
{
    while (i < end) {
        const Token *t = &w->t[i];
        bool node = is(t, "Transform") || is(t, "Group") || is(t, "Shape");
        if (is(t, "Spinner") && i + 1 < w->count && is(&w->t[i + 1], "{")) {
            i = spinner(w, i + 1);
            continue;
        }
        if (node && i + 1 < w->count && is(&w->t[i + 1], "{")) {
            i = is(t, "Shape") ? shape(w, i + 1) : transform(w, i + 1);
            continue;
        }
        if (t->n == 1 && (t->s[0] == '{' || t->s[0] == '[')) {
            u32 after = skip(w, i);
            walk(w, i + 1, after - 1);
            i = after;
            continue;
        }
        i++;
    }
}

void scene_close(Scene *scene)
{
    Walk *w = (Walk *)scene;
    if (!w) return;
    if (w->t) render_free(w->t);
    if (w->ops) render_free(w->ops);
    if (w->mats) render_free(w->mats);
    if (w->spins) render_free(w->spins);
    if (w->pool) render_free(w->pool);
    render_free(w);
}

Scene *scene_open(const char *source)
{
    Walk *w = render_alloc(sizeof(Walk));
    if (!w) return NULL;
    *w = (Walk){ 0 };
    u32 tokens = tokenize(source, NULL, MAX_TOKENS);
    w->t = render_alloc((tokens + 1) * sizeof(Token));
    if (!w->t) {
        scene_close((Scene *)w);
        return NULL;
    }
    w->count = tokenize(source, w->t, tokens);
    // DEF g Mesh { url "x" } and DEF m MaxMaterial { name "y" }
    for (u32 i = 0; i + 5 < w->count && w->defs < MAX_DEFS; i++) {
        if (!is(&w->t[i], "DEF") || !is(&w->t[i + 3], "{")) continue;
        bool mesh = is(&w->t[i + 2], "Mesh") && is(&w->t[i + 4], "url");
        bool material = is(&w->t[i + 2], "MaxMaterial") && is(&w->t[i + 4], "name");
        if ((mesh || material) && quoted(w, i + 5)) w->def_name[w->defs] = i + 1, w->def_value[w->defs++] = i + 5;
    }
    // At most one step per token (a node takes several); the text bounds the pool.
    w->op_max = w->count / 2 + 16, w->mat_max = w->count / 8 + 16, w->spin_max = 64, w->pool_max = w->count * 4 + 16;
    w->ops = render_alloc(w->op_max * sizeof(Op));
    w->mats = render_alloc(w->mat_max * sizeof(Mat));
    w->spins = render_alloc(w->spin_max * sizeof(Spin));
    w->pool = render_alloc(w->pool_max);
    if (!w->ops || !w->mats || !w->spins || !w->pool) {
        scene_close((Scene *)w);
        return NULL;
    }
    w->pool[0] = 0, w->pool_used = 1;
    walk(w, 0, w->count);
    render_free(w->t), w->t = NULL;  // the steps hold all a frame needs
    return (Scene *)w;
}

void scene_prune(Scene *scene, bool (*keep)(void *context, const char *mesh), void *context)
{
    Walk *w = (Walk *)scene;
    // Shapes not kept go; then every push...pop with no shape left inside.
    u32 n = 0;
    for (u32 i = 0; i < w->op_count; i++)
        if (w->ops[i].kind != OP_SHAPE || keep(context, w->pool + w->ops[i].b)) w->ops[n++] = w->ops[i];
    w->op_count = n;
    u32 open[MAX_DEPTH], depth = 0;
    bool used[MAX_DEPTH];
    n = 0;
    for (u32 i = 0; i < w->op_count; i++) {
        Op o = w->ops[i];
        w->ops[n++] = o;
        if (o.kind == OP_PUSH || o.kind == OP_SPIN) {
            if (depth < MAX_DEPTH) open[depth] = n - 1, used[depth] = false;
            depth++;
        } else if (o.kind == OP_SHAPE) {
            for (u32 d = 0; d < depth && d < MAX_DEPTH; d++) used[d] = true;
        } else if (o.kind == OP_POP && depth) {
            depth--;
            if (depth < MAX_DEPTH && !used[depth]) n = open[depth];  // the whole group goes
        }
    }
    w->op_count = n;
}

void scene_draw(Scene *scene, ShapeFn *shape_fn, SpinFn *spin_fn, void *context)
{
    Walk *w = (Walk *)scene;
    Mat stack[MAX_DEPTH + 1];
    u32 sp = 0;
    stack[0] = mat_identity();
    for (u32 i = 0; i < w->op_count; i++) {
        const Op *o = &w->ops[i];
        if (o->kind == OP_PUSH) {
            stack[sp + 1] = mat_mul(&stack[sp], &w->mats[o->a]);
            sp++;
        } else if (o->kind == OP_SPIN) {
            const Spin *s = &w->spins[o->a];
            float angle = spin_fn ? spin_fn(context, w->pool + s->name) : 0;
            Mat r = angle != 0 ? mat_rotation(s->axis[0], s->axis[1], s->axis[2], angle) : mat_identity();
            stack[sp + 1] = mat_mul(&stack[sp], &r);
            sp++;
        } else if (o->kind == OP_POP) {
            if (sp) sp--;
        } else {
            shape_fn(context, &stack[sp], w->pool + o->a, w->pool + o->b);
        }
    }
}

bool scene_walk(const char *text, ShapeFn *shape_fn, void *context)
{
    Scene *scene = scene_open(text);
    if (!scene) return false;
    scene_draw(scene, shape_fn, NULL, context);
    scene_close(scene);
    return true;
}
