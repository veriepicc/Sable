/* included by general.c with GENERAL_PARALLEL */
enum {
#ifdef GENERAL_DYNAMIC_CHUNKS
    shards = 8,
#else
    shards = 16,
#endif
    report_shards = 8, cells = accounts * 3,
    table_stride = cells + 8, merge_cells = 4096, parallel_min = 4 * 1024 * 1024,
    max_workers = 64, parse_chunks = 64
};

typedef void (*Task)(void *, int);
typedef const unsigned char *(*FindByte)(const unsigned char *, int, size_t);
static FindByte find_byte;

typedef struct {
    HANDLE wake, thread;
    Task task;
    void *context;
    int lo, hi;
} Worker;

static Worker workers[max_workers];
static HANDLE completed;
static volatile LONG pending;
static int worker_count;

static DWORD WINAPI worker_main(void *arg) {
    Worker *worker = arg;
    for (;;) {
        WaitForSingleObject(worker->wake, INFINITE);
        if (!worker->task) return 0;
        for (int i = worker->lo; i < worker->hi; ++i) worker->task(worker->context, i);
        if (InterlockedDecrement(&pending) == 0) SetEvent(completed);
    }
}

static void pool_init(void) {
    SYSTEM_INFO sys;
    GetSystemInfo(&sys);
    int limit = (int)sys.dwNumberOfProcessors;
    if (limit > max_workers) limit = max_workers;
    completed = CreateEventA(NULL, FALSE, FALSE, NULL);
    worker_count = 1;
    if (!completed) return;
    for (; worker_count < limit; ++worker_count) {
        Worker *worker = &workers[worker_count];
        worker->wake = CreateEventA(NULL, FALSE, FALSE, NULL);
        if (!worker->wake) break;
        worker->thread = CreateThread(NULL, 0, worker_main, worker, 0, NULL);
        if (!worker->thread) {
            CloseHandle(worker->wake);
            break;
        }
    }
}

static void run_tasks(int count, Task task, void *context) {
    if (!worker_count) pool_init();
    int active = count < worker_count ? count : worker_count;
    int chunk = count / active;
    InterlockedExchange(&pending, active - 1);
    for (int i = 1; i < active; ++i) {
        Worker *worker = &workers[i];
        worker->task = task;
        worker->context = context;
        worker->lo = i * chunk;
        worker->hi = i + 1 == active ? count : (i + 1) * chunk;
        SetEvent(worker->wake);
    }
    for (int i = 0; i < (active == 1 ? count : chunk); ++i) task(context, i);
    if (active > 1) WaitForSingleObject(completed, INFINITE);
}

static void pool_close(void) {
    for (int i = 1; i < worker_count; ++i) {
        workers[i].task = NULL;
        SetEvent(workers[i].wake);
    }
    for (int i = 1; i < worker_count; ++i) {
        WaitForSingleObject(workers[i].thread, INFINITE);
        CloseHandle(workers[i].thread);
        CloseHandle(workers[i].wake);
    }
    if (completed) CloseHandle(completed);
}

static int map_input(const unsigned char **data, size_t *size) {
    HANDLE file = CreateFileA("input.csv", GENERIC_READ, FILE_SHARE_READ, NULL,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return 0;
    LARGE_INTEGER bytes;
    int ok = GetFileSizeEx(file, &bytes) != 0;
    if (ok) {
        *size = (size_t)bytes.QuadPart;
        if (*size) {
            HANDLE map = CreateFileMappingA(file, NULL, PAGE_READONLY, 0, 0, NULL);
            ok = map != NULL;
            if (ok) {
                *data = MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0);
                ok = *data != NULL;
                CloseHandle(map);
            }
        }
    }
    CloseHandle(file);
    return ok;
}

static int octet(const unsigned char *data, size_t i, size_t limit) {
    return i < limit ? data[i] : 0;
}

static inline int64_t parse_rows(const unsigned char *data, size_t *cursor, size_t limit,
                                 int64_t *groups, int word_path) {
    size_t i = *cursor;
    int64_t rejected = 0;
    while (word_path ? limit - i >= 26 : i < limit) {
        int64_t account = 0, quantity = 0, price = 0;
        int good = 1;
        for (int field = 0; field < 3 && good; ++field) {
            int negative = field == 1 &&
                           (word_path ? data[i] : octet(data, i, limit)) == '-';
            i += negative;
            int byte;
            int64_t value = 0;
            unsigned digits = 0;
            if (word_path) {
                uint64_t word;
                memcpy(&word, data + i, sizeof word);
                uint64_t bad = (((word + UINT64_C(0x4646464646464646)) |
                                 (word - UINT64_C(0x3030303030303030)) | word) &
                                 UINT64_C(0x8080808080808080)) | UINT64_C(0x8000000000000000);
                digits = (unsigned)__builtin_ctzll(bad) >> 3;
                if (!digits) { good = 0; break; }
                uint64_t decimal = (word - UINT64_C(0x3030303030303030)) << (64 - digits * 8);
                decimal = ((decimal * 0x0a01) >> 8) & UINT64_C(0x00ff00ff00ff00ff);
                decimal = ((decimal * 0x00640001) >> 16) & UINT64_C(0x0000ffff0000ffff);
                value = (int64_t)((decimal * UINT64_C(0x0000271000000001)) >> 32);
                i += digits;
                byte = data[i];
            } else {
                byte = octet(data, i, limit);
                while (byte >= '0' && byte <= '9' && digits < 7) {
                    value = value * 10 + byte - '0';
                    ++digits;
                    byte = octet(data, ++i, limit);
                }
                if (!digits) good = 0;
            }
            if (field == 0) {
                account = value;
                if (account >= accounts) good = 0;
            } else if (field == 1) {
                quantity = negative ? -value : value;
                if (value > 10000) good = 0;
            } else {
                price = value;
                if (value > 1000000) good = 0;
            }
            if (field < 2) {
                if (byte == ',') ++i;
                else good = 0;
            }
        }
        int ending = word_path ? data[i] : octet(data, i, limit);
        if (ending == '\r' &&
            (word_path ? data[i + 1] : octet(data, i + 1, limit)) == '\n') {
            ++i;
            ending = '\n';
        }
        if (good && (ending == '\n' || (!word_path && !ending))) {
            size_t slot = (size_t)account * 3;
            ++groups[slot];
            groups[slot + 1] += quantity;
            groups[slot + 2] += quantity * price;
        } else {
            ++rejected;
            if (word_path) {
                const unsigned char *newline = find_byte(data + i, '\n', limit - i);
                if (!newline) {
                    i = limit;
                    break;
                }
                i = (size_t)(newline - data);
                ending = '\n';
            } else {
                while (ending != '\n' && ending != 0) ending = octet(data, ++i, limit);
            }
        }
        if (ending == '\n') ++i;
    }
    *cursor = i;
    return rejected;
}

#ifdef GENERAL_DEFERRED_DECIMAL
static inline unsigned digit_bits(uint64_t word) {
    uint64_t bad = (((word + UINT64_C(0x4646464646464646)) |
                     (word - UINT64_C(0x3030303030303030)) | word) &
                     UINT64_C(0x8080808080808080)) | UINT64_C(0x8000000000000000);
    return (unsigned)__builtin_ctzll(bad);
}

static inline uint64_t decimal_value(uint64_t word, unsigned bits) {
    uint64_t decimal = (word & UINT64_C(0x0f0f0f0f0f0f0f0f)) << (71 - bits);
    decimal = ((decimal * 0x0a01) >> 8) & UINT64_C(0x00ff00ff00ff00ff);
    decimal = ((decimal * 0x00640001) >> 16) & UINT64_C(0x0000ffff0000ffff);
    return (decimal * UINT64_C(0x0000271000000001)) >> 32;
}

static int64_t parse_deferred(const unsigned char *data, size_t *cursor, size_t limit,
                              int64_t *groups) {
    size_t i = *cursor;
    int64_t rejected = 0;
    while (limit - i >= 26) {
        uint64_t account_word, quantity_word, price_word;
        memcpy(&account_word, data + i, sizeof account_word);
        unsigned account_bits = digit_bits(account_word);
        if (account_bits < 8) goto bad_row;
        i += account_bits >> 3;
        if (data[i] != ',') goto bad_row;
        ++i;
        int negative = data[i] == '-';
        i += negative;
        memcpy(&quantity_word, data + i, sizeof quantity_word);
        unsigned quantity_bits = digit_bits(quantity_word);
        if (quantity_bits < 8) goto bad_row;
        i += quantity_bits >> 3;
        if (data[i] != ',') goto bad_row;
        ++i;
        memcpy(&price_word, data + i, sizeof price_word);
        unsigned price_bits = digit_bits(price_word);
        if (price_bits < 8) goto bad_row;
        i += price_bits >> 3;
        if (data[i] == '\r' && data[i + 1] == '\n') ++i;
        if (data[i] != '\n') goto bad_row;

        uint64_t account = decimal_value(account_word, account_bits);
        uint64_t magnitude = decimal_value(quantity_word, quantity_bits);
        uint64_t price = decimal_value(price_word, price_bits);
        if (account >= accounts || magnitude > 10000 || price > 1000000) goto bad_row;
        int64_t quantity = negative ? -(int64_t)magnitude : (int64_t)magnitude;
        int64_t *slot = groups + account * 3;
        ++slot[0];
        slot[1] += quantity;
        slot[2] += quantity * (int64_t)price;
        ++i;
        continue;

    bad_row: {
        ++rejected;
        const unsigned char *newline = find_byte(data + i, '\n', limit - i);
        i = newline ? (size_t)(newline - data) + 1 : limit;
    }
    }
    *cursor = i;
    return rejected;
}
#endif

static int64_t aggregate_range(const unsigned char *data, size_t i, size_t limit, int64_t *groups) {
#ifdef GENERAL_DEFERRED_DECIMAL
    int64_t rejected = parse_deferred(data, &i, limit, groups);
#else
    int64_t rejected = parse_rows(data, &i, limit, groups, 1);
#endif
    return rejected + parse_rows(data, &i, limit, groups, 0);
}

static size_t boundary(const unsigned char *data, size_t size, size_t at) {
    if (!at) return 0;
    const unsigned char *p = find_byte(data + at - 1, '\n', size - at + 1);
    return p ? (size_t)(p - data) + 1 : size;
}

static size_t input_limit(const unsigned char *data, size_t lo, size_t hi) {
    if (hi <= lo) return hi;
    const unsigned char *p = find_byte(data + lo, 0, hi - lo);
    return p ? (size_t)(p - data) : hi;
}

typedef struct {
    const unsigned char *data;
    size_t size;
    int64_t *tables, *groups;
    int64_t rejected[shards];
    int truncated[shards], used;
#ifdef GENERAL_DYNAMIC_CHUNKS
    volatile LONG next_chunk;
#endif
} Aggregation;

static void parse_shard(void *context, int shard) {
    Aggregation *work = context;
    int64_t *table = work->tables + shard * table_stride;
    memset(table, 0, cells * sizeof *table);
#ifdef GENERAL_DYNAMIC_CHUNKS
    size_t chunk_size = work->size / parse_chunks;
    for (;;) {
        int chunk = InterlockedIncrement(&work->next_chunk) - 1;
        if (chunk >= parse_chunks) break;
        size_t lo = boundary(work->data, work->size, chunk_size * chunk);
        size_t hi = chunk + 1 == parse_chunks ? work->size :
                    boundary(work->data, work->size, chunk_size * (chunk + 1));
        if (input_limit(work->data, lo, hi) < hi) {
            work->truncated[shard] = 1;
            break;
        }
        work->rejected[shard] += aggregate_range(work->data, lo, hi, table);
    }
#else
    size_t lo = boundary(work->data, work->size, work->size * shard / shards);
    size_t hi = shard + 1 == shards ? work->size :
                boundary(work->data, work->size, work->size * (shard + 1) / shards);
    size_t limit = input_limit(work->data, lo, hi);
    work->rejected[shard] = aggregate_range(work->data, lo, limit, table);
    work->truncated[shard] = limit < hi;
#endif
}

static void merge_block(void *context, int block) {
    Aggregation *work = context;
    for (int j = block * merge_cells; j < (block + 1) * merge_cells; ++j) {
        int64_t total = 0;
        for (int part = 0; part < work->used; ++part) total += work->tables[part * table_stride + j];
        work->groups[j] = total;
    }
}

#ifdef GENERAL_DYNAMIC_CHUNKS
static void merge_worker(void *context, int shard) {
    const int blocks_per_worker = cells / merge_cells / shards;
    for (int i = shard * blocks_per_worker; i < (shard + 1) * blocks_per_worker; ++i)
        merge_block(context, i);
}
#endif

static int64_t aggregate_all(const unsigned char *data, size_t size, int64_t *groups) {
    if (size < parallel_min) return aggregate_range(data, 0, input_limit(data, 0, size), groups);
    int64_t *tables = HeapAlloc(heap, 0, shards * table_stride * sizeof *tables);
    if (!tables) return aggregate_range(data, 0, input_limit(data, 0, size), groups);
    Aggregation work = {.data = data, .size = size, .tables = tables, .groups = groups};
    run_tasks(shards, parse_shard, &work);
    int64_t rejected = 0;
    for (int i = 0; i < shards; ++i) {
        rejected += work.rejected[i];
        work.used = i + 1;
#ifdef GENERAL_DYNAMIC_CHUNKS
        if (work.truncated[i]) {
            HeapFree(heap, 0, tables);
            return aggregate_range(data, 0, input_limit(data, 0, size), groups);
        }
#else
        if (work.truncated[i]) break;
#endif
    }
#ifdef GENERAL_DYNAMIC_CHUNKS
    run_tasks(shards, merge_worker, &work);
#else
    run_tasks(cells / merge_cells, merge_block, &work);
#endif
    HeapFree(heap, 0, tables);
    return rejected;
}

typedef struct {
    const int64_t *groups;
    Report pieces[report_shards];
} ParallelReport;

static void format_shard(void *context, int shard) {
    ParallelReport *work = context;
    Report *piece = &work->pieces[shard];
    piece->cap = (accounts / report_shards) * 34;
    piece->data = HeapAlloc(heap, HEAP_ZERO_MEMORY, piece->cap);
    if (piece->data && !report_rows(piece, work->groups, shard * (accounts / report_shards),
                                    (shard + 1) * (accounts / report_shards))) {
        HeapFree(heap, 0, piece->data);
        piece->data = NULL;
    }
}

static int write_parallel_report(const int64_t *groups, int64_t rejected, size_t size) {
    Report report = {HeapAlloc(heap, HEAP_ZERO_MEMORY, 32), 0, 32};
    if (!report.data) return 0;
    int ok = report_header(&report, rejected);
    if (ok && size >= parallel_min) {
        ParallelReport work = {.groups = groups};
        run_tasks(report_shards, format_shard, &work);
        size_t total = report.len;
        for (int i = 0; i < report_shards; ++i) {
            if (!work.pieces[i].data) ok = 0;
            total += work.pieces[i].len;
        }
        if (ok) ok = reserve(&report, total);
        for (int i = 0; i < report_shards; ++i) {
            Report *piece = &work.pieces[i];
            if (ok) {
                memcpy(report.data + report.len, piece->data, piece->len);
                report.len += piece->len;
            }
            if (piece->data) HeapFree(heap, 0, piece->data);
        }
    } else if (ok) {
        ok = report_rows(&report, groups, 0, accounts);
    }
    if (ok) ok = save_report(&report);
    HeapFree(heap, 0, report.data);
    return ok;
}

int main(void) {
    LARGE_INTEGER hz, start, read, parsed, end;
    heap = GetProcessHeap();
    if (!QueryPerformanceFrequency(&hz) || !QueryPerformanceCounter(&start)) return 1;
    HMODULE crt = LoadLibraryA("msvcrt.dll");
    if (!crt) return 2;
    find_byte = (FindByte)(void *)GetProcAddress(crt, "memchr");
    const unsigned char *data = NULL;
    size_t size = 0;
    if (!find_byte || !map_input(&data, &size)) return 2;
    QueryPerformanceCounter(&read);
    int64_t *groups = HeapAlloc(heap, HEAP_ZERO_MEMORY, cells * sizeof *groups);
    if (!groups) return 3;
    int64_t rejected = aggregate_all(data, size, groups);
    QueryPerformanceCounter(&parsed);
    if (!write_parallel_report(groups, rejected, size)) return 4;
    QueryPerformanceCounter(&end);
    printf("%lld\n%lld\n%lld\n%lld\n", hz.QuadPart, read.QuadPart - start.QuadPart,
           parsed.QuadPart - read.QuadPart, end.QuadPart - parsed.QuadPart);
    pool_close();
    HeapFree(heap, 0, groups);
    if (data) UnmapViewOfFile(data);
    FreeLibrary(crt);
    return 0;
}
