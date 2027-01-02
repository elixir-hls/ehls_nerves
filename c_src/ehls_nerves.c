/*
 * EHLS.Nerves.IO's NIFs: what the functions elixir-hls generates call to use the circuits, over the LiteX SoC's
 * registers mapped into this process (a uio device of the overlay EHLS.Nerves.FPGA applies).
 *
 * The addresses come at run time (attach/6, the build's ehls_map.etf), so one library serves every circuit.
 *
 * Two locks. `attached` (read / write): every call holds it to read, so that detach/0, which unmaps, waits for the calls
 * running and none touches the FPGA once it has returned. `sequence`: a call that selects something and then reads or
 * writes it (peek, mem_read, level_start, end_push, pipe_enable) holds it throughout, as the BEAM runs several at once.
 *
 * The CPU ends (end_send, end_request, end_cancel, interrupt): a DMA engine each, which reads or writes a page of 2 MiB
 * of this process, one piece of physical memory whose address the kernel tells. Outputs are copied from it. An input
 * refc binary can be read directly when it is word-aligned and Linux can pin and confirm its pages are contiguous;
 * otherwise it is copied there because the collector may move heap binaries. The page's halves are the transfer in
 * progress and the one after it. The engine does not see the CPU's caches, so they are cleaned before it reads and
 * invalidated after it has written. An end's lock is held for everything done to it, the copy included.
 *
 * Data the circuits read by themselves (storage_put, EHLS.Storage) is in pages of its own, whose numbers the readers' tables
 * have. They are given back only once no reader has them in its table, none is reading, and no process has the binary of them.
 * So is a place that circuits write too (storage_new): the CPU reads and writes it by calls, which bring its caches and the memory together.
 *
 * A USB device's bulk endpoints for engines in the FPGA (usb_take): Linux gives them away through /dev/ehls_usb, and stops the
 * engines by their registers when the file is closed. So the file is closed while the FPGA is there: detach/0 closes those open.
 */
#include <erl_nif.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/io_uring.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>
#include "ehls_usb.h"
#include "errors.h"

/* the hwstream registers, in the order of EHLS.Nerves.Map's csrs/0 */
enum {
    PIPE_ENABLE, PIPE_STOPPED, LEVEL_SEL, LEVEL_WORD_SEL, LEVEL_WORD, LEVEL_START, LEVEL_ISSUED,
    PEEK_STAGE, PEEK_SEL, PEEK_VALUE, PEEK_HOLD, PEEK_DONE, MEM_ADDR, MEM_DATA, MEM_DONE,
    PUSH_SEL, PUSH_WORD_SEL, PUSH_WORD, PUSH, PUSH_ROOM, EV_PENDING, EV_ENABLE,
    EVENTS_LEVEL, EVENTS_TOPIC, EVENTS_VALUE, EVENTS_TIME, EVENTS_NOW, EVENTS_POP, CSR_COUNT
};

#define NONE UINT32_MAX    /* a register this SoC does not have */
#define MAX_WORDS 256
#define LONG_WORDS 1000    /* more accesses than this: on a dirty scheduler (about 0.7 us each on the KR260) */

#define PAGE (2u << 20)
#define HALF (PAGE / 2)    /* the longest transfer */
#define LINE 64            /* a cache line of the Cortex-A53 */
#define LONG_COPY (256u << 10)    /* more bytes than this: on a dirty scheduler (about 0.15 ms) */
#define MAX_ENDS 31        /* an event bit each, and one for the events' queue */
#define MAX_EVENTS 128     /* taken at one interrupt (about 0.5 ms); the queue raises it again for the others */
#define MAX_READERS 128    /* a bound of the arrays here only */
#define READER_PAGES 512   /* a name's table (hls_litex_blocks.py StorageName) */
#define IDLE_US 100000     /* a circuit stopped has its words back long before */
#define SETTLE_US 20       /* after a cancel: what the engine had asked for or handed over comes and goes within it */

typedef struct {
    uint32_t offset, bytes, writable;
} Mem;

/* an end's registers, the offsets as in EHLS.Nerves.Map's ends */
typedef struct {
    uint32_t base, base_high, length, enable, finished;
} EndRegs;

/* data under a name, what the circuits read or write: its registers, the offsets as in EHLS.Nerves.Map's readers */
typedef struct {
    uint32_t page_index, page, size, hold, busy;
} ReaderRegs;

/* data for readers, a resource: each reader of it holds it, and the binary given to the caller */
typedef struct {
    uint8_t *at;
    size_t size;
    ErlNifMutex *lock;      /* the CPU's reads and writes of it, LONG_COPY bytes at a time */
    unsigned count;
    int pin;
    uint64_t physical[];    /* its pages' */
} Data;

typedef struct {
    ReaderRegs regs;
    Data *data;
} Reader;

typedef struct {
    bool busy, output;
    bool direct;
    ErlNifPid owner;
    ERL_NIF_TERM name, tag;    /* atoms: the same in every environment */
    unsigned half;
    uint32_t len;
    uint64_t physical;
    int pin;
    ErlNifEnv *hold_env;
} Transfer;

typedef struct {
    EndRegs regs;
    uint8_t *page;
    uint64_t physical;
    int pin;
    Transfer now, next;
} End;

static struct {
    volatile uint32_t *base;
    size_t size;
    uint32_t csr[CSR_COUNT];
    uint32_t pipelines, peek_stages, sys_clk_hz, physical;    /* physical: the registers' address */
    uint32_t *regs;
    unsigned reg_count;
    Mem *mems;
    unsigned mem_count;
    End ends[MAX_ENDS];
    unsigned end_count;
    Reader readers[MAX_READERS];
    unsigned reader_count;
    bool checked;    /* since the first interrupt/0: before it nothing is written, the design may be another */
    int *irq;    /* a resource: the uio device's file, readable once the interrupt has come */
} dev;

static ErlNifRWLock *attached;
static ErlNifMutex *sequence;
static ErlNifMutex *end_locks[MAX_ENDS];
static ErlNifMutex *storage_lock;
static ErlNifResourceType *irq_type;
static ErlNifResourceType *data_type;
static void end_transfers_release(End *end);

/* endpoints given to engines: /dev/ehls_usb's file, -1 once they are given back, and of each the address and where its engine's
 * register `run` is. `usb_lock` for them all, and the list of
 * those not given back. Taken after `attached`, if both. */
#define TAKEN_MAX 2     /* an IN and an OUT */
typedef struct Taken {
    int fd;
    unsigned count;
    uint32_t endpoint[TAKEN_MAX], run[TAKEN_MAX];
    struct Taken *next;
} Taken;
static ErlNifResourceType *taken_type;
static ErlNifMutex *usb_lock;
static Taken *taken_list;

#ifdef EHLS_NERVES_MODEL
#include "model.h"
#else
#define MAX_SPARE MAX_ENDS
static inline uint32_t bus_read(uint32_t at) { return dev.base[at / 4]; }
static inline void bus_write(uint32_t at, uint32_t v) { dev.base[at / 4] = v; }

/* What keeps the pages where they are: Linux may move a page of a process to another place (to make room in the memory it keeps
 * for the DMA of its drivers, CMA), locked or not, and an engine would go on with the old one. Buffers registered with an io_uring
 * are pinned for as long as it is open, and moved out of that memory first; nothing else of it is used. < 0: not there, errno */
static int pages_pin(uint8_t *at, size_t size)
{
    struct io_uring_params params = { 0 };
    int ring = (int) syscall(__NR_io_uring_setup, 1, &params);
    struct iovec all = { .iov_base = at, .iov_len = size };
    if (ring >= 0 && syscall(__NR_io_uring_register, ring, IORING_REGISTER_BUFFERS, &all, 1) < 0) {
        int why = errno;
        close(ring);
        errno = why;
        return -1;
    }
    return ring;
}

static void pages_free(uint8_t *at, unsigned count, int pin)
{
    munmap(at, (size_t) count * PAGE);
    close(pin);
}

/* `count` pages in a row here, at most 512, each one piece of physical memory: huge pages, which the kernel makes on demand and
 * takes back (EHLS.Nerves.FPGA lets it). Their addresses, once they are pinned, from /proc/self/pagemap (root only) */
static uint8_t *pages_new(unsigned count, uint64_t *physical, int *pin)
{
    size_t size = (size_t) count * PAGE;
    uint8_t *at = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB | MAP_POPULATE, -1, 0);
    if (at == MAP_FAILED) {
        return NULL;
    }
    /* (all there: a page missing would not be found by populating, which says nothing, but by touching it, with a signal) */
    *pin = pages_pin(at, size);
    if (*pin < 0) {
        int why = errno == EFAULT ? ENOMEM : errno;
        munmap(at, size);
        errno = why;
        return NULL;
    }
    int fd = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
    long small = sysconf(_SC_PAGESIZE);
    bool ok = fd >= 0;
    for (unsigned p = 0; p < count && ok; p++) {
        uint64_t entry = 0;
        ok = pread(fd, &entry, 8, (off_t) ((uintptr_t) (at + (size_t) p * PAGE) / small * 8)) == 8;
        physical[p] = (entry & ((1ull << 55) - 1)) * small;
        ok = ok && (entry >> 63) && physical[p] && physical[p] % PAGE == 0;
    }
    if (fd >= 0) {
        close(fd);
    }
    if (!ok) {
        pages_free(at, count, *pin);
        errno = EACCES;
        return NULL;
    }
    return at;
}

#ifdef __aarch64__
#define EACH_LINE(op, p, n)                                                                      \
    __asm__ volatile("dsb sy" ::: "memory");                                                     \
    for (uintptr_t a = (uintptr_t) (p); a < (uintptr_t) (p) + (n); a += LINE) {                  \
        __asm__ volatile("dc " op ", %0" :: "r"(a) : "memory");                                  \
    }                                                                                            \
    __asm__ volatile("dsb sy" ::: "memory")
#else
#define EACH_LINE(op, p, n) (void) (p), (void) (n)    /* no such board: it loads, and has no device to attach */
#endif

/* what the CPU wrote is in memory, for the engine to read */
static void cache_clean(uint8_t *p, size_t n) { EACH_LINE("cvac", p, n); }
/* nothing of these bytes is left in the caches, for the engine to write */
static void cache_drop(uint8_t *p, size_t n) { EACH_LINE("civac", p, n); }
/* what the engine wrote is what the CPU reads: a line the CPU has fetched ahead meanwhile goes */
static void cache_refetch(uint8_t *p, size_t n) { EACH_LINE("civac", p, n); }

/* The start and end of a BEAM binary need not be cache-line aligned. Clean every line it touches. */
static void cache_clean_range(uint8_t *p, size_t n)
{
    uintptr_t first = (uintptr_t) p & ~(uintptr_t) (LINE - 1);
    uintptr_t end = ((uintptr_t) p + n + LINE - 1) & ~(uintptr_t) (LINE - 1);
    if (end > first) {
        cache_clean((uint8_t *) first, end - first);
    }
}

/* Pin an arbitrary user range and get its DMA address only when every base page is physically adjacent. */
static bool pages_pin_contiguous(uint8_t *at, size_t size, uint64_t *physical, int *pin)
{
    long small = sysconf(_SC_PAGESIZE);
    uintptr_t address = (uintptr_t) at;
    if (small <= 0 || ((unsigned long) small & ((unsigned long) small - 1)) || !size || size > UINTPTR_MAX - address) {
        return false;
    }
    uintptr_t mask = (uintptr_t) small - 1;
    uintptr_t first = address & ~mask;
    uintptr_t last = (address + size - 1) & ~mask;
    size_t count = (last - first) / (size_t) small + 1;
    if (count > (SIZE_MAX / sizeof(uint64_t))) {
        return false;
    }

    int ring = pages_pin(at, size);
    if (ring < 0) {
        return false;
    }
    int fd = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
    uint64_t *entries = enif_alloc(count * sizeof(*entries));
    bool ok = fd >= 0 && entries;
    off_t offset = (off_t) ((uint64_t) (first / (uintptr_t) small) * sizeof(*entries));
    if (ok) {
        ok = pread(fd, entries, count * sizeof(*entries), offset) == (ssize_t) (count * sizeof(*entries));
    }
    uint64_t base = 0;
    for (size_t i = 0; i < count && ok; i++) {
        uint64_t entry = entries[i];
        uint64_t page = (entry & ((1ull << 55) - 1)) * (uint64_t) small;
        ok = (entry >> 63) && page;
        if (i == 0) {
            base = page;
        } else {
            ok = ok && page == base + (uint64_t) i * (uint64_t) small;
        }
    }
    if (entries) {
        enif_free(entries);
    }
    if (fd >= 0) {
        close(fd);
    }
    if (!ok) {
        close(ring);
        return false;
    }
    *physical = base + (address - first);
    *pin = ring;
    return true;
}

/* the uio device: a read takes note of the interrupt, a write of 1 lets the next one through */
static void irq_seen(int fd)
{
    int32_t count;
    (void) !read(fd, &count, sizeof(count));
}
static bool irq_unmask(int fd)
{
    int32_t on = 1;
    return write(fd, &on, sizeof(on)) == sizeof(on);
}

static int usb_open(void) { return open("/dev/ehls_usb", O_RDWR | O_CLOEXEC); }
static int usb_add(int fd, struct ehls_usb_take *t) { return ioctl(fd, EHLS_USB_TAKE, t); }
/* the kernel starts the engine: only it knows that the endpoint is still there */
static int usb_start(int fd, uint32_t endpoint) { return ioctl(fd, EHLS_USB_RUN, (unsigned long) endpoint); }
/* (the kernel stops the engines first) */
static void usb_close(int fd) { close(fd); }
#endif

static inline uint32_t get(int r) { return bus_read(dev.csr[r]); }
static inline void put(int r, uint32_t v) { bus_write(dev.csr[r], v); }
static inline bool has(int r) { return dev.csr[r] != NONE; }

static ERL_NIF_TERM atom(ErlNifEnv *env, const char *s) { return enif_make_atom(env, s); }
static ERL_NIF_TERM raise(ErlNifEnv *env, const char *s) { return enif_raise_exception(env, atom(env, s)); }

/* An integer's low 32 bits, as the runtime takes a value: -2^63 to 2^64-1. */
static bool low32(ErlNifEnv *env, ERL_NIF_TERM t, uint32_t *v)
{
    ErlNifSInt64 s;
    ErlNifUInt64 u;
    if (enif_get_int64(env, t, &s)) {
        *v = (uint32_t) s;
        return true;
    }
    if (enif_get_uint64(env, t, &u)) {
        *v = (uint32_t) u;
        return true;
    }
    return false;
}

/* A list of up to MAX_WORDS integers, all of it read before anything is written. */
static bool get_words(ErlNifEnv *env, ERL_NIF_TERM list, uint32_t *v, unsigned *n)
{
    ERL_NIF_TERM head;
    for (*n = 0; enif_get_list_cell(env, list, &head, &list); (*n)++) {
        if (*n == MAX_WORDS || !low32(env, head, &v[*n])) {
            return false;
        }
    }
    return enif_is_empty_list(env, list);
}

static ERL_NIF_TERM make_words(ErlNifEnv *env, const uint32_t *v, unsigned n)
{
    ERL_NIF_TERM list = enif_make_list(env, 0);
    while (n--) {
        list = enif_make_list_cell(env, enif_make_uint(env, v[n]), list);
    }
    return list;
}

typedef ERL_NIF_TERM (*Body)(ErlNifEnv *, const ERL_NIF_TERM[]);

/* A body with the FPGA attached for as long as it runs, `whole` also alone among the sequences. */
static ERL_NIF_TERM with_fpga(ErlNifEnv *env, const ERL_NIF_TERM argv[], Body body, bool whole)
{
    enif_rwlock_rlock(attached);
    ERL_NIF_TERM r;
    if (!dev.base) {
        r = raise(env, "fpga_not_loaded");
    } else {
        if (whole) {
            enif_mutex_lock(sequence);
        }
        r = body(env, argv);
        if (whole) {
            enif_mutex_unlock(sequence);
        }
    }
    enif_rwlock_runlock(attached);
    return r;
}

/* ---- attach / detach ---- */

static void settle(void)
{
    ErlNifTime until = enif_monotonic_time(ERL_NIF_USEC) + SETTLE_US;
    while (enif_monotonic_time(ERL_NIF_USEC) <= until) {
    }
}

/* with usb_lock; once */
static void taken_close(Taken *t)
{
    if (t->fd < 0) {
        return;
    }
    usb_close(t->fd);
    t->fd = -1;
    for (Taken **p = &taken_list; *p; p = &(*p)->next) {
        if (*p == t) {
            *p = t->next;
            break;
        }
    }
    enif_release_resource(t);       /* usb_take's */
}

/* whether it reads nothing any more, by then; with `hold` set it takes no further range */
static bool reader_idle(const Reader *r, ErlNifTime wait_us)
{
    ErlNifTime until = enif_monotonic_time(ERL_NIF_USEC) + wait_us;
    while (bus_read(r->regs.busy) & 1) {
        if (enif_monotonic_time(ERL_NIF_USEC) >= until) {
            return false;
        }
    }
    return true;
}

/* The circuits stopped, so that a range nobody takes the elements of ends too, and the tables empty. A reader that goes on all the
 * same keeps its pages for good: they are not another's while it reads them. */
static void readers_off(void)
{
    if (!dev.reader_count) {
        return;
    }
    put(PIPE_ENABLE, 0);
    for (unsigned n = 0; n < dev.reader_count; n++) {
        bus_write(dev.readers[n].regs.hold, 1);
    }
    settle();
    for (unsigned n = 0; n < dev.reader_count; n++) {
        Reader *r = &dev.readers[n];
        if (reader_idle(r, IDLE_US)) {
            bus_write(r->regs.size, 0);
            if (r->data) {
                enif_release_resource(r->data);
            }
        }
        r->data = NULL;
    }
}

/* With `attached` to write: an end's page. Those of the ends before a detach are kept for the next attach: once the memory is in
 * pieces the kernel may have no other */
static struct { uint8_t *page; uint64_t physical; int pin; } spare[MAX_ENDS];
static unsigned spare_count;

static bool end_page_new(End *end)
{
    if (spare_count) {
        spare_count--;
        end->page = spare[spare_count].page;
        end->physical = spare[spare_count].physical;
        end->pin = spare[spare_count].pin;
    } else {
        end->page = pages_new(1, &end->physical, &end->pin);
    }
    return end->page;
}

static void end_page_free(End *end)
{
    if (spare_count == MAX_SPARE) {
        pages_free(end->page, 1, end->pin);
        return;
    }
    spare[spare_count].page = end->page;
    spare[spare_count].physical = end->physical;
    spare[spare_count++].pin = end->pin;
}

/* the engines first: once their words have settled nothing writes to the pages any more */
static void unmap(ErlNifEnv *env)
{
    if (!dev.base) {
        return;
    }
    enif_mutex_lock(usb_lock);
    while (taken_list) {
        taken_close(taken_list);
    }
    enif_mutex_unlock(usb_lock);
    if (dev.checked) {
        if (dev.irq) {
            put(EV_ENABLE, 0);
        }
        for (unsigned e = 0; e < dev.end_count; e++) {
            bus_write(dev.ends[e].regs.enable, 0);
        }
        settle();
        readers_off();
    }
    for (unsigned e = 0; e < dev.end_count; e++) {
        end_transfers_release(&dev.ends[e]);
        end_page_free(&dev.ends[e]);
    }
    if (dev.irq) {
        enif_select(env, *dev.irq, ERL_NIF_SELECT_STOP, dev.irq, NULL, atom(env, "undefined"));
        enif_release_resource(dev.irq);
    }
#ifndef EHLS_NERVES_MODEL
    munmap((void *) dev.base, dev.size);
#endif
    enif_free(dev.regs);
    enif_free(dev.mems);
    memset(&dev, 0, sizeof(dev));
}

/* enif_select has let go of the file */
static void irq_stop(ErlNifEnv *env, void *obj, ErlNifEvent fd, int direct)
{
    (void) env;
    (void) obj;
    (void) direct;
    close(fd);
}

static ERL_NIF_TERM posix_error(ErlNifEnv *env, int e)
{
    return enif_make_tuple2(env, atom(env, "error"), atom(env, error_name(e)));
}

static bool words_of(ErlNifEnv *env, ERL_NIF_TERM bin, size_t item, ErlNifBinary *b)
{
    return enif_inspect_binary(env, bin, b) && b->size % item == 0;
}

static bool inside(uint32_t at, uint32_t bytes, size_t size)
{
    return at % 4 == 0 && at < size && bytes <= size - at;
}

/* attach(Path, Size, Csrs, Regs, Mems, Ends): the binaries of native 32-bit words EHLS.Nerves.Map.attach_args/1 makes. Csrs: the
 * offsets in the enum's order, then the number of instances and of states, the circuits' clock and the registers' physical address; Regs: offsets; Mems: offset, bytes, writable; Ends: EndRegs.
 * {error, {huge_pages, Had}} when there is no page for every end. */
static ERL_NIF_TERM nif_attach(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[])
{
    (void) argc;
    char path[256];
    ErlNifUInt64 size;
    ErlNifBinary csrs, regs, mems, ends, readers;
    if (enif_get_string(env, argv[0], path, sizeof(path), ERL_NIF_LATIN1) <= 0 || !enif_get_uint64(env, argv[1], &size) || size == 0
        || !words_of(env, argv[2], 4, &csrs) || csrs.size != 4 * (CSR_COUNT + 4)
        || !words_of(env, argv[3], 4, &regs) || !words_of(env, argv[4], sizeof(Mem), &mems)
        || !words_of(env, argv[5], sizeof(EndRegs), &ends) || ends.size / sizeof(EndRegs) > MAX_ENDS
        || !words_of(env, argv[6], sizeof(ReaderRegs), &readers) || readers.size / sizeof(ReaderRegs) > MAX_READERS) {
        return enif_make_badarg(env);
    }
    /* every address checked once here: the calls check numbers only */
    uint32_t w;
    for (size_t i = 0; i < CSR_COUNT; i++) {
        memcpy(&w, csrs.data + 4 * i, 4);
        if (w != NONE && !inside(w, 4, size)) {
            return enif_make_badarg(env);
        }
    }
    for (size_t i = 0; i < regs.size; i += 4) {
        memcpy(&w, regs.data + i, 4);
        if (!inside(w, 4, size)) {
            return enif_make_badarg(env);
        }
    }
    for (size_t i = 0; i < mems.size; i += sizeof(Mem)) {
        Mem m;
        memcpy(&m, mems.data + i, sizeof(m));
        if (m.bytes % 4 || !inside(m.offset, m.bytes, size)) {
            return enif_make_badarg(env);
        }
    }
    for (size_t i = 0; i < ends.size; i += 4) {
        memcpy(&w, ends.data + i, 4);
        if (!inside(w, 4, size)) {
            return enif_make_badarg(env);
        }
    }
    for (size_t i = 0; i < readers.size; i += 4) {
        memcpy(&w, readers.data + i, 4);
        if (!inside(w, 4, size)) {
            return enif_make_badarg(env);
        }
    }
    unsigned end_count = ends.size / sizeof(EndRegs);
    uint32_t ev[CSR_COUNT - EV_PENDING], sys_clk_hz;
    memcpy(ev, csrs.data + 4 * EV_PENDING, sizeof(ev));
    memcpy(&sys_clk_hz, csrs.data + 4 * (CSR_COUNT + 2), 4);
    bool events = ev[EVENTS_LEVEL - EV_PENDING] != NONE;
    for (unsigned i = 0; i < (events ? CSR_COUNT - EV_PENDING : end_count ? 2 : 0); i++) {
        if (ev[i] == NONE) {
            return enif_make_badarg(env);
        }
    }
    if (sys_clk_hz < 1000000) {
        return enif_make_badarg(env);
    }

    enif_rwlock_rwlock(attached);
    unmap(env);
    ERL_NIF_TERM error;
#ifdef EHLS_NERVES_MODEL
    int fd = model_open();
    void *base = model_memory(size);
    if (!base) {
        base = MAP_FAILED;
    }
#else
    int fd = open(path, O_RDWR | O_SYNC | O_CLOEXEC | O_NONBLOCK);
    void *base = fd < 0 ? MAP_FAILED : mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
#endif
    if (base == MAP_FAILED) {
        error = posix_error(env, errno);
        if (fd >= 0) {
            close(fd);
        }
        enif_rwlock_rwunlock(attached);
        return error;
    }
    for (unsigned e = 0; e < end_count; e++) {
        End *end = &dev.ends[e];
        memcpy(&end->regs, ends.data + e * sizeof(EndRegs), sizeof(EndRegs));
        if (!end_page_new(end)) {
            error = errno == ENOMEM ? enif_make_tuple2(env, atom(env, "error"), enif_make_tuple2(env, atom(env, "huge_pages"), enif_make_uint(env, e)))
                                    : posix_error(env, errno);
            while (e--) {
                end_page_free(&dev.ends[e]);
            }
#ifndef EHLS_NERVES_MODEL
            munmap(base, size);
#endif
            close(fd);
            memset(&dev, 0, sizeof(dev));
            enif_rwlock_rwunlock(attached);
            return error;
        }
    }
    dev.base = base;
    dev.size = size;
    dev.end_count = end_count;
    dev.reader_count = readers.size / sizeof(ReaderRegs);
    for (unsigned n = 0; n < dev.reader_count; n++) {
        memcpy(&dev.readers[n].regs, readers.data + n * sizeof(ReaderRegs), sizeof(ReaderRegs));
    }
    memcpy(dev.csr, csrs.data, 4 * CSR_COUNT);
    memcpy(&dev.pipelines, csrs.data + 4 * CSR_COUNT, 4);
    memcpy(&dev.peek_stages, csrs.data + 4 * (CSR_COUNT + 1), 4);
    dev.sys_clk_hz = sys_clk_hz;
    memcpy(&dev.physical, csrs.data + 4 * (CSR_COUNT + 3), 4);
    if (end_count || events) {
        dev.irq = enif_alloc_resource(irq_type, sizeof(*dev.irq));
        *dev.irq = fd;
    } else {
        close(fd);
    }
    dev.reg_count = regs.size / 4;
    dev.regs = enif_alloc(regs.size + 1);
    memcpy(dev.regs, regs.data, regs.size);
    dev.mem_count = mems.size / sizeof(Mem);
    dev.mems = enif_alloc(mems.size + 1);
    memcpy(dev.mems, mems.data, mems.size);
    enif_rwlock_rwunlock(attached);
    return atom(env, "ok");
}

static ERL_NIF_TERM nif_detach(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[])
{
    (void) argc;
    (void) argv;
    enif_rwlock_rwlock(attached);
    unmap(env);
    enif_rwlock_rwunlock(attached);
    return atom(env, "ok");
}

/* The low bytes of the words at Offset up to a zero one: LiteX's identifier. */
static ERL_NIF_TERM identifier(ErlNifEnv *env, const ERL_NIF_TERM argv[])
{
    unsigned at, n = 0;
    unsigned char text[256];
    if (!enif_get_uint(env, argv[0], &at) || !inside(at, sizeof(text) * 4, dev.size)) {
        return enif_make_badarg(env);
    }
    while (n < sizeof(text) && (text[n] = (unsigned char) bus_read(at + 4 * n))) {
        n++;
    }
    ERL_NIF_TERM bin;
    memcpy(enif_make_new_binary(env, n, &bin), text, n);
    return bin;
}

/* ---- instances ---- */

/* A start waits for the stop to have finished, bounded by one element's time; `timeout`: started all the same. */
static ERL_NIF_TERM pipe_enable(ErlNifEnv *env, const ERL_NIF_TERM argv[])
{
    unsigned p;
    bool on = enif_is_identical(argv[1], atom(env, "true"));
    if (!enif_get_uint(env, argv[0], &p) || p > 31 || p >= dev.pipelines || !(on || enif_is_identical(argv[1], atom(env, "false")))) {
        return enif_make_badarg(env);
    }
    uint32_t mask = get(PIPE_ENABLE);
    bool late = false;
    if (on && !(mask & (1u << p)) && has(PIPE_STOPPED)) {
        bool stopped = false;
        for (int polls = 0; !stopped && polls < 100000; polls++) {
            stopped = get(PIPE_STOPPED) & (1u << p);
        }
        late = !stopped;
    }
    put(PIPE_ENABLE, on ? mask | (1u << p) : mask & ~(1u << p));
    return atom(env, late ? "timeout" : "ok");
}

static ERL_NIF_TERM level_start(ErlNifEnv *env, const ERL_NIF_TERM argv[])
{
    unsigned level, p, n;
    uint32_t v[MAX_WORDS];
    if (!has(LEVEL_START) || !enif_get_uint(env, argv[0], &level) || level > 255 || !enif_get_uint(env, argv[1], &p) || p > 31
        || !get_words(env, argv[2], v, &n)) {
        return enif_make_badarg(env);
    }
    if (!(get(PIPE_ENABLE) & (1u << p))) {
        return atom(env, "stopped");
    }
    put(LEVEL_SEL, level);
    for (unsigned w = 0; w < n; w++) {
        put(LEVEL_WORD_SEL, w);
        put(LEVEL_WORD, v[w]);
    }
    put(LEVEL_START, 1);
    (void) get(LEVEL_ISSUED);    /* the count is registered: a clock later */
    return enif_make_uint(env, get(LEVEL_ISSUED));
}

static ERL_NIF_TERM end_push(ErlNifEnv *env, const ERL_NIF_TERM argv[])
{
    unsigned end, p, n;
    uint32_t v[MAX_WORDS];
    if (!has(PUSH) || !enif_get_uint(env, argv[0], &end) || end > 255 || !enif_get_uint(env, argv[1], &p) || p > 31
        || !get_words(env, argv[2], v, &n)) {
        return enif_make_badarg(env);
    }
    if (!(get(PIPE_ENABLE) & (1u << p))) {
        return atom(env, "stopped");
    }
    put(PUSH_SEL, end);
    (void) get(PUSH_ROOM);    /* registered: a clock after the selection */
    if (get(PUSH_ROOM) == 0) {
        return atom(env, "full");
    }
    for (unsigned w = 0; w < n; w++) {
        put(PUSH_WORD_SEL, w);
        put(PUSH_WORD, v[w]);
    }
    put(PUSH, 1);
    return atom(env, "ok");
}

/* ---- the CPU ends ---- */

/* The engine moves whole words and looks only at length's upper bits; the low 2 say how many bytes the last word does
 * not use, for the circuit that packs the elements. */
#define PAD(len) ((0u - (len)) & 3u)
#define WHOLE(len) (((len) + 3u) & ~3u)

static uint8_t *bytes_of(const End *end, const Transfer *t) { return end->page + t->half * HALF; }

/* Keep a refc binary alive in its own environment while the FPGA reads it. Heap binaries are copied on this
 * cross-environment copy, so their data pointer differs and they use the end's hugepage instead. */
static bool direct_input(ERL_NIF_TERM binary, const uint8_t *input, size_t len, Transfer *t)
{
#ifdef EHLS_NERVES_MODEL
    (void) binary;
    (void) input;
    (void) len;
    (void) t;
    return false;
#else
    if (len % 4 || ((uintptr_t) input & 3)) {
        return false;
    }
    ErlNifEnv *hold = enif_alloc_env();
    if (!hold) {
        return false;
    }
    ERL_NIF_TERM retained = enif_make_copy(hold, binary);
    ErlNifBinary copy;
    if (!enif_inspect_binary(hold, retained, &copy) || copy.data != input || copy.size != len) {
        enif_free_env(hold);
        return false;
    }
    uint64_t physical;
    int pin;
    if (!pages_pin_contiguous((uint8_t *) input, len, &physical, &pin)) {
        enif_free_env(hold);
        return false;
    }
    t->direct = true;
    t->physical = physical;
    t->pin = pin;
    t->hold_env = hold;
    cache_clean_range((uint8_t *) input, len);
    return true;
#endif
}

static void transfer_release(Transfer *t)
{
    if (t->direct) {
        close(t->pin);
        enif_free_env(t->hold_env);
    }
    memset(t, 0, sizeof(*t));
}

static void end_transfers_release(End *end)
{
    transfer_release(&end->now);
    transfer_release(&end->next);
}

/* end->now, from its first word */
static void engine_start(unsigned e)
{
    End *end = &dev.ends[e];
    uint64_t at = end->now.direct ? end->now.physical : end->physical + end->now.half * HALF;
    bus_write(end->regs.enable, 0);
    bus_write(end->regs.base, (uint32_t) at);
    bus_write(end->regs.base_high, (uint32_t) (at >> 32));
    bus_write(end->regs.length, WHOLE(end->now.len) | PAD(end->now.len));
    /* the event of the transfer before, if it was cancelled just as it finished */
    put(EV_PENDING, 1u << e);
    bus_write(end->regs.enable, 1);
}

/* A transfer for end argv[0] of instance argv[1], message {argv[2], argv[3], _}: `input` its bytes, or none and `len` of
 * its output. Started, or kept as the next one. */
static ERL_NIF_TERM transfer(ErlNifEnv *env, const ERL_NIF_TERM argv[], const uint8_t *input, size_t len, ERL_NIF_TERM input_term)
{
    unsigned e, p;
    if (!enif_get_uint(env, argv[0], &e) || e >= dev.end_count || !enif_get_uint(env, argv[1], &p) || p > 31
        || !enif_is_atom(env, argv[2]) || !enif_is_atom(env, argv[3]) || len == 0 || len > HALF) {
        return enif_make_badarg(env);
    }
    if (!dev.checked) {
        return raise(env, "fpga_not_loaded");
    }
    End *end = &dev.ends[e];
    Transfer t = { .busy = true, .output = !input, .name = argv[2], .tag = argv[3], .len = (uint32_t) len };
    enif_self(env, &t.owner);
    const char *answer = "ok";
    enif_mutex_lock(end_locks[e]);
    if (!(get(PIPE_ENABLE) & (1u << p))) {
        answer = "stopped";
    } else if (end->now.busy && (end->next.busy || (input && PAD(end->now.len) != PAD(t.len)))) {
        /* (the two pads: as on AtomVM; the circuit itself takes the pad together with the last word) */
        answer = "busy";
    } else {
        t.half = end->now.busy ? !end->now.half : 0;
        if (input) {
            if (!direct_input(input_term, input, len, &t)) {
                memcpy(bytes_of(end, &t), input, len);
                cache_clean(bytes_of(end, &t), WHOLE(t.len));
            }
        } else {
            cache_drop(bytes_of(end, &t), WHOLE(t.len));
        }
        if (end->now.busy) {
            end->next = t;
        } else {
            end->now = t;
            engine_start(e);
        }
    }
    enif_mutex_unlock(end_locks[e]);
    return atom(env, answer);
}

static ERL_NIF_TERM end_send(ErlNifEnv *env, const ERL_NIF_TERM argv[])
{
    ErlNifBinary b;
    return enif_inspect_binary(env, argv[4], &b) ? transfer(env, argv, b.data, b.size, argv[4]) : enif_make_badarg(env);
}

static ERL_NIF_TERM end_request(ErlNifEnv *env, const ERL_NIF_TERM argv[])
{
    unsigned n;
    return enif_get_uint(env, argv[4], &n) ? transfer(env, argv, NULL, n, atom(env, "undefined")) : enif_make_badarg(env);
}

static ERL_NIF_TERM end_cancel(ErlNifEnv *env, const ERL_NIF_TERM argv[])
{
    unsigned e;
    if (!enif_get_uint(env, argv[0], &e) || e >= dev.end_count) {
        return enif_make_badarg(env);
    }
    End *end = &dev.ends[e];
    enif_mutex_lock(end_locks[e]);
    if (end->now.busy) {
        bus_write(end->regs.enable, 0);
        settle();
    }
    end_transfers_release(end);
    enif_mutex_unlock(end_locks[e]);
    return atom(env, "ok");
}

/* The end's transfer, if it has finished: the next one started, then the message to the process that asked. */
static void finish(ErlNifEnv *env, unsigned e)
{
    End *end = &dev.ends[e];
    enif_mutex_lock(end_locks[e]);
    /* (cancelled and asked again since: the event is the old transfer's) */
    if (end->now.busy && (bus_read(end->regs.finished) & 1)) {
        Transfer done = end->now;
        end->now = end->next;
        memset(&end->next, 0, sizeof(end->next));
        if (end->now.busy) {
            engine_start(e);
        } else {
            bus_write(end->regs.enable, 0);
        }
        ErlNifEnv *to = enif_alloc_env();
        ERL_NIF_TERM value;
        if (done.output) {
            cache_refetch(bytes_of(end, &done), WHOLE(done.len));
            memcpy(enif_make_new_binary(to, done.len, &value), bytes_of(end, &done), done.len);
        } else {
            value = atom(to, "sent");
        }
        enif_send(env, &done.owner, to, enif_make_tuple3(to, done.name, done.tag, value));
        enif_free_env(to);
        transfer_release(&done);
    }
    enif_mutex_unlock(end_locks[e]);
}

/* ---- data the circuits read by themselves ---- */

/* the names of argv[0], their numbers in the circuits; if they are not there, `answer` says why */
static bool storage_readers(ErlNifEnv *env, const ERL_NIF_TERM argv[], unsigned *readers, unsigned *n, ERL_NIF_TERM *answer)
{
    ERL_NIF_TERM list = argv[0], head;
    if (!dev.base || !dev.checked) {
        *answer = raise(env, "fpga_not_loaded");
        return false;
    }
    for (*n = 0; enif_get_list_cell(env, list, &head, &list); (*n)++) {
        unsigned i = *n;
        if (i == MAX_READERS || !enif_get_uint(env, head, &readers[i]) || readers[i] >= dev.reader_count) {
            *n = 0;
            break;
        }
    }
    if (!*n || !enif_is_empty_list(env, list)) {
        *answer = enif_make_badarg(env);
        return false;
    }
    return true;
}

/* with `attached`: the data under these names, if no circuit reaches it now. *far: the circuits' port does not reach that far (its register holds
 * only the bits of an address there), and the names have nothing */
static bool storage_give(Data *data, size_t size, const unsigned *readers, unsigned n, bool *far)
{
    enif_mutex_lock(storage_lock);
    bool idle = true;
    *far = false;
    for (unsigned i = 0; i < n; i++) {
        bus_write(dev.readers[readers[i]].regs.hold, 1);
    }
    for (unsigned i = 0; i < n; i++) {
        idle = idle && reader_idle(&dev.readers[readers[i]], 0);
    }
    for (unsigned i = 0; i < n; i++) {
        Reader *r = &dev.readers[readers[i]];
        if (idle) {
            for (unsigned p = 0; p < data->count; p++) {
                bus_write(r->regs.page_index, p);
                bus_write(r->regs.page, (uint32_t) (data->physical[p] / PAGE));
                *far = *far || bus_read(r->regs.page) != data->physical[p] / PAGE;
            }
            bus_write(r->regs.size, *far ? 0 : (uint32_t) size);
            if (r->data) {
                enif_release_resource(r->data);
            }
            r->data = *far ? NULL : data;
            if (r->data) {
                enif_keep_resource(data);
            }
        }
        bus_write(r->regs.hold, 0);
    }
    enif_mutex_unlock(storage_lock);
    return idle;
}

/* memory of `size` bytes, `from` copied into it, or with NULL all 0; NULL where there is none, `answer` says why. The copy, long, without
 * `attached`: a detach that waits for it would have every other call wait too. */
static Data *data_new(ErlNifEnv *env, const uint8_t *from, size_t size, ERL_NIF_TERM *answer)
{
    unsigned count = (size + PAGE - 1) / PAGE;    /* none for no data */
    Data *data = enif_alloc_resource(data_type, sizeof(Data) + count * sizeof(data->physical[0]));
    data->size = size;
    data->count = count;
    data->at = NULL;
    data->lock = enif_mutex_create("ehls_data");
    if (count && data->lock) {
        data->at = pages_new(count, data->physical, &data->pin);    /* (all 0) */
    } else if (!data->lock) {
        errno = ENOMEM;
    }
    if (!data->lock || (count && !data->at)) {
        *answer = posix_error(env, errno);
        enif_release_resource(data);
        return NULL;
    }
    if (count && from) {
        memcpy(data->at, from, size);
    }
    for (unsigned p = 0; p < count; p++) {
        cache_clean(data->at + (size_t) p * PAGE, PAGE);
    }
    return data;
}

/* Memory of `size` bytes under these names in place of what they had, `from` copied into it, or with NULL all 0: {ok, Data}, {error, busy |
 * too_large | Posix}. */
static ERL_NIF_TERM storage_make(ErlNifEnv *env, const ERL_NIF_TERM argv[], const uint8_t *from, size_t size)
{
    unsigned readers[MAX_READERS], n;
    enif_rwlock_rlock(attached);
    ERL_NIF_TERM answer;
    bool good = storage_readers(env, argv, readers, &n, &answer);
    enif_rwlock_runlock(attached);
    if (!good) {
        return answer;
    }
    if (size > (size_t) READER_PAGES * PAGE) {
        return enif_make_tuple2(env, atom(env, "error"), atom(env, "too_large"));
    }
    Data *data = data_new(env, from, size, &answer);
    if (!data) {
        return answer;
    }
    /* (another FPGA may be there since) */
    enif_rwlock_rlock(attached);
    if (storage_readers(env, argv, readers, &n, &answer)) {
        bool far;
        answer = !storage_give(data, size, readers, n, &far) ? enif_make_tuple2(env, atom(env, "error"), atom(env, "busy"))
            : far ? enif_make_tuple2(env, atom(env, "error"), atom(env, "out_of_reach"))
            : enif_make_tuple2(env, atom(env, "ok"), !from ? enif_make_resource(env, data)
                                                    : size ? enif_make_resource_binary(env, data, data->at, size) : argv[1]);
    }
    enif_rwlock_runlock(attached);
    enif_release_resource(data);
    return answer;
}

/* storage_put([Name], Binary) -> {ok, Data}: a binary of the memory the circuits read */
static ERL_NIF_TERM nif_storage_put(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[])
{
    (void) argc;
    ErlNifBinary b;
    return enif_inspect_binary(env, argv[1], &b) ? storage_make(env, argv, b.data, b.size) : enif_make_badarg(env);
}

/* storage_new([Name], Bytes) -> {ok, Place}: for storage_get and storage_set */
static ERL_NIF_TERM nif_storage_new(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[])
{
    (void) argc;
    ErlNifUInt64 size;
    return enif_get_uint64(env, argv[1], &size) && size ? storage_make(env, argv, NULL, size) : enif_make_badarg(env);
}

/* storage_make(Bytes) -> {ok, Place}: under no name yet, for storage_give, storage_get and storage_set. With an FPGA or without */
static ERL_NIF_TERM nif_storage_make(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[])
{
    (void) argc;
    ErlNifUInt64 size;
    if (!enif_get_uint64(env, argv[0], &size) || !size) {
        return enif_make_badarg(env);
    }
    if (size > (size_t) READER_PAGES * PAGE) {
        return enif_make_tuple2(env, atom(env, "error"), atom(env, "too_large"));
    }
    ERL_NIF_TERM answer;
    Data *data = data_new(env, NULL, size, &answer);
    if (data) {
        answer = enif_make_tuple2(env, atom(env, "ok"), enif_make_resource(env, data));
        enif_release_resource(data);
    }
    return answer;
}

/* storage_give([Name], Place) -> ok: a place's memory under these names; nothing to do, and no circuit held, where they have it already. Before each
 * call of a circuit (EHLS.Memory), so on an ordinary scheduler: a table's pages are at most some hundred writes */
static ERL_NIF_TERM nif_storage_give(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[])
{
    (void) argc;
    unsigned readers[MAX_READERS], n, others = 0;
    Data *data;
    if (!enif_get_resource(env, argv[1], data_type, (void **) &data) || !data->at) {
        return enif_make_badarg(env);
    }
    ERL_NIF_TERM answer;
    enif_rwlock_rlock(attached);
    if (storage_readers(env, argv, readers, &n, &answer)) {
        bool far = false;
        enif_mutex_lock(storage_lock);
        for (unsigned i = 0; i < n; i++) {
            if (dev.readers[readers[i]].data != data) {
                readers[others++] = readers[i];
            }
        }
        enif_mutex_unlock(storage_lock);
        answer = others && !storage_give(data, data->size, readers, others, &far) ? enif_make_tuple2(env, atom(env, "error"), atom(env, "busy"))
            : far ? enif_make_tuple2(env, atom(env, "error"), atom(env, "out_of_reach"))
            : atom(env, "ok");
    }
    enif_rwlock_runlock(attached);
    return answer;
}

/* storage_at([Name], Address, Bytes) -> ok: memory that is there already, from a physical address on, for the circuits only. Nobody here can tell
 * whether it is what the caller means */
static ERL_NIF_TERM nif_storage_at(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[])
{
    (void) argc;
    unsigned readers[MAX_READERS], n;
    ErlNifUInt64 physical, size;
    if (!enif_get_uint64(env, argv[1], &physical) || !physical || physical % PAGE || !enif_get_uint64(env, argv[2], &size) || !size
        || size > UINT64_MAX - physical) {
        return enif_make_badarg(env);
    }
    if (size > (size_t) READER_PAGES * PAGE) {
        return enif_make_tuple2(env, atom(env, "error"), atom(env, "too_large"));
    }
    unsigned count = (size + PAGE - 1) / PAGE;
    Data *data = enif_alloc_resource(data_type, sizeof(Data) + count * sizeof(data->physical[0]));
    *data = (Data) { .size = size, .count = count };    /* (no `at`: it is not given back) */
    for (unsigned p = 0; p < count; p++) {
        data->physical[p] = physical + (uint64_t) p * PAGE;
    }
    ERL_NIF_TERM answer;
    enif_rwlock_rlock(attached);
    if (storage_readers(env, argv, readers, &n, &answer)) {
        bool far;
        answer = !storage_give(data, size, readers, n, &far) ? enif_make_tuple2(env, atom(env, "error"), atom(env, "busy"))
            : far ? enif_make_tuple2(env, atom(env, "error"), atom(env, "out_of_reach"))
            : atom(env, "ok");
    }
    enif_rwlock_runlock(attached);
    enif_release_resource(data);
    return answer;
}

/* the bytes from argv[1] on, `n` of them, of the place argv[0]; if they are not there NULL */
static Data *place_of(ErlNifEnv *env, const ERL_NIF_TERM argv[], size_t n, size_t *at)
{
    Data *data;
    ErlNifUInt64 from;
    if (!enif_get_resource(env, argv[0], data_type, (void **) &data) || !enif_get_uint64(env, argv[1], &from) || from > data->size
        || n > data->size - from) {
        return NULL;
    }
    *at = from;
    return data;
}

/* the whole lines of the caches that `n` bytes from `at` on are in */
#define LINES_AT(at) ((at) / LINE * LINE)
#define LINES(at, n) (((at) + (n) + LINE - 1) / LINE * LINE - LINES_AT(at))

/* of the `n` bytes from `at` on those done in one go, to the end of a line: a call that has a scheduler waits for no more than these */
static size_t piece(size_t at, size_t n)
{
    size_t most = LONG_COPY - at % LINE;
    return n < most ? n : most;
}

/* storage_get(Place, At, Bytes) -> Binary. The place is there as long as somebody has the term, with an FPGA or without */
static ERL_NIF_TERM storage_get(ErlNifEnv *env, const ERL_NIF_TERM argv[])
{
    ErlNifUInt64 n;
    size_t at;
    Data *data = enif_get_uint64(env, argv[2], &n) ? place_of(env, argv, n, &at) : NULL;
    if (!data) {
        return enif_make_badarg(env);
    }
    ERL_NIF_TERM bin;
    uint8_t *to = enif_make_new_binary(env, n, &bin);
    while (n) {
        size_t some = piece(at, n);
        enif_mutex_lock(data->lock);
        cache_refetch(data->at + LINES_AT(at), LINES(at, some));
        memcpy(to, data->at + at, some);
        enif_mutex_unlock(data->lock);
        to += some;
        at += some;
        n -= some;
    }
    return bin;
}

/* storage_set(Place, At, Binary) -> ok. The first and the last line of the caches may have other bytes, which circuits wrote: as they are in
 * the memory now they go back to it */
static ERL_NIF_TERM storage_set(ErlNifEnv *env, const ERL_NIF_TERM argv[])
{
    ErlNifBinary b;
    size_t at;
    Data *data = enif_inspect_binary(env, argv[2], &b) ? place_of(env, argv, b.size, &at) : NULL;
    if (!data) {
        return enif_make_badarg(env);
    }
    const uint8_t *from = b.data;
    for (size_t n = b.size; n;) {
        size_t some = piece(at, n);
        enif_mutex_lock(data->lock);
        cache_refetch(data->at + LINES_AT(at), LINE);
        cache_refetch(data->at + LINES_AT(at + some - 1), LINE);
        memcpy(data->at + at, from, some);
        cache_clean(data->at + LINES_AT(at), LINES(at, some));
        enif_mutex_unlock(data->lock);
        from += some;
        at += some;
        n -= some;
    }
    return atom(env, "ok");
}

/* neither a reader nor a process has it any more */
static void data_free(ErlNifEnv *env, void *obj)
{
    (void) env;
    Data *data = obj;
    if (data->at) {
        pages_free(data->at, data->count, data->pin);
    }
    if (data->lock) {
        enif_mutex_destroy(data->lock);
    }
}

/* The events in the FPGA's queue, oldest first: {Topic, Value, Us}, the value's word as it is and when it came on
 * erlang:monotonic_time(microsecond)'s clock. */
static ERL_NIF_TERM events_take(ErlNifEnv *env)
{
    struct { uint32_t topic, value, time; } taken[MAX_EVENTS];
    unsigned n = 0;
    while (n < MAX_EVENTS && get(EVENTS_LEVEL)) {
        taken[n].topic = get(EVENTS_TOPIC);
        taken[n].value = get(EVENTS_VALUE);
        taken[n].time = get(EVENTS_TIME);
        put(EVENTS_POP, 1);
        n++;
    }
    ERL_NIF_TERM list = enif_make_list(env, 0);
    if (n == 0) {
        return list;
    }
    /* the two clocks read together: of three tries, that in which this thread was held up the least */
    ErlNifTime us = 0, best = 0;
    uint32_t now = 0;
    for (int i = 0; i < 3; i++) {
        ErlNifTime before = enif_monotonic_time(ERL_NIF_USEC);
        uint32_t cycles = get(EVENTS_NOW);
        ErlNifTime after = enif_monotonic_time(ERL_NIF_USEC);
        if (i == 0 || after - before < best) {
            best = after - before;
            us = after;
            now = cycles;
        }
    }
    while (n--) {
        ErlNifTime ago = (ErlNifTime) (uint32_t) (now - taken[n].time) * 1000000 / dev.sys_clk_hz;
        list = enif_make_list_cell(env, enif_make_tuple3(env, enif_make_uint(env, taken[n].topic), enif_make_uint(env, taken[n].value),
                                                         enif_make_int64(env, us - ago)), list);
    }
    return list;
}

/* interrupt() -> {ok, Events}: the transfers that have finished, the events that have come, then the interrupt again,
 * once: {select, _, _, ready_input} to the calling process when it comes. The first call lets the interrupt come. */
static ERL_NIF_TERM interrupt(ErlNifEnv *env, const ERL_NIF_TERM argv[])
{
    (void) argv;
    if (!dev.irq) {
        dev.checked = true;
        return enif_make_tuple2(env, atom(env, "ok"), enif_make_list(env, 0));    /* no source: nothing to wait for */
    }
    irq_seen(*dev.irq);
    uint32_t bits = get(EV_PENDING);
    put(EV_PENDING, bits);
    for (unsigned e = 0; e < dev.end_count; e++) {
        if (bits & (1u << e)) {
            finish(env, e);
        }
    }
    ERL_NIF_TERM events = has(EVENTS_LEVEL) ? events_take(env) : enif_make_list(env, 0);
    if (!dev.checked) {
        /* a bit per end, then the queue's, set for as long as an event is in it */
        put(EV_ENABLE, ((1u << dev.end_count) - 1) | (has(EVENTS_LEVEL) ? 1u << dev.end_count : 0));
        dev.checked = true;
    }
    if (!irq_unmask(*dev.irq)) {
        return posix_error(env, errno);
    }
    return enif_select(env, *dev.irq, ERL_NIF_SELECT_READ, dev.irq, NULL, atom(env, "undefined")) < 0
        ? enif_make_tuple2(env, atom(env, "error"), atom(env, "select")) : enif_make_tuple2(env, atom(env, "ok"), events);
}

/* the bytes interrupt/0 may have to copy */
static size_t outputs_waiting(void)
{
    size_t n = 0;
    enif_rwlock_rlock(attached);
    for (unsigned e = 0; e < dev.end_count; e++) {
        enif_mutex_lock(end_locks[e]);
        n += dev.ends[e].now.busy && dev.ends[e].now.output ? dev.ends[e].now.len : 0;
        enif_mutex_unlock(end_locks[e]);
    }
    enif_rwlock_runlock(attached);
    return n;
}

/* ---- states ---- */

static void peek_words(uint32_t *v, unsigned n)
{
    for (unsigned w = 0; w < n; w++) {
        put(PEEK_SEL, w);
        (void) get(PEEK_VALUE);    /* the value is registered: a clock later */
        v[w] = get(PEEK_VALUE);
    }
}

/* The stage held, it finishes its element and takes no next one, and its state stays while it is read; one that does not
 * get through its element (its output not taken) changes at most once more: read until two readings agree. */
static ERL_NIF_TERM peek(ErlNifEnv *env, const ERL_NIF_TERM argv[])
{
    unsigned stage, n;
    uint32_t v[MAX_WORDS], again[MAX_WORDS];
    if (!has(PEEK_VALUE) || !enif_get_uint(env, argv[0], &stage) || stage >= dev.peek_stages || !enif_get_uint(env, argv[1], &n)
        || n < 1 || n >= MAX_WORDS) {
        return enif_make_badarg(env);
    }
    put(PEEK_STAGE, stage);
    put(PEEK_HOLD, 1);
    bool done = false;
    for (int polls = 0; !done && polls < 10000; polls++) {
        done = get(PEEK_DONE) & 1;
    }
    peek_words(v, n);
    for (int tries = 0; !done && tries < 3; tries++) {
        peek_words(again, n);
        done = memcmp(v, again, 4 * n) == 0;
        memcpy(v, again, 4 * n);
    }
    put(PEEK_HOLD, 0);
    return done ? make_words(env, v, n) : raise(env, "timeout");
}

static ERL_NIF_TERM mem_read(ErlNifEnv *env, const ERL_NIF_TERM argv[])
{
    unsigned stage, addr, n;
    if (!has(MEM_DATA) || !enif_get_uint(env, argv[0], &stage) || stage >= dev.peek_stages || !enif_get_uint(env, argv[1], &addr)
        || !enif_get_uint(env, argv[2], &n) || n < 1 || n > 65536 || addr > 65536 - n) {
        return enif_make_badarg(env);
    }
    put(PEEK_STAGE, stage);
    ERL_NIF_TERM list = enif_make_list(env, 0);
    while (n--) {
        put(MEM_ADDR, addr + n);
        int polls = 0;
        while (!(get(MEM_DONE) & 1)) {
            if (++polls > 100000) {
                return enif_make_badarg(env);    /* never set: the stage has no memory */
            }
        }
        list = enif_make_list_cell(env, enif_make_uint(env, get(MEM_DATA)), list);
    }
    return list;
}

/* ---- the block packages' registers and memories ---- */

static ERL_NIF_TERM reg_read(ErlNifEnv *env, const ERL_NIF_TERM argv[])
{
    unsigned r;
    if (!enif_get_uint(env, argv[0], &r) || r >= dev.reg_count) {
        return enif_make_badarg(env);
    }
    return enif_make_uint(env, bus_read(dev.regs[r]));
}

static ERL_NIF_TERM reg_write(ErlNifEnv *env, const ERL_NIF_TERM argv[])
{
    unsigned r;
    uint32_t v;
    if (!enif_get_uint(env, argv[0], &r) || r >= dev.reg_count || !low32(env, argv[1], &v)) {
        return enif_make_badarg(env);
    }
    bus_write(dev.regs[r], v);
    return atom(env, "ok");
}

static bool mem_range(ErlNifEnv *env, const ERL_NIF_TERM argv[], size_t bytes, uint32_t *at, const Mem **m)
{
    unsigned i, offset;
    if (!enif_get_uint(env, argv[0], &i) || i >= dev.mem_count || !enif_get_uint(env, argv[1], &offset)) {
        return false;
    }
    *m = &dev.mems[i];
    *at = (*m)->offset + offset;
    return offset % 4 == 0 && bytes % 4 == 0 && offset <= (*m)->bytes && bytes <= (*m)->bytes - offset;
}

static ERL_NIF_TERM memory_read(ErlNifEnv *env, const ERL_NIF_TERM argv[])
{
    unsigned n;
    uint32_t at;
    const Mem *m;
    if (!enif_get_uint(env, argv[2], &n) || !mem_range(env, argv, n, &at, &m)) {
        return enif_make_badarg(env);
    }
    ERL_NIF_TERM bin;
    unsigned char *data = enif_make_new_binary(env, n, &bin);
    for (unsigned i = 0; i < n; i += 4) {
        uint32_t w = bus_read(at + i);
        data[i] = w;
        data[i + 1] = w >> 8;
        data[i + 2] = w >> 16;
        data[i + 3] = w >> 24;
    }
    return bin;
}

static ERL_NIF_TERM memory_write(ErlNifEnv *env, const ERL_NIF_TERM argv[])
{
    ErlNifBinary b;
    uint32_t at;
    const Mem *m;
    if (!enif_inspect_binary(env, argv[2], &b) || !mem_range(env, argv, b.size, &at, &m) || !m->writable) {
        return enif_make_badarg(env);
    }
    for (size_t i = 0; i < b.size; i += 4) {
        const unsigned char *d = b.data + i;
        bus_write(at + i, d[0] | d[1] << 8 | d[2] << 16 | (uint32_t) d[3] << 24);
    }
    return atom(env, "ok");
}

/* ---- USB endpoints for engines ---- */

/* the process that took them is no more */
static void taken_down(ErlNifEnv *env, void *obj, ErlNifPid *pid, ErlNifMonitor *monitor)
{
    (void) env;
    (void) pid;
    (void) monitor;
    enif_mutex_lock(usb_lock);
    taken_close(obj);
    enif_mutex_unlock(usb_lock);
}

/* what the kernel answered, for the engine's registers */
static ERL_NIF_TERM usb_addresses(ErlNifEnv *env, const struct ehls_usb_take *t)
{
    const struct { const char *name; uint64_t value; } at[] = {
        { "transfer_ring", t->transfer_ring }, { "event_ring", t->event_ring }, { "buffer", t->buffer }, { "doorbell", t->doorbell },
        { "interrupter", t->interrupter }, { "doorbell_value", t->doorbell_value }, { "interrupter_number", t->interrupter_number },
        { "event_trbs", t->event_trbs },
    };
    ERL_NIF_TERM map = enif_make_new_map(env);
    for (unsigned i = 0; i < sizeof(at) / sizeof(*at); i++) {
        enif_make_map_put(env, map, atom(env, at[i].name), enif_make_uint64(env, at[i].value), &map);
    }
    return map;
}

/* with usb_lock: an engine has one endpoint at a time */
static bool usb_engine_busy(uint32_t run)
{
    if (bus_read(run) & 1) {
        return true;
    }
    for (Taken *t = taken_list; t; t = t->next) {
        for (unsigned i = 0; i < t->count; i++) {
            if (t->run[i] == run) {
                return true;
            }
        }
    }
    return false;
}

static ERL_NIF_TERM usb_take(ErlNifEnv *env, const ERL_NIF_TERM argv[])
{
    struct ehls_usb_take want = { 0 }, t[TAKEN_MAX];
    Taken new = { .fd = -1 };
    ERL_NIF_TERM list = argv[3], head;
    if (!enif_get_uint(env, argv[0], &want.bus) || !enif_get_uint(env, argv[1], &want.device)
        || !enif_get_uint(env, argv[2], &want.interface) || !enif_get_uint(env, argv[4], &want.buffers)
        || !enif_get_uint(env, argv[5], &want.buffer_size)) {
        return enif_make_badarg(env);
    }
    for (; enif_get_list_cell(env, list, &head, &list); new.count++) {
        const ERL_NIF_TERM *pair;
        int arity;
        unsigned run;
        if (new.count == TAKEN_MAX || !enif_get_tuple(env, head, &arity, &pair) || arity != 2
            || !enif_get_uint(env, pair[0], &new.endpoint[new.count]) || !enif_get_uint(env, pair[1], &run) || run >= dev.reg_count) {
            return enif_make_badarg(env);
        }
        new.run[new.count] = dev.regs[run];
    }
    if (!enif_is_empty_list(env, list) || !new.count) {
        return enif_make_badarg(env);
    }

    enif_mutex_lock(usb_lock);
    int e = 0;
    for (unsigned i = 0; i < new.count && !e; i++) {
        e = usb_engine_busy(new.run[i]) ? EBUSY : 0;
    }
    if (!e && (new.fd = usb_open()) < 0) {
        e = errno;
    }
    for (unsigned i = 0; i < new.count && !e; i++) {
        t[i] = want;
        t[i].endpoint = new.endpoint[i];
        t[i].run = (uint64_t) dev.physical + new.run[i];
        e = usb_add(new.fd, &t[i]) ? errno : 0;
    }
    if (e) {
        if (new.fd >= 0) {
            usb_close(new.fd);
        }
        enif_mutex_unlock(usb_lock);
        return posix_error(env, e);
    }
    Taken *taken = enif_alloc_resource(taken_type, sizeof(*taken));
    *taken = new;
    taken->next = taken_list;
    taken_list = taken;
    /* held until it is closed, whoever still knows it: it is the process' that took it */
    ERL_NIF_TERM term = enif_make_resource(env, taken), at[TAKEN_MAX];
    ErlNifPid self;
    if (enif_monitor_process(env, taken, enif_self(env, &self), NULL)) {
        taken_close(taken);     /* dead already */
    }
    enif_mutex_unlock(usb_lock);
    for (unsigned i = 0; i < new.count; i++) {
        at[i] = usb_addresses(env, &t[i]);
    }
    return enif_make_tuple3(env, atom(env, "ok"), term, enif_make_list_from_array(env, at, new.count));
}

static ERL_NIF_TERM usb_run(ErlNifEnv *env, const ERL_NIF_TERM argv[])
{
    Taken *taken;
    if (!enif_get_resource(env, argv[0], taken_type, (void **) &taken)) {
        return enif_make_badarg(env);
    }
    enif_mutex_lock(usb_lock);
    int e = taken->fd < 0 ? ENODEV : 0;
    for (unsigned i = 0; i < taken->count && !e; i++) {
        e = usb_start(taken->fd, taken->endpoint[i]) ? errno : 0;
    }
    enif_mutex_unlock(usb_lock);
    return e ? posix_error(env, e) : atom(env, "ok");
}

/* also once the FPGA is gone: detach has closed it */
static ERL_NIF_TERM nif_usb_give_back(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[])
{
    (void) argc;
    Taken *taken;
    if (!enif_get_resource(env, argv[0], taken_type, (void **) &taken)) {
        return enif_make_badarg(env);
    }
    enif_mutex_lock(usb_lock);
    taken_close(taken);
    enif_mutex_unlock(usb_lock);
    return atom(env, "ok");
}

/* ---- the table ---- */

#define NIF(name, whole)                                                                  \
    static ERL_NIF_TERM nif_##name(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[])   \
    {                                                                                     \
        (void) argc;                                                                      \
        return with_fpga(env, argv, name, whole);                                         \
    }

/* `long_one`: this call has much to move, and goes on on a dirty scheduler */
#define NIF_LONG(name, whole, long_one) NIF_MOVES(name, long_one, with_fpga(env, argv, name, whole))
#define NIF_MOVES(name, long_one, call)                                                   \
    static ERL_NIF_TERM nif_##name(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[])   \
    {                                                                                     \
        if ((long_one) && enif_thread_type() == ERL_NIF_THR_NORMAL_SCHEDULER) { \
            return enif_schedule_nif(env, #name, ERL_NIF_DIRTY_JOB_IO_BOUND, nif_##name, argc, argv); \
        }                                                                                 \
        return call;                                                                      \
    }

static unsigned uint_of(ErlNifEnv *env, ERL_NIF_TERM t)
{
    unsigned v = 0;
    return enif_get_uint(env, t, &v) ? v : 0;
}

static ErlNifUInt64 uint64_of(ErlNifEnv *env, ERL_NIF_TERM t)
{
    ErlNifUInt64 v = 0;
    return enif_get_uint64(env, t, &v) ? v : 0;
}

static size_t size_of(ErlNifEnv *env, ERL_NIF_TERM t)
{
    ErlNifBinary b;
    return enif_inspect_binary(env, t, &b) ? b.size : 0;
}

NIF(identifier, false)
NIF(pipe_enable, true)
NIF(level_start, true)
NIF(end_push, true)
NIF(peek, true)
NIF(reg_read, false)
NIF(reg_write, false)
NIF_LONG(mem_read, true, uint_of(env, argv[2]) * 3 > LONG_WORDS)
NIF_LONG(memory_read, false, uint_of(env, argv[2]) / 4 > LONG_WORDS)
NIF_LONG(memory_write, false, size_of(env, argv[2]) / 4 > LONG_WORDS)
NIF_LONG(end_send, false, size_of(env, argv[4]) > LONG_COPY)
NIF(end_request, false)
NIF_MOVES(storage_get, uint64_of(env, argv[2]) > LONG_COPY, storage_get(env, argv))
NIF_MOVES(storage_set, size_of(env, argv[2]) > LONG_COPY, storage_set(env, argv))
NIF(end_cancel, false)
NIF(usb_take, false)
NIF(usb_run, false)
NIF_LONG(interrupt, false, outputs_waiting() > LONG_COPY)

static int load(ErlNifEnv *env, void **priv, ERL_NIF_TERM info)
{
    (void) priv;
    (void) info;
    ErlNifResourceTypeInit irq_init = { .stop = irq_stop };
    irq_type = enif_open_resource_type_x(env, "ehls_irq", &irq_init, ERL_NIF_RT_CREATE, NULL);
    for (int e = 0; e < MAX_ENDS; e++) {
        end_locks[e] = enif_mutex_create("ehls_end");
        if (!end_locks[e]) {
            return -1;
        }
    }
    ErlNifResourceTypeInit data_init = { .dtor = data_free };
    data_type = enif_open_resource_type_x(env, "ehls_data", &data_init, ERL_NIF_RT_CREATE, NULL);
    ErlNifResourceTypeInit taken_init = { .down = taken_down };
    taken_type = enif_open_resource_type_x(env, "ehls_usb_taken", &taken_init, ERL_NIF_RT_CREATE, NULL);
    usb_lock = enif_mutex_create("ehls_usb");
    attached = enif_rwlock_create("ehls_attached");
    sequence = enif_mutex_create("ehls_sequence");
    storage_lock = enif_mutex_create("ehls_storage");
    return irq_type && data_type && taken_type && usb_lock && storage_lock && attached && sequence ? 0 : -1;
}

/* peek and pipe_enable may wait for a stage: up to 10,000 and 100,000 reads, so on dirty schedulers */
// ---- elements to bytes and back, as EHLS.pack/2 and EHLS.unpack/2: a value of n bits in 1, 2, 4 or 8 bytes, the lowest first, cut to its bits
// and, of a signed one (a layout below 0), its sign in the rest; a tuple one value after the other. A call does about PACK_PART bytes, the caller goes on.
// What is not understood here is `error`, and left to EHLS.

#define PACK_PART 32768

static size_t value_bytes(int bits)
{
    return bits <= 8 ? 1 : bits <= 16 ? 2 : bits <= 32 ? 4 : 8;
}

static uint64_t cut(uint64_t v, int bits, int is_signed)
{
    if (bits == 64)
        return v;
    uint64_t mask = (UINT64_C(1) << bits) - 1;
    v &= mask;
    return is_signed && v >> (bits - 1) ? v | ~mask : v;
}

// the bytes of an element; 0: no layout
static size_t layout_bytes(ErlNifEnv *env, ERL_NIF_TERM layout)
{
    int bits, n;
    const ERL_NIF_TERM *of;
    if (enif_get_int(env, layout, &bits))
        return bits != 0 && bits >= -64 && bits <= 64 ? value_bytes(abs(bits)) : 0;
    if (!enif_get_tuple(env, layout, &n, &of))
        return 0;
    size_t sum = 0;
    for (int i = 0; i < n; i++) {
        size_t one = layout_bytes(env, of[i]);
        if (one == 0)
            return 0;
        sum += one;
    }
    return sum;
}

static uint8_t *pack_value(ErlNifEnv *env, ERL_NIF_TERM x, ERL_NIF_TERM layout, uint8_t *to)
{
    int bits, n, m;
    const ERL_NIF_TERM *xs, *of;
    if (enif_get_int(env, layout, &bits)) {
        ErlNifSInt64 i;
        ErlNifUInt64 u;
        if (enif_get_int64(env, x, &i))
            u = (ErlNifUInt64)i;
        else if (!enif_get_uint64(env, x, &u))
            return NULL;
        uint64_t v = cut(u, abs(bits), bits < 0);
        for (size_t k = value_bytes(abs(bits)); k > 0; k--, v >>= 8)
            *to++ = (uint8_t)v;
        return to;
    }
    if (!enif_get_tuple(env, layout, &m, &of) || !enif_get_tuple(env, x, &n, &xs) || n != m)
        return NULL;
    for (int i = 0; i < n && to; i++)
        to = pack_value(env, xs[i], of[i], to);
    return to;
}

// (list, layout): the binary, or {the first ones', the rest of the list}
static ERL_NIF_TERM nif_pack_part(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[])
{
    (void)argc;
    ERL_NIF_TERM error = enif_make_atom(env, "error"), rest = argv[0], x, next;
    size_t size = layout_bytes(env, argv[1]);
    if (size == 0)
        return error;
    size_t most = PACK_PART / size + 1, n = 0;
    ErlNifBinary bin;
    if (!enif_alloc_binary(most * size, &bin))
        return error;
    uint8_t *to = bin.data;
    while (n < most && enif_get_list_cell(env, rest, &x, &next)) {
        to = pack_value(env, x, argv[1], to);
        if (!to) {
            enif_release_binary(&bin);
            return error;
        }
        rest = next;
        n++;
    }
    if ((n < most && !enif_is_empty_list(env, rest)) || !enif_realloc_binary(&bin, n * size)) {
        enif_release_binary(&bin);
        return error;
    }
    enif_consume_timeslice(env, (int)(1 + 20 * n / most));
    ERL_NIF_TERM out = enif_make_binary(env, &bin);
    return enif_is_empty_list(env, rest) ? out : enif_make_tuple2(env, out, rest);
}

static ERL_NIF_TERM unpack_value(ErlNifEnv *env, const uint8_t **from, ERL_NIF_TERM layout)
{
    int bits, n;
    const ERL_NIF_TERM *of;
    if (enif_get_int(env, layout, &bits)) {
        size_t bytes = value_bytes(abs(bits));
        uint64_t v = 0;
        for (size_t k = bytes; k > 0; k--)
            v = v << 8 | (*from)[k - 1];
        *from += bytes;
        v = cut(v, abs(bits), bits < 0);
        return bits < 0 ? enif_make_int64(env, (ErlNifSInt64)v) : enif_make_uint64(env, v);
    }
    // (layout_bytes has looked at it)
    enif_get_tuple(env, layout, &n, &of);
    ERL_NIF_TERM few[16], *xs = n <= 16 ? few : enif_alloc(n * sizeof(ERL_NIF_TERM));
    for (int i = 0; i < n; i++)
        xs[i] = unpack_value(env, from, of[i]);
    ERL_NIF_TERM t = enif_make_tuple_from_array(env, xs, n);
    if (xs != few)
        enif_free(xs);
    return t;
}

// (binary, the bytes not gone through, layout, list): the last ones of these bytes before the list, {the bytes left, the list}
static ERL_NIF_TERM nif_unpack_part(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[])
{
    (void)argc;
    ErlNifBinary bin;
    ErlNifUInt64 left;
    size_t size = layout_bytes(env, argv[2]);
    if (size == 0 || !enif_inspect_binary(env, argv[0], &bin) || !enif_get_uint64(env, argv[1], &left) || left > bin.size || left % size != 0)
        return enif_make_atom(env, "error");
    ERL_NIF_TERM list = argv[3];
    size_t most = PACK_PART / size + 1, n = 0;
    for (; n < most && left > 0; n++) {
        left -= size;
        const uint8_t *from = bin.data + left;
        ERL_NIF_TERM x = unpack_value(env, &from, argv[2]);
        list = enif_make_list_cell(env, x, list);
    }
    enif_consume_timeslice(env, (int)(1 + 20 * n / most));
    return enif_make_tuple2(env, enif_make_uint64(env, left), list);
}

static ErlNifFunc funcs[] = {
    { "pack_part", 2, nif_pack_part, 0 },
    { "unpack_part", 4, nif_unpack_part, 0 },
    { "attach", 7, nif_attach, ERL_NIF_DIRTY_JOB_IO_BOUND },
    { "detach", 0, nif_detach, ERL_NIF_DIRTY_JOB_IO_BOUND },
    { "identifier", 1, nif_identifier, 0 },
    { "pipe_enable", 2, nif_pipe_enable, ERL_NIF_DIRTY_JOB_IO_BOUND },
    { "level_start", 3, nif_level_start, 0 },
    { "end_push", 3, nif_end_push, 0 },
    { "end_send", 5, nif_end_send, 0 },
    { "end_request", 5, nif_end_request, 0 },
    { "storage_put", 2, nif_storage_put, ERL_NIF_DIRTY_JOB_IO_BOUND },
    { "storage_new", 2, nif_storage_new, ERL_NIF_DIRTY_JOB_IO_BOUND },
    { "storage_make", 1, nif_storage_make, ERL_NIF_DIRTY_JOB_IO_BOUND },
    { "storage_give", 2, nif_storage_give, 0 },
    { "storage_at", 3, nif_storage_at, ERL_NIF_DIRTY_JOB_IO_BOUND },
    { "storage_get", 3, nif_storage_get, 0 },
    { "storage_set", 3, nif_storage_set, 0 },
    { "end_cancel", 1, nif_end_cancel, 0 },
    { "interrupt", 0, nif_interrupt, 0 },
    { "usb_take", 6, nif_usb_take, ERL_NIF_DIRTY_JOB_IO_BOUND },
    { "usb_run", 1, nif_usb_run, ERL_NIF_DIRTY_JOB_IO_BOUND },
    { "usb_give_back", 1, nif_usb_give_back, ERL_NIF_DIRTY_JOB_IO_BOUND },
    { "peek", 2, nif_peek, ERL_NIF_DIRTY_JOB_IO_BOUND },
    { "mem_read", 3, nif_mem_read, 0 },
    { "reg_read", 1, nif_reg_read, 0 },
    { "reg_write", 2, nif_reg_write, 0 },
    { "memory_read", 3, nif_memory_read, 0 },
    { "memory_write", 3, nif_memory_write, 0 },
};

ERL_NIF_INIT(Elixir.EHLS.Nerves.IO, funcs, load, NULL, NULL, NULL)
