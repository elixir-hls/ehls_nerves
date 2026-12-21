/*
 * EHLS.Nerves.IO's NIFs: what the functions elixir-hls generates call to use the circuits, over the LiteX SoC's
 * registers mapped into this process (a uio device of the overlay EHLS.Nerves.FPGA applies).
 *
 * The addresses come at run time (attach/5, the build's ehls_map.etf), so one library serves every circuit.
 *
 * Two locks. `attached` (read / write): every call holds it to read, so that detach/0, which unmaps, waits for the calls
 * running and none touches the FPGA once it has returned. `sequence`: a call that selects something and then reads or
 * writes it (peek, mem_read, level_start, end_push, pipe_enable) holds it throughout, as the BEAM runs several at once.
 */
#include <erl_nif.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/* the hwstream registers, in the order of EHLS.Nerves.Map's csrs/0 */
enum {
    PIPE_ENABLE, PIPE_STOPPED, LEVEL_SEL, LEVEL_WORD_SEL, LEVEL_WORD, LEVEL_START, LEVEL_ISSUED,
    PEEK_STAGE, PEEK_SEL, PEEK_VALUE, PEEK_HOLD, PEEK_DONE, MEM_ADDR, MEM_DATA, MEM_DONE,
    PUSH_SEL, PUSH_WORD_SEL, PUSH_WORD, PUSH, PUSH_ROOM, CSR_COUNT
};

#define NONE UINT32_MAX    /* a register this SoC does not have */
#define MAX_WORDS 256
#define LONG_WORDS 1000    /* more accesses than this: on a dirty scheduler (about 0.7 us each on the KR260) */

typedef struct {
    uint32_t offset, bytes, writable;
} Mem;

static struct {
    volatile uint32_t *base;
    size_t size;
    uint32_t csr[CSR_COUNT];
    uint32_t pipelines, peek_stages;
    uint32_t *regs;
    unsigned reg_count;
    Mem *mems;
    unsigned mem_count;
} dev;

static ErlNifRWLock *attached;
static ErlNifMutex *sequence;

#ifdef EHLS_NERVES_MODEL
#include "model.h"
#else
static inline uint32_t bus_read(uint32_t at) { return dev.base[at / 4]; }
static inline void bus_write(uint32_t at, uint32_t v) { dev.base[at / 4] = v; }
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

static void unmap(void)
{
    if (dev.base) {
#ifndef EHLS_NERVES_MODEL
        munmap((void *) dev.base, dev.size);
#endif
        enif_free(dev.regs);
        enif_free(dev.mems);
        memset(&dev, 0, sizeof(dev));
    }
}

static ERL_NIF_TERM posix_error(ErlNifEnv *env, int e)
{
    const char *name = e == ENOENT ? "enoent" : e == EACCES || e == EPERM ? "eacces" : e == ENODEV ? "enodev" : e == EINVAL ? "einval" : "eio";
    return enif_make_tuple2(env, atom(env, "error"), atom(env, name));
}

static bool words_of(ErlNifEnv *env, ERL_NIF_TERM bin, size_t item, ErlNifBinary *b)
{
    return enif_inspect_binary(env, bin, b) && b->size % item == 0;
}

static bool inside(uint32_t at, uint32_t bytes, size_t size)
{
    return at % 4 == 0 && at < size && bytes <= size - at;
}

/* attach(Path, Size, Csrs, Regs, Mems): the binaries of native 32-bit words EHLS.Nerves.Map.attach_args/1 makes. Csrs: the
 * offsets in the enum's order, then the number of instances and of states; Regs: offsets; Mems: offset, bytes, writable. */
static ERL_NIF_TERM nif_attach(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[])
{
    (void) argc;
    char path[256];
    ErlNifUInt64 size;
    ErlNifBinary csrs, regs, mems;
    if (enif_get_string(env, argv[0], path, sizeof(path), ERL_NIF_LATIN1) <= 0 || !enif_get_uint64(env, argv[1], &size) || size == 0
        || !words_of(env, argv[2], 4, &csrs) || csrs.size != 4 * (CSR_COUNT + 2)
        || !words_of(env, argv[3], 4, &regs) || !words_of(env, argv[4], sizeof(Mem), &mems)) {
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

#ifdef EHLS_NERVES_MODEL
    void *base = model_memory(size);
#else
    int fd = open(path, O_RDWR | O_SYNC | O_CLOEXEC);
    if (fd < 0) {
        return posix_error(env, errno);
    }
    void *base = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    int e = errno;
    close(fd);
    if (base == MAP_FAILED) {
        return posix_error(env, e);
    }
#endif
    if (!base) {
        return posix_error(env, EIO);
    }

    enif_rwlock_rwlock(attached);
    unmap();
    dev.base = base;
    dev.size = size;
    memcpy(dev.csr, csrs.data, 4 * CSR_COUNT);
    memcpy(&dev.pipelines, csrs.data + 4 * CSR_COUNT, 4);
    memcpy(&dev.peek_stages, csrs.data + 4 * (CSR_COUNT + 1), 4);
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
    unmap();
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

/* ---- the table ---- */

#define NIF(name, whole)                                                                  \
    static ERL_NIF_TERM nif_##name(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[])   \
    {                                                                                     \
        (void) argc;                                                                      \
        return with_fpga(env, argv, name, whole);                                         \
    }

/* `words`: how much this call has to move; a long one goes on on a dirty scheduler */
#define NIF_LONG(name, whole, words)                                                      \
    static ERL_NIF_TERM nif_##name(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[])   \
    {                                                                                     \
        if ((words) > LONG_WORDS && enif_thread_type() == ERL_NIF_THR_NORMAL_SCHEDULER) { \
            return enif_schedule_nif(env, #name, ERL_NIF_DIRTY_JOB_IO_BOUND, nif_##name, argc, argv); \
        }                                                                                 \
        return with_fpga(env, argv, name, whole);                                         \
    }

static unsigned uint_of(ErlNifEnv *env, ERL_NIF_TERM t)
{
    unsigned v = 0;
    return enif_get_uint(env, t, &v) ? v : 0;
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
NIF_LONG(mem_read, true, uint_of(env, argv[2]) * 3)
NIF_LONG(memory_read, false, uint_of(env, argv[2]) / 4)
NIF_LONG(memory_write, false, size_of(env, argv[2]) / 4)

static int load(ErlNifEnv *env, void **priv, ERL_NIF_TERM info)
{
    (void) env;
    (void) priv;
    (void) info;
    attached = enif_rwlock_create("ehls_attached");
    sequence = enif_mutex_create("ehls_sequence");
    return attached && sequence ? 0 : -1;
}

/* peek and pipe_enable may wait for a stage: up to 10,000 and 100,000 reads, so on dirty schedulers */
static ErlNifFunc funcs[] = {
    { "attach", 5, nif_attach, ERL_NIF_DIRTY_JOB_IO_BOUND },
    { "detach", 0, nif_detach, ERL_NIF_DIRTY_JOB_IO_BOUND },
    { "identifier", 1, nif_identifier, 0 },
    { "pipe_enable", 2, nif_pipe_enable, ERL_NIF_DIRTY_JOB_IO_BOUND },
    { "level_start", 3, nif_level_start, 0 },
    { "end_push", 3, nif_end_push, 0 },
    { "peek", 2, nif_peek, ERL_NIF_DIRTY_JOB_IO_BOUND },
    { "mem_read", 3, nif_mem_read, 0 },
    { "reg_read", 1, nif_reg_read, 0 },
    { "reg_write", 2, nif_reg_write, 0 },
    { "memory_read", 3, nif_memory_read, 0 },
    { "memory_write", 3, nif_memory_write, 0 },
};

ERL_NIF_INIT(Elixir.EHLS.Nerves.IO, funcs, load, NULL, NULL, NULL)
