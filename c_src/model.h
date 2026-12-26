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
 * bring together with the CPU's page: without them the bytes are wrong. An engine reads any page there is (MODEL_PAGES at most). The interrupt is an eventfd.
 *
 * The queue of events: a write to MODEL_EVENT is an event of the topic in MODEL_TOPIC, which came MODEL_AGO cycles before.
 * Its interrupt is the bit after the ends', whose number MODEL_ENDS_BIT has (4 when it is 0).
 *
 * Two names of data (hls_litex_blocks.py StorageName), their registers at 0x200 + 0x20 * n in ReaderRegs' order. A write of
 * n << 28 | w to MODEL_READ puts word w, as a circuit reads it under name n, into MODEL_WORD: through its table, from the engines' memory. One to MODEL_WRITE
 * puts MODEL_WORD there, as a circuit that writes does.
 *
 * USB: device 9 of bus 1 has a bulk IN and a bulk OUT, given away as /dev/ehls_usb does. Giving back writes 0 to the engines'
 * registers and counts in MODEL_GIVEN_BACK, over all attaches.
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
static uint32_t model_given_back;

#define MODEL_ENDS 4
#define MODEL_PAGES 8
#define MAX_SPARE 0     /* of the ends, kept over a detach: the tests count the pages */
#define MODEL_END(e) ((0x300 + 0x20 * (e)) / 4)
#define MODEL_READERS 2
#define MODEL_READER(n) ((0x200 + 0x20 * (n)) / 4)
#define MODEL_READ (0x2DC / 4)
#define MODEL_WORD (0x2E0 / 4)
#define MODEL_WRITE (0x2E4 / 4)
#define MODEL_RUN (0x2C0 / 4)
#define MODEL_EVENT (0x2C4 / 4)
#define MODEL_TOPIC (0x2C8 / 4)
#define MODEL_AGO (0x2CC / 4)
#define MODEL_ENDS_BIT (0x2D0 / 4)
#define MODEL_QUEUE 256
#define MODEL_GIVEN_BACK (0x2D4 / 4)
#define MODEL_UNPLUGGED (0x2D8 / 4)

static pthread_mutex_t model_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    uint8_t *page[MODEL_PAGES];      /* the CPU's */
    uint8_t *memory[MODEL_PAGES];    /* the engines' */
    uint32_t offset[MODEL_ENDS];
    bool finished[MODEL_ENDS];
    uint8_t stream[MODEL_ENDS / 2][8 << 20];
    size_t put[MODEL_ENDS / 2], taken[MODEL_ENDS / 2];
    uint32_t pending;
    int irq;
    bool masked;
    struct { uint32_t topic, value, time; } queue[MODEL_QUEUE];
    uint32_t first, count;
} dma;

/* the circuits' clock, 100 MHz */
static uint32_t model_now(void) { return (uint32_t) ((uint64_t) enif_monotonic_time(ERL_NIF_NSEC) / 10); }

/* the ends' events, each until it is cleared, and the queue's, as long as it holds one */
static uint32_t model_pending(void)
{
    uint32_t bit = model_words[MODEL_ENDS_BIT] ? model_words[MODEL_ENDS_BIT] - 1 : MODEL_ENDS;
    return dma.pending | (dma.count ? 1u << bit : 0);
}

static int model_open(void)
{
    for (int i = 0; i < MODEL_ENDS / 2; i++) {
        dma.put[i] = dma.taken[i] = 0;
    }
    memset(dma.offset, 0, sizeof(dma.offset));
    memset(dma.finished, 0, sizeof(dma.finished));
    dma.pending = dma.count = 0;
    dma.masked = false;
    return dma.irq = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
}

/* an address above 4 GB, another 4 GB for each page */
static uint8_t *pages_new(unsigned count, uint64_t *physical, int *pin)
{
    *pin = -1;
    uint8_t *at = NULL;
    unsigned free_ones = 0, n = 0;
    pthread_mutex_lock(&model_lock);
    for (unsigned p = 0; p < MODEL_PAGES; p++) {
        free_ones += !dma.page[p];
    }
    if (count <= free_ones) {
        at = calloc(count, PAGE);
        /* from the last: pages in a row here are not so there */
        for (int p = MODEL_PAGES - 1; p >= 0 && n < count; p--) {
            if (!dma.page[p]) {
                physical[n] = (uint64_t) (8 + p) << 32 | 0x600000;
                dma.memory[p] = calloc(1, PAGE);
                dma.page[p] = at + (size_t) n++ * PAGE;
            }
        }
    }
    pthread_mutex_unlock(&model_lock);
    errno = ENOMEM;
    return at;
}

static void pages_free(uint8_t *at, unsigned count, int pin)
{
    (void) pin;
    pthread_mutex_lock(&model_lock);
    for (int e = 0; e < MODEL_PAGES; e++) {
        if (dma.page[e] && dma.page[e] >= at && dma.page[e] < at + (size_t) count * PAGE) {
            free(dma.memory[e]);
            dma.page[e] = NULL;
        }
    }
    free(at);
    pthread_mutex_unlock(&model_lock);
}

static uint8_t *model_other_side(uint8_t *p)
{
    for (int e = 0; e < MODEL_PAGES; e++) {
        if (dma.page[e] && p >= dma.page[e] && p < dma.page[e] + PAGE) {
            return dma.memory[e] + (p - dma.page[e]);
        }
    }
    abort();
}

/* bytes in a row here, over pages that are not in the engines' memory */
static void model_copy(uint8_t *p, size_t n, bool out)
{
    while (n) {
        uint8_t *there = model_other_side(p);
        size_t k = 1;
        while (k < n && model_other_side(p + k) == there + k) {
            k = n - k < 4096 || model_other_side(p + k + 4095) != there + k + 4095 ? k + 1 : k + 4096;
        }
        memcpy(out ? there : p, out ? p : there, k);
        p += k;
        n -= k;
    }
}

static void cache_clean(uint8_t *p, size_t n) { model_copy(p, n, true); }
static void cache_drop(uint8_t *p, size_t n) { model_copy(p, n, true); }
static void cache_refetch(uint8_t *p, size_t n) { model_copy(p, n, false); }

/* a level, let through once until unmasked */
static void model_irq(void)
{
    uint64_t one = 1;
    if (!dma.masked && (model_pending() & model_words[EV_ENABLE])) {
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
    unsigned p = (unsigned) (at >> 32) - 8;
    if (p >= MODEL_PAGES || !dma.page[p] || (at & 0xFFFFFFFF) < 0x600000 || (at & 0xFFFFFFFF) + bytes > 0x600000 + PAGE) {
        abort();    /* no page */
    }
    uint8_t *m = dma.memory[p] + ((at & 0xFFFFFFFF) - 0x600000);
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

static uint32_t model_table[MODEL_READERS][READER_PAGES];

/* a word under name n, or to it */
static uint32_t model_reader(unsigned n, uint32_t w, const uint32_t *to)
{
    if (w >= model_words[MODEL_READER(n) + 2] / 4) {
        return 0;
    }
    uint64_t at = (uint64_t) model_table[n][w * 4 / PAGE] * PAGE;
    for (unsigned p = 0; p < MODEL_PAGES; p++) {
        if (dma.page[p] && at == ((uint64_t) (8 + p) << 32 | 0x600000)) {
            uint32_t v;
            if (to) {
                memcpy(dma.memory[p] + w * 4 % PAGE, to, 4);
            }
            memcpy(&v, dma.memory[p] + w * 4 % PAGE, 4);
            return v;
        }
    }
    abort();    /* a page given back */
}

static bool model_dma_read(uint32_t at, uint32_t *v)
{
    unsigned r = at / 4;
    bool end = r >= MODEL_END(0) && r < MODEL_END(MODEL_ENDS) && (r - MODEL_END(0)) % 8 == 4;
    if (!end && r != EV_PENDING && !(r >= EVENTS_LEVEL && r <= EVENTS_NOW)) {
        return false;
    }
    pthread_mutex_lock(&model_lock);
    *v = end ? dma.finished[(r - MODEL_END(0)) / 8]
        : r == EVENTS_LEVEL ? dma.count
        : r == EVENTS_TOPIC ? dma.queue[dma.first].topic
        : r == EVENTS_VALUE ? dma.queue[dma.first].value
        : r == EVENTS_TIME ? dma.queue[dma.first].time
        : r == EVENTS_NOW ? model_now() : model_pending();
    pthread_mutex_unlock(&model_lock);
    if (r == EV_PENDING) {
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
    } else if (r == EV_ENABLE) {
        model_irq();
    } else if (r == EVENTS_POP && dma.count) {
        dma.first = (dma.first + 1) % MODEL_QUEUE;
        dma.count--;
    } else if (r == MODEL_EVENT && dma.count < MODEL_QUEUE) {
        unsigned i = (dma.first + dma.count++) % MODEL_QUEUE;
        dma.queue[i].topic = model_words[MODEL_TOPIC];
        dma.queue[i].value = v;
        dma.queue[i].time = model_now() - model_words[MODEL_AGO];
        model_irq();
    } else if (r == MODEL_READ) {
        model_words[MODEL_WORD] = model_reader(v >> 28, v & 0xFFFFFFF, NULL);
    } else if (r == MODEL_WRITE) {
        model_reader(v >> 28, v & 0xFFFFFFF, &model_words[MODEL_WORD]);
    } else if (r >= MODEL_READER(0) && r < MODEL_READER(MODEL_READERS) && (r - MODEL_READER(0)) % 8 == 1) {
        unsigned n = (r - MODEL_READER(0)) / 8;
        if (!model_words[MODEL_READER(n) + 3]) {
            abort();    /* the table changed while ranges are taken */
        }
        model_words[r] = v &= (1u << 17) - 1;    /* the port's addresses have 38 bits */
        model_table[n][model_words[MODEL_READER(n)] % READER_PAGES] = v;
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
    model_words[MODEL_GIVEN_BACK] = model_given_back;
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

static struct { bool open; uint64_t run[2]; } model_usb;     /* OUT, IN */

static int usb_open(void)
{
    memset(&model_usb, 0, sizeof(model_usb));
    model_usb.open = true;
    return 1000;
}

static int usb_add(int fd, struct ehls_usb_take *t)
{
    unsigned in = t->endpoint >> 7;
    if (fd != 1000 || t->bus != 1 || t->device != 9) {
        errno = ENODEV;
        return -1;
    }
    if (t->endpoint != 0x81 && t->endpoint != 0x02) {
        errno = EINVAL;
        return -1;
    }
    model_usb.run[in] = t->run;
    t->transfer_ring = 0x804061000 + in * 0x10000;
    t->event_ring = 0x800970000;
    t->buffer = 0x41740000;
    t->doorbell = 0xfe2004f0;
    t->interrupter = 0xfe200480;
    t->doorbell_value = in ? 3 : 4;
    t->interrupter_number = 1 + in;
    t->event_trbs = 256;
    return 0;
}

/* the device is gone once MODEL_UNPLUGGED is set */
static int usb_start(int fd, uint32_t endpoint)
{
    if (fd != 1000 || !model_usb.open || !model_usb.run[endpoint >> 7]) {
        abort();
    }
    if (model_words[MODEL_UNPLUGGED]) {
        errno = ENODEV;
        return -1;
    }
    bus_write((uint32_t) (model_usb.run[endpoint >> 7] - dev.physical), 1);
    return 0;
}

static void usb_close(int fd)
{
    if (fd != 1000 || !model_usb.open || !dev.base) {
        abort();    /* given back twice, or after the FPGA */
    }
    model_usb.open = false;
    for (int i = 0; i < 2; i++) {
        if (model_usb.run[i]) {
            bus_write((uint32_t) (model_usb.run[i] - dev.physical), 0);
        }
    }
    model_words[MODEL_GIVEN_BACK] = ++model_given_back;
}
