/*
 * For mix test: the hwstream registers modelled as hls_litex.py builds them, in place of a mapped device. Everything else
 * is plain memory. Each access gives the other threads a chance to run, so that a sequence that is not alone fails.
 *
 * Stage s's state is its words {1000 * s + w}; a stage of levels computes the sum of its words. Offsets as in the test's
 * map: register r of the enum at 4 * r.
 */
#include <sched.h>
#include <stdlib.h>

static struct {
    uint32_t level_word[4][MAX_WORDS], level_sum[4], issued[4];
    uint32_t push_word[MAX_WORDS], pushed[8], push_count;
    unsigned held;
} model;

static uint32_t model_words[1 << 16];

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
    uint32_t *w = model_words;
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
