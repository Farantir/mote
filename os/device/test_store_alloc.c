/*
 * Standalone check for the flash store's space allocator.
 *
 * Compiles the REAL mote_store.c against a simulated 16 MB flash, so the
 * allocation/removal logic is exercised as it actually ships rather than a
 * copy of it. Runs on the host; needs no device and no Pico SDK.
 *
 *   gcc -O1 -Wall -Wextra -I. os/device/test_store_alloc.c -o /tmp/test_store
 *   /tmp/test_store
 *
 * What it is guarding:
 *   - live entries must never overlap (a bad allocation silently corrupts a
 *     neighbouring game, which on device looks like a random crash in an
 *     unrelated title);
 *   - space freed by remove() must actually be reusable;
 *   - re-pushing the same game repeatedly must not grow the store without
 *     bound -- the append-only bug this allocator replaced filled a 15.5 MB
 *     store after a few dozen pushes of a single game;
 *   - a replacement must not be placed on top of the copy it replaces, so an
 *     interrupted push leaves the previous copy intact.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- platform stubs: a 16 MB RAM "flash" standing in for XIP + the SDK ---- */
#define SIM_FLASH_BYTES (16u * 1024u * 1024u)
static uint8_t *g_flash;

#define XIP_BASE ((uintptr_t)g_flash)
static inline uint32_t save_and_disable_interrupts(void) { return 0; }
static inline void restore_interrupts(uint32_t x) { (void)x; }
static void flash_range_erase(uint32_t off, uint32_t n)  { memset(g_flash + off, 0xFF, n); }
static void flash_range_program(uint32_t off, const uint8_t *d, uint32_t n) { memcpy(g_flash + off, d, n); }
static inline void rom_flash_flush_cache(void) { }
static inline void mote_xip_save_atrans(uint32_t s[4])       { (void)s; }
static inline void mote_xip_restore_atrans(const uint32_t s[4]) { (void)s; }
static inline void mote_xip_fast_setup(void) { }
void tud_task_ext(uint32_t timeout_ms, int in_isr) { (void)timeout_ms; (void)in_isr; }

/* The unit under test. Its own #includes are satisfied by the stubs above via
 * -DMOTE_STORE_TEST, so nothing in the shipping file changes for this build. */
#define MOTE_STORE_TEST 1
#include "mote_store.c"

/* ---------------------------------------------------------------- harness */
static int g_fail;
#define CHECK(cond, ...) do { if (!(cond)) { \
    printf("  FAIL %s:%d: ", __func__, __LINE__); printf(__VA_ARGS__); printf("\n"); g_fail++; } } while (0)

static uint32_t ent_end(int i) {
    return g_cat.e[i].offset + aligned_up(g_cat.e[i].size);
}

/* The invariant that matters: no two installed games may share a byte. */
static void check_no_overlap(const char *where) {
    for (int i = 0; i < (int)g_cat.count; i++) {
        CHECK(g_cat.e[i].offset >= STORE_OFF + BLOCK,
              "%s: entry %d at 0x%x is inside the catalog block", where, i, g_cat.e[i].offset);
        CHECK(ent_end(i) <= FLASH_TOTAL, "%s: entry %d runs past the end of flash", where, i);
        for (int j = i + 1; j < (int)g_cat.count; j++) {
            uint32_t ao = g_cat.e[i].offset, ae = ent_end(i);
            uint32_t bo = g_cat.e[j].offset, be = ent_end(j);
            CHECK(!(ao < be && bo < ae),
                  "%s: '%s' [0x%x,0x%x) overlaps '%s' [0x%x,0x%x)",
                  where, g_cat.e[i].name, ao, ae, g_cat.e[j].name, bo, be);
        }
    }
}

static uint8_t g_buf[1024 * 1024];
static int put(const char *name, uint32_t size) {
    memset(g_buf, name[0], size);
    int r = mote_store_add(name, g_buf, size);
    check_no_overlap(name);
    return r;
}
static uint32_t off_of(const char *name) {
    int i = mote_store_find(name);
    return i < 0 ? 0u : g_cat.e[i].offset;
}

#define KB *1024u

/* ------------------------------------------------------------------ tests */
static void test_basic_layout(void) {
    mote_store_wipe();
    CHECK(mote_store_count() == 0, "wipe left %d entries", mote_store_count());
    CHECK(g_cat.next_free == STORE_OFF + BLOCK, "wipe: next_free 0x%x", g_cat.next_free);

    CHECK(put("a", 10 KB) == 0, "add a");
    CHECK(put("b", 10 KB) == 0, "add b");
    CHECK(put("c", 10 KB) == 0, "add c");
    CHECK(mote_store_count() == 3, "count %d", mote_store_count());
    CHECK(off_of("a") == STORE_OFF + BLOCK, "a should sit right after the catalog");
    CHECK(off_of("b") == off_of("a") + 12 KB, "b should pack against a");
    CHECK(off_of("c") == off_of("b") + 12 KB, "c should pack against b");
}

static void test_remove_frees_space(void) {
    mote_store_wipe();
    put("a", 10 KB); put("b", 10 KB); put("c", 10 KB);
    uint32_t b_off = off_of("b");

    CHECK(mote_store_remove("b") == 0, "remove b");
    CHECK(mote_store_count() == 2, "count after remove: %d", mote_store_count());
    CHECK(mote_store_find("b") < 0, "b still listed");
    CHECK(off_of("a") && off_of("c"), "remove disturbed a neighbour");
    check_no_overlap("after remove");

    /* the hole must be handed straight back */
    CHECK(put("d", 8 KB) == 0, "add d");
    CHECK(off_of("d") == b_off, "d landed at 0x%x, expected b's old 0x%x", off_of("d"), b_off);
}

static void test_remove_top_lowers_watermark(void) {
    mote_store_wipe();
    put("a", 10 KB); put("b", 10 KB);
    uint32_t hi = g_cat.next_free;
    CHECK(mote_store_remove("b") == 0, "remove b");
    CHECK(g_cat.next_free < hi, "removing the top game did not lower next_free (0x%x)", g_cat.next_free);
    CHECK(g_cat.next_free == off_of("a") + 12 KB, "next_free 0x%x not tight against a", g_cat.next_free);
}

static void test_replacement_preserves_old_copy(void) {
    mote_store_wipe();
    put("a", 10 KB); put("b", 10 KB);
    uint32_t a_off = off_of("a");
    /* Re-push 'a'. It must NOT be written over its own live copy, or an
     * interrupted push would destroy the installed game. */
    CHECK(mote_store_begin("a", 10 KB) == 0, "begin replacement");
    CHECK(s_wr.base != a_off, "replacement reused the live copy's extent (0x%x)", a_off);
    memset(g_buf, 'A', 10 KB);
    mote_store_write(g_buf, 10 KB);
    CHECK(mote_store_end() == 0, "end replacement");
    CHECK(mote_store_count() == 2, "replacement changed the count: %d", mote_store_count());
    check_no_overlap("after replacement");
    /* and the space it vacated is reusable again */
    CHECK(put("c", 10 KB) == 0, "add c");
    CHECK(off_of("c") == a_off, "c did not reclaim a's vacated 0x%x (got 0x%x)", a_off, off_of("c"));
}

/* The regression this whole allocator exists for. */
static void test_repeated_push_does_not_leak(void) {
    mote_store_wipe();
    put("keep", 64 KB);
    int f0 = g_fail;   /* NOT the global count: an earlier test's failure must
                        * not abort this loop on its first iteration */
    for (int i = 0; i < 200; i++) {
        CHECK(put("churn", 340 KB) == 0, "push #%d of churn failed -- the store leaked", i);
        if (g_fail != f0) break;
    }
    check_no_overlap("after 200 pushes");
    CHECK(mote_store_count() == 2, "count drifted to %d", mote_store_count());
    /* Two live games, ~404 KB: the high-water mark must stay near that, not
     * march up by 340 KB per push (which is what the old code did). */
    CHECK(g_cat.next_free < STORE_OFF + BLOCK + 1024 KB,
          "next_free grew to 0x%x after 200 pushes -- space is leaking", g_cat.next_free);
}

static void test_store_full_is_reported(void) {
    mote_store_wipe();
    int n = 0;
    while (n < STORE_MAX) {
        char nm[8]; snprintf(nm, sizeof nm, "g%d", n);
        if (mote_store_add(nm, g_buf, 1024 KB - 4096) != 0) break;
        n++;
    }
    check_no_overlap("full store");
    CHECK(n > 10, "only fitted %d games before reporting full", n);
    /* and one more must be refused rather than overlapping something */
    if (n < STORE_MAX) {
        CHECK(mote_store_add("overflow", g_buf, 1024 KB - 4096) < 0,
              "a %d-game store accepted one more", n);
    }
    printf("  (store held %d x ~1 MB games)\n", n);
}

int main(void) {
    g_flash = malloc(SIM_FLASH_BYTES);
    if (!g_flash) { puts("out of memory"); return 2; }
    memset(g_flash, 0xFF, SIM_FLASH_BYTES);
    mote_store_init();

    struct { const char *name; void (*fn)(void); } tests[] = {
        { "basic layout",                 test_basic_layout },
        { "remove frees space",           test_remove_frees_space },
        { "remove top lowers watermark",  test_remove_top_lowers_watermark },
        { "replacement preserves old",    test_replacement_preserves_old_copy },
        { "repeated push does not leak",  test_repeated_push_does_not_leak },
        { "store full is reported",       test_store_full_is_reported },
    };
    for (unsigned i = 0; i < sizeof tests / sizeof tests[0]; i++) {
        int before = g_fail;
        printf("%-32s", tests[i].name);
        tests[i].fn();
        printf("%s\n", g_fail == before ? "ok" : "FAILED");
    }
    free(g_flash);
    printf(g_fail ? "\n%d check(s) failed\n" : "\nall checks passed\n", g_fail);
    return g_fail ? 1 : 0;
}
