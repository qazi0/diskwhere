#include "dw_platters.h"

#include "dw_platform.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <process.h>
#include <windows.h>
#else
#include <pthread.h>
#if defined(__APPLE__)
#include <pthread/qos.h>
#endif
#endif

#define PLAT_PI 3.14159265358979f
#define PLAT_TAU 6.28318530717959f

#define PLAT_THICKNESS 0.010f       /* Tile thickness, in platter radii */
#define PLAT_EYE_DIST 7.5f          /* Long lens, so far platters are not shrunk much */
#define PLAT_SHAFT_R 0.026f
#define PLAT_CLAMP_R 0.016f         /* Width of the steel ring that holds a platter */

#define PLAT_ID_BITS 29u
#define PLAT_ID_MASK ((1u << PLAT_ID_BITS) - 1u)

#define PLAT_MAP_DIM 2048u
#define PLAT_STRIP_W 6144u
#define PLAT_STRIP_H 1152u

#define PLAT_OCC_DIM 192u
#define PLAT_OCC_LEVELS 5u
#define PLAT_OCC_SPAN 1.35f         /* The coverage grid reaches past the rim */
#define PLAT_LIGHT_DIM 224u
#define PLAT_LIGHT_SPAN 1.03f
#define PLAT_MAP_BYTES   ((size_t)PLAT_MAP_DIM * PLAT_MAP_DIM * sizeof(uint32_t))
#define PLAT_STRIP_BYTES ((size_t)PLAT_STRIP_W * PLAT_STRIP_H * sizeof(uint32_t))
#define PLAT_OCC_BYTES   ((size_t)DW_PLATTER_COUNT * PLAT_OCC_LEVELS * PLAT_OCC_DIM * PLAT_OCC_DIM * sizeof(float))
#define PLAT_LIGHT_BYTES ((size_t)DW_PLATTER_COUNT * PLAT_LIGHT_DIM * PLAT_LIGHT_DIM * 2u * sizeof(float))

#define PLAT_MIN_TILE_PX 6.0        /* Smaller files are drawn together */
#define PLAT_MIN_COLUMN_PX 3000.0   /* Smaller folders join their parent's block for each period */
#define PLAT_MAX_ITEMS 4096u
#define PLAT_REST_SCAN_MAX 1024u    /* Small siblings read one by one before using the folder's kind */
#define PLAT_MAX_TILES 500000u
#define PLAT_BUCKETS 8u

/* ============================================================================
 * 1. Worker Pool
 * ============================================================================ */

typedef void (*PlatJobFn)(void *ctx, uint32_t begin, uint32_t end);

#if defined(_WIN32)
typedef HANDLE plat_thread_t;
typedef CRITICAL_SECTION plat_mutex_t;
typedef CONDITION_VARIABLE plat_cond_t;
#define PLAT_THREAD_RET unsigned __stdcall
#define PLAT_THREAD_END 0u

static void plat_mutex_init(plat_mutex_t *m) { InitializeCriticalSection(m); }
static void plat_mutex_destroy(plat_mutex_t *m) { DeleteCriticalSection(m); }
static void plat_lock(plat_mutex_t *m) { EnterCriticalSection(m); }
static void plat_unlock(plat_mutex_t *m) { LeaveCriticalSection(m); }
static void plat_cond_init(plat_cond_t *c) { InitializeConditionVariable(c); }
static void plat_cond_destroy(plat_cond_t *c) { (void)c; }
static void plat_wait(plat_cond_t *c, plat_mutex_t *m) { (void)SleepConditionVariableCS(c, m, INFINITE); }
static void plat_wake_all(plat_cond_t *c) { WakeAllConditionVariable(c); }
#else
typedef pthread_t plat_thread_t;
typedef pthread_mutex_t plat_mutex_t;
typedef pthread_cond_t plat_cond_t;
#define PLAT_THREAD_RET void *
#define PLAT_THREAD_END NULL

static void plat_mutex_init(plat_mutex_t *m) { (void)pthread_mutex_init(m, NULL); }
static void plat_mutex_destroy(plat_mutex_t *m) { (void)pthread_mutex_destroy(m); }
static void plat_lock(plat_mutex_t *m) { (void)pthread_mutex_lock(m); }
static void plat_unlock(plat_mutex_t *m) { (void)pthread_mutex_unlock(m); }
static void plat_cond_init(plat_cond_t *c) { (void)pthread_cond_init(c, NULL); }
static void plat_cond_destroy(plat_cond_t *c) { (void)pthread_cond_destroy(c); }
static void plat_wait(plat_cond_t *c, plat_mutex_t *m) { (void)pthread_cond_wait(c, m); }
static void plat_wake_all(plat_cond_t *c) { (void)pthread_cond_broadcast(c); }
#endif

#define PLAT_MAX_THREADS 15u

struct DwPlatterPool {
    plat_mutex_t mutex;
    plat_cond_t start;
    plat_cond_t done;
    plat_thread_t threads[PLAT_MAX_THREADS];
    uint32_t thread_count;
    uint32_t generation;
    uint32_t active;
    bool quit;

    PlatJobFn fn;
    void *ctx;
    uint32_t next;
    uint32_t total;
    uint32_t chunk;
};

/* Take chunks until none are left. Called and left with the mutex held. */
static void plat_pool_drain(struct DwPlatterPool *p) {
    while (p->next < p->total) {
        uint32_t begin = p->next;
        uint32_t end = (p->total - begin > p->chunk) ? begin + p->chunk : p->total;
        p->next = end;
        PlatJobFn fn = p->fn;
        void *ctx = p->ctx;
        plat_unlock(&p->mutex);
        fn(ctx, begin, end);
        plat_lock(&p->mutex);
    }
}

static PLAT_THREAD_RET plat_pool_thread(void *raw) {
    struct DwPlatterPool *p = (struct DwPlatterPool *)raw;
#if defined(__APPLE__)
    (void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
    uint32_t seen = 0u;
    plat_lock(&p->mutex);
    for (;;) {
        while (!p->quit && p->generation == seen) {
            plat_wait(&p->start, &p->mutex);
        }
        if (p->quit) {
            break;
        }
        seen = p->generation;
        plat_pool_drain(p);
        p->active--;
        if (p->active == 0u) {
            plat_wake_all(&p->done);
        }
    }
    plat_unlock(&p->mutex);
    return PLAT_THREAD_END;
}

static struct DwPlatterPool *plat_pool_create(void) {
    struct DwPlatterPool *p = (struct DwPlatterPool *)calloc(1u, sizeof(*p));
    if (p == NULL) {
        return NULL;
    }
    plat_mutex_init(&p->mutex);
    plat_cond_init(&p->start);
    plat_cond_init(&p->done);
    uint32_t want = dw_platform_cpu_count();
    want = (want > 1u) ? want - 1u : 0u;
    if (want > PLAT_MAX_THREADS) {
        want = PLAT_MAX_THREADS;
    }
    for (uint32_t i = 0u; i < want; ++i) {
#if defined(_WIN32)
        uintptr_t h = _beginthreadex(NULL, 0u, plat_pool_thread, p, 0u, NULL);
        if (h == 0u) {
            break;
        }
        p->threads[i] = (HANDLE)h;
#else
        if (pthread_create(&p->threads[i], NULL, plat_pool_thread, p) != 0) {
            break;
        }
#endif
        p->thread_count++;
    }
    return p;
}

static void plat_pool_destroy(struct DwPlatterPool *p) {
    if (p == NULL) {
        return;
    }
    plat_lock(&p->mutex);
    p->quit = true;
    plat_wake_all(&p->start);
    plat_unlock(&p->mutex);
    for (uint32_t i = 0u; i < p->thread_count; ++i) {
#if defined(_WIN32)
        (void)WaitForSingleObject(p->threads[i], INFINITE);
        (void)CloseHandle(p->threads[i]);
#else
        (void)pthread_join(p->threads[i], NULL);
#endif
    }
    plat_cond_destroy(&p->done);
    plat_cond_destroy(&p->start);
    plat_mutex_destroy(&p->mutex);
    free(p);
}

/* Run fn over [0, total). The calling thread works too, so no pool also works. */
static void plat_parallel(struct DwPlatterPool *p, uint32_t total, uint32_t chunk, PlatJobFn fn, void *ctx) {
    if (total == 0u) {
        return;
    }
    if (p == NULL || p->thread_count == 0u) {
        fn(ctx, 0u, total);
        return;
    }
    plat_lock(&p->mutex);
    p->fn = fn;
    p->ctx = ctx;
    p->next = 0u;
    p->total = total;
    p->chunk = (chunk > 0u) ? chunk : 1u;
    p->active = p->thread_count;
    p->generation++;
    plat_wake_all(&p->start);
    plat_pool_drain(p);
    while (p->active > 0u) {
        plat_wait(&p->done, &p->mutex);
    }
    plat_unlock(&p->mutex);
}

/* ============================================================================
 * 2. Small Math And Color
 * ============================================================================ */

static inline float plat_clamp(float v, float lo, float hi) {
    if (!(v >= lo)) {
        return lo;
    }
    return (v > hi) ? hi : v;
}

static inline float plat_smooth(float lo, float hi, float v) {
    float span = hi - lo;
    if (!(span > 0.0f)) {
        return (v >= hi) ? 1.0f : 0.0f;
    }
    float t = plat_clamp((v - lo) / span, 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

/* Angle over 2 pi in [0, 1). Largest error is about 2e-6 of a turn. */
static inline float plat_turn(float y, float x) {
    float ax = fabsf(x);
    float ay = fabsf(y);
    float hi = (ax > ay) ? ax : ay;
    float lo = (ax > ay) ? ay : ax;
    if (hi <= 0.0f) {
        return 0.0f;
    }
    float a = lo / hi;
    float s = a * a;
    float p = ((((((-0.0040540580f * s + 0.0218612288f) * s - 0.0559098861f) * s + 0.0964200441f) * s -
                 0.1390853351f) * s + 0.1994653599f) * s - 0.3332985605f) * s + 0.9999993329f;
    float t = p * a * (1.0f / PLAT_TAU);
    if (ay > ax) {
        t = 0.25f - t;
    }
    if (x < 0.0f) {
        t = 0.5f - t;
    }
    if (y < 0.0f) {
        t = 1.0f - t;
    }
    return (t >= 1.0f) ? 0.0f : t;
}

static inline float plat_radius(double v) {
    const double h = (double)DW_PLATTER_HUB_R * (double)DW_PLATTER_HUB_R;
    return (float)sqrt(h + v * (1.0 - h));
}

static float plat_srgb_to_lin(float s) {
    return (s <= 0.04045f) ? s / 12.92f : powf((s + 0.055f) / 1.055f, 2.4f);
}

static void plat_unpack_lin(uint32_t rgba, float out[3]) {
    out[0] = plat_srgb_to_lin((float)(rgba & 0xFFu) / 255.0f);
    out[1] = plat_srgb_to_lin((float)((rgba >> 8) & 0xFFu) / 255.0f);
    out[2] = plat_srgb_to_lin((float)((rgba >> 16) & 0xFFu) / 255.0f);
}

/* Linear to sRGB with 8 extra bits, so dithering can hide steps in the dark backdrop. */
#define PLAT_LUT_SIZE 8192u
static uint16_t g_plat_srgb[PLAT_LUT_SIZE + 1u];
static DW_ATOMIC_I32 g_plat_srgb_state = 0; /* 0 = uninit, 1 = building, 2 = ready */

static void plat_fill_srgb_table(void) {
    for (uint32_t i = 0u; i <= PLAT_LUT_SIZE; ++i) {
        /* The index is the square root of the value, which spends entries on dark tones */
        float q = (float)i / (float)PLAT_LUT_SIZE;
        float l = q * q;
        float s = (l <= 0.0031308f) ? 12.92f * l : 1.055f * powf(l, 1.0f / 2.4f) - 0.055f;
        g_plat_srgb[i] = (uint16_t)(plat_clamp(s, 0.0f, 1.0f) * 65280.0f);
    }
}

static void plat_init_tables(void) {
#if defined(_MSC_VER) && defined(__STDC_NO_ATOMICS__)
    volatile LONG *state = (volatile LONG *)&g_plat_srgb_state;
    if (InterlockedCompareExchange(state, 1, 0) != 0) {
        while (InterlockedCompareExchange(state, 2, 2) != 2) {
            SwitchToThread();
        }
        return;
    }
    plat_fill_srgb_table();
    (void)InterlockedExchange(state, 2);
#else
    if (atomic_load_explicit(&g_plat_srgb_state, memory_order_acquire) == 2) {
        return;
    }
    int32_t expected = 0;
    if (atomic_compare_exchange_strong_explicit(
            &g_plat_srgb_state, &expected, 1, memory_order_acq_rel, memory_order_acquire)) {
        plat_fill_srgb_table();
        atomic_store_explicit(&g_plat_srgb_state, 2, memory_order_release);
    } else {
        while (atomic_load_explicit(&g_plat_srgb_state, memory_order_acquire) != 2) {
            /* Brief wait for concurrent initializer (~0.05 ms). */
        }
    }
#endif
}

static inline uint32_t plat_encode(float lin, uint32_t noise) {
    uint32_t dither = noise & 0xFFu;
    if (!(lin > 0.0f)) {
        return 0u;
    }
    if (lin >= 1.0f) {
        return ((uint32_t)g_plat_srgb[PLAT_LUT_SIZE] + dither) >> 8;
    }
    float q = sqrtf(lin);
    uint32_t idx = (uint32_t)(q * (float)PLAT_LUT_SIZE);
    if (idx > PLAT_LUT_SIZE) {
        idx = PLAT_LUT_SIZE;
    }
    return ((uint32_t)g_plat_srgb[idx] + dither) >> 8;
}

static inline float plat_pow16(float v) {
    v *= v;
    v *= v;
    v *= v;
    return v * v;
}

/* ============================================================================
 * 3. Layout
 * ============================================================================ */

static const char *const k_period_names[DW_PLATTER_COUNT] = {
    "Under 24 Hours", "1 To 7 Days", "7 To 30 Days", "30 To 90 Days", "Over 90 Days"
};

/* Age used to color a block that holds many files of one period */
static const int64_t k_period_age[DW_PLATTER_COUNT] = {
    43200, 4 * 86400, 18 * 86400, 60 * 86400, 270 * 86400
};

const char *dw_platters_period_name(uint32_t platter) {
    return (platter < DW_PLATTER_COUNT) ? k_period_names[platter] : "";
}

/* The picture and its per-pixel data, frame_cap pixels each. */
static void plat_free_frame(DwPlatterScene *scene) {
    dw_platform_free_pages(scene->pixels_rgba, scene->frame_cap * sizeof(uint32_t));
    dw_platform_free_pages(scene->pick, scene->frame_cap * sizeof(uint32_t));
    dw_platform_free_pages(scene->accum, scene->frame_cap * 3u * sizeof(float));
    scene->pixels_rgba = NULL;
    scene->pick = NULL;
    scene->accum = NULL;
    scene->frame_cap = 0u;
}

void dw_platters_split(const DwTree *tree, DwNodeId id, uint64_t out[DW_PLATTER_COUNT]) {
    if (out == NULL) {
        return;
    }
    if (tree == NULL || id >= tree->count) {
        memset(out, 0, sizeof(uint64_t) * DW_PLATTER_COUNT);
        return;
    }
    uint64_t all = dw_tree_subtree_alloc(tree, id);
    uint64_t cum[DW_PLATTER_COUNT] = { dw_tree_subtree_recent_24h(tree, id), dw_tree_subtree_recent_7d(tree, id),
                                       dw_tree_subtree_recent_30d(tree, id), dw_tree_subtree_recent_90d(tree, id), all };
    uint64_t prev = 0u;
    for (uint32_t p = 0u; p < DW_PLATTER_COUNT; ++p) {
        uint64_t c = (cum[p] < all) ? cum[p] : all;
        out[p] = (c > prev) ? c - prev : 0u;
        prev = (c > prev) ? c : prev;
    }
}

/* Block in layout space: u is the angle over 2 pi, v grows with area from the hub to the rim. */
typedef struct PlatBox {
    double u0;
    double u1;
    double v0;
    double v1;
} PlatBox;

typedef enum PlatItemKind {
    PLAT_ITEM_NODE = 0, /* One file, or a folder with its own column */
    PLAT_ITEM_PART,     /* Files of one period in a folder too small for its own column */
    PLAT_ITEM_REST,     /* All small items of one period, split by color when placed */
    PLAT_ITEM_GROUP,    /* Small items of one period and one color */
    PLAT_ITEM_SMALL     /* Everything in the open folder that has no column of its own */
} PlatItemKind;

typedef struct PlatItem {
    uint64_t bytes;
    DwNodeId node;       /* File or folder, or the folder a group belongs to */
    DwNodeId color_node;
    uint32_t platter;
    PlatItemKind kind;
} PlatItem;

typedef struct PlatWork {
    PlatBox box;
    DwNodeId node;
    uint32_t depth;
    uint32_t top;
    uint32_t sub;
} PlatWork;

/* Run of items that share a period */
typedef struct PlatCluster {
    uint32_t first;
    uint32_t count;
} PlatCluster;

typedef struct PlatLayout {
    DwPlatterScene *scene;
    const DwTree *tree;
    DwCushionOptions opts;
    uint32_t age_limit;  /* Last platter inside the active age window */
    double px_total;     /* Area of the full ring in screen pixels */
    PlatItem *items;
    const PlatCluster *clusters; /* Set while whole periods of one folder are placed */
    PlatCluster small;           /* Items behind PLAT_ITEM_SMALL */
    PlatItem groups[DW_PLATTER_COUNT][PLAT_BUCKETS]; /* Pieces of each PLAT_ITEM_REST */
    uint32_t group_count[DW_PLATTER_COUNT];
    PlatWork *stack;
    uint32_t stack_count;
    uint32_t stack_cap;
    bool failed;
} PlatLayout;

static bool plat_grow(void **data, uint32_t *cap, uint32_t need, size_t item) {
    if (need <= *cap) {
        return true;
    }
    uint32_t next = (*cap < 256u) ? 256u : *cap + *cap / 2u;
    if (next < need) {
        next = need;
    }
    void *grown = realloc(*data, (size_t)next * item);
    if (grown == NULL) {
        return false;
    }
    *data = grown;
    *cap = next;
    return true;
}

static DwPlatterRect plat_rect_of(const PlatBox *b) {
    DwPlatterRect r;
    r.u0 = (float)b->u0;
    r.u1 = (float)b->u1;
    r.r0 = plat_radius(b->v0);
    r.r1 = plat_radius(b->v1);
    return r;
}

static uint32_t plat_bucket(const PlatLayout *l, DwNodeId id) {
    if (l->opts.lens == DW_LENS_TYPE) {
        return (uint32_t)dw_tree_dominant_type(l->tree, id) % PLAT_BUCKETS;
    }
    if (l->opts.lens == DW_LENS_SAFETY) {
        return (uint32_t)dw_tree_safety_tier(l->tree, id) % PLAT_BUCKETS;
    }
    return 0u;
}

static void plat_add_mix(DwPlatterScene *s, uint32_t platter, uint32_t rgba, uint64_t bytes) {
    uint32_t n = s->mix_count[platter];
    for (uint32_t i = 0u; i < n; ++i) {
        if (s->mix[platter][i].rgba == rgba) {
            s->mix[platter][i].bytes += bytes;
            return;
        }
    }
    if (n < DW_PLATTER_MIX_MAX) {
        s->mix[platter][n].rgba = rgba;
        s->mix[platter][n].bytes = bytes;
        s->mix_count[platter] = n + 1u;
    } else {
        s->mix[platter][n - 1u].bytes += bytes;
    }
}

static void plat_emit_tile(PlatLayout *l, const PlatBox *box, const PlatItem *it, uint32_t top, uint32_t sub) {
    DwPlatterScene *s = l->scene;
    if (it->bytes == 0u || s->tile_count >= PLAT_MAX_TILES) {
        return;
    }
    if (!plat_grow((void **)&s->tiles, &s->tile_cap, s->tile_count + 1u, sizeof(*s->tiles))) {
        l->failed = true;
        return;
    }
    bool by_age = l->opts.lens == DW_LENS_TIME && !(l->opts.use_growth_diff && l->tree->has_growth_diff);
    bool dimmed = false;
    uint32_t rgba = dw_cushion_node_color(l->tree, it->color_node, &l->opts, &dimmed);
    if (by_age && it->kind != PLAT_ITEM_NODE) {
        rgba = dw_cushion_age_color(k_period_age[it->platter]);
    }
    plat_add_mix(s, it->platter, by_age ? dw_cushion_age_color(k_period_age[it->platter]) : rgba, it->bytes);

    DwPlatterTile *t = &s->tiles[s->tile_count++];
    t->at = plat_rect_of(box);
    t->node = it->node;
    t->top = top;
    t->sub = sub;
    t->platter = it->platter;
    t->bytes = it->bytes;
    t->is_group = it->kind == PLAT_ITEM_GROUP;
    t->is_part = it->kind == PLAT_ITEM_PART;
    plat_unpack_lin(rgba, t->lin);
    if (!dimmed && it->platter > l->age_limit) {
        float gray = 0.2126f * t->lin[0] + 0.7152f * t->lin[1] + 0.0722f * t->lin[2];
        for (int c = 0; c < 3; ++c) {
            t->lin[c] = (gray + 0.25f * (t->lin[c] - gray)) * 0.14f + 0.010f;
        }
    }
}

static uint32_t plat_add_region(PlatLayout *l, const PlatBox *box, DwNodeId node, uint32_t depth) {
    DwPlatterScene *s = l->scene;
    if (!plat_grow((void **)&s->regions, &s->region_cap, s->region_count + 1u, sizeof(*s->regions))) {
        l->failed = true;
        return 0u;
    }
    DwPlatterRegion *r = &s->regions[s->region_count];
    r->at = plat_rect_of(box);
    r->node = node;
    r->depth = depth;
    return s->region_count++;
}

static void plat_push(PlatLayout *l, const PlatBox *box, DwNodeId node, uint32_t depth, uint32_t top, uint32_t sub) {
    if (!plat_grow((void **)&l->stack, &l->stack_cap, l->stack_count + 1u, sizeof(*l->stack))) {
        l->failed = true;
        return;
    }
    PlatWork *w = &l->stack[l->stack_count++];
    w->box = *box;
    w->node = node;
    w->depth = depth;
    w->top = top;
    w->sub = sub;
}

static int plat_cmp_items(const void *a, const void *b) {
    const PlatItem *x = (const PlatItem *)a;
    const PlatItem *y = (const PlatItem *)b;
    if (x->bytes != y->bytes) {
        return (x->bytes < y->bytes) ? 1 : -1;
    }
    if (x->node != y->node) {
        return (x->node > y->node) ? 1 : -1;
    }
    return (x->platter > y->platter) - (x->platter < y->platter);
}

static int plat_cmp_period(const void *a, const void *b) {
    const PlatItem *x = (const PlatItem *)a;
    const PlatItem *y = (const PlatItem *)b;
    if (x->platter != y->platter) {
        return (x->platter > y->platter) ? 1 : -1;
    }
    return plat_cmp_items(a, b);
}

static void plat_place(PlatLayout *l, const PlatBox *box, const PlatItem *it, const PlatWork *parent);

/* Squarified treemap in polar space. Aspect ratios use the real arc length at the block's radius. */
static void plat_squarify(PlatLayout *l, PlatBox box, const PlatItem *items, uint32_t n, const PlatWork *parent) {
    double left = 0.0;
    for (uint32_t i = 0u; i < n; ++i) {
        left += (double)items[i].bytes;
    }
    uint32_t i = 0u;
    while (i < n && left > 0.0) {
        double r0 = (double)plat_radius(box.v0);
        double r1 = (double)plat_radius(box.v1);
        double w = (box.u1 - box.u0) * (double)PLAT_TAU * (r0 + r1) * 0.5;
        double h = r1 - r0;
        double area = w * h;
        if (area <= 0.0) {
            break;
        }
        bool split_u = w >= h;
        double side = split_u ? h : w;
        double unit = area / left;
        double sum = 0.0;
        double worst = 1e30;
        double big = (double)items[i].bytes * unit;
        uint32_t j = i;
        while (j < n) {
            double a = (double)items[j].bytes * unit;
            double s = sum + a;
            double s2 = s * s;
            double side2 = side * side;
            double q1 = side2 * big / s2;
            double q2 = (a > 0.0) ? s2 / (side2 * a) : 1e30;
            double q = (q1 > q2) ? q1 : q2;
            if (j > i && q > worst) {
                break;
            }
            worst = q;
            sum = s;
            ++j;
        }
        double row_bytes = 0.0;
        for (uint32_t k = i; k < j; ++k) {
            row_bytes += (double)items[k].bytes;
        }
        double frac = (j >= n) ? 1.0 : row_bytes / left;
        PlatBox row = box;
        if (split_u) {
            row.u1 = box.u0 + (box.u1 - box.u0) * frac;
        } else {
            row.v0 = box.v1 - (box.v1 - box.v0) * frac; /* Largest at the rim */
        }
        double at = 0.0;
        for (uint32_t k = i; k < j; ++k) {
            double next = (k + 1u == j) ? 1.0 : at + (double)items[k].bytes / row_bytes;
            PlatBox cell = row;
            if (split_u) {
                cell.v1 = row.v1 - (row.v1 - row.v0) * at;
                cell.v0 = row.v1 - (row.v1 - row.v0) * next;
            } else {
                cell.u0 = row.u0 + (row.u1 - row.u0) * at;
                cell.u1 = row.u0 + (row.u1 - row.u0) * next;
            }
            plat_place(l, &cell, &items[k], parent);
            at = next;
        }
        if (split_u) {
            box.u0 = row.u1;
        } else {
            box.v1 = row.v0;
        }
        left -= row_bytes;
        i = j;
    }
}

static void plat_place_by_period(PlatLayout *l, const PlatWork *w, uint32_t first, uint32_t n);

static void plat_place(PlatLayout *l, const PlatBox *box, const PlatItem *it, const PlatWork *parent) {
    if (l->clusters != NULL) {
        /* This box holds all items of one period, so split it among them */
        const PlatCluster *all = l->clusters;
        const PlatCluster *c = &all[it->platter];
        l->clusters = NULL;
        plat_squarify(l, *box, l->items + c->first, c->count, parent);
        l->clusters = all;
        return;
    }
    if (it->kind == PLAT_ITEM_SMALL) {
        PlatWork self = { *box, it->node, parent->depth, 0u, 0u };
        self.top = plat_add_region(l, box, it->node, 0u);
        self.sub = self.top;
        plat_place_by_period(l, &self, l->small.first, l->small.count);
        return;
    }
    if (it->kind == PLAT_ITEM_REST) {
        plat_squarify(l, *box, l->groups[it->platter], l->group_count[it->platter], parent);
        return;
    }
    if (it->kind != PLAT_ITEM_NODE) {
        plat_emit_tile(l, box, it, parent->top, parent->sub);
        return;
    }
    uint32_t depth = parent->depth + 1u;
    uint32_t top = parent->top;
    uint32_t sub = parent->sub;
    bool is_dir = (dw_tree_flags(l->tree, it->node) & DW_FLAG_DIR) != 0u;
    if (depth <= 2u || is_dir) {
        uint32_t region = plat_add_region(l, box, it->node, depth);
        if (depth == 1u) {
            top = region;
            sub = region;
        } else if (depth == 2u) {
            sub = region;
        }
    }
    if (is_dir) {
        plat_push(l, box, it->node, depth, top, sub);
    } else {
        plat_emit_tile(l, box, it, top, sub);
    }
}

static uint32_t plat_file_platter(const DwTree *tree, DwNodeId id) {
    uint64_t split[DW_PLATTER_COUNT];
    dw_platters_split(tree, id, split);
    uint32_t best = DW_PLATTER_COUNT - 1u;
    for (uint32_t p = 0u; p < DW_PLATTER_COUNT; ++p) {
        if (split[p] > split[best]) {
            best = p;
        }
    }
    return best;
}

/*
 * Items of the same period share one block, so a folder shows up as a few solid
 * pieces instead of scattered chips.
 */
static void plat_place_by_period(PlatLayout *l, const PlatWork *w, uint32_t first, uint32_t n) {
    PlatItem *items = l->items + first;
    qsort(items, n, sizeof(items[0]), plat_cmp_period);
    PlatCluster clusters[DW_PLATTER_COUNT];
    PlatItem blocks[DW_PLATTER_COUNT];
    uint32_t count = 0u;
    for (uint32_t i = 0u; i < n;) {
        uint32_t p = items[i].platter;
        PlatItem *b = &blocks[count];
        *b = items[i];
        b->platter = count;
        b->bytes = 0u;
        clusters[count].first = first + i;
        while (i < n && items[i].platter == p) {
            b->bytes += items[i].bytes;
            ++i;
        }
        clusters[count].count = first + i - clusters[count].first;
        ++count;
    }
    if (count == 1u) {
        plat_squarify(l, w->box, items, n, w);
        return;
    }
    qsort(blocks, count, sizeof(blocks[0]), plat_cmp_items);
    l->clusters = clusters;
    plat_squarify(l, w->box, blocks, count, w);
    l->clusters = NULL;
}

/* Put the small items of one period in order: one piece per color, tiny pieces with the largest. */
static uint64_t plat_make_groups(PlatLayout *l, DwNodeId node, uint32_t p, double per_byte,
                                 uint64_t bytes[PLAT_BUCKETS], const DwNodeId rep[PLAT_BUCKETS]) {
    uint32_t big = 0u;
    uint64_t sum = bytes[0];
    for (uint32_t k = 1u; k < PLAT_BUCKETS; ++k) {
        sum += bytes[k];
        if (bytes[k] > bytes[big]) {
            big = k;
        }
    }
    uint32_t n = 0u;
    for (uint32_t k = 0u; k < PLAT_BUCKETS; ++k) {
        if (k != big && (double)bytes[k] * per_byte < PLAT_MIN_TILE_PX * 0.5) {
            bytes[big] += bytes[k];
            bytes[k] = 0u;
        }
    }
    for (uint32_t k = 0u; k < PLAT_BUCKETS; ++k) {
        if (bytes[k] > 0u) {
            PlatItem *g = &l->groups[p][n++];
            g->bytes = bytes[k];
            g->node = node;
            g->color_node = rep[k];
            g->platter = p;
            g->kind = PLAT_ITEM_GROUP;
        }
    }
    qsort(l->groups[p], n, sizeof(l->groups[p][0]), plat_cmp_items);
    l->group_count[p] = n;
    return sum;
}

/*
 * Lay out the children of one folder. Large files and folders get their own block.
 * Everything smaller is collected per period. Only the split by color inside such a
 * block depends on the lens, so changing the lens never moves a file or a folder.
 */
static void plat_layout_folder(PlatLayout *l, const PlatWork *w) {
    const DwTree *tree = l->tree;
    uint64_t bytes = dw_tree_subtree_alloc(tree, w->node);
    if (bytes == 0u) {
        return;
    }
    double px = (w->box.u1 - w->box.u0) * (w->box.v1 - w->box.v0) * l->px_total;
    double per_byte = px / (double)bytes;
    uint64_t rest[DW_PLATTER_COUNT];
    dw_platters_split(tree, w->node, rest);
    uint64_t group[DW_PLATTER_COUNT][PLAT_BUCKETS] = { { 0u } };
    DwNodeId rep[DW_PLATTER_COUNT][PLAT_BUCKETS];
    memset(rep, 0xFF, sizeof(rep));

    uint32_t n = 0u;
    uint32_t own_blocks = 0u;
    uint32_t seen = 0u;
    for (DwNodeId c = dw_tree_first_child(tree, w->node); c != DW_NODE_NONE; c = dw_tree_next_sibling(tree, c)) {
        /* Children are sorted by size, and folders with a column of their own come before smaller ones */
        double area = (double)dw_tree_subtree_alloc(tree, c) * per_byte;
        bool room = n + 2u * DW_PLATTER_COUNT < PLAT_MAX_ITEMS;
        if ((area < PLAT_MIN_TILE_PX || !room) && seen++ >= PLAT_REST_SCAN_MAX) {
            break;
        }
        uint64_t split[DW_PLATTER_COUNT];
        dw_platters_split(tree, c, split);
        bool is_dir = (dw_tree_flags(tree, c) & DW_FLAG_DIR) != 0u;
        if (room && area >= (is_dir ? PLAT_MIN_COLUMN_PX : PLAT_MIN_TILE_PX)) {
            PlatItem *it = &l->items[n++];
            it->bytes = dw_tree_subtree_alloc(tree, c);
            it->node = c;
            it->color_node = c;
            it->platter = plat_file_platter(tree, c);
            it->kind = PLAT_ITEM_NODE;
            for (uint32_t p = 0u; p < DW_PLATTER_COUNT; ++p) {
                rest[p] -= (split[p] < rest[p]) ? split[p] : rest[p];
            }
            continue;
        }
        uint32_t k = plat_bucket(l, c);
        for (uint32_t p = 0u; p < DW_PLATTER_COUNT; ++p) {
            uint64_t take = (split[p] < rest[p]) ? split[p] : rest[p];
            if (take == 0u) {
                continue;
            }
            rest[p] -= take;
            if (room && (double)take * per_byte >= PLAT_MIN_TILE_PX) {
                PlatItem *it = &l->items[n++];
                it->bytes = take;
                it->node = c;
                it->color_node = c;
                it->platter = p;
                it->kind = PLAT_ITEM_PART;
                continue;
            }
            group[p][k] += take;
            if (rep[p][k] == DW_NODE_NONE) {
                rep[p][k] = c;
            }
        }
    }
    uint32_t own = plat_bucket(l, w->node);
    for (uint32_t p = 0u; p < DW_PLATTER_COUNT; ++p) {
        if (rest[p] > 0u) {
            group[p][own] += rest[p];
            if (rep[p][own] == DW_NODE_NONE) {
                rep[p][own] = w->node;
            }
        }
        uint64_t sum = plat_make_groups(l, w->node, p, per_byte, group[p], rep[p]);
        if (sum > 0u) {
            PlatItem *it = &l->items[n++];
            it->bytes = sum;
            it->node = w->node;
            it->color_node = w->node;
            it->platter = p;
            it->kind = PLAT_ITEM_REST;
        }
    }
    if (w->depth > 0u) {
        plat_place_by_period(l, w, 0u, n);
        return;
    }

    /* In the open folder, large items are ordered by size and one block collects the others */
    uint64_t small = 0u;
    for (uint32_t i = 0u; i < n; ++i) {
        if (l->items[i].kind == PLAT_ITEM_NODE) {
            PlatItem it = l->items[i];
            l->items[i] = l->items[own_blocks];
            l->items[own_blocks++] = it;
        } else {
            small += l->items[i].bytes;
        }
    }
    l->small.first = own_blocks + 1u;
    l->small.count = n - own_blocks;
    memmove(&l->items[l->small.first], &l->items[own_blocks], l->small.count * sizeof(l->items[0]));
    uint32_t blocks = own_blocks;
    if (small > 0u) {
        PlatItem *it = &l->items[blocks++];
        it->bytes = small;
        it->node = w->node;
        it->color_node = w->node;
        it->platter = 0u;
        it->kind = PLAT_ITEM_SMALL;
    }
    qsort(l->items, blocks, sizeof(l->items[0]), plat_cmp_items);
    plat_squarify(l, w->box, l->items, blocks, w);
}

/* ============================================================================
 * 4. Maps Built From The Layout
 * ============================================================================ */

typedef struct PlatMapJob {
    DwPlatterScene *scene;
    uint32_t *strip;
} PlatMapJob;

static void plat_strip_job(void *raw, uint32_t begin, uint32_t end) {
    PlatMapJob *job = (PlatMapJob *)raw;
    const DwPlatterScene *s = job->scene;
    const float hub2 = DW_PLATTER_HUB_R * DW_PLATTER_HUB_R;
    const float to_v = (float)PLAT_STRIP_H / (1.0f - hub2);
    for (uint32_t i = begin; i < end; ++i) {
        const DwPlatterTile *t = &s->tiles[i];
        uint32_t x0 = (uint32_t)(plat_clamp(t->at.u0, 0.0f, 1.0f) * (float)PLAT_STRIP_W + 0.5f);
        uint32_t x1 = (uint32_t)(plat_clamp(t->at.u1, 0.0f, 1.0f) * (float)PLAT_STRIP_W + 0.5f);
        uint32_t y0 = (uint32_t)(plat_clamp((t->at.r0 * t->at.r0 - hub2) * to_v, 0.0f, (float)PLAT_STRIP_H) + 0.5f);
        uint32_t y1 = (uint32_t)(plat_clamp((t->at.r1 * t->at.r1 - hub2) * to_v, 0.0f, (float)PLAT_STRIP_H) + 0.5f);
        x0 = (x0 > PLAT_STRIP_W) ? PLAT_STRIP_W : x0;
        x1 = (x1 > PLAT_STRIP_W) ? PLAT_STRIP_W : x1;
        y0 = (y0 > PLAT_STRIP_H) ? PLAT_STRIP_H : y0;
        y1 = (y1 > PLAT_STRIP_H) ? PLAT_STRIP_H : y1;
        uint32_t value = i | (t->platter << PLAT_ID_BITS);
        for (uint32_t y = y0; y < y1; ++y) {
            uint32_t *row = job->strip + (size_t)y * PLAT_STRIP_W;
            for (uint32_t x = x0; x < x1; ++x) {
                row[x] = value;
            }
        }
    }
}

static void plat_map_job(void *raw, uint32_t begin, uint32_t end) {
    PlatMapJob *job = (PlatMapJob *)raw;
    DwPlatterScene *s = job->scene;
    const float hub2 = DW_PLATTER_HUB_R * DW_PLATTER_HUB_R;
    const float to_v = (float)PLAT_STRIP_H / (1.0f - hub2);
    const float step = 2.0f / (float)PLAT_MAP_DIM;
    for (uint32_t row = begin; row < end; ++row) {
        float y = ((float)row + 0.5f) * step - 1.0f;
        uint32_t *out = s->map + (size_t)row * PLAT_MAP_DIM;
        for (uint32_t col = 0u; col < PLAT_MAP_DIM; ++col) {
            float x = ((float)col + 0.5f) * step - 1.0f;
            float r2 = x * x + y * y;
            /* A little past both edges, so lookups right at a rim still find a tile */
            if (r2 < hub2 - 0.004f || r2 > 1.004f) {
                out[col] = UINT32_MAX;
                continue;
            }
            uint32_t sx = (uint32_t)(plat_turn(y, x) * (float)PLAT_STRIP_W);
            float fy = plat_clamp((r2 - hub2) * to_v, 0.0f, (float)PLAT_STRIP_H - 1.0f);
            sx = (sx >= PLAT_STRIP_W) ? PLAT_STRIP_W - 1u : sx;
            out[col] = job->strip[(size_t)(uint32_t)fy * PLAT_STRIP_W + sx];
        }
    }
}

static inline float *plat_occ_level(const DwPlatterScene *s, uint32_t platter, uint32_t level) {
    return s->occ + ((size_t)platter * PLAT_OCC_LEVELS + level) * PLAT_OCC_DIM * PLAT_OCC_DIM;
}

/* Blur radius of each coverage level, in platter radii */
static const float k_occ_radius[PLAT_OCC_LEVELS] = { 0.012f, 0.035f, 0.080f, 0.170f, 0.340f };

static void plat_box_blur(const float *src, float *dst, int radius, bool vertical) {
    const int n = (int)PLAT_OCC_DIM;
    const float inv = 1.0f / (float)(2 * radius + 1);
    for (int line = 0; line < n; ++line) {
        int stride = vertical ? n : 1;
        const float *in = vertical ? src + line : src + (size_t)line * (size_t)n;
        float *out = vertical ? dst + line : dst + (size_t)line * (size_t)n;
        float sum = 0.0f;
        for (int i = -radius; i <= radius; ++i) {
            sum += (i >= 0 && i < n) ? in[i * stride] : 0.0f;
        }
        for (int i = 0; i < n; ++i) {
            out[i * stride] = sum * inv;
            int add = i + radius + 1;
            int sub = i - radius;
            sum += (add < n) ? in[add * stride] : 0.0f;
            sum -= (sub >= 0) ? in[sub * stride] : 0.0f;
        }
    }
}

static void plat_occ_job(void *raw, uint32_t begin, uint32_t end) {
    DwPlatterScene *s = (DwPlatterScene *)raw;
    const float cell = 2.0f * PLAT_OCC_SPAN / (float)PLAT_OCC_DIM;
    float *tmp = (float *)malloc((size_t)PLAT_OCC_DIM * PLAT_OCC_DIM * sizeof(float));
    if (tmp == NULL) {
        return; /* Shadows stay off for this platter */
    }
    for (uint32_t p = begin; p < end; ++p) {
        float *base = plat_occ_level(s, p, 0u);
        const float to_map = (float)PLAT_MAP_DIM * 0.5f;
        for (uint32_t y = 0u; y < PLAT_OCC_DIM; ++y) {
            for (uint32_t x = 0u; x < PLAT_OCC_DIM; ++x) {
                uint32_t hits = 0u;
                for (uint32_t k = 0u; k < 16u; ++k) {
                    float fx = ((float)x + ((float)(k & 3u) + 0.5f) * 0.25f) * cell - PLAT_OCC_SPAN;
                    float fy = ((float)y + ((float)(k >> 2) + 0.5f) * 0.25f) * cell - PLAT_OCC_SPAN;
                    if (fx > -1.0f && fx < 1.0f && fy > -1.0f && fy < 1.0f) {
                        uint32_t mx = (uint32_t)((fx + 1.0f) * to_map);
                        uint32_t my = (uint32_t)((fy + 1.0f) * to_map);
                        if (mx >= PLAT_MAP_DIM) {
                            mx = PLAT_MAP_DIM - 1u;
                        }
                        if (my >= PLAT_MAP_DIM) {
                            my = PLAT_MAP_DIM - 1u;
                        }
                        uint32_t v = s->map[(size_t)my * PLAT_MAP_DIM + mx];
                        hits += (v != UINT32_MAX && (v >> PLAT_ID_BITS) == p) ? 1u : 0u;
                    }
                }
                base[(size_t)y * PLAT_OCC_DIM + x] = (float)hits / 16.0f;
            }
        }
        for (uint32_t level = 1u; level < PLAT_OCC_LEVELS; ++level) {
            const float *src = plat_occ_level(s, p, level - 1u);
            float *dst = plat_occ_level(s, p, level);
            int radius = (int)(k_occ_radius[level] / cell * 0.75f + 0.5f);
            radius = (radius < 1) ? 1 : radius;
            plat_box_blur(src, tmp, radius, false);
            plat_box_blur(tmp, dst, radius, true);
            plat_box_blur(dst, tmp, radius, false);
            plat_box_blur(tmp, dst, radius, true);
        }
    }
    free(tmp);
}

DwError dw_platters_layout(DwPlatterScene *scene,
                           const DwTree *tree,
                           DwNodeId root,
                           const DwCushionOptions *opts,
                           float radius_px) {
    if (scene == NULL || tree == NULL || opts == NULL || root >= tree->count) {
        return DW_ERR_INVALID_ARG;
    }
    if (!isfinite(radius_px) || radius_px <= 0.0f) {
        radius_px = 256.0f;
    }
    radius_px = plat_clamp(radius_px, 16.0f, 8192.0f);
    plat_init_tables();
    if (scene->pool == NULL) {
        scene->pool = plat_pool_create();
    }
    scene->tile_count = 0u;
    scene->region_count = 0u;
    scene->samples = 0u;
    memset(scene->mix_count, 0, sizeof(scene->mix_count));
    memset(scene->mix, 0, sizeof(scene->mix));
    scene->total_bytes = dw_tree_subtree_alloc(tree, root);
    dw_platters_split(tree, root, scene->platter_bytes);

    if (scene->map == NULL) {
        scene->map = (uint32_t *)dw_platform_alloc_pages(PLAT_MAP_BYTES);
        scene->map_dim = PLAT_MAP_DIM;
    }
    if (scene->occ == NULL) {
        scene->occ = (float *)dw_platform_alloc_pages(PLAT_OCC_BYTES);
    }
    if (scene->light == NULL) {
        scene->light = (float *)dw_platform_alloc_pages(PLAT_LIGHT_BYTES);
        scene->light_dim = PLAT_LIGHT_DIM;
    }
    PlatLayout l;
    memset(&l, 0, sizeof(l));
    l.scene = scene;
    l.tree = tree;
    l.opts = *opts;
    l.opts.age_window = DW_AGE_ALL; /* The platters are the age windows, see age_limit */
    uint32_t aw = (uint32_t)opts->age_window;
    l.age_limit = (aw == (uint32_t)DW_AGE_ALL || aw > DW_PLATTER_COUNT) ? (DW_PLATTER_COUNT - 1u) : (aw - 1u);
    l.px_total = (double)PLAT_PI * (double)radius_px * (double)radius_px *
                 (1.0 - (double)DW_PLATTER_HUB_R * (double)DW_PLATTER_HUB_R);
    l.items = (PlatItem *)malloc(PLAT_MAX_ITEMS * sizeof(PlatItem));
    uint32_t *strip = (uint32_t *)dw_platform_alloc_pages(PLAT_STRIP_BYTES);
    if (scene->map == NULL || scene->occ == NULL || scene->light == NULL || l.items == NULL || strip == NULL) {
        free(l.items);
        dw_platform_free_pages(strip, PLAT_STRIP_BYTES);
        return DW_ERR_OOM;
    }

    PlatBox full = { 0.0, 1.0, 0.0, 1.0 };
    plat_push(&l, &full, root, 0u, 0u, 0u);
    while (l.stack_count > 0u && !l.failed) {
        PlatWork w = l.stack[--l.stack_count];
        plat_layout_folder(&l, &w);
    }
    free(l.stack);
    free(l.items);

    memset(strip, 0xFF, (size_t)PLAT_STRIP_W * PLAT_STRIP_H * sizeof(uint32_t));
    PlatMapJob job = { scene, strip };
    plat_parallel(scene->pool, scene->tile_count, 256u, plat_strip_job, &job);
    plat_parallel(scene->pool, PLAT_MAP_DIM, 32u, plat_map_job, &job);
    dw_platform_free_pages(strip, PLAT_STRIP_BYTES);
    plat_parallel(scene->pool, DW_PLATTER_COUNT, 1u, plat_occ_job, scene);
    return l.failed ? DW_ERR_OOM : DW_OK;
}

/* ============================================================================
 * 5. Camera
 * ============================================================================ */

/*
 * The renderer works in view space: the camera always looks along +y and the
 * stack turns under it. Lights belong to the studio, so highlights stay in place
 * while the disk turns, the way they do on a real spinning platter.
 */
void dw_platters_project(const DwPlatterProjection *proj, float u, float r, float z, float *out_x, float *out_y) {
    if (proj == NULL) {
        if (out_x != NULL) {
            *out_x = 0.0f;
        }
        if (out_y != NULL) {
            *out_y = 0.0f;
        }
        return;
    }
    float cx = isfinite(proj->cx) ? proj->cx : 0.0f;
    float cy = isfinite(proj->cy) ? proj->cy : 0.0f;
    if (!isfinite(u) || !isfinite(r) || !isfinite(z) ||
        !isfinite(proj->cos_a) || !isfinite(proj->sin_a) ||
        !isfinite(proj->cos_e) || !isfinite(proj->sin_e) ||
        !isfinite(proj->eye_y) || !isfinite(proj->eye_z) ||
        !isfinite(proj->focal)) {
        if (out_x != NULL) {
            *out_x = cx;
        }
        if (out_y != NULL) {
            *out_y = cy;
        }
        return;
    }
    float a = u * PLAT_TAU;
    float dx = cosf(a) * r;
    float dy = sinf(a) * r;
    float x = dx * proj->cos_a - dy * proj->sin_a;
    float y = dx * proj->sin_a + dy * proj->cos_a;
    float ry = y - proj->eye_y;
    float rz = z - proj->eye_z;
    float depth = ry * proj->cos_e - rz * proj->sin_e;
    float up = ry * proj->sin_e + rz * proj->cos_e;
    if (!(depth >= 0.05f)) {
        depth = 0.05f;
    }
    float px = cx + proj->focal * x / depth;
    float py = cy - proj->focal * up / depth;
    if (out_x != NULL) {
        *out_x = isfinite(px) ? px : cx;
    }
    if (out_y != NULL) {
        *out_y = isfinite(py) ? py : cy;
    }
}

static DwPlatterView plat_sanitize_view(const DwPlatterView *src) {
    DwPlatterView v;
    memset(&v, 0, sizeof(v));
    if (src == NULL) {
        v.cam.elevation = 0.55f;
        v.cam.zoom = 1.0f;
        for (uint32_t k = 0u; k < DW_PLATTER_COUNT; ++k) {
            v.visible[k] = 1.0f;
        }
        return v;
    }
    v.cam.azimuth = isfinite(src->cam.azimuth) ? fmodf(src->cam.azimuth, PLAT_TAU) : 0.0f;
    if (!isfinite(v.cam.azimuth)) {
        v.cam.azimuth = 0.0f;
    }
    v.cam.elevation = isfinite(src->cam.elevation)
                          ? plat_clamp(src->cam.elevation, 0.0f, PLAT_PI * 0.5f)
                          : 0.55f;
    v.cam.gap = isfinite(src->cam.gap) ? plat_clamp(src->cam.gap, 0.0f, 4.0f) : 0.0f;
    v.cam.zoom = isfinite(src->cam.zoom) ? plat_clamp(src->cam.zoom, 0.05f, 64.0f) : 1.0f;
    v.cam.pan_x = isfinite(src->cam.pan_x) ? plat_clamp(src->cam.pan_x, -16.0f, 16.0f) : 0.0f;
    v.cam.pan_y = isfinite(src->cam.pan_y) ? plat_clamp(src->cam.pan_y, -16.0f, 16.0f) : 0.0f;
    v.inset_l = isfinite(src->inset_l) ? plat_clamp(src->inset_l, 0.0f, 8192.0f) : 0.0f;
    v.inset_t = isfinite(src->inset_t) ? plat_clamp(src->inset_t, 0.0f, 8192.0f) : 0.0f;
    v.inset_r = isfinite(src->inset_r) ? plat_clamp(src->inset_r, 0.0f, 8192.0f) : 0.0f;
    v.inset_b = isfinite(src->inset_b) ? plat_clamp(src->inset_b, 0.0f, 8192.0f) : 0.0f;
    v.focus_amount = isfinite(src->focus_amount) ? plat_clamp(src->focus_amount, 0.0f, 1.0f) : 0.0f;
    if (isfinite(src->focus.u0) && isfinite(src->focus.u1) &&
        isfinite(src->focus.r0) && isfinite(src->focus.r1) &&
        src->focus.u1 > src->focus.u0 && src->focus.r1 > src->focus.r0) {
        v.focus = src->focus;
    } else {
        v.focus_amount = 0.0f;
    }
    for (uint32_t k = 0u; k < DW_PLATTER_COUNT; ++k) {
        v.visible[k] = isfinite(src->visible[k]) ? plat_clamp(src->visible[k], 0.0f, 1.0f) : 0.0f;
        v.active[k] = isfinite(src->active[k]) ? plat_clamp(src->active[k], 0.0f, 1.0f) : 0.0f;
    }
    v.backdrop_rgba = src->backdrop_rgba;
    return v;
}

static float plat_floor_z(const DwPlatterProjection *p, float gap) {
    return p->z_bot[DW_PLATTER_COUNT - 1u] - 0.05f - 0.35f * gap;
}

static float plat_cap_z(const DwPlatterProjection *p, float gap) {
    return p->z_top[0] + fminf(0.012f + gap * 0.20f, 0.07f);
}

static void plat_setup_projection(DwPlatterProjection *p, const DwPlatterView *view, uint32_t w, uint32_t h) {
    const DwPlatterCamera *cam = &view->cam;
    p->sin_a = sinf(cam->azimuth);
    p->cos_a = cosf(cam->azimuth);
    p->sin_e = sinf(cam->elevation);
    p->cos_e = cosf(cam->elevation);
    float half = 0.5f * (float)(DW_PLATTER_COUNT - 1u);
    for (uint32_t k = 0u; k < DW_PLATTER_COUNT; ++k) {
        p->z_top[k] = (half - (float)k) * cam->gap + PLAT_THICKNESS * 0.5f;
        p->z_bot[k] = p->z_top[k] - PLAT_THICKNESS;
    }
    p->eye_y = -PLAT_EYE_DIST * p->cos_e;
    p->eye_z = PLAT_EYE_DIST * p->sin_e;

    /* Fit both outer platters and the spindle top cap into the area that labels leave free */
    p->focal = 1.0f;
    p->cx = 0.0f;
    p->cy = 0.0f;
    float x1 = 0.0f;
    float y0 = 1e9f;
    float y1 = -1e9f;
    for (uint32_t i = 0u; i < 48u; ++i) {
        float u = (float)i / 48.0f - cam->azimuth / PLAT_TAU;
        for (uint32_t k = 0u; k < DW_PLATTER_COUNT; k += DW_PLATTER_COUNT - 1u) {
            float x, y;
            dw_platters_project(p, u, 1.0f, (k == 0u) ? p->z_top[k] : p->z_bot[k], &x, &y);
            x1 = (fabsf(x) > x1) ? fabsf(x) : x1;
            y0 = (y < y0) ? y : y0;
            y1 = (y > y1) ? y : y1;
        }
    }
    float cap_z = plat_cap_z(p, cam->gap);
    for (uint32_t i = 0u; i < 4u; ++i) {
        float x, y;
        dw_platters_project(p, (float)i * 0.25f, PLAT_SHAFT_R, cap_z, &x, &y);
        x1 = (fabsf(x) > x1) ? fabsf(x) : x1;
        y0 = (y < y0) ? y : y0;
        y1 = (y > y1) ? y : y1;
    }
    float room_w = (float)w - view->inset_l - view->inset_r;
    float room_h = (float)h - view->inset_t - view->inset_b;
    room_w = (room_w < 32.0f) ? 32.0f : room_w;
    room_h = (room_h < 32.0f) ? 32.0f : room_h;
    float span_x = (isfinite(x1) && x1 > 1e-4f) ? (2.0f * x1) : 1.0f;
    float span_y = (isfinite(y0) && isfinite(y1) && (y1 - y0) > 1e-4f) ? (y1 - y0) : 1.0f;
    float fit = fminf(room_w / span_x, room_h / span_y);
    float focal = fit * cam->zoom;
    p->focal = (isfinite(focal) && focal >= 1.0f) ? focal : 1.0f;
    float y_mid = (isfinite(y0) && isfinite(y1) && y1 >= y0) ? (y0 + y1) * 0.5f : 0.0f;
    p->cx = view->inset_l + room_w * 0.5f + cam->pan_x * (float)h;
    p->cy = view->inset_t + room_h * 0.5f - y_mid * p->focal + cam->pan_y * (float)h;
}

/* ============================================================================
 * 6. Light
 * ============================================================================ */

/* A large soft key light behind the stack on the left, a weak fill at the camera */
static const float k_key[3] = { -0.5060f, 0.3220f, 0.8000f };
static const float k_fill[3] = { 0.4350f, -0.6530f, 0.6200f };
static const float k_key_rgb[3] = { 1.00f, 0.975f, 0.94f };
static const float k_sky_rgb[3] = { 0.94f, 0.97f, 1.00f };

static float plat_occ_sample(const DwPlatterScene *s, uint32_t platter, float x, float y, float radius) {
    if (s == NULL || s->occ == NULL || platter >= DW_PLATTER_COUNT || !isfinite(x) || !isfinite(y)) {
        return 0.0f;
    }
    float level = 0.0f;
    if (isfinite(radius) && radius > k_occ_radius[0]) {
        uint32_t i = 0u;
        while (i + 2u < PLAT_OCC_LEVELS && radius > k_occ_radius[i + 1u]) {
            ++i;
        }
        level = (float)i + plat_clamp((radius - k_occ_radius[i]) / (k_occ_radius[i + 1u] - k_occ_radius[i]), 0.0f, 1.0f);
    } else if (!isfinite(radius) && radius > 0.0f) {
        level = (float)(PLAT_OCC_LEVELS - 1u);
    }
    float fx = (x + PLAT_OCC_SPAN) * ((float)PLAT_OCC_DIM / (2.0f * PLAT_OCC_SPAN)) - 0.5f;
    float fy = (y + PLAT_OCC_SPAN) * ((float)PLAT_OCC_DIM / (2.0f * PLAT_OCC_SPAN)) - 0.5f;
    if (!(fx >= 0.0f && fy >= 0.0f && fx < (float)(PLAT_OCC_DIM - 1u) && fy < (float)(PLAT_OCC_DIM - 1u))) {
        return 0.0f;
    }
    uint32_t ix = (uint32_t)fx;
    uint32_t iy = (uint32_t)fy;
    float tx = fx - (float)ix;
    float ty = fy - (float)iy;
    float clamped_level = plat_clamp(level, 0.0f, (float)(PLAT_OCC_LEVELS - 1u));
    uint32_t l0 = (uint32_t)clamped_level;
    uint32_t l1 = (l0 + 1u < PLAT_OCC_LEVELS) ? l0 + 1u : l0;
    float tl = clamped_level - (float)l0;
    size_t at = (size_t)iy * PLAT_OCC_DIM + ix;
    const float *a = plat_occ_level(s, platter, l0) + at;
    const float *b = plat_occ_level(s, platter, l1) + at;
    float va = (a[0] * (1.0f - tx) + a[1] * tx) * (1.0f - ty) +
               (a[PLAT_OCC_DIM] * (1.0f - tx) + a[PLAT_OCC_DIM + 1u] * tx) * ty;
    float vb = (b[0] * (1.0f - tx) + b[1] * tx) * (1.0f - ty) +
               (b[PLAT_OCC_DIM] * (1.0f - tx) + b[PLAT_OCC_DIM + 1u] * tx) * ty;
    return va + (vb - va) * tl;
}

typedef struct PlatFrame {
    DwPlatterScene *scene;
    const DwPlatterView *view;
    DwPlatterProjection p;
    float inv_focal;
    float half_vec[3];
    float floor_z;
    float cap_z;
    float glass;           /* Empty platters fade out as the stack closes */
    float backdrop[3];
    float jitter_x;
    float jitter_y;
    uint32_t sample;       /* Index of the sample being added */
    float weight;          /* 1 / samples after this one */
    bool last;             /* Write pixels after this sample */
} PlatFrame;

/* Shadows of the platters above, stored per platter in view space. */
static void plat_light_job(void *raw, uint32_t begin, uint32_t end) {
    PlatFrame *f = (PlatFrame *)raw;
    DwPlatterScene *s = f->scene;
    const float step = 2.0f * PLAT_LIGHT_SPAN / (float)(PLAT_LIGHT_DIM - 1u);
    for (uint32_t job = begin; job < end; ++job) {
        uint32_t k = job / PLAT_LIGHT_DIM;
        uint32_t row = job % PLAT_LIGHT_DIM;
        float *out = s->light + (size_t)job * PLAT_LIGHT_DIM * 2u;
        float y = (float)row * step - PLAT_LIGHT_SPAN;
        for (uint32_t col = 0u; col < PLAT_LIGHT_DIM; ++col) {
            float x = (float)col * step - PLAT_LIGHT_SPAN;
            float key = 1.0f;
            float sky = 1.0f;
            if (x * x + y * y < 1.08f) {
                for (uint32_t j = 0u; j < k; ++j) {
                    float dz = f->p.z_bot[j] - f->p.z_top[k];
                    if (dz <= 0.001f || f->view->visible[j] < 0.02f) {
                        continue;
                    }
                    float hx = x + k_key[0] / k_key[2] * dz;
                    float hy = y + k_key[1] / k_key[2] * dz;
                    float cx = hx * f->p.cos_a + hy * f->p.sin_a;
                    float cy = hy * f->p.cos_a - hx * f->p.sin_a;
                    key *= 1.0f - 0.86f * f->view->visible[j] * plat_occ_sample(s, j, cx, cy, dz * 0.22f);
                    float ax = x * f->p.cos_a + y * f->p.sin_a;
                    float ay = y * f->p.cos_a - x * f->p.sin_a;
                    float reach = 0.62f / (1.0f + dz * 1.6f);
                    sky *= 1.0f - reach * f->view->visible[j] * plat_occ_sample(s, j, ax, ay, dz * 0.75f);
                }
            }
            out[col * 2u] = key;
            out[col * 2u + 1u] = sky;
        }
    }
}

static inline void plat_light_at(const DwPlatterScene *s, uint32_t k, float x, float y, float *key, float *sky) {
    if (s == NULL || s->light == NULL || k >= DW_PLATTER_COUNT || !isfinite(x) || !isfinite(y)) {
        *key = 1.0f;
        *sky = 1.0f;
        return;
    }
    const float scale = (float)(PLAT_LIGHT_DIM - 1u) / (2.0f * PLAT_LIGHT_SPAN);
    float fx = plat_clamp((x + PLAT_LIGHT_SPAN) * scale, 0.0f, (float)(PLAT_LIGHT_DIM - 2u));
    float fy = plat_clamp((y + PLAT_LIGHT_SPAN) * scale, 0.0f, (float)(PLAT_LIGHT_DIM - 2u));
    uint32_t ix = (uint32_t)fx;
    uint32_t iy = (uint32_t)fy;
    float tx = fx - (float)ix;
    float ty = fy - (float)iy;
    const float *a = s->light + (((size_t)k * PLAT_LIGHT_DIM + iy) * PLAT_LIGHT_DIM + ix) * 2u;
    const float *b = a + PLAT_LIGHT_DIM * 2u;
    float w00 = (1.0f - tx) * (1.0f - ty);
    float w10 = tx * (1.0f - ty);
    float w01 = (1.0f - tx) * ty;
    float w11 = tx * ty;
    *key = a[0] * w00 + a[2] * w10 + b[0] * w01 + b[2] * w11;
    *sky = a[1] * w00 + a[3] * w10 + b[1] * w01 + b[3] * w11;
}

/* ============================================================================
 * 7. Ray Casting
 * ============================================================================ */

static inline uint32_t plat_map_at(const DwPlatterScene *s, float x, float y) {
    const float scale = (float)PLAT_MAP_DIM * 0.5f;
    float fx = (x + 1.0f) * scale;
    float fy = (y + 1.0f) * scale;
    if (!(fx >= 0.0f && fy >= 0.0f && fx < (float)PLAT_MAP_DIM && fy < (float)PLAT_MAP_DIM)) {
        return UINT32_MAX;
    }
    return s->map[(size_t)(uint32_t)fy * PLAT_MAP_DIM + (uint32_t)fx];
}

static inline bool plat_tile_has(const DwPlatterTile *t, float u, float r) {
    return u >= t->at.u0 && u < t->at.u1 && r >= t->at.r0 && r < t->at.r1;
}

/*
 * Tile at a point of the map. Texels are coarser than pixels when zoomed in, so a
 * point near a border is settled with the exact block edges of the tiles around it.
 */
static uint32_t plat_map_exact(const DwPlatterScene *s, float x, float y, float *out_u, float *out_r) {
    if (s == NULL || s->map == NULL || s->tiles == NULL || !isfinite(x) || !isfinite(y)) {
        return UINT32_MAX;
    }
    float r = sqrtf(x * x + y * y);
    if (!(r >= DW_PLATTER_HUB_R && r <= 1.0f)) {
        return UINT32_MAX;
    }
    float u = plat_turn(y, x);
    *out_u = u;
    *out_r = r;
    uint32_t v = plat_map_at(s, x, y);
    if (v != UINT32_MAX && (v & PLAT_ID_MASK) >= s->tile_count) {
        v = UINT32_MAX;
    }
    if (v == UINT32_MAX || plat_tile_has(&s->tiles[v & PLAT_ID_MASK], u, r)) {
        return v;
    }
    const float d = 2.0f / (float)PLAT_MAP_DIM;
    const float ox[4] = { d, -d, 0.0f, 0.0f };
    const float oy[4] = { 0.0f, 0.0f, d, -d };
    for (int i = 0; i < 4; ++i) {
        uint32_t w = plat_map_at(s, x + ox[i], y + oy[i]);
        if (w != UINT32_MAX && w != v && (w & PLAT_ID_MASK) < s->tile_count &&
            plat_tile_has(&s->tiles[w & PLAT_ID_MASK], u, r)) {
            return w;
        }
    }
    return v;
}

static inline float plat_rect_edge(const DwPlatterRect *a, float u, float r) {
    float arc = PLAT_TAU * r;
    float du = fminf(u - a->u0, a->u1 - u) * arc;
    float dr = fminf(r - a->r0, a->r1 - r);
    if (a->u1 - a->u0 > 0.9999f) {
        return dr; /* A full ring has no side edges */
    }
    return fminf(du, dr);
}

static inline bool plat_rect_has(const DwPlatterRect *a, float u, float r) {
    return u >= a->u0 && u < a->u1 && r >= a->r0 && r <= a->r1;
}

/* Highlight of turned metal: brushed along circles, so it forms two cones from the axis. */
static inline float plat_sheen(const PlatFrame *f, float tx, float ty) {
    float th = tx * f->half_vec[0] + ty * f->half_vec[1];
    float s = 1.0f - th * th * 2.6f;
    return (s > 0.0f) ? plat_pow16(s) : 0.0f;
}

static void plat_shade_top(const PlatFrame *f, const DwPlatterTile *t, uint32_t k, float x, float y,
                           float u, float r, float pw, bool from_below, float out[3]) {
    const DwPlatterScene *s = f->scene;
    float safe_pw = (pw > 1e-6f) ? pw : 1e-6f;
    float safe_r = (r > 1e-6f) ? r : 1e-6f;
    float arc = PLAT_TAU * safe_r;
    float du = t->at.u1 - t->at.u0;
    float wu = du * arc;
    float wr = t->at.r1 - t->at.r0;
    float su = (du > 1e-7f) ? (2.0f * (u - t->at.u0) / du - 1.0f) : 0.0f;
    float sr = (wr > 1e-7f) ? (2.0f * (r - t->at.r0) / wr - 1.0f) : 0.0f;
    float small = fminf(wu, wr);

    /* A flat face with rounded edges. The relief fades on tiles only a few pixels wide. */
    float relief = 0.34f * plat_clamp(small / (9.0f * safe_pw), 0.0f, 1.0f);
    float nu = relief * su * su * su;
    float nr = relief * sr * sr * sr;
    const DwPlatterRect *top = (s->regions != NULL && t->top < s->region_count) ? &s->regions[t->top].at : &t->at;
    const DwPlatterRect *sub = (s->regions != NULL && t->sub < s->region_count) ? &s->regions[t->sub].at : &t->at;
    float top_du = top->u1 - top->u0;
    float top_dr = top->r1 - top->r0;
    float gu = (top_du > 1e-7f) ? (2.0f * (u - top->u0) / top_du - 1.0f) : 0.0f;
    float gr = (top_dr > 1e-7f) ? (2.0f * (r - top->r0) / top_dr - 1.0f) : 0.0f;
    nu += 0.10f * gu * gu * gu;
    nr += 0.10f * gr * gr * gr;

    float inv_r = 1.0f / safe_r;
    float rx = x * inv_r;
    float ry = y * inv_r;
    float nx = nr * rx - nu * ry;
    float ny = nr * ry + nu * rx;
    float inv_n = 1.0f / sqrtf(nx * nx + ny * ny + 1.0f);
    nx *= inv_n;
    ny *= inv_n;
    float nz = inv_n;

    float key, sky;
    plat_light_at(s, k, x, y, &key, &sky);
    float ndl = nx * k_key[0] + ny * k_key[1] + nz * k_key[2];
    float ndf = nx * k_fill[0] + ny * k_fill[1] + nz * k_fill[2];
    float ndh = nx * f->half_vec[0] + ny * f->half_vec[1] + nz * f->half_vec[2];
    ndl = (ndl > 0.0f) ? ndl : 0.0f;
    ndf = (ndf > 0.0f) ? ndf : 0.0f;
    ndh = (ndh > 0.0f) ? ndh : 0.0f;
    float diffuse = (from_below ? 0.60f : 0.96f) * ndl * key;
    float ambient = ((from_below ? 0.30f : 0.24f) + (from_below ? 0.16f : 0.10f) * ndf) * sky;
    float gloss = plat_pow16(ndh);
    float spec = (from_below ? 0.45f : 1.0f) *
                 (0.055f * gloss * gloss * gloss + 0.085f * plat_sheen(f, -ry, rx)) *
                 (0.15f + 0.85f * key);

    /* Seams: a hairline between files, a wider dark channel between folders */
    float seam = 1.0f;
    float edge = plat_rect_edge(&t->at, u, r);
    float fade = plat_clamp(small / (5.0f * safe_pw) - 0.4f, 0.0f, 1.0f);
    seam -= 0.42f * fade * (1.0f - plat_smooth(0.2f * safe_pw, 1.1f * safe_pw, edge));
    if (t->sub != t->top) {
        float half = fmaxf(0.0013f, 0.75f * safe_pw);
        seam *= 0.45f + 0.55f * plat_smooth(half * 0.5f, half * 1.5f, plat_rect_edge(sub, u, r));
    }
    float half_top = fmaxf(0.0030f, 1.0f * safe_pw);
    seam *= 0.16f + 0.84f * plat_smooth(half_top * 0.6f, half_top * 1.35f, plat_rect_edge(top, u, r));

    for (int c = 0; c < 3; ++c) {
        out[c] = (t->lin[c] * (diffuse * k_key_rgb[c] + ambient * k_sky_rgb[c]) + spec) * seam;
    }
}

static void plat_shade_wall(const PlatFrame *f, const DwPlatterTile *t, uint32_t k, float x, float y,
                            float u, float r, float depth, float out[3]) {
    /* The wall belongs to whichever block edge is closest */
    float safe_r = (r > 1e-6f) ? r : 1e-6f;
    float arc = PLAT_TAU * safe_r;
    float d[4] = { (u - t->at.u0) * arc, (t->at.u1 - u) * arc, r - t->at.r0, t->at.r1 - r };
    int side = 0;
    for (int i = 1; i < 4; ++i) {
        if (d[i] < d[side]) {
            side = i;
        }
    }
    float inv_r = 1.0f / safe_r;
    float rx = x * inv_r;
    float ry = y * inv_r;
    float nx = (side == 0) ? ry : (side == 1) ? -ry : (side == 2) ? -rx : rx;
    float ny = (side == 0) ? -rx : (side == 1) ? rx : (side == 2) ? -ry : ry;
    float key, sky;
    plat_light_at(f->scene, k, x, y, &key, &sky);
    float ndl = fmaxf(nx * k_key[0] + ny * k_key[1], 0.0f);
    float ndf = fmaxf(nx * k_fill[0] + ny * k_fill[1], 0.0f);
    float lit = (0.11f + 0.30f * ndf) * sky + 0.62f * ndl * key;
    /* A machined edge catches light right under the top face */
    float lip = 1.0f - plat_smooth(0.0f, 0.22f, depth);
    lit = lit * (1.0f - 0.35f * depth) + 0.22f * lip * (0.35f + 0.65f * key);
    for (int c = 0; c < 3; ++c) {
        out[c] = t->lin[c] * lit + 0.018f * lip * key;
    }
}

/* Everything outside the selected block loses most of its light and color. */
static inline void plat_recede(float col[3], float amount) {
    float gray = 0.2126f * col[0] + 0.7152f * col[1] + 0.0722f * col[2];
    for (int c = 0; c < 3; ++c) {
        float quiet = (gray + 0.30f * (col[c] - gray)) * 0.20f;
        col[c] += (quiet - col[c]) * amount;
    }
}

static void plat_shade_backdrop(const PlatFrame *f, float px, float py, float x, float y, bool on_floor, float out[3]) {
    float nx = 2.0f * px / (float)f->scene->frame_w - 1.0f;
    float ny = 2.0f * py / (float)f->scene->frame_h - 1.0f;
    float nx2 = nx * nx;
    float ny2 = ny * ny;
    float window = fmaxf(0.0f, 1.0f - nx2 * nx2) * fmaxf(0.0f, 1.0f - ny2 * ny2);
    float light = 1.0f;
    if (on_floor) {
        float r2 = x * x + y * y;
        float pool = 1.45f / (1.0f + 0.55f * r2 * r2);
        light += pool * window;
        float shadow = 0.0f;
        float dz = f->p.z_bot[DW_PLATTER_COUNT - 1u] - f->floor_z;
        float hx = x + k_key[0] / k_key[2] * dz;
        float hy = y + k_key[1] / k_key[2] * dz;
        float cx = hx * f->p.cos_a + hy * f->p.sin_a;
        float cy = hy * f->p.cos_a - hx * f->p.sin_a;
        for (uint32_t k = 0u; k < DW_PLATTER_COUNT; ++k) {
            shadow += f->view->visible[k] * plat_occ_sample(f->scene, k, cx, cy, 0.10f + dz * 0.5f);
        }
        light *= 1.0f - 0.72f * window * plat_clamp(shadow, 0.0f, 1.0f);
    }
    for (int c = 0; c < 3; ++c) {
        out[c] = f->backdrop[c] * light;
    }
}

static void plat_shade_steel(const PlatFrame *f, float nx, float ny, float nz, float key, float sky, float out[3]) {
    float ndl = fmaxf(nx * k_key[0] + ny * k_key[1] + nz * k_key[2], 0.0f);
    float ndf = fmaxf(nx * k_fill[0] + ny * k_fill[1] + nz * k_fill[2], 0.0f);
    float hh = sqrtf(f->half_vec[0] * f->half_vec[0] + f->half_vec[1] * f->half_vec[1]) + 1e-4f;
    float glint = (nz > 0.9f) ? 0.0f : fmaxf((nx * f->half_vec[0] + ny * f->half_vec[1]) / hh, 0.0f);
    float base = 0.17f * (0.35f * sky + 1.0f * ndl * key + 0.30f * ndf) + 0.30f * plat_pow16(glint) * key;
    out[0] = base * 0.98f;
    out[1] = base;
    out[2] = base * 1.03f;
}

/*
 * Pixel size along the radius. Tilting the stack squeezes its front and back, and
 * without this a rim would be drawn much thinner there than at the sides.
 */
static inline float plat_radial_px(float ray_sin, float x, float y, float radius, float pw) {
    float nx = x / radius;
    float ny = y / radius * ray_sin;
    return pw / fmaxf(sqrtf(nx * nx + ny * ny), 0.12f);
}

/* Lit rim of a highlighted platter: a crisp line, a short glow outside it, and a finer inner ring. */
static float plat_rim_light(float radius, float pr) {
    float line = 1.0f - plat_smooth(0.9f * pr, 2.1f * pr, fabsf(radius - 0.998f));
    float out = (radius - 0.998f) / (5.0f * pr);
    float glow = (out > 0.0f && out < 5.0f) ? 0.30f * expf(-out * 1.3f) : 0.0f;
    float inner = 0.50f * (1.0f - plat_smooth(0.6f * pr, 1.6f * pr, fabsf(radius - DW_PLATTER_HUB_R - 0.002f)));
    return fmaxf(fmaxf(line, glow), inner);
}

/* Trace one view ray through the stack, front to back (both downward and upward rays). */
static void plat_trace(const PlatFrame *f, float px, float py, float out[3], uint32_t *pick) {
    const DwPlatterScene *s = f->scene;
    const DwPlatterView *view = f->view;
    const float hub2 = DW_PLATTER_HUB_R * DW_PLATTER_HUB_R;
    const float ca = f->p.cos_a;
    const float sa = f->p.sin_a;
    float sx = (px - f->p.cx) * f->inv_focal;
    float sy = (f->p.cy - py) * f->inv_focal;
    float dy = f->p.cos_e + sy * f->p.sin_e;
    float dz = -f->p.sin_e + sy * f->p.cos_e;
    float acc[3] = { 0.0f, 0.0f, 0.0f };
    float trans = 1.0f;
    *pick = UINT32_MAX;

    const bool going_down = dz < -1e-5f;
    const bool going_up = dz > 1e-5f;
    const float inv_dz = (going_down || going_up) ? (1.0f / dz) : 0.0f;
    const float ray_a = sx * sx + dy * dy;
    const float ray_b = f->p.eye_y * dy;
    const float ray_len = sqrtf(ray_a + dz * dz);
    const float ray_sin = (ray_len > 1e-6f) ? (fabsf(dz) / ray_len) : f->p.sin_e;

    /* Outer disc cylinder intersection (r = 1.0), used to bound grazing/horizontal slab walks. */
    bool hits_outer_cyl = false;
    float outer_t0 = 1e9f;
    float outer_t1 = -1e9f;
    if (ray_a > 1e-9f) {
        float disc_d = ray_b * ray_b - ray_a * (f->p.eye_y * f->p.eye_y - 1.0f);
        if (disc_d > 0.0f) {
            float root = sqrtf(disc_d);
            outer_t0 = (-ray_b - root) / ray_a;
            outer_t1 = (-ray_b + root) / ray_a;
            hits_outer_cyl = (outer_t1 > 1e-4f);
            if (outer_t0 < 1e-4f) {
                outer_t0 = 1e-4f;
            }
        }
    }

    /* Spindle: a thin steel shaft that runs through all platters up to cap_z (works for all dz). */
    float shaft_t = 1e9f;
    bool shaft_cap = false;
    if (going_down) {
        float tc = (f->cap_z - f->p.eye_z) * inv_dz;
        float cx = sx * tc;
        float cy = f->p.eye_y + dy * tc;
        if (tc > 1e-4f && cx * cx + cy * cy < PLAT_SHAFT_R * PLAT_SHAFT_R) {
            shaft_t = tc;
            shaft_cap = true;
        }
    }
    if (!shaft_cap && ray_a > 1e-9f) {
        float disc = ray_b * ray_b - ray_a * (f->p.eye_y * f->p.eye_y - PLAT_SHAFT_R * PLAT_SHAFT_R);
        if (disc > 0.0f) {
            float t = (-ray_b - sqrtf(disc)) / ray_a;
            float z = f->p.eye_z + dz * t;
            if (t > 1e-4f && z < f->cap_z && z > f->floor_z) {
                shaft_t = t;
            }
        }
    }

    for (uint32_t step_idx = 0u; step_idx < DW_PLATTER_COUNT; ++step_idx) {
        /* Traverse platters strictly front-to-back along increasing ray parameter t. */
        uint32_t k = going_up ? (DW_PLATTER_COUNT - 1u - step_idx) : step_idx;

        float t_enter = 0.0f;
        float t_exit = 0.0f;
        bool has_plane_hit = false;
        if (going_down) {
            t_enter = (f->p.z_top[k] - f->p.eye_z) * inv_dz;
            t_exit = (f->p.z_bot[k] - f->p.eye_z) * inv_dz;
            if (t_exit <= 1e-4f) {
                continue;
            }
            if (t_enter > shaft_t) {
                break;
            }
            has_plane_hit = (t_enter > 1e-4f);
        } else if (going_up) {
            t_enter = (f->p.z_bot[k] - f->p.eye_z) * inv_dz;
            t_exit = (f->p.z_top[k] - f->p.eye_z) * inv_dz;
            if (t_exit <= 1e-4f) {
                continue;
            }
            if (t_enter > shaft_t) {
                break;
            }
            has_plane_hit = (t_enter > 1e-4f);
        } else {
            /* Nearly horizontal ray: only intersects platters whose slab contains eye_z. */
            if (f->p.eye_z < f->p.z_bot[k] || f->p.eye_z > f->p.z_top[k] || !hits_outer_cyl) {
                continue;
            }
            t_enter = outer_t0;
            t_exit = outer_t1;
            if (t_enter > shaft_t) {
                continue;
            }
        }
        /* When the eye lies inside this platter's vertical slab, skip rays that leave the slab before r = 1. */
        bool hits_rim_cyl = hits_outer_cyl && outer_t0 < shaft_t && outer_t0 >= t_enter && outer_t0 <= t_exit;
        if (!has_plane_hit && !hits_rim_cyl) {
            continue;
        }

        float t_ref = has_plane_hit ? t_enter : outer_t0;
        float x = sx * t_ref;
        float y = f->p.eye_y + dy * t_ref;
        float r2 = x * x + y * y;
        float mx = x * ca + y * sa; /* The same point on the unturned map */
        float my = y * ca - x * sa;
        float pw = fmaxf(t_ref * f->inv_focal, 1e-5f);
        float vis = view->visible[k];
        float col[3];
        bool on_disk = has_plane_hit && r2 >= hub2 && r2 <= 1.0f;
        float u = 0.0f;
        float r = 0.0f;
        uint32_t under = on_disk ? plat_map_exact(s, mx, my, &u, &r) : UINT32_MAX;
        bool hit = under != UINT32_MAX && (under >> PLAT_ID_BITS) == k;
        uint32_t hit_id = under;

        if (hit) {
            plat_shade_top(f, &s->tiles[under & PLAT_ID_MASK], k, x, y, u, r, pw, going_up, col);
            if (view->focus_amount > 0.0f) {
                bool in = plat_rect_has(&view->focus, u, r);
                if (!in) {
                    plat_recede(col, view->focus_amount);
                } else {
                    float line = (1.0f - plat_smooth(0.8f * pw, 2.0f * pw, plat_rect_edge(&view->focus, u, r))) *
                                 view->focus_amount;
                    for (int c = 0; c < 3; ++c) {
                        col[c] += (0.92f - col[c]) * line;
                    }
                }
            }
        } else if (vis > 0.01f && hits_outer_cyl) {
            /* The ray passed the entry face (or entered edge-on). Walk the slab clipped to r <= 1. */
            float w0 = fmaxf(fmaxf(t_enter, 1e-4f), outer_t0);
            float w1 = fminf(fminf(t_exit, shaft_t), outer_t1);
            if (w1 > w0) {
                float sx0 = sx * w0;
                float sy0 = f->p.eye_y + dy * w0;
                float dt = w1 - w0;
                float ex = sx * dt;
                float ey = dy * dt;
                float len = sqrtf(ex * ex + ey * ey);
                float wmx = sx0 * ca + sy0 * sa;
                float wmy = sy0 * ca - sx0 * sa;
                float mex = ex * ca + ey * sa;
                float mey = ey * ca - ex * sa;
                float wpw = fmaxf(w0 * f->inv_focal, 1e-5f);
                uint32_t steps = (uint32_t)plat_clamp(len / (1.6f * wpw), 1.0f, 16.0f) + 1u;
                float ds = 1.0f / (float)steps;
                for (uint32_t i = 0u; i <= steps; ++i) {
                    float q = (float)i * ds;
                    uint32_t v = plat_map_at(s, wmx + mex * q, wmy + mey * q);
                    if (v == UINT32_MAX || (v >> PLAT_ID_BITS) != k) {
                        continue;
                    }
                    float lo = (i == 0u) ? 0.0f : (q - ds);
                    float hi = q;
                    float hu = 0.0f;
                    float hr = 0.0f;
                    uint32_t found = UINT32_MAX;
                    int refine = (i == 0u) ? 1 : 5;
                    for (int b = 0; b < refine; ++b) {
                        float mid = (b == 0) ? hi : (lo + hi) * 0.5f;
                        float tu = 0.0f;
                        float tr = 0.0f;
                        uint32_t w = plat_map_exact(s, wmx + mex * mid, wmy + mey * mid, &tu, &tr);
                        if (w != UINT32_MAX && (w >> PLAT_ID_BITS) == k) {
                            hi = mid;
                            hu = tu;
                            hr = tr;
                            found = w;
                        } else {
                            lo = mid;
                        }
                    }
                    if (found == UINT32_MAX) {
                        continue;
                    }
                    float z_hit = f->p.eye_z + dz * (w0 + dt * hi);
                    float wall_depth = plat_clamp((f->p.z_top[k] - z_hit) / PLAT_THICKNESS, 0.0f, 1.0f);
                    plat_shade_wall(f, &s->tiles[found & PLAT_ID_MASK], k, sx0 + ex * hi, sy0 + ey * hi,
                                    hu, hr, wall_depth, col);
                    if (view->focus_amount > 0.0f && !plat_rect_has(&view->focus, hu, hr)) {
                        plat_recede(col, view->focus_amount);
                    }
                    hit = true;
                    hit_id = found;
                    break;
                }
            }
        }

        if (!hit && has_plane_hit && r2 < hub2 &&
            r2 > (DW_PLATTER_HUB_R - PLAT_CLAMP_R) * (DW_PLATTER_HUB_R - PLAT_CLAMP_R)) {
            float key, sky;
            plat_light_at(s, k, x, y, &key, &sky);
            float inv_r = 1.0f / sqrtf(r2);
            plat_shade_steel(f, 0.0f, 0.0f, 1.0f, key, sky, col);
            float sheen = plat_sheen(f, -y * inv_r, x * inv_r);
            float clamp_a = vis;
            for (int c = 0; c < 3; ++c) {
                acc[c] += trans * clamp_a * (0.62f * col[c] + 0.42f * sheen * key);
            }
            trans *= 1.0f - clamp_a;
            if (trans < 0.01f) {
                break;
            }
        }
        if (!hit && (!has_plane_hit || r2 > 1.33f || r2 < hub2 * 0.90f)) {
            /* Edge-on ray hitting the finite cylindrical outer rim of a platter slab (z in [z_bot, z_top]). */
            if (!hit && !has_plane_hit && hits_rim_cyl) {
                float act_h = view->active[k] * f->glass;
                float ex = sx * outer_t0;
                float ey = f->p.eye_y + dy * outer_t0;
                float er = sqrtf(ex * ex + ey * ey);
                if (er > 1e-4f) {
                    float key, sky;
                    plat_light_at(s, k, ex, ey, &key, &sky);
                    if (act_h > 0.004f) {
                        plat_shade_steel(f, ex / er, ey / er, 0.0f, 0.5f + 0.5f * key, sky, col);
                        float edge = 0.92f * act_h;
                        for (int c = 0; c < 3; ++c) {
                            acc[c] += trans * edge * (col[c] + 0.045f);
                        }
                        trans *= 1.0f - edge;
                    } else if (f->glass > 0.004f) {
                        float a = 0.30f * (0.30f + 0.70f * vis) * f->glass;
                        for (int c = 0; c < 3; ++c) {
                            acc[c] += trans * a * 0.62f * k_sky_rgb[c];
                        }
                        trans *= plat_clamp(1.0f - a, 0.0f, 1.0f);
                    }
                }
                if (trans < 0.01f) {
                    break;
                }
            }
            continue; /* Past the glow of the rim, or inside the open middle */
        }
        float act = view->active[k] * f->glass;
        float radius = sqrtf(r2);
        /* The rim only reaches a few pixels, so the wide middle of the disc skips it */
        bool near_rim = has_plane_hit && (r2 > 0.86f || r2 < hub2 * 1.45f);
        if (act > 0.004f && near_rim) {
            float rim = plat_rim_light(radius, plat_radial_px(ray_sin, x, y, radius, pw)) * act;
            for (int c = 0; c < 3; ++c) {
                acc[c] += trans * rim * 0.86f * k_sky_rgb[c];
            }
            trans *= 1.0f - rim;
        }
        if (hit) {
            for (int c = 0; c < 3; ++c) {
                acc[c] += trans * vis * col[c];
            }
            if (vis > 0.5f && *pick == UINT32_MAX) {
                *pick = hit_id;
            }
            trans *= 1.0f - vis;
        } else if (act > 0.004f && on_disk) {
            /* A highlighted platter turns from glass into satin metal, so nothing below it shows through */
            float key, sky;
            plat_light_at(s, k, x, y, &key, &sky);
            float inv_r = 1.0f / radius;
            float sheen = plat_sheen(f, -y * inv_r, x * inv_r);
            float base = 0.0115f * sky + 0.0165f * key + 0.052f * sheen * key;
            float line = 0.0f;
            if (under != UINT32_MAX) {
                const DwPlatterTile *below = &s->tiles[under & PLAT_ID_MASK];
                if (s->regions != NULL && below->top < s->region_count) {
                    float border = plat_rect_edge(&s->regions[below->top].at, u, r);
                    line = 0.030f * (1.0f - plat_smooth(0.3f * pw, 1.3f * pw, border));
                }
            }
            if (view->focus_amount > 0.0f && plat_rect_has(&view->focus, u, r)) {
                float fe = plat_rect_edge(&view->focus, u, r);
                line = fmaxf(line, 0.40f * view->focus_amount * (1.0f - plat_smooth(0.7f * pw, 1.9f * pw, fe)));
            }
            float solid = 0.955f * act;
            for (int c = 0; c < 3; ++c) {
                acc[c] += trans * solid * (base + line) * k_sky_rgb[c];
            }
            trans *= 1.0f - solid;
        } else if (act > 0.004f && radius >= 1.0f && radius < 1.08f) {
            /* Front edge of the same disc, as thick as its tiles */
            float dt = fminf(fabsf(PLAT_THICKNESS * inv_dz), 0.5f);
            float bx = x + sx * dt;
            float by = y + dy * dt;
            if (bx * bx + by * by < 1.0f) {
                float key, sky;
                plat_light_at(s, k, x, y, &key, &sky);
                plat_shade_steel(f, x / radius, y / radius, 0.0f, 0.5f + 0.5f * key, sky, col);
                float edge = 0.92f * act;
                for (int c = 0; c < 3; ++c) {
                    acc[c] += trans * edge * (col[c] + 0.045f);
                }
                trans *= 1.0f - edge;
            }
        }
        if (trans < 0.01f) {
            break;
        }

        /* Empty platter: barely visible glass with a fine rim and folder borders */
        float clear = (1.0f - act) * f->glass;
        if (clear > 0.004f && r2 < 1.02f && r2 > hub2 * 0.98f) {
            float inv_r = 1.0f / radius;
            float key, sky;
            plat_light_at(s, k, x, y, &key, &sky);
            float sheen = plat_sheen(f, -y * inv_r, x * inv_r);
            float body = on_disk ? (0.0095f + 0.030f * sheen * key) * vis : 0.0f;
            float rim = 0.0f;
            if (r2 > 0.86f) {
                float pr = plat_radial_px(ray_sin, x, y, radius, pw);
                rim = 1.0f - plat_smooth(0.5f * pr, 1.5f * pr, fabsf(radius - 0.9985f));
            }
            float line = 0.0f;
            if (under != UINT32_MAX) {
                const DwPlatterTile *below = &s->tiles[under & PLAT_ID_MASK];
                const DwPlatterRect *top_rect =
                    (s->regions != NULL && below->top < s->region_count) ? &s->regions[below->top].at : &below->at;
                float border = plat_rect_edge(top_rect, u, r);
                line = 0.050f * vis * (1.0f - plat_smooth(0.3f * pw, 1.3f * pw, border));
                if (view->focus_amount > 0.0f) {
                    line *= 1.0f - 0.5f * view->focus_amount;
                    if (plat_rect_has(&view->focus, u, r)) {
                        float fe = plat_rect_edge(&view->focus, u, r);
                        body += 0.011f * view->focus_amount * vis;
                        line = fmaxf(line, 0.55f * view->focus_amount * vis * (1.0f - plat_smooth(0.7f * pw, 1.9f * pw, fe)));
                    }
                }
            }
            /* A faded platter keeps a hint of its rim, so the stack stays readable around the active one */
            line = fmaxf(line, 0.30f * rim * (0.30f + 0.70f * vis));
            float a = plat_clamp(line, 0.0f, 1.0f) * clear;
            float tint = body * clear;
            for (int c = 0; c < 3; ++c) {
                acc[c] += trans * (tint * k_sky_rgb[c] + a * 0.62f * k_sky_rgb[c]);
            }
            trans *= plat_clamp(1.0f - a - tint * 0.5f, 0.0f, 1.0f);
        }
    }

    if (trans > 0.0f) {
        float col[3];
        if (shaft_t < 1e8f) {
            float x = sx * shaft_t;
            float y = f->p.eye_y + dy * shaft_t;
            if (shaft_cap) {
                plat_shade_steel(f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f, col);
                float rr = sqrtf(x * x + y * y) / PLAT_SHAFT_R;
                float ring = plat_smooth(0.80f, 0.90f, rr);
                for (int c = 0; c < 3; ++c) {
                    col[c] *= 0.70f + 0.9f * ring;
                }
            } else {
                /* The spindle darkens toward the floor, and right under each platter */
                float z = f->p.eye_z + dz * shaft_t;
                float shaft_span = f->cap_z - f->floor_z;
                float shaft_frac = (shaft_span > 1e-6f) ? ((z - f->floor_z) / shaft_span) : 1.0f;
                float shade = plat_smooth(-0.35f, 1.0f, shaft_frac);
                for (uint32_t k = 0u; k < DW_PLATTER_COUNT; ++k) {
                    float under = f->p.z_bot[k] - z;
                    shade *= 1.0f - 0.24f * plat_smooth(-0.004f, 0.004f, under) * (1.0f - plat_smooth(0.0f, 0.14f, under));
                }
                plat_shade_steel(f, x / PLAT_SHAFT_R, y / PLAT_SHAFT_R, 0.0f, shade, shade, col);
            }
        } else {
            float t = going_down ? (f->floor_z - f->p.eye_z) * inv_dz : 0.0f;
            plat_shade_backdrop(f, px, py, sx * t, f->p.eye_y + dy * t, going_down, col);
        }
        for (int c = 0; c < 3; ++c) {
            acc[c] += trans * col[c];
        }
    }
    out[0] = acc[0];
    out[1] = acc[1];
    out[2] = acc[2];
}

/* Roll highlights off instead of clipping them. */
static inline float plat_shoulder(float v) {
    if (!(v > 0.0f)) {
        return 0.0f;
    }
    if (!isfinite(v)) {
        return 1.0f;
    }
    return (v < 0.70f) ? v : 0.70f + 0.30f * (1.0f - 1.0f / (1.0f + (v - 0.70f) * 3.3333f));
}

static void plat_render_job(void *raw, uint32_t begin, uint32_t end) {
    PlatFrame *f = (PlatFrame *)raw;
    DwPlatterScene *s = f->scene;
    uint32_t w = s->frame_w;
    for (uint32_t row = begin; row < end; ++row) {
        float *acc = s->accum + (size_t)row * w * 3u;
        uint32_t *pixels = s->pixels_rgba + (size_t)row * w;
        uint32_t *pick = s->pick + (size_t)row * w;
        for (uint32_t col = 0u; col < w; ++col) {
            float rgb[3];
            uint32_t id;
            plat_trace(f, (float)col + f->jitter_x, (float)row + f->jitter_y, rgb, &id);
            float *a = acc + (size_t)col * 3u;
            for (int c = 0; c < 3; ++c) {
                /* Averaging after the shoulder keeps bright edges smooth */
                float v = plat_shoulder(rgb[c]);
                a[c] = (f->sample == 0u) ? v : a[c] + v;
            }
            if (f->sample == 0u) {
                pick[col] = id;
            }
            if (f->last) {
                uint32_t n = (col * 1664525u) ^ (row * 1013904223u);
                n ^= n >> 15;
                n *= 2246822519u;
                n ^= n >> 13;
                uint32_t red = plat_encode(a[0] * f->weight, n & 0xFFu);
                uint32_t green = plat_encode(a[1] * f->weight, (n >> 8) & 0xFFu);
                uint32_t blue = plat_encode(a[2] * f->weight, (n >> 16) & 0xFFu);
                pixels[col] = red | (green << 8) | (blue << 16) | 0xFF000000u;
            }
        }
    }
}

static float plat_halton(uint32_t i, uint32_t base) {
    float f = 1.0f;
    float v = 0.0f;
    while (i > 0u) {
        f /= (float)base;
        v += f * (float)(i % base);
        i /= base;
    }
    return v;
}

DwError dw_platters_render(DwPlatterScene *scene,
                           const DwPlatterView *view,
                           uint32_t width,
                           uint32_t height,
                           uint32_t samples,
                           bool keep) {
    if (scene == NULL || view == NULL || scene->map == NULL || scene->occ == NULL || scene->light == NULL ||
        width < 8u || height < 8u || width > 8192u || height > 8192u || samples == 0u) {
        return DW_ERR_INVALID_ARG;
    }
    plat_init_tables();
    size_t count = (size_t)width * height;
    if (count > scene->frame_cap) {
        plat_free_frame(scene);
        scene->frame_cap = count;
        scene->pixels_rgba = (uint32_t *)dw_platform_alloc_pages(count * sizeof(uint32_t));
        scene->pick = (uint32_t *)dw_platform_alloc_pages(count * sizeof(uint32_t));
        scene->accum = (float *)dw_platform_alloc_pages(count * 3u * sizeof(float));
        if (scene->pixels_rgba == NULL || scene->pick == NULL || scene->accum == NULL) {
            plat_free_frame(scene);
            scene->frame_w = 0u;
            scene->frame_h = 0u;
            return DW_ERR_OOM;
        }
        keep = false;
    }
    if (width != scene->frame_w || height != scene->frame_h || scene->samples == 0u) {
        keep = false;
    }
    scene->frame_w = width;
    scene->frame_h = height;

    DwPlatterView safe_view = plat_sanitize_view(view);
    PlatFrame f;
    memset(&f, 0, sizeof(f));
    f.scene = scene;
    f.view = &safe_view;
    plat_setup_projection(&f.p, &safe_view, width, height);
    scene->proj = f.p;
    f.inv_focal = 1.0f / f.p.focal;
    f.floor_z = plat_floor_z(&f.p, safe_view.cam.gap);
    f.cap_z = plat_cap_z(&f.p, safe_view.cam.gap);
    f.glass = plat_smooth(0.0f, 0.10f, safe_view.cam.gap);
    plat_unpack_lin(safe_view.backdrop_rgba, f.backdrop);
    float hx = k_key[0];
    float hy = k_key[1] - f.p.cos_e;
    float hz = k_key[2] + f.p.sin_e;
    float hlen = sqrtf(hx * hx + hy * hy + hz * hz);
    if (hlen > 1e-6f) {
        float inv = 1.0f / hlen;
        f.half_vec[0] = hx * inv;
        f.half_vec[1] = hy * inv;
        f.half_vec[2] = hz * inv;
    } else {
        f.half_vec[0] = 0.0f;
        f.half_vec[1] = 0.0f;
        f.half_vec[2] = 1.0f;
    }

    if (!keep) {
        scene->samples = 0u;
        plat_parallel(scene->pool, DW_PLATTER_COUNT * PLAT_LIGHT_DIM, 16u, plat_light_job, &f);
    }
    for (uint32_t i = 0u; i < samples; ++i) {
        f.sample = scene->samples;
        /* The first sample is at the pixel center, so a single one is already correct */
        f.jitter_x = (f.sample == 0u) ? 0.5f : plat_halton(f.sample, 2u);
        f.jitter_y = (f.sample == 0u) ? 0.5f : plat_halton(f.sample, 3u);
        f.last = (i + 1u == samples);
        f.weight = 1.0f / (float)(f.sample + 1u);
        plat_parallel(scene->pool, height, 8u, plat_render_job, &f);
        scene->samples++;
    }
    return DW_OK;
}

/* ============================================================================
 * 8. Queries And Lifetime
 * ============================================================================ */

uint32_t dw_platters_pick(const DwPlatterScene *scene, int px, int py, uint32_t *out_platter) {
    if (out_platter != NULL) {
        *out_platter = DW_PLATTER_COUNT;
    }
    if (scene == NULL || scene->pick == NULL || scene->samples == 0u || px < 0 || py < 0 ||
        (uint32_t)px >= scene->frame_w || (uint32_t)py >= scene->frame_h) {
        return DW_PLATTER_TILE_NONE;
    }
    uint32_t v = scene->pick[(size_t)(uint32_t)py * scene->frame_w + (uint32_t)px];
    uint32_t id = v & PLAT_ID_MASK;
    uint32_t platter = v >> PLAT_ID_BITS;
    if (v == UINT32_MAX || id >= scene->tile_count || platter >= DW_PLATTER_COUNT) {
        return DW_PLATTER_TILE_NONE;
    }
    if (out_platter != NULL) {
        *out_platter = platter;
    }
    return id;
}

/* Ray through a frame pixel in view space. False when it never meets the platters. */
static bool plat_pixel_ray(const DwPlatterScene *scene, int px, int py, float *sx, float *dy, float *dz) {
    if (scene == NULL || scene->samples == 0u || px < 0 || py < 0 ||
        (uint32_t)px >= scene->frame_w || (uint32_t)py >= scene->frame_h) {
        return false;
    }
    const DwPlatterProjection *p = &scene->proj;
    if (!isfinite(p->focal) || !(p->focal > 1e-4f) ||
        !isfinite(p->cx) || !isfinite(p->cy) ||
        !isfinite(p->sin_e) || !isfinite(p->cos_e) ||
        !isfinite(p->eye_y) || !isfinite(p->eye_z)) {
        return false;
    }
    float inv_focal = 1.0f / p->focal;
    float sy = (p->cy - ((float)py + 0.5f)) * inv_focal;
    *sx = ((float)px + 0.5f - p->cx) * inv_focal;
    *dy = p->cos_e + sy * p->sin_e;
    *dz = -p->sin_e + sy * p->cos_e;
    return isfinite(*sx) && isfinite(*dy) && isfinite(*dz);
}

/* Where that ray meets the entry face of platter k. False when it misses the disc or meets its open middle. */
static bool plat_ray_plate(const DwPlatterScene *scene, uint32_t k, float sx, float dy, float dz, float *x, float *y) {
    if (fabsf(dz) <= 1e-5f) {
        return false;
    }
    const DwPlatterProjection *p = &scene->proj;
    float z = (dz < 0.0f) ? p->z_top[k] : p->z_bot[k];
    float t = isfinite(z) ? (z - p->eye_z) / dz : 0.0f;
    if (!(t > 1e-4f)) {
        return false;
    }
    *x = sx * t;
    *y = p->eye_y + dy * t;
    float r2 = *x * *x + *y * *y;
    return isfinite(r2) && r2 >= DW_PLATTER_HUB_R * DW_PLATTER_HUB_R && r2 <= 1.0f;
}

int32_t dw_platters_pick_plate(const DwPlatterScene *scene, int px, int py) {
    float sx, dy, dz, x, y;
    if (!plat_pixel_ray(scene, px, py, &sx, &dy, &dz)) {
        return -1;
    }
    bool going_up = dz > 1e-5f;
    for (uint32_t step = 0u; step < DW_PLATTER_COUNT; ++step) {
        uint32_t k = going_up ? (DW_PLATTER_COUNT - 1u - step) : step;
        if (plat_ray_plate(scene, k, sx, dy, dz, &x, &y)) {
            return (int32_t)k;
        }
    }
    return -1;
}

bool dw_platters_on_plate(const DwPlatterScene *scene, int px, int py, uint32_t platter) {
    float sx, dy, dz, x, y;
    return platter < DW_PLATTER_COUNT && plat_pixel_ray(scene, px, py, &sx, &dy, &dz) &&
           plat_ray_plate(scene, platter, sx, dy, dz, &x, &y);
}

uint32_t dw_platters_probe(const DwPlatterScene *scene, int px, int py, int32_t only, uint32_t *out_platter) {
    if (out_platter != NULL) {
        *out_platter = DW_PLATTER_COUNT;
    }
    float sx, dy, dz, x, y;
    if (!plat_pixel_ray(scene, px, py, &sx, &dy, &dz)) {
        return DW_PLATTER_TILE_NONE;
    }
    const float ca = scene->proj.cos_a;
    const float sa = scene->proj.sin_a;
    bool going_up = dz > 1e-5f;
    for (uint32_t step = 0u; step < DW_PLATTER_COUNT; ++step) {
        uint32_t k = going_up ? (DW_PLATTER_COUNT - 1u - step) : step;
        if ((only >= 0 && k != (uint32_t)only) || !plat_ray_plate(scene, k, sx, dy, dz, &x, &y)) {
            continue;
        }
        float u, r;
        uint32_t v = plat_map_exact(scene, x * ca + y * sa, y * ca - x * sa, &u, &r);
        if (v != UINT32_MAX && (v >> PLAT_ID_BITS) == k && (v & PLAT_ID_MASK) < scene->tile_count) {
            if (out_platter != NULL) {
                *out_platter = k;
            }
            return v & PLAT_ID_MASK;
        }
    }
    return DW_PLATTER_TILE_NONE;
}

bool dw_platters_locate(const DwPlatterScene *scene, const DwTree *tree, DwNodeId id,
                        DwPlatterRect *out_rect, uint32_t *out_platter) {
    if (out_platter != NULL) {
        *out_platter = DW_PLATTER_COUNT;
    }
    if (scene == NULL || tree == NULL || out_rect == NULL || id >= tree->count) {
        return false;
    }
    uint32_t guard = 0u;
    for (DwNodeId cur = id; cur != DW_NODE_NONE && cur < tree->count && guard < 4096u;
         cur = dw_tree_parent(tree, cur), ++guard) {
        if ((dw_tree_flags(tree, cur) & DW_FLAG_DIR) != 0u && scene->regions != NULL) {
            for (uint32_t i = 0u; i < scene->region_count; ++i) {
                if (scene->regions[i].node == cur) {
                    *out_rect = scene->regions[i].at;
                    return true;
                }
            }
        }
        /* A file, or the largest piece of a folder without a column of its own */
        const DwPlatterTile *best = NULL;
        if (scene->tiles != NULL) {
            for (uint32_t i = 0u; i < scene->tile_count; ++i) {
                const DwPlatterTile *t = &scene->tiles[i];
                if (t->node == cur && !t->is_group && (best == NULL || t->bytes > best->bytes)) {
                    best = t;
                }
            }
        }
        if (best != NULL) {
            *out_rect = best->at;
            if (out_platter != NULL) {
                *out_platter = best->platter;
            }
            return true;
        }
    }
    return false;
}

void dw_platters_init(DwPlatterScene *scene) {
    if (scene == NULL) {
        return;
    }
    memset(scene, 0, sizeof(*scene));
}

void dw_platters_destroy(DwPlatterScene *scene) {
    if (scene == NULL) {
        return;
    }
    plat_pool_destroy(scene->pool);
    free(scene->tiles);
    free(scene->regions);
    dw_platform_free_pages(scene->map, PLAT_MAP_BYTES);
    dw_platform_free_pages(scene->occ, PLAT_OCC_BYTES);
    dw_platform_free_pages(scene->light, PLAT_LIGHT_BYTES);
    plat_free_frame(scene);
    memset(scene, 0, sizeof(*scene));
}
