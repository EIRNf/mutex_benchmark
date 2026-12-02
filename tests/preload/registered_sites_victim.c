/* Victim for the shim's registered-site paths (MUTEX_SHIM_SITE_PATH):
 * Tigon's lock-site patterns, with every mutex registered through
 * mutex_shim_register as the target creates it. Run under the shim by
 * run_registered_test.sh; also passes without it (registration is then a
 * no-op), which checks the test itself.
 *
 * usage: registered_sites_victim <threads> <iterations> [bare]
 *
 *   latch   one mutex next to its data, per record (TwoPLMetadata): try,
 *           then lock if busy; uniform records plus a hot few.
 *   nested  the B+-tree: hold one mutex (blocking lock only while holding
 *           none), try a second, back off and restart if it is busy. Any
 *           order, so a try that can wait would deadlock sooner or later.
 *           Between the two, a compare-and-swap on the first record's
 *           version, as Tigon's upgradeToWriteLockOrRestart does.
 *   bare    (with "bare") nested again without that compare-and-swap. Every
 *           path must survive it. The wrapper did not until 2026-12-01: its
 *           try read the owner with a plain load, so two threads could each
 *           miss the other's owner store and both wait (seen on arm64 within
 *           seconds).
 *   insert  records created and registered while other threads lock.
 *   reinit  destroy, re-init and re-register a mutex between uses.
 *   busy    a try on a mutex another thread holds returns EBUSY.
 *   types   a recursive mutex registered at a site still recurses.
 *
 * When the shim asks for storage next to each mutex (site path colocated,
 * mutex_shim_site_storage), every record gets its own and registers with
 * mutex_shim_register_at, and the reinit phase reuses it, as Tigon does with
 * the bytes after a record's metadata.
 *
 * Mutual exclusion is checked by an owner field written inside each
 * critical section and by plain (non-atomic) counters whose totals must
 * come out exact.
 */
#define _GNU_SOURCE 1
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RECORDS 2048
#define HOT 8
#define INSERTED_PER_THREAD 512

struct record {
    pthread_mutex_t latch;
    int owner;          /* thread id + 1 inside the critical section */
    uint64_t count;     /* plain: lost updates show as a wrong total */
    _Atomic uint64_t version;   /* the B+-tree node's version word */
};

typedef int (*register_fn)(pthread_mutex_t *, const char *);
typedef int (*register_at_fn)(pthread_mutex_t *, const char *, void *, size_t);
typedef size_t (*storage_fn)(const char *);

static register_fn shim_register;
static register_at_fn shim_register_at;
static struct record *records;
static struct record *inserted;
/* Colocated: storage_bytes per mutex, in slots of storage_slot bytes. */
static size_t storage_bytes, storage_slot;
static char *record_storage, *inserted_storage;
static int threads;
static int iterations;
static atomic_int violations;
static atomic_int start_flag;

static void fail(const char *what, int tid) {
    if (atomic_fetch_add(&violations, 1) < 10) {
        fprintf(stderr, "registered_sites_victim: %s (thread %d)\n", what, tid);
    }
}

/* The storage for record i of `base` (NULL when the shim wants none). */
static void *storage_for(char *base, size_t i) {
    return storage_bytes != 0 ? base + i * storage_slot : NULL;
}

static void site_init(pthread_mutex_t *m, const char *site, void *storage) {
    if (pthread_mutex_init(m, NULL) != 0) {
        fail("pthread_mutex_init failed", -1);
    }
    if (storage != NULL && shim_register_at != NULL) {
        shim_register_at(m, site, storage, storage_bytes);
    } else if (shim_register != NULL) {
        shim_register(m, site);
    }
}

static uint64_t next_random(uint64_t *state) {
    uint64_t x = *state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *state = x;
    return x;
}

static void enter(struct record *r, int tid) {
    if (r->owner != 0) fail("two threads inside one critical section", tid);
    r->owner = tid + 1;
}

static void leave(struct record *r, int tid) {
    if (r->owner != tid + 1) fail("critical section owner changed", tid);
    r->count++;
    r->owner = 0;
}

/* Tigon's latch: try first, lock if the try fails. */
static void latch_lock(pthread_mutex_t *m, int tid) {
    int rc = pthread_mutex_trylock(m);
    if (rc == 0) return;
    if (rc != EBUSY) fail("trylock returned neither 0 nor EBUSY", tid);
    if (pthread_mutex_lock(m) != 0) fail("lock failed", tid);
}

static void wait_start(void) {
    while (atomic_load(&start_flag) == 0) {
    }
}

static void *latch_worker(void *arg) {
    int tid = (int)(intptr_t)arg;
    uint64_t rng = 0x9E3779B97F4A7C15ull * (uint64_t)(tid + 1);
    wait_start();
    for (int i = 0; i < iterations; i++) {
        uint64_t x = next_random(&rng);
        struct record *r = (x & 1) ? &records[(x >> 8) % HOT] : &records[(x >> 8) % RECORDS];
        latch_lock(&r->latch, tid);
        enter(r, tid);
        leave(r, tid);
        if (pthread_mutex_unlock(&r->latch) != 0) fail("unlock failed", tid);
    }
    return NULL;
}

static atomic_ulong nested_restarts;
static int nested_bare;

static void *nested_worker(void *arg) {
    int tid = (int)(intptr_t)arg;
    uint64_t rng = 0xD1B54A32D192ED03ull * (uint64_t)(tid + 1);
    wait_start();
    for (int i = 0; i < iterations; i++) {
        for (;;) {
            uint64_t x = next_random(&rng);
            /* A small set, so pairs cross in both orders all the time. */
            struct record *a = &records[(x >> 8) % (HOT * 2)];
            struct record *b = &records[(x >> 24) % (HOT * 2)];
            if (a == b) continue;
            if (pthread_mutex_lock(&a->latch) != 0) fail("lock failed", tid);
            if (!nested_bare) {
                uint64_t v = atomic_load(&a->version);
                atomic_compare_exchange_strong(&a->version, &v, v + 1);
            }
            int rc = pthread_mutex_trylock(&b->latch);
            if (rc == EBUSY) {
                pthread_mutex_unlock(&a->latch);
                atomic_fetch_add_explicit(&nested_restarts, 1, memory_order_relaxed);
                continue;
            }
            if (rc != 0) fail("trylock returned neither 0 nor EBUSY", tid);
            enter(a, tid);
            enter(b, tid);
            leave(b, tid);
            leave(a, tid);
            pthread_mutex_unlock(&b->latch);
            pthread_mutex_unlock(&a->latch);
            break;
        }
    }
    return NULL;
}

/* Half the threads create and register records while the rest lock them. */
static atomic_int inserted_ready[64];

static void *insert_worker(void *arg) {
    int tid = (int)(intptr_t)arg;
    struct record *mine = &inserted[(size_t)tid * INSERTED_PER_THREAD];
    wait_start();
    if (tid % 2 == 0) {
        for (int i = 0; i < INSERTED_PER_THREAD; i++) {
            mine[i].owner = 0;
            mine[i].count = 0;
            site_init(&mine[i].latch, "latch",
                      storage_for(inserted_storage, (size_t)tid * INSERTED_PER_THREAD + (size_t)i));
            atomic_store_explicit(&inserted_ready[tid], i + 1, memory_order_release);
        }
        return NULL;
    }
    int producer = tid - 1;
    struct record *theirs = &inserted[(size_t)producer * INSERTED_PER_THREAD];
    uint64_t rng = 0xA0761D6478BD642Full * (uint64_t)(tid + 1);
    for (int i = 0; i < iterations; i++) {
        int ready = atomic_load_explicit(&inserted_ready[producer], memory_order_acquire);
        if (ready == 0) {
            i--;
            continue;
        }
        struct record *r = &theirs[next_random(&rng) % (uint64_t)ready];
        latch_lock(&r->latch, tid);
        enter(r, tid);
        leave(r, tid);
        pthread_mutex_unlock(&r->latch);
    }
    return NULL;
}

/* Holds a mutex until told to let go, waiting on a flag, not a mutex: a
 * thread that holds a site's mutex never blocks on another (the B+-tree only
 * tries the next node; the shim's try for locks without a native one may
 * wait briefly, which is safe only under that discipline). */
static atomic_int holder_has, holder_release;

static void *hold_worker(void *arg) {
    pthread_mutex_t *m = arg;
    pthread_mutex_lock(m);
    atomic_store(&holder_has, 1);
    while (atomic_load(&holder_release) == 0) {
    }
    pthread_mutex_unlock(m);
    return NULL;
}

static void run_phase(const char *name, void *(*worker)(void *)) {
    pthread_t ids[64];
    atomic_store(&start_flag, 0);
    for (int t = 0; t < threads; t++) {
        if (pthread_create(&ids[t], NULL, worker, (void *)(intptr_t)t) != 0) {
            fprintf(stderr, "pthread_create failed\n");
            exit(2);
        }
    }
    atomic_store(&start_flag, 1);
    for (int t = 0; t < threads; t++) pthread_join(ids[t], NULL);
    printf("phase %s done\n", name);
    fflush(stdout);
}

static uint64_t total(struct record *rs, size_t n) {
    uint64_t sum = 0;
    for (size_t i = 0; i < n; i++) sum += rs[i].count;
    return sum;
}

int main(int argc, char **argv) {
    threads = argc > 1 ? atoi(argv[1]) : 4;
    iterations = argc > 2 ? atoi(argv[2]) : 20000;
    if (threads < 2 || threads > 64 || threads % 2 != 0) {
        fprintf(stderr, "threads must be even, 2..64\n");
        return 2;
    }
    {
        /* POSIX's way to turn dlsym's object pointer into a function pointer. */
        void *symbol = dlsym(RTLD_DEFAULT, "mutex_shim_register");
        memcpy(&shim_register, &symbol, sizeof shim_register);
        symbol = dlsym(RTLD_DEFAULT, "mutex_shim_register_at");
        memcpy(&shim_register_at, &symbol, sizeof shim_register_at);
        storage_fn storage = NULL;
        symbol = dlsym(RTLD_DEFAULT, "mutex_shim_site_storage");
        memcpy(&storage, &symbol, sizeof storage);
        if (storage != NULL && shim_register_at != NULL) storage_bytes = storage("latch");
    }
    printf("shim %s, storage per mutex %zu bytes\n",
           shim_register != NULL ? "present" : "absent", storage_bytes);

    records = calloc(RECORDS, sizeof *records);
    inserted = calloc((size_t)threads * INSERTED_PER_THREAD, sizeof *inserted);
    if (records == NULL || inserted == NULL) return 2;
    if (storage_bytes != 0) {
        /* 8-byte aligned slots, as the shim requires, filled with garbage:
         * the shim must not rely on the target zeroing them. */
        storage_slot = (storage_bytes + 7) & ~(size_t)7;
        record_storage = malloc(RECORDS * storage_slot);
        inserted_storage = malloc((size_t)threads * INSERTED_PER_THREAD * storage_slot);
        if (record_storage == NULL || inserted_storage == NULL) return 2;
        memset(record_storage, 0xA5, RECORDS * storage_slot);
        memset(inserted_storage, 0xA5, (size_t)threads * INSERTED_PER_THREAD * storage_slot);
    }
    for (int i = 0; i < RECORDS; i++) {
        site_init(&records[i].latch, "latch", storage_for(record_storage, (size_t)i));
    }

    /* latch */
    run_phase("latch", latch_worker);
    uint64_t expect = (uint64_t)threads * (uint64_t)iterations;
    if (total(records, RECORDS) != expect) fail("latch: lost updates", -1);

    /* nested */
    uint64_t before = total(records, RECORDS);
    run_phase("nested", nested_worker);
    if (total(records, RECORDS) - before != 2 * expect) fail("nested: lost updates", -1);
    printf("nested restarts %lu\n", (unsigned long)atomic_load(&nested_restarts));
    if (argc > 3 && strcmp(argv[3], "bare") == 0) {
        nested_bare = 1;
        before = total(records, RECORDS);
        run_phase("bare", nested_worker);
        if (total(records, RECORDS) - before != 2 * expect) fail("bare: lost updates", -1);
    }

    /* insert */
    run_phase("insert", insert_worker);
    if (total(inserted, (size_t)threads * INSERTED_PER_THREAD) != (uint64_t)(threads / 2) * (uint64_t)iterations) {
        fail("insert: lost updates", -1);
    }

    /* reinit */
    for (int round = 0; round < 1000; round++) {
        struct record *r = &records[round % RECORDS];
        if (pthread_mutex_destroy(&r->latch) != 0) fail("destroy failed", -1);
        site_init(&r->latch, "latch", storage_for(record_storage, (size_t)(round % RECORDS)));
        latch_lock(&r->latch, 0);
        pthread_mutex_unlock(&r->latch);
    }
    before = total(records, RECORDS);
    run_phase("latch after reinit", latch_worker);
    if (total(records, RECORDS) - before != expect) fail("reinit: lost updates", -1);

    /* busy: another thread holds records[0]. */
    {
        pthread_t holder;
        pthread_create(&holder, NULL, hold_worker, &records[0].latch);
        while (atomic_load(&holder_has) == 0) {
        }
        for (int i = 0; i < 1000; i++) {
            if (pthread_mutex_trylock(&records[0].latch) != EBUSY) {
                fail("busy: trylock on a held mutex did not return EBUSY", -1);
                break;
            }
        }
        atomic_store(&holder_release, 1);
        pthread_join(holder, NULL);
        printf("phase busy done\n");
    }

    /* types: a recursive mutex at a site. */
    {
        pthread_mutexattr_t attr;
        pthread_mutex_t recursive;
        pthread_mutexattr_init(&attr);
        pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
        pthread_mutex_init(&recursive, &attr);
        if (shim_register != NULL) shim_register(&recursive, "latch");
        if (pthread_mutex_lock(&recursive) != 0 || pthread_mutex_lock(&recursive) != 0 ||
            pthread_mutex_unlock(&recursive) != 0 || pthread_mutex_unlock(&recursive) != 0) {
            fail("types: recursive mutex did not recurse", -1);
        }
        pthread_mutex_destroy(&recursive);
        pthread_mutexattr_destroy(&attr);
        printf("phase types done\n");
    }

    int bad = atomic_load(&violations);
    printf("%s violations=%d\n", bad == 0 ? "OK" : "FAIL", bad);
    return bad == 0 ? 0 : 1;
}
