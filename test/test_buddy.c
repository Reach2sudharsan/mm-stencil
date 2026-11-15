/*
 * test_buddy.c  --  functional tests for the buddy allocator.
 *
 * Build/run:   make test_buddy        (from the project root)
 *
 * This harness deliberately does NOT use sys/mem/mem.c's mem_init() or the
 * provided util/spinlock.c.  Why:
 *
 *   1. mem_init() malloc()s the arena, which is not guaranteed to be aligned
 *      to MAX_CHUNK_SIZE.  buddy_obj_free() finds a block's buddy by XOR-ing
 *      the *absolute* address, which is only correct when the arena base is
 *      MAX_CHUNK_SIZE-aligned.  We therefore back the arena with
 *      aligned_alloc() so coalescing is deterministic.  (See FINDING #1.)
 *
 *   2. util/spinlock.c's spinlock_lock() misuses __sync_val_compare_and_swap
 *      (which returns the OLD value, not a success flag) and deadlocks on the
 *      first acquire -- even single-threaded.  We supply no-op spinlocks here
 *      so the allocator logic can actually be exercised.  (See FINDING #2.)
 *
 * The Makefile target also compiles src/slab_allocator.c with its page_*
 * functions renamed, because both slab_allocator.c and buddy_allocator.c
 * define page_alloc_n/page_free_n.  (See FINDING #3.)
 */

#include <stdio.h>
#include <stdlib.h>

#include "include/buddy_allocator.h"   /* free_list, chunk_t, buddy_obj_*  */
#include "sys/mem/mem.h"               /* dram, mem_size                   */

/* buddy_allocator.c uses NUM_LISTS = 5 internally; mirror it for inspection. */
#define NUM_LISTS      5
#define MAX_LIST_IDX   (NUM_LISTS - 1)          /* the MAX_CHUNK_SIZE class  */
#define TEST_MEM_SIZE  (262144L)                /* 256 KB: upper half = 2 x 64 KB */

/* --- no-op spinlock so buddy_obj_* don't deadlock (see header comment) --- */
void spinlock_init(spinlock_t *lock)   { (void)lock; }
void spinlock_lock(spinlock_t *lock)   { (void)lock; }
void spinlock_unlock(spinlock_t *lock) { (void)lock; }

/* ----------------------------- test plumbing ----------------------------- */
static int checks_run = 0;
static int checks_failed = 0;

#define CHECK(cond, ...)                                                      \
    do {                                                                     \
        checks_run++;                                                        \
        if (!(cond)) {                                                       \
            checks_failed++;                                                 \
            printf("    [FAIL] " __VA_ARGS__);                               \
            printf("           (at %s:%d)\n", __FILE__, __LINE__);           \
        } else {                                                            \
            printf("    [ ok ] " __VA_ARGS__);                               \
        }                                                                    \
    } while (0)

/* ------------------------- free-list inspection -------------------------- */

/* Count the free chunks currently parked in size class `i`. */
static int count_chunks(int i) {
    int n = 0;
    for (chunk_t *c = free_list->lists[i]; c != NULL; c = c->next) {
        n++;
    }
    return n;
}

/* Total free bytes = sum over classes of (#chunks * class size in bytes).
 * Class i holds 2^i pages, i.e. (PAGE_SIZE << i) bytes. */
static long total_free_bytes(void) {
    long total = 0;
    for (int i = 0; i < NUM_LISTS; i++) {
        total += (long)count_chunks(i) * ((long)PAGE_SIZE << i);
    }
    return total;
}

static void dump_free_list(const char *label) {
    printf("    free_list after %s:", label);
    for (int i = 0; i < NUM_LISTS; i++) {
        printf("  [%d:%dp]=%d", i, 1 << i, count_chunks(i));
    }
    printf("   (%ld bytes free)\n", total_free_bytes());
}

/* Do byte ranges [a, a+na) and [b, b+nb) overlap? */
static int overlaps(void *a, long na, void *b, long nb) {
    char *a0 = a, *a1 = a0 + na;
    char *b0 = b, *b1 = b0 + nb;
    return (a0 < b1) && (b0 < a1);
}

/* Fresh arena + allocator state before each test, so tests are independent. */
static void setup(void) {
    if (dram != NULL) {
        free(dram);
    }
    mem_size = TEST_MEM_SIZE;
    /* aligned_alloc: size must be a multiple of alignment. 262144 = 4*65536. */
    dram = aligned_alloc(MAX_CHUNK_SIZE, (size_t)mem_size);
    if (dram == NULL) {
        fprintf(stderr, "aligned_alloc failed\n");
        exit(2);
    }
    slab_init();     /* free_ptr = dram  (slab metadata lives in lower half) */
    buddy_init();    /* seeds the upper half into the MAX_CHUNK_SIZE class   */
}

/* The upper half is the buddy arena; it starts life as whole 64 KB chunks. */
static long arena_bytes(void)      { return mem_size / 2; }
static int  initial_top_chunks(void) { return (int)(arena_bytes() / MAX_CHUNK_SIZE); }

/* ============================= TEST 1 ===================================
 * Process lifecycle: allocate a mock address space (code/data/stack) out of
 * the arena, then "terminate the process" by freeing it all back.  Verifies
 * splitting on the way in and coalescing on the way out.
 */
static void test_process_lifecycle(void) {
    printf("\nTest 1: process address-space alloc then reclaim\n");
    setup();

    long start_free = total_free_bytes();
    CHECK(start_free == arena_bytes(),
          "arena starts fully free: %ld == %ld\n", start_free, arena_bytes());
    CHECK(count_chunks(MAX_LIST_IDX) == initial_top_chunks(),
          "top class seeded with %d chunks\n", initial_top_chunks());

    /* Carve an address space out of a single 64 KB chunk (forces splits). */
    void *code  = buddy_obj_alloc(4096);    /* 1 page  -> class 0 */
    void *data  = buddy_obj_alloc(8192);    /* 2 pages -> class 1 */
    void *stack = buddy_obj_alloc(16384);   /* 4 pages -> class 2 */

    CHECK(code && data && stack, "all three regions allocated (non-NULL)\n");
    CHECK(code != data && data != stack && code != stack,
          "regions have distinct addresses\n");
    CHECK(!overlaps(code, 4096, data, 8192) &&
          !overlaps(data, 8192, stack, 16384) &&
          !overlaps(code, 4096, stack, 16384),
          "regions do not overlap\n");
    CHECK(total_free_bytes() == start_free - (4096 + 8192 + 16384),
          "free bytes dropped by exactly the amount handed out\n");
    dump_free_list("3 allocations");

    /* Process terminates: reclaim everything. */
    buddy_obj_free(16384, stack);
    buddy_obj_free(8192, data);
    buddy_obj_free(4096, code);

    CHECK(total_free_bytes() == start_free,
          "all bytes reclaimed: %ld == %ld\n", total_free_bytes(), start_free);
    CHECK(count_chunks(MAX_LIST_IDX) == initial_top_chunks(),
          "freed blocks coalesced back into %d top-class chunks\n",
          initial_top_chunks());
    dump_free_list("reclaim");
}

/* ============================= TEST 2 ===================================
 * Exhaust all memory, confirm the next allocation fails, then free one block
 * and confirm allocation can proceed again.
 */
static void test_exhaustion_then_free(void) {
    printf("\nTest 2: full exhaustion, then a free re-enables allocation\n");
    setup();

    int n = initial_top_chunks();           /* how many 64 KB blocks exist */
    void *blocks[16];
    CHECK(n <= 16, "test config has a manageable number of top chunks (%d)\n", n);

    for (int i = 0; i < n; i++) {
        blocks[i] = buddy_obj_alloc(MAX_CHUNK_SIZE);
        CHECK(blocks[i] != NULL, "max-size allocation #%d succeeds\n", i + 1);
    }

    CHECK(total_free_bytes() == 0, "every byte is now allocated\n");
    for (int i = 0; i < NUM_LISTS; i++) {
        CHECK(count_chunks(i) == 0, "class %d is empty at full exhaustion\n", i);
    }

    void *fail = buddy_obj_alloc(MAX_CHUNK_SIZE);
    CHECK(fail == NULL, "allocation fails when memory is exhausted\n");
    dump_free_list("exhaustion");

    /* Return one block; allocation should work again. */
    buddy_obj_free(MAX_CHUNK_SIZE, blocks[0]);
    CHECK(total_free_bytes() == MAX_CHUNK_SIZE, "one block worth of bytes freed\n");

    void *again = buddy_obj_alloc(MAX_CHUNK_SIZE);
    CHECK(again != NULL, "allocation succeeds after a free\n");
    CHECK(again == blocks[0], "reclaimed block is handed back out\n");
    dump_free_list("free + realloc");
}

/* ============================= TEST 3 ===================================
 * Request a size larger than the largest supported chunk.  Must fail cleanly
 * and must not disturb the free list.
 */
static void test_oversized_request(void) {
    printf("\nTest 3: allocation larger than the largest chunk class\n");
    setup();

    long before = total_free_bytes();

    void *too_big_1 = buddy_obj_alloc(MAX_CHUNK_SIZE + 1);   /* just over */
    CHECK(too_big_1 == NULL, "buddy_obj_alloc(MAX_CHUNK_SIZE + 1) returns NULL\n");

    void *too_big_2 = buddy_obj_alloc(MAX_CHUNK_SIZE * 2);   /* far over */
    CHECK(too_big_2 == NULL, "buddy_obj_alloc(2 * MAX_CHUNK_SIZE) returns NULL\n");

    /* page_alloc_n guards the same case in page units. */
    void *too_big_3 = page_alloc_n((MAX_CHUNK_SIZE / PAGE_SIZE) + 1);
    CHECK(too_big_3 == NULL, "page_alloc_n beyond MAX_CHUNK_SIZE returns NULL\n");

    CHECK(total_free_bytes() == before,
          "free list is untouched by failed oversized requests\n");
    CHECK(count_chunks(MAX_LIST_IDX) == initial_top_chunks(),
          "top class still holds all its chunks\n");
    dump_free_list("oversized attempts");
}

/* ============================= TEST 4 ===================================
 * Alloc / free / alloc determinism: freeing a block and requesting the same
 * size again should hand the block straight back (proves the freed node is
 * returned to the free list, not leaked).
 */
static void test_alloc_free_alloc_determinism(void) {
    printf("\nTest 4: alloc/free/alloc returns the same address (no leak)\n");
    setup();

    /* Try it across several size classes. */
    long sizes[] = { 4096, 8192, 16384, 32768, 65536 };
    for (unsigned s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
        long sz = sizes[s];

        void *first = buddy_obj_alloc(sz);
        CHECK(first != NULL, "size %ld: first allocation succeeds\n", sz);

        buddy_obj_free(sz, first);

        void *second = buddy_obj_alloc(sz);
        CHECK(second == first,
              "size %ld: realloc returns the just-freed address\n", sz);

        /* Leave the arena clean for the next size. */
        buddy_obj_free(sz, second);
        CHECK(total_free_bytes() == arena_bytes(),
              "size %ld: arena fully restored after the cycle\n", sz);
    }
    dump_free_list("determinism cycles");
}

/* ============================= TEST 5 ===================================
 * Split ladder: one minimal (1-page) allocation out of a fresh 64 KB chunk
 * must recursively split that chunk down to class 0, leaving EXACTLY ONE free
 * buddy parked in each intermediate class (3, 2, 1, 0).  Freeing that single
 * page must then coalesce the whole ladder back up into a MAX_CHUNK_SIZE chunk.
 *
 * This isolates the split/coalesce symmetry on a single top chunk, checking the
 * exact *shape* of the free list rather than just the byte totals.
 */
static void test_split_ladder(void) {
    printf("\nTest 5: one page splits a 64 KB chunk into a buddy ladder\n");
    setup();

    int top_before = count_chunks(MAX_LIST_IDX);

    /* Smallest possible request: 1 page -> class 0. */
    void *p = buddy_obj_alloc(PAGE_SIZE);
    CHECK(p != NULL, "1-page allocation succeeds\n");

    /* One whole top chunk was consumed to satisfy the split. */
    CHECK(count_chunks(MAX_LIST_IDX) == top_before - 1,
          "one top-class chunk was taken to split (%d -> %d)\n",
          top_before, count_chunks(MAX_LIST_IDX));

    /* Each intermediate class should hold exactly one freed buddy. */
    for (int i = 0; i < MAX_LIST_IDX; i++) {
        CHECK(count_chunks(i) == 1,
              "class %d (%d pages) holds exactly one free buddy\n", i, 1 << i);
    }

    /* Only the one page we were handed is outstanding. */
    CHECK(total_free_bytes() == arena_bytes() - PAGE_SIZE,
          "exactly one page is outstanding after the split\n");
    dump_free_list("1-page split");

    /* Give the page back: the ladder must coalesce fully back to the top. */
    buddy_obj_free(PAGE_SIZE, p);

    for (int i = 0; i < MAX_LIST_IDX; i++) {
        CHECK(count_chunks(i) == 0,
              "class %d is empty again after coalescing\n", i);
    }
    CHECK(count_chunks(MAX_LIST_IDX) == top_before,
          "top class is whole again (%d chunks)\n", top_before);
    CHECK(total_free_bytes() == arena_bytes(),
          "all bytes reclaimed after the ladder coalesces\n");
    dump_free_list("ladder reclaim");
}

int main(void) {
    printf("=== buddy allocator functional tests ===\n");
    printf("(arena = %ld bytes, upper half handed out as %d x %d-byte chunks)\n",
           TEST_MEM_SIZE, (int)((TEST_MEM_SIZE / 2) / MAX_CHUNK_SIZE), MAX_CHUNK_SIZE);

    test_process_lifecycle();
    test_exhaustion_then_free();
    test_oversized_request();
    test_alloc_free_alloc_determinism();
    test_split_ladder();

    printf("\n=== summary: %d checks, %d failed ===\n",
           checks_run, checks_failed);
    return checks_failed == 0 ? 0 : 1;
}
