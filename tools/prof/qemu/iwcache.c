/*
 * Copyright (C) 2021, Mahmoud Mandour <ma.mandourr@gmail.com>
 *
 * License: GNU GPL, version 2 or later.
 *   See the COPYING file in the top-level directory.
 */

#include <inttypes.h>
#include <stdio.h>
#include <glib.h>

#include <qemu-plugin.h>

#define STRTOLL(x) g_ascii_strtoll(x, NULL, 10)

/* iwcache (the IW Vita port, build 206): QEMU 8.2's contrib/plugins/cache.c, counting only while a vCPU is between the
   guest's calls of two marker functions (on=ADDR, off=ADDR: the replay's armrep_on / armrep_off around each picture),
   and counting each instruction's executions too, so the report has per-function instructions and misses. */
QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;
static uint64_t gate_on_addr, gate_off_addr;
static volatile int gate[256];
/* (lazy=1: nothing instrumented but the marker until the first armrep_on; then the plugin is reset (QEMU drops its
   translations) and everything instrumented from there: a whole game run reaches the measured steps at QEMU's full
   speed) */
static qemu_plugin_id_t s_id;
static int lazy, full, reset_asked;
static void vcpu_tb_trans(qemu_plugin_id_t id, struct qemu_plugin_tb *tb);
static void plugin_exit(qemu_plugin_id_t id, void *p);
static void after_reset(qemu_plugin_id_t id)
{
    full = 1;
    qemu_plugin_register_vcpu_tb_trans_cb(id, vcpu_tb_trans);
    qemu_plugin_register_atexit_cb(id, plugin_exit, NULL);
}
static void gate_on_cb(unsigned int vcpu_index, void *u)
{
    (void)u;
    gate[vcpu_index & 255] = 1;
    if (lazy && !full && !reset_asked) {
        reset_asked = 1;
        qemu_plugin_reset(s_id, after_reset);
    }
}
static void gate_off_cb(unsigned int vcpu_index, void *u) { (void)u; gate[vcpu_index & 255] = 0; }

static enum qemu_plugin_mem_rw rw = QEMU_PLUGIN_MEM_RW;

static GHashTable *miss_ht;

static GMutex hashtable_lock;
static GRand *rng;

static int limit;
static bool sys;

enum EvictionPolicy {
    LRU,
    FIFO,
    RAND,
};

enum EvictionPolicy policy;

/*
 * A CacheSet is a set of cache blocks. A memory block that maps to a set can be
 * put in any of the blocks inside the set. The number of block per set is
 * called the associativity (assoc).
 *
 * Each block contains the stored tag and a valid bit. Since this is not
 * a functional simulator, the data itself is not stored. We only identify
 * whether a block is in the cache or not by searching for its tag.
 *
 * In order to search for memory data in the cache, the set identifier and tag
 * are extracted from the address and the set is probed to see whether a tag
 * match occur.
 *
 * An address is logically divided into three portions: The block offset,
 * the set number, and the tag.
 *
 * The set number is used to identify the set in which the block may exist.
 * The tag is compared against all the tags of a set to search for a match. If a
 * match is found, then the access is a hit.
 *
 * The CacheSet also contains bookkeaping information about eviction details.
 */

typedef struct {
    uint64_t tag;
    bool valid;
} CacheBlock;

typedef struct {
    CacheBlock *blocks;
    uint64_t *lru_priorities;
    uint64_t lru_gen_counter;
    GQueue *fifo_queue;
} CacheSet;

typedef struct {
    CacheSet *sets;
    int num_sets;
    int cachesize;
    int assoc;
    int blksize_shift;
    uint64_t set_mask;
    uint64_t tag_mask;
    uint64_t accesses;
    uint64_t misses;
} Cache;

typedef struct {
    char *disas_str;
    const char *symbol;
    uint64_t addr;
    uint64_t l1_dmisses;
    uint64_t l1_imisses;
    uint64_t l2_misses;
    uint64_t execs;
    uint64_t ucyc;       /* (uncached=LO-HI: the modelled cycles of its accesses there, which bypass the caches) */
    uint64_t tlbw;       /* (tlb=on: the page-table walks its accesses / its fetch caused: the main TLB missed) */
    int leaf;            /* (leaf=LO-HI: inside one of the ranges, its costs go to the caller too) */
} InsnData;
/* (build 208) leaf=LO-HI (repeatable) and leafout=FILE: the instructions in those ranges (memcpy, say) counted for the
   last instruction executed outside them too (the call site, a BL or a tail call's B), "caller execs l1d l1i l2" a line */
static uint64_t leaf_lo[16], leaf_hi[16];
/* (build 208) uncached=LO-HI (repeatable): guest memory the Vita has uncached (the GPU's vertex arena and raw ring,
   placed there by IW_ARENA_AT): its accesses leave the caches alone and cost what the Vita's start-up bench measured,
   a store about a cycle a byte (the write buffer, ~440-530 MB/s), a load 40 cycles (~186 MB/s) */
static uint64_t unc_lo[8], unc_hi[8];
/* (build 225) tlb=on: the Cortex-A9's TLBs, 4 KB pages (the Vita's: build 120's bench found no bigger ones): a data and
   an instruction micro TLB (32 entries each, fully associative, round robin) in front of the main TLB (2-way, 64
   sets, unified, LRU); a main TLB miss is a page-table walk (the bench: a read a page apart over 32 MB ~180 ns more than
   one a line apart, ~80 cycles). Counted per instruction (tlbw) and in total; the caches are not touched by the walk. */
static int use_tlb;
#define UTLB_N 32
#define MTLB_SETS 64
static uint32_t s_dutlb[UTLB_N], s_iutlb[UTLB_N];   /* (page + 1; 0: empty) */
static int s_dutlb_next, s_iutlb_next;
static uint32_t s_dut_last, s_iut_last;
static uint32_t s_mtlb[MTLB_SETS][2];
static uint8_t s_mtlb_old[MTLB_SETS];   /* (the way to replace) */
static uint64_t tlb_dwalks, tlb_iwalks, tlb_dmain, tlb_imain;
/* 1: a walk (the main TLB missed); 0: a hit somewhere */
static int tlb_access(uint32_t *ut, int *next, uint32_t *last, uint64_t *mainhits, uint32_t page)
{
    uint32_t key = page + 1;
    if (key == *last) {
        return 0;
    }
    for (int k = 0; k < UTLB_N; k++) {
        if (ut[k] == key) {
            *last = key;
            return 0;
        }
    }
    ut[*next] = key;
    *next = (*next + 1) % UTLB_N;
    *last = key;
    uint32_t set = page & (MTLB_SETS - 1);
    if (s_mtlb[set][0] == key) {
        s_mtlb_old[set] = 1;
        (*mainhits)++;
        return 0;
    }
    if (s_mtlb[set][1] == key) {
        s_mtlb_old[set] = 0;
        (*mainhits)++;
        return 0;
    }
    s_mtlb[set][s_mtlb_old[set]] = key;
    s_mtlb_old[set] ^= 1;
    return 1;
}
static int n_unc;
static uint64_t unc_total;
static int n_leaf;
static char *leaf_file;
static GHashTable *caller_ht;
static GMutex caller_lock;
static InsnData *last_out[256], *cur_c[256];
static InsnData *caller_of(unsigned int v)
{
    InsnData *c = cur_c[v & 255];
    if (c) {
        return c;
    }
    uint64_t a = last_out[v & 255] ? last_out[v & 255]->addr : 0;
    g_mutex_lock(&caller_lock);
    c = g_hash_table_lookup(caller_ht, GUINT_TO_POINTER(a));
    if (!c) {
        c = g_new0(InsnData, 1);
        c->addr = a;
        g_hash_table_insert(caller_ht, GUINT_TO_POINTER(a), c);
    }
    g_mutex_unlock(&caller_lock);
    cur_c[v & 255] = c;
    return c;
}

void (*update_hit)(Cache *cache, int set, int blk);
void (*update_miss)(Cache *cache, int set, int blk);

void (*metadata_init)(Cache *cache);
void (*metadata_destroy)(Cache *cache);

static int cores;
static Cache **l1_dcaches, **l1_icaches;

static bool use_l2;
static Cache **l2_ucaches;

static GMutex *l1_dcache_locks;
static GMutex *l1_icache_locks;
static GMutex *l2_ucache_locks;

static uint64_t l1_dmem_accesses;
static uint64_t l1_imem_accesses;
static uint64_t l1_imisses;
static uint64_t l1_dmisses;

static uint64_t l2_mem_accesses;
static uint64_t l2_misses;

static int pow_of_two(int num)
{
    g_assert((num & (num - 1)) == 0);
    int ret = 0;
    while (num /= 2) {
        ret++;
    }
    return ret;
}

/*
 * LRU evection policy: For each set, a generation counter is maintained
 * alongside a priority array.
 *
 * On each set access, the generation counter is incremented.
 *
 * On a cache hit: The hit-block is assigned the current generation counter,
 * indicating that it is the most recently used block.
 *
 * On a cache miss: The block with the least priority is searched and replaced
 * with the newly-cached block, of which the priority is set to the current
 * generation number.
 */

static void lru_priorities_init(Cache *cache)
{
    int i;

    for (i = 0; i < cache->num_sets; i++) {
        cache->sets[i].lru_priorities = g_new0(uint64_t, cache->assoc);
        cache->sets[i].lru_gen_counter = 0;
    }
}

static void lru_update_blk(Cache *cache, int set_idx, int blk_idx)
{
    CacheSet *set = &cache->sets[set_idx];
    set->lru_priorities[blk_idx] = cache->sets[set_idx].lru_gen_counter;
    set->lru_gen_counter++;
}

static int lru_get_lru_block(Cache *cache, int set_idx)
{
    int i, min_idx, min_priority;

    min_priority = cache->sets[set_idx].lru_priorities[0];
    min_idx = 0;

    for (i = 1; i < cache->assoc; i++) {
        if (cache->sets[set_idx].lru_priorities[i] < min_priority) {
            min_priority = cache->sets[set_idx].lru_priorities[i];
            min_idx = i;
        }
    }
    return min_idx;
}

static void lru_priorities_destroy(Cache *cache)
{
    int i;

    for (i = 0; i < cache->num_sets; i++) {
        g_free(cache->sets[i].lru_priorities);
    }
}

/*
 * FIFO eviction policy: a FIFO queue is maintained for each CacheSet that
 * stores accesses to the cache.
 *
 * On a compulsory miss: The block index is enqueued to the fifo_queue to
 * indicate that it's the latest cached block.
 *
 * On a conflict miss: The first-in block is removed from the cache and the new
 * block is put in its place and enqueued to the FIFO queue.
 */

static void fifo_init(Cache *cache)
{
    int i;

    for (i = 0; i < cache->num_sets; i++) {
        cache->sets[i].fifo_queue = g_queue_new();
    }
}

static int fifo_get_first_block(Cache *cache, int set)
{
    GQueue *q = cache->sets[set].fifo_queue;
    return GPOINTER_TO_INT(g_queue_pop_tail(q));
}

static void fifo_update_on_miss(Cache *cache, int set, int blk_idx)
{
    GQueue *q = cache->sets[set].fifo_queue;
    g_queue_push_head(q, GINT_TO_POINTER(blk_idx));
}

static void fifo_destroy(Cache *cache)
{
    int i;

    for (i = 0; i < cache->num_sets; i++) {
        g_queue_free(cache->sets[i].fifo_queue);
    }
}

static inline uint64_t extract_tag(Cache *cache, uint64_t addr)
{
    return addr & cache->tag_mask;
}

static inline uint64_t extract_set(Cache *cache, uint64_t addr)
{
    return (addr & cache->set_mask) >> cache->blksize_shift;
}

static const char *cache_config_error(int blksize, int assoc, int cachesize)
{
    if (cachesize % blksize != 0) {
        return "cache size must be divisible by block size";
    } else if (cachesize % (blksize * assoc) != 0) {
        return "cache size must be divisible by set size (assoc * block size)";
    } else {
        return NULL;
    }
}

static bool bad_cache_params(int blksize, int assoc, int cachesize)
{
    return (cachesize % blksize) != 0 || (cachesize % (blksize * assoc) != 0);
}

static Cache *cache_init(int blksize, int assoc, int cachesize)
{
    Cache *cache;
    int i;
    uint64_t blk_mask;

    /*
     * This function shall not be called directly, and hence expects suitable
     * parameters.
     */
    g_assert(!bad_cache_params(blksize, assoc, cachesize));

    cache = g_new(Cache, 1);
    cache->assoc = assoc;
    cache->cachesize = cachesize;
    cache->num_sets = cachesize / (blksize * assoc);
    cache->sets = g_new(CacheSet, cache->num_sets);
    cache->blksize_shift = pow_of_two(blksize);
    cache->accesses = 0;
    cache->misses = 0;

    for (i = 0; i < cache->num_sets; i++) {
        cache->sets[i].blocks = g_new0(CacheBlock, assoc);
    }

    blk_mask = blksize - 1;
    cache->set_mask = ((cache->num_sets - 1) << cache->blksize_shift);
    cache->tag_mask = ~(cache->set_mask | blk_mask);

    if (metadata_init) {
        metadata_init(cache);
    }

    return cache;
}

static Cache **caches_init(int blksize, int assoc, int cachesize)
{
    Cache **caches;
    int i;

    if (bad_cache_params(blksize, assoc, cachesize)) {
        return NULL;
    }

    caches = g_new(Cache *, cores);

    for (i = 0; i < cores; i++) {
        caches[i] = cache_init(blksize, assoc, cachesize);
    }

    return caches;
}

static int get_invalid_block(Cache *cache, uint64_t set)
{
    int i;

    for (i = 0; i < cache->assoc; i++) {
        if (!cache->sets[set].blocks[i].valid) {
            return i;
        }
    }

    return -1;
}

static int get_replaced_block(Cache *cache, int set)
{
    switch (policy) {
    case RAND:
        return g_rand_int_range(rng, 0, cache->assoc);
    case LRU:
        return lru_get_lru_block(cache, set);
    case FIFO:
        return fifo_get_first_block(cache, set);
    default:
        g_assert_not_reached();
    }
}

static int in_cache(Cache *cache, uint64_t addr)
{
    int i;
    uint64_t tag, set;

    tag = extract_tag(cache, addr);
    set = extract_set(cache, addr);

    for (i = 0; i < cache->assoc; i++) {
        if (cache->sets[set].blocks[i].tag == tag &&
                cache->sets[set].blocks[i].valid) {
            return i;
        }
    }

    return -1;
}

/**
 * access_cache(): Simulate a cache access
 * @cache: The cache under simulation
 * @addr: The address of the requested memory location
 *
 * Returns true if the requested data is hit in the cache and false when missed.
 * The cache is updated on miss for the next access.
 */
static bool access_cache(Cache *cache, uint64_t addr)
{
    int hit_blk, replaced_blk;
    uint64_t tag, set;

    tag = extract_tag(cache, addr);
    set = extract_set(cache, addr);

    hit_blk = in_cache(cache, addr);
    if (hit_blk != -1) {
        if (update_hit) {
            update_hit(cache, set, hit_blk);
        }
        return true;
    }

    replaced_blk = get_invalid_block(cache, set);

    if (replaced_blk == -1) {
        replaced_blk = get_replaced_block(cache, set);
    }

    if (update_miss) {
        update_miss(cache, set, replaced_blk);
    }

    cache->sets[set].blocks[replaced_blk].tag = tag;
    cache->sets[set].blocks[replaced_blk].valid = true;

    return false;
}

static void vcpu_mem_access(unsigned int vcpu_index, qemu_plugin_meminfo_t info,
                            uint64_t vaddr, void *userdata)
{
    uint64_t effective_addr;
    struct qemu_plugin_hwaddr *hwaddr;
    int cache_idx;
    InsnData *insn;
    bool hit_in_l1;

    if (!gate[vcpu_index & 255]) {
        return;
    }
    if (use_tlb && tlb_access(s_dutlb, &s_dutlb_next, &s_dut_last, &tlb_dmain, (uint32_t)(vaddr >> 12))) {
        insn = userdata;
        insn->tlbw++;
        if (insn->leaf) {
            caller_of(vcpu_index)->tlbw++;
        }
        tlb_dwalks++;
    }
    for (int k = 0; k < n_unc; k++) {
        if (vaddr >= unc_lo[k] && vaddr < unc_hi[k]) {
            unsigned bytes = 1u << qemu_plugin_mem_size_shift(info);
            uint64_t cyc = qemu_plugin_mem_is_store(info) ? (bytes < 2 ? 2 : bytes) : 40;
            insn = userdata;
            __atomic_fetch_add(&insn->ucyc, cyc, __ATOMIC_RELAXED);
            if (insn->leaf) {
                caller_of(vcpu_index)->ucyc += cyc;
            }
            __atomic_fetch_add(&unc_total, cyc, __ATOMIC_RELAXED);
            return;
        }
    }
    hwaddr = qemu_plugin_get_hwaddr(info, vaddr);
    if (hwaddr && qemu_plugin_hwaddr_is_io(hwaddr)) {
        return;
    }

    effective_addr = hwaddr ? qemu_plugin_hwaddr_phys_addr(hwaddr) : vaddr;
    cache_idx = vcpu_index % cores;

    g_mutex_lock(&l1_dcache_locks[cache_idx]);
    hit_in_l1 = access_cache(l1_dcaches[cache_idx], effective_addr);
    if (!hit_in_l1) {
        insn = userdata;
        __atomic_fetch_add(&insn->l1_dmisses, 1, __ATOMIC_SEQ_CST);
        if (insn->leaf) {
            caller_of(vcpu_index)->l1_dmisses++;
        }
        l1_dcaches[cache_idx]->misses++;
    }
    l1_dcaches[cache_idx]->accesses++;
    g_mutex_unlock(&l1_dcache_locks[cache_idx]);

    if (hit_in_l1 || !use_l2) {
        /* No need to access L2 */
        return;
    }

    g_mutex_lock(&l2_ucache_locks[cache_idx]);
    if (!access_cache(l2_ucaches[cache_idx], effective_addr)) {
        insn = userdata;
        __atomic_fetch_add(&insn->l2_misses, 1, __ATOMIC_SEQ_CST);
        if (insn->leaf) {
            caller_of(vcpu_index)->l2_misses++;
        }
        l2_ucaches[cache_idx]->misses++;
    }
    l2_ucaches[cache_idx]->accesses++;
    g_mutex_unlock(&l2_ucache_locks[cache_idx]);
}

static void vcpu_insn_exec(unsigned int vcpu_index, void *userdata)
{
    uint64_t insn_addr;
    InsnData *insn;
    int cache_idx;
    bool hit_in_l1;

    if (!gate[vcpu_index & 255]) {
        return;
    }
    insn_addr = ((InsnData *) userdata)->addr;
    __atomic_fetch_add(&((InsnData *) userdata)->execs, 1, __ATOMIC_RELAXED);
    if (use_tlb && tlb_access(s_iutlb, &s_iutlb_next, &s_iut_last, &tlb_imain, (uint32_t)(insn_addr >> 12))) {
        ((InsnData *) userdata)->tlbw++;
        tlb_iwalks++;
    }
    if (n_leaf) {
        if (((InsnData *) userdata)->leaf) {
            caller_of(vcpu_index)->execs++;
        } else {
            last_out[vcpu_index & 255] = userdata;
            cur_c[vcpu_index & 255] = NULL;
        }
    }

    cache_idx = vcpu_index % cores;
    g_mutex_lock(&l1_icache_locks[cache_idx]);
    hit_in_l1 = access_cache(l1_icaches[cache_idx], insn_addr);
    if (!hit_in_l1) {
        insn = userdata;
        __atomic_fetch_add(&insn->l1_imisses, 1, __ATOMIC_SEQ_CST);
        if (insn->leaf) {
            caller_of(vcpu_index)->l1_imisses++;
        }
        l1_icaches[cache_idx]->misses++;
    }
    l1_icaches[cache_idx]->accesses++;
    g_mutex_unlock(&l1_icache_locks[cache_idx]);

    if (hit_in_l1 || !use_l2) {
        /* No need to access L2 */
        return;
    }

    g_mutex_lock(&l2_ucache_locks[cache_idx]);
    if (!access_cache(l2_ucaches[cache_idx], insn_addr)) {
        insn = userdata;
        __atomic_fetch_add(&insn->l2_misses, 1, __ATOMIC_SEQ_CST);
        if (insn->leaf) {
            caller_of(vcpu_index)->l2_misses++;
        }
        l2_ucaches[cache_idx]->misses++;
    }
    l2_ucaches[cache_idx]->accesses++;
    g_mutex_unlock(&l2_ucache_locks[cache_idx]);
}

static void vcpu_tb_trans(qemu_plugin_id_t id, struct qemu_plugin_tb *tb)
{
    size_t n_insns;
    size_t i;
    InsnData *data;

    n_insns = qemu_plugin_tb_n_insns(tb);
    if (lazy && !full) {
        for (i = 0; i < n_insns; i++) {
            struct qemu_plugin_insn *insn = qemu_plugin_tb_get_insn(tb, i);
            uint64_t a = (uint64_t) qemu_plugin_insn_vaddr(insn) & ~1ull;
            if (gate_on_addr && a == gate_on_addr) {
                qemu_plugin_register_vcpu_insn_exec_cb(insn, gate_on_cb, QEMU_PLUGIN_CB_NO_REGS, NULL);
            }
        }
        return;
    }
    for (i = 0; i < n_insns; i++) {
        struct qemu_plugin_insn *insn = qemu_plugin_tb_get_insn(tb, i);
        uint64_t effective_addr;

        if (sys) {
            effective_addr = (uint64_t) qemu_plugin_insn_haddr(insn);
        } else {
            effective_addr = (uint64_t) qemu_plugin_insn_vaddr(insn);
        }

        /*
         * Instructions might get translated multiple times, we do not create
         * new entries for those instructions. Instead, we fetch the same
         * entry from the hash table and register it for the callback again.
         */
        g_mutex_lock(&hashtable_lock);
        data = g_hash_table_lookup(miss_ht, GUINT_TO_POINTER(effective_addr));
        if (data == NULL) {
            data = g_new0(InsnData, 1);
            data->disas_str = qemu_plugin_insn_disas(insn);
            data->symbol = qemu_plugin_insn_symbol(insn);
            data->addr = effective_addr;
            for (int k = 0; k < n_leaf; k++) {
                if ((effective_addr & ~1ull) >= leaf_lo[k] && (effective_addr & ~1ull) < leaf_hi[k]) {
                    data->leaf = 1;
                }
            }
            g_hash_table_insert(miss_ht, GUINT_TO_POINTER(effective_addr),
                               (gpointer) data);
        }
        g_mutex_unlock(&hashtable_lock);

        if (gate_on_addr && (effective_addr & ~1ull) == gate_on_addr) {
            qemu_plugin_register_vcpu_insn_exec_cb(insn, gate_on_cb, QEMU_PLUGIN_CB_NO_REGS, NULL);
        }
        if (gate_off_addr && (effective_addr & ~1ull) == gate_off_addr) {
            qemu_plugin_register_vcpu_insn_exec_cb(insn, gate_off_cb, QEMU_PLUGIN_CB_NO_REGS, NULL);
        }
        qemu_plugin_register_vcpu_mem_cb(insn, vcpu_mem_access,
                                         QEMU_PLUGIN_CB_NO_REGS,
                                         rw, data);

        qemu_plugin_register_vcpu_insn_exec_cb(insn, vcpu_insn_exec,
                                               QEMU_PLUGIN_CB_NO_REGS, data);
    }
}

static void insn_free(gpointer data)
{
    InsnData *insn = (InsnData *) data;
    g_free(insn->disas_str);
    g_free(insn);
}

static void cache_free(Cache *cache)
{
    for (int i = 0; i < cache->num_sets; i++) {
        g_free(cache->sets[i].blocks);
    }

    if (metadata_destroy) {
        metadata_destroy(cache);
    }

    g_free(cache->sets);
    g_free(cache);
}

static void caches_free(Cache **caches)
{
    int i;

    for (i = 0; i < cores; i++) {
        cache_free(caches[i]);
    }
}

static void append_stats_line(GString *line,
                              uint64_t l1_daccess, uint64_t l1_dmisses,
                              uint64_t l1_iaccess, uint64_t l1_imisses,
                              uint64_t l2_access, uint64_t l2_misses)
{
    double l1_dmiss_rate = ((double) l1_dmisses) / (l1_daccess) * 100.0;
    double l1_imiss_rate = ((double) l1_imisses) / (l1_iaccess) * 100.0;

    g_string_append_printf(line, "%-14" PRIu64 " %-12" PRIu64 " %9.4lf%%"
                           "  %-14" PRIu64 " %-12" PRIu64 " %9.4lf%%",
                           l1_daccess,
                           l1_dmisses,
                           l1_daccess ? l1_dmiss_rate : 0.0,
                           l1_iaccess,
                           l1_imisses,
                           l1_iaccess ? l1_imiss_rate : 0.0);

    if (l2_access && l2_misses) {
        double l2_miss_rate =  ((double) l2_misses) / (l2_access) * 100.0;
        g_string_append_printf(line,
                               "  %-12" PRIu64 " %-11" PRIu64 " %10.4lf%%",
                               l2_access,
                               l2_misses,
                               l2_access ? l2_miss_rate : 0.0);
    }

    g_string_append(line, "\n");
}

static void sum_stats(void)
{
    int i;

    g_assert(cores > 1);
    for (i = 0; i < cores; i++) {
        l1_imisses += l1_icaches[i]->misses;
        l1_dmisses += l1_dcaches[i]->misses;
        l1_imem_accesses += l1_icaches[i]->accesses;
        l1_dmem_accesses += l1_dcaches[i]->accesses;

        if (use_l2) {
            l2_misses += l2_ucaches[i]->misses;
            l2_mem_accesses += l2_ucaches[i]->accesses;
        }
    }
}

static int dcmp(gconstpointer a, gconstpointer b)
{
    InsnData *insn_a = (InsnData *) a;
    InsnData *insn_b = (InsnData *) b;

    return insn_a->l1_dmisses < insn_b->l1_dmisses ? 1 : -1;
}

static int icmp(gconstpointer a, gconstpointer b)
{
    InsnData *insn_a = (InsnData *) a;
    InsnData *insn_b = (InsnData *) b;

    return insn_a->l1_imisses < insn_b->l1_imisses ? 1 : -1;
}

static int l2_cmp(gconstpointer a, gconstpointer b)
{
    InsnData *insn_a = (InsnData *) a;
    InsnData *insn_b = (InsnData *) b;

    return insn_a->l2_misses < insn_b->l2_misses ? 1 : -1;
}

static void log_stats(void)
{
    int i;
    Cache *icache, *dcache, *l2_cache;

    g_autoptr(GString) rep = g_string_new("core #, data accesses, data misses,"
                                          " dmiss rate, insn accesses,"
                                          " insn misses, imiss rate");

    if (use_l2) {
        g_string_append(rep, ", l2 accesses, l2 misses, l2 miss rate");
    }

    g_string_append(rep, "\n");

    for (i = 0; i < cores; i++) {
        g_string_append_printf(rep, "%-8d", i);
        dcache = l1_dcaches[i];
        icache = l1_icaches[i];
        l2_cache = use_l2 ? l2_ucaches[i] : NULL;
        append_stats_line(rep, dcache->accesses, dcache->misses,
                icache->accesses, icache->misses,
                l2_cache ? l2_cache->accesses : 0,
                l2_cache ? l2_cache->misses : 0);
    }

    if (cores > 1) {
        sum_stats();
        g_string_append_printf(rep, "%-8s", "sum");
        append_stats_line(rep, l1_dmem_accesses, l1_dmisses,
                l1_imem_accesses, l1_imisses,
                l2_cache ? l2_mem_accesses : 0, l2_cache ? l2_misses : 0);
    }

    g_string_append(rep, "\n");
    qemu_plugin_outs(rep->str);
}

static void log_top_insns(void)
{
    int i;
    GList *curr, *miss_insns;
    InsnData *insn;

    miss_insns = g_hash_table_get_values(miss_ht);
    miss_insns = g_list_sort(miss_insns, dcmp);
    g_autoptr(GString) rep = g_string_new("");
    g_string_append_printf(rep, "%s", "address, data misses, instruction\n");

    for (curr = miss_insns, i = 0; curr && i < limit; i++, curr = curr->next) {
        insn = (InsnData *) curr->data;
        g_string_append_printf(rep, "0x%" PRIx64, insn->addr);
        if (insn->symbol) {
            g_string_append_printf(rep, " (%s)", insn->symbol);
        }
        g_string_append_printf(rep, ", %" PRId64 ", %s\n",
                               insn->l1_dmisses, insn->disas_str);
    }

    miss_insns = g_list_sort(miss_insns, icmp);
    g_string_append_printf(rep, "%s", "\naddress, fetch misses, instruction\n");

    for (curr = miss_insns, i = 0; curr && i < limit; i++, curr = curr->next) {
        insn = (InsnData *) curr->data;
        g_string_append_printf(rep, "0x%" PRIx64, insn->addr);
        if (insn->symbol) {
            g_string_append_printf(rep, " (%s)", insn->symbol);
        }
        g_string_append_printf(rep, ", %" PRId64 ", %s\n",
                               insn->l1_imisses, insn->disas_str);
    }

    if (!use_l2) {
        goto finish;
    }

    miss_insns = g_list_sort(miss_insns, l2_cmp);
    g_string_append_printf(rep, "%s", "\naddress, L2 misses, instruction\n");

    for (curr = miss_insns, i = 0; curr && i < limit; i++, curr = curr->next) {
        insn = (InsnData *) curr->data;
        g_string_append_printf(rep, "0x%" PRIx64, insn->addr);
        if (insn->symbol) {
            g_string_append_printf(rep, " (%s)", insn->symbol);
        }
        g_string_append_printf(rep, ", %" PRId64 ", %s\n",
                               insn->l2_misses, insn->disas_str);
    }

finish:
    qemu_plugin_outs(rep->str);
    g_list_free(miss_insns);
}

typedef struct SymSum { const char *sym; uint64_t execs, l1d, l1i, l2, uc, tw; } SymSum;
static gint symcmp(gconstpointer a, gconstpointer b)
{
    const SymSum *x = a, *y = b;
    double cx = x->execs + 20.0 * (x->l1d + x->l1i) + 100.0 * x->l2 + x->uc, cy = y->execs + 20.0 * (y->l1d + y->l1i) + 100.0 * y->l2 + y->uc;
    return cx > cy ? -1 : cx < cy;
}
static void log_by_symbol(void)
{
    GHashTable *by = g_hash_table_new(g_str_hash, g_str_equal);
    GList *vals = g_hash_table_get_values(miss_ht);
    uint64_t te = 0, td = 0, ti = 0, t2 = 0;
    for (GList *l = vals; l; l = l->next) {
        InsnData *d = l->data;
        if (!d->execs && !d->l1_dmisses && !d->l1_imisses && !d->l2_misses && !d->ucyc && !d->tlbw) {
            continue;
        }
        const char *sym = d->symbol ? d->symbol : "?";
        SymSum *ss = g_hash_table_lookup(by, sym);
        if (!ss) {
            ss = g_new0(SymSum, 1);
            ss->sym = sym;
            g_hash_table_insert(by, (gpointer)sym, ss);
        }
        ss->execs += d->execs; ss->l1d += d->l1_dmisses; ss->l1i += d->l1_imisses; ss->l2 += d->l2_misses; ss->uc += d->ucyc; ss->tw += d->tlbw;
        te += d->execs; td += d->l1_dmisses; ti += d->l1_imisses; t2 += d->l2_misses;
    }
    g_list_free(vals);
    GList *sums = g_list_sort(g_hash_table_get_values(by), symcmp);
    GString *rep = g_string_new("");
    g_string_append_printf(rep, "\niwcache totals: instructions %" PRIu64 ", L1D misses %" PRIu64 ", L1I misses %" PRIu64
                           ", L2 misses %" PRIu64 ", uncached cycles %" PRIu64 "\n", te, td, ti, t2, unc_total);
    if (use_tlb) {
        g_string_append_printf(rep, "iwcache TLB: data walks %" PRIu64 ", instruction walks %" PRIu64 ", main TLB hits data %" PRIu64
                               ", instruction %" PRIu64 "\n", tlb_dwalks, tlb_iwalks, tlb_dmain, tlb_imain);
    }
    g_string_append_printf(rep, "by function (instructions, L1D, L1I, L2 misses, uncached cycles%s):\n", use_tlb ? ", page-table walks" : "");
    int n = 0;
    for (GList *l = sums; l && n < 60; l = l->next, n++) {
        SymSum *ss = l->data;
        if (use_tlb) {
            g_string_append_printf(rep, "%12" PRIu64 " %10" PRIu64 " %10" PRIu64 " %10" PRIu64 " %10" PRIu64 " %9" PRIu64 "w  %s\n", ss->execs, ss->l1d, ss->l1i, ss->l2, ss->uc, ss->tw, ss->sym);
        } else {
            g_string_append_printf(rep, "%12" PRIu64 " %10" PRIu64 " %10" PRIu64 " %10" PRIu64 " %10" PRIu64 "  %s\n", ss->execs, ss->l1d, ss->l1i, ss->l2, ss->uc, ss->sym);
        }
    }
    qemu_plugin_outs(rep->str);
    g_string_free(rep, true);
    g_list_free(sums);
}

/* (build 207) addrs=FILE: every instruction executed in the counted windows, "addr execs l1d l1i l2" a line, for
   tools/prof/armlines.py (llvm-symbolizer: by source line, inlined frames included) */
static char *addrs_file;
static void log_addrs(void)
{
    if (!addrs_file) {
        return;
    }
    FILE *f = fopen(addrs_file, "w");
    if (!f) {
        return;
    }
    GList *vals = g_hash_table_get_values(miss_ht);
    for (GList *l = vals; l; l = l->next) {
        InsnData *d = l->data;
        if (d->execs || d->l1_dmisses || d->l1_imisses || d->l2_misses || d->ucyc || d->tlbw) {
            fprintf(f, "%" PRIx64 " %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 "\n", d->addr, d->execs, d->l1_dmisses, d->l1_imisses, d->l2_misses, d->ucyc, d->tlbw);
        }
    }
    g_list_free(vals);
    fclose(f);
}

static void log_leaf(void)
{
    if (!leaf_file || !caller_ht) {
        return;
    }
    FILE *f = fopen(leaf_file, "w");
    if (!f) {
        return;
    }
    GList *vals = g_hash_table_get_values(caller_ht);
    for (GList *l = vals; l; l = l->next) {
        InsnData *d = l->data;
        fprintf(f, "%" PRIx64 " %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 "\n", d->addr, d->execs, d->l1_dmisses, d->l1_imisses, d->l2_misses, d->ucyc);
    }
    g_list_free(vals);
    fclose(f);
}

static void plugin_exit(qemu_plugin_id_t id, void *p)
{
    log_stats();
    log_by_symbol();
    log_addrs();
    log_leaf();

    caches_free(l1_dcaches);
    caches_free(l1_icaches);

    g_free(l1_dcache_locks);
    g_free(l1_icache_locks);

    if (use_l2) {
        caches_free(l2_ucaches);
        g_free(l2_ucache_locks);
    }

    g_hash_table_destroy(miss_ht);
}

static void policy_init(void)
{
    switch (policy) {
    case LRU:
        update_hit = lru_update_blk;
        update_miss = lru_update_blk;
        metadata_init = lru_priorities_init;
        metadata_destroy = lru_priorities_destroy;
        break;
    case FIFO:
        update_miss = fifo_update_on_miss;
        metadata_init = fifo_init;
        metadata_destroy = fifo_destroy;
        break;
    case RAND:
        rng = g_rand_new_with_seed(20261202);   /* (fixed: runs comparable) */
        break;
    default:
        g_assert_not_reached();
    }
}

QEMU_PLUGIN_EXPORT
int qemu_plugin_install(qemu_plugin_id_t id, const qemu_info_t *info,
                        int argc, char **argv)
{
    int i;
    int l1_iassoc, l1_iblksize, l1_icachesize;
    int l1_dassoc, l1_dblksize, l1_dcachesize;
    int l2_assoc, l2_blksize, l2_cachesize;

    limit = 32;
    sys = info->system_emulation;

    l1_dassoc = 8;
    l1_dblksize = 64;
    l1_dcachesize = l1_dblksize * l1_dassoc * 32;

    l1_iassoc = 8;
    l1_iblksize = 64;
    l1_icachesize = l1_iblksize * l1_iassoc * 32;

    l2_assoc = 16;
    l2_blksize = 64;
    l2_cachesize = l2_assoc * l2_blksize * 2048;

    policy = LRU;

    cores = sys ? qemu_plugin_n_vcpus() : 1;

    for (i = 0; i < argc; i++) {
        char *opt = argv[i];
        g_auto(GStrv) tokens = g_strsplit(opt, "=", 2);

        if (g_strcmp0(tokens[0], "lazy") == 0) {
            lazy = atoi(tokens[1]);
        } else if (g_strcmp0(tokens[0], "on") == 0) {
            gate_on_addr = g_ascii_strtoull(tokens[1], NULL, 0) & ~1ull;
        } else if (g_strcmp0(tokens[0], "off") == 0) {
            gate_off_addr = g_ascii_strtoull(tokens[1], NULL, 0) & ~1ull;
        } else if (g_strcmp0(tokens[0], "iblksize") == 0) {
            l1_iblksize = STRTOLL(tokens[1]);
        } else if (g_strcmp0(tokens[0], "iassoc") == 0) {
            l1_iassoc = STRTOLL(tokens[1]);
        } else if (g_strcmp0(tokens[0], "icachesize") == 0) {
            l1_icachesize = STRTOLL(tokens[1]);
        } else if (g_strcmp0(tokens[0], "dblksize") == 0) {
            l1_dblksize = STRTOLL(tokens[1]);
        } else if (g_strcmp0(tokens[0], "dassoc") == 0) {
            l1_dassoc = STRTOLL(tokens[1]);
        } else if (g_strcmp0(tokens[0], "dcachesize") == 0) {
            l1_dcachesize = STRTOLL(tokens[1]);
        } else if (g_strcmp0(tokens[0], "tlb") == 0) {
            use_tlb = g_strcmp0(tokens[1], "on") == 0 || g_strcmp0(tokens[1], "1") == 0;
        } else if (g_strcmp0(tokens[0], "addrs") == 0) {
            addrs_file = g_strdup(tokens[1]);
        } else if (g_strcmp0(tokens[0], "uncached") == 0 && n_unc < 8) {
            char *e;
            unc_lo[n_unc] = g_ascii_strtoull(tokens[1], &e, 0);
            unc_hi[n_unc] = g_ascii_strtoull(e + 1, NULL, 0);
            n_unc++;
        } else if (g_strcmp0(tokens[0], "leafout") == 0) {
            leaf_file = g_strdup(tokens[1]);
            if (!caller_ht) {
                caller_ht = g_hash_table_new(NULL, g_direct_equal);
            }
        } else if (g_strcmp0(tokens[0], "leaf") == 0 && n_leaf < 16) {
            char *e;
            leaf_lo[n_leaf] = g_ascii_strtoull(tokens[1], &e, 0) & ~1ull;
            leaf_hi[n_leaf] = g_ascii_strtoull(e + 1, NULL, 0);
            n_leaf++;
            if (!caller_ht) {
                caller_ht = g_hash_table_new(NULL, g_direct_equal);
            }
        } else if (g_strcmp0(tokens[0], "limit") == 0) {
            limit = STRTOLL(tokens[1]);
        } else if (g_strcmp0(tokens[0], "cores") == 0) {
            cores = STRTOLL(tokens[1]);
        } else if (g_strcmp0(tokens[0], "l2cachesize") == 0) {
            use_l2 = true;
            l2_cachesize = STRTOLL(tokens[1]);
        } else if (g_strcmp0(tokens[0], "l2blksize") == 0) {
            use_l2 = true;
            l2_blksize = STRTOLL(tokens[1]);
        } else if (g_strcmp0(tokens[0], "l2assoc") == 0) {
            use_l2 = true;
            l2_assoc = STRTOLL(tokens[1]);
        } else if (g_strcmp0(tokens[0], "l2") == 0) {
            if (!qemu_plugin_bool_parse(tokens[0], tokens[1], &use_l2)) {
                fprintf(stderr, "boolean argument parsing failed: %s\n", opt);
                return -1;
            }
        } else if (g_strcmp0(tokens[0], "evict") == 0) {
            if (g_strcmp0(tokens[1], "rand") == 0) {
                policy = RAND;
            } else if (g_strcmp0(tokens[1], "lru") == 0) {
                policy = LRU;
            } else if (g_strcmp0(tokens[1], "fifo") == 0) {
                policy = FIFO;
            } else {
                fprintf(stderr, "invalid eviction policy: %s\n", opt);
                return -1;
            }
        } else {
            fprintf(stderr, "option parsing failed: %s\n", opt);
            return -1;
        }
    }

    policy_init();

    l1_dcaches = caches_init(l1_dblksize, l1_dassoc, l1_dcachesize);
    if (!l1_dcaches) {
        const char *err = cache_config_error(l1_dblksize, l1_dassoc, l1_dcachesize);
        fprintf(stderr, "dcache cannot be constructed from given parameters\n");
        fprintf(stderr, "%s\n", err);
        return -1;
    }

    l1_icaches = caches_init(l1_iblksize, l1_iassoc, l1_icachesize);
    if (!l1_icaches) {
        const char *err = cache_config_error(l1_iblksize, l1_iassoc, l1_icachesize);
        fprintf(stderr, "icache cannot be constructed from given parameters\n");
        fprintf(stderr, "%s\n", err);
        return -1;
    }

    l2_ucaches = use_l2 ? caches_init(l2_blksize, l2_assoc, l2_cachesize) : NULL;
    if (!l2_ucaches && use_l2) {
        const char *err = cache_config_error(l2_blksize, l2_assoc, l2_cachesize);
        fprintf(stderr, "L2 cache cannot be constructed from given parameters\n");
        fprintf(stderr, "%s\n", err);
        return -1;
    }

    l1_dcache_locks = g_new0(GMutex, cores);
    l1_icache_locks = g_new0(GMutex, cores);
    l2_ucache_locks = use_l2 ? g_new0(GMutex, cores) : NULL;

    s_id = id;
    qemu_plugin_register_vcpu_tb_trans_cb(id, vcpu_tb_trans);
    qemu_plugin_register_atexit_cb(id, plugin_exit, NULL);

    miss_ht = g_hash_table_new_full(NULL, g_direct_equal, NULL, insn_free);

    return 0;
}
