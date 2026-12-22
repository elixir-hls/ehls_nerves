/*
 * For mix test: the hwstream registers modelled as hls_litex.py builds them, in place of a mapped device. Everything else
 * is plain memory. Each access gives the other threads a chance to run, so that a sequence that is not alone fails.
 *
 * Stage s's state is its words {1000 * s + w}; a stage of levels computes the sum of its words. Offsets as in the test's
 * map: register r of the enum at 4 * r.
 *
 * The CPU ends: end 0 is the input and end 1 the output of an instance that gives back the bytes it takes, ends 2 and 3
 * those of another. Their registers at 0x300 + 0x20 * end, in EndRegs' order. Nothing moves by itself: a write of n to
 * MODEL_RUN lets each engine move up to n words. The engines have a memory of their own, which the cache functions
 * bring together with the CPU's page: without them the bytes are wrong. The interrupt is an eventfd.
 */
#include <pthread.h>
#include <sched.h>
#include <sys/eventfd.h>
#include <stdlib.h>

static struct {
    uint32_t level_word[4][MAX_WORDS], level_sum[4], issued[4];
    uint32_t push_word[MAX_WORDS], pushed[8], push_count;
    unsigned held;
} model;

static uint32_t model_words[1 << 16];

#define MODEL_ENDS 4
#define MODEL_END(e) ((0x300 + 0x20 * (e)) / 4)
#define MODEL_RUN (0x2C0 / 4)

static pthread_mutex_t model_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    uint8_t *page[MODEL_ENDS];      /* the CPU's */
    uint8_t *memory[MODEL_ENDS];    /* the engines' */
    uint32_t offset[MODEL_ENDS];
    bool finished[MODEL_ENDS];
    uint8_t stream[MODEL_ENDS / 2][8 << 20];
    size_t put[MODEL_ENDS / 2], taken[MODEL_ENDS / 2];
    uint32_t pending;
    int irq;
    bool masked;
} dma;

static int model_open(void)
{
    for (int i = 0; i < MODEL_ENDS / 2; i++) {
        dma.put[i] = dma.taken[i] = 0;
    }
    memset(dma.offset, 0, sizeof(dma.offset));
    memset(dma.finished, 0, sizeof(dma.finished));
    dma.pending = 0;
    dma.masked = false;
    return dma.irq = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
}

/* an address above 4 GB, another 4 GB for each end */
static uint8_t *page_new(unsigned end, uint64_t *physical)
{
    if (end >= MODEL_ENDS) {
        errno = ENOMEM;
        return NULL;
    }
    *physical = (uint64_t) (8 + end) << 32 | 0x600000;
    dma.memory[end] = calloc(1, PAGE);
    return dma.page[end] = calloc(1, PAGE);
}

static void page_free(uint8_t *p)
{
    for (int e = 0; e < MODEL_ENDS; e++) {
        if (dma.page[e] == p) {
            free(dma.memory[e]);
            free(p);
            dma.page[e] = NULL;
        }
    }
}

static uint8_t *model_other_side(uint8_t *p)
{
    for (int e = 0; e < MODEL_ENDS; e++) {
        if (dma.page[e] && p >= dma.page[e] && p < dma.page[e] + PAGE) {
            return dma.memory[e] + (p - dma.page[e]);
        }
    }
    abort();
}

static void cache_clean(uint8_t *p, size_t n) { memcpy(model_other_side(p), p, n); }
static void cache_drop(uint8_t *p, size_t n) { memcpy(model_other_side(p), p, n); }
static void cache_refetch(uint8_t *p, size_t n) { memcpy(p, model_other_side(p), n); }

/* a level, let through once until unmasked */
static void model_irq(void)
{
    uint64_t one = 1;
    if (!dma.masked && (dma.pending & model_words[EV_ENABLE])) {
        dma.masked = true;
        (void) !write(dma.irq, &one, sizeof(one));
    }
}

static void irq_seen(int fd)
{
    uint64_t count;
    (void) !read(fd, &count, sizeof(count));
}

static bool irq_unmask(int fd)
{
    (void) fd;
    pthread_mutex_lock(&model_lock);
    dma.masked = false;
    model_irq();
    pthread_mutex_unlock(&model_lock);
    return true;
}

/* up to n words of end e */
static void model_engine(unsigned e, uint32_t n)
{
    uint32_t *r = &model_words[MODEL_END(e)];
    uint32_t bytes = r[2] & ~3u, len = bytes - (r[2] & 3);
    uint64_t at = (uint64_t) r[1] << 32 | r[0];
    unsigned i = e / 2;
    if (!r[3] || dma.finished[e]) {
        return;
    }
    if (at >> 32 != 8 + e || (at & 0xFFFFFFFF) < 0x600000 || (at & 0xFFFFFFFF) + bytes > 0x600000 + PAGE) {
        abort();    /* not its page */
    }
    uint8_t *m = dma.memory[e] + ((at & 0xFFFFFFFF) - 0x600000);
    for (; n && dma.offset[e] < len; n--) {
        uint32_t k = len - dma.offset[e] < 4 ? len - dma.offset[e] : 4;
        if (e % 2 == 0) {
            memcpy(&dma.stream[i][dma.put[i]], m + dma.offset[e], k);
            dma.put[i] += k;
        } else {
            if (dma.put[i] - dma.taken[i] < k) {
                return;
            }
            memcpy(m + dma.offset[e], &dma.stream[i][dma.taken[i]], k);
            dma.taken[i] += k;
        }
        dma.offset[e] += k;
    }
    if (dma.offset[e] == len) {
        dma.finished[e] = true;
        dma.pending |= 1u << e;
        model_irq();
    }
}

static bool model_dma_read(uint32_t at, uint32_t *v)
{
    unsigned r = at / 4;
    bool end = r >= MODEL_END(0) && r < MODEL_END(MODEL_ENDS) && (r - MODEL_END(0)) % 8 == 4;
    if (!end && r != EV_PENDING) {
        return false;
    }
    pthread_mutex_lock(&model_lock);
    *v = end ? dma.finished[(r - MODEL_END(0)) / 8] : dma.pending;
    pthread_mutex_unlock(&model_lock);
    if (!end) {
        usleep(50);    /* time for an end to be cancelled and asked again between the interrupt and its end */
    }
    return true;
}

static void model_dma_write(uint32_t at, uint32_t v)
{
    unsigned r = at / 4;
    pthread_mutex_lock(&model_lock);
    if (r == EV_PENDING) {
        dma.pending &= ~v;
    } else if (r == MODEL_RUN) {
        for (unsigned e = 0; e < MODEL_ENDS; e++) {
            model_engine(e, v);
        }
    } else if (r >= MODEL_END(0) && r < MODEL_END(MODEL_ENDS) && (r - MODEL_END(0)) % 8 == 3 && !v) {
        dma.offset[(r - MODEL_END(0)) / 8] = 0;
        dma.finished[(r - MODEL_END(0)) / 8] = false;
    }
    pthread_mutex_unlock(&model_lock);
}

static void *model_memory(size_t size)
{
    memset(&model, 0, sizeof(model));
    memset(model_words, 0, sizeof(model_words));
    model_words[PIPE_ENABLE] = 0xFFFFFFFF;
    return size <= sizeof(model_words) ? model_words : NULL;
}

static uint32_t bus_read(uint32_t at)
{
    sched_yield();
    uint32_t *w = model_words, v;
    if (model_dma_read(at, &v)) {
        return v;
    }
    switch (at / 4) {
    case PIPE_STOPPED:
        return ~w[PIPE_ENABLE];
    case LEVEL_ISSUED:
        return model.issued[w[LEVEL_SEL] % 4];
    case PEEK_DONE:
        return w[PEEK_HOLD] && w[PEEK_STAGE] != 3;    /* stage 3 never gets through its element */
    case PEEK_VALUE:
        /* stage 2: the sum of the level started last on level 0 */
        return w[PEEK_STAGE] == 2 ? (w[PEEK_SEL] ? model.level_sum[0] : model.issued[0]) : 1000 * w[PEEK_STAGE] + w[PEEK_SEL];
    case MEM_DONE:
        return w[PEEK_STAGE] == 1;    /* only stage 1 has a memory */
    case MEM_DATA:
        return 0x10000 * w[PEEK_STAGE] + w[MEM_ADDR];
    case PUSH_ROOM:
        return w[PUSH_SEL] == 0 ? 8 - model.push_count : 0;
    default:
        return w[at / 4];
    }
}

static void bus_write(uint32_t at, uint32_t v)
{
    sched_yield();
    uint32_t *w = model_words;
    w[at / 4] = v;
    model_dma_write(at, v);
    switch (at / 4) {
    case LEVEL_WORD:
        model.level_word[w[LEVEL_SEL] % 4][w[LEVEL_WORD_SEL] % MAX_WORDS] = v;
        break;
    case LEVEL_START: {
        unsigned l = w[LEVEL_SEL] % 4;
        model.level_sum[l] = model.level_word[l][0] + model.level_word[l][1];
        model.issued[l]++;
        break;
    }
    case PUSH_WORD:
        model.push_word[w[PUSH_WORD_SEL] % MAX_WORDS] = v;
        break;
    case PUSH:
        /* the elements pushed, their two words side by side, where a test can read them (registers 64 on) */
        w[64 + 2 * model.push_count] = model.push_word[0];
        w[65 + 2 * model.push_count] = model.push_word[1];
        model.push_count++;
        break;
    }
}
